// Ordering of the tools to minimize tool switches.

#ifndef slic3r_ToolOrdering_hpp_
#define slic3r_ToolOrdering_hpp_

#include "../libslic3r.h"
#include "../MixedFilament.hpp"
#include "../ExtrusionEntityCollection.hpp" // IronedSurface
#include "../ParameterUtils.hpp" // LayerPrintSequence, used by make_cyclic_custom_seq
#include "../MultiNozzleUtils.hpp" // Ultra (dual-nozzle): grouping result types
#include "MixedLayeringTower.hpp"  // mixed layer heights with a prime tower: the tower join rule

#include <algorithm>
#include <utility>
#include <set>
#include <map>
#include <vector>
#include <functional>
#include <string>
#include <optional>

#include <boost/container/small_vector.hpp>

namespace Slic3r {

class Print;
class PrintObject;
class LayerTools;
namespace CustomGCode { struct Item; }
class PrintRegion;
struct PrintInstance;
struct ReachDemand;
class SupportReach;

// Object of this class holds information about whether an extrusion is printed immediately
// after a toolchange (as part of infill/perimeter wiping) or not. One extrusion can be a part
// of several copies - this has to be taken into account.
class WipingExtrusions
{
public:
    bool is_anything_overridden() const {   // if there are no overrides, all the agenda can be skipped - this function can tell us if that's the case
        return something_overridden;
    }

    // When allocating extruder overrides of an object's ExtrusionEntity, overrides for maximum 3 copies are allocated in place.
    typedef boost::container::small_vector<int32_t, 3> ExtruderPerCopy;

    // This is called from GCode::process_layer - see implementation for further comments:
    const ExtruderPerCopy* get_extruder_overrides(const ExtrusionEntity* entity, const PrintObject* object, int correct_extruder_id, size_t num_of_copies);
    int get_support_extruder_overrides(const PrintObject* object);
    int get_support_interface_extruder_overrides(const PrintObject* object);

    // This function goes through all infill entities, decides which ones will be used for wiping and
    // marks them by the extruder id. Returns volume that remains to be wiped on the wipe tower:
    float mark_wiping_extrusions(const Print& print, unsigned int old_extruder, unsigned int new_extruder, float volume_to_wipe);

    void ensure_perimeters_infills_order(const Print& print);

    // Without a prime tower: marks parts of the layer that `incoming` prints first, until `need` mm3 are through its nozzle
    // (PrimeIntoModel.hpp).
    // `order`: the layer's filaments as the export prints them. `loaded`: the one in hand before, negative when not known.
    // `visits`: with "Exclude objects" on, the copies in the export's order; otherwise null.
    void   mark_priming(const Print &print, const SupportReach &reach, unsigned int incoming, double need,
                        const std::vector<unsigned int> &order, int loaded, const std::vector<const PrintInstance *> *visits);
    // The mm3 marked for it that way.
    double planned_priming(unsigned int filament) const {
        auto it = m_priming.find(filament);
        return it == m_priming.end() ? 0. : it->second;
    }
    // Whether the layer has enough to prime it in, but not where "Exclude objects" allows it.
    bool   priming_lost_to_exclude_object(unsigned int filament) const { return m_priming_lost_to_exclude_object.count(filament) > 0; }

    bool is_overriddable(const ExtrusionEntityCollection& ee, const PrintConfig& print_config, const PrintObject& object, const PrintRegion& region) const;
    bool is_overriddable_and_mark(const ExtrusionEntityCollection& ee, const PrintConfig& print_config, const PrintObject& object, const PrintRegion& region) {
    	bool out = this->is_overriddable(ee, print_config, object, region);
    	this->something_overridable |= out;
    	return out;
    }

    // BBS
    bool is_support_overriddable(const ExtrusionRole role, const PrintObject& object) const;
    bool is_support_overriddable_and_mark(const ExtrusionRole role, const PrintObject& object) {
        bool out = this->is_support_overriddable(role, object);
        this->something_overridable |= out;
        return out;
    }

    bool is_support_overridden(const PrintObject* object) const {
        return support_map.find(object) != support_map.end();
    }

    bool is_support_interface_overridden(const PrintObject* object) const {
        return support_intf_map.find(object) != support_intf_map.end();
    }

    void set_layer_tools_ptr(const LayerTools* lt) { m_layer_tools = lt; }

    // Whether some copy of `object` prints this extrusion with another filament to take a flush.
    // (Negative: the usual filament, see get_extruder_overrides().)
    bool is_overridden_in_any_copy(const ExtrusionEntity *entity, const PrintObject *object) const {
        auto it = entity_map.find(std::make_tuple(entity, object));
        return it != entity_map.end() && std::any_of(it->second.begin(), it->second.end(), [](int32_t e) { return e >= 0; });
    }

    // For tests (shared tool pass S3): how many of `object`'s extrusions some copy prints with another filament to take a
    // flush.
    size_t overridden_entities(const PrintObject *object) const {
        size_t count = 0;
        for (const auto &[key, copies] : entity_map)
            if (std::get<1>(key) == object && std::any_of(copies.begin(), copies.end(), [](int32_t e) { return e != -1; }))
                ++count;
        return count;
    }

private:
    // `reaches`: only one of these; empty = any.
    int first_nonsoluble_extruder_on_layer(const PrintConfig& print_config, const std::function<bool(unsigned int)> &reaches = {}) const;
    int last_nonsoluble_extruder_on_layer(const PrintConfig& print_config, const std::function<bool(unsigned int)> &reaches = {}) const;

