#include "BrimSkirtReach.hpp"

#include "BoundingBox.hpp"
#include "Brim.hpp"
#include "ClipperUtils.hpp"
#include "ExtrusionEntity.hpp"
#include "ExtrusionEntityCollection.hpp"
#include "Layer.hpp"
#include "Model.hpp"
#include "Print.hpp"
#include "GCode/ToolOrdering.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <map>

namespace Slic3r {

NozzleReach::NozzleReach(std::vector<Polygons> areas) : m_areas(std::move(areas))
{
    m_roomy.reserve(m_areas.size());
    for (const Polygons &area : m_areas)
        m_roomy.emplace_back(offset(area, float(scale_(BRIM_SKIRT_REACH_TOLERANCE)), jtMiter, 3.));
}

NozzleReach::NozzleReach(const Print &print)
{
    const size_t nozzles     = print.config().nozzle_diameter.size();
    const bool   fixed_tools = print.has_fixed_tools();
    if (!fixed_tools && (!print.is_BBL_printer() || nozzles != 2 || !is_bambu_grouping_machine(print.config(), nozzles)))
        return;
    if (const CalibMode calib = print.calib_mode(); calib == CalibMode::Calib_PA_Line || calib == CalibMode::Calib_PA_Pattern)
        return;
    const ExtruderAreas areas = fixed_tools ? print.fixed_tool_areas() : print.get_extruder_areas();
    if (!areas.multi() || (!areas.has_exclusive_regions() && !(fixed_tools && print.print_mode().copy_or_mirror())))
        return;
    const Vec3d origin = print.get_plate_origin();
    *this = NozzleReach(translate_extruder_areas(areas, Vec2d(origin.x(), origin.y())).printable);
}

bool NozzleReach::reaches(int nozzle, const Points &points) const
{
    if (nozzle < 0 || size_t(nozzle) >= m_roomy.size())
        return true;
    const Polygons &area = m_roomy[size_t(nozzle)];
    return std::all_of(points.begin(), points.end(), [&area](const Point &p) { return point_in_area(p, area); });
}

bool NozzleReach::reaches(int nozzle, const ExtrusionEntity &entity) const
{
    Points points;
    entity.collect_points(points);
    return this->reaches(nozzle, points);
}

bool NozzleReach::reaches_brim(int nozzle, const ExPolygons &area, float line_spacing) const
{
    if (nozzle < 0 || size_t(nozzle) >= m_roomy.size())
        return true;
    Points points;
    for (const ExPolygon &lines : offset_ex(area, -0.5f * line_spacing, jtRound, SCALED_RESOLUTION))
        append(points, lines.contour.points);
    return this->reaches(nozzle, points);
}

int nozzle_of_filament(const Print &print, unsigned int filament, int layer_index)
{
    if (const int tool = print.fixed_tool_of_filament(filament); tool >= 0)
        return tool;
    if (const auto group = print.get_layered_nozzle_group_result())
        if (const int nozzle = group->get_extruder_id(int(filament), layer_index); nozzle >= 0)
            return nozzle;
    const std::vector<int> &map = print.config().filament_map.values;
    return filament < map.size() ? map[filament] - 1 : -1;
}

Polylines cut_line_to_area(const Polyline &path, const Polygons &area, float line_width)
{
    const Polygons inside = offset(area, -0.5f * line_width, jtMiter, 3.);
    if (path.points.size() > 3 && path.is_closed())
        return intersection_pl(Polygons{ Polygon(Points(path.points.begin(), std::prev(path.points.end()))) }, inside);
    return intersection_pl(Polylines{ path }, inside);
}

SkirtLayerFilament skirt_layer_filament(const Print &print, const NozzleReach &reach, const ExtrusionEntityCollection &skirt, size_t first_loop,
                                        const std::vector<unsigned int> &order, int loaded, int layer_index)
{
    const auto reached_by = [&](unsigned int filament) {
        const int nozzle = nozzle_of_filament(print, filament, layer_index);
        for (size_t i = first_loop; i < skirt.entities.size(); ++i)
            if (!reach.reaches(nozzle, *skirt.entities[i]))
                return false;
        return true;
    };
    SkirtLayerFilament out;
    if (loaded < 0 && order.empty())
        return out;
    out.filament = loaded >= 0 ? unsigned(loaded) : order.front();
    if (reach.empty() || reached_by(out.filament))
        return out;
    for (unsigned int filament : order)
        if (reached_by(filament)) {
            out.as_planned = false;
            out.filament   = filament;
            return out;
        }
    out.reached = false;
    return out;
}

bool ReachDemand::met(const std::vector<int> &filament_to_nozzle) const
{
    return std::any_of(may_lay.begin(), may_lay.end(), [&](unsigned int filament) {
        const int nozzle = filament < filament_to_nozzle.size() ? filament_to_nozzle[filament] : -1;
        return nozzle < 0 || size_t(nozzle) >= reached_by.size() || reached_by[size_t(nozzle)];
    });
}

// Whether the brims of `object` can come near the edge of a nozzle's area at all: its first layer with the widest brim
// make_brim() makes (18 mm for Auto, 5 mm more on small parts) or its largest painted ear. Supports get no brim there.
static bool brim_may_leave_reach(const PrintObject &object, const NozzleReach &reach, const Point &plate_shift)
{
    const BoundingBox slices = get_extents(object.layers().front()->lslices);
    if (!slices.defined)
        return false;
    double width = std::max(object.config().brim_width.value, 24.);
    for (const BrimPoint &ear : object.model_object()->brim_points)
        width = std::max(width, double(ear.head_front_radius));
    const BoundingBox grown = slices.inflated(scaled<coord_t>(width + std::max(0., object.config().brim_object_gap.value)));
    for (const PrintInstance &instance : object.instances()) {
        BoundingBox copy = grown;
        copy.translate(instance.shift_without_plate_offset() + plate_shift);
        const Points corners = copy.polygon().points;
        for (size_t nozzle = 0; nozzle < reach.count(); ++nozzle)
            if (!reach.reaches(int(nozzle), corners))
                return true;
    }
    return false;
}

std::vector<ReachDemand> brim_reach_demands(const Print &print, const LayerTools &first_layer)
{
    std::vector<ReachDemand> out;
    const NozzleReach        reach(print);
    if (reach.empty() || first_layer.extruders.empty() || !print.has_brim())
        return out;
    const Vec3d origin = print.get_plate_origin();
    const Point plate_shift(scaled(origin.x()), scaled(origin.y()));
    bool        near_edge = false;
    for (const PrintObject *object : print.objects()) {
        if (object->layers().empty())
            return out;
        near_edge |= object->has_brim() && brim_may_leave_reach(*object, reach, plate_shift);
    }
    if (!near_edge)
        return out;

    const std::map<ObjectID, unsigned int>         brim_filaments = getObjectExtruderMap(print);
    std::vector<std::pair<ObjectID, unsigned int>> object_filaments(brim_filaments.begin(), brim_filaments.end());
    std::vector<unsigned int>                      first_layer_filaments = first_layer.extruders;
    const std::map<ObjectInstanceID, ExPolygons>   areas   = make_brim_areas(print, object_filaments, first_layer_filaments);
    const size_t                                   filaments = print.config().filament_diameter.size();
    const bool                                     nearest_wall = print.config().brim_filament_source == bfsNearestWall &&
                                                                  print.config().print_sequence != PrintSequence::ByObject;
    for (const auto &[copy, area] : areas) {
        const PrintObject *object = print.get_object(copy.object_id);
        if (object == nullptr || area.empty())
            continue;
        ExPolygons  placed = area;
        ReachDemand demand;
        demand.object = object->id();
        for (ExPolygon &p : placed)
            p.translate(plate_shift);
        const float spacing = float(print.brim_flow(*object).scaled_spacing());
        for (size_t nozzle = 0; nozzle < reach.count(); ++nozzle)
            demand.reached_by.push_back(reach.reaches_brim(int(nozzle), placed, spacing));
        if (std::all_of(demand.reached_by.begin(), demand.reached_by.end(), [](bool r) { return r; }))
            continue;

        if (const int chosen = object->config().brim_filament_id.value; chosen > 0) {
            demand.own     = { unsigned(chosen - 1) };
            demand.may_lay = demand.own;
            out.push_back(std::move(demand));
            continue;
        }
        // Printing by object, a brim that goes down with the object's bed slab is laid by the slab's filament.
        if (const LayerRegion *slab = print.slab_brim_region(*object); slab != nullptr) {
            if (const unsigned int filament = slab->extruder(frExternalPerimeter); filament > 0 && filament <= filaments) {
                demand.own     = { filament - 1 };
                demand.may_lay = demand.own;
                out.push_back(std::move(demand));
                continue;
            }
        }
        // The first filament that visits the object lays its brim. The object's own filaments, and with any of these
        // whichever the layer starts with: support without a filament of its own, purging into what the object prints on
        // this layer, nearest wall brims, a brim combined with a neighbour's, a mixed filament, nothing on the first layer.
        const PrintObjectConfig &config = object->config();
        bool         any   = nearest_wall || config.flush_into_objects.value;
        const Layer &layer = *object->layers().front();
        if (std::abs(layer.print_z - first_layer.print_z) > EPSILON)
            continue;
        for (const LayerRegion *region : layer.regions()) {
            if (!region->perimeters.empty()) {
                demand.own.push_back(first_layer.wall_filament(region->region()));
                demand.own.push_back(first_layer.outer_wall_filament(region->region()));
            }
            for (const ExtrusionEntity *fill : region->fills.entities)
                if (const auto *collection = dynamic_cast<const ExtrusionEntityCollection *>(fill)) {
                    demand.own.push_back(first_layer.extruder(*collection, region->region()));
                    any |= config.flush_into_infill.value && collection->role() == erInternalInfill;
                }
        }
        sort_remove_duplicates(demand.own);
        any |= demand.own.empty() ||
               std::any_of(demand.own.begin(), demand.own.end(), [filaments](unsigned int f) { return f >= filaments; });
        demand.may_lay = demand.own;
        if (!object->support_layers().empty() && std::abs(object->support_layers().front()->print_z - first_layer.print_z) <= EPSILON)
            for (const int support : { config.support_filament.value, config.support_interface_filament.value }) {
                any |= support <= 0 || size_t(support) > filaments || config.flush_into_support.value;
                if (support > 0)
                    demand.may_lay.push_back(unsigned(support - 1));
            }
        if (!any && print.config().combine_brims) {
            const ExPolygons grown = offset_ex(area, 2.f * spacing, jtRound, SCALED_RESOLUTION);
            for (const auto &[other, other_area] : areas)
                any |= !(other == copy) && !intersection_ex(grown, other_area).empty();
        }
        if (any)
            append(demand.may_lay, first_layer.extruders);
        sort_remove_duplicates(demand.may_lay);
        out.push_back(std::move(demand));
    }
    return out;
}

} // namespace Slic3r
