#include "FilamentMapDecision.hpp"
#include "FilamentMapDecisionCache.hpp"

#include "Brim.hpp"
#include "ClipperUtils.hpp"
#include "CustomGCode.hpp"
#include "ExtruderAreas.hpp"
#include "FilamentGroupUtils.hpp"
#include "Geometry/ConvexHull.hpp"
#include "Model.hpp"
#include "MultiNozzleUtils.hpp"
#include "Print.hpp"
#include "Slicing.hpp"
#include "ToolSlots.hpp"
#include "GCode/ToolOrdering.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <numeric>

#include <boost/log/trivial.hpp>
#include <tbb/parallel_for.h>

namespace Slic3r {

namespace {

// The layers of a part that hold its top and bottom skin and solid shells, at each end.
constexpr size_t SHELL_LAYERS = 5;
// How far a tree support may lean out from under its object, mm.
constexpr double TREE_SPREAD = 5.;
// Colour paint reaches a little past the painted triangles in Z (the shells under a painted top), mm.
constexpr double PAINT_Z_MARGIN = 0.4;
// The window waits for the map: the work of the first search for it (ClusteringBudget::max_work, about a nanosecond a step).
// The searches after it get less, so that all four a decision can need stay within about half a second. Two sizes on the rack
// beside a rack pin add up to two shorter ones for each size, about a tenth of a second together.
constexpr int64_t SEARCH_WORK = 150'000'000;

// Something printed with the same filaments over a range of heights.
struct Use
{
    // In the object's space, XY only.
    Polygons                                footprint;
    // Heights in the object's space; more than one range for paint.
    std::vector<std::pair<double, double>>  z;
    std::vector<unsigned int>               filaments;
    // Only in the bottom and top layers of the range.
    std::vector<unsigned int>               shell_filaments;