    // This function is called from mark_wiping_extrusions and sets extruder that it should be printed with (-1 .. as usual)
    void set_extruder_override(const ExtrusionEntity* entity, const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies);
    // BBS
    void set_support_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies);
    void set_support_interface_extruder_override(const PrintObject* object, size_t copy_id, int extruder, size_t num_of_copies);

    // Returns true in case that entity is not printed with its usual extruder for a given copy:
    bool is_entity_overridden(const ExtrusionEntity* entity, const PrintObject *object, size_t copy_id) const {
        auto it = entity_map.find(std::make_tuple(entity, object));
        return it == entity_map.end() ? false : it->second[copy_id] != -1;
    }

    std::map<std::tuple<const ExtrusionEntity*, const PrintObject *>, ExtruderPerCopy> entity_map;  // to keep track of who prints what
    // BBS
    std::map<const PrintObject*, int> support_map;
    std::map<const PrintObject*, int> support_intf_map;
    // By filament, the mm3 mark_priming() marked for it.
    std::map<unsigned int, double> m_priming;
    std::set<unsigned int>         m_priming_lost_to_exclude_object;
    bool something_overridable = false;
    bool something_overridden = false;
    const LayerTools* m_layer_tools = nullptr;    // so we know which LayerTools object this belongs to
};

// H2 preload (preload_all_filaments): layer 1's tool-sequence rule, factored out of ToolOrdering so
// it can be exercised without building a Print. Given layer 1's own (already ordered) sequence, the
// set of filaments used anywhere on the plate, and a filament -> physical-extruder lookup, returns
// layer 1's new sequence:
//
//     [ preload-only filaments ] ++ [ layer0_extruders, unchanged ]
//
// The preload-only filaments (used on the plate but not printed on layer 1) are grouped by physical
// extruder so each extruder's loads are consecutive, the group that layer 1's FIRST filament belongs
// to is placed last among them, and within a group filaments are ascending by id. Layer 1's own order
// is never reordered, so the result still ends on the filament layer 1 actually finishes with.
std::vector<unsigned int> preload_first_layer_tool_order(const std::vector<unsigned int> &layer0_extruders,
                                                         const std::vector<unsigned int> &used_filaments,
                                                         const std::function<int(unsigned int)> &extruder_of_filament);

class LayerTools
{
public:
    LayerTools(const coordf_t z) : print_z(z) {}

    // Changing these operators to epsilon version can make a problem in cases where support and object layers get close to each other.
    // In case someone tries to do it, make sure you know what you're doing and test it properly (slice multiple objects at once with supports).
    bool operator< (const LayerTools &rhs) const { return print_z < rhs.print_z; }
    bool operator==(const LayerTools &rhs) const { return print_z == rhs.print_z; }

    bool is_extruder_order(unsigned int a, unsigned int b) const;
    // The order this layer's extruders are printed in, given the extruder already loaded when the
    // layer starts. The G-code export and both wipe tower plans (Bambu WipeTower, WipeTower2) take
    // the order from here, so they cannot disagree about which tool changes a layer has. The list is
    // rotated to start with the loaded extruder, unless fixed_extruder_order says it must be printed
    // as it is. A negative or absent start extruder leaves it unchanged.
    std::vector<unsigned int> nominal_extruder_order(int start_extruder) const;
    bool has_extruder(unsigned int extruder) const { return std::find(this->extruders.begin(), this->extruders.end(), extruder) != this->extruders.end(); }

    // Resolve a 1-based filament ID the same way ToolOrdering::collect_extruders
    // schedules support: MixedFilamentManager::resolve plus the auto-row A/B
    // layer-height cycle (mixed_color_layer_height_a/_b). GCode support
    // bucketing must use this, not mixed_mgr->resolve() directly.
    unsigned int resolve_mixed_1based_at(unsigned int        filament_id,
                                         float               layer_print_z,
                                         float               layer_height,
                                         const PrintObject  *current_object) const;

    // Return a zero based extruder from the region, or extruder_override if overriden.
    unsigned int wall_filament(const PrintRegion &region) const;
    unsigned int outer_wall_filament(const PrintRegion &region) const;
    unsigned int sparse_infill_filament(const PrintRegion &region) const;
    unsigned int solid_infill_filament(const PrintRegion &region) const;
    // EdgeSlicer surface filaments: the top / bottom skin (top_surface_filament / bottom_surface_filament,
    // 0 = the outer wall's filament, resolved exactly as outer_wall_filament() resolves it).
    unsigned int top_surface_filament(const PrintRegion &region) const;
    unsigned int bottom_surface_filament(const PrintRegion &region) const;
    // EdgeSlicer: the ironing filament (ironing_filament > 0 only; 0 irons with the ironed surface's filament).
    unsigned int ironing_filament(const PrintRegion &region) const;
    // Zero based extruder of a fill extrusion of `role` (fill_filament_source()), or extruder_override.
    // `ironed`: the surface an ironing collection irons (ExtrusionEntityCollection::ironed_surface).
    unsigned int fill_filament(const PrintRegion &region, ExtrusionRole role, IronedSurface ironed = IronedSurface::Top) const;
	// Returns a zero based extruder this eec should be printed with, according to PrintRegion config or extruder_override if overriden.
	unsigned int extruder(const ExtrusionEntityCollection &extrusions, const PrintRegion &region) const;

