#include "ExtrusionEntity.hpp"
#include "Print.hpp"
#include "ToolOrdering.hpp"
#include "Layer.hpp"
#include "ClipperUtils.hpp"
#include "ParameterUtils.hpp"
#include "../BambuFlowSupport.hpp"
#include "../BrimFilament.hpp"
#include "../BrimSkirtReach.hpp"
// Ultra (dual-nozzle): filament->nozzle grouping compute.
#include "../FilamentGroup.hpp"
#include "../ToolSlots.hpp"
#include "../FilamentGroupUtils.hpp"
#include "../ImageRowWalls.hpp"
#include "../Geometry/ConvexHull.hpp"
#include "../PlateBedTypes.hpp"
#include "ToolOrderUtils.hpp"
#include "SupportFilament.hpp"

// #define SLIC3R_DEBUG

// Make assert active if SLIC3R_DEBUG
#ifdef SLIC3R_DEBUG
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
#endif

#include <cassert>
#include <limits>
#include <algorithm>
#include <cmath>
#include <functional>
#include <sstream>
#include <string>
#include <exception>
#include <iterator>
#include <optional>

#include <boost/log/trivial.hpp>

#include <libslic3r.h>

namespace Slic3r {

const static bool g_wipe_into_objects = false;

namespace {

unsigned int resolve_mixed_with_layer_heights(const MixedFilamentManager *mixed_mgr,
                                              size_t                      num_physical,
                                              unsigned int                filament_id_1based,
                                              int                         layer_index,
                                              float                       layer_print_z,
                                              float                       layer_height,
                                              float                       layer_height_a,
                                              float                       layer_height_b,
                                              float                       base_layer_height,
                                              const PrintObject*          current_object = nullptr,
                                              const PrintObject*          gradient_object = nullptr)
{
    if (!(mixed_mgr && mixed_mgr->is_mixed(filament_id_1based, num_physical)))
        return filament_id_1based;

    const MixedFilament *mixed_row = mixed_mgr->mixed_filament_from_id(filament_id_1based, num_physical);

    // Mixed color sublayer: a layer whose row prints as Ratio passes is filed under the pass that ends it, so no
    // nominal tool change follows the passes. Only without a prime tower: with one, the tower's tool-change plan
    // and the G-code's nominal sequence must keep the ordinary resolve (as Subdivide does), or the planned and
    // the requested tool changes no longer match (seen on the X1C tower).
    // With a tower, a layer whose Ratio passes all use ONE filament (a whole-layer pass) has no pass order to
    // disagree with the tower's plan, so it is filed under that filament too; otherwise the cadence resolve below
    // adds a second filament that prints nothing but the tower (one extra tool change on every layer).
    if (current_object != nullptr && !current_object->local_z_intervals().empty() && current_object->print() != nullptr) {
        const int mixed_idx = mixed_mgr->mixed_index_from_filament_id(filament_id_1based, num_physical);
        if (mixed_idx >= 0) {
            const bool         tower = current_object->print()->has_wipe_tower();
            unsigned int ratio_tool =
                tower ? local_z_ratio_single_extruder(current_object->local_z_intervals(), current_object->local_z_sublayer_plan(),
                                                      size_t(mixed_idx), double(layer_print_z))
                      : local_z_ratio_last_extruder(current_object->local_z_intervals(), current_object->local_z_sublayer_plan(),
                                                    size_t(mixed_idx), double(layer_print_z));
            // A multi-colour gradient's cadence fallback only knows its first two colours (component_a/b), which
            // may print nothing on this layer (orange -> yellow higher up); file the layer under a filament it uses.
            if (ratio_tool == 0 && mixed_row != nullptr && mixed_row->has_gradient_stops())
                ratio_tool = local_z_ratio_last_extruder(current_object->local_z_intervals(), current_object->local_z_sublayer_plan(),
                                                         size_t(mixed_idx), double(layer_print_z));
            if (ratio_tool != 0)
                return ratio_tool;
        }
    }

    // Z gradient on whole layers (an object with no sub-layer plan): A's share ramps over the object's height.
    // collect_extruders names the object as current_object; the G-code and the wipe planner resolve the same
    // layer with no current_object (it would switch on the Ratio rule above) and name it as gradient_object.
    if (const unsigned int z_gradient = mixed_mgr->resolve_z_gradient(filament_id_1based, num_physical,
                                                                      current_object != nullptr ? current_object : gradient_object,
                                                                      layer_print_z);
        z_gradient != 0)
        return z_gradient;

    // Z-direction gradient short-circuits the legacy A/B layer cycle below: the
    // gradient path needs the per-(object, layer) run lookup performed inside
    // MixedFilamentManager::resolve.
    const bool gradient_active = 
        (mixed_row != nullptr && current_object != nullptr) &&
        (mixed_row->gradient_enabled && mixed_row->component_a != mixed_row->component_b) &&
        (layer_index > 0);

    if (mixed_row != nullptr && !mixed_row->custom && !gradient_active && (layer_height_a > 0.f || layer_height_b > 0.f)) {
        const float safe_base = std::max<float>(0.01f, base_layer_height);
        const int ratio_a = std::max(1, int(std::lround((layer_height_a > 0.f ? layer_height_a : safe_base) / safe_base)));
        const int ratio_b = std::max(1, int(std::lround((layer_height_b > 0.f ? layer_height_b : safe_base) / safe_base)));
        const int cycle   = ratio_a + ratio_b;

        if (cycle > 0) {
            if (mixed_row != nullptr) {
                const int pos = ((layer_index % cycle) + cycle) % cycle;
                return pos < ratio_a ? mixed_row->component_a : mixed_row->component_b;
            }
        }
    }

    return mixed_mgr->resolve(filament_id_1based, num_physical, layer_index, layer_print_z, layer_height, false, current_object);
}

bool has_grouped_manual_pattern(const MixedFilamentManager *mixed_mgr,
                                size_t                      num_physical,
                                unsigned int                filament_id_1based)
{
    if (!(mixed_mgr && mixed_mgr->is_mixed(filament_id_1based, num_physical)))
        return false;
    const MixedFilament *mixed_row = mixed_mgr->mixed_filament_from_id(filament_id_1based, num_physical);
    if (mixed_row == nullptr)
        return false;
    const std::string normalized = MixedFilamentManager::normalize_manual_pattern(mixed_row->manual_pattern);
    return normalized.find(',') != std::string::npos;
}

void append_unique_preserve_order(std::vector<unsigned int> &dst, unsigned int value)
{
    if (std::find(dst.begin(), dst.end(), value) == dst.end())
        dst.emplace_back(value);
}

// Orca #13582: Default starts each layer with the previous layer's last extruder (fewer toolchanges).
// Cyclic (and any non-Default mode) leaves the collected order so get_custom_seq can apply a fixed
// sequence. Null config keeps Default, matching Orca's handle_dontcare_extruder.
const PrintConfig *toolordering_print_config(const PrintConfig *ptr, const PrintObject *object)
{
    if (ptr)
        return ptr;
    if (object)
        return &object->print()->config();
    return nullptr;
}

bool use_default_toolchange_ordering(const PrintConfig *print_config)
{
    return print_config == nullptr || print_config->toolchange_ordering == ToolChangeOrderingType::Default;
}

void rotate_last_extruder_to_front(std::vector<unsigned int> &extruders, unsigned int last_extruder_id)
{
    for (size_t i = 1; i < extruders.size(); ++i) {
        if (extruders[i] == last_extruder_id) {
            std::rotate(extruders.begin(), extruders.begin() + i, extruders.begin() + i + 1);
            break;
        }
    }
}

bool internal_solid_infill_uses_sparse_filament(const PrintRegion &region, ExtrusionRole role)
{
    return role == erSolidInfill && std::abs(region.config().sparse_infill_density.value - 100.) < EPSILON;
}

unsigned int sparse_infill_filament_id_1based(const PrintRegion &region)
{
    return region.config().sparse_infill_filament.value;
}

unsigned int infill_filament_id_1based(const LayerTools &layer_tools, const PrintRegion &region, ExtrusionRole role)
{
    if (internal_solid_infill_uses_sparse_filament(region, role))
        return sparse_infill_filament_id_1based(region);
    return is_solid_infill(role) ? region.config().solid_infill_filament.value : sparse_infill_filament_id_1based(region);
}

unsigned int grouped_manual_pattern_mixed_filament_id_for_layer(const LayerTools& layer_tools,
                                                                unsigned int      configured_filament_id_1based)
{
    if (layer_tools.mixed_mgr == nullptr || layer_tools.num_physical == 0)
        return 0;

    if (has_grouped_manual_pattern(layer_tools.mixed_mgr, layer_tools.num_physical, configured_filament_id_1based))
        return configured_filament_id_1based;
    return 0;
}

unsigned int grouped_manual_pattern_infill_filament_1based(const LayerTools&  layer_tools,
                                                           const PrintRegion& region,
                                                           unsigned int       configured_filament_id_1based)
{
    const unsigned int grouped_id =
        grouped_manual_pattern_mixed_filament_id_for_layer(layer_tools, configured_filament_id_1based);
    if (grouped_id == 0)
        return 0;

    const int innermost_perimeter_index = std::max(0, region.config().wall_loops.value - 1);
    return layer_tools.mixed_mgr->resolve_perimeter(grouped_id,
                                                    layer_tools.num_physical,
                                                    layer_tools.layer_index,
                                                    innermost_perimeter_index,
                                                    float(layer_tools.print_z),
                                                    float(layer_tools.layer_height),
                                                    false,
                                                    layer_tools.current_object);
}

// 0 = "any filament" (a support without a filament of its own) prints with whichever filament the layer has. Each object
// adds its own, so on a layer that keeps its order the 0 can stand anywhere. A layer of nothing else keeps one 0.
void drop_any_filament(std::vector<unsigned int> &extruders)
{
    if (std::any_of(extruders.begin(), extruders.end(), [](unsigned int extruder) { return extruder > 0; }))
        extruders.erase(std::remove(extruders.begin(), extruders.end(), 0u), extruders.end());
    else if (extruders.size() > 1)
        extruders.resize(1);
}

void remove_duplicates_preserve_order(std::vector<unsigned int> &values)
{
    std::vector<unsigned int> ordered;
    ordered.reserve(values.size());
    for (unsigned int value : values)
        append_unique_preserve_order(ordered, value);
    values = std::move(ordered);
}

} // namespace


// Shortest hamilton path problem
static std::vector<unsigned int> solve_extruder_order(const std::vector<std::vector<float>>& wipe_volumes, std::vector<unsigned int> all_extruders, std::optional<unsigned int> start_extruder_id) 
{
    // Snapmaker #754: an extruder id outside wipe_volumes is a near-null OOB
    // (Sentry SNAPMAKER_ORCA-7VR). Keep the input order rather than indexing the matrix.
    for (auto id : all_extruders) {
        if (id >= wipe_volumes.size())
            return all_extruders;
    }
    // The filament in hand is indexed too, also when the layer does not print it (the change after a short feature).
    if (start_extruder_id && *start_extruder_id >= wipe_volumes.size())
        return all_extruders;

    bool add_start_extruder_flag = false;

    if (start_extruder_id) {
        auto start_iter = std::find(all_extruders.begin(), all_extruders.end(), start_extruder_id);
        if (start_iter == all_extruders.end())
            all_extruders.insert(all_extruders.begin(), *start_extruder_id), add_start_extruder_flag = true;
        else
            std::swap(*all_extruders.begin(), *start_iter);
    }
    else {
        start_extruder_id = all_extruders.front();
    }

    unsigned int iterations = (1 << all_extruders.size());
    unsigned int final_state = iterations - 1;
    std::vector<std::vector<float>>cache(iterations, std::vector<float>(all_extruders.size(),0x7fffffff));
    std::vector<std::vector<int>>prev(iterations, std::vector<int>(all_extruders.size(), -1));
    cache[1][0] = 0.;
    for (unsigned int state = 0; state < iterations; ++state) {
        if (state & 1) {
            for (unsigned int target = 0; target < all_extruders.size(); ++target) {
                if (state >> target & 1) {
                    for (unsigned int mid_point = 0; mid_point < all_extruders.size(); ++mid_point) {
                        if(state>>mid_point&1){
                            auto tmp = cache[state - (1 << target)][mid_point] + wipe_volumes[all_extruders[mid_point]][all_extruders[target]];
                            if (cache[state][target] >tmp) {
                                cache[state][target] = tmp;
                                prev[state][target] = mid_point;
                            }
                        }
                    }
                }
            }
        }
    }

    //get res
    float cost = std::numeric_limits<float>::max();
    int final_dst =0;
    for (unsigned int dst = 0; dst < all_extruders.size(); ++dst) {
        if (all_extruders[dst] != start_extruder_id && cost > cache[final_state][dst]) {
            cost = cache[final_state][dst];
            final_dst = dst;
        }
    }

    std::vector<unsigned int>path;
    unsigned int curr_state = final_state;
    int curr_point = final_dst;
    while (curr_point != -1) {
        path.emplace_back(all_extruders[curr_point]);
        auto mid_point = prev[curr_state][curr_point];
        curr_state -= (1 << curr_point);
        curr_point = mid_point;
    };

    if (add_start_extruder_flag)
        path.pop_back();

    std::reverse(path.begin(), path.end());
    return path;
}

// Declared in ToolOrdering.hpp (exposed for unit testing). One-line public wrapper around the
// static DP solver so Catch2 [ToolOrdering][OOB] can link without exporting solve_extruder_order.
std::vector<unsigned int> get_extruders_order(const std::vector<std::vector<float>> &wipe_volumes,
                                              std::vector<unsigned int>              all_extruders,
                                              std::optional<unsigned int>            start_extruder_id)
{
    return solve_extruder_order(wipe_volumes, all_extruders, start_extruder_id);
}

// Returns true in case that extruder a comes before b (b does not have to be present). False otherwise.
bool LayerTools::is_extruder_order(unsigned int a, unsigned int b) const
{
    if (a == b)
        return false;

    for (auto extruder : extruders) {
        if (extruder == a)
            return true;
        if (extruder == b)
            return false;
    }

    return false;
}

std::vector<unsigned int> LayerTools::nominal_extruder_order(int start_extruder) const
{
    std::vector<unsigned int> order = this->extruders;
    if (this->fixed_extruder_order || start_extruder < 0)
        return order;
    auto it = std::find(order.begin(), order.end(), unsigned(start_extruder));
    if (it != order.end())
        std::rotate(order.begin(), it, order.end());
    return order;
}

unsigned int LayerTools::resolve_mixed_1based_at(unsigned int       filament_id,
                                                 float              layer_print_z,
                                                 float              layer_height,
                                                 const PrintObject *current_object) const
{
    return resolve_mixed_with_layer_heights(mixed_mgr,
                                            num_physical,
                                            filament_id,
                                            this->layer_index,
                                            layer_print_z,
                                            layer_height,
                                            mixed_layer_height_a,
                                            mixed_layer_height_b,
                                            mixed_base_layer_height,
                                            current_object != nullptr ? current_object : this->current_object,
                                            this->gradient_object);
}

// Resolve a 1-based filament ID through the mixed-filament manager for this layer.
unsigned int LayerTools::resolve_mixed_1based(unsigned int filament_id) const
{
    return resolve_mixed_1based_at(filament_id, float(this->print_z), float(this->layer_height), this->current_object);
}

// Wave A fix-wave / C-1 (.superpowers/sdd/2026-08-31-paint-depth/wave-a-review.md): wall_filament,
// sparse_infill_filament and solid_infill_filament all route their id through this one helper so
// they can never resolve the SAME configured filament id to DIFFERENT physical extruders again.
// Before this fix wall_filament called resolve_mixed_1based directly, skipping the
// grouped_manual_pattern_infill_filament_1based step sparse_infill_filament/solid_infill_filament
// already applied - harmless wherever wall_filament == sparse_infill_filament resolve to the SAME
// physical extruder either way (every non-mixed print, hence the unpainted byte-parity gate), but
// not for a mixed filament whose manual_pattern groups perimeters differently than the flattened
// (layer-cycle) pattern resolve_mixed_1based reads: gap fill (routed through wall_filament, since
// it is generated as part of the wall stack) could then print on a different physical extruder
// than the walls it sits directly behind, on a print with no MM painting anywhere.
unsigned int LayerTools::resolve_grouped_or_mixed_1based(const PrintRegion &region, unsigned int filament_id) const
{
    const unsigned int grouped = grouped_manual_pattern_infill_filament_1based(*this, region, filament_id);
    return (grouped != 0) ? grouped : resolve_mixed_1based(filament_id);
}

// Return a zero based extruder from the region, or extruder_override if overriden.
unsigned int LayerTools::wall_filament(const PrintRegion &region) const
{
	assert(region.config().wall_filament.value > 0);
	unsigned int id = (this->extruder_override == 0) ? region.config().wall_filament.value : this->extruder_override;
	return resolve_grouped_or_mixed_1based(region, id) - 1;
}

// Ultra: zero based extruder for outer walls (falls back to wall_filament when unset).
unsigned int LayerTools::outer_wall_filament(const PrintRegion &region) const
{
	if (this->extruder_override != 0)
		return resolve_mixed_1based(this->extruder_override) - 1;
	const int outer = region.config().outer_wall_filament.value;
	if (outer <= 0)
		return wall_filament(region);
	return resolve_mixed_1based(unsigned(outer)) - 1;
}

unsigned int LayerTools::sparse_infill_filament(const PrintRegion &region) const
{
	assert(region.config().wall_filament.value > 0);
	unsigned int id = (this->extruder_override == 0) ? sparse_infill_filament_id_1based(region) : this->extruder_override;
	return resolve_grouped_or_mixed_1based(region, id) - 1;
}

unsigned int LayerTools::solid_infill_filament(const PrintRegion &region) const
{
	assert(region.config().solid_infill_filament.value > 0);
	unsigned int id = (this->extruder_override == 0) ? region.config().solid_infill_filament.value : this->extruder_override;
	return resolve_grouped_or_mixed_1based(region, id) - 1;
}

// EdgeSlicer surface filaments. 0 follows the outer wall, through the same resolution the outer wall
// itself takes (outer_wall_filament() -> wall_filament() when unset), so a skin left at its default
// can never land on a different physical extruder than the wall around it.
unsigned int LayerTools::top_surface_filament(const PrintRegion &region) const
{
	const int top = region.config().top_surface_filament.value;
	if (this->extruder_override != 0)
		return solid_infill_filament(region); // the override, resolved as the solid infill always was
	if (top <= 0)
		return outer_wall_filament(region);
	return resolve_grouped_or_mixed_1based(region, unsigned(top)) - 1;
}

unsigned int LayerTools::bottom_surface_filament(const PrintRegion &region) const
{
	const int bottom = region.config().bottom_surface_filament.value;
	if (this->extruder_override != 0)
		return solid_infill_filament(region); // the override, resolved as the solid infill always was
	if (bottom <= 0)
		return outer_wall_filament(region);
	return resolve_grouped_or_mixed_1based(region, unsigned(bottom)) - 1;
}

unsigned int LayerTools::ironing_filament(const PrintRegion &region) const
{
	const int ironing = region.config().ironing_filament.value;
	if (this->extruder_override != 0 || ironing <= 0)
		return solid_infill_filament(region); // the override, resolved as the solid infill always was
	return resolve_grouped_or_mixed_1based(region, unsigned(ironing)) - 1;
}

unsigned int LayerTools::fill_filament(const PrintRegion &region, ExtrusionRole role, IronedSurface ironed) const
{
	switch (fill_filament_source(region.config(), role, ironed)) {
	case FillFilamentSource::Wall:          return wall_filament(region);
	case FillFilamentSource::SolidInfill:   return solid_infill_filament(region);
	case FillFilamentSource::TopSurface:    return top_surface_filament(region);
	case FillFilamentSource::BottomSurface: return bottom_surface_filament(region);
	case FillFilamentSource::Ironing:       return ironing_filament(region);
	case FillFilamentSource::SparseInfill:
	default:                                return sparse_infill_filament(region);
	}
}

// Returns a zero based extruder this eec should be printed with, according to PrintRegion config or extruder_override if overriden.
unsigned int LayerTools::extruder(const ExtrusionEntityCollection &extrusions, const PrintRegion &region) const
{
	assert(region.config().wall_filament.value > 0);
	assert(region.config().sparse_infill_filament.value > 0);
	assert(region.config().solid_infill_filament.value > 0);
    // Phase 3 (image row): this collection already carries its own physical filament (0 for
    // every collection in every print that does not use the feature) - see
    // ExtrusionEntityCollection::image_row_extruder_1based's own comment. Answering from the
    // region's config here would be wrong for the one caller of this method that is not
    // ToolOrdering::collect_extruders itself: WipingExtrusions::is_overriddable()'s soluble
    // check, which would otherwise ask "is the REGION's nominal filament soluble" about a
    // collection that never prints with it.
    if (extrusions.image_row_extruder_1based != 0)
        return resolve_mixed_1based(extrusions.image_row_extruder_1based) - 1;
    // EdgeSlicer, light wall protection: the band prints with the walls' filament.
    if (extrusions.light_wall_band)
        return wall_filament(region);
    if (extrusions.has_infill()) {
        const ExtrusionRole role = extrusions.entities.empty() ? erNone : extrusions.entities.front()->role();
        if (internal_solid_infill_uses_sparse_filament(region, role))
            return sparse_infill_filament(region);
        // EdgeSlicer surface filaments: the top / bottom skins and ironing follow their own keys.
        if (is_top_surface_filament_role(role) || is_bottom_surface_filament_role(role) || role == erIroning)
            return fill_filament(region, role, extrusions.ironed_surface);
        return is_solid_infill(role) ? solid_infill_filament(region) : sparse_infill_filament(region);
    }
    return wall_filament(region);
}

// The printer's limits on a tower layer. One implementation (MixedLayeringTower.cpp), shared with the mixed layer height
// rule's params builder, which the pre-slice estimate uses too: max_layer_height may be shorter than the extruder count
// (get_at() clamps), 0 means 0.75 x the nozzle, and the coarsest object height raises it (GH #3919).
static double calc_max_layer_height(const PrintConfig &config, double max_object_layer_height)
{
    return tower_max_layer_height(config, max_object_layer_height);
}

static double calc_min_layer_height(const PrintConfig &config)
{
    return tower_min_layer_height(config);
}

// The filament changes at a height set in the preview (Model::plates_custom_gcodes): from each Z on, the filament that
// prints the objects. Only on a plate whose objects print with one filament, on a printer with more than one.
static std::vector<std::pair<double, unsigned int>> plate_filament_switches(const Print &print)
{
    const size_t num_physical = print.config().filament_diameter.size();
    // BBS: replace model custom gcode with current plate custom gcode
    const CustomGCode::Info custom_gcodes = print.model().get_curr_plate_custom_gcodes();
    if (num_physical > 1 && print.object_extruders().size() == 1 && // the current Print's configuration is CustomGCode::MultiAsSingle
        ! print.print_mode().forced() && // EdgeSlicer print modes: Single / Copy / Mirror never change the tool
        custom_gcodes.mode == CustomGCode::MultiAsSingle && print.custom_gcodes_at_height_apply())
        // Printing a single extruder platter on a printer with more than 1 extruder (or single-extruder multi-material).
        // There may be custom per-layer tool changes available at the model.
        return custom_tool_changes(custom_gcodes, print.mixed_filament_manager().total_filaments(num_physical));
    return {};
}

// For the use case when each object is printed separately
// (print->config().print_sequence == PrintSequence::ByObject is true).
ToolOrdering::ToolOrdering(const PrintObject &object, unsigned int first_extruder, bool prime_multi_material)
{
    m_wipe_tower_type1 = object.print()->wipe_tower_type() == WipeTowerType::Type1;
    m_print_full_config = &object.print()->full_print_config();
    m_print_config_ptr = &object.print()->config();
    m_print_object_ptr = &object;
    // Only the plate's tower (one copy) has its flushes marked (Print::_make_wipe_tower()). Without it, or beside a copy's
    // own tower, no later step gives the extrusions a filament: they must keep, and schedule, their own.
    m_flush_into_extrusions = object.print()->has_wipe_tower();
    // Mixed filament support.
    m_mixed_mgr   = &object.print()->mixed_filament_manager();
    m_num_physical = object.print()->config().filament_diameter.size();
    update_mixed_layer_height_settings();
    if (object.layers().empty())
        return;

    // Initialize the print layers for just a single object.
    {
        std::vector<coordf_t> zs;
        zs.reserve(zs.size() + object.layers().size() + object.support_layers().size());
        for (auto layer : object.layers())
            zs.emplace_back(layer->print_z);
        for (auto layer : object.support_layers())
            zs.emplace_back(layer->print_z);
        this->initialize_layers(zs);
    }
    double max_layer_height = calc_max_layer_height(object.print()->config(), object.config().layer_height);

    // Collect extruders reuqired to print the layers. The only copy on the plate changes filament at a height as it does
    // by layer.
    this->collect_extruders(object, plate_filament_switches(*object.print()));

    // BBS
    // Reorder the extruders to minimize tool switches.
    std::vector<unsigned int> first_layer_tool_order;
    if (first_extruder == (unsigned int) -1) {
        first_layer_tool_order = generate_first_layer_tool_order(object);
    }

    if (!first_layer_tool_order.empty()) {
        this->reorder_extruders(first_layer_tool_order);
    } else {
        this->reorder_extruders(first_extruder);
    }

    this->fill_wipe_tower_partitions(object.print()->config(), object.layers().front()->print_z - object.layers().front()->height, max_layer_height);

    this->collect_extruder_statistics(prime_multi_material);

    this->mark_skirt_layers(object.print()->config(), max_layer_height);
}

bool ToolOrdering::insert_wipe_tower_extruder()
{
    if(!m_print_config_ptr->enable_prime_tower)
        return false;
    // In case that wipe_tower_extruder is set to non-zero, we must make sure that the extruder will be in the list.
    bool changed = false;
    if (m_print_config_ptr->wipe_tower_filament != 0) {
        for (LayerTools& lt : m_layer_tools) {
            if (lt.wipe_tower_partitions > 0) {
                lt.extruders.emplace_back(m_print_config_ptr->wipe_tower_filament - 1);
                sort_remove_duplicates(lt.extruders);
                changed = true;
            }
        }  
    }
    return changed;
}

// For the use case when all objects are printed at once.
// (print->config().print_sequence == PrintSequence::ByObject is false).
ToolOrdering::ToolOrdering(const Print &print, unsigned int first_extruder, bool prime_multi_material, bool apply_shared_pass)
{
    this->build(print, first_extruder, prime_multi_material, {});
    // Shared tool pass (S1): plan the groups on the layers just built. Nothing of the ordering changes unless asked to.
    if (! print.config().mixed_layering_shared_pass.value)
        return;
    m_shared_pass = this->plan_shared_pass(print);
    if (! apply_shared_pass || ! m_shared_pass.saves())
        return;
    // Build the grouped ordering in full and keep it only when it really has fewer tool changes (the plan decides by a
    // model). A build stores the nozzle grouping of a grouping machine on the Print (the group result, filament_map and
    // filament_volume_type in both configs, the printer variants; reorder_extruders_for_minimum_flush_volume), so the
    // last build wins. When the grouped ordering is discarded after it wrote there, today's ordering is built once more,
    // so the Print holds what the kept ordering planned with.
    const auto group_result_before = print.get_nozzle_group_result();
    auto changes = [](const std::vector<LayerTools> &layers) {
        size_t       n       = 0;
        unsigned int current = (unsigned int) -1;
        for (const LayerTools &lt : layers)
            for (const unsigned int extruder : lt.extruders) {
                if (current != (unsigned int) -1 && extruder != current)
                    ++n;
                current = extruder;
            }
        return n;
    };
    ToolOrdering grouped;
    grouped.build(print, first_extruder, prime_multi_material, m_shared_pass.members);
    MixedLayeringSharedPlan plan = m_shared_pass;
    plan.built                   = true;
    plan.without                 = changes(m_layer_tools);
    plan.with                    = changes(grouped.m_layer_tools);
    plan.applied                 = plan.with < plan.without && ! s_shared_pass_discard_for_tests;
    if (plan.applied)
        *this = std::move(grouped);
    else {
        plan.refused = "the grouped ordering saves no tool change";
        if (print.get_nozzle_group_result() != group_result_before) {
            ToolOrdering today;
            today.build(print, first_extruder, prime_multi_material, {});
            *this = std::move(today);
            plan.rebuilt = true;
        }
    }
    m_shared_pass = std::move(plan);
}

// S2 review (a): the plate tower's reserved footprint (brim and run-in reserve included) where Print::validate() puts
// it, from the pre-slice estimate; empty without a plate tower. S3: the estimate without the shared pass (PR 3's box),
// which is never smaller than the one with it: the shared estimate assumes groups only when every object clears this
// box (Print::estimate_plate_wipe_tower_footprint()), so the two cannot disagree on which objects are near the tower.
static Polygon mixed_layering_shared_tower_footprint(const Print &print)
{
    const PrintConfig &config = print.config();
    // S3 review (a2): "Prime tower per object" acts only when printing by object, where there is no plate tower. By layer
    // the plate tower is there and keeps its clearance.
    if (! print.has_wipe_tower())
        return {};
    WipeTowerFootprint footprint = print.estimate_plate_wipe_tower_footprint(false);
    if (footprint.width < EPSILON || footprint.depth < EPSILON)
        return {};
    const Vec3d origin = print.get_plate_origin();
    const int   plate  = print.get_plate_index();
    return placed_wipe_tower_footprint(config, footprint,
                                       Vec2d(config.wipe_tower_x.get_at(plate) + origin.x(), config.wipe_tower_y.get_at(plate) + origin.y()));
}

MixedLayeringSharedPlan ToolOrdering::plan_shared_pass(const Print &print) const
{
    MixedLayeringSharedPlan plan;
    plan.requested = true;
    plan.layers    = m_layer_tools.size();
    plan.groups    = m_layer_tools.size();
    const PrintConfig &config = print.config();
    // Plates with a prime tower whose objects differ in layer height (Print::wipe_tower_mixed_layering(); the limits of
    // spike 1), and (S3, owner D5) plates without a tower whose objects differ in layering
    // (Print::shared_pass_layering_without_tower()): m_shared_layering is on for both.
    plan.without_tower = ! m_mixed_layering.on();
    if (! m_shared_layering.on()) {
        plan.refused = "not a plate of different layer heights";
        return plan;
    }
    // S3 review (c): from here on the plan reads the skirt and the custom G-codes.
    plan.watches_config = true;
    if (m_all_printing_extruders.size() < 2) {
        plan.refused = "one filament";
        return plan;
    }
    // Decision 9: a second nozzle that may stay at print height. Tool changers known to park the idle tools: the
    // Snapmaker U1 family and the Prusa XL. Other multi-nozzle printers (IDEX such as the Snapmaker J1, fixed dual heads)
    // are refused until looked at. The test the pre-slice estimate makes too.
    if (! mixed_layering_shared_printer_allows(config, print.is_BBL_printer())) {
        plan.refused = "a printer whose second nozzle may stay at print height";
        return plan;
    }
    // Decision 14: a skirt over more than the first layer, or a draft shield, runs between the objects.
    if (config.skirt_loops.value > 0 && (config.skirt_height.value > 1 || config.draft_shield.value == dsEnabled)) {
        plan.refused = "a skirt taller than one layer or a draft shield";
        return plan;
    }
    // From here on the groups depend on where the objects (and the tower) stand.
    plan.watches_positions = true;

    // The objects at each layer, and whether one prints an object layer there.
    const auto                         objects = print.objects();
    std::vector<MixedLayeringSharedLayer> layers(m_layer_tools.size());
    auto index_of = [this](coordf_t z) { return size_t(&this->tools_for_layer(z) - m_layer_tools.data()); };
    for (size_t i = 0; i < layers.size(); ++i) {
        layers[i].z          = m_layer_tools[i].print_z;
        layers[i].groupable  = false;
        layers[i].span_below = m_shared_layering.join_below(m_layer_tools[i].print_z);
    }
    for (size_t o = 0; o < objects.size(); ++o) {
        for (const Layer *layer : objects[o]->layers()) {
            MixedLayeringSharedLayer &l = layers[index_of(layer->print_z)];
            l.objects.emplace_back(int(o));
            l.groupable = true;
        }
        for (const SupportLayer *layer : objects[o]->support_layers())
            layers[index_of(layer->print_z)].objects.emplace_back(int(o));
    }
    for (MixedLayeringSharedLayer &l : layers)
        sort_remove_duplicates(l.objects);
    // Rule 5: never the first layer.
    if (! layers.empty())
        layers.front().groupable = false;
    // S2 review (g): a custom G-code (pause, colour change, template) goes to the layer whose Z it is nearest
    // (assign_custom_gcodes()). In a group it would run before the whole group, so before members below its Z; such a
    // Z stays alone, and the G-code runs where it ran with the key off.
    const CustomGCode::Info custom_gcodes = print.model().get_curr_plate_custom_gcodes();
    for (const CustomGCode::Item &item : custom_gcodes.gcodes)
        for (size_t i = 0; i < layers.size(); ++i) {
            const double below = i == 0 ? std::numeric_limits<double>::lowest() : 0.5 * (layers[i - 1].z + layers[i].z);
            const double above = i + 1 == layers.size() ? std::numeric_limits<double>::max() : 0.5 * (layers[i].z + layers[i + 1].z);
            if (item.print_z > below && item.print_z <= above)
                layers[i].groupable = false;
        }

    // Rule 4: per object, its instances' footprints over the whole height (supports included), and its filaments.
    const std::vector<double> &nozzle_diameters = config.nozzle_diameter.values;
    const double clearance = mixed_layering_shared_clearance(nozzle_diameters.empty() ? 0. : *std::max_element(nozzle_diameters.begin(), nozzle_diameters.end()));
    std::vector<Polygons>                  hulls(objects.size());
    std::vector<std::vector<unsigned int>> filaments(objects.size());
    for (size_t o = 0; o < objects.size(); ++o) {
        const PrintObject &object = *objects[o];
        Points             points;
        for (const Layer *layer : object.layers())
            for (const ExPolygon &island : layer->lslices)
                append(points, island.contour.points);
        for (const SupportLayer *layer : object.support_layers()) {
            for (const ExPolygon &island : layer->support_islands)
                append(points, island.contour.points);
            layer->support_fills.collect_points(points);
            for (const auto &kv : layer->interface_by_extruder)
                kv.second.collect_points(points);
        }
        const Polygon hull = Geometry::convex_hull(std::move(points));
        if (! hull.empty())
            for (const PrintInstance &instance : object.instances()) {
                Polygon moved = hull;
                moved.translate(instance.shift);
                hulls[o].emplace_back(std::move(moved));
            }
        // What collect_extruders() put on the object's layers (supports included; a support "any filament" is none).
        if (o < m_object_filaments.size())
            filaments[o] = m_object_filaments[o];
    }
    // S2 review (a): the tower prints at the anchor Z, below the group top, and a nozzle-change run-in comes down outside
    // its wall (its reserve is in the footprint's brim). An object nearer the tower's reserved footprint than the
    // clearance (plus the side scrape) groups with nothing. The pre-slice estimate is never smaller than the tower made.
    std::vector<char> near_tower(objects.size(), 0);
    if (const Polygon tower = mixed_layering_shared_tower_footprint(print); ! tower.empty()) {
        const double tower_clearance = clearance + prime_tower_side_scrape_margin(config);
        for (size_t o = 0; o < objects.size(); ++o)
            near_tower[o] = ! mixed_layering_hulls_clear(hulls[o], Polygons{tower}, tower_clearance);
    }
    plan.near_tower = size_t(std::count(near_tower.begin(), near_tower.end(), char(1)));
    std::vector<std::vector<char>> share(objects.size(), std::vector<char>(objects.size(), 0));
    for (size_t a = 0; a < objects.size(); ++a)
        for (size_t b = a + 1; b < objects.size(); ++b) {
            if (near_tower[a] || near_tower[b])
                continue;
            // Decision 8: a common filament, else there is nothing to share.
            std::vector<unsigned int> common;
            std::set_intersection(filaments[a].begin(), filaments[a].end(), filaments[b].begin(), filaments[b].end(), std::back_inserter(common));
            if (common.empty())
                continue;
            share[a][b] = share[b][a] = mixed_layering_hulls_clear(hulls[a], hulls[b], clearance);
            plan.close_pairs += share[a][b] == 0;
        }
    const std::vector<size_t> anchors = mixed_layering_shared_groups(layers, [&share](int a, int b) { return share[size_t(a)][size_t(b)] != 0; });

    // Owner D5 (2026-12-12): group only when it saves a tool change.
    std::vector<std::vector<unsigned int>> layer_filaments;
    layer_filaments.reserve(m_layer_tools.size());
    for (const LayerTools &lt : m_layer_tools)
        layer_filaments.emplace_back(lt.extruders);
    plan.model  = mixed_layering_shared_tool_changes(layer_filaments, anchors);
    plan.groups = 0;
    for (size_t i = 0; i < anchors.size(); ++i) {
        if (anchors[i] == i) {
            ++plan.groups;
            continue;
        }
        if (anchors[i] == i - 1) {
            // A group is a run of consecutive Zs: its second member follows the anchor and opens its entry.
            plan.members.push_back({layers[anchors[i]].z});
            ++plan.shared_groups;
            ++plan.shared_layers;
        }
        plan.members.back().emplace_back(layers[i].z);
        ++plan.shared_layers;
        plan.widest = std::max(plan.widest, layers[i].z - layers[anchors[i]].z);
    }
    if (plan.members.empty())
        plan.refused = plan.near_tower > 0 ? "no layers to group (clearance, filaments or heights; objects near the prime tower)" :
                                             "no layers to group (clearance, filaments or heights)";
    else if (! plan.model.saves())
        plan.refused = "grouping saves no tool change";
    if (! plan.refused.empty())
        plan.members.clear();
    return plan;
}

void ToolOrdering::build(const Print &print, unsigned int first_extruder, bool prime_multi_material, const std::vector<std::vector<coordf_t>> &groups)
{
    m_wipe_tower_type1 = print.wipe_tower_type() == WipeTowerType::Type1;
    m_print_full_config = &print.full_print_config();
    m_print_config_ptr = &print.config();
    // Ultra (dual-nozzle): non-const handle so reorder_extruders_for_minimum_flush_volume can store the
    // grouping result. Safe: ToolOrdering runs inside the owning Print's process().
    m_print = const_cast<Print*>(&print);
    // Flushes are marked for the plate's tower only (Print::_make_wipe_tower()). Without it, every extrusion keeps, and
    // schedules, its own filament.
    m_flush_into_extrusions = print.has_wipe_tower();
    // Mixed filament support.
    m_mixed_mgr   = &print.mixed_filament_manager();
    m_num_physical = print.config().filament_diameter.size();
    update_mixed_layer_height_settings();
    // Mixed layer heights with a prime tower: the tower follows the finest object's layers (fill_wipe_tower_partitions()).
    // Its params come from mixed_layering_tower_params(), the builder the pre-slice estimate uses too.
    // Shared tool pass (S3, owner D5): a plate without a tower whose objects differ in layering takes the same params for
    // its groups only (m_shared_layering); m_mixed_layering stays off there, so its layers and tower flags are today's.
    const bool tower_layering = print.wipe_tower_mixed_layering();
    if (tower_layering || (print.config().mixed_layering_shared_pass.value && print.shared_pass_layering_without_tower())) {
        // The coarsest object layer height raises the cap, as it raises max_layer_height below.
        double coarsest = 0.;
        for (const PrintObject *object : print.objects())
            coarsest = std::max(coarsest, object->config().layer_height.value);
        // PR 3: over a variable layer height profile the threshold is local, from the layers the objects were sliced with.
        MixedLayeringLocalHeight local;
        if (std::any_of(print.objects().begin(), print.objects().end(),
                        [](const PrintObject *object) { return object->model_object()->has_custom_layering(); }))
            for (const PrintObject *object : print.objects()) {
                if (object->layers().empty())
                    continue;
                std::vector<double> zs;
                zs.reserve(object->layers().size());
                for (const Layer *layer : object->layers())
                    zs.emplace_back(layer->print_z);
                local.add_object(object->layers().front()->print_z - object->layers().front()->height, std::move(zs));
            }
        m_shared_layering = mixed_layering_tower_params(print.config(), print.wipe_tower_mixed_layering_height(), coarsest, std::move(local));
        if (tower_layering)
            m_mixed_layering = m_shared_layering;
    }

    // Initialize the print layers for all objects and all layers.
    coordf_t object_bottom_z = 0.;
    coordf_t max_layer_height = 0.;
    {
        std::vector<coordf_t> zs;
        for (auto object : print.objects()) {
            zs.reserve(zs.size() + object->layers().size() + object->support_layers().size());
            for (auto layer : object->layers())
                zs.emplace_back(layer->print_z);
            for (auto layer : object->support_layers())
                zs.emplace_back(layer->print_z);

            // Find first object layer that is not empty and save its print_z
            for (const Layer* layer : object->layers())
                if (layer->has_extrusions()) {
                    object_bottom_z = layer->print_z - layer->height;
                    break;
                }

            max_layer_height = std::max(max_layer_height, object->config().layer_height.value);
        }
        if (groups.empty())
            this->initialize_layers(zs);
        else
            this->initialize_layers(zs, groups);
    }
    max_layer_height = calc_max_layer_height(print.config(), max_layer_height);

	// Use the extruder switches from Model::custom_gcode_per_print_z to override the extruder to print the object.
	// Do it only if all the objects were configured to be printed with a single extruder.
	const std::vector<std::pair<double, unsigned int>> per_layer_extruder_switches = plate_filament_switches(print);

    // Collect extruders reuqired to print the layers.
    // The shared tool pass plans by what each object really prints: the filaments its collect_extruders() call adds.
    m_object_filaments.assign(print.objects().size(), {});
    for (size_t o = 0; o < print.objects().size(); ++o) {
        m_collect_object_filaments = &m_object_filaments[o];
        this->collect_extruders(*print.objects()[o], per_layer_extruder_switches);
        m_collect_object_filaments = nullptr;
        sort_remove_duplicates(m_object_filaments[o]);
    }

    // Reorder the extruders to minimize tool switches.
    std::vector<unsigned int> first_layer_tool_order;
    if (first_extruder == (unsigned int)-1) {
        first_layer_tool_order = generate_first_layer_tool_order(print);
    }

    if (!first_layer_tool_order.empty()) {
        this->reorder_extruders(first_layer_tool_order);
    }
    else {
        this->reorder_extruders(first_extruder);
    }

    this->fill_wipe_tower_partitions(print.config(), object_bottom_z, max_layer_height);

    /*if (prime_multi_material) {
        std::map<unsigned int, int> extrudeCount;
        for (const LayerTools& lt : m_layer_tools) {
            for (unsigned int currentExtruder : lt.extruders) {
                extrudeCount[currentExtruder]++;
            }
        }

        unsigned int maxExtrude = -1;
        int maxCount = 0;
        for (auto& itPair : extrudeCount) {
            if (itPair.second > maxCount && !m_print_config_ptr->filament_soluble.get_at(itPair.first)) {
                maxCount = itPair.second;
                maxExtrude = itPair.first;
            }
        }
        const_cast<PrintConfig*>(m_print_config_ptr)->wipe_tower_filament.setInt(maxExtrude + 1);
    }*/

    if (this->insert_wipe_tower_extruder()) {
        // Now convert the 0-based list to 1-based again, because that is what reorder_extruder expects.
        for (LayerTools& lt : m_layer_tools) {
            for (auto& extruder : lt.extruders)
                ++extruder;
        }
        this->reorder_extruders(first_extruder);
        this->fill_wipe_tower_partitions(print.config(), object_bottom_z, max_layer_height);
    }

    // Chameleon brim: the union of foreign-extruder brim partitions into the first
    // layer's LayerTools.extruders used to happen here (ctor-time). It was moved to
    // Print::process() (psSkirtBrim, right after the partition pass fills
    // m_brimMapByExtruder) because this constructor runs during psWipeTower, which
    // executes BEFORE psSkirtBrim populates m_brimMapByExtruder - so a ctor-time hook
    // always observed an empty map on a fresh slice. See Print.cpp for the replacement.

    // H2 preload (preload_all_filaments): add every remaining plate filament to layer 1 so the prime
    // tower loads them all before layer 2. Must run after the reorder passes (the grouping used to
    // order the pre-changes is computed there) and before collect_extruder_statistics, which derives
    // m_first_printing_extruder - the filament machine_start_gcode loads - from layer 1's front.
    if (this->apply_preload_all_filaments())
        this->fill_wipe_tower_partitions(print.config(), object_bottom_z, max_layer_height);

    this->collect_extruder_statistics(prime_multi_material);

    this->mark_skirt_layers(print.config(), max_layer_height);
}

void ToolOrdering::update_mixed_layer_height_settings()
{
    const PrintConfig *cfg = m_print_config_ptr;
    if (cfg == nullptr && m_print_object_ptr != nullptr)
        cfg = &m_print_object_ptr->print()->config();

    m_mixed_layer_height_a = 0.f;
    m_mixed_layer_height_b = 0.f;
    if (m_print_full_config != nullptr &&
        m_print_full_config->has("mixed_color_layer_height_a") &&
        m_print_full_config->has("mixed_color_layer_height_b")) {
        m_mixed_layer_height_a = float(m_print_full_config->opt_float("mixed_color_layer_height_a"));
        m_mixed_layer_height_b = float(m_print_full_config->opt_float("mixed_color_layer_height_b"));
    } else if (cfg != nullptr) {
        m_mixed_layer_height_a = cfg->mixed_color_layer_height_a.value;
        m_mixed_layer_height_b = cfg->mixed_color_layer_height_b.value;
    }

    float base_height = 0.2f;
    if (m_print_object_ptr != nullptr)
        base_height = float(m_print_object_ptr->config().layer_height.value);
    else if (m_print_full_config != nullptr && m_print_full_config->has("layer_height"))
        base_height = float(m_print_full_config->opt_float("layer_height"));

    m_mixed_base_layer_height = std::max<float>(0.01f, base_height);
}

static void apply_first_layer_order(const DynamicPrintConfig* config, std::vector<unsigned int>& tool_order) {
    const ConfigOptionInts* first_layer_print_sequence_op = config->option<ConfigOptionInts>("first_layer_print_sequence");
    if (first_layer_print_sequence_op) {
        const std::vector<int>& print_sequence_1st = first_layer_print_sequence_op->values;
        if (print_sequence_1st.size() >= tool_order.size()) {
            std::sort(tool_order.begin(), tool_order.end(), [&print_sequence_1st](int lh, int rh) {
                auto lh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), lh);
                auto rh_it = std::find(print_sequence_1st.begin(), print_sequence_1st.end(), rh);

                if (lh_it == print_sequence_1st.end() || rh_it == print_sequence_1st.end())
                    return false;

                return lh_it < rh_it;
            });
        }
    }
}