    double bottom() const { return z.empty() ? 0. : z.front().first; }
    double top() const { return z.empty() ? 0. : z.back().second; }
};

Polygon projected_hull(const indexed_triangle_set &its, const Transform3d &trafo)
{
    Points points;
    points.reserve(its.vertices.size());
    for (const stl_vertex &v : its.vertices) {
        const Vec3d p = trafo * v.cast<double>();
        points.emplace_back(scaled<coord_t>(p.x()), scaled<coord_t>(p.y()));
    }
    return Geometry::convex_hull(std::move(points));
}

const Polygon &projected_hull(const ModelVolume &volume, const Transform3d &object_trafo, FilamentMapDecisionCache &cache)
{
    const Transform3d                        trafo = object_trafo * volume.get_matrix();
    FilamentMapDecisionCache::VolumeOutline &kept  = cache.outlines[volume.id()];
    if (kept.mesh != volume.mesh_ptr() || kept.convex_hull != volume.get_convex_hull_shared_ptr() || kept.trafo.matrix() != trafo.matrix()) {
        const indexed_triangle_set &hull = volume.get_convex_hull().its;
        kept.outline     = projected_hull(hull.vertices.empty() ? volume.mesh().its : hull, trafo);
        kept.mesh        = volume.mesh_ptr();
        kept.convex_hull = volume.get_convex_hull_shared_ptr();
        kept.trafo       = trafo;
    }
    return kept.outline;
}

// The areas of each paint state of a volume, state 0 (not painted) first.
const std::vector<PaintedArea> &painted_areas(const ModelVolume &volume, const Transform3d &object_trafo, FilamentMapDecisionCache &cache)
{
    const Transform3d                       trafo = object_trafo * volume.get_matrix();
    FilamentMapDecisionCache::PaintedVolume &kept = cache.painted[volume.id()];
    if (!kept.areas.empty() && kept.paint_timestamp == volume.mmu_segmentation_facets.timestamp() && kept.mesh == volume.mesh_ptr() &&
        kept.trafo.matrix() == trafo.matrix())
        return kept.areas;
    std::vector<indexed_triangle_set> facets;
    volume.mmu_segmentation_facets.get_facets(volume, facets);
    kept.paint_timestamp = volume.mmu_segmentation_facets.timestamp();
    kept.mesh            = volume.mesh_ptr();
    kept.trafo           = trafo;
    kept.areas.assign(std::max<size_t>(facets.size(), 1), {});
    tbb::parallel_for(size_t(0), facets.size(), [&](size_t state) {
        const indexed_triangle_set &its = facets[state];
        if (its.indices.empty())
            return;
        // get_facets() gives each state only the vertices its triangles use.
        std::vector<double> z;
        z.reserve(its.vertices.size());
        Points              points;
        points.reserve(its.vertices.size());
        for (const stl_vertex &v : its.vertices) {
            const Vec3d p = trafo * v.cast<double>();
            points.emplace_back(scaled<coord_t>(p.x()), scaled<coord_t>(p.y()));
            z.push_back(p.z());
        }
        std::vector<std::pair<double, double>> ranges;
        ranges.reserve(its.indices.size());
        for (const stl_triangle_vertex_indices &face : its.indices) {
            const auto [lo, hi] = std::minmax({ z[size_t(face[0])], z[size_t(face[1])], z[size_t(face[2])] });
            ranges.emplace_back(lo - PAINT_Z_MARGIN, hi + PAINT_Z_MARGIN);
        }
        std::sort(ranges.begin(), ranges.end());
        PaintedArea &area = kept.areas[state];
        for (const auto &range : ranges)
            if (area.z.empty() || range.first > area.z.back().second)
                area.z.push_back(range);
            else
                area.z.back().second = std::max(area.z.back().second, range.second);
        area.hull = Geometry::convex_hull(std::move(points));
    });
    return kept.areas;
}

class ObjectUses
{
public:
    ObjectUses(const Print &print, const PrintObject &object, FilamentMapDecisionCache &cache) : m_print(print)
    {
        const PrintObjectRegions *regions = object.shared_regions();
        if (regions == nullptr)
            return;
        const Transform3d trafo     = object.trafo();
        const bool        unlimited = object.config().paint_depth_mode.value == pdmUnlimited;
        for (const ModelVolume *volume : object.model_object()->volumes)
            if (volume->is_model_part())
                if (const Polygon &hull = projected_hull(*volume, trafo, cache); !hull.empty())
                    append(m_outline, hull.points);
        m_hull = Geometry::convex_hull(m_outline);
        if (m_hull.empty())
            return;
        for (const PrintObjectRegions::LayerRangeRegions &range : regions->layer_ranges)
            for (size_t i = 0; i < range.volume_regions.size(); ++i) {
                const PrintObjectRegions::VolumeRegion &part = range.volume_regions[i];
                if (part.region == nullptr || part.bbox == nullptr || part.model_volume == nullptr)
                    continue;
                const double z_lo = std::max(double(part.bbox->min().z()), double(range.layer_height_range.first));
                const double z_hi = std::min(double(part.bbox->max().z()), double(range.layer_height_range.second));
                if (z_hi <= z_lo)
                    continue;
                Polygons footprint{ projected_hull(*part.model_volume, trafo, cache) };
                if (part.parent >= 0)
                    footprint = intersection(footprint, Polygons{ m_hull });
                if (footprint.empty() || footprint.front().empty())
                    continue;
                Use use;
                use.footprint = footprint;
                use.z         = { { z_lo, z_hi } };
                this->set_filaments(use, part.region->config());

                // Paint sits on the part, or on the part under a modifier.
                const ModelVolume *painted = part.model_volume;
                for (int parent = part.parent; parent >= 0 && !painted->is_model_part(); parent = range.volume_regions[size_t(parent)].parent)
                    painted = range.volume_regions[size_t(parent)].model_volume;
                const auto paints = [i](const PrintObjectRegions::PaintedRegion &p) { return p.region != nullptr && p.parent == int(i); };
                if (painted == nullptr || !painted->is_mm_painted() ||
                    std::none_of(range.painted_regions.begin(), range.painted_regions.end(), paints)) {
                    m_uses.push_back(std::move(use));
                    continue;
                }
                const std::vector<PaintedArea> &areas = painted_areas(*painted, trafo, cache);
                // The colour of a painted face goes in as far as the middle of the part.
                const Point  size   = get_extents(footprint).size();
                const double inward = 0.5 * double(std::min(size.x(), size.y()));
                const auto   add    = [&](const PaintedArea &area, const PrintRegionConfig &config) {
                    if (area.hull.empty())
                        return;
                    Use of_paint;
                    of_paint.footprint = intersection(offset(area.hull, float(inward)), footprint);
                    for (const auto &[lo, hi] : area.z)
                        if (std::min(hi, z_hi) > std::max(lo, z_lo))
                            of_paint.z.emplace_back(std::max(lo, z_lo), std::min(hi, z_hi));
                    if (of_paint.footprint.empty() || of_paint.z.empty())
                        return;
                    this->set_filaments(of_paint, config);
                    m_uses.push_back(std::move(of_paint));
                };
                if (unlimited)
                    add(areas.front(), part.region->config());
                else
                    m_uses.push_back(use);
                for (const PrintObjectRegions::PaintedRegion &p : range.painted_regions)
                    if (paints(p) && p.extruder_id < areas.size())
                        add(areas[p.extruder_id], p.region->config());
            }
    }