    coordf_t 					print_z	= 0.;
    bool 						has_object = false;
    bool						has_support = false;
    // Zero based extruder IDs, ordered to minimize tool switches.
    std::vector<unsigned int> 	extruders;
    bool                        preserve_extruder_order = false;
    // The order of `extruders` was fixed by Cyclic tool-change ordering or a per-plate custom
    // sequence ("other layers print sequence"): every layer prints it as given, even when the
    // extruder loaded from the layer below sits later in the list (Orca #13582 semantics).
    bool                        fixed_extruder_order = false;
    // If per layer extruder switches are inserted by the G-code preview slider, this value contains the new (1 based) extruder, with which the whole object layer is being printed with.
    // If not overriden, it is set to 0.
    unsigned int 				extruder_override = 0;
    // Sequential layer index (0-based), used by mixed-filament resolution.
    int                         layer_index = 0;
    // Total number of object layers for the current print object.
    int                         object_layer_count = 0;
    // Actual layer height for this print_z where available.
    coordf_t                    layer_height = 0.;
    // Should a skirt be printed at this layer?
    // Layers are marked for infinite skirt aka draft shield. Not all the layers have to be printed.
    bool                        has_skirt = false;
    // Will there be anything extruded on this layer for the wipe tower?
    // Due to the support layers possibly interleaving the object layers,
    // wipe tower will be disabled for some support only layers.
    bool 						has_wipe_tower = false;
    // Number of wipe tower partitions to support the required number of tool switches
    // and to support the wipe tower partitions above this one.
    size_t                      wipe_tower_partitions = 0;
    coordf_t 					wipe_tower_layer_height = 0.;
    // print_z of the wipe tower layer this layer's tool changes print on. A layer too thin to be
    // its own tower layer joins the one below, keeping that layer's z and height.
    coordf_t                    wipe_tower_print_z = 0.;
    // Whether this layer finishes its wipe tower layer. Of a tower layer and the layers joined to
    // it, that is the last one changing tools, or the last one when none does.
    bool                        wipe_tower_layer_ends = true;
    bool                        joins_wipe_tower_layer_below() const { return has_wipe_tower && wipe_tower_print_z != print_z; }
    // Shared tool pass (S1, tests/spike_shared_tool_pass.md): the printed Zs this layer prints in one pass per filament,
    // ascending; the first is print_z (the anchor, the lowest member). Empty on a layer that prints at one Z, which is every
    // layer of an ordering built without the shared pass.
    std::vector<coordf_t>       member_zs;
    bool                        shared_pass() const { return member_zs.size() > 1; }
    // The highest Z the layer prints at: its top member's, else print_z.
    coordf_t                    top_z() const { return member_zs.empty() ? print_z : member_zs.back(); }
    // Custom G-code (color change, extruder switch, pause) to be performed before this layer starts to print.
    const CustomGCode::Item    *custom_gcode = nullptr;

    WipingExtrusions& wiping_extrusions() {
        m_wiping_extrusions.set_layer_tools_ptr(this);
        return m_wiping_extrusions;
    }

    // Mixed-filament resolution context (set by ToolOrdering during collect_extruders).
    const MixedFilamentManager *mixed_mgr    = nullptr;
    size_t                      num_physical = 0;
    // Optional mixed-layer cadence override from print settings.
    float                       mixed_layer_height_a    = 0.f;
    float                       mixed_layer_height_b    = 0.f;
    float                       mixed_base_layer_height = 0.2f;
    const PrintObject          *current_object = nullptr;
    // Mixed Z gradient rows pick their component per object (MixedFilamentManager::resolve_z_gradient).
    // collect_extruders resolves with current_object; after it, the G-code and the wipe planner name the object
    // whose extrusions they resolve through LayerToolsGradientObject, so they pick what collect_extruders planned.
    mutable const PrintObject  *gradient_object = nullptr;

private:
    // Resolve a 1-based filament ID through the mixed-filament manager for this layer.
    unsigned int resolve_mixed_1based(unsigned int filament_id) const;
    // Wave A fix-wave / C-1 (.superpowers/sdd/2026-08-31-paint-depth/wave-a-review.md): resolve a
    // 1-based filament id for a wall/gap-fill/infill role through the grouped-manual-pattern
    // resolution first (if the id is a mixed filament with a grouped manual pattern), falling
    // back to resolve_mixed_1based otherwise. Shared by wall_filament, sparse_infill_filament and
    // solid_infill_filament so the three lookups can never diverge again - see wall_filament's
    // own comment for why that mattered.
    unsigned int resolve_grouped_or_mixed_1based(const PrintRegion &region, unsigned int filament_id) const;
    // This object holds list of extrusion that will be used for extruder wiping
    WipingExtrusions m_wiping_extrusions;
};