// BBS
std::vector<unsigned int> ToolOrdering::generate_first_layer_tool_order(const Print& print)
{
    std::vector<unsigned int> tool_order;
    int initial_extruder_id = -1;
    std::map<int, double> min_areas_per_extruder;

    for (auto object : print.objects()) {
        auto first_layer = object->get_layer(0);
        for (auto layerm : first_layer->regions()) {
            int extruder_id = layerm->region().config().option("wall_filament")->getInt();
            
            for (auto expoly : layerm->raw_slices) {
                const double nozzle_diameter = print.config().nozzle_diameter.get_at(0);
                const coordf_t initial_layer_line_width = print.config().get_abs_value("initial_layer_line_width", nozzle_diameter);

                if (offset_ex(expoly, -0.2 * scale_(initial_layer_line_width)).empty())
                    continue;

                double contour_area = expoly.contour.area();
                auto iter = min_areas_per_extruder.find(extruder_id);
                if (iter == min_areas_per_extruder.end()) {
                    min_areas_per_extruder.insert({ extruder_id, contour_area });
                }
                else {
                    if (contour_area < min_areas_per_extruder.at(extruder_id)) {
                        min_areas_per_extruder[extruder_id] = contour_area;
                    }
                }
            }
        }
    }

    double max_minimal_area = 0.;
    for (auto ape : min_areas_per_extruder) {
        auto iter = tool_order.begin();
        for (; iter != tool_order.end(); iter++) {
            if (min_areas_per_extruder.at(*iter) < min_areas_per_extruder.at(ape.first))
                break;
        }

        tool_order.insert(iter, ape.first);
    }

    apply_first_layer_order(m_print_full_config, tool_order);

    return tool_order;
}

std::vector<unsigned int> ToolOrdering::generate_first_layer_tool_order(const PrintObject& object)
{
    std::vector<unsigned int> tool_order;
    int initial_extruder_id = -1;
    std::map<int, double> min_areas_per_extruder;
    auto first_layer = object.get_layer(0);
    for (auto layerm : first_layer->regions()) {
        int extruder_id = layerm->region().config().option("wall_filament")->getInt();
        for (auto expoly : layerm->raw_slices) {
            const double nozzle_diameter = object.print()->config().nozzle_diameter.get_at(0);
            const coordf_t line_width = object.config().get_abs_value("line_width", nozzle_diameter);

            if (offset_ex(expoly, -0.2 * scale_(line_width)).empty())
                continue;

            double contour_area = expoly.contour.area();
            auto iter = min_areas_per_extruder.find(extruder_id);
            if (iter == min_areas_per_extruder.end()) {
                min_areas_per_extruder.insert({ extruder_id, contour_area });
            }
            else {
                if (contour_area < min_areas_per_extruder.at(extruder_id)) {
                    min_areas_per_extruder[extruder_id] = contour_area;
                }
            }
        }
    }

    double max_minimal_area = 0.;
    for (auto ape : min_areas_per_extruder) {
        auto iter = tool_order.begin();
        for (; iter != tool_order.end(); iter++) {
            if (min_areas_per_extruder.at(*iter) < min_areas_per_extruder.at(ape.first))
                break;
        }

        tool_order.insert(iter, ape.first);
    }

    apply_first_layer_order(m_print_full_config, tool_order);

    return tool_order;
}

void ToolOrdering::initialize_layers(std::vector<coordf_t> &zs)
{
    sort_remove_duplicates(zs);
    // Merge numerically very close Z values.
    for (size_t i = 0; i < zs.size();) {
        // Find the last layer with roughly the same print_z.
        size_t j = i + 1;
        coordf_t zmax = zs[i] + EPSILON;
        for (; j < zs.size() && zs[j] <= zmax; ++ j) ;
        // Assign an average print_z to the set of layers with nearly equal print_z.
        m_layer_tools.emplace_back(LayerTools(0.5 * (zs[i] + zs[j-1])));
        i = j;
    }
}

void ToolOrdering::initialize_layers(std::vector<coordf_t> &zs, const std::vector<std::vector<coordf_t>> &groups)
{
    this->initialize_layers(zs);
    // The groups were planned on an ordering built from the same Zs, so each member is one of these layers (within
    // EPSILON). Mark each member with the index of its anchor's layer.
    std::vector<size_t> anchor_of(m_layer_tools.size(), size_t(-1));
    auto index_of = [this](coordf_t z) {
        auto it = std::lower_bound(m_layer_tools.begin(), m_layer_tools.end(), LayerTools(z - EPSILON));
        return it != m_layer_tools.end() && std::abs(it->print_z - z) < EPSILON ? size_t(it - m_layer_tools.begin()) : size_t(-1);
    };
    for (const std::vector<coordf_t> &group : groups) {
        if (group.size() < 2)
            continue;
        const size_t anchor = index_of(group.front());
        if (anchor == size_t(-1))
            continue;
        for (const coordf_t z : group)
            if (const size_t i = index_of(z); i != size_t(-1) && anchor_of[i] == size_t(-1))
                anchor_of[i] = anchor;
    }
    std::vector<LayerTools> layers;
    layers.reserve(m_layer_tools.size());
    m_shared_member_z.clear();
    for (size_t i = 0; i < m_layer_tools.size(); ++i) {
        if (anchor_of[i] == size_t(-1) || anchor_of[i] == i) {
            layers.emplace_back(m_layer_tools[i]);
            if (anchor_of[i] == i)
                layers.back().member_zs.emplace_back(m_layer_tools[i].print_z);
        } else {
            // A member above its anchor: printed in the anchor's layer.
            assert(! layers.empty() && ! layers.back().member_zs.empty());
            layers.back().member_zs.emplace_back(m_layer_tools[i].print_z);
            m_shared_member_z.emplace_back(m_layer_tools[i].print_z, layers.back().print_z);
        }
    }
    m_layer_tools = std::move(layers);
}