    const std::vector<Use> &uses() const { return m_uses; }
    const Polygon          &hull() const { return m_hull; }

    // From `z` on the plate prints with `filament` only (a tool change set in the preview, one-filament plates).
    void switch_filament(double z, unsigned int filament_1based)
    {
        std::vector<Use> after;
        for (Use &use : m_uses) {
            Use rest = use;
            rest.z.clear();
            rest.filaments.clear();
            rest.shell_filaments.clear();
            this->add_filament(rest.filaments, int(filament_1based));
            std::vector<std::pair<double, double>> before;
            for (const auto &[lo, hi] : use.z) {
                if (lo < z)
                    before.emplace_back(lo, std::min(hi, z));
                if (hi > z)
                    rest.z.emplace_back(std::max(lo, z), hi);
            }
            use.z = std::move(before);
            if (!rest.z.empty())
                after.push_back(std::move(rest));
        }
        m_uses.erase(std::remove_if(m_uses.begin(), m_uses.end(), [](const Use &use) { return use.z.empty(); }), m_uses.end());
        append(m_uses, std::move(after));
    }

    // The physical filaments (0-based) a 1-based filament prints with.
    void add_filament(std::vector<unsigned int> &to, int filament_1based) const
    {
        if (filament_1based <= 0)
            return;
        const size_t     physical = m_print.config().filament_diameter.size();
        std::vector<int> ids{ filament_1based };
        if (size_t(filament_1based) > physical)
            m_print.mixed_filament_manager().expand_virtual_extruder_ids(ids, physical);
        for (int id : ids)
            if (id > 0 && size_t(id) <= physical)
                to.push_back(unsigned(id - 1));
        sort_remove_duplicates(to);
    }

private:
    // Not read here: whether the region has walls or infill at all. That can differ by nozzle, so it follows the map.
    void set_filaments(Use &use, const PrintRegionConfig &config) const
    {
        this->add_filament(use.filaments, config.wall_filament.value);
        this->add_filament(use.filaments, config.outer_wall_filament.value);
        this->add_filament(use.filaments, config.sparse_infill_filament.value);
        this->add_filament(use.shell_filaments, config.solid_infill_filament.value);
        this->add_filament(use.shell_filaments, config.top_surface_filament.value);
        this->add_filament(use.shell_filaments, config.bottom_surface_filament.value);
        if (config.ironing_type.value != IroningType::NoIroning)
            this->add_filament(use.shell_filaments, config.ironing_filament.value);
    }