// Names the object whose extrusions are resolved through a LayerTools for the scope's lifetime (see
// LayerTools::gradient_object), then restores the previous one.
class LayerToolsGradientObject
{
public:
    LayerToolsGradientObject(const LayerTools &layer_tools, const PrintObject *object)
        : m_layer_tools(layer_tools), m_previous(layer_tools.gradient_object)
    {
        m_layer_tools.gradient_object = object;
    }
    ~LayerToolsGradientObject() { m_layer_tools.gradient_object = m_previous; }
    LayerToolsGradientObject(const LayerToolsGradientObject &)            = delete;
    LayerToolsGradientObject &operator=(const LayerToolsGradientObject &) = delete;

private:
    const LayerTools  &m_layer_tools;
    const PrintObject *m_previous;
};

// Collision-free cache key for the flush-volume tool order of a layer.
// Snap/Orca packed the filament set and the previous tool into one integer with the previous-tool
// bit starting at offset 16. Edge stored that in a uint32_t, so `1 << (16 + id)` is undefined for
// id >= 16 and filament 17 (index 16) shares a bit with "previous tool was 1". Keep the two parts
// as a sorted filament list plus a separate previous-tool id so they cannot overlap, and so
// MAXIMUM_FILAMENT_NUMBER (64) is in range. Exposed for unit testing.
struct FlushOrderCacheKey {
    std::vector<unsigned int> filaments;        // sorted unique 0-based ids on the layer
    unsigned int              initial_extruder{~0u}; // ~0u if the layer has no predecessor

    bool operator<(const FlushOrderCacheKey &rhs) const
    {
        if (initial_extruder != rhs.initial_extruder)
            return initial_extruder < rhs.initial_extruder;
        return filaments < rhs.filaments;
    }

    bool operator==(const FlushOrderCacheKey &rhs) const
    {
        return initial_extruder == rhs.initial_extruder && filaments == rhs.filaments;
    }
};

// Shared tool pass, S1 (tests/spike_shared_tool_pass.md): what the plate-wide ordering decided about grouping layers of
// different objects into one pass per filament. Planned whenever mixed_layering_shared_pass is on; applied to the
// ordering's layers only when the constructor is asked to (Print asks for the plate ordering, with a prime tower (S2) or
// without one (S3)).
struct MixedLayeringSharedPlan
{
    bool        requested = false; // mixed_layering_shared_pass is on
    std::string refused;           // why the plate keeps one pass per Z ("" when the groups are used)
    size_t      layers        = 0; // printed Zs of the ordering
    size_t      groups        = 0; // layers once grouped (a Z alone counts as one)
    size_t      shared_groups = 0; // groups of more than one Z
    size_t      shared_layers = 0; // Zs in those groups
    double      widest        = 0.; // the largest span of a group (top member less the anchor)
    size_t      near_tower    = 0;  // objects within the clearance of the prime tower's footprint (they group with nothing)
    // S3: pairs of objects with a filament in common whose footprints are closer than the clearance (they do not group).
    size_t      close_pairs   = 0;
    // S3: the plate is one whose groups depend on where the objects and the tower stand (the key on, objects of different
    // layering, more than one filament, a printer and skirt that allow it). Print then makes the ordering again when an
    // object or the tower moves (an instance move or wipe_tower_x / y alone would not), so no group outlives the
    // clearance it was planned with.
    bool        watches_positions = false;
    // S3 review (c): the key is on and the objects differ in layering, so the plan also depends on the plate's custom
    // G-codes (a Z holding one stays alone) and on the skirt (decision 14). Print makes the ordering again when either
    // changes after slicing; a custom G-code alone or a skirt change alone would not.
    bool        watches_config = false;
    // S3: the plate has no prime tower (owner D5, 2026-12-12: such a plate groups when that saves tool changes).
    bool        without_tower = false;
    // Tool changes by the rotation model (mixed_layering_shared_tool_changes()), which decides.
    MixedLayeringSharedCount model;
    // The groups of more than one Z, each its member Zs ascending (the first is the anchor).
    std::vector<std::vector<coordf_t>> members;
    // When the grouped ordering was built: the tool changes of today's ordering and of the grouped one, and whether the
    // grouped one was kept (it has fewer).
    bool        built   = false;
    size_t      without = 0;
    size_t      with    = 0;
    bool        applied = false;
    // The grouped ordering was discarded after its build had written the nozzle grouping to the Print, so today's
    // ordering was built again to put the Print back (the last build wins).
    bool        rebuilt = false;
    bool        saves() const { return requested && refused.empty() && model.saves(); }
};

class ToolOrdering
{
public:
    // What the nozzle reach rules look at: the objects ordered here and the filaments the print uses, which have a nozzle
    // (0-based, sorted).
    struct ReachScope
    {
        const Print                     *print = nullptr;
        std::vector<const PrintObject *> objects;
        std::vector<unsigned int>        printing;

        bool uses(unsigned int filament) const { return std::binary_search(printing.begin(), printing.end(), filament); }
    };
    ToolOrdering() = default;

    // Tests only (S2 review (e)): while one of these lives, a grouped build is discarded as if it saved no tool change,
    // so a slice takes the path that rebuilds today's ordering.
    struct SharedPassDiscardForTests
    {
        SharedPassDiscardForTests() { s_shared_pass_discard_for_tests = true; }
        ~SharedPassDiscardForTests() { s_shared_pass_discard_for_tests = false; }
    };
    static inline bool s_shared_pass_discard_for_tests = false;