// Collect extruders reuqired to print layers.
void ToolOrdering::collect_extruders(const PrintObject &object, const std::vector<std::pair<double, unsigned int>> &per_layer_extruder_switches)
{
    for (LayerTools &layer_tools : m_layer_tools) {
        layer_tools.mixed_mgr                = m_mixed_mgr;
        layer_tools.num_physical             = m_num_physical;
        layer_tools.mixed_layer_height_a     = m_mixed_layer_height_a;
        layer_tools.mixed_layer_height_b     = m_mixed_layer_height_b;
        layer_tools.mixed_base_layer_height  = m_mixed_base_layer_height;
        // Set per-object context for the duration of this collect_extruders call.
        // Reset after the loops below so unrelated callers see nullptr.
        layer_tools.current_object           = &object;
    }
    // Shared tool pass: what this object adds is what is appended from here to the dedupe at the end (which would merge
    // it with the filaments of the objects collected before).
    std::vector<size_t> shared_pass_sizes;
    if (m_collect_object_filaments != nullptr) {
        shared_pass_sizes.reserve(m_layer_tools.size());
        for (const LayerTools &layer_tools : m_layer_tools)
            shared_pass_sizes.emplace_back(layer_tools.extruders.size());
    }

    // Collect the support extruders. Stamp layer_index only at this object's
    // support print_z (inherited from the last object layer at or below it).
    // ByLayer shares LayerTools across objects: writing every m_layer_tools
    // entry let a later shorter object overwrite a taller object's indices
    // above the short top, so mixed walls/infill resolved to unscheduled tools.
    const auto &object_layers = object.layers();
    auto inherited_layer_index = [&object_layers](coordf_t print_z) {
        int inherited = 0;
        for (size_t i = 0; i < object_layers.size(); ++i) {
            if (object_layers[i]->print_z <= print_z + EPSILON)
                inherited = int(i);
            else
                break;
        }
        return inherited;
    };

    for (auto support_layer : object.support_layers()) {
        LayerTools   &layer_tools = this->tools_for_layer(support_layer->print_z);
        layer_tools.layer_index        = inherited_layer_index(support_layer->print_z);
        layer_tools.object_layer_count = int(object_layers.size());
        layer_tools.layer_height = support_layer->height;
        ExtrusionRole role = support_layer->support_fills.role();
        bool         has_support        = role == erMixed || role == erSupportMaterial || role == erSupportTransition;
        // v2.2 Task 3 (spec C6, third anchor): support_role_needs_interface_extruder
        // (BrimFilament.hpp/.cpp) adds erIroning to this classification - a layer whose
        // support_fills collapsed to PURE erIroning (every erSupportMaterial/
        // erSupportMaterialInterface entity matched away by C6's third
        // partition_support_entities call and/or C7's whole-collection moves, residual
        // fallback ironing left behind) must still register the interface extruder here
        // or that ironing's toolchange never gets scheduled - see the shared predicate's
        // own header comment for the full investigation finding.
        bool         has_interface      = support_role_needs_interface_extruder(role);
        unsigned int extruder_support   = resolve_mixed(object.config().support_filament.value,
                                                        layer_tools.layer_index,
                                                        float(support_layer->print_z),
                                                        float(support_layer->height),
                                                        &object);
        unsigned int extruder_interface = resolve_mixed(object.config().support_interface_filament.value,
                                                        layer_tools.layer_index,
                                                        float(support_layer->print_z),
                                                        float(support_layer->height),
                                                        &object);
        // Support filament matching: the filament the pass chose for this layer's leftover support
        // (SupportLayer::chameleon_residual_extruder, -1 everywhere else) replaces "don't care" -
        // and, on a plate layer without a raft, a configured filament too - so the tool it prints
        // with is scheduled here. Mirrors the pin in GCode::process_layer exactly.
        if (support_layer->chameleon_residual_extruder >= 0) {
            const unsigned int pinned = unsigned(support_layer->chameleon_residual_extruder) + 1;
            if (object.config().support_filament.value == 0 || support_layer->chameleon_residual_all_roles)
                extruder_support = pinned;
            if (object.config().support_interface_filament.value == 0 || support_layer->chameleon_residual_all_roles)
                extruder_interface = pinned;
        }
        // Mixed nozzle diameters (AdaptiveLayerMerge step 4, BambuStudio v02.09.01.70 ToolOrdering.cpp:1144-1147):
        // the filament the support merge plan pinned a "don't care" slab / interface to. Mirrors GCode::process_layer.
        // 0 on every single-diameter plate.
        if (object.config().support_filament.value == 0 && support_layer->planned_filament_id > 0)
            extruder_support = resolve_mixed(unsigned(support_layer->planned_filament_id), layer_tools.layer_index,
                                             float(support_layer->print_z), float(support_layer->height), &object);
        if (object.config().support_interface_filament.value == 0 && support_layer->planned_interface_filament_id > 0)
            extruder_interface = resolve_mixed(unsigned(support_layer->planned_interface_filament_id), layer_tools.layer_index,
                                               float(support_layer->print_z), float(support_layer->height), &object);
        if (has_support)
            layer_tools.extruders.push_back(extruder_support);
        if (has_interface)
            layer_tools.extruders.push_back(extruder_interface);
        // EdgeSlicer (support interface interlock): woven body stripes with a "don't care" support
        // filament print with the first non-interface extruder on the layer (GCode.cpp). On a support
        // layer that holds nothing else, that would be the interface filament itself, and the weave
        // would be all interface. Schedule the object's own (body-coloured) filament there.
        if (support_layer->interlock_woven && object.config().support_filament.value == 0) {
            const unsigned int iface = unsigned(object.config().support_interface_filament.value);
            // object_extruders() is 0-based; this collection phase is 1-based.
            for (unsigned int e : object.object_extruders())
                if (e + 1 != iface && ! object.print()->config().filament_soluble.get_at(e)) {
                    layer_tools.extruders.push_back(e + 1);
                    break;
                }
        }
        if (has_support || has_interface) {
            layer_tools.has_support = true;
            if (m_flush_into_extrusions)
                layer_tools.wiping_extrusions().is_support_overriddable_and_mark(role, object);
        }

        // Chameleon P2: register per-layer matched interface extruders (map keys are
        // 0-based; this collection phase is 1-based until reorder_extruders reindexes).
        for (const auto& kv : support_layer->interface_by_extruder)
            if (!kv.second.entities.empty())
                layer_tools.extruders.push_back(kv.first + 1);
        if (!support_layer->interface_by_extruder.empty())
            layer_tools.has_support = true;
    }

    // Extruder overrides are ordered by print_z.
    std::vector<std::pair<double, unsigned int>>::const_iterator it_per_layer_extruder_override;
	it_per_layer_extruder_override = per_layer_extruder_switches.begin();
    unsigned int extruder_override = 0;

    // BBS: collect first layer extruders of an object's wall, which will be used by brim generator
    int layerCount = 0;
    std::vector<int> firstLayerExtruders;
    firstLayerExtruders.clear();

    // Collect the object extruders.
    for (auto layer : object.layers()) {
        LayerTools &layer_tools = this->tools_for_layer(layer->print_z);
        // Store the sequential layer index and mixed-filament context for resolution.
        layer_tools.layer_index       = layerCount;
        layer_tools.object_layer_count = int(object.layers().size());
        layer_tools.layer_height      = layer->height;

        // Override extruder with the next 
    	for (; it_per_layer_extruder_override != per_layer_extruder_switches.end() && it_per_layer_extruder_override->first < layer->print_z + EPSILON; ++ it_per_layer_extruder_override)
    		extruder_override = (int)it_per_layer_extruder_override->second;

        // Store the current extruder override (set to zero if no overriden), so that layer_tools.wiping_extrusions().is_overridable_and_mark() will use it.
        layer_tools.extruder_override = extruder_override;

        // What extruders are required to print this object layer?
        for (const LayerRegion *layerm : layer->regions()) {
            const PrintRegion &region = layerm->region();

            if (! layerm->perimeters.entities.empty()) {
                bool something_nonoverriddable = true;

                if (m_print_config_ptr && m_flush_into_extrusions) {
                    something_nonoverriddable = false;
                    for (const auto& eec : layerm->perimeters.entities) // let's check if there are nonoverriddable entities
                        if (!layer_tools.wiping_extrusions().is_overriddable_and_mark(dynamic_cast<const ExtrusionEntityCollection&>(*eec), *m_print_config_ptr, object, region))
                            something_nonoverriddable = true;
                }

                // Phase 5a (docs/superpowers/specs/2026-10-16-imagemap-phase5-completion.md): an
                // image-row wall registers the filaments its runs will ACTUALLY use on this layer,
                // worked out by the same sampler GCode.cpp splits with, plus the part's own
                // filament for whatever the image does not reach. Phase 4 registered the row's
                // whole candidate list instead, and every id in a layer's tool list costs a real
                // tool change and wipe-tower purge whether anything prints with it or not
                // (Print::_make_wipe_tower plans one per id; GCode.cpp changes tool before it
                // looks for extrusions).
                std::vector<int> image_row_wall_ids;
                bool             image_row_wall = false;
                if (something_nonoverriddable && extruder_override == 0 && m_num_physical > 0 &&
                    image_row_wall_configured_virtual_id(object, region) != 0 && object.model_object() != nullptr &&
                    object.model_object()->get_model() != nullptr) {
                    ImageRowWallContext wall_ctx;
                    // Phase 5b: layer stripes keep the whole wall on the row's per-layer
                    // filament, which the ordinary branch below registers (resolve_mixed()).
                    if (image_row_wall_context_for_region(object, region, float(layerm->flow(frExternalPerimeter).width()),
                                                          wall_ctx, layerCount, float(layer->print_z), float(layer->height)) &&
                        wall_ctx.wall_method != IMAGE_FILL_WALL_STRIPES) {
                        image_row_wall = true;
                        const ImageAssetStore &assets = object.model_object()->get_model()->image_assets;
                        auto add_id = [&image_row_wall_ids](int id) {
                            if (id > 0 && std::find(image_row_wall_ids.begin(), image_row_wall_ids.end(), id) == image_row_wall_ids.end())
                                image_row_wall_ids.push_back(id);
                        };
                        // Mirrors GCode.cpp's dispatch: each island collection's children are
                        // either a claimed wall (split into runs) or printed whole with the
                        // part's own filament.
                        for (const ExtrusionEntity *island : layerm->perimeters.entities) {
                            const auto *island_coll = dynamic_cast<const ExtrusionEntityCollection *>(island);
                            if (island_coll == nullptr) {
                                add_id(wall_ctx.base_filament);
                                continue;
                            }
                            for (const ExtrusionEntity *e : island_coll->entities) {
                                if (e != nullptr && image_row_wall_entity_is_claimed(*e, wall_ctx.split_first_inner) && ! layer->borders_resin_well(*e)) {
                                    for (int id : image_row_wall_entity_filaments(assets, wall_ctx, *e, layer->print_z, layer))
                                        add_id(id);
                                } else {
                                    add_id(wall_ctx.base_filament);
                                }
                            }
                        }
                    }
                }

                if (something_nonoverriddable && image_row_wall) {
                    for (int id : image_row_wall_ids) {
                        layer_tools.extruders.emplace_back(unsigned(id));
                        if (layerCount == 0 &&
                            std::find(firstLayerExtruders.begin(), firstLayerExtruders.end(), id) == firstLayerExtruders.end())
                            firstLayerExtruders.emplace_back(id);
                    }
                } else if (something_nonoverriddable){
                    const unsigned int configured_wall = (extruder_override == 0) ? region.config().wall_filament.value : extruder_override;
                    unsigned int       wall_ext        = resolve_mixed(configured_wall, layerCount, float(layer->print_z), float(layer->height), &object);
                    const unsigned int grouped_id =
                        grouped_manual_pattern_mixed_filament_id_for_layer(layer_tools, configured_wall);
                    if (grouped_id != 0) {
                        const std::vector<unsigned int> ordered =
                            m_mixed_mgr->ordered_perimeter_extruders(grouped_id,
                                                                     m_num_physical,
                                                                     layerCount,
                                                                     float(layer->print_z),
                                                                     float(layer->height));
                        if (!ordered.empty()) {
                            if (ordered.size() >= 2)
                                layer_tools.preserve_extruder_order = true;
                            for (unsigned int extruder_id : ordered) {
                                layer_tools.extruders.emplace_back(extruder_id);
                                if (layerCount == 0 &&
                                    std::find(firstLayerExtruders.begin(), firstLayerExtruders.end(), int(extruder_id)) == firstLayerExtruders.end())
                                    firstLayerExtruders.emplace_back(int(extruder_id));
                            }
                        } else {
                            layer_tools.extruders.emplace_back(wall_ext);
                            if (layerCount == 0)
                                firstLayerExtruders.emplace_back(wall_ext);
                        }
                    } else {
                        layer_tools.extruders.emplace_back(wall_ext);
                        if (layerCount == 0)
                            firstLayerExtruders.emplace_back(wall_ext);
                    }

                    // (Phase 4 registered an image-row wall's whole candidate list here. Phase 5a
                    // registers the filaments the runs actually use, in the branch above.)

                    // Ultra: outer walls may use their own filament
                    if (extruder_override == 0 && region.config().outer_wall_filament.value > 0) {
                        const unsigned int outer_ext = resolve_mixed(unsigned(region.config().outer_wall_filament.value),
                                                                     layerCount, float(layer->print_z), float(layer->height), &object);
                        layer_tools.extruders.emplace_back(outer_ext);
                        if (layerCount == 0)
                            firstLayerExtruders.emplace_back(outer_ext);
                    }
                }

                layer_tools.has_object = true;
            }

            bool has_sparse_infill = false;
            bool has_solid_infill  = false;
            // EdgeSlicer surface filaments: the top / bottom skins (and ironing) of this region on this layer.
            bool has_top_surface    = false;
            bool has_bottom_surface = false;
            bool has_ironing        = false; // with an ironing filament of its own
            bool something_nonoverriddable = false;
            for (const ExtrusionEntity *ee : layerm->fills.entities) {
                // fill represents infill extrusions of a single island.
                const auto *fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                ExtrusionRole role = fill->entities.empty() ? erNone : fill->entities.front()->role();

                // Phase 3 (image row): Fill.cpp's split_top_infill_by_image_row() already tagged
                // this collection with the ONE physical filament every entity inside it prints
                // with (image_row_extruder_1based; 0 for every collection in every print that
                // does not use the feature). Register that id directly and skip the
                // has_solid_infill/has_sparse_infill bucket below for this collection: that
                // bucket would otherwise register the ROW's un-split resolve() fallback (a
                // gradient-cycle single id, see MixedFilamentManager::resolve()) instead of - or
                // in addition to - the id this collection actually prints with, and could miss a
                // physical id the fallback's own per-layer cycle never visits on this layer.
                if (fill->image_row_extruder_1based != 0) {
                    layer_tools.extruders.emplace_back(resolve_mixed(fill->image_row_extruder_1based,
                                                                      layerCount, float(layer->print_z),
                                                                      float(layer->height), &object));
                    layer_tools.has_object = true;
                    continue;
                }

                // EdgeSlicer, light wall protection: the band needs the walls' filament on this layer even where flushing
                // into objects leaves the walls to other filaments. The G-code asks the same LayerTools::wall_filament().
                if (fill->light_wall_band) {
                    layer_tools.extruders.emplace_back(layer_tools.wall_filament(region) + 1);
                    layer_tools.has_object = true;
                    continue;
                }

                // Wave A fix-wave / I-3 (.superpowers/sdd/2026-08-31-paint-depth/wave-a-review.md):
                // bucket through the SAME fill_filament_source resolution GCode.cpp's emission
                // uses (single source of truth), instead of a second, independently-drifted copy
                // of the same role rule. Gap fill now emits with wall_filament (PrintRegion.cpp),
                // and the perimeters loop above already registers wall_ext for this region - so a
                // gap-fill-only collection must contribute NOTHING here, not sparse_infill_filament,
                // or the layer's computed extruder set disagrees with what is actually emitted
                // (a spurious tool change / wipe-tower purge for an extruder nothing prints with).
                if (role != erNone) {
                    switch (fill_filament_source(region.config(), *fill)) {
                    case FillFilamentSource::Wall:        break; // covered by the perimeters loop above
                    case FillFilamentSource::SolidInfill: has_solid_infill  = true; break;
                    case FillFilamentSource::TopSurface:    has_top_surface    = true; break;
                    case FillFilamentSource::BottomSurface: has_bottom_surface = true; break;
                    case FillFilamentSource::Ironing:       has_ironing        = true; break;
                    case FillFilamentSource::SparseInfill:
                    default:                              has_sparse_infill = true; break;
                    }
                }

                if (m_print_config_ptr && m_flush_into_extrusions) {
                    if (! layer_tools.wiping_extrusions().is_overriddable_and_mark(*fill, *m_print_config_ptr, object, region))
                        something_nonoverriddable = true;
                }
            }

            if (something_nonoverriddable || !m_print_config_ptr || !m_flush_into_extrusions) {
            	if (extruder_override == 0) {
	                if (has_solid_infill) {
		                    layer_tools.extruders.emplace_back(layer_tools.solid_infill_filament(region) + 1);
	                }
	                if (has_sparse_infill) {
		                    layer_tools.extruders.emplace_back(layer_tools.sparse_infill_filament(region) + 1);
	                }
	                if (has_top_surface)
	                    layer_tools.extruders.emplace_back(layer_tools.top_surface_filament(region) + 1);
	                if (has_bottom_surface)
	                    layer_tools.extruders.emplace_back(layer_tools.bottom_surface_filament(region) + 1);
	                if (has_ironing)
	                    layer_tools.extruders.emplace_back(layer_tools.ironing_filament(region) + 1);
            	} else if (has_solid_infill || has_sparse_infill || has_top_surface || has_bottom_surface || has_ironing) {
            		layer_tools.extruders.emplace_back(resolve_mixed(extruder_override,
                                                                      layerCount,
                                                                      float(layer->print_z),
                                                                      float(layer->height),
                                                                      &object));
            	}
            }
            if (has_solid_infill || has_sparse_infill || has_top_surface || has_bottom_surface || has_ironing)
                layer_tools.has_object = true;
        }
        layerCount++;
    }

    sort_remove_duplicates(firstLayerExtruders);
    const_cast<PrintObject&>(object).object_first_layer_wall_extruders = firstLayerExtruders;

    // Orca #17655: a chosen brim filament prints the brim on the object's first layer, even when it prints
    // nothing else there (1-based, like the rest of this collection phase). Print::validate() rejects a mixed slot.
    if (const int brim_filament = object.config().brim_filament_id.value;
        brim_filament > 0 && size_t(brim_filament) <= object.print()->config().filament_diameter.size() &&
        object.has_brim() && !object.layers().empty())
        this->tools_for_layer(object.layers().front()->print_z).extruders.push_back(unsigned(brim_filament));

    if (m_collect_object_filaments != nullptr)
        for (size_t i = 0; i < m_layer_tools.size() && i < shared_pass_sizes.size(); ++i)
            for (size_t k = shared_pass_sizes[i]; k < m_layer_tools[i].extruders.size(); ++k)
                if (const unsigned int e = m_layer_tools[i].extruders[k]; e > 0)
                    m_collect_object_filaments->emplace_back(e - 1);
    for (auto& layer : m_layer_tools) {
        if (layer.preserve_extruder_order)
            remove_duplicates_preserve_order(layer.extruders);
        else
            sort_remove_duplicates(layer.extruders);

        // make sure that there are some tools for each object layer (e.g. tall wiping object will result in empty extruders vector)
        if (layer.extruders.empty() && layer.has_object)
            layer.extruders.emplace_back(0); // 0="dontcare" extruder - it will be taken care of in reorder_extruders

        // Reset per-object context now that this object's collection is done.
        layer.current_object = nullptr;
    }
}

// Reorder extruders to minimize layer changes.
void ToolOrdering::reorder_extruders(unsigned int last_extruder_id)
{
    if (m_layer_tools.empty())
        return;

    if (last_extruder_id == (unsigned int)-1) {
        // The initial print extruder has not been decided yet.
        // Initialize the last_extruder_id with the first non-zero extruder id used for the print.
        last_extruder_id = 0;
        for (size_t i = 0; i < m_layer_tools.size() && last_extruder_id == 0; ++ i) {
            const LayerTools &lt = m_layer_tools[i];
            for (unsigned int extruder_id : lt.extruders)
                if (extruder_id > 0) {
                    last_extruder_id = extruder_id;
                    break;
                }
        }
        if (last_extruder_id == 0)
            // Nothing to extrude.
            return;
    } else
        // 1 based index
        ++ last_extruder_id;

    for (LayerTools &lt : m_layer_tools) {
        if (lt.extruders.empty())
            continue;
        // Drop the "don't care" extruder, the "don't care" region will be merged with the next one.
        drop_any_filament(lt.extruders);
        if (lt.extruders.front() == 0)
            lt.extruders.front() = last_extruder_id;
        else {
            if (lt.preserve_extruder_order) {
                last_extruder_id = lt.extruders.back();
                continue;
            }
            // Default: start with the last used extruder to minimize tool changes. Cyclic skips this
            // so each layer keeps a fixed sequence (applied later in get_custom_seq).
            if (use_default_toolchange_ordering(toolordering_print_config(m_print_config_ptr, m_print_object_ptr)))
                rotate_last_extruder_to_front(lt.extruders, last_extruder_id);

            if (lt == m_layer_tools[0]) {
                // On first layer with wipe tower, prefer a soluble extruder
                // at the beginning, so it is not wiped on the first layer.
                if (m_print_config_ptr && m_print_config_ptr->enable_prime_tower) {
                    for (size_t i = 0; i<lt.extruders.size(); ++i)
                        if (m_print_config_ptr->filament_soluble.get_at(lt.extruders[i]-1)) { // 1-based...
                            std::swap(lt.extruders[i], lt.extruders.front());
                            break;
                        }
                }

                // Then, if we specified the tool order, apply it now
                apply_first_layer_order(m_print_full_config, lt.extruders);
            }
        }
        last_extruder_id = lt.extruders.back();
    }

    // Reindex the extruders, so they are zero based, not 1 based.
    for (LayerTools &lt : m_layer_tools)
        for (unsigned int &extruder_id : lt.extruders) {
            assert(extruder_id > 0);
            -- extruder_id;
        }

    // reorder the extruders for minimum flush volume
    reorder_extruders_for_minimum_flush_volume();
}

// BBS
void ToolOrdering::reorder_extruders(std::vector<unsigned int> tool_order_layer0)
{
    if (m_layer_tools.empty())
        return;

    if (tool_order_layer0.empty())
        return;

    // Reorder the extruders of first layer
    {
        LayerTools& lt = m_layer_tools[0];
        if (!lt.preserve_extruder_order) {
            std::vector<unsigned int> layer0_extruders = lt.extruders;
            lt.extruders.clear();
            for (unsigned int extruder_id : tool_order_layer0) {
                auto iter = std::find(layer0_extruders.begin(), layer0_extruders.end(), extruder_id);
                if (iter != layer0_extruders.end()) {
                    lt.extruders.push_back(extruder_id);
                    *iter = (unsigned int)-1;
                }
            }

            for (unsigned int extruder_id : layer0_extruders) {
                if (extruder_id == 0)
                    continue;

                if (extruder_id != (unsigned int)-1)
                    lt.extruders.push_back(extruder_id);
            }

            // All extruders are zero (a raft or support that takes any filament). tool_order_layer0 holds the configured wall
            // filaments, so a mixed one is resolved to the filament it prints the object's first layer with.
            if (lt.extruders.empty()) {
                lt.extruders.push_back(first_layer_wall_filament(tool_order_layer0[0]));
            }
        } else
            drop_any_filament(lt.extruders); // the order is kept (a mixed filament with a pattern per wall)
    }

    int last_extruder_id = m_layer_tools[0].extruders.back();
    for (int i = 1; i < m_layer_tools.size(); i++) {
        LayerTools& lt = m_layer_tools[i];

        if (lt.extruders.empty())
            continue;
        // Drop the "don't care" extruder, the "don't care" region will be merged with the next one.
        drop_any_filament(lt.extruders);
        if (lt.extruders.front() == 0)
            lt.extruders.front() = last_extruder_id;
        else {
            if (lt.preserve_extruder_order) {
                last_extruder_id = lt.extruders.back();
                continue;
            }
            // Default: start with the last used extruder to minimize tool changes. Cyclic skips this
            // so each layer keeps a fixed sequence (applied later in get_custom_seq).
            if (use_default_toolchange_ordering(toolordering_print_config(m_print_config_ptr, m_print_object_ptr)))
                rotate_last_extruder_to_front(lt.extruders, last_extruder_id);
        }
        last_extruder_id = lt.extruders.back();
    }

    // Reindex the extruders, so they are zero based, not 1 based.
    for (LayerTools& lt : m_layer_tools)
        for (unsigned int& extruder_id : lt.extruders) {
            assert(extruder_id > 0);
            --extruder_id;
        }

    // reorder the extruders for minimum flush volume
    reorder_extruders_for_minimum_flush_volume();
}