    const Print      &m_print;
    Points            m_outline;
    Polygon           m_hull;
    std::vector<Use>  m_uses;
};

// (bottom, top) of every layer the object will print, in its own space.
std::vector<std::pair<double, double>> planned_layers(const Print &print, const PrintObject &object)
{
    SlicingParameters params = object.slicing_parameters();
    // A first layer raised for the nozzles on the bed follows the map.
    if (print.mixed_bed_first_layer().raised() && !params.has_raft()) {
        params.first_print_layer_height  = print.mixed_bed_first_layer().original;
        params.first_object_layer_height = print.mixed_bed_first_layer().original;
    }
    std::vector<coordf_t> profile;
    PrintObject::update_layer_height_profile(*object.model_object(), params, profile, &object);
    std::vector<std::pair<double, double>> out;
    if (profile.empty())
        return out;
    const std::vector<coordf_t> series = generate_object_layers(params, profile, object.config().precise_z_height.value);
    for (size_t i = 0; i + 1 < series.size(); i += 2)
        out.emplace_back(series[i], series[i + 1]);
    return out;
}

std::vector<bool> reaching(const ExtruderAreas &areas, Polygons footprint, const Point &shift, double max_z)
{
    for (Polygon &p : footprint)
        p.translate(shift);
    return extruders_reaching(areas, footprint, max_z);
}

bool all_of(const std::vector<bool> &v) { return std::all_of(v.begin(), v.end(), [](bool b) { return b; }); }
bool none_of(const std::vector<bool> &v) { return std::none_of(v.begin(), v.end(), [](bool b) { return b; }); }

// Support and brims come after what the walls ask: a filament the walls keep off one nozzle is not kept off the other too.
void keep_off(std::vector<std::set<int>> &limits, const std::vector<unsigned int> &filaments, const std::vector<bool> &reach)
{
    if (none_of(reach))
        return;
    for (const unsigned int filament : filaments) {
        bool left = false;
        for (size_t e = 0; e < reach.size(); ++e)
            left |= reach[e] && limits[e].count(int(filament)) == 0;
        if (left)
            for (size_t e = 0; e < reach.size(); ++e)
                if (!reach[e])
                    limits[e].insert(int(filament));
    }
}

} // namespace

bool FilamentMapDecisionCache::Grouping::same_question(const Grouping &other) const
{
    const auto same_demands = [](const std::vector<ReachDemand> &a, const std::vector<ReachDemand> &b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const ReachDemand &x, const ReachDemand &y) {
            return x.object == y.object && x.layers == y.layers && x.reached_by == y.reached_by && x.own == y.own && x.may_lay == y.may_lay;
        });
    };
    const auto loaded = [](const std::vector<std::vector<DynamicPrintConfig>> &spools) {
        size_t count = 0;
        for (const std::vector<DynamicPrintConfig> &nozzle : spools)
            count += nozzle.size();
        return count;
    };
    return mode == other.mode && max_work == other.max_work && layers == other.layers && limits == other.limits && ams_count == other.ams_count &&
           same_demands(supports, other.supports) && same_demands(brims, other.brims) && loaded(spools) == loaded(other.spools) &&
           !FilamentGroupUtils::machine_filaments_changed(spools, other.spools) && config.equals(other.config);
}