    // For the use case when each object is printed separately
    // (print->config().print_sequence == PrintSequence::ByObject is true).
    ToolOrdering(const PrintObject &object, unsigned int first_extruder, bool prime_multi_material = false);

    // For the use case when all objects are printed at once.
    // (print->config().print_sequence == PrintSequence::ByObject is false).
    // Shared tool pass (S1): with mixed_layering_shared_pass on, the groups are planned (shared_pass()); the layers are
    // grouped only when apply_shared_pass is true and the grouped ordering has fewer tool changes. Print passes true for
    // the plate ordering, the tower's (S2) and, on a plate without a tower, the export's (S3).
    ToolOrdering(const Print& print, unsigned int first_extruder, bool prime_multi_material = false, bool apply_shared_pass = false);

    void 				clear() {
        m_layer_tools.clear(); m_tool_order_cache.clear(); m_shared_member_z.clear(); m_object_filaments.clear(); m_shared_pass = MixedLayeringSharedPlan();
    }

    // Only valid where Print::custom_gcodes_at_height_apply():
	// Assign a pointer to a custom G-code to the respective ToolOrdering::LayerTools.
	// Ignore color changes, which are performed on a layer and for such an extruder, that the extruder will not be printing above that layer.
	// If multiple events are planned over a span of a single layer, use the last one.
	void 				assign_custom_gcodes(const Print &print);

    // Get the first extruder printing, including the extruder priming areas, returns -1 if there is no layer printed.
    unsigned int   		first_extruder() const { return m_first_printing_extruder; }

    // Get the first extruder printing the layer_tools, returns -1 if there is no layer printed.
    unsigned int   		last_extruder() const { return m_last_printing_extruder; }

    // For a multi-material print, the printing extruders are ordered in the order they shall be primed.
    const std::vector<unsigned int>& all_extruders() const { return m_all_printing_extruders; }

    // Find LayerTools with the closest print_z.
    const LayerTools&	tools_for_layer(coordf_t print_z) const;
    LayerTools&			tools_for_layer(coordf_t print_z) { return const_cast<LayerTools&>(std::as_const(*this).tools_for_layer(print_z)); }
    // Shared tool pass (S2): whether the layers are grouped (some layer prints several member Zs), and the Z of the layer
    // a printed Z prints in: its group's anchor for a member above the anchor, else print_z itself.
    bool                has_shared_pass_groups() const { return ! m_shared_member_z.empty(); }
    coordf_t            shared_pass_anchor_z(coordf_t print_z) const;

    const LayerTools&   front()       const { return m_layer_tools.front(); }
    const LayerTools&   back()        const { return m_layer_tools.back(); }
    std::vector<LayerTools>::const_iterator begin() const { return m_layer_tools.begin(); }
    std::vector<LayerTools>::const_iterator end()   const { return m_layer_tools.end(); }
    bool 				empty()       const { return m_layer_tools.empty(); }
    std::vector<LayerTools>& layer_tools() { return m_layer_tools; }
    bool 				has_wipe_tower() const { return ! m_layer_tools.empty() && m_first_printing_extruder != (unsigned int)-1 && m_layer_tools.front().has_wipe_tower; }
    // Mixed layer heights with a prime tower: the plate-wide ordering of a plate Print::wipe_tower_mixed_layering() accepted.
    bool                mixed_layering() const { return m_mixed_layering.on(); }
    // Shared tool pass (S1): the plan for this plate (empty unless mixed_layering_shared_pass is on).
    const MixedLayeringSharedPlan &shared_pass() const { return m_shared_pass; }
    // A print-by-object plate on a grouping-model machine (H2D/H2C/X2D) skips the grouping of
    // reorder_extruders_for_minimum_flush_volume(); this groups it from the plate's own filament
    // map (manual mode) for the given per-layer filament lists. See Print::group_print_by_object.
    static MultiNozzleUtils::LayeredNozzleGroupResult group_by_plate_map(Print *print, const std::vector<std::vector<unsigned int>> &layer_filaments);
    // A print-by-object plate on a one-extruder printer whose rack hotends count as extruders (H3C,
    // handle_hotend_as_extruder) skips that grouping too, and group_by_plate_map does not cover it. This
    // groups it as the by-layer pass does (the plate's grouping mode, the unprintable filaments, the rack
    // nozzle size check) from the per-layer filament lists of the objects in print order, stores the result
    // on the Print and writes the filament map into its configs, as Bambu Studio's ByObjectPrintData::build
    // does for a plate without a dynamic nozzle map. A null result is stored when nothing is printed.
    static void group_print_by_object_hotends(Print *print, const std::vector<std::vector<unsigned int>> &layer_filaments);