void ToolOrdering::fill_wipe_tower_partitions(const PrintConfig &config, coordf_t object_bottom_z, coordf_t max_layer_height)
{
    if (m_layer_tools.empty())
        return;

    // Count the minimum number of tool changes per layer.
    size_t last_extruder = size_t(-1);
    for (LayerTools &lt : m_layer_tools) {
        lt.wipe_tower_partitions = lt.extruders.size();
        if (! lt.extruders.empty()) {
            if (last_extruder == size_t(-1) || last_extruder == lt.extruders.front())
                // The first extruder on this layer is equal to the current one, no need to do an initial tool change.
                -- lt.wipe_tower_partitions;
            last_extruder = lt.extruders.back();
        }
    }

    // Propagate the wipe tower partitions down to support the upper partitions by the lower partitions.
    for (int i = int(m_layer_tools.size()) - 2; i >= 0; -- i)
        m_layer_tools[i].wipe_tower_partitions = std::max(m_layer_tools[i + 1].wipe_tower_partitions, m_layer_tools[i].wipe_tower_partitions);

    //FIXME this is a hack to get the ball rolling.
    // Edge (consistent layer time PR 4): the time tower is on every object layer too, as for smooth timelapse.
    const bool every_layer = config.timelapse_type == TimelapseType::tlSmooth || (m_print != nullptr && m_print->consistent_layer_time_tower());
    for (LayerTools &lt : m_layer_tools)
        lt.has_wipe_tower = (lt.has_object && (every_layer || lt.wipe_tower_partitions > 0))
            || lt.print_z < object_bottom_z + EPSILON;

    // Test for a raft, insert additional wipe tower layer to fill in the raft separation gap.
    for (size_t i = 0; i + 1 < m_layer_tools.size(); ++ i) {
        const LayerTools &lt      = m_layer_tools[i];
        const LayerTools &lt_next = m_layer_tools[i + 1];
        if (lt.print_z < object_bottom_z + EPSILON && lt_next.print_z >= object_bottom_z + EPSILON) {
            // lt is the last raft layer. Find the 1st object layer.
            size_t j = i + 1;
            for (; j < m_layer_tools.size() && ! m_layer_tools[j].has_wipe_tower; ++ j);
            if (j < m_layer_tools.size()) {
                const LayerTools &lt_object = m_layer_tools[j];
                coordf_t gap = lt_object.print_z - lt.print_z;
                assert(gap > 0.f);
                if (gap > max_layer_height + EPSILON) {
                    // Insert one additional wipe tower layer between lh.print_z and lt_object.print_z.
                    LayerTools lt_new(0.5f * (lt.print_z + lt_object.print_z));
                    // Find the 1st layer above lt_new.
                    for (j = i + 1; j < m_layer_tools.size() && m_layer_tools[j].print_z < lt_new.print_z - EPSILON; ++ j);
                    if (j < m_layer_tools.size() && std::abs(m_layer_tools[j].print_z - lt_new.print_z) < EPSILON) {
						m_layer_tools[j].has_wipe_tower = true;
					} else if (j < m_layer_tools.size() && ! m_layer_tools[j].extruders.empty()) {
                        // The layer right above the inserted one may carry no extruders, e.g. when
                        // support generation was toggled off after a slice that had it enabled: the
                        // layer plan for the raft gap then contains no extrusions for some layers.
                        // lt_next.extruders.front() would dereference a null begin() and crash.
                        LayerTools &lt_extra = *m_layer_tools.insert(m_layer_tools.begin() + j, lt_new);
                        //LayerTools &lt_prev  = m_layer_tools[j];
                        LayerTools &lt_next  = m_layer_tools[j + 1];
                        assert(! m_layer_tools[j - 1].extruders.empty() && ! lt_next.extruders.empty());
                        // FIXME: Following assert tripped when running combine_infill.t. I decided to comment it out for now.
                        // If it is a bug, it's likely not critical, because this code is unchanged for a long time. It might
                        // still be worth looking into it more and decide if it is a bug or an obsolete assert.
                        //assert(lt_prev.extruders.back() == lt_next.extruders.front());
                        lt_extra.has_wipe_tower = true;
                        lt_extra.extruders.push_back(lt_next.extruders.front());
                        lt_extra.wipe_tower_partitions = lt_next.wipe_tower_partitions;
                    }
                }
            }
            break;
        }
    }

    // If the model contains empty layers (such as https://github.com/prusa3d/Slic3r/issues/1266), there might be layers
    // that were not marked as has_wipe_tower, even when they should have been. This produces a crash with soluble supports
    // and maybe other problems. We will therefore go through layer_tools and detect and fix this.
    // So, if there is a non-object layer starting with different extruder than the last one ended with (or containing more than one extruder),
    // we'll mark it with has_wipe tower.
    // Only the layers that print are walked: a layer without a tool (the support's Z gap below a part, or between two
    // slabs of a coarser support nozzle, where nothing else prints) keeps the tool of the layer before it. Such a layer
    // used to end this pass, so above it a layer of support alone could change tools without a tower layer. The tower was
    // then planned from a tool that was no longer loaded, and the object above printed with the support's tool.
    // Nor does a layer without a tool get a tower layer here: the G-code skips it, and the tower would miss that layer.
    std::vector<size_t> printing;
    printing.reserve(m_layer_tools.size());
    for (size_t i = 0; i < m_layer_tools.size(); ++ i)
        if (! m_layer_tools[i].extruders.empty())
            printing.push_back(i);
    for (size_t i = 0; i + 1 < printing.size(); ++ i) {
        const LayerTools &lt      = m_layer_tools[printing[i]];
        LayerTools       &lt_next = m_layer_tools[printing[i + 1]];
        if (!lt_next.has_wipe_tower && (lt_next.extruders.front() != lt.extruders.back() || lt_next.extruders.size() > 1))
            lt_next.has_wipe_tower = true;
        // We should also check that the next wipe tower layer is no further than max_layer_height:
        // Only up to the tower's top (the last layer with wipe_tower_partitions > 0, which propagate
        // downwards). Above it no tower layer follows, the tower plans nothing there, and a layer
        // marked anyway waits for tower work that never comes (an i3 Bambu printer then took no
        // timelapse photo on it).
        size_t j = i + 1;
        double last_wipe_tower_print_z = lt_next.print_z;
        while (++ j + 1 < printing.size() && !m_layer_tools[printing[j]].has_wipe_tower && m_layer_tools[printing[j]].wipe_tower_partitions > 0)
            if (m_layer_tools[printing[j + 1]].print_z - last_wipe_tower_print_z > max_layer_height + EPSILON) {
                m_layer_tools[printing[j]].has_wipe_tower = true;
                last_wipe_tower_print_z = m_layer_tools[printing[j]].print_z;
            }
    }

    // Calculate the wipe_tower_layer_height values. Precise Z height ends each object at its exact
    // top, so another object's layers can sit above these by less than the printer's minimum layer
    // height. A tower layer that thin cannot be printed, and a purge sized for it runs up to hundreds
    // of mm long, so it joins the tower layer below. The floor matches the towers' own WT_EPSILON
    // merge, which would otherwise size the joined tool changes with the sliver's height. The EPSILON
    // margin keeps layers sliced at exactly the minimum height, whose sums round below it, apart.
    //
    // The gap is measured from the tower layer below, as in Orca #17204: that is the height the
    // joined purges print at, so a run of joined layers can never add up to more than the minimum.
    // Layers without a tower (support-only layers between object layers) do not move it.
    const double min_tower_layer_height = std::max(calc_min_layer_height(config), 1e-3);
    // Mixed layer heights with a prime tower (design_mixed_layer_heights_tower.md 3.1): the tower follows the finest
    // object's layers. Another object's layer closer than that to the tower layer below joins it (its tool changes purge
    // there, at that layer's Z and height), unless the tower layer after it would then be thicker than the nozzle's
    // maximum (max_layer_height). A gap under the minimum layer height joins whatever the cap says. Off (0) on every
    // plate whose objects share one layer height, which keeps exactly the rule above.
    // On fixed layer heights the threshold is plate-wide: above a short fine object it stays that object's height, so two
    // coarser objects left above it still join on gaps under it (tower layers then between the finest and the coarsest
    // height, within the floor and the cap). Over a variable layer height profile (PR 3) it is local: the thinnest layer
    // of the objects printing a layer that spans the Z (m_mixed_layering.local).
    // The rule itself is mixed_layering_tower_joins(), which the pre-slice estimate replays (WipeTowerEstimate.cpp), with
    // the floor and cap of mixed_layering_tower_params(): the same values as min_tower_layer_height and max_layer_height
    // here, from the same functions.
    const bool   mixed_layering          = m_mixed_layering.on();
    MixedLayeringTowerLadder mixed_ladder;
    if (mixed_layering) {
        assert(m_mixed_layering.min_tower_height == min_tower_layer_height);
        assert(m_mixed_layering.max_layer_height == max_layer_height);
        // The layers with a tower layer, with the tool changes each makes (from the filament loaded before it).
        std::vector<MixedLayeringTowerLayer> tower_layers;
        unsigned int                         loaded = (unsigned int) -1;
        for (const LayerTools &lt : m_layer_tools) {
            std::vector<MixedLayeringToolChange> tool_changes;
            for (const unsigned int extruder : lt.extruders) {
                if (loaded != (unsigned int) -1 && extruder != loaded)
                    tool_changes.push_back({loaded, extruder});
                loaded = extruder;
            }
            if (lt.has_wipe_tower)
                tower_layers.push_back({lt.print_z, ! lt.extruders.empty(), tool_changes.size(), std::move(tool_changes)});
        }
        mixed_ladder = mixed_layering_tower_ladder(tower_layers, m_mixed_layering);
    }
    size_t       mixed_idx               = 0;
    coordf_t     wipe_tower_print_z_last = 0.;
    // The layer that finishes the current tower layer, and whether any layer of it changes tools.
    LayerTools  *tower_layer_end         = nullptr;
    bool         tower_layer_changes     = false;
    unsigned int current_extruder        = (unsigned int) -1;
    for (LayerTools &lt : m_layer_tools) {
        lt.wipe_tower_layer_ends = true;
        // The G-code takes one tower result per tool change, so a layer that changes tools always
        // takes one; a layer that does not takes one only when it finishes the tower layer.
        const bool changes = ! lt.extruders.empty() &&
            (current_extruder == (unsigned int) -1 || lt.extruders.size() > 1 || lt.extruders.front() != current_extruder);
        if (! lt.extruders.empty())
            current_extruder = lt.extruders.back();
        if (! lt.has_wipe_tower)
            continue;
        // Only a layer that prints joins, so the tower layer is always finished by a printing layer.
        // Mixed layering: the joins, tower Zs and heights are the ladder's (the same arithmetic as below).
        const size_t mixed_i = mixed_layering ? mixed_idx++ : 0;
        const bool join = mixed_layering ?
            mixed_ladder.joins[mixed_i] != 0 :
            tower_layer_end != nullptr && ! lt.extruders.empty() && lt.print_z - wipe_tower_print_z_last + EPSILON < min_tower_layer_height;
        if (join) {
            lt.wipe_tower_print_z      = tower_layer_end->wipe_tower_print_z;
            lt.wipe_tower_layer_height = tower_layer_end->wipe_tower_layer_height;
            assert(! mixed_layering || lt.wipe_tower_print_z == mixed_ladder.tower_z[mixed_i]);
            // The finish rides on the last tool change of the joined layers, as it does on its own
            // layer: one that takes over after the last result is gone has nothing left to print.
            if (changes || ! tower_layer_changes) {
                tower_layer_end->wipe_tower_layer_ends = false;
                tower_layer_end                        = &lt;
            } else
                lt.wipe_tower_layer_ends = false;
            tower_layer_changes |= changes;
        } else {
            lt.wipe_tower_print_z      = mixed_layering ? mixed_ladder.tower_z[mixed_i] : lt.print_z;
            lt.wipe_tower_layer_height = mixed_layering ? mixed_ladder.tower_height[mixed_i] : lt.print_z - wipe_tower_print_z_last;
            wipe_tower_print_z_last    = lt.print_z;
            tower_layer_end            = &lt;
            tower_layer_changes        = changes;
        }
    }
}

// H2 preload (preload_all_filaments): the layer-1 ordering rule. See ToolOrdering.hpp for the
// contract and apply_preload_all_filaments() below for why this shape keeps the M620 O<n> /
// filament_sequence.json / optimal_assignment bookkeeping consistent by construction.
std::vector<unsigned int> preload_first_layer_tool_order(const std::vector<unsigned int> &layer0_extruders,
                                                         const std::vector<unsigned int> &used_filaments,
                                                         const std::function<int(unsigned int)> &extruder_of_filament)
{
    if (layer0_extruders.empty())
        return layer0_extruders;

    std::vector<unsigned int> missing;
    for (unsigned int e : used_filaments)
        if (std::find(layer0_extruders.begin(), layer0_extruders.end(), e) == layer0_extruders.end())
            missing.emplace_back(e);
    sort_remove_duplicates(missing);
    if (missing.empty())
        return layer0_extruders;   // layer 1 already touches every filament: nothing to preload.

    auto extruder_of = [&extruder_of_filament](unsigned int filament) -> int {
        if (!extruder_of_filament)
            return 0;
        const int e = extruder_of_filament(filament);
        return e < 0 ? 0 : e;
    };
    const int first_real_extruder = extruder_of(layer0_extruders.front());
    std::stable_sort(missing.begin(), missing.end(), [&](unsigned int a, unsigned int b) {
        const int ea = extruder_of(a), eb = extruder_of(b);
        if (ea != eb) {
            // The group layer 1 starts on goes last; the rest keep ascending extruder order.
            const bool a_last = (ea == first_real_extruder), b_last = (eb == first_real_extruder);
            if (a_last != b_last)
                return b_last;
            return ea < eb;
        }
        return a < b;
    });

    std::vector<unsigned int> out = std::move(missing);
    out.insert(out.end(), layer0_extruders.begin(), layer0_extruders.end());
    return out;
}

// H2 preload (preload_all_filaments). Owner's design: "trick it into auto-loading by including all
// colors on the first layer of the prime tower". Every filament the plate uses that layer 1 does not
// already print is PREPENDED to layer 1's tool sequence, so Print::_make_wipe_tower plans a real
// toolchange for each one (normal flush volume from flush_volumes_matrix * flush_multiplier) and
// GCode::WipeTowerIntegration::append_tcr emits the normal change_filament_gcode - which is why the
// M620 O<n> counter, filament_sequence.json / nozzle_sequence, optimal_assignment and the H2C rack
// interlock blocks all stay consistent by construction: nothing here is special-cased, these are
// ordinary tower toolchanges that happen to sit on layer 1.
//
// ORDERING RULE (layer 1):
//   [ preload-only filaments ] ++ [ layer 1's own sequence, unchanged ]
// The preload-only filaments are grouped by the physical extruder the dual-nozzle grouping assigned
// them to (so each extruder's loads are consecutive - a nozzle/rack change is never paid twice for
// the same extruder), the group belonging to layer 1's FIRST real filament comes last among the
// preload groups (so the run into the real print costs no extra extruder change), and within a group
// filaments are ascending by id (deterministic). Layer 1's own order - first_layer_print_sequence,
// the soluble-first preference, the min-area adhesion order - is never touched, so the sequence still
// ENDS on the filament layer 1 actually finishes printing with.
//
// Runs after reorder_extruders()/reorder_extruders_for_minimum_flush_volume(), so the filament->nozzle
// grouping is computed from the UNMODIFIED layer list: turning the option on cannot change the
// grouping, only what layer 1 does with it. The caller re-runs fill_wipe_tower_partitions() afterwards
// so the tower's layer-1 depth (WipeTower::plan_tower takes max over per-layer toolchanges_depth())
// accounts for the extra changes.
bool ToolOrdering::apply_preload_all_filaments()
{
    if (m_layer_tools.empty() || m_print_config_ptr == nullptr || m_print_full_config == nullptr)
        return false;
    if (!m_print_config_ptr->preload_all_filaments.value)
        return false;
    // The pre-changes purge into the prime tower; without it there is nowhere to put them.
    // Print::validate() refuses this combination up front, this is the belt-and-braces half.
    if (!m_print_config_ptr->enable_prime_tower.value)
        return false;
    // Same gate as the dual-nozzle grouping path: H2D/H2C/X2D only. Classic single-nozzle and
    // same-variant toolchanger machines (P1S/X1/U1) never enter here, so their g-code is untouched.
    {
        int extruder_count = 0;
        if (!const_cast<DynamicPrintConfig *>(m_print_full_config)->support_different_extruders(extruder_count))
            return false;
    }

    // Layer 1 == the first layer that actually prints something.
    size_t first_idx = size_t(-1);
    for (size_t i = 0; i < m_layer_tools.size(); ++i)
        if (!m_layer_tools[i].extruders.empty()) { first_idx = i; break; }
    if (first_idx == size_t(-1))
        return false;
    LayerTools &lt0 = m_layer_tools[first_idx];
    if (lt0.preserve_extruder_order)
        return false;

    // Every filament the plate uses (0-based).
    std::vector<unsigned int> used;
    for (const LayerTools &lt : m_layer_tools)
        append(used, lt.extruders);
    sort_remove_duplicates(used);

    // Group the preload-only filaments by the physical extruder the dual-nozzle grouping put them on,
    // so each extruder's loads stay together. Layer 0 is the right layer to ask: these changes happen
    // there, and append_tcr resolves the rack/nozzle ids for the same layer index.
    auto group = m_print ? m_print->get_layered_nozzle_group_result() : nullptr;
    std::vector<unsigned int> reordered = preload_first_layer_tool_order(
        lt0.extruders, used, [&group](unsigned int filament) -> int {
            return group ? group->get_extruder_id((int) filament, 0) : 0;
        });
    if (reordered.size() == lt0.extruders.size())
        return false;   // layer 1 already touches every filament: nothing to preload.
    lt0.extruders = std::move(reordered);

    {
        std::string seq;
        for (unsigned int e : lt0.extruders) seq += std::to_string(e) + " ";
        BOOST_LOG_TRIVIAL(warning) << "[H2 preload] first layer tool sequence (0-based filaments): " << seq;
    }
    return true;
}

void ToolOrdering::collect_extruder_statistics(bool prime_multi_material)
{
    m_first_printing_extruder = (unsigned int)-1;
    for (const auto &lt : m_layer_tools)
        if (! lt.extruders.empty()) {
            m_first_printing_extruder = lt.extruders.front();
            break;
        }

    m_last_printing_extruder = (unsigned int)-1;
    for (auto lt_it = m_layer_tools.rbegin(); lt_it != m_layer_tools.rend(); ++ lt_it)
        if (! lt_it->extruders.empty()) {
            m_last_printing_extruder = lt_it->extruders.back();
            break;
        }

    m_all_printing_extruders.clear();
    for (const auto &lt : m_layer_tools) {
        append(m_all_printing_extruders, lt.extruders);
        sort_remove_duplicates(m_all_printing_extruders);
    }

    // Orca #15849 (bcbb8746): record the print_z of each extruder's last LayerTools entry.
    // m_layer_tools is sorted by print_z, so the last assignment wins.
    m_last_layer_per_extruder.clear();
    // A shared tool pass layer prints up to its top member (top_z(); print_z on every other layer).
    for (const LayerTools &lt : m_layer_tools) {
        for (unsigned int ext : lt.extruders) {
            m_last_layer_per_extruder[ext] = lt.top_z();
        }
    }

    // Mixed color sublayer: a Ratio pass prints its filament inside a layer whose nominal extruder may be another one
    // (a component that never ends a layer, or keeps printing passes after its last nominal layer). Count those
    // filaments as used, up to the layer of their last pass, so the writer, the start G-code placeholders, the
    // adaptive PA tables and the "last use" heater shut-off (ooze prevention) all know them. Nothing changes without
    // a Ratio pass.
    {
        std::vector<const PrintObject *> objects;
        if (m_print != nullptr)
            for (const PrintObject *object : static_cast<const Print *>(m_print)->objects())
                objects.push_back(object);
        else if (m_print_object_ptr != nullptr)
            objects.push_back(m_print_object_ptr);
        bool added = false;
        for (const PrintObject *object : objects) {
            const std::vector<SubLayerPlan> &plans = object->local_z_sublayer_plan();
            for (const SubLayerPlan &plan : plans) {
                if (!plan.ratio_pass || plan.layer_id >= object->layer_count())
                    continue;
                const coordf_t layer_z = object->get_layer(int(plan.layer_id))->print_z;
                for (size_t e = 0; e < plan.painted_masks_by_extruder.size(); ++e) {
                    if (plan.painted_masks_by_extruder[e].empty())
                        continue;
                    const unsigned int ext = unsigned(e);
                    if (std::find(m_all_printing_extruders.begin(), m_all_printing_extruders.end(), ext) == m_all_printing_extruders.end()) {
                        m_all_printing_extruders.push_back(ext);
                        added = true;
                    }
                    auto it = m_last_layer_per_extruder.find(ext);
                    if (it == m_last_layer_per_extruder.end())
                        m_last_layer_per_extruder.emplace(ext, layer_z);
                    else
                        it->second = std::max(it->second, layer_z);
                }
            }
        }
        if (added)
            sort_remove_duplicates(m_all_printing_extruders);
    }

    if (prime_multi_material && ! m_all_printing_extruders.empty()) {
        // Reorder m_all_printing_extruders in the sequence they will be primed, the last one will be m_first_printing_extruder.
        // Then set m_first_printing_extruder to the 1st extruder primed.
        m_all_printing_extruders.erase(
            std::remove_if(m_all_printing_extruders.begin(), m_all_printing_extruders.end(),
                [ this ](const unsigned int eid) { return eid == m_first_printing_extruder; }),
            m_all_printing_extruders.end());
        m_all_printing_extruders.emplace_back(m_first_printing_extruder);
        m_first_printing_extruder = m_all_printing_extruders.front();
    }
}