PlannedFilamentUse plan_filament_use(const Print &print, FilamentMapDecisionCache *cache)
{
    FilamentMapDecisionCache own_cache;
    if (cache == nullptr)
        cache = &own_cache;
    const PrintConfig  &config = print.config();
    const ExtruderAreas areas  = print.get_extruder_areas();
    const bool          limited = areas.count() == config.nozzle_diameter.size() && areas.multi() &&
                                  (areas.has_exclusive_regions() || areas.has_height_limits());
    const Vec3d         origin = print.get_plate_origin();
    PlannedFilamentUse  out;
    out.out_of_reach.resize(config.nozzle_diameter.size());

    std::vector<ObjectUses> objects;
    objects.reserve(print.objects().size());
    for (const PrintObject *object : print.objects())
        objects.emplace_back(print, *object, *cache);
    // The areas of volumes that are gone.
    std::set<ObjectID> present;
    for (const PrintObject *object : print.objects())
        for (const ModelVolume *volume : object->model_object()->volumes)
            present.insert(volume->id());
    const auto drop_gone = [&present](auto &kept) {
        for (auto it = kept.begin(); it != kept.end();)
            it = present.count(it->first) != 0 ? std::next(it) : kept.erase(it);
    };
    drop_gone(cache->painted);
    drop_gone(cache->outlines);

    std::vector<unsigned int> used;
    for (const ObjectUses &object : objects)
        for (const Use &use : object.uses()) {
            append(used, use.filaments);
            append(used, use.shell_filaments);
        }
    sort_remove_duplicates(used);
    if (const CustomGCode::Info &gcodes = print.model().get_curr_plate_custom_gcodes();
        used.size() == 1 && config.filament_diameter.size() > 1 && gcodes.mode == CustomGCode::MultiAsSingle &&
        print.custom_gcodes_at_height_apply())
        for (const auto &[z, filament] : custom_tool_changes(gcodes, print.mixed_filament_manager().total_filaments(config.filament_diameter.size())))
            for (size_t i = 0; i < objects.size(); ++i)
                objects[i].switch_filament(z - print.objects()[i]->slicing_parameters().object_print_z_min, filament);

    const bool by_object = config.print_sequence.value == PrintSequence::ByObject;
    // By layer, the objects' layers at one height are one layer.
    std::map<long long, std::vector<unsigned int>> plate_layers;
    std::vector<unsigned int>                      first_layer;
    // Support with a filament of its own, held back until the walls of every object are known.
    std::vector<std::pair<std::vector<unsigned int>, std::vector<bool>>> fixed_supports;
    for (size_t o = 0; o < objects.size(); ++o) {
        const PrintObject       &object  = *print.objects()[o];
        const ObjectUses        &planned = objects[o];
        const PrintObjectConfig &oc      = object.config();
        const double             base_z  = object.slicing_parameters().object_print_z_min;
        if (planned.hull().empty())
            continue;

        std::vector<unsigned int> own, own_first, support;
        const double              bottom = std::accumulate(planned.uses().begin(), planned.uses().end(), std::numeric_limits<double>::max(),
                                                           [](double z, const Use &use) { return std::min(z, use.bottom()); });
        double                    top    = 0.;
        Points                    foot;
        for (const Use &use : planned.uses()) {
            append(own, use.filaments);
            append(own, use.shell_filaments);
            top = std::max(top, use.top());
            if (use.bottom() <= std::max(bottom, 0.) + EPSILON) {
                append(own_first, use.filaments);
                append(own_first, use.shell_filaments);
                for (const Polygon &p : use.footprint)
                    append(foot, p.points);
            }
        }
        sort_remove_duplicates(own);
        sort_remove_duplicates(own_first);
        const bool supported    = object.has_support_material();
        const bool addons       = !supported && object.has_support_addons();
        bool       free_support = false;
        if (supported || addons) {
            for (const int filament : { oc.support_filament.value, supported ? oc.support_interface_filament.value : oc.support_filament.value })
                if (filament > 0)
                    planned.add_filament(support, filament);
                else
                    free_support = true;
            if (supported)
                append(support, object.support_group_interface_extruders_in_range(unsigned(config.filament_diameter.size())));
            sort_remove_duplicates(support);
        }

        // ---- the filaments of every layer
        const std::vector<std::pair<double, double>> layers = planned_layers(print, object);
        for (size_t i = 0; i < layers.size(); ++i) {
            const double              z = 0.5 * (layers[i].first + layers[i].second);
            std::vector<unsigned int> filaments = support;
            for (const Use &use : planned.uses()) {
                if (std::none_of(use.z.begin(), use.z.end(), [z](const auto &range) { return range.first <= z && z <= range.second; }))
                    continue;
                append(filaments, use.filaments);
                const auto at = [&layers](size_t layer) { return 0.5 * (layers[layer].first + layers[layer].second); };
                if (i < SHELL_LAYERS || at(i - SHELL_LAYERS) < use.bottom() || i + SHELL_LAYERS >= layers.size() || at(i + SHELL_LAYERS) > use.top())
                    append(filaments, use.shell_filaments);
            }
            sort_remove_duplicates(filaments);
            if (filaments.empty())
                continue;
            if (by_object)
                out.layers.push_back(std::move(filaments));
            else
                append(plate_layers[std::llround((base_z + layers[i].second) * 1000.)], filaments);
        }
        append(first_layer, own_first);
        append(first_layer, support);

        if (!limited)
            continue;
        // ---- what each nozzle reaches of it, copy by copy
        const double support_growth = std::max(0., oc.support_expansion.value) + oc.support_object_xy_distance.value +
                                      (is_tree(oc.support_type.value) ? TREE_SPREAD : 0.) + std::max(0., object.has_raft() ? oc.raft_expansion.value : 0.);
        const Polygons support_area = offset(planned.hull(), float(scale_(support_growth)));
        const Polygon  foot_hull    = Geometry::convex_hull(std::move(foot));
        const double   brim_width   = object.has_brim() && !foot_hull.empty() ? estimated_brim_width(object, foot_hull) : 0.;
        const Polygons brim_area    = brim_width > 0. ? offset(foot_hull, float(scale_(brim_width + oc.brim_object_gap.value))) : Polygons();
        for (const PrintInstance &instance : object.instances()) {
            const Vec3d at    = instance.model_instance->get_matrix().translation() - object.trafo().translation() - origin;
            const Point shift = scaled<coord_t>(Vec2d(at.x(), at.y()));
            for (const Use &use : planned.uses()) {
                const std::vector<bool> reach = reaching(areas, use.footprint, shift, base_z + use.top());
                for (size_t e = 0; e < reach.size(); ++e)
                    if (!reach[e]) {
                        out.out_of_reach[e].insert(use.filaments.begin(), use.filaments.end());
                        out.out_of_reach[e].insert(use.shell_filaments.begin(), use.shell_filaments.end());
                    }
            }
            if (!support.empty() || free_support)
                if (const std::vector<bool> reach = reaching(areas, support_area, shift, base_z + top); !all_of(reach) && !none_of(reach)) {
                    if (!support.empty())
                        fixed_supports.emplace_back(support, reach);
                    if (free_support && !own.empty()) {
                        ReachDemand demand;
                        demand.object     = object.id();
                        demand.support    = true;
                        demand.layers     = std::max<size_t>(layers.size(), 1);
                        demand.reached_by = reach;
                        demand.own        = own;
                        demand.may_lay    = own;
                        out.supports.push_back(std::move(demand));
                    }
                }
            if (!brim_area.empty())
                if (const std::vector<bool> reach = reaching(areas, brim_area, shift, 0.); !all_of(reach) && !none_of(reach)) {
                    ReachDemand demand;
                    demand.object     = object.id();
                    demand.reached_by = reach;
                    if (oc.brim_filament_id.value > 0)
                        planned.add_filament(demand.own, oc.brim_filament_id.value);
                    else
                        demand.own = own_first;
                    demand.may_lay = demand.own;
                    if (demand.own.empty())
                        continue;
                    out.brims.push_back(std::move(demand));
                }
        }
    }
    for (const auto &[filaments, reach] : fixed_supports)
        keep_off(out.out_of_reach, filaments, reach);

    if (!by_object)
        for (auto &[z, filaments] : plate_layers) {
            sort_remove_duplicates(filaments);
            out.layers.push_back(std::move(filaments));
        }
    // Filaments known only from the plate: a brim's or the prime tower's own, one a tool change names, or one missed above.
    // They need a place on the map too.
    if (!out.layers.empty()) {
        append(first_layer, print.extruders(true));
        std::set<unsigned int> known;
        for (const std::vector<unsigned int> &filaments : out.layers)
            known.insert(filaments.begin(), filaments.end());
        for (const unsigned int filament : first_layer)
            if (filament < config.filament_diameter.size() && known.insert(filament).second)
                out.layers.front().push_back(filament);
        sort_remove_duplicates(out.layers.front());
    }
    return out;
}