    // True when this extruder (as it appears in LayerTools::extruders - this already
    // covers support / support-interface extruders and anything the wipe tower touches
    // for that layer, since those are folded into LayerTools::extruders by
    // collect_extruders()) has no later extrusion layer than the one at print_z.
    // print_z is compared (with EPSILON) against the print_z of the extruder's last
    // LayerTools entry, so it does not matter which object / support layer produced it.
    // An extruder missing from m_last_layer_per_extruder is conservatively treated as
    // NOT finished (kept heated) - it never printed anything we know about, so we must
    // not assume it is safe to shut off.
    bool                is_last_extrusion_layer(coordf_t print_z, unsigned int extruder_id) const;

private:
    // The plate-wide constructor's body. `groups`: the shared pass groups (member Zs, ascending) its layers are merged
    // into; empty for one layer per printed Z.
    void                build(const Print &print, unsigned int first_extruder, bool prime_multi_material,
                              const std::vector<std::vector<coordf_t>> &groups);
    // Shared tool pass (S1): the groups for this ordering's layers (built with no groups).
    MixedLayeringSharedPlan plan_shared_pass(const Print &print) const;
    void				initialize_layers(std::vector<coordf_t> &zs);
    // initialize_layers(), then every group's Zs merged into one layer at its anchor (member_zs), and the non-anchor
    // members put in m_shared_member_z.
    void                initialize_layers(std::vector<coordf_t> &zs, const std::vector<std::vector<coordf_t>> &groups);
    void 				collect_extruders(const PrintObject &object, const std::vector<std::pair<double, unsigned int>> &per_layer_extruder_switches);
    void				reorder_extruders(unsigned int last_extruder_id);
    // BBS
    void                reorder_extruders(std::vector<unsigned int> tool_order_layer0);
    void 				fill_wipe_tower_partitions(const PrintConfig &config, coordf_t object_bottom_z, coordf_t max_layer_height);
    bool                insert_wipe_tower_extruder();   
    // H2 preload (preload_all_filaments): prepend every plate filament that layer 1 does not
    // already print to layer 1's tool sequence, so the prime tower performs a real toolchange
    // for each of them on layer 1. Returns true when it changed the first layer.
    bool                apply_preload_all_filaments();
    void                mark_skirt_layers(const PrintConfig &config, coordf_t max_layer_height);
    void 				collect_extruder_statistics(bool prime_multi_material);
    void                reorder_extruders_for_minimum_flush_volume();
    ReachScope          reach_scope() const;
    // One copy of a part a flush may go into, near the edge of a nozzle's reach, whose own filament is not on the layer.
    struct UnownedPart
    {
        LayerTools                      &lt;
        const PrintObject               &object;
        const PrintInstance             &copy;
        coordf_t                         print_z;
        const ExtrusionEntityCollection &part;
        unsigned int                     own;
    };
    void                for_each_unowned_part(const ReachScope &scope, const SupportReach &reach, const std::function<void(const UnownedPart &)> &visit);
    // What the free supports, and the parts above, ask of the filament map: per object, the layers a nozzle does not reach
    // and the filaments that may print them, the layer's and the object's own.
    std::vector<ReachDemand> support_reach_demands();
    // Dual-nozzle reach: where no filament of a layer has a nozzle that reaches a free support, or a part a flush may go
    // into, schedules one whose nozzle does: the object's own, else any the print uses. Needs the filament map, so it runs
    // after the grouping. The export picks the support's filament with the same function (support_layer_filaments).
    void                schedule_reaching_filaments();
    // The parts of it. Also before the filaments of a manual map are grouped, where it may add one no layer has yet.
    void                schedule_reaching_parts();
    void                restore_first_layer_order();
    // Every layer's filament order, nozzle by nozzle, by Bambu Studio's reorder_filaments_for_multi_nozzle_extruder (the
    // routine the filament grouping scores its maps with): each nozzle's filaments ordered by its extruder's flush matrix
    // from what that nozzle holds. The first layer, layers that keep their order and the layers get_custom_seq names keep
    // theirs. Empty when it does not apply (no grouping result, a filament outside the matrices).
    std::vector<std::vector<unsigned int>> order_layers_by_nozzle(const PrintConfig                          &print_config,
                                                                  const std::function<bool(int, std::vector<int> &)> &get_custom_seq,
                                                                  bool                                                grouped);

    // Ultra (dual-nozzle): per-slice grouping inputs, and the compute entry that turns them into a
    // filament->nozzle grouping result. Only invoked for grouping-model machines (H2D/H2C/X2D); classic
    // machines skip this path entirely. See reorder_extruders_for_minimum_flush_volume().
    struct LayerData {
        std::vector<std::vector<unsigned int>>       layer_filaments;
        std::vector<unsigned int>                    used_filaments;
        std::vector<std::set<int>>                   physical_unprintables;
        std::vector<std::set<int>>                   geometric_unprintables;
        std::map<int, std::set<NozzleVolumeType>>    filament_unprintable_volumes;
    };
    LayerData collect_layer_and_unprintable_data();

public:
    // The filament -> nozzle map of a plate that prints `layer_filaments`, in `mode`.
    static MultiNozzleUtils::LayeredNozzleGroupResult get_recommended_filament_maps(
        Print*                                            print,
        const std::vector<std::vector<unsigned int>>&     layer_filaments,
        const FilamentMapMode                             mode,
        const std::vector<std::set<int>>&                 physical_unprintables,
        const std::vector<std::set<int>>&                 geometric_unprintables,
        const std::map<int, std::set<NozzleVolumeType>>&  unprintable_volumes,
        const std::unordered_map<int, int>&               nozzle_status = {},
        // Above 0: the search for a map is limited by its work (ClusteringBudget::max_work) and not by the clock, so it is quick
        // and finds the same map on every computer. Plates of many filaments and layers can get another map than without.
        int64_t                                           max_work = 0);

private:
    // BBS
    std::vector<unsigned int> generate_first_layer_tool_order(const Print& print);
    std::vector<unsigned int> generate_first_layer_tool_order(const PrintObject& object);
    void                      update_mixed_layer_height_settings();
    // The physical filament (1-based) a configured wall filament prints the first object layer with: itself, or what a
    // mixed one resolves to on the first object that has it there.
    unsigned int              first_layer_wall_filament(unsigned int filament_id_1based) const;