// ============================================================================================
// Ultra (dual-nozzle): filament->nozzle grouping compute. Ported from Bambu Studio, scoped to
// grouping-model machines (H2D/H2C/X2D) via DynamicPrintConfig::support_different_extruders(). The
// classic single-/multi-extruder pipeline (incl. Snapmaker U1) never enters this path. Grouping inputs
// that BBS derives from geometry pre-slicing (geometric/flow unprintables, print time) are stubbed
// empty in this fork; grouping is therefore flush/color driven only. See Print::get_*_unprintable_*.
// ============================================================================================
namespace GroupReorder {

std::function<bool(int, std::vector<int>&)> create_custom_seq_function(
    const PrintConfig& print_config,
    bool include_first_layer,
    const std::vector<unsigned int>& first_layer_filaments = {})
{
    std::vector<LayerPrintSequence> other_layers_seqs = get_other_layers_print_sequence(
        print_config.other_layers_print_sequence_nums.value,
        print_config.other_layers_print_sequence.values);

    return [other_layers_seqs, include_first_layer, first_layer_filaments](int layer_idx, std::vector<int>& out_seq) -> bool {
        if (include_first_layer && layer_idx == 0 && !first_layer_filaments.empty()) {
            out_seq.resize(first_layer_filaments.size());
            std::transform(first_layer_filaments.begin(), first_layer_filaments.end(), out_seq.begin(), [](int v) { return v + 1; });
            return true;
        }
        for (size_t idx = other_layers_seqs.size() - 1; idx != size_t(-1); --idx) {
            const auto& other_layers_seq = other_layers_seqs[idx];
            if (layer_idx + 1 >= other_layers_seq.first.first && layer_idx + 1 <= other_layers_seq.first.second) {
                out_seq = other_layers_seq.second;
                return true;
            }
        }
        return false;
    };
}

// nozzle_volume_type is one value per extruder in Bambu Studio's profiles, but this fork's configs can
// carry a single value for a two-extruder machine (the H2D/H2C CONFIG_BLOCK reads
// "nozzle_volume_type = Standard"). Indexing values[1] then read past the end of the vector, and the
// garbage landed in the grouping's nozzle list (seen as filament_volume_map 1700932980 in a header).
// A missing entry is a Standard nozzle, as GCode.cpp's per-nozzle shim already assumes.
static NozzleVolumeType nozzle_volume_type_at(const PrintConfig& print_config, size_t idx)
{
    const auto& values = print_config.nozzle_volume_type.values;
    return idx < values.size() ? NozzleVolumeType(values[idx]) : NozzleVolumeType::nvtStandard;
}

// extruder_max_nozzle_count is one value per extruder, but nothing sizes it to the extruder count:
// a printer preset that does not set it (every non-Bambu profile) keeps the one-entry default, and a
// profile can write it shorter than nozzle_diameter. Reading values[idx] past the end returned heap
// garbage, which build_nozzle_list then expanded into that many nozzles - gigabytes within seconds
// (upstream's Custom MyToolChanger, five extruders). A missing or nil entry is one nozzle; the upper
// bound only keeps a corrupt value from doing the same (the H2C rack, the largest real cluster, is 6).
static int extruder_max_nozzle_count_at(const PrintConfig& print_config, size_t idx)
{
    constexpr int max_sane_count = 64;
    const auto&   values         = print_config.extruder_max_nozzle_count.values;
    if (idx >= values.size() || values[idx] == ConfigOptionIntsNullable::nil_value())
        return 1;
    return std::clamp(values[idx], 1, max_sane_count);
}

std::vector<MultiNozzleUtils::NozzleGroupInfo> build_nozzle_groups(const PrintConfig& print_config, size_t extruder_nums)
{
    std::vector<MultiNozzleUtils::NozzleGroupInfo> nozzle_groups;
    auto extruder_nozzle_counts = get_extruder_nozzle_stats(print_config.extruder_nozzle_stats.values);
    for (size_t idx = 0; idx < extruder_nums; ++idx) {
        // Per-nozzle process P4: an extruder whose rack nozzle diameters are declared (H2C) gets one group per kind
        // of rack nozzle, so the grouping result carries each nozzle's real diameter.
        std::vector<std::pair<std::string, std::pair<NozzleVolumeType, int>>> rack;
        if (rack_nozzle_groups(print_config, idx, rack)) {
            for (const auto &group : rack)
                nozzle_groups.emplace_back(group.first, group.second.first, idx, group.second.second);
            continue;
        }
        if (idx >= extruder_nozzle_counts.size() || extruder_nozzle_counts[idx].empty()) {
            nozzle_groups.emplace_back(format_diameter_to_str(print_config.nozzle_diameter.values[idx]), nozzle_volume_type_at(print_config, idx), idx,
                                       extruder_max_nozzle_count_at(print_config, idx));
        } else {
            NozzleVolumeType type = nozzle_volume_type_at(print_config, idx);
            if (type == nvtHybrid) {
                for (auto [volume_type, count] : extruder_nozzle_counts[idx])
                    nozzle_groups.emplace_back(format_diameter_to_str(print_config.nozzle_diameter.values[idx]), volume_type, idx, count);
            } else
                nozzle_groups.emplace_back(format_diameter_to_str(print_config.nozzle_diameter.values[idx]), type, idx, extruder_nozzle_counts[idx][type]);
        }
    }
    return nozzle_groups;
}

std::vector<MultiNozzleUtils::NozzleInfo> build_default_nozzle_list(const PrintConfig& print_config, size_t extruder_nums)
{
    using namespace MultiNozzleUtils;
    std::vector<NozzleInfo> nozzle_list;
    for (size_t idx = 0; idx < extruder_nums; ++idx) {
        NozzleInfo tmp;
        tmp.diameter = format_diameter_to_str(print_config.nozzle_diameter.values[idx]);
        tmp.group_id = idx;
        tmp.extruder_id = idx;
        tmp.volume_type = nozzle_volume_type_at(print_config, idx);
        nozzle_list.emplace_back(std::move(tmp));
    }
    return nozzle_list;
}

std::vector<FlushMatrix> prepare_flush_matrices(const PrintConfig& print_config)
{
    size_t extruder_nums = print_config.nozzle_diameter.values.size();
    size_t filament_nums = print_config.filament_colour.values.size();
    std::vector<FlushMatrix> nozzle_flush_mtx;
    const std::vector<double> &values = print_config.flush_volumes_matrix.values;
    // A list that is neither one filaments x filaments matrix nor one per nozzle (the command line's 4 x 4 default
    // with another filament count) is read as the G-code writer reads it: one floor(sqrt) square, its first
    // filaments x filaments entries for every nozzle. Cutting it in equal parts gave each nozzle rows out of place.
    const FlushMatrixLayout layout  = flush_matrix_layout(values.size(), extruder_nums, filament_nums);
    const bool              neither = extruder_nums > 1 && !layout.per_nozzle() && values.size() != filament_nums * filament_nums;
    for (size_t nozzle_id = 0; nozzle_id < extruder_nums; ++nozzle_id) {
        // One filaments x filaments matrix (as this fork writes two-extruder projects) is every nozzle's whole
        // matrix; Bambu Studio's one matrix per nozzle is cut per nozzle.
        std::vector<float> flush_matrix(cast<float>(get_flush_volumes_matrix(values, nozzle_id, extruder_nums, filament_nums)));
        if (neither) {
            flush_matrix.assign(filament_nums * filament_nums, 0.f);
            const size_t n = layout.filaments;
            for (size_t from = 0; from < filament_nums && from < n; ++from)
                for (size_t to = 0; to < filament_nums && to < n; ++to)
                    flush_matrix[from * filament_nums + to] = float(values[from * n + to]);
        }
        // A flush matrix shorter than filaments x filaments per nozzle (a preset written for another
        // extruder count) must not be sliced past its end below: missing entries flush nothing.
        if (flush_matrix.size() < filament_nums * filament_nums)
            flush_matrix.resize(filament_nums * filament_nums, 0.f);
        std::vector<std::vector<float>> wipe_volumes;
        for (unsigned int i = 0; i < filament_nums; ++i) {
            wipe_volumes.push_back(std::vector<float>(flush_matrix.begin() + i * filament_nums, flush_matrix.begin() + (i + 1) * filament_nums));
            // A filament never flushes into itself (the G-code writer skips f -> f). A non-zero diagonal (a project
            // whose per-nozzle list was read as one square, design_h2c_rack_nozzle_grouping.md) made the grouping
            // charge matrix[f][f] on every layer a filament has a nozzle to itself, so filaments shared a rack
            // nozzle while free ones were left. The command line zeroes its config's diagonal before slicing.
            wipe_volumes.back()[i] = 0.f;
        }
        nozzle_flush_mtx.emplace_back(wipe_volumes);
    }
    auto flush_multiplies = (effective_prime_volume_mode(print_config) == PrimeVolumeMode::pvmFast) ? print_config.flush_multiplier_fast.values : std::vector<double>{};
    flush_multiplies.resize(extruder_nums, print_config.flush_multiplier.value);
    for (size_t nozzle_id = 0; nozzle_id < extruder_nums; ++nozzle_id)
        for (auto& vec : nozzle_flush_mtx[nozzle_id])
            for (auto& v : vec)
                v *= flush_multiplies[nozzle_id];
    return nozzle_flush_mtx;
}

FilamentGroupContext build_filament_group_context(
    Print* print,
    const std::vector<std::vector<unsigned int>>& layer_filaments,
    const std::vector<std::set<int>>& physical_unprintables,
    const std::vector<std::set<int>>& geometric_unprintables,
    const std::map<int, std::set<NozzleVolumeType>>& unprintable_volumes,
    FilamentMapMode mode,
    const std::unordered_map<int, int>& nozzle_status)
{
    using namespace MultiNozzleUtils;
    using namespace FilamentGroupUtils;

    FilamentGroupContext context;

    const auto& print_config = print->config();
    const size_t filament_nums = print_config.filament_colour.values.size();
    const size_t extruder_nums = print_config.nozzle_diameter.values.size();
    bool has_multiple_nozzle = std::any_of(print_config.extruder_max_nozzle_count.values.begin(), print_config.extruder_max_nozzle_count.values.end(),
                                           [](int v) { return v > 1; });

    auto nozzle_flush_mtx = prepare_flush_matrices(print_config);
    auto nozzle_groups = build_nozzle_groups(print_config, extruder_nums);

    std::vector<std::set<int>> ext_unprintable_filaments(2);
    collect_unprintable_limits(physical_unprintables, geometric_unprintables, ext_unprintable_filaments);

    bool ignore_ext_filament = false;
    // Ultra (Phase 10): the AMS slot budget comes ONLY from the Print member (set from the live AMS). We
    // deliberately never write extruder_ams_count in this fork (the web device UI reads it), so the config
    // key is only ever empty or a stale imported-3mf value — do NOT fall back to it, or that stale value
    // could silently drive grouping. Empty member -> empty -> calc_max_group_size default (flush path).
    const std::vector<std::string>& extruder_ams_count_str = print->get_ultra_ams_count();
    auto extruder_ams_counts = get_extruder_ams_count(extruder_ams_count_str);
    std::vector<int> group_size = calc_max_group_size(extruder_ams_counts, ignore_ext_filament);

    if (print_config.has_filament_switcher) {
        int total_filaments = (int)filament_nums;
        for (auto& s : group_size)
            s = std::max(s, total_filaments);
    }

    // Bambu sends support and other non-model filaments to a Bowden extruder first (the X2D's right one).
    // extruder_type is dropped on load (PrintConfigDef::handle_legacy), so the drive comes from
    // resolved_extruder_types (flow variants PR 1, owner decision D4).
    std::vector<bool> prefer_non_model_filament(extruder_nums, false);
    const std::vector<int> extruder_types = resolved_extruder_types(print_config, extruder_nums);
    for (size_t idx = 0; idx < extruder_nums; ++idx)
        prefer_non_model_filament[idx] = (extruder_types[idx] == int(ExtruderType::etBowden));

    auto machine_filament_info = build_machine_filaments(print->get_extruder_filament_info(), extruder_ams_counts, ignore_ext_filament);

    // The grouping code walks filament_ids and indexes filament_info by the same position.
    // filament_ids is not normalized per-filament in this fork (see PrintConfig/Preset notes);
    // size it to the filament count so downstream indexing is safe. Empty ids just mean no
    // identity hint for grouping. Truncate if longer so we don't pair past the end.
    std::vector<std::string> filament_ids = print_config.filament_ids.values;
    if (filament_ids.size() != filament_nums)
        filament_ids.resize(filament_nums);
    std::vector<FilamentUsageType> filament_usage_types = print->get_filament_usage_type();

    FGMode fg_mode = mode == FilamentMapMode::fmmAutoForMatch ? FGMode::MatchMode : FGMode::FlushMode;
    context.model_info.flush_matrix = std::move(nozzle_flush_mtx);
    context.model_info.unprintable_filaments = ext_unprintable_filaments;
    context.model_info.layer_filaments = layer_filaments;
    context.model_info.filament_ids = filament_ids;
    context.model_info.unprintable_volumes = unprintable_volumes;

    // Consumers index filament_info by filament id, so it must span the filament count: a partial
    // or legacy config can leave any of these arrays short, and get_at clamps.
    context.model_info.filament_info.reserve(filament_nums);
    for (size_t idx = 0; idx < filament_nums; ++idx) {
        FilamentGroupUtils::FilamentInfo info;
        info.color      = print_config.filament_colour.get_at(idx);
        info.type       = print_config.filament_type.get_at(idx);
        info.is_support = print_config.filament_is_support.get_at(idx);
        // Ultra: usage_type is derived from object/support assignments and is sized by filament_type,
        // which can be shorter than filament_colour. Clamp or fall back rather than index past the end.
        if (idx < filament_usage_types.size())
            info.usage_type = filament_usage_types[idx];
        else
            info.usage_type = filament_usage_types.empty() ? FilamentUsageType::ModelOnly : filament_usage_types.front();
        if (idx < print_config.filament_diameter.size())
            info.diameter = float(print_config.filament_diameter.get_at(idx));
        context.model_info.filament_info.emplace_back(std::move(info));
    }

    context.speed_info.filament_print_time = print->get_filament_print_time();
    context.speed_info.group_with_time = print->config().group_algo_with_time;
    context.speed_info.filament_change_time = print->config().machine_load_filament_time + print->config().machine_unload_filament_time;
    context.speed_info.extruder_change_time = print->config().machine_switch_extruder_time;
    {
        double load_time = print->config().machine_load_filament_time;
        double unload_time = print->config().machine_unload_filament_time;
        context.speed_info.change_time_params.standard_load_time = static_cast<float>(load_time);
        context.speed_info.change_time_params.standard_unload_time = static_cast<float>(unload_time);
        context.speed_info.change_time_params.selector_load_time = static_cast<float>(load_time / 2);
        context.speed_info.change_time_params.selector_unload_time = static_cast<float>(unload_time / 2);
    }

    context.machine_info.machine_filament_info = machine_filament_info;
    context.machine_info.max_group_size = std::move(group_size);
    context.machine_info.master_extruder_id = print_config.master_extruder_id.value - 1;
    context.machine_info.prefer_non_model_filament = prefer_non_model_filament;

    context.group_info.total_filament_num = (int)(filament_nums);
    context.group_info.max_gap_threshold = 0.01;
    context.group_info.strategy = FGStrategy::BestCost;
    context.group_info.mode = fg_mode;
    context.group_info.ignore_ext_filament = ignore_ext_filament;
    context.group_info.has_filament_switcher = print_config.has_filament_switcher.value;

    // A map decided before slicing is the grouping's own: no filament asks for a nozzle type.
    if (mode == FilamentMapMode::fmmManual && !print->filament_map_decided()) {
        context.group_info.filament_volume_map = print_config.filament_volume_map.values;
        // FilamentGroup::rebuild_nozzle_unprintables indexes this with every used filament. Bambu Studio's
        // GUI keeps the project value sized to the filament count; this fork has no UI for it, so a project
        // usually carries the one-entry default and the manual grouping read past its end (undefined
        // behaviour: the same plate grouped differently from slice to slice). A filament without an entry
        // expects no particular nozzle volume type - Hybrid, as every automatic mode uses below.
        context.group_info.filament_volume_map.resize(filament_nums, (int)(NozzleVolumeType::nvtHybrid));
    } else
        context.group_info.filament_volume_map = std::vector<int>(filament_nums, (int)(NozzleVolumeType::nvtHybrid));

    // A rack machine's nozzles numbered by physical slot (Bambu Studio 2.9.x): the ids reach slice_info and the printer.
    context.nozzle_info.nozzle_list = grouping_nozzle_list(print_config, nozzle_groups);
    context.nozzle_info.extruder_nozzle_list = build_extruder_nozzle_list(context.nozzle_info.nozzle_list);

    if (context.nozzle_info.nozzle_list.empty())
        throw Slic3r::RuntimeError(std::string("No valid nozzle found. Please check nozzle count."));

    if (!nozzle_status.empty())
        context.nozzle_info.nozzle_status = nozzle_status;

    auto used_filaments = collect_sorted_used_filaments(layer_filaments);

    // add_volume_type_limits, only for single-nozzle-per-extruder dual machines
    if (!has_multiple_nozzle) {
        std::vector<std::set<int>> ext_unprintable_filaments_with_volume = ext_unprintable_filaments;
        for (auto& nozzle : context.nozzle_info.nozzle_list) {
            for (auto fil_id : used_filaments) {
                auto uv = context.model_info.unprintable_volumes[fil_id];
                // The unprintable limits are the engine's two extruders (collect_unprintable_limits).
                if (uv.count(nozzle.volume_type) && nozzle.extruder_id >= 0 && nozzle.extruder_id < (int) ext_unprintable_filaments_with_volume.size())
                    ext_unprintable_filaments_with_volume[nozzle.extruder_id].insert(fil_id);
            }
        }
        for (auto fil_id : used_filaments) {
            if (ext_unprintable_filaments_with_volume[0].count(fil_id) && ext_unprintable_filaments_with_volume[1].count(fil_id)) {
                ext_unprintable_filaments_with_volume[0].erase(fil_id);
                ext_unprintable_filaments_with_volume[1].erase(fil_id);
            }
        }
        context.model_info.unprintable_filaments = ext_unprintable_filaments_with_volume;
    }

    return context;
}

} // namespace GroupReorder

MultiNozzleUtils::LayeredNozzleGroupResult ToolOrdering::group_by_plate_map(Print *print, const std::vector<std::vector<unsigned int>> &layer_filaments)
{
    if (print == nullptr)
        return MultiNozzleUtils::LayeredNozzleGroupResult();
    const size_t extruders = print->config().nozzle_diameter.size();
    return get_recommended_filament_maps(print, layer_filaments, FilamentMapMode::fmmManual, std::vector<std::set<int>>(extruders),
                                         std::vector<std::set<int>>(extruders), std::map<int, std::set<NozzleVolumeType>>());
}

// The filament map is set before the grouping, by hand or by Print::apply() (FilamentMapDecision.hpp).
static bool map_is_held(const Print &print)
{
    const FilamentMapMode mode = print.config().filament_map_mode.value;
    return mode == FilamentMapMode::fmmManual || mode == FilamentMapMode::fmmNozzleManual || print.filament_map_decided();
}

// Bambu Studio 2.9.1 ByObjectPrintData::build (ByObjectPrintData.cpp:86-208, the branch without a dynamic
// nozzle map, which is the H3C's: one extruder): the whole plate's filaments in object print order, grouped
// by the plate's mode before the per-object tool orderings print it. The mode, the unprintable filaments,
// the rack size check and the config writes are the by-layer pass's (reorder_extruders_for_minimum_flush_volume),
// so a by-object plate is grouped as the same plate printed by layer is.
void ToolOrdering::group_print_by_object_hotends(Print *print, const std::vector<std::vector<unsigned int>> &layer_filaments)
{
    if (print == nullptr)
        return;
    std::shared_ptr<MultiNozzleUtils::LayeredNozzleGroupResult> stored;
    const std::vector<unsigned int> used_filaments = collect_sorted_used_filaments(layer_filaments);
    if (!used_filaments.empty()) {
        const PrintConfig    &print_config = print->config();
        const FilamentMapMode config_mode  = print_config.filament_map_mode.value;
        const bool            manual       = map_is_held(*print);
        const FilamentMapMode group_mode   = (!manual && print->get_ultra_force_match_mode()) ? FilamentMapMode::fmmAutoForMatch : config_mode;
        auto grouping = get_recommended_filament_maps(print, layer_filaments, group_mode, print->get_physical_unprintable_filaments(used_filaments),
                                                      print->get_geometric_unprintable_filaments(), print->get_filament_unprintable_flow(used_filaments));
        if (!grouping.get_used_filaments().empty()) {
            // Per-nozzle process P4: the geometry was cut for each filament's rack nozzle size.
            if (const std::string mismatch = check_rack_nozzle_diameters(print_config, grouping, &print->full_print_config());
                !mismatch.empty())
                throw Slic3r::SlicingError(mismatch);
            stored = std::make_shared<MultiNozzleUtils::LayeredNozzleGroupResult>(grouping);
        }
    }
    // Always replace: a result from an earlier by-layer slice of this Print must not describe this one.
    print->set_nozzle_group_result(stored);
    if (!stored)
        return;
    // The by-layer pass's writes: the 1-based filament -> extruder map into the print config (the G-code) and the
    // full config (the "; filament_map" header line), then the flow type of each filament's nozzle.
    const std::vector<int> em = stored->get_extruder_map(false);
    if (em.empty())
        return;
    const_cast<PrintConfig &>(print->config()).filament_map.values = em;
    auto &full_config = const_cast<DynamicPrintConfig &>(print->full_print_config());
    if (auto *opt = full_config.option<ConfigOptionInts>("filament_map", true))
        opt->values = em;
    if (BambuFlowSupport::apply_filament_volume_types_from_map(const_cast<PrintConfig &>(print->config())))
        full_config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = print->config().filament_volume_type.values;
    std::string map_str;
    for (int n : stored->get_nozzle_map())
        map_str += std::to_string(n) + " ";
    BOOST_LOG_TRIVIAL(warning) << "[H3C] print-by-object hotend grouping: filament->nozzle " << map_str;
}

MultiNozzleUtils::LayeredNozzleGroupResult ToolOrdering::get_recommended_filament_maps(
    Print*                                            print,
    const std::vector<std::vector<unsigned int>>&     layer_filaments,
    const FilamentMapMode                             mode,
    const std::vector<std::set<int>>&                 physical_unprintables,
    const std::vector<std::set<int>>&                 geometric_unprintables,
    const std::map<int, std::set<NozzleVolumeType>>&  unprintable_volumes,
    const std::unordered_map<int, int>&               nozzle_status,
    int64_t                                           max_work)
{
    using namespace FilamentGroupUtils;
    using namespace MultiNozzleUtils;
    using namespace GroupReorder;

    if (!print || layer_filaments.empty())
        return LayeredNozzleGroupResult();

    const auto& print_config = print->config();
    size_t filament_nums = print_config.filament_colour.values.size();
    size_t extruder_nums = print_config.nozzle_diameter.values.size();
    auto used_filaments = collect_sorted_used_filaments(layer_filaments);
    bool has_multiple_nozzle = std::any_of(print_config.extruder_max_nozzle_count.values.begin(), print_config.extruder_max_nozzle_count.values.end(),
                                           [](int v) { return v > 1; });
    bool has_multiple_extruder = extruder_nums > 1;

    auto nozzle_list = build_default_nozzle_list(print_config, extruder_nums);

    // A hand-set map made before a filament was added, or for a printer with more extruders, made whole (BambuStudio
    // indexes it unchecked with every used filament).
    auto manual_filament_map_input = [&]() {
        return complete_manual_filament_map(print->filament_map_input(), filament_nums, used_filaments, print_config.master_extruder_id.value,
                                            extruder_nums);
    };

    if (mode == FilamentMapMode::fmmManual && !has_multiple_nozzle) {
        // The map the plate asked for, not config().filament_map: an earlier pass of this slice (or the
        // previous slice) overwrote that with its computed result.
        auto manual_filament_map = manual_filament_map_input();
        std::transform(manual_filament_map.begin(), manual_filament_map.end(), manual_filament_map.begin(), [](int v) { return v - 1; });
        auto result = LayeredNozzleGroupResult::create(manual_filament_map, nozzle_list, used_filaments);
        return result ? *result : LayeredNozzleGroupResult();
    }

    ClusteringBudget budget;
    if (max_work > 0) {
        budget.timeout_ms = 0;
        budget.max_work   = max_work;
    }

    int master_extruder_id = print_config.master_extruder_id.value - 1;
    std::vector<int> ret(filament_nums, master_extruder_id);

    // The grouping engine knows two extruders (collect_unprintable_limits, the match mode's machine
    // filaments, the add_volume_type_limits pass below). DynamicPrintConfig::support_different_extruders()
    // keeps larger machines out of this path; should one get here anyway, each filament keeps its own
    // tool, as on any other toolchanger, instead of running the engine past its two extruders.
    if (extruder_nums > 2) {
        BOOST_LOG_TRIVIAL(warning) << "filament map: " << extruder_nums << " extruders, the nozzle grouping supports two; filaments keep their own tools";
        for (size_t f = 0; f < ret.size(); ++f)
            ret[f] = int(std::min(f, extruder_nums - 1));
        auto result_opt = LayeredNozzleGroupResult::create(ret, nozzle_list, used_filaments);
        return result_opt ? *result_opt : LayeredNozzleGroupResult();
    }

    if (has_multiple_extruder || has_multiple_nozzle) {
        auto context = build_filament_group_context(print, layer_filaments, physical_unprintables, geometric_unprintables, unprintable_volumes, mode, nozzle_status);
        // Rule P (owner 2026-11-22): on an automatic map the grouping decides the extruder, so a rack-pinned filament may only
        // go to an extruder that can take its pin (a nozzle of its size, or its slot's extruder); pin_rack_nozzle_diameters
        // below then puts it on such a nozzle. A no-op on a manual map, without pins and on printers without a rack.
        if (has_multiple_nozzle && mode != FilamentMapMode::fmmManual && mode != FilamentMapMode::fmmNozzleManual)
            if (const std::string error = bar_rack_pin_extruders(print_config, used_filaments, context.model_info.unprintable_filaments); !error.empty())
                throw Slic3r::SlicingError(error);

        // R3: a Nozzle Manual map is set by hand too; with rack pins it is grouped as Manual (its extruders kept), so the pins read
        // on it hold. Without pins Nozzle Manual is grouped as before (for flush), so such plates slice as they did.
        const bool hand_set = mode == FilamentMapMode::fmmManual ||
                              (mode == FilamentMapMode::fmmNozzleManual && has_multiple_nozzle && has_used_rack_pins(print_config, used_filaments));
        if (has_multiple_nozzle && hand_set) {
            const std::vector<int> manual_one_based = manual_filament_map_input();
            auto manual_filament_map = manual_one_based;
            std::transform(manual_filament_map.begin(), manual_filament_map.end(), manual_filament_map.begin(), [](int v) { return v - 1; });
            // R1: a by-object plate of an automatic map is grouped on its own map (group_by_plate_map); the filaments the pin rules
            // bar from their extruder there move, exactly as Print::group_print_by_object and the reach check move them. A no-op on a
            // map decided before the cut (the pins and the reach are in it already), on a hand-set map and without pins.
            if (rack_pins_follow_grouping(print_config)) {
                std::vector<int> one_based = print->rack_pin_map(manual_one_based);
                if (one_based.size() == manual_filament_map.size())
                    std::transform(one_based.begin(), one_based.end(), manual_filament_map.begin(), [](int v) { return v - 1; });
            }
            {
                std::string map_str, used_str;
                for (int v : manual_filament_map) map_str += std::to_string(v) + " ";
                for (auto f : used_filaments) used_str += std::to_string(f) + " ";
                BOOST_LOG_TRIVIAL(warning) << "[DualNozzle] manual grouping: filament->extruder(0-based) " << map_str << "| used " << used_str;
            }
            // calc_filament_group_for_manual_multi_nozzle indexes the map with every used filament
            // and the per-extruder unprintable list with the map value (BambuStudio does the same,
            // unchecked). complete_manual_filament_map covers every used filament and puts all of them on extruder 0 of a
            // one-extruder machine, so only a value other than left/right on a two-extruder machine is left: a group error, not a crash.
            for (auto fid : used_filaments)
                if (fid >= manual_filament_map.size() || (manual_filament_map[fid] != 0 && manual_filament_map[fid] != 1))
                    throw Slic3r::RuntimeError(std::string("Group error in manual mode. Please check nozzle count or regroup."));
            ret = calc_filament_group_for_manual_multi_nozzle(manual_filament_map, context);
        } else if (has_multiple_nozzle && mode == FilamentMapMode::fmmAutoForMatch &&
                   std::any_of(context.machine_info.machine_filament_info.begin(), context.machine_info.machine_filament_info.end(),
                               [](const auto& per_nozzle) { return !per_nozzle.empty(); })) {
            ret = calc_filament_group_for_match_multi_nozzle(context, budget);
        } else {
            // Match mode with no machine filaments to match against (project or preset asks for
            // "Auto For Match", no AMS data on this PC) used to throw out of the slice; group for
            // flush instead, which needs nothing from the printer.
            if (has_multiple_nozzle && mode == FilamentMapMode::fmmAutoForMatch)
                BOOST_LOG_TRIVIAL(warning) << "filament map: Auto For Match asked for but no AMS filament data is available; grouping for flush instead";
            FilamentGroup fg(context);
            fg.set_clustering_budget(budget);
            if (!has_multiple_nozzle)
                fg.get_custom_seq = create_custom_seq_function(print_config, false);
            ret = fg.calc_filament_group();
        }

        if (has_multiple_nozzle) {
            // Per-nozzle process P4: every filament prints with a rack nozzle of the size it was sliced for.
            pin_rack_nozzle_diameters(print_config, context.nozzle_info.nozzle_list, used_filaments, ret);
            auto result_opt = LayeredNozzleGroupResult::create(ret, context.nozzle_info.nozzle_list, used_filaments);
            if (!result_opt) return LayeredNozzleGroupResult();
            return *result_opt;
        }
    }

    auto result_opt = LayeredNozzleGroupResult::create(ret, nozzle_list, used_filaments);
    return result_opt ? *result_opt : LayeredNozzleGroupResult();
}

// The automatic map of a plate being grouped, made again for its support and brims (regroup_to_reach).
static MultiNozzleUtils::LayeredNozzleGroupResult steer_grouping_to_reach(
    Print                                            &print,
    const LayerTools                                 &first_layer,
    std::vector<ReachDemand>                          supports,
    FilamentMapMode                                   mode,
    MultiNozzleUtils::LayeredNozzleGroupResult        grouping,
    const std::vector<std::set<int>>                 &physical_unprintables,
    const std::vector<std::set<int>>                 &geometric_unprintables,
    const std::map<int, std::set<NozzleVolumeType>>  &unprintable_volumes,
    const std::function<MultiNozzleUtils::LayeredNozzleGroupResult(const std::vector<std::set<int>> &)> &regroup)
{
    const PrintConfig &config = print.config();
    // Two nozzle sizes: the lines were cut for the nozzle the map gave, so nothing here may move a filament. (Such a map is
    // decided before slicing, FilamentMapDecision.hpp; it is only grouped here when that failed.)
    if (config.nozzle_diameter.size() != 2 || std::abs(config.nozzle_diameter.get_at(0) - config.nozzle_diameter.get_at(1)) > EPSILON)
        return grouping;
    // Matched to the spools in the printer: a filament moved here could land where its spool is not.
    if (mode == FilamentMapMode::fmmAutoForMatch) {
        const auto &spools = print.get_extruder_filament_info();
        if (std::any_of(spools.begin(), spools.end(), [](const auto &nozzle) { return !nozzle.empty(); }))
            return grouping;
    }
    const std::vector<ReachDemand> brims = brim_reach_demands(print, first_layer);
    print.set_brim_reach_demands(brims);
    return regroup_to_reach(config, std::move(supports), brims, std::move(grouping), physical_unprintables, geometric_unprintables,
                            unprintable_volumes, regroup);
}