static std::vector<unsigned int> filaments_of(const PlannedFilamentUse &use)
{
    std::vector<unsigned int> used;
    for (const std::vector<unsigned int> &filaments : use.layers)
        append(used, filaments);
    sort_remove_duplicates(used);
    return used;
}

// The tower's size depends on how many nozzles print: a map that uses both, whatever the settings carry.
static std::vector<int> map_on_both_nozzles(const std::vector<unsigned int> &used, size_t filament_count)
{
    std::vector<int> map(filament_count, 1);
    for (size_t i = 1; i < used.size(); ++i)
        if (used[i] < map.size())
            map[used[i]] = 2;
    return map;
}

std::vector<std::set<int>> filaments_to_keep_off(const Print &print)
{
    const PlannedFilamentUse   use    = plan_filament_use(print);
    std::vector<std::set<int>> limits = use.out_of_reach;
    // A filament with walls or infill out of reach of both nozzles: neither is better.
    if (limits.size() == 2)
        for (const int filament : std::set<int>(limits[0]))
            if (limits[1].count(filament) != 0) {
                limits[0].erase(filament);
                limits[1].erase(filament);
            }
    const std::vector<unsigned int> used = filaments_of(use);
    const std::vector<int>          both = map_on_both_nozzles(used, print.config().filament_diameter.size());
    if (const std::vector<bool> tower = print.prime_tower_reach(&both); tower.size() == limits.size())
        keep_off(limits, used, tower);
    for (const std::vector<ReachDemand> *demands : { &use.supports, &use.brims })
        for (const ReachDemand &demand : *demands)
            if (demand.reached_by.size() == limits.size()) {
                // One filament on the reaching nozzle is enough; one that has to be there already will do.
                const bool met = std::any_of(demand.may_lay.begin(), demand.may_lay.end(), [&](unsigned int filament) {
                    for (size_t e = 0; e < limits.size(); ++e)
                        if (!demand.reached_by[e] && limits[e].count(int(filament)) == 0)
                            return false;
                    return true;
                });
                if (!met)
                    for (const unsigned int filament : demand.own) {
                        keep_off(limits, { filament }, demand.reached_by);
                        if (demand.support)
                            break;
                    }
            }
    return limits;
}