    // Resolve a 1-based filament ID through the mixed-filament manager.
    // Returns the resolved physical extruder (1-based).  If the ID is not a
    // mixed filament or no manager is set, returns the input unchanged.
    unsigned int resolve_mixed(unsigned int filament_id_1based,
                               int          layer_index,
                               float        layer_print_z = 0.f,
                               float        layer_height  = 0.f,
                               const PrintObject* current_object = nullptr) const;

    std::vector<LayerTools>    m_layer_tools;
    // First printing extruder, including the multi-material priming sequence.
    unsigned int               m_first_printing_extruder = (unsigned int)-1;
    // Final printing extruder.
    unsigned int               m_last_printing_extruder  = (unsigned int)-1;
    // All extruders, which extrude some material over m_layer_tools.
    std::vector<unsigned int>  m_all_printing_extruders;
    // Map: extruder_id -> print_z of the last layer it is used on
    std::map<unsigned int, coordf_t> m_last_layer_per_extruder;
    // Flush-volume tool-order cache. Key is the layer's filament set plus the
    // tool that was active before the layer; see FlushOrderCacheKey.
    std::map<FlushOrderCacheKey, std::vector<uint8_t>> m_tool_order_cache;
    const DynamicPrintConfig*  m_print_full_config = nullptr;
    const PrintConfig*         m_print_config_ptr = nullptr;
    const PrintObject*         m_print_object_ptr = nullptr;
    // Whether "flush into infill / objects / support" can act on this ordering, so an extrusion it may take needs no tool
    // of its own. False without the plate's tower: nothing is flushed into the print.
    bool                       m_flush_into_extrusions = true;
    // Ultra (dual-nozzle): non-const handle to the owning Print, set in the Print constructor so the
    // grouping compute can store its result. Null in the ByObject/PrintObject path (grouping is skipped
    // there anyway). See reorder_extruders_for_minimum_flush_volume().
    Print*                     m_print = nullptr;
    // Orca #12781: Print::wipe_tower_type() == Type1 (always so on Bambu Lab printers).
    bool                       m_wipe_tower_type1 = false;
    // Mixed layer heights with a prime tower (Print::wipe_tower_mixed_layering()), from mixed_layering_tower_params():
    // finest = the finest object layer height, which the tower layers follow; another object's layer closer than this to
    // the tower layer below joins it. Over a variable layer height profile (PR 3, Print::wipe_tower_mixed_layering_local())
    // local holds the objects' sliced layers, from which that threshold is taken per Z. finest 0 = off (the per-object
    // ordering, and every plate whose objects share one layer height): only the minimum layer height joins.
    MixedLayeringTowerParams   m_mixed_layering;
    // Shared tool pass (S1).
    MixedLayeringSharedPlan    m_shared_pass;
    // Shared tool pass: what a group spans less than (join_below()). m_mixed_layering on a prime tower plate; on a plate
    // without a tower whose objects differ in layering (Print::shared_pass_layering_without_tower(), S3) the same params,
    // which only the grouping reads: the tower layers and their joins stay off there.
    MixedLayeringTowerParams   m_shared_layering;
    // The member Zs of shared pass groups that are not the anchor, ascending, each with its anchor's print_z:
    // tools_for_layer() finds a member's layer through it. Empty without groups.
    std::vector<std::pair<coordf_t, coordf_t>> m_shared_member_z;
    // Shared tool pass: per object, the filaments collect_extruders() really put on its layers (0-based).
    std::vector<std::vector<unsigned int>>     m_object_filaments;
    // While collect_extruders() runs for one object of build(): where its filaments go (not owned).
    std::vector<unsigned int>                 *m_collect_object_filaments = nullptr;
    // Mixed filament support: pointer to manager (owned by Print) and
    // number of physical extruders.
    const MixedFilamentManager* m_mixed_mgr    = nullptr;
    size_t                      m_num_physical  = 0;
    float                       m_mixed_layer_height_a    = 0.f;
    float                       m_mixed_layer_height_b    = 0.f;
    float                       m_mixed_base_layer_height = 0.2f;
};

FlushOrderCacheKey make_flush_order_cache_key(const std::vector<unsigned int> &extruders,
                                              std::optional<unsigned int>      initial_extruder_id);

// Parse the user defined cyclic toolchange sequence ("3,2 , 1 , 4") into 0-based filament indices.
// Out-of-range entries, duplicates and non-numeric tokens are dropped, so a partially valid string
// still orders the filaments it does name. Exposed for unit testing.
std::vector<unsigned int> parse_cyclic_order(const std::string& str, unsigned int number_of_extruders);