// An automatic map that leaves a brim (BrimSkirtReach.hpp) or a free support out of reach of every filament that may print
// it is made again, once, with filaments kept off the nozzles that do not reach them: those of the brim's object, or one
// that may print the support. Only then: these are wishes and not limits, because the engine drops a filament's limits
// altogether when they bar it from both nozzles (collect_unprintable_limits), so a wish among them could undo the limit its
// own walls set. Support goes before brims: out of reach it cannot be printed, while a brim is cut at export. The new map is
// kept when more support, or as much support and more brims, is within reach and nothing else is lost.
MultiNozzleUtils::LayeredNozzleGroupResult regroup_to_reach(
    const PrintConfig                                &config,
    std::vector<ReachDemand>                          supports,
    const std::vector<ReachDemand>                   &brims,
    MultiNozzleUtils::LayeredNozzleGroupResult        grouping,
    const std::vector<std::set<int>>                 &physical_unprintables,
    const std::vector<std::set<int>>                 &geometric_unprintables,
    const std::map<int, std::set<NozzleVolumeType>>  &unprintable_volumes,
    const std::function<MultiNozzleUtils::LayeredNozzleGroupResult(const std::vector<std::set<int>> &)> &regroup)
{
    if (config.nozzle_diameter.size() != 2)
        return grouping;
    const std::vector<int> before = grouping.get_extruder_map(true);
    // Support layers first, then brims.
    const auto out_of_reach = [&supports, &brims](const std::vector<int> &map) {
        std::pair<size_t, size_t> missed{ 0, 0 };
        for (const ReachDemand &demand : supports)
            missed.first += demand.met(map) ? 0 : demand.layers;
        for (const ReachDemand &demand : brims)
            missed.second += demand.met(map) ? 0 : 1;
        return missed;
    };
    const auto missed = out_of_reach(before);
    if (missed == std::pair<size_t, size_t>{ 0, 0 })
        return grouping;

    const auto barred = [&](int filament, int nozzle) {
        for (const auto *limits : { &physical_unprintables, &geometric_unprintables })
            if (size_t(nozzle) < limits->size() && (*limits)[size_t(nozzle)].count(filament) > 0)
                return true;
        return false;
    };
    // What the rack pins ask of the other filaments: a wish may not put a second nozzle size on the rack.
    std::vector<std::set<int>> kept_off_by_pins(2);
    if (const std::vector<unsigned int> used = grouping.get_used_filaments(); has_used_rack_pins(config, used)) {
        for (const auto *limits : { &physical_unprintables, &geometric_unprintables })
            for (size_t nozzle = 0; nozzle < std::min<size_t>(limits->size(), 2); ++nozzle)
                kept_off_by_pins[nozzle].insert((*limits)[nozzle].begin(), (*limits)[nozzle].end());
        if (!bar_rack_pin_extruders(config, used, kept_off_by_pins).empty())
            kept_off_by_pins.assign(2, {});
    }
    const auto tied_by_flow = [&unprintable_volumes](int filament) {
        const auto it = unprintable_volumes.find(filament);
        return it != unprintable_volumes.end() && !it->second.empty();
    };
    // Per nozzle, the filaments to keep off it. No filament is kept off both.
    std::vector<std::set<int>> kept_off(2);
    // A support needs one filament on the nozzle that reaches it. Those with the least choice go first, and one that is
    // there already stays.
    std::stable_sort(supports.begin(), supports.end(),
                     [](const ReachDemand &a, const ReachDemand &b) { return a.may_lay.size() < b.may_lay.size(); });
    for (const ReachDemand &demand : supports)
        if (demand.reached_by[0] != demand.reached_by[1]) {
            const int  off = demand.reached_by[0] ? 1 : 0;
            const auto can = [&](unsigned int filament) {
                return !barred(int(filament), 1 - off) && !tied_by_flow(int(filament)) && kept_off[size_t(1 - off)].count(int(filament)) == 0;
            };
            const auto there = [&](unsigned int filament) { return filament < before.size() && before[filament] == 1 - off; };
            if (std::any_of(demand.may_lay.begin(), demand.may_lay.end(),
                            [&](unsigned int filament) { return kept_off[size_t(off)].count(int(filament)) > 0; }))
                continue;
            // Support that cannot be printed otherwise goes before the pins' wishes.
            auto it = demand.may_lay.end();
            for (const bool heed_pins : { true, false }) {
                const auto may = [&](unsigned int filament) {
                    return can(filament) && !(heed_pins && kept_off_by_pins[size_t(1 - off)].count(int(filament)) > 0);
                };
                if (it == demand.may_lay.end())
                    it = std::find_if(demand.may_lay.begin(), demand.may_lay.end(), [&](unsigned int filament) { return there(filament) && may(filament); });
                if (it == demand.may_lay.end())
                    it = std::find_if(demand.may_lay.begin(), demand.may_lay.end(), may);
            }
            if (it != demand.may_lay.end())
                kept_off[size_t(off)].insert(int(*it));
        }
    std::vector<std::set<int>> brim_wishes(2);
    for (const ReachDemand &demand : brims)
        if (demand.reached_by[0] != demand.reached_by[1]) {
            const int off = demand.reached_by[0] ? 1 : 0;
            for (const unsigned int filament : demand.own)
                if (!barred(int(filament), 1 - off) && !tied_by_flow(int(filament)) && kept_off[size_t(1 - off)].count(int(filament)) == 0 &&
                    kept_off_by_pins[size_t(1 - off)].count(int(filament)) == 0)
                    brim_wishes[size_t(off)].insert(int(filament));
        }
    std::vector<std::set<int>> limits = geometric_unprintables;
    limits.resize(std::max<size_t>(limits.size(), 2));
    for (size_t nozzle = 0; nozzle < 2; ++nozzle) {
        limits[nozzle].insert(kept_off[nozzle].begin(), kept_off[nozzle].end());
        for (const int filament : brim_wishes[nozzle])
            if (brim_wishes[1 - nozzle].count(filament) == 0)
                limits[nozzle].insert(filament);
    }

    MultiNozzleUtils::LayeredNozzleGroupResult steered;
    try {
        steered = regroup(limits);
    } catch (const Slic3r::SlicingError &) {
        // A rack pin (bar_rack_pin_extruders) ties the filament to the other nozzle.
        return grouping;
    }
    const std::vector<int> after = steered.get_extruder_map(true);
    if (after.size() != before.size() || out_of_reach(after) >= missed)
        return grouping;
    // A map made before the cut sets the sizes itself.
    if (!automatic_map_before_cut(config, 2) && !check_rack_nozzle_diameters(config, steered).empty())
        return grouping;
    for (size_t filament = 0; filament < after.size(); ++filament)
        if (after[filament] != before[filament] && (barred(int(filament), after[filament]) || tied_by_flow(int(filament))))
            return grouping;
    const auto now = out_of_reach(after);
    BOOST_LOG_TRIVIAL(info) << "Nozzle grouping made again: out of reach were " << missed.first << " support layers and " << missed.second
                            << " brims, now " << now.first << " and " << now.second;
    return steered;
}

ToolOrdering::LayerData ToolOrdering::collect_layer_and_unprintable_data()
{
    LayerData data;
    for (auto& lt : m_layer_tools)
        data.layer_filaments.emplace_back(lt.extruders);
    data.used_filaments = collect_sorted_used_filaments(data.layer_filaments);
    // Ultra: geometric unprintables and mixed-filament expansion are not populated in this fork (stubbed).
    data.geometric_unprintables = m_print ? m_print->get_geometric_unprintable_filaments() : std::vector<std::set<int>>{};
    data.physical_unprintables = m_print ? m_print->get_physical_unprintable_filaments(data.used_filaments) : std::vector<std::set<int>>{};
    data.filament_unprintable_volumes = m_print ? m_print->get_filament_unprintable_flow(data.used_filaments) : std::map<int, std::set<NozzleVolumeType>>{};
    return data;
}

FlushOrderCacheKey make_flush_order_cache_key(const std::vector<unsigned int> &extruders,
                                              std::optional<unsigned int>      initial_extruder_id)
{
    FlushOrderCacheKey key;
    key.filaments = extruders;
    std::sort(key.filaments.begin(), key.filaments.end());
    key.filaments.erase(std::unique(key.filaments.begin(), key.filaments.end()), key.filaments.end());
    key.initial_extruder = initial_extruder_id.value_or(~0u);
    return key;
}

// Declared in ToolOrdering.hpp (exposed for unit testing).
std::vector<int> complete_manual_filament_map(std::vector<int> map, size_t filament_count, const std::vector<unsigned int>& used_filaments,
                                              int master_extruder, size_t extruder_count)
{
    size_t size = filament_count;
    for (unsigned int f : used_filaments)
        size = std::max(size, size_t(f) + 1);
    const int extruders = int(std::max<size_t>(extruder_count, 1));
    if (map.size() < size)
        map.resize(size, std::clamp(master_extruder, 1, extruders));
    if (extruders == 1)
        std::fill(map.begin(), map.end(), 1);
    return map;
}

std::vector<int> whole_filament_map(const ConfigBase &config)
{
    const auto *map = dynamic_cast<const ConfigOptionInts *>(config.option("filament_map"));
    if (map == nullptr)
        return {};
    const auto *filaments = dynamic_cast<const ConfigOptionVectorBase *>(config.option("filament_diameter"));
    const auto *nozzles   = dynamic_cast<const ConfigOptionVectorBase *>(config.option("nozzle_diameter"));
    if (filaments == nullptr || nozzles == nullptr || nozzles->size() != 2 || map->values.size() >= filaments->size())
        return map->values;
    const auto *mode     = config.option("filament_map_mode");
    const auto *sequence = config.option("print_sequence");
    const bool  manual   = mode != nullptr && (mode->getInt() == int(fmmManual) || mode->getInt() == int(fmmNozzleManual));
    if ((!manual && (sequence == nullptr || sequence->getInt() != int(PrintSequence::ByObject))) || !is_bambu_grouping_machine(config, 2))
        return map->values;
    const auto *master = config.option("master_extruder_id");
    return complete_manual_filament_map(map->values, filaments->size(), {}, master != nullptr ? master->getInt() : 1, 2);
}

// Declared in ToolOrdering.hpp (exposed for unit testing).
std::vector<unsigned int> parse_cyclic_order(const std::string& str, unsigned int number_of_extruders)
{
    std::vector<unsigned int> order;
    std::stringstream ss(str);
    std::string token;
    while (std::getline(ss, token, ',')) {
        try {
            size_t pos      = 0;
            int    filament = std::stoi(token, &pos); // stoi skips leading whitespace by itself
            // stoi stops at the first non-digit, so "2x" would parse as 2. Require the whole token to be
            // consumed (bar trailing whitespace) to drop it like any other garbage.
            if (token.find_first_not_of(" \t\r\n", pos) != std::string::npos)
                continue;
            if (filament >= 1 && (unsigned int)filament <= number_of_extruders
                && std::find(order.begin(), order.end(), (unsigned int)(filament - 1)) == order.end())
                order.emplace_back((unsigned int)(filament - 1));
        } catch (const std::exception&) {
            // Not a number, ignore it.
        }
    }
    return order;
}

std::vector<unsigned int> cyclic_order_from_customized_sequence(
    const std::vector<LayerPrintSequence>& other_layers_seqs, unsigned int filament_count)
{
    // The plate's customized "other layers print sequence" (set per plate through the filament
    // sequence UI) stores 1-based filament numbers per layer range. A cyclic layer outside every
    // customized range uses the first customized range's sequence as its base order, so a user who
    // customized the plate's filament order gets that same order from cyclic ordering without
    // duplicating it into toolchange_cyclic_order. Same validation as parse_cyclic_order: drop
    // out-of-range and duplicate entries. An empty result means "nothing customized" and leaves
    // the plain ascending order.
    for (const LayerPrintSequence& range_seq : other_layers_seqs) {
        std::vector<unsigned int> order;
        for (int filament_1based : range_seq.second) {
            if (filament_1based >= 1 && (unsigned int)filament_1based <= filament_count
                && std::find(order.begin(), order.end(), (unsigned int)(filament_1based - 1)) == order.end())
                order.emplace_back((unsigned int)(filament_1based - 1));
        }
        if (!order.empty())
            return order;
    }
    return {};
}

void apply_cyclic_order(std::vector<unsigned int>& filaments, const std::vector<unsigned int>& cyclic_order)
{
    std::sort(filaments.begin(), filaments.end());
    if (!cyclic_order.empty())
        std::stable_sort(filaments.begin(), filaments.end(), [&cyclic_order](unsigned int lhs, unsigned int rhs) {
            auto rank = [&cyclic_order](unsigned int filament) {
                return size_t(std::find(cyclic_order.begin(), cyclic_order.end(), filament) - cyclic_order.begin());
            };
            return rank(lhs) < rank(rhs);
        });
}

unsigned int cyclic_filament_count(size_t num_physical, const MixedFilamentManager *mixed_mgr, unsigned int number_of_extruders)
{
    // Physical + enabled mixed: the indices ToolOrdering already uses. Deliberately NOT the
    // flush-matrix sqrt, so a short flush_volumes_matrix cannot shrink the valid range and
    // silently drop the tail of a user sequence. Falls back to the extruder count only when
    // there is no physical count to go on at all.
    unsigned int count = (unsigned int) num_physical;
    if (mixed_mgr)
        count = (unsigned int) mixed_mgr->total_filaments(num_physical);
    if (count == 0)
        count = number_of_extruders;
    return count;
}

std::function<bool(int, std::vector<int>&)> make_cyclic_custom_seq(
    const std::vector<LayerPrintSequence>         &other_layers_seqs,
    const std::vector<std::vector<unsigned int>>  &layer_filaments,
    bool                                           use_cyclic_ordering,
    bool                                           cyclic_first_layer,
    const std::vector<unsigned int>               &cyclic_order)
{
    // other_layers_seq: the layer_idx and extruder_idx are base on 1.
    return [other_layers_seqs, layer_filaments, use_cyclic_ordering, cyclic_first_layer, cyclic_order]
           (int layer_idx, std::vector<int>& out_seq) -> bool {
        for (size_t idx = other_layers_seqs.size() - 1; idx != size_t(-1); --idx) {
            const auto &other_layers_seq = other_layers_seqs[idx];
            if (layer_idx + 1 >= other_layers_seq.first.first && layer_idx + 1 <= other_layers_seq.first.second) {
                out_seq = other_layers_seq.second;
                return true;
            }
        }

        // Skip the first layer unless the user asked for cyclic order on it, so it keeps the
        // adhesion-optimized / custom first-layer sequence.
        if (use_cyclic_ordering && layer_idx >= 0 && (layer_idx != 0 || cyclic_first_layer)
            && size_t(layer_idx) < layer_filaments.size()) {
            std::vector<unsigned int> ordered = layer_filaments[size_t(layer_idx)];
            apply_cyclic_order(ordered, cyclic_order);
            out_seq.resize(ordered.size());
            std::transform(ordered.begin(), ordered.end(), out_seq.begin(), [](auto item) { return int(item) + 1; });
            return true;
        }

        return false;
    };
}

std::vector<std::vector<unsigned int>> ToolOrdering::order_layers_by_nozzle(const PrintConfig                                 &print_config,
                                                                         const std::function<bool(int, std::vector<int> &)> &get_custom_seq,
                                                                         bool                                                grouped)
{
    if (m_print == nullptr || m_layer_tools.empty())
        return {};
    std::vector<std::vector<unsigned int>> layer_filaments;
    layer_filaments.reserve(m_layer_tools.size());
    std::set<unsigned int> used;
    for (const LayerTools &lt : m_layer_tools) {
        layer_filaments.emplace_back(lt.extruders);
        used.insert(lt.extruders.begin(), lt.extruders.end());
    }
    // The grouping this pass wrote (the Print keeps a result across slices, so only this pass's), else the plate's own
    // map (a per-nozzle matrix on a plate the grouping does not see, such as one printed object by object).
    std::shared_ptr<MultiNozzleUtils::LayeredNozzleGroupResult> grouping = grouped ? m_print->get_layered_nozzle_group_result() : nullptr;
    MultiNozzleUtils::LayeredNozzleGroupResult                  by_plate_map;
    if (!grouping) {
        by_plate_map = ToolOrdering::group_by_plate_map(m_print, layer_filaments);
        grouping     = std::make_shared<MultiNozzleUtils::LayeredNozzleGroupResult>(by_plate_map);
    }
    // Each extruder's matrix (one N x N matrix is every nozzle's), filaments x filaments. The routine keys its caches on
    // a bit per filament (fewer than 32) and indexes the matrices by filament: anything else keeps the classic solver.
    const std::vector<FlushMatrix> flush = GroupReorder::prepare_flush_matrices(print_config);
    if (flush.size() != 2)
        return {};
    for (unsigned int f : used) {
        const auto nozzle = grouping->get_nozzle_for_filament(int(f), -1);
        if (f >= 32 || !nozzle || nozzle->extruder_id < 0 || nozzle->extruder_id >= int(flush.size()) || f >= flush[size_t(nozzle->extruder_id)].size())
            return {};
    }
    // Layers whose order is not the solver's: the first layer, layers that keep their order, custom / cyclic sequences.
    auto fixed = [&](int layer, std::vector<int> &seq) {
        if (layer < 0 || size_t(layer) >= m_layer_tools.size())
            return false;
        const LayerTools &lt = m_layer_tools[size_t(layer)];
        if (lt.extruders.empty())
            return false;
        if (layer == 0 || lt.preserve_extruder_order || (get_custom_seq(layer, seq) && !seq.empty())) {
            if (layer == 0 || lt.preserve_extruder_order) {
                seq.clear();
                for (unsigned int f : lt.extruders)
                    seq.emplace_back(int(f) + 1);
            }
            return true;
        }
        return false;
    };
    std::vector<std::vector<unsigned int>> sequences;
    const std::vector<unsigned int>        used_list(used.begin(), used.end());
    const bool rack = std::any_of(print_config.extruder_max_nozzle_count.values.begin(), print_config.extruder_max_nozzle_count.values.end(),
                                  [](int count) { return count > 1; });
    if (rack) {
        // An extruder with several nozzles (the H2C rack): nozzle by nozzle, each from what it holds
        // (reorder_filaments_for_multi_nozzle_extruder, ToolOrderUtils.cpp: no look-ahead on this path).
        reorder_filaments_for_multi_nozzle_extruder(used_list, *grouping, layer_filaments, flush, fixed, &sequences);
    } else {
        // One nozzle per extruder (H2D, X2D): extruder by extruder, with the one-layer look-ahead where an extruder prints
        // five filaments or fewer on both layers (reorder_filaments_for_minimum_flush_volume, ToolOrderUtils.cpp).
        std::vector<int> extruder_of;
        extruder_of.reserve(used_list.size());
        for (unsigned int f : used_list)
            extruder_of.push_back(grouping->get_nozzle_for_filament(int(f), -1)->extruder_id);
        reorder_filaments_for_minimum_flush_volume(used_list, extruder_of, layer_filaments, flush,
                                                   std::function<bool(int, std::vector<int> &)>(fixed), &sequences);
    }
    // Every layer the solver orders must come back as the same filaments.
    if (sequences.size() != layer_filaments.size())
        return {};
    for (size_t layer = 0; layer < layer_filaments.size(); ++layer) {
        std::vector<unsigned int> a = sequences[layer], b = layer_filaments[layer];
        std::sort(a.begin(), a.end());
        std::sort(b.begin(), b.end());
        if (a != b)
            return {};
    }
    return sequences;
}