std::vector<int> decide_filament_map(Print &print, const PrintConfig &config, FilamentMapDecisionCache &cache)
{
    const size_t             filament_count = config.filament_diameter.size();
    const PlannedFilamentUse use            = plan_filament_use(print, &cache);
    if (use.layers.empty() || filament_count == 0)
        return {};
    const std::vector<unsigned int> used = filaments_of(use);

    const auto     &spools = print.get_extruder_filament_info();
    const bool      loaded = std::any_of(spools.begin(), spools.end(), [](const auto &nozzle) { return !nozzle.empty(); });
    FilamentMapMode mode   = config.filament_map_mode.value;
    if (print.get_ultra_force_match_mode())
        mode = FilamentMapMode::fmmAutoForMatch;

    // Moving things about asks for the same grouping again and again.
    FilamentMapDecisionCache::Grouping asked;
    asked.config = config;
    asked.config.wipe_tower_x.values.clear();
    asked.config.wipe_tower_y.values.clear();
    asked.layers    = use.layers;
    asked.spools    = spools;
    asked.ams_count = print.get_ultra_ams_count();
    asked.mode      = mode;
    asked.supports  = use.supports;
    asked.brims     = use.brims;

    const std::vector<std::set<int>>              physical = print.get_physical_unprintable_filaments(used);
    const std::map<int, std::set<NozzleVolumeType>> volumes = print.get_filament_unprintable_flow(used);
    const auto map_for = [&](const std::vector<std::set<int>> &limits, int64_t max_work) {
        asked.limits   = limits;
        asked.max_work = max_work;
        for (const FilamentMapDecisionCache::Grouping &kept : cache.groupings)
            if (kept.same_question(asked))
                return kept.map;
        const auto group = [&](const std::vector<std::set<int>> &barred, int64_t work) {
            return ToolOrdering::get_recommended_filament_maps(&print, use.layers, mode, physical, barred, volumes, {}, work);
        };
        MultiNozzleUtils::LayeredNozzleGroupResult grouping = group(limits, max_work);
        // Matched to the spools in the printer: a filament moved here could land where its spool is not.
        if (mode != FilamentMapMode::fmmAutoForMatch || !loaded)
            grouping = regroup_to_reach(config, use.supports, use.brims, std::move(grouping), physical, limits, volumes,
                                        [&](const std::vector<std::set<int>> &barred) { return group(barred, max_work / 2); });
        asked.map = grouping.get_extruder_map(false);
        asked.map.resize(filament_count, config.master_extruder_id.value);
        for (int &nozzle : asked.map)
            if (nozzle < 1 || size_t(nozzle) > config.nozzle_diameter.size())
                nozzle = std::clamp(config.master_extruder_id.value, 1, int(config.nozzle_diameter.size()));
        if (cache.groupings.size() >= FilamentMapDecisionCache::GROUPINGS)
            cache.groupings.erase(cache.groupings.begin());
        cache.groupings.push_back(asked);
        return asked.map;
    };
    const auto with_tower = [&](std::vector<std::set<int>> limits, const std::vector<int> &map) {
        const std::vector<bool> reach = print.prime_tower_reach(&map, &config);
        for (size_t e = 0; e < reach.size() && e < limits.size(); ++e)
            if (!reach[e])
                limits[e].insert(used.begin(), used.end());
        return limits;
    };

    std::vector<std::set<int>> limits = with_tower(use.out_of_reach, map_on_both_nozzles(used, filament_count));
    std::vector<int>           map    = map_for(limits, SEARCH_WORK);
    // The tower for that map can be another size.
    if (std::vector<std::set<int>> again = with_tower(limits, map); again != limits) {
        map    = map_for(again, SEARCH_WORK / 2);
        limits = std::move(again);
    }

    // The grouping knows nothing of nozzle sizes. A filament pinned to a size both nozzles have can be put on the rack beside
    // filaments of another size, which the printer refuses: look for a map with one size on the rack.
    const auto rack_sizes = [&](const std::vector<int> &m, size_t e) {
        std::vector<double> sizes;
        for (const auto &[filament, size] : rack_sizes_on_extruder(config, used, m, e))
            if (std::none_of(sizes.begin(), sizes.end(), [size = size](double d) { return same_nozzle_diameter(d, size); }))
                sizes.push_back(size);
        return sizes;
    };
    const auto unreached_support = [&use](std::vector<int> m) {
        for (int &nozzle : m)
            --nozzle;
        return std::count_if(use.supports.begin(), use.supports.end(), [&m](const ReachDemand &demand) { return !demand.met(m); });
    };
    if (has_used_rack_pins(config, used))
        for (size_t e = 0; e < limits.size(); ++e) {
            const std::vector<double> sizes = rack_sizes(map, e);
            if (sizes.size() < 2)
                continue;
            for (const double size : sizes) {
                std::vector<std::set<int>> one_size = limits;
                for (const auto &[filament, other] : rack_sizes_on_extruder(config, used, std::vector<int>(filament_count, int(e) + 1), e))
                    if (!same_nozzle_diameter(size, other))
                        one_size[e].insert(int(filament));
                // Only filaments the other nozzle can take: a limit on both would undo the one its walls set.
                if (std::any_of(one_size[e].begin(), one_size[e].end(), [&](int f) { return limits[e].count(f) == 0 && limits[1 - e].count(f) != 0; }))
                    continue;
                try {
                    const std::vector<int> other = map_for(one_size, SEARCH_WORK / 2);
                    if (rack_sizes(other, e).size() < 2 && unreached_support(other) <= unreached_support(map)) {
                        map = other;
                        break;
                    }
                } catch (const Slic3r::SlicingError &) {
                    // A pin holds one of them on the rack.
                }
            }
        }

    std::string text;
    for (const int nozzle : map)
        text += std::to_string(nozzle) + " ";
    BOOST_LOG_TRIVIAL(info) << "filament map decided before slicing (the nozzles differ): " << text;
    return map;
}

} // namespace Slic3r