// The hand-set (Manual) 1-based filament -> extruder map the grouping works on, made whole: a map shorter than the
// filaments (a filament added after the map was made) gives the missing ones the master extruder (1-based, clamped to
// the extruders), and on a one-extruder machine (P3C, H3C) every filament is on extruder 1 whatever the map says (a map
// made for an H2C). Covers filament_count entries and every used filament. Exposed for unit testing.
std::vector<int> complete_manual_filament_map(std::vector<int> map, size_t filament_count, const std::vector<unsigned int>& used_filaments,
                                              int master_extruder, size_t extruder_count);
// The filament map in these settings, made whole where a plate prints with it: a two-nozzle Bambu plate with a manual map or
// printed by object. After a filament is added the map can be shorter than the filaments; the grouping then gives the missing
// ones the master extruder, so the cut, the temperatures and the prime tower estimate have to as well. Any other map is
// returned as it is.
std::vector<int> whole_filament_map(const ConfigBase &config);

// An automatic map that leaves a brim or a free support out of reach of every filament that may print it is made again,
// once, with filaments kept off the nozzles that do not reach them (`regroup` groups with those limits). Returns the
// better map.
MultiNozzleUtils::LayeredNozzleGroupResult regroup_to_reach(
    const PrintConfig                                &config,
    std::vector<ReachDemand>                          supports,
    const std::vector<ReachDemand>                   &brims,
    MultiNozzleUtils::LayeredNozzleGroupResult        grouping,
    const std::vector<std::set<int>>                 &physical_unprintables,
    const std::vector<std::set<int>>                 &geometric_unprintables,
    const std::map<int, std::set<NozzleVolumeType>>  &unprintable_volumes,
    const std::function<MultiNozzleUtils::LayeredNozzleGroupResult(const std::vector<std::set<int>> &)> &regroup);

namespace GroupReorder {
// Each extruder's filaments x filaments flush matrix the filament grouping scores maps with, times its flush
// multiplier: one flush_volumes_matrix block per nozzle, or the single matrix whole for every nozzle. The diagonal is
// always 0 (a filament never flushes into itself), whatever the project's matrix says. Exposed for unit testing.
std::vector<std::vector<std::vector<float>>> prepare_flush_matrices(const PrintConfig &print_config);
} // namespace GroupReorder

// Classic DP flush-volume solver used by reorder_extruders_for_minimum_flush_volume.
// Snapmaker #754: exposed so Catch2 can drive the wipe_volumes OOB guard without constructing a Print.
std::vector<unsigned int> get_extruders_order(const std::vector<std::vector<float>> &wipe_volumes,
                                              std::vector<unsigned int>              all_extruders,
                                              std::optional<unsigned int>            start_extruder_id);

// The physical filament (1-based) a print-wide ToolOrdering schedules when a layer of `object`
// names `filament_id_1based` at (layer_index, print_z, height): ToolOrdering::resolve_mixed for a
// ToolOrdering built from the whole print, usable before one exists. Physical ids pass through.
// The support filament matching pass uses it to turn a mixed row's virtual id into the tool the
// support will actually print with (a virtual id is no tool: GCode and the tower index per-filament
// tables with it).
unsigned int resolve_mixed_for_print_object(const PrintObject &object, unsigned int filament_id_1based,
                                            int layer_index, float print_z, float height);

// Reorder a layer's 0-based filaments for cyclic ordering: ascending by default, or following
// cyclic_order when non-empty. Filaments absent from the sequence keep ascending order after
// the listed ones. Exposed for unit testing.
void apply_cyclic_order(std::vector<unsigned int>& filaments, const std::vector<unsigned int>& cyclic_order);

// The filament-index range a cyclic sequence is validated against: physical filaments plus the
// enabled mixed ones, i.e. exactly the indices ToolOrdering itself uses. Deliberately not the
// sqrt of the flush matrix, so a short flush_volumes_matrix cannot silently truncate a user
// sequence. number_of_extruders is only the fallback when there is no physical count at all.
// Exposed for unit testing.
unsigned int cyclic_filament_count(size_t num_physical, const MixedFilamentManager *mixed_mgr, unsigned int number_of_extruders);

// Derive a cyclic base order from the plate's customized filament sequence (the per-plate
// "other layers print sequence" ranges): the first customized range with a usable sequence
// supplies the order, its 1-based filament numbers converted to 0-based indices. Entries
// outside [1, filament_count] and duplicates are dropped, mirroring parse_cyclic_order.
// Returns empty when nothing is customized, leaving the caller the plain ascending order.
// Exposed for unit testing.
std::vector<unsigned int> cyclic_order_from_customized_sequence(
    const std::vector<LayerPrintSequence> &other_layers_seqs, unsigned int filament_count);

// Build the per-layer custom-sequence callback used by reorder_extruders_for_minimum_flush_volume.
// An explicit other_layers_print_sequence always wins; otherwise, under cyclic ordering, the layer
// is reordered by cyclic_order - except layer 0, which keeps its adhesion-optimized order unless
// cyclic_first_layer is set. Returns false when the layer should keep the order it already has.
// Exposed for unit testing.
std::function<bool(int, std::vector<int>&)> make_cyclic_custom_seq(
    const std::vector<LayerPrintSequence>        &other_layers_seqs,
    const std::vector<std::vector<unsigned int>> &layer_filaments,
    bool                                          use_cyclic_ordering,
    bool                                          cyclic_first_layer,
    const std::vector<unsigned int>              &cyclic_order);


} // namespace SLic3r

#endif /* slic3r_ToolOrdering_hpp_ */