void ToolOrdering::reorder_extruders_for_minimum_flush_volume()
{
    const PrintConfig *print_config = m_print_config_ptr;
    if (!print_config && m_print_object_ptr) {
        print_config = &(m_print_object_ptr->print()->config());
    }

    if (!print_config || m_layer_tools.empty())
        return;

    // Ultra (dual-nozzle): for grouping-model machines (H2D/H2C/X2D), compute the filament->nozzle grouping
    // and store it on the Print for downstream GCode per-layer nozzle queries. Gated on
    // support_different_extruders() (distinct extruder variants) so classic single-nozzle machines and the
    // U1 toolchanger (identical variants) never enter this path. Non-sequential prints only. The classic
    // flush-reorder body below runs unchanged in all cases.
    // reorder_extruders_for_minimum_flush_volume runs more than once per slice (BBS's filament-savings
    // estimate pass + the real pass). Each call recomputes and rewrites the stored result, filament_map
    // header, and placeholder together, so the LAST call wins and the grouping-dependent outputs stay
    // mutually consistent. (Do NOT guard on the already-stored result: it persists across slices and would
    // leave a re-slice single-mapped.) The grouping is non-deterministic, so the map may vary per slice.
    // Set when the grouping below gives the plate a filament -> nozzle map this pass (H2D / H2C / X2D).
    bool grouped_this_pass = false;
    if (m_print && m_print_full_config) {
        int extruder_count = 0;
        bool is_sequential = (print_config->print_sequence == PrintSequence::ByObject) && (m_print->objects().size() > 1);
        if (!is_sequential && const_cast<DynamicPrintConfig*>(m_print_full_config)->support_different_extruders(extruder_count)) {
            // Ultra (Phase 10): force match mode from the Print flag (set when a live AMS is available) rather
            // than the config key, which we do NOT overwrite (the web device UI reads filament_map_mode).
            // A plate grouped by hand (filament_map_mode Manual from the plate config, the pre-slice
            // confirmation on a Bambu two-extruder printer) always wins over the live-AMS match mode.
            // A map decided before slicing (the nozzles differ, so the plate was cut for it) is kept the same way.
            const bool            decided     = m_print->filament_map_decided();
            const FilamentMapMode config_mode = decided ? FilamentMapMode::fmmManual : print_config->filament_map_mode.value;
            const bool            manual      = config_mode == FilamentMapMode::fmmManual || config_mode == FilamentMapMode::fmmNozzleManual;
            // Before the filaments are grouped: a filament no layer has gets no nozzle.
            if (manual)
                this->schedule_reaching_parts();
            LayerData       layer_data = collect_layer_and_unprintable_data();
            FilamentMapMode group_mode = (!manual && m_print->get_ultra_force_match_mode())
                                         ? FilamentMapMode::fmmAutoForMatch
                                         : config_mode;
            auto grouping = ToolOrdering::get_recommended_filament_maps(
                m_print, layer_data.layer_filaments, group_mode,
                layer_data.physical_unprintables, layer_data.geometric_unprintables, layer_data.filament_unprintable_volumes);
            // A brim and a support stand outside their object, so a nozzle that reaches the object need not reach them.
            if (!manual)
                grouping = steer_grouping_to_reach(*m_print, m_layer_tools.front(), this->support_reach_demands(), group_mode, std::move(grouping),
                    layer_data.physical_unprintables, layer_data.geometric_unprintables, layer_data.filament_unprintable_volumes,
                    [&](const std::vector<std::set<int>> &geometric_unprintables) {
                        return ToolOrdering::get_recommended_filament_maps(m_print, layer_data.layer_filaments, group_mode,
                            layer_data.physical_unprintables, geometric_unprintables, layer_data.filament_unprintable_volumes);
                    });
            m_print->set_nozzle_group_result(std::make_shared<MultiNozzleUtils::LayeredNozzleGroupResult>(grouping));
            grouped_this_pass = true;
            // Per-nozzle process P4: the geometry was cut for each filament's rack nozzle size; refuse a grouping
            // that would print it with another size on any layer, or on an extruder of another size or process.
            if (const std::string mismatch = check_rack_nozzle_diameters(*print_config, grouping, m_print_full_config); !mismatch.empty())
                throw Slic3r::SlicingError(mismatch);
            // Ultra (Phase 6): write the 1-based filament->extruder map into the live config so process (wipe
            // tower), the config block, and gcode all route filaments to their assigned nozzle. This is the
            // simple half of BBS's update_filament_maps_to_config; the per-nozzle filament-variant config
            // cascade is deferred (identical-variant H2D nozzles make it a near-no-op).
            {
                std::vector<int> em = grouping.get_extruder_map(false); // 1-based, per filament index
                if (!em.empty()) {
                    // em is sized to the filament count and is the authoritative per-filament map; write it
                    // unconditionally. (A >= size guard silently skipped the write when full_print_config's
                    // preset filament_map had a different length, leaving a stale header.)
                    const_cast<PrintConfig&>(m_print->config()).filament_map.values = em;
                    // Also write full_print_config: the "; filament_map = " gcode header (append_full_config)
                    // reads THIS, and the Bambu printer routes filaments to nozzles from that header.
                    if (m_print_full_config) {
                        auto* opt = const_cast<DynamicPrintConfig*>(m_print_full_config)->option<ConfigOptionInts>("filament_map", true);
                        if (opt) opt->values = em;
                    }
                    // Owner decision D2: on a dual-nozzle printer with High Flow support each filament slices
                    // the column of the nozzle its extruder carries. The grouping above is what decides the
                    // extruder (an auto-grouped filament may land on the High Flow nozzle), so the per-filament
                    // flow type follows the final map here, before the wipe tower and G-code read it.
                    if (BambuFlowSupport::apply_filament_volume_types_from_map(const_cast<PrintConfig&>(m_print->config()))) {
                        if (m_print_full_config)
                            const_cast<DynamicPrintConfig*>(m_print_full_config)->option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values =
                                m_print->config().filament_volume_type.values;
                    }
                    // Flow variants PR 1: on the X2D (left Direct Drive, right Bowden) each filament retracts with the
                    // values of the extruder the grouping put it on. A no-op on every other printer.
                    m_print->realign_printer_variants_to_filament_map(em);
                }
            }
            // Ultra (dual-nozzle): warning-level so it survives the fork's default log filter; lets a slice
            // log confirm grouping fired and show the filament->extruder assignment.
            {
                std::string map_str;
                for (int e : grouping.get_extruder_map(true)) map_str += std::to_string(e) + " ";
                BOOST_LOG_TRIVIAL(warning) << "[Ultra] nozzle grouping computed: extruders=" << extruder_count
                                           << " filament->extruder(0-based): " << map_str;
            }
        }
    }

    // The map is final now, and the order below and the tower plan see the added filaments.
    this->schedule_reaching_filaments();

    // Get wiping matrix to get number of extruders and convert vector<double> to vector<float>:
    std::vector<float> flush_matrix(cast<float>(print_config->flush_volumes_matrix.values));
    const unsigned int number_of_extruders = (unsigned int) (sqrt(flush_matrix.size()) + EPSILON);
    // Extract purging volumes for each extruder pair:
    std::vector<std::vector<float>> wipe_volumes;
    // The layers are ordered nozzle by nozzle (order_layers_by_nozzle below) where a change flushes by what the nozzle
    // taken holds: a two-extruder printer whose filaments the grouping placed this pass, or a project with one matrix per
    // nozzle.
    bool order_by_nozzle = false;
    // A single-extruder multi-material printer flushes these volumes at each change, in the prime tower or by the
    // firmware from the flush length (blobifier / ERCF / Box Turtle with purge-in-tower off). Keep Edge's per-nozzle
    // matrix and by-object / Ultra grouping path inside this branch.
    if (print_config->single_extruder_multi_material || m_wipe_tower_type1) {
        // A change flushes on the nozzle the new filament prints from, from the filament that nozzle last held, by that
        // nozzle's matrix. A single matrix (or any other length) is read as the square it always was.
        const size_t nozzle_nums = print_config->nozzle_diameter.values.size();
        const bool   per_nozzle  = flush_matrix_layout(flush_matrix.size(), nozzle_nums).per_nozzle();
        // Not on a plate printed object by object (one object included): the export orders each object with its own
        // ToolOrdering(const PrintObject&), which has no Print and keeps the classic solver, and the tower plan has to
        // print the order the export prints.
        order_by_nozzle = nozzle_nums == 2 && m_print != nullptr && print_config->print_sequence != PrintSequence::ByObject &&
                          (grouped_this_pass || per_nozzle);
        if (per_nozzle) {
            wipe_volumes = flush_matrix_for_changes(print_config->flush_volumes_matrix.values, nozzle_nums, print_config->filament_map.values);
        } else {
            for (unsigned int i = 0; i < number_of_extruders; ++i)
                wipe_volumes.push_back( std::vector<float>(flush_matrix.begin() + i * number_of_extruders,
                                                           flush_matrix.begin() + (i + 1) * number_of_extruders));
        }
    } else {
        // populate wipe_volumes with prime_volume
        for (unsigned int i = 0; i < number_of_extruders; ++i)
            wipe_volumes.push_back(std::vector<float>(number_of_extruders, print_config->prime_volume));
    }

    std::vector<LayerPrintSequence> other_layers_seqs;
    const ConfigOptionInts *other_layers_print_sequence_op = print_config->option<ConfigOptionInts>("other_layers_print_sequence");
    const ConfigOptionInt *other_layers_print_sequence_nums_op = print_config->option<ConfigOptionInt>("other_layers_print_sequence_nums");
    if (other_layers_print_sequence_op && other_layers_print_sequence_nums_op) {
        const std::vector<int> &print_sequence = other_layers_print_sequence_op->values;
        int sequence_nums = other_layers_print_sequence_nums_op->value;
        other_layers_seqs = get_other_layers_print_sequence(sequence_nums, print_sequence);
    }

    // Snapshot per-layer filament sets before this pass mutates order. Ultra grouping above only
    // writes filament_map / nozzle grouping; it does not reorder lt.extruders.
    std::vector<std::vector<unsigned int>> layer_filaments;
    layer_filaments.reserve(m_layer_tools.size());
    for (const auto &lt : m_layer_tools)
        layer_filaments.emplace_back(lt.extruders);

    const bool use_cyclic_ordering =
        (print_config->toolchange_ordering == ToolChangeOrderingType::Cyclic);

    // By default the first layer keeps its adhesion-optimized order (and any custom first layer
    // sequence); the cyclic sequence is only forced onto it when the user opts in.
    const bool cyclic_first_layer = use_cyclic_ordering && print_config->toolchange_cyclic_first_layer.value;

    // Optional user defined cyclic sequence, given as 1-based filament numbers ("3,2,1,4"). Filaments
    // missing from it keep their ascending order after the listed ones, so a partial or bogus entry
    // still yields the default cyclic order. Count is physical + enabled mixed (the indices ToolOrdering
    // already uses), not flush-matrix sqrt, so a short flush_volumes_matrix cannot shrink the valid range.
    const unsigned int filament_count = cyclic_filament_count(m_num_physical, m_mixed_mgr, number_of_extruders);

    const std::vector<unsigned int> cyclic_order =
        use_cyclic_ordering ? parse_cyclic_order(print_config->toolchange_cyclic_order.value, filament_count)
                            : std::vector<unsigned int>();

    // No explicit cyclic string: fall back to the plate's customized filament sequence (the
    // per-plate "other layers print sequence") as the cyclic base order. The explicit string
    // keeps winning, and with no customization anywhere this stays empty, so cyclic layers keep
    // the plain ascending order exactly as before.
    const std::vector<unsigned int> effective_cyclic_order =
        cyclic_order.empty() ? cyclic_order_from_customized_sequence(other_layers_seqs, filament_count)
                             : cyclic_order;

    auto get_custom_seq = make_cyclic_custom_seq(other_layers_seqs, layer_filaments,
                                                 use_cyclic_ordering, cyclic_first_layer, effective_cyclic_order);

    // Nozzle by nozzle: every layer's order at once, the first layer, layers that keep their order and custom / cyclic
    // sequences fixed. Empty where it does not apply (then the classic solver below orders the layer).
    const std::vector<std::vector<unsigned int>> nozzle_orders =
        order_by_nozzle ? order_layers_by_nozzle(*print_config, get_custom_seq, grouped_this_pass) : std::vector<std::vector<unsigned int>>();

    std::optional<unsigned int> current_extruder_id;
    for (int i = 0; i < m_layer_tools.size(); ++i) {
        LayerTools& lt = m_layer_tools[i];
        // This pass runs more than once per slice; only the custom-sequence branch below sets it.
        lt.fixed_extruder_order = false;
        if (lt.extruders.empty())
            continue;
        if (lt.preserve_extruder_order) {
            current_extruder_id = lt.extruders.back();
            continue;
        }

        std::vector<int> custom_extruder_seq;
        if (get_custom_seq(i, custom_extruder_seq) && !custom_extruder_seq.empty()) {
            // Cyclic ordering or a per-plate custom sequence: the layer keeps this order in the
            // G-code and on the wipe tower (LayerTools::nominal_extruder_order does not rotate it).
            lt.fixed_extruder_order = true;
            std::vector<unsigned int> unsign_custom_extruder_seq;
            for (int extruder : custom_extruder_seq) {
                unsigned int unsign_extruder = static_cast<unsigned int>(extruder) - 1;
                auto it = std::find(lt.extruders.begin(), lt.extruders.end(), unsign_extruder);
                if (it != lt.extruders.end()) {
                    unsign_custom_extruder_seq.emplace_back(unsign_extruder);
                }
            }
            assert(lt.extruders.size() == unsign_custom_extruder_seq.size());
            lt.extruders = unsign_custom_extruder_seq;
            current_extruder_id = lt.extruders.back();
            continue;
        }

        if (i != 0 && size_t(i) < nozzle_orders.size()) {
            lt.extruders        = nozzle_orders[size_t(i)];
            // Printed as the routine planned it (its look-ahead may start a layer with another filament than the one in
            // hand, and plans the next layers from where this one ends): not rotated to the loaded filament
            // (LayerTools::nominal_extruder_order), on the tower plan and in the export alike.
            lt.fixed_extruder_order = true;
            current_extruder_id = lt.extruders.back();
            continue;
        }

        // The algorithm complexity is O(n2*2^n)
        if (i != 0) {
            auto hash_key = make_flush_order_cache_key(lt.extruders, current_extruder_id);
            auto iter = m_tool_order_cache.find(hash_key);
            if (iter == m_tool_order_cache.end()) {
                lt.extruders = get_extruders_order(wipe_volumes, lt.extruders, current_extruder_id);
                std::vector<uint8_t> hash_val;
                hash_val.reserve(lt.extruders.size());
                for (auto item : lt.extruders)
                    hash_val.emplace_back(static_cast<uint8_t>(item));
                m_tool_order_cache[hash_key] = hash_val;
            }
            else {
                std::vector<unsigned int>extruder_order;
                extruder_order.reserve(iter->second.size());
                for (auto item : iter->second)
                    extruder_order.emplace_back(static_cast<unsigned int>(item));
                lt.extruders = std::move(extruder_order);
            }
        }
        current_extruder_id = lt.extruders.back();
    }
}

ToolOrdering::ReachScope ToolOrdering::reach_scope() const
{
    ReachScope scope;
    scope.print = m_print_object_ptr != nullptr ? m_print_object_ptr->print() : m_print;
    if (scope.print == nullptr)
        return scope;
    for (const LayerTools &lt : m_layer_tools)
        append(scope.printing, lt.extruders);
    for (const PrintObject *object : scope.print->objects())
        if (m_print_object_ptr == nullptr || m_print_object_ptr == object)
            scope.objects.push_back(object);
        else
            // Printed in its own turn, by an ordering of its own.
            append(scope.printing, object->object_extruders());
    sort_remove_duplicates(scope.printing);
    const size_t filaments = scope.print->config().filament_diameter.size();
    scope.printing.erase(std::remove_if(scope.printing.begin(), scope.printing.end(), [filaments](unsigned int f) { return f >= filaments; }),
                         scope.printing.end());
    return scope;
}

// The filaments to try where none of a layer reaches, the object's own first. Then the others the print uses, those that
// should print nothing else last.
static std::vector<unsigned int> reaching_filaments_to_try(const ToolOrdering::ReachScope &scope, const PrintObject &object, std::vector<unsigned int> own)
{
    const PrintConfig              &config = scope.print->config();
    const std::vector<unsigned int> pinned = object.support_group_interface_extruders();
    own.erase(std::remove_if(own.begin(), own.end(), [&scope](unsigned int f) { return ! scope.uses(f); }), own.end());
    for (const bool last : { false, true })
        for (const unsigned int f : scope.printing)
            if ((config.filament_soluble.get_at(f) || config.filament_is_support.get_at(f) || std::binary_search(pinned.begin(), pinned.end(), f)) == last &&
                std::find(own.begin(), own.end(), f) == own.end())
                own.push_back(f);
    return own;
}

// Flush into infill / objects gives a part that takes a flush no place on the layer for its own filament.
void ToolOrdering::for_each_unowned_part(const ReachScope &scope, const SupportReach &reach, const std::function<void(const UnownedPart &)> &visit)
{
    if (! m_flush_into_extrusions || ! scope.print->has_wipe_tower())
        return;
    for (const PrintObject *object : scope.objects) {
        if (! object->config().flush_into_infill.value && ! object->config().flush_into_objects.value)
            continue;
        for (const Layer *layer : object->layers()) {
            const BoundingBox box = get_extents(layer->lslices);
            LayerTools       &lt  = this->tools_for_layer(layer->print_z);
            if (lt.extruders.empty() || std::all_of(object->instances().begin(), object->instances().end(), [&](const PrintInstance &copy) {
                    return reach.all_reach(copy, layer->print_z, box);
                }))
                continue;
            const LayerToolsGradientObject gradient_scope(lt, object);
            for (const LayerRegion *layerm : layer->regions())
                for (const ExtrusionEntityCollection *parts : { &layerm->perimeters, &layerm->fills })
                    for (const ExtrusionEntity *entity : parts->entities) {
                        const auto *part = dynamic_cast<const ExtrusionEntityCollection *>(entity);
                        if (part == nullptr || part->entities.empty() ||
                            ! lt.wiping_extrusions().is_overriddable(*part, scope.print->config(), *object, layerm->region()))
                            continue;
                        const unsigned int own = lt.extruder(*part, layerm->region());
                        for (const PrintInstance &copy : object->instances())
                            if (! lt.has_extruder(own))
                                visit({ lt, *object, copy, layer->print_z, *part, own });
                    }
        }
    }
}

static bool takes_flushed_parts(const PrintConfig &config, unsigned int filament)
{
    return ! config.filament_soluble.get_at(filament) && ! config.filament_is_support.get_at(filament);
}

static bool has_free_support(const PrintObject &object)
{
    return object.config().support_filament.value == 0 || object.config().support_interface_filament.value == 0;
}

static SupportFilaments support_filaments_with(const ToolOrdering::ReachScope &scope, const SupportReach &reach, const PrintObject &object,
                                               const SupportLayer &layer, const LayerTools &lt, std::vector<unsigned int> filaments,
                                               int added = -1)
{
    if (added >= 0)
        filaments.push_back(unsigned(added));
    const LayerToolsGradientObject gradient_scope(lt, &object);
    return support_layer_filaments(*scope.print, object, layer, lt, filaments, reach);
}

std::vector<ReachDemand> ToolOrdering::support_reach_demands()
{
    std::vector<ReachDemand> out;
    const ReachScope         scope = this->reach_scope();
    if (scope.print == nullptr)
        return out;
    const SupportReach reach(*scope.print);
    if (! reach.active())
        return out;
    auto add_demand = [&out, &reach](const PrintObject &object, unsigned reaching, std::vector<unsigned int> may_print) {
        ReachDemand demand;
        demand.object  = object.id();
        demand.support = true;
        for (unsigned e = 0; (reach.all_extruders() >> e) != 0; ++e)
            demand.reached_by.push_back(((reaching >> e) & 1u) != 0);
        demand.may_lay  = std::move(may_print);
        const auto same = std::find_if(out.begin(), out.end(), [&demand](const ReachDemand &d) { return d == demand && d.may_lay == demand.may_lay; });
        if (same != out.end())
            ++ same->layers;
        else
            out.push_back(std::move(demand));
    };
    this->for_each_unowned_part(scope, reach, [&](const UnownedPart &p) {
        unsigned reaching = 0;
        for (unsigned e = 0; (reach.all_extruders() >> e) != 0; ++e)
            if (reach.extruder_reaches(int(e), p.copy, p.print_z, p.part))
                reaching |= 1u << e;
        std::vector<unsigned int> may_print = p.lt.extruders;
        if (scope.uses(p.own))
            may_print.push_back(p.own);
        may_print.erase(std::remove_if(may_print.begin(), may_print.end(), [&](unsigned int f) { return ! takes_flushed_parts(scope.print->config(), f); }),
                        may_print.end());
        if (reaching != 0 && reaching != reach.all_extruders() && ! may_print.empty())
            add_demand(p.object, reaching, std::move(may_print));
    });
    for (const PrintObject *object : scope.objects) {
        if (! has_free_support(*object))
            continue;
        const std::vector<unsigned int> own = object->object_extruders();
        for (const SupportLayer *layer : object->support_layers()) {
            if (layer->support_fills.entities.empty())
                continue;
            const LayerTools &lt = this->tools_for_layer(layer->print_z);
            if (lt.extruders.empty())
                continue;
            const SupportFilaments planned = support_filaments_with(scope, reach, *object, *layer, lt, lt.extruders);
            // Reached by every nozzle, or by none.
            if (planned.may_print.empty() || planned.reaching == 0)
                continue;
            std::vector<unsigned int> may_print = planned.may_print;
            for (const unsigned int filament : own)
                if (! lt.has_extruder(filament) && scope.uses(filament))
                    for (const unsigned int may : support_filaments_with(scope, reach, *object, *layer, lt, lt.extruders, int(filament)).may_print)
                        if (std::find(may_print.begin(), may_print.end(), may) == may_print.end())
                            may_print.push_back(may);
            add_demand(*object, planned.reaching, std::move(may_print));
        }
    }
    return out;
}


void ToolOrdering::schedule_reaching_parts()
{
    const ReachScope scope = this->reach_scope();
    if (scope.print == nullptr)
        return;
    const SupportReach reach(*scope.print);
    if (! reach.active())
        return;
    std::set<LayerTools *> changed;
    this->for_each_unowned_part(scope, reach, [&](const UnownedPart &p) {
        const auto prints = [&](unsigned int f) {
            return takes_flushed_parts(scope.print->config(), f) && reach.reaches(f, p.copy, p.print_z, p.part);
        };
        if (std::any_of(p.lt.extruders.begin(), p.lt.extruders.end(), prints))
            return;
        std::vector<unsigned int> to_try = reaching_filaments_to_try(scope, p.object, { p.own });
        // A manual map gives a nozzle to a filament no layer has yet.
        if (map_is_held(*scope.print) && ! scope.uses(p.own))
            to_try.insert(to_try.begin(), p.own);
        if (const auto it = std::find_if(to_try.begin(), to_try.end(), prints); it != to_try.end()) {
            p.lt.extruders.push_back(*it);
            changed.insert(&p.lt);
        }
    });
    if (changed.count(&m_layer_tools.front()) != 0)
        this->restore_first_layer_order();
    if (! changed.empty())
        BOOST_LOG_TRIVIAL(info) << "Nozzle reach: a filament added for parts that take a flush on " << changed.size() << " layers";
}

// The user's order of the first layer (1-based) holds for a filament added to it too.
void ToolOrdering::restore_first_layer_order()
{
    if (m_print_full_config == nullptr)
        return;
    std::vector<unsigned int> &extruders = m_layer_tools.front().extruders;
    for (unsigned int &extruder : extruders)
        ++ extruder;
    apply_first_layer_order(m_print_full_config, extruders);
    for (unsigned int &extruder : extruders)
        -- extruder;
}

void ToolOrdering::schedule_reaching_filaments()
{
    this->schedule_reaching_parts();

    const ReachScope scope = this->reach_scope();
    if (scope.print == nullptr)
        return;
    const SupportReach reach(*scope.print);
    if (! reach.active())
        return;
    // The layers changed, each with the filaments it had.
    std::map<LayerTools *, std::vector<unsigned int>> changed;
    for (const PrintObject *object : scope.objects) {
        if (! has_free_support(*object))
            continue;
        const std::vector<unsigned int> to_try = reaching_filaments_to_try(scope, *object, object->object_extruders());
        for (const SupportLayer *layer : object->support_layers()) {
            if (layer->support_fills.entities.empty())
                continue;
            LayerTools &lt = this->tools_for_layer(layer->print_z);
            if (lt.extruders.empty() || support_filaments_with(scope, reach, *object, *layer, lt, lt.extruders).reached)
                continue;
            for (const unsigned int filament : to_try)
                if (! lt.has_extruder(filament) &&
                    support_filaments_with(scope, reach, *object, *layer, lt, lt.extruders, int(filament)).reached) {
                    changed.emplace(&lt, lt.extruders);
                    lt.extruders.push_back(filament);
                    break;
                }
        }
    }
    if (changed.empty())
        return;

    if (changed.count(&m_layer_tools.front()) != 0)
        this->restore_first_layer_order();
    // A layer of free support alone carries the filament loaded below it (reorder_extruders). When all its support went to
    // the added filaments, that one prints nothing: no tool change for it. Not on the first layer: the brim and the skirt.
    std::map<LayerTools *, std::set<unsigned int>> used;
    for (const PrintObject *object : scope.objects)
        for (const SupportLayer *layer : object->support_layers()) {
            LayerTools &lt = this->tools_for_layer(layer->print_z);
            if (changed.count(&lt) == 0)
                continue;
            for (const auto &[filament, fills] : layer->interface_by_extruder)
                used[&lt].insert(filament);
            if (! layer->support_fills.entities.empty()) {
                const SupportFilaments filaments = support_filaments_with(scope, reach, *object, *layer, lt, lt.extruders);
                used[&lt].insert(filaments.base_filament);
                used[&lt].insert(filaments.interface_filament);
            }
        }
    for (const auto &[lt, before] : changed)
        if (lt != &m_layer_tools.front() && ! lt->has_object && before.size() == 1 && used[lt].count(before.front()) == 0)
            lt->extruders.erase(std::find(lt->extruders.begin(), lt->extruders.end(), before.front()));
    BOOST_LOG_TRIVIAL(info) << "Nozzle reach: a filament whose nozzle reaches added on " << changed.size() << " layers";
}

// Layers are marked for infinite skirt aka draft shield. Not all the layers have to be printed.
void ToolOrdering::mark_skirt_layers(const PrintConfig &config, coordf_t max_layer_height)
{
    if (m_layer_tools.empty())
        return;

    if (m_layer_tools.front().extruders.empty()) {
        // Empty first layer, no skirt will be printed.
        //FIXME throw an exception?
        return;
    }

    size_t i = 0;
    for (;;) {
        m_layer_tools[i].has_skirt = true;
        size_t j = i + 1;
        for (; j < m_layer_tools.size() && ! m_layer_tools[j].has_object; ++ j);
        // i and j are two successive layers printing an object.
        if (j == m_layer_tools.size())
            // Don't print skirt above the last object layer.
            break;
        // Mark some printing intermediate layers as having skirt.
        double last_z = m_layer_tools[i].print_z;
        for (size_t k = i + 1; k < j; ++ k) {
            if (m_layer_tools[k + 1].print_z - last_z > max_layer_height + EPSILON) {
                // Layer k is the last one not violating the maximum layer height.
                // Don't extrude skirt on empty layers.
                while (m_layer_tools[k].extruders.empty())
                    -- k;
                if (m_layer_tools[k].has_skirt) {
                    // Skirt cannot be generated due to empty layers, there would be a missing layer in the skirt.
                    //FIXME throw an exception?
                    break;
                }
                m_layer_tools[k].has_skirt = true;
                last_z = m_layer_tools[k].print_z;
            }
        }
        i = j;
    }
}

// Assign a pointer to a custom G-code to the respective ToolOrdering::LayerTools.
// Ignore color changes, which are performed on a layer and for such an extruder, that the extruder will not be printing above that layer.
// If multiple events are planned over a span of a single layer, use the last one.

// BBS: replace model custom gcode with current plate custom gcode
static CustomGCode::Info custom_gcode_per_print_z;
void ToolOrdering::assign_custom_gcodes(const Print &print)
{
	// Not for several copies printed one after the other.
	assert(print.custom_gcodes_at_height_apply());

    custom_gcode_per_print_z = print.model().get_curr_plate_custom_gcodes();
	if (custom_gcode_per_print_z.gcodes.empty())
		return;

    // BBS
	auto 						num_filaments = unsigned(print.config().filament_diameter.size());
	CustomGCode::Mode 			mode          =
		(num_filaments == 1) ? CustomGCode::SingleExtruder :
		print.object_extruders().size() == 1 ? CustomGCode::MultiAsSingle : CustomGCode::MultiExtruder;
    CustomGCode::Mode           model_mode    = print.model().get_curr_plate_custom_gcodes().mode;
	std::vector<unsigned char> 	extruder_printing_above(num_filaments, false);
	auto 						custom_gcode_it = custom_gcode_per_print_z.gcodes.rbegin();
	// Tool changes and color changes will be ignored, if the model's tool/color changes were entered in mm mode and the print is in non mm mode
	// or vice versa.
	bool 						ignore_tool_and_color_changes = (mode == CustomGCode::MultiExtruder) != (model_mode == CustomGCode::MultiExtruder);
	// If printing on a single extruder machine, make the tool changes trigger color change (M600) events.
	bool 						tool_changes_as_color_changes = mode == CustomGCode::SingleExtruder && model_mode == CustomGCode::MultiAsSingle;

	// From the last layer to the first one:
	// Shared tool pass: a layer spans its members, from print_z (the anchor) to top_z(). A custom G-code goes to the layer
	// whose span it is nearest, so one set at a member's Z lands on that member's group. Every other layer has
	// top_z() == print_z, which is the rule as it always was.
    coordf_t print_z_above = std::numeric_limits<coordf_t>::lowest();
	for (auto it_lt = m_layer_tools.rbegin(); it_lt != m_layer_tools.rend(); ++ it_lt) {
		LayerTools &lt = *it_lt;
		// Add the extruders of the current layer to the set of extruders printing at and above this print_z.
		for (unsigned int i : lt.extruders)
			extruder_printing_above[i] = true;
		// Skip all custom G-codes above this layer and skip all extruder switches.
		for (; custom_gcode_it != custom_gcode_per_print_z.gcodes.rend() && (
            (print_z_above > lt.print_z && custom_gcode_it->print_z > 0.5 * (lt.top_z() + print_z_above))
            || custom_gcode_it->type == CustomGCode::ToolChange); ++ custom_gcode_it);
        print_z_above = lt.print_z;
		if (custom_gcode_it == custom_gcode_per_print_z.gcodes.rend())
			// Custom G-codes were processed.
			break;
		// Some custom G-code is configured for this layer or a layer below.
		const CustomGCode::Item &custom_gcode = *custom_gcode_it;
		// print_z of the layer below the current layer (its top member's on a shared tool pass layer).
		coordf_t print_z_below = 0.;
		if (auto it_lt_below = it_lt; ++ it_lt_below != m_layer_tools.rend())
			print_z_below = it_lt_below->top_z();
        if (custom_gcode.print_z > 0.5 * (print_z_below + lt.print_z)) {
			// The custom G-code applies to the current layer.
			bool color_change = custom_gcode.type == CustomGCode::ColorChange;
			bool tool_change  = custom_gcode.type == CustomGCode::ToolChange;
			bool pause_or_custom_gcode = ! color_change && ! tool_change;
			bool apply_color_change = ! ignore_tool_and_color_changes &&
				// If it is color change, it will actually be useful as the exturder above will print.
                // BBS
				(color_change ? 
					mode == CustomGCode::SingleExtruder || 
						(custom_gcode.extruder > 0 && custom_gcode.extruder <= int(num_filaments) && extruder_printing_above[unsigned(custom_gcode.extruder - 1)]) :
				 	tool_change && tool_changes_as_color_changes);
			if (pause_or_custom_gcode || apply_color_change)
        		lt.custom_gcode = &custom_gcode;
			// Consume that custom G-code event.
			++ custom_gcode_it;
		}
	}
}

