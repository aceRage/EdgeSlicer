#include "SupportFilament.hpp"

#include "../AdaptiveLayerMerge.hpp"
#include "../BrimFilament.hpp"
#include "../ClipperUtils.hpp"
#include "../ExtruderAreas.hpp"
#include "../ExtrusionEntityCollection.hpp"
#include "../Layer.hpp"
#include "../Print.hpp"
#include "../PrintConfig.hpp"
#include "ToolOrdering.hpp"

#include <algorithm>
#include <cmath>
#include <map>

namespace Slic3r {

namespace {

// How far a line may lie outside a nozzle's area or above its height and still count as reached, mm. Round-off only.
constexpr double SUPPORT_REACH_TOLERANCE_XY = 0.1;
constexpr double SUPPORT_REACH_TOLERANCE_Z  = 0.01;

bool nozzles_reach_differently(const Print &print, const ExtruderAreas &areas)
{
    const size_t extruders = print.config().nozzle_diameter.size();
    return print.is_BBL_printer() && extruders >= 2 && is_bambu_grouping_machine(print.config(), extruders) && areas.multi() &&
           areas.count() <= extruders && (areas.has_exclusive_regions() || areas.has_height_limits());
}

// The center lines, as the G-code has them.
void append_support_points(const ExtrusionEntityCollection &fills, bool base, bool interface_part, Points &points)
{
    for (const ExtrusionEntity *entity : fills.entities) {
        if (entity->is_collection()) {
            append_support_points(static_cast<const ExtrusionEntityCollection &>(*entity), base, interface_part, points);
            continue;
        }
        const ExtrusionRole role = entity->role();
        if (role == erSupportMaterialInterface || role == erIroning ? interface_part : base)
            entity->collect_points(points);
    }
}

} // namespace

SupportReach::SupportReach(const Print &print)
{
    if (!print.is_BBL_printer())
        return;
    const ExtruderAreas areas = print.get_extruder_areas();
    if (!nozzles_reach_differently(print, areas))
        return;
    for (size_t e = 0; e < areas.count(); ++e) {
        Area &area     = m_areas.emplace_back();
        area.polygons  = offset(areas.printable[e], float(scale_(SUPPORT_REACH_TOLERANCE_XY)), jtMiter, 3.);
        area.box       = get_extents(area.polygons);
        const Point size = area.box.size();
        area.rectangle = area.polygons.size() == 1 && area.polygons.front().size() == 4 &&
                         std::abs(area.polygons.front().area() - double(size.x()) * double(size.y())) <= scaled<double>(1.);
        area.height    = areas.height_limit(e);
    }
    // As complete_manual_filament_map() makes a short map whole.
    m_master_extruder = std::clamp(print.config().master_extruder_id.value, 1, int(m_areas.size())) - 1;
    for (int extruder : print.config().filament_map.values)
        m_filament_extruder.push_back(extruder >= 1 && extruder <= int(m_areas.size()) ? extruder - 1 : m_master_extruder);
}

int SupportReach::extruder_of(unsigned int filament) const
{
    return filament < m_filament_extruder.size() ? m_filament_extruder[filament] : m_master_extruder;
}

unsigned SupportReach::extruders_reaching(const PrintObject &object, const SupportLayer &layer, const Points &points) const
{
    unsigned          reaching = this->all_extruders();
    const BoundingBox box(points);
    for (size_t e = 0; e < m_areas.size(); ++e) {
        const Area &area    = m_areas[e];
        bool        reaches = area.height <= 0. || points.empty() || layer.print_z <= area.height + SUPPORT_REACH_TOLERANCE_Z;
        for (const PrintInstance &instance : object.instances()) {
            if (!reaches || points.empty())
                break;
            const Point shift = instance.shift_without_plate_offset();
            reaches = area.box.contains(BoundingBox(box.min + shift, box.max + shift)) &&
                      (area.rectangle || std::all_of(points.begin(), points.end(),
                                                     [&area, &shift](const Point &p) { return point_in_area(p + shift, area.polygons); }));
        }
        if (!reaches)
            reaching &= ~(1u << e);
    }
    return reaching;
}

bool SupportReach::extruder_reaches(int extruder, const PrintInstance &copy, double print_z, const ExtrusionEntity &entity) const
{
    if (m_areas.empty())
        return true;
    const Area &area = m_areas[size_t(extruder)];
    if (area.height > 0. && print_z > area.height + SUPPORT_REACH_TOLERANCE_Z)
        return false;
    Points points;
    entity.collect_points(points);
    const Point shift = copy.shift_without_plate_offset();
    return std::all_of(points.begin(), points.end(), [&area, &shift](const Point &p) {
        return area.box.contains(p + shift) && (area.rectangle || point_in_area(p + shift, area.polygons));
    });
}

bool SupportReach::all_reach(const PrintInstance &copy, double print_z, const BoundingBox &box) const
{
    if (! box.defined)
        return true;
    const Point   shift  = copy.shift_without_plate_offset();
    const Polygon placed = BoundingBox(box.min + shift, box.max + shift).polygon();
    return std::all_of(m_areas.begin(), m_areas.end(), [&placed, print_z](const Area &area) {
        return (area.height <= 0. || print_z <= area.height + SUPPORT_REACH_TOLERANCE_Z) &&
               (area.rectangle ? area.box.contains(get_extents(placed)) : diff(Polygons{ placed }, area.polygons).empty());
    });
}

unsigned SupportReach::extruders_reaching(const PrintObject &object, const SupportLayer &layer, bool base, bool interface_part) const
{
    Points points;
    append_support_points(layer.support_fills, base, interface_part, points);
    return this->extruders_reaching(object, layer, points);
}

unsigned SupportReach::extruders_reaching(const PrintObject &object, const SupportLayer &layer, const ExtrusionEntityCollection &fills) const
{
    Points points;
    append_support_points(fills, true, true, points);
    return this->extruders_reaching(object, layer, points);
}

SupportFilaments support_layer_filaments(const Print &print, const PrintObject &object, const SupportLayer &support_layer,
                                         const LayerTools &layer_tools, const std::vector<unsigned int> &layer_filaments,
                                         const SupportReach &reach)
{
    const ExtrusionRole role              = support_layer.support_fills.role();
    const bool          has_support       = role == erMixed || role == erSupportMaterial || role == erSupportTransition;
    const bool          has_interface     = support_role_needs_interface_extruder(role);
    const unsigned int  first_extruder_id = layer_filaments.front();
    // Extruder ID of the support base. -1 if "don't care".
    // Mixed virtual IDs must be resolved the same way ToolOrdering::collect_extruders
    // does (LayerTools::resolve_mixed_1based_at -> resolve_mixed_with_layer_heights),
    // including the auto-row A/B layer-height cycle. mixed_mgr->resolve() alone
    // files support under a tool that is not in layer_tools.extruders, and
    // process_layer skips it.
    auto resolve_mixed_filament_0based = [&](int filament_1based) -> unsigned int {
        if (filament_1based <= 0)
            return (unsigned int) -1;
        const unsigned int id1 = layer_tools.resolve_mixed_1based_at(unsigned(filament_1based),
                                                                     float(support_layer.print_z),
                                                                     float(support_layer.height),
                                                                     &object);
        return id1 >= 1 ? id1 - 1 : (unsigned int) -1;
    };
    unsigned int support_extruder = resolve_mixed_filament_0based(object.config().support_filament.value);
    // Shall the support be printed with the active extruder, preferably with non-soluble, to avoid tool changes?
    bool support_dontcare = object.config().support_filament.value == 0;
    // Extruder ID of the support interface. -1 if "don't care".
    unsigned int interface_extruder = resolve_mixed_filament_0based(object.config().support_interface_filament.value);
    // Shall the support interface be printed with the active extruder, preferably with non-soluble, to avoid tool changes?
    bool interface_dontcare = object.config().support_interface_filament.value == 0;

    // Ultra (support groups, plan 2026-09-02 2c): the extruders a support group pins
    // for ITS OWN part's interface. They live in SupportLayer::interface_by_extruder
    // and are emitted from there; everything still in support_fills belongs to the
    // other groups and must never borrow them. Without this, an object whose support
    // filament is "don't care" resolved both the base and the neighbouring part's
    // interface to whatever extruder happened to be first/active on the layer - which,
    // once a group had forced its own filament onto that layer, was the group's. That
    // is what put the group's colour under every part. Empty for every object with no
    // such group, so nothing below this line can move for them.
    const std::vector<unsigned int> group_interface_extruders = object.support_group_interface_extruders();
    auto is_group_pinned = [&group_interface_extruders](unsigned int extruder_id) {
        return std::binary_search(group_interface_extruders.begin(), group_interface_extruders.end(), extruder_id);
    };

    // BBS: apply wiping overridden extruders
    WipingExtrusions& wiping_extrusions = const_cast<LayerTools&>(layer_tools).wiping_extrusions();
    if (support_dontcare) {
        int extruder_override = wiping_extrusions.get_support_extruder_overrides(&object);
        if (extruder_override >= 0) {
            support_extruder = extruder_override;
            support_dontcare = false;
        }
    }

    if (interface_dontcare) {
        int extruder_override = wiping_extrusions.get_support_interface_extruder_overrides(&object);
        if (extruder_override >= 0) {
            interface_extruder = extruder_override;
            interface_dontcare = false;
        }
    }

    // v2.5a Task 2b (spec: "mechanism B pin" - promoted from the original
    // spec's named "known remaining gap" to REQUIRED once the user's own
    // profile confirmed flush_into_support/flush_into_infill are both off:
    // mechanism A's WipingExtrusions override just above never fires for a
    // mode-active object in that profile shape - is_support_overriddable's
    // own v2.5a residual pin, ToolOrdering.cpp, already makes both
    // get_support_extruder_overrides/get_support_interface_extruder_
    // overrides above return -1 unconditionally for such an object,
    // flush_into_support or not - so mechanism B below - the "don't care"
    // resolution falling through to whatever extruder happens to be
    // first/active on THIS SPECIFIC layer - is the actual, dominant cause
    // of the reported khaki-randomly-mixed-into-white/teal-support
    // symptom: it varies layer to layer with toolchange order, with no
    // relationship to what geometry is actually nearby).
    //
    // A mode-active object (support_filament_matching.value) whose
    // support layer has at least one matched bucket
    // (support_layer.interface_by_extruder, populated per-layer by
    // chameleon_assign_support_interfaces, Print.cpp) pins any STILL-
    // "don't care" residual slot(s) - base and/or interface, whichever of
    // the two remain dontcare at this point - to that layer's DOMINANT
    // matched bucket's extruder instead: the bucket with the largest
    // total_path_length_mm (ties -> lowest extruder id, deterministic).
    // Both slots share the SAME one dominant extruder - interface_by_
    // extruder is a single map holding both roles' matched buckets (v2.1
    // Task 3), not two separate per-role maps, so there is only one
    // "dominant bucket" per layer to pick from. This introduces NO new
    // toolchange: that extruder is already registered on this exact layer
    // via ToolOrdering.cpp's own interface_by_extruder registration loop
    // (collect_extruders, ~734-736), since the bucket exists there in the
    // first place.
    //
    // A wholly-fallback layer (interface_by_extruder empty - nothing
    // matched on this layer at all) is untouched by this and keeps
    // falling through to the pre-v2.5a first/active-extruder rule below -
    // a documented, now much smaller, remaining gap (see this task's own
    // report: still deterministic per run, but layer-varying, same as
    // before this fix).
    //
    // Ultra (support groups, plan 2026-09-02 2c): the pin reads interface_by_extruder
    // as "what Chameleon matched on this layer", but since Stage 3 a support group's
    // own interface filament writes that very same map (SupportCommon.cpp) - and for
    // such an object the Chameleon pass itself has already stood down (Print.cpp), so
    // every bucket there is a GROUP's, not a match. Pinning to it handed the layer's
    // whole don't-care support - base and the other parts' interface alike - to the
    // group's filament, which is exactly the "the group's colour is under both parts"
    // report. The interlock is the same one the Chameleon pass, WipingExtrusions and
    // is_support_overriddable already use.
    if (object.config().support_filament_matching.value
        && group_interface_extruders.empty()
        && (support_dontcare || interface_dontcare)) {
        // chameleon_dominant_matched_extruder (BrimFilament.hpp/.cpp) is
        // the pure/testable core of this pin: largest total_path_length_mm
        // bucket, ties -> lowest extruder id, -1 when interface_by_extruder
        // is empty or holds only empty buckets (nothing matched this
        // layer - falls through to the pre-v2.5a rule below unchanged).
        const int dominant_extruder = chameleon_dominant_matched_extruder(support_layer.interface_by_extruder);
        if (dominant_extruder >= 0) {
            if (support_dontcare) {
                support_extruder   = unsigned(dominant_extruder);
                support_dontcare   = false;
            }
            if (interface_dontcare) {
                interface_extruder = unsigned(dominant_extruder);
                interface_dontcare = false;
            }
        }
    }

    // Support filament matching: a layer with nothing matched (no bucket for the pin
    // above) - the plate layer with the support brim pads, a layer without wall
    // samples, a layer whose buckets were all gated away - prints its leftover support
    // in the filament the pass chose for it (SupportLayer::chameleon_residual_extruder,
    // Print.cpp) instead of whatever extruder happens to be active. The plate layer
    // without a raft (chameleon_residual_all_roles) takes it for a configured filament
    // too, so its pads print with the columns standing on them. -1 on every layer of
    // an object that does not match, so nothing changes there. ToolOrdering's
    // collect_extruders registers the same extruder for the same condition.
    if (support_layer.chameleon_residual_extruder >= 0) {
        const unsigned int pinned = unsigned(support_layer.chameleon_residual_extruder);
        if (support_dontcare || support_layer.chameleon_residual_all_roles) {
            support_extruder = pinned;
            support_dontcare = false;
        }
        if (interface_dontcare || support_layer.chameleon_residual_all_roles) {
            interface_extruder = pinned;
            interface_dontcare = false;
        }
    }

    // Mixed nozzle diameters (AdaptiveLayerMerge step 4, BambuStudio v02.09.01.70 GCode.cpp:5281-5288): a
    // "don't care" support slab the merge plan made thicker than the object layers, or a contact/interface
    // layer it planned, can only be extruded by the nozzle it was planned for. 0 on every single-diameter
    // plate. ToolOrdering::collect_extruders() schedules the same filament, and flush into support leaves
    // such a layer alone, so the wiping override above never fires for it.
    if (object.config().support_filament.value == 0 && support_layer.planned_filament_id > 0) {
        const unsigned int planned = resolve_mixed_filament_0based(support_layer.planned_filament_id);
        if (planned != (unsigned int) -1) {
            support_extruder = planned;
            support_dontcare = false;
        }
    }
    if (object.config().support_interface_filament.value == 0 && support_layer.planned_interface_filament_id > 0) {
        const unsigned int planned = resolve_mixed_filament_0based(support_layer.planned_interface_filament_id);
        if (planned != (unsigned int) -1) {
            interface_extruder = planned;
            interface_dontcare = false;
        }
    }

    // Mixed nozzle diameters (AdaptiveLayerMerge, BambuStudio v02.09.01.70 GCode.cpp:5310-5330
    // nozzle_can_print_height): the printable layer height window of a filament's nozzle. Only used to
    // correct a "don't care" choice whose nozzle cannot extrude this support layer height at all, and only
    // when another filament of this layer can, so the pick never gets worse than it was. The window is
    // Edge's per-nozzle clamp (adaptive_layer_height_range_for_nozzle, the one the merge plan sizes its
    // candidates with) instead of Bambu's bare diameter window. The tree generators keep base and roof on
    // one SupportLayer and record a merged thickness in base_slab_height / interface_slab_height, so those
    // are checked where set. Off on every single-diameter plate, which therefore picks exactly as before.
    const bool check_nozzle_height = (support_dontcare || interface_dontcare) && print.uses_multiple_nozzle_diameters();
    std::vector<unsigned int> used_filaments;
    if (check_nozzle_height)
        print.used_printing_filaments(used_filaments);
    const coordf_t support_slab_height   = support_layer.base_slab_height > EPSILON ? support_layer.base_slab_height : support_layer.height;
    const coordf_t interface_slab_height = support_layer.interface_slab_height > EPSILON ? support_layer.interface_slab_height : support_layer.height;
    // The same widened window the merge plan cuts this nozzle's slabs in (adaptive_ladder_height_range).
    auto nozzle_can_print_height = [&print, &object, &used_filaments](unsigned int extruder_id, coordf_t height) {
        const double nozzle = nozzle_diameter_for_filament(print.config(), extruder_id + 1);
        return nozzle <= EPSILON ||
               adaptive_ladder_height_range(
                   adaptive_layer_height_range_for_nozzle(print.config(), extruder_id + 1, used_filaments), nozzle,
                   print.adaptive_merge_reference_nozzle(), object.slicing_parameters().layer_height).contains(height);
    };
    // Only the roles still resolved here constrain the choice: a filament already pinned above (merge plan,
    // wiping override, Chameleon) is not picked by the code below.
    auto nozzle_can_print_layer = [&nozzle_can_print_height, check_nozzle_height, support_dontcare, interface_dontcare,
                                   support_slab_height, interface_slab_height](unsigned int extruder_id) {
        return ! check_nozzle_height ||
               ((! support_dontcare || nozzle_can_print_height(extruder_id, support_slab_height)) &&
                (! interface_dontcare || nozzle_can_print_height(extruder_id, interface_slab_height)));
    };

    // BBS: try to print support base with a filament other than interface filament
    if (support_dontcare && !interface_dontcare) {
        unsigned int dontcare_extruder = first_extruder_id;
        for (unsigned int extruder_id : layer_filaments) {
            if (print.config().filament_soluble.get_at(extruder_id))
                continue;

            // BBS: now we don't consider interface filament used in other object
            if (extruder_id == interface_extruder)
                continue;
            // Ultra (support groups): a group's own interface filament is not a
            // candidate for anybody else's support base.
            if (is_group_pinned(extruder_id))
                continue;

            dontcare_extruder = extruder_id;
            break;
        }
        if (! nozzle_can_print_layer(dontcare_extruder)) {
            bool found = false;
            for (unsigned int extruder_id : layer_filaments) {
                if (print.config().filament_soluble.get_at(extruder_id) || extruder_id == interface_extruder ||
                    is_group_pinned(extruder_id))
                    continue;
                if (nozzle_can_print_layer(extruder_id)) {
                    dontcare_extruder = extruder_id;
                    found             = true;
                    break;
                }
            }
            // Edge: Bambu stops here and keeps the unprintable pick. On a two-filament 0.4 + 0.8 plate whose
            // 0.4 object has its interface pinned to the 0.4 by the merge plan, that leaves the base on the
            // 0.8 at a height it cannot extrude. Printing the base with the interface filament is what this
            // branch does anyway when no other filament is on the layer, so it is the last resort.
            if (! found && dontcare_extruder != interface_extruder &&
                std::find(layer_filaments.begin(), layer_filaments.end(), interface_extruder) != layer_filaments.end() &&
                ! print.config().filament_soluble.get_at(interface_extruder) && ! is_group_pinned(interface_extruder) &&
                nozzle_can_print_layer(interface_extruder))
                dontcare_extruder = interface_extruder;
        }
#if 0
        //BBS: not found a suitable extruder in current layer ,dontcare_extruider==first_extruder_id==interface_extruder
        if (dontcare_extruder == interface_extruder && (object.config().support_interface_not_for_body && object.config().support_interface_filament.value!=0)) {
            // BBS : get a suitable extruder from other layer
            auto all_extruders = print.extruders();
            dontcare_extruder = get_next_extruder(dontcare_extruder, all_extruders);
        }
#endif

        if (support_dontcare)
            support_extruder = dontcare_extruder;
    } else if (support_dontcare || interface_dontcare) {
        // Some support will be printed with "don't care" material, preferably non-soluble.
        // Is the current extruder assigned a soluble filament?
        unsigned int dontcare_extruder = first_extruder_id;
        // Ultra (support groups): ... or the first/active extruder is one a support
        // group pinned for its own interface, in which case falling through to it
        // would paint this object's other support with the group's filament.
        if (print.config().filament_soluble.get_at(dontcare_extruder) || is_group_pinned(dontcare_extruder)) {
            // The last extruder printed on the previous layer extrudes soluble filament.
            // Try to find a non-soluble extruder on the same layer.
            for (unsigned int extruder_id : layer_filaments)
                if (!print.config().filament_soluble.get_at(extruder_id) && !is_group_pinned(extruder_id)) {
                    dontcare_extruder = extruder_id;
                    break;
                }
        }
        if (! nozzle_can_print_layer(dontcare_extruder)) {
            // The active filament's nozzle cannot extrude this support layer height.
            for (unsigned int extruder_id : layer_filaments)
                if (! print.config().filament_soluble.get_at(extruder_id) && ! is_group_pinned(extruder_id) &&
                    nozzle_can_print_layer(extruder_id)) {
                    dontcare_extruder = extruder_id;
                    break;
                }
        }
        if (support_dontcare)
            support_extruder = dontcare_extruder;
        if (interface_dontcare)
            interface_extruder = dontcare_extruder;
    }

    SupportFilaments out;
    // Dual-nozzle reach: a free part whose filament sits on a nozzle that does not reach it goes to a filament of this layer
    // whose nozzle does. Everything reached keeps the choice above.
    const bool free_base      = support_dontcare && has_support;
    const bool free_interface = interface_dontcare && has_interface;
    if (reach.active() && (free_base || free_interface)) {
        const unsigned reaching = reach.extruders_reaching(object, support_layer, free_base, free_interface);
        const auto     reaches  = [&reach, reaching](unsigned int filament) { return ((reaching >> reach.extruder_of(filament)) & 1u) != 0; };
        if (reaching != reach.all_extruders()) {
            // The filaments the choice above picks from; when there is none of them, it takes whatever is on the layer.
            const bool avoid_interface = support_dontcare && ! interface_dontcare;
            auto       ordinary        = [&](unsigned int filament) {
                return ! print.config().filament_soluble.get_at(filament) && ! is_group_pinned(filament) &&
                       ! (avoid_interface && filament == interface_extruder);
            };
            const bool         any_ordinary = std::any_of(layer_filaments.begin(), layer_filaments.end(), ordinary);
            const unsigned int chosen       = free_base ? support_extruder : interface_extruder;
            out.reaching  = reaching;
            out.may_print = { chosen };
            for (unsigned int filament : layer_filaments)
                if (filament != chosen && (! any_ordinary || ordinary(filament)) && nozzle_can_print_layer(filament))
                    out.may_print.push_back(filament);
            if (! reaches(chosen)) {
                auto it     = std::find_if(out.may_print.begin(), out.may_print.end(), reaches);
                out.reached = it != out.may_print.end();
                int pick    = out.reached ? int(*it) : -1;
                // Last resort, tried after every other filament of the print (ToolOrdering): the interface filament for the
                // base, or a soluble one.
                if (! out.reached)
                    if (auto last = std::find_if(layer_filaments.begin(), layer_filaments.end(),
                                                 [&](unsigned int filament) { return nozzle_can_print_layer(filament) && reaches(filament); });
                        last != layer_filaments.end())
                        pick = int(*last);
                if (pick >= 0) {
                    if (support_dontcare)
                        support_extruder = unsigned(pick);
                    if (interface_dontcare)
                        interface_extruder = unsigned(pick);
                }
            }
        }
    }
    out.base_filament      = support_extruder;
    out.interface_filament = interface_extruder;
    return out;
}

unsigned int last_reaching_filament(const Print &print, const PrintObject &object, double print_z, const ExtrusionEntity &part,
                                    const std::vector<unsigned int> &layer_filaments)
{
    const SupportReach reach(print);
    if (reach.active())
        for (auto it = layer_filaments.rbegin(); it != layer_filaments.rend(); ++it)
            if (std::all_of(object.instances().begin(), object.instances().end(),
                            [&](const PrintInstance &copy) { return reach.reaches(*it, copy, print_z, part); }))
                return *it;
    return layer_filaments.back();
}

void add_support_geometric_unprintables(const Print &print, std::vector<std::set<int>> &unprintable_by_extruder)
{
    const FilamentMapMode mode = print.config().filament_map_mode.value;
    if (mode == FilamentMapMode::fmmManual || mode == FilamentMapMode::fmmNozzleManual || print.filament_map_decided())
        return;
    const SupportReach reach(print);
    if (! reach.active())
        return;

    // Per filament, the extruders that reach all its support.
    std::map<int, unsigned> reaching_by_filament;
    auto add = [&reaching_by_filament, &reach](unsigned int filament, unsigned reaching) {
        reaching_by_filament.emplace(int(filament), reach.all_extruders()).first->second &= reaching;
    };
    const size_t filament_count = print.config().filament_diameter.size();
    for (const PrintObject *object : print.objects()) {
        const int base_filament      = object->config().support_filament.value;
        const int interface_filament = object->config().support_interface_filament.value;
        int       object_layer       = 0;
        for (const SupportLayer *layer : object->support_layers()) {
            for (const auto &[filament, fills] : layer->interface_by_extruder)
                if (! fills.entities.empty())
                    add(filament, reach.extruders_reaching(*object, *layer, fills));
            if (layer->support_fills.entities.empty())
                continue;
            // A mixed filament is resolved on the last object layer at or below the support layer, as ToolOrdering does.
            while (size_t(object_layer) + 1 < object->layer_count() && object->layers()[object_layer + 1]->print_z <= layer->print_z + EPSILON)
                ++object_layer;
            auto add_part = [&](int filament_1based, bool base) {
                if (layer->chameleon_residual_all_roles && layer->chameleon_residual_extruder >= 0)
                    filament_1based = layer->chameleon_residual_extruder + 1;
                if (filament_1based <= 0)
                    return;
                const unsigned reaching = reach.extruders_reaching(*object, *layer, base, ! base);
                if (reaching == reach.all_extruders())
                    return;
                const unsigned int filament = resolve_mixed_for_print_object(*object, unsigned(filament_1based), object_layer, float(layer->print_z),
                                                                             float(layer->height));
                if (filament >= 1 && filament <= filament_count)
                    add(filament - 1, reaching);
            };
            add_part(base_filament, true);
            add_part(interface_filament, false);
        }
    }

    for (const auto &[filament, reaching] : reaching_by_filament) {
        unsigned left = reaching;
        for (size_t e = 0; e < unprintable_by_extruder.size() && (reach.all_extruders() >> e) != 0; ++e)
            if (unprintable_by_extruder[e].count(filament) != 0)
                left &= ~(1u << e);
        if (left == 0)
            continue;
        for (size_t e = 0; e < unprintable_by_extruder.size() && (reach.all_extruders() >> e) != 0; ++e)
            if (((reaching >> e) & 1u) == 0)
                unprintable_by_extruder[e].insert(filament);
    }
}

std::vector<unsigned int> tool_ordering_reach(const Print &print)
{
    std::vector<unsigned int> out;
    const SupportReach        reach(print);
    if (! reach.active())
        return out;
    for (const PrintObject *object : print.objects())
        for (const SupportLayer *layer : object->support_layers()) {
            out.push_back(reach.extruders_reaching(*object, *layer, true, false));
            out.push_back(reach.extruders_reaching(*object, *layer, false, true));
            for (const auto &[filament, fills] : layer->interface_by_extruder)
                out.push_back(reach.extruders_reaching(*object, *layer, fills));
        }
    if (std::all_of(out.begin(), out.end(), [&reach](unsigned int reaching) { return reaching == reach.all_extruders(); }))
        out.clear();
    // Which of its parts can take a flush follows the copy's place line by line, so keep the place.
    for (const PrintObject *object : print.objects()) {
        if (object->layers().empty() || ! (object->config().flush_into_infill.value || object->config().flush_into_objects.value))
            continue;
        BoundingBox box;
        for (const Layer *layer : object->layers())
            box.merge(get_extents(layer->lslices));
        for (const PrintInstance &copy : object->instances())
            if (box.defined && ! reach.all_reach(copy, object->layers().back()->print_z, box)) {
                const Point shift = copy.shift_without_plate_offset();
                out.push_back(unsigned(shift.x()));
                out.push_back(unsigned(shift.y()));
            }
    }
    return out;
}

} // namespace Slic3r