coordf_t ToolOrdering::shared_pass_anchor_z(coordf_t print_z) const
{
    if (! m_shared_member_z.empty()) {
        auto it = std::lower_bound(m_shared_member_z.begin(), m_shared_member_z.end(), std::make_pair(print_z - EPSILON, coordf_t(0.)));
        if (it != m_shared_member_z.end() && std::abs(it->first - print_z) < EPSILON)
            return it->second;
    }
    return print_z;
}

const LayerTools& ToolOrdering::tools_for_layer(coordf_t print_z) const
{
    // Shared tool pass: a member above its group's anchor prints in the anchor's layer.
    if (! m_shared_member_z.empty()) {
        auto it = std::lower_bound(m_shared_member_z.begin(), m_shared_member_z.end(), std::make_pair(print_z - EPSILON, coordf_t(0.)));
        if (it != m_shared_member_z.end() && std::abs(it->first - print_z) < EPSILON)
            print_z = it->second;
    }
    auto it_layer_tools = std::lower_bound(m_layer_tools.begin(), m_layer_tools.end(), LayerTools(print_z - EPSILON));
    assert(it_layer_tools != m_layer_tools.end());
    coordf_t dist_min = std::abs(it_layer_tools->print_z - print_z);
    for (++ it_layer_tools; it_layer_tools != m_layer_tools.end(); ++ it_layer_tools) {
        coordf_t d = std::abs(it_layer_tools->print_z - print_z);
        if (d >= dist_min)
            break;
        dist_min = d;
    }
    -- it_layer_tools;
    assert(dist_min < EPSILON);
    return *it_layer_tools;
}

// This function is called from Print::mark_wiping_extrusions and sets extruder this entity should be printed with (-1 .. as usual)
void WipingExtrusions::set_extruder_override(const ExtrusionEntity* entity, const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;

    auto entity_map_it = (entity_map.emplace(std::make_tuple(entity, object), ExtruderPerCopy())).first; // (add and) return iterator
    ExtruderPerCopy& copies_vector = entity_map_it->second;
    copies_vector.resize(num_of_copies, -1);

    if (copies_vector[copy_id] != -1)
        std::cout << "ERROR: Entity extruder overriden multiple times!!!\n";    // A debugging message - this must never happen.

    copies_vector[copy_id] = extruder;
}

// BBS
void WipingExtrusions::set_support_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;
    support_map.emplace(object, extruder);
}

void WipingExtrusions::set_support_interface_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies)
{
    something_overridden = true;
    support_intf_map.emplace(object, extruder);
}

// Finds first non-soluble extruder on the layer
int WipingExtrusions::first_nonsoluble_extruder_on_layer(const PrintConfig& print_config, const std::function<bool(unsigned int)> &reaches) const
{
    const LayerTools& lt = *m_layer_tools;
    for (auto extruders_it = lt.extruders.begin(); extruders_it != lt.extruders.end(); ++extruders_it)
        if (!print_config.filament_soluble.get_at(*extruders_it) && !print_config.filament_is_support.get_at(*extruders_it) && (!reaches || reaches(*extruders_it)))
            return (*extruders_it);

    return (-1);
}

// Finds last non-soluble extruder on the layer
int WipingExtrusions::last_nonsoluble_extruder_on_layer(const PrintConfig& print_config, const std::function<bool(unsigned int)> &reaches) const
{
    const LayerTools& lt = *m_layer_tools;
    for (auto extruders_it = lt.extruders.rbegin(); extruders_it != lt.extruders.rend(); ++extruders_it)
        if (!print_config.filament_soluble.get_at(*extruders_it) && !print_config.filament_is_support.get_at(*extruders_it) && (!reaches || reaches(*extruders_it)))
            return (*extruders_it);

    return (-1);
}

// Decides whether this entity could be overridden
bool WipingExtrusions::is_overriddable(const ExtrusionEntityCollection& eec, const PrintConfig& print_config, const PrintObject& object, const PrintRegion& region) const
{
    // EdgeSlicer, light wall protection: the band hides flushed colours, so it never takes one, also not when the whole
    // object may (flush_into_objects).
    if (eec.light_wall_band)
        return false;

    if (print_config.filament_soluble.get_at(m_layer_tools->extruder(eec, region)))
        return false;

    if (object.config().flush_into_objects)
        return true;

    if (!object.config().flush_into_infill || eec.role() != erInternalInfill)
        return false;

    return true;
}

// BBS
bool WipingExtrusions::is_support_overriddable(const ExtrusionRole role, const PrintObject& object) const
{
    if (!object.config().flush_into_support)
        return false;

    // Side stabilizers without supports: the support layers are the stabilizers' alone. They stay in
    // their own filament; purging into them is a support feature and supports are off.
    if (object.has_support_addons() && !object.has_support_material())
        return false;

    // v2.5a (spec item 1, "residual pin", root cause A of the khaki-in-white/teal-
    // support symptom): a mode-active object (support_filament_matching.value, i.e.
    // opted into per-bucket color matching) is NEVER overriddable
    // by WipingExtrusions, for ANY role, regardless of the scalar support_filament/
    // support_interface_filament checks below. Matched buckets are already removed
    // from support_fills by chameleon_assign_support_interfaces (Print.cpp) and
    // never consult WipingExtrusions at all - what's LEFT in support_fills for a
    // mode-active object is either genuinely-unmatched-fallback geometry or a
    // v2.5a apply_bucket_caps redirect target (still living inside a MATCHED
    // bucket's own interface_by_extruder entry, never back in support_fills). Both
    // must keep whatever color chameleon_assign_support_interfaces (or the
    // dedicated-emission path) already decided for them - if this predicate stayed
    // true here, flush_into_support's mark_wiping_extrusions (below) could still
    // claim and repaint that residual geometry with an arbitrary purge-target
    // extruder on every qualifying toolchange, including one with no nearby
    // geometry at all (the reported symptom). Off (checkbox unchecked, the default) is
    // completely unaffected - falls straight through to the pre-v2.5a role-based
    // logic below, byte-identical.
    if (object.config().support_filament_matching.value)
        return false;

    // Ultra (support groups, plan 2026-09-02 Stage 3 R3.5): the same pin, for the same reason, when
    // a support group picks its own interface filament. That group's interface lives in
    // SupportLayer::interface_by_extruder and never reaches support_fills, but what IS left in
    // support_fills sits right next to it - and mark_wiping_extrusions would happily claim it and
    // repaint it with an arbitrary purge-target extruder, undoing a deliberately chosen interface
    // colour on the layers that matter most.
    if (object.has_support_group_interface_filament())
        return false;

    if (role == erMixed) {
        return object.config().support_filament == 0 || object.config().support_interface_filament == 0;
    }
    else if (role == erSupportMaterial || role == erSupportTransition) {
        return object.config().support_filament == 0;
    }
    else if (role == erSupportMaterialInterface) {
        return object.config().support_interface_filament == 0;
    }

    return false;
}

// Shared tool pass (S3, decision 10): the object's layer (or support layer) a layer of the ordering prints. A grouped
// layer holds each object once, at one of its member Zs (rule 2 of the grouping: a support layer counts as its object),
// so flush into infill, objects and support reaches every member, not only those at the anchor Z. Every other layer
// looks at its print_z, as it always did.
template<typename LayerType, typename Lookup>
static const LayerType *layer_tools_object_layer(const LayerTools &lt, Lookup &&lookup)
{
    if (! lt.shared_pass())
        return lookup(lt.print_z);
    for (const coordf_t z : lt.member_zs)
        if (const LayerType *layer = lookup(z); layer != nullptr)
            return layer;
    return nullptr;
}

// Following function iterates through all extrusions on the layer, remembers those that could be used for wiping after toolchange
// and returns volume that is left to be wiped on the wipe tower.
float WipingExtrusions::mark_wiping_extrusions(const Print& print, unsigned int old_extruder, unsigned int new_extruder, float volume_to_wipe)
{
    const LayerTools& lt = *m_layer_tools;
    const float min_infill_volume = 0.f; // ignore infill with smaller volume than this

    if (! this->something_overridable || volume_to_wipe <= 0. || print.config().filament_soluble.get_at(old_extruder) || print.config().filament_soluble.get_at(new_extruder))
        return std::max(0.f, volume_to_wipe); // Soluble filament cannot be wiped in a random infill, neither the filament after it

    // BBS
    if (print.config().filament_is_support.get_at(old_extruder) || print.config().filament_is_support.get_at(new_extruder))
        return std::max(0.f, volume_to_wipe); // Support filament cannot be used to print support, infill, wipe_tower, etc.

    // we will sort objects so that dedicated for wiping are at the beginning:
    ConstPrintObjectPtrs object_list = print.objects().vector();
    // BBS: fix the exception caused by not fixed order between different objects
    std::sort(object_list.begin(), object_list.end(), [object_list](const PrintObject* a, const PrintObject* b) {
        if (a->config().flush_into_objects != b->config().flush_into_objects) {
            return a->config().flush_into_objects.getBool();
        }
        else {
            return a->id() < b->id();
        }
    });

    // We will now iterate through
    //  - first the dedicated objects to mark perimeters or infills (depending on infill_first)
    //  - second through the dedicated ones again to mark infills or perimeters (depending on infill_first)
    //  - then all the others to mark infills (in case that !infill_first, we must also check that the perimeter is finished already
    // this is controlled by the following variable:
    bool perimeters_done = false;
    // Dual-nozzle reach: no purge into anything the new filament's nozzle does not reach. What is left goes to the tower.
    const SupportReach reach(print);

    for (int i=0 ; i<(int)object_list.size() + (perimeters_done ? 0 : 1); ++i) {
        if (!perimeters_done && (i==(int)object_list.size() || !object_list[i]->config().flush_into_objects)) { // we passed the last dedicated object in list
            perimeters_done = true;
            i=-1;   // let's go from the start again
            continue;
        }

        const PrintObject* object = object_list[i];
        // Mixed Z gradient rows resolve per object (LayerTools::gradient_object).
        const LayerToolsGradientObject gradient_scope(lt, object);

        // Finds this layer:
        const Layer* this_layer = layer_tools_object_layer<Layer>(lt, [object](coordf_t z) { return object->get_layer_at_printz(z, EPSILON); });
        if (this_layer == nullptr)
        	continue;

        size_t num_of_copies = object->instances().size();

        // iterate through copies (aka PrintObject instances) first, so that we mark neighbouring infills to minimize travel moves
        for (unsigned int copy = 0; copy < num_of_copies; ++copy) {
            for (const LayerRegion *layerm : this_layer->regions()) {
                const auto &region = layerm->region();

                if (!object->config().flush_into_infill && !object->config().flush_into_objects && !object->config().flush_into_support)
                    continue;
                bool wipe_into_infill_only = !object->config().flush_into_objects && object->config().flush_into_infill;
                bool is_infill_first = region.config().is_infill_first;
                if (is_infill_first != perimeters_done || wipe_into_infill_only) {
                    for (const ExtrusionEntity* ee : layerm->fills.entities) {                      // iterate through all infill Collections
                        auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);

                        if (!is_overriddable(*fill, print.config(), *object, region))
                            continue;

                        if (wipe_into_infill_only && ! is_infill_first)
                            // In this case we must check that the original extruder is used on this layer before the one we are overridding
                            // (and the perimeters will be finished before the infill is printed):
                            if (!lt.is_extruder_order(lt.wall_filament(region), new_extruder))
                                continue;

                        if ((!is_entity_overridden(fill, object, copy) && fill->total_volume() > min_infill_volume) &&
                            reach.reaches(new_extruder, object->instances()[copy], this_layer->print_z, *fill))
                        {     // this infill will be used to wipe this extruder
                            set_extruder_override(fill, object, copy, new_extruder, num_of_copies);
                            if ((volume_to_wipe -= float(fill->total_volume())) <= 0.f)
                            	// More material was purged already than asked for.
	                            return 0.f;
                        }
                    }
                }

                // Now the same for perimeters - see comments above for explanation:
                if (object->config().flush_into_objects && is_infill_first == perimeters_done)
                {
                    for (const ExtrusionEntity* ee : layerm->perimeters.entities) {
                        auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                        if (is_overriddable(*fill, print.config(), *object, region) && !is_entity_overridden(fill, object, copy) && fill->total_volume() > min_infill_volume &&
                            reach.reaches(new_extruder, object->instances()[copy], this_layer->print_z, *fill)) {
                            set_extruder_override(fill, object, copy, new_extruder, num_of_copies);
                            if ((volume_to_wipe -= float(fill->total_volume())) <= 0.f)
                            	// More material was purged already than asked for.
	                            return 0.f;
                        }
                    }
                }
            }

            // BBS
            if (object->config().flush_into_support) {
                auto& object_config = object->config();
                const SupportLayer* this_support_layer = layer_tools_object_layer<SupportLayer>(lt, [object](coordf_t z) { return object->get_support_layer_at_printz(z, EPSILON); });

                do {
                    if (this_support_layer == nullptr)
                        break;

                    // v2.5a (spec item 1): route through is_support_overriddable
                    // instead of re-checking the scalar configs inline, so this site
                    // and is_support_overriddable's own role-dispatch table can never
                    // drift apart again - in particular, this is what makes the
                    // residual pin (is_support_overriddable's mode-active early
                    // return, above) apply here too: gating only that one site while
                    // leaving this inline duplicate unchanged would have been a
                    // silent regression (mode-active objects would still get their
                    // residual support_fills claimed/repainted by this branch).
                    bool support_overriddable = is_support_overriddable(erSupportMaterial, *object);
                    bool support_intf_overriddable = is_support_overriddable(erSupportMaterialInterface, *object);
                    // v2.5a (spec item 3, "matched-run guard"): defensive - a mode-
                    // active object must never reach set_support_extruder_override/
                    // set_support_interface_extruder_override below (the two
                    // functions that populate support_map/support_intf_map) with
                    // either flag true; is_support_overriddable's own residual pin
                    // (above) already guarantees this structurally, by construction
                    // of the two calls just above. Asserted rather than trusted
                    // silently so a future edit that reintroduces an inline
                    // duplicate at this site (the exact drift this refactor exists
                    // to make impossible) fails loudly in a debug build instead of
                    // silently letting WipingExtrusions claim/repaint a mode-active
                    // object's residual support_fills again - see is_support_
                    // overriddable's own comment for the full symptom this pin
                    // fixes. Matched buckets themselves never reach here at all
                    // (chameleon_assign_support_interfaces, Print.cpp, removes them
                    // from support_fills entirely and never calls into
                    // WipingExtrusions/support_map/support_intf_map for them).
                    assert(!object_config.support_filament_matching.value
                           || (!support_overriddable && !support_intf_overriddable));
                    if (!support_overriddable && !support_intf_overriddable)
                        break;

                    auto &entities = this_support_layer->support_fills.entities;
                    // EdgeSlicer (support interface interlock, design D5): no purge into the support
                    // body of a layer with woven stripes. Always false with the feature off.
                    if (this_support_layer->interlock_woven)
                        support_overriddable = false;
                    // Mixed nozzle diameters (AdaptiveLayerMerge step 4, BambuStudio v02.09.01.70
                    // ToolOrdering.cpp:4011-4014): a support layer the merge plan pinned to a filament is printed by
                    // that nozzle only, so it takes no purge. 0 on every single-diameter plate.
                    if (this_support_layer->planned_filament_id > 0)
                        support_overriddable = false;
                    if (this_support_layer->planned_interface_filament_id > 0)
                        support_intf_overriddable = false;
                    if (reach.active()) {
                        support_overriddable      = support_overriddable && reach.reaches(new_extruder, *object, *this_support_layer, true, false);
                        support_intf_overriddable = support_intf_overriddable && reach.reaches(new_extruder, *object, *this_support_layer, false, true);
                    }
                    if (support_overriddable && !is_support_overridden(object) && !(object_config.support_interface_not_for_body.value && !support_intf_overriddable &&(new_extruder==object_config.support_interface_filament-1||old_extruder==object_config.support_interface_filament-1))) {
                        set_support_extruder_override(object, copy, new_extruder, num_of_copies);
                        for (const ExtrusionEntity* ee : entities) {
                            if (ee->role() == erSupportMaterial || ee->role() == erSupportTransition)
                                volume_to_wipe -= ee->total_volume();

                            if (volume_to_wipe <= 0.f)
                                return 0.f;
                        }
                    }

                    if (support_intf_overriddable && !is_support_interface_overridden(object)) {
                        set_support_interface_extruder_override(object, copy, new_extruder, num_of_copies);
                        for (const ExtrusionEntity* ee : entities) {
                            if (ee->role() == erSupportMaterialInterface)
                                volume_to_wipe -= ee->total_volume();

                            if (volume_to_wipe <= 0.f)
                                return 0.f;
                        }
                    }
                } while (0);
            }
        }
    }
	// Some purge remains to be done on the Wipe Tower.
    assert(volume_to_wipe > 0.);
    return volume_to_wipe;
}



// Called after all toolchanges on a layer were mark_infill_overridden. There might still be overridable entities,
// that were not actually overridden. If they are part of a dedicated object, printing them with the extruder
// they were initially assigned to might mean violating the perimeter-infill order. We will therefore go through
// them again and make sure we override it.
void WipingExtrusions::ensure_perimeters_infills_order(const Print& print)
{
	if (! this->something_overridable)
		return;

    const LayerTools& lt = *m_layer_tools;
    unsigned int first_nonsoluble_extruder = first_nonsoluble_extruder_on_layer(print.config());
    unsigned int last_nonsoluble_extruder = last_nonsoluble_extruder_on_layer(print.config());

    // Dual-nozzle reach: a part the wanted filament's nozzle does not reach goes to the next one whose nozzle does, or
    // stays with its own filament when that one is it. ToolOrdering::schedule_reaching_filaments() put one on the layer.
    const SupportReach reach(print);
    const auto force_override = [&](bool last, const ExtrusionEntityCollection *part, const PrintObject *object, size_t copy, double print_z,
                                    const PrintRegion &region) {
        int        forced  = int(last ? last_nonsoluble_extruder : first_nonsoluble_extruder);
        const auto reaches = [&](unsigned int filament) { return reach.reaches(filament, object->instances()[copy], print_z, *part); };
        if (reach.active() && forced >= 0 && !reaches(unsigned(forced))) {
            forced = last ? last_nonsoluble_extruder_on_layer(print.config(), reaches) : first_nonsoluble_extruder_on_layer(print.config(), reaches);
            if (forced < 0 || forced == int(lt.extruder(*part, region)))
                return;
        }
        set_extruder_override(part, object, copy, forced, object->instances().size());
    };

    for (const PrintObject* object : print.objects()) {
        const LayerToolsGradientObject gradient_scope(lt, object);
        // Finds this layer:
        const Layer* this_layer = layer_tools_object_layer<Layer>(lt, [object](coordf_t z) { return object->get_layer_at_printz(z, EPSILON); });
        if (this_layer == nullptr)
        	continue;
        size_t num_of_copies = object->instances().size();

        for (size_t copy = 0; copy < num_of_copies; ++copy) {    // iterate through copies first, so that we mark neighbouring infills to minimize travel moves
            for (const LayerRegion *layerm : this_layer->regions()) {
                const auto &region = layerm->region();
                //BBS
                if (!object->config().flush_into_infill && !object->config().flush_into_objects)
                    continue;

                bool is_infill_first = region.config().is_infill_first;
                for (const ExtrusionEntity* ee : layerm->fills.entities) {                      // iterate through all infill Collections
                    auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);

                    if (!is_overriddable(*fill, print.config(), *object, region)
                     || is_entity_overridden(fill, object, copy) )
                        continue;

                    // This infill could have been overridden but was not - unless we do something, it could be
                    // printed before its perimeter, or not be printed at all (in case its original extruder has
                    // not been added to LayerTools
                    // Either way, we will now force-override it with something suitable:
                    //BBS
                    if (is_infill_first
                    //BBS
                    //|| object->config().flush_into_objects  // in this case the perimeter is overridden, so we can override by the last one safely
                    || lt.is_extruder_order(lt.wall_filament(region), last_nonsoluble_extruder    // !infill_first, but perimeter is already printed when last extruder prints
                    || ! lt.has_extruder(lt.sparse_infill_filament(region)))) // we have to force override - this could violate infill_first (FIXME)
                        force_override(!is_infill_first, fill, object, copy, this_layer->print_z, region);
                    else {
                        // In this case we can (and should) leave it to be printed normally.
                        // Force overriding would mean it gets printed before its perimeter.
                    }
                }

                // Now the same for perimeters - see comments above for explanation:
                for (const ExtrusionEntity* ee : layerm->perimeters.entities) {                      // iterate through all perimeter Collections
                    auto* fill = dynamic_cast<const ExtrusionEntityCollection*>(ee);
                    if (is_overriddable(*fill, print.config(), *object, region) && ! is_entity_overridden(fill, object, copy))
                        force_override(is_infill_first, fill, object, copy, this_layer->print_z, region);
                }
            }
        }
    }
}

// Following function is called from GCode::process_layer and returns pointer to vector with information about which extruders should be used for given copy of this entity.
// If this extrusion does not have any override, nullptr is returned.
// Otherwise it modifies the vector in place and changes all -1 to correct_extruder_id (at the time the overrides were created, correct extruders were not known,
// so -1 was used as "print as usual").
// The resulting vector therefore keeps track of which extrusions are the ones that were overridden and which were not. If the extruder used is overridden,
// its number is saved as is (zero-based index). Regular extrusions are saved as -number-1 (unfortunately there is no negative zero).
const WipingExtrusions::ExtruderPerCopy* WipingExtrusions::get_extruder_overrides(const ExtrusionEntity* entity, const PrintObject* object, int correct_extruder_id, size_t num_of_copies)
{
	ExtruderPerCopy *overrides = nullptr;
    auto entity_map_it = entity_map.find(std::make_tuple(entity, object));
    if (entity_map_it != entity_map.end()) {
        overrides = &entity_map_it->second;
    	overrides->resize(num_of_copies, -1);
	    // Each -1 now means "print as usual" - we will replace it with actual extruder id (shifted it so we don't lose that information):
	    std::replace(overrides->begin(), overrides->end(), -1, -correct_extruder_id-1);
	}
    return overrides;
}

// BBS
int WipingExtrusions::get_support_extruder_overrides(const PrintObject* object)
{
    auto iter = support_map.find(object);
    if (iter != support_map.end())
        return iter->second;

    return -1;
}

int WipingExtrusions::get_support_interface_extruder_overrides(const PrintObject* object)
{
    auto iter = support_intf_map.find(object);
    if (iter != support_intf_map.end())
        return iter->second;

    return -1;
}

unsigned int ToolOrdering::first_layer_wall_filament(unsigned int filament_id_1based) const
{
    if (m_mixed_mgr == nullptr || ! m_mixed_mgr->is_mixed(filament_id_1based, m_num_physical))
        return filament_id_1based;
    auto resolve_on = [this, filament_id_1based](const PrintObject &object) -> unsigned int {
        if (object.layers().empty())
            return 0;
        const Layer &layer = *object.layers().front();
        for (const LayerRegion *layerm : layer.regions())
            if (layerm->region().config().wall_filament.value == int(filament_id_1based) && ! layerm->raw_slices.empty())
                return resolve_mixed(filament_id_1based, 0, float(layer.print_z), float(layer.height), &object);
        return 0;
    };
    if (m_print_object_ptr != nullptr) {
        if (const unsigned int id = resolve_on(*m_print_object_ptr); id > 0)
            return id;
    } else if (m_print != nullptr)
        for (const PrintObject *object : m_print->objects())
            if (const unsigned int id = resolve_on(*object); id > 0)
                return id;
    return resolve_mixed(filament_id_1based, 0);
}

// Resolve a 1-based filament ID through the mixed-filament manager.
unsigned int ToolOrdering::resolve_mixed(unsigned int filament_id_1based,
                                         int          layer_index,
                                         float        layer_print_z,
                                         float        layer_height,
                                         const PrintObject* current_object) const
{
    return resolve_mixed_with_layer_heights(m_mixed_mgr,
                                            m_num_physical,
                                            filament_id_1based,
                                            layer_index,
                                            layer_print_z,
                                            layer_height,
                                            m_mixed_layer_height_a,
                                            m_mixed_layer_height_b,
                                            m_mixed_base_layer_height,
                                            current_object);
}

unsigned int resolve_mixed_for_print_object(const PrintObject &object, unsigned int filament_id_1based,
                                            int layer_index, float print_z, float height)
{
    const Print *print = object.print();
    if (print == nullptr)
        return filament_id_1based;
    // The same settings a ToolOrdering built from the whole print reads (update_mixed_layer_height_settings
    // with m_print_full_config set and no m_print_object_ptr).
    const DynamicPrintConfig &full = print->full_print_config();
    float height_a = 0.f, height_b = 0.f;
    if (full.has("mixed_color_layer_height_a") && full.has("mixed_color_layer_height_b")) {
        height_a = float(full.opt_float("mixed_color_layer_height_a"));
        height_b = float(full.opt_float("mixed_color_layer_height_b"));
    } else {
        height_a = print->config().mixed_color_layer_height_a.value;
        height_b = print->config().mixed_color_layer_height_b.value;
    }
    const float base = std::max<float>(0.01f, full.has("layer_height") ? float(full.opt_float("layer_height")) : 0.2f);
    return resolve_mixed_with_layer_heights(&print->mixed_filament_manager(), print->config().filament_diameter.size(),
                                            filament_id_1based, layer_index, print_z, height, height_a, height_b, base,
                                            &object);
}

bool ToolOrdering::is_last_extrusion_layer(coordf_t print_z, unsigned int extruder_id) const
{
    // Compare print-wide Z directly (Orca #15849 bcbb8746) instead of resolving print_z to a
    // LayerTools index: print_z may come from any object's or support's layer (multiple objects,
    // differing layer heights, rafts) or from a Local-Z sub-layer pass that has no LayerTools
    // entry of its own. A sub-layer Z below the extruder's last print_z reads as "not finished",
    // which keeps the tool at standby (the safe side).
    auto it = m_last_layer_per_extruder.find(extruder_id);
    if (it == m_last_layer_per_extruder.end())
        // Edge keeps this stricter than upstream (which returns true): an extruder that never
        // appears in any LayerTools has no known last use, so treat it as still needed (keep
        // it heated) rather than assume it is finished.
        return false;
    return print_z >= it->second - EPSILON;
}

} // namespace Slic3r
