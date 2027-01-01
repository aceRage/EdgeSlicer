#include "ExtruderReachCheck.hpp"

#include "../BoundingBox.hpp"
#include "../Exception.hpp"
#include "../I18N.hpp"
#include "../Model.hpp"
#include "../Print.hpp"
#include "../ToolSlots.hpp"
#include "../format.hpp"

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>

namespace Slic3r {

std::optional<ReachPart> reach_part_of(ExtrusionRole role)
{
    switch (role) {
    case erPerimeter:
    case erExternalPerimeter:
    case erOverhangPerimeter:
    case erOverSupportPerimeter: return ReachPart::Walls;
    case erInternalInfill:
    case erSolidInfill:
    case erTopSolidInfill:
    case erBottomSurface:
    case erBottomSurfaceOverSupport:
    case erIroning:
    case erBridgeInfill:
    case erInternalBridgeInfill:
    case erGapFill: return ReachPart::Infill;
    case erSupportMaterial:
    case erSupportMaterialInterface:
    case erSupportTransition: return ReachPart::Support;
    case erBrim: return ReachPart::Brim;
    case erSkirt: return ReachPart::Skirt;
    default: return std::nullopt;
    }
}

namespace {

// What one extruder reaches, ready for a test per point.
struct Reach
{
    const Polygons *area = nullptr;
    BoundingBoxf    box;
    bool            rectangle = false;
    double          height    = 0.; // 0 = no limit

    // How far `p` lies outside, mm; 0 inside.
    double outside_xy(const Vec2d &p) const
    {
        const double past_box = std::max(std::max(box.min.x() - p.x(), p.x() - box.max.x()), std::max(box.min.y() - p.y(), p.y() - box.max.y()));
        if (rectangle || past_box > REACH_TOLERANCE_XY)
            return std::max(0., past_box);
        const Point pt(scaled(p.x()), scaled(p.y()));
        if (point_in_area(pt, *area))
            return 0.;
        double nearest = std::numeric_limits<double>::max();
        for (const Polygon &polygon : *area)
            for (const Line &line : polygon.lines())
                nearest = std::min(nearest, line.distance_to(pt));
        return unscale<double>(nearest);
    }
};

std::vector<Reach> make_reaches(const ExtruderAreas &areas)
{
    std::vector<Reach> out(areas.count());
    for (size_t e = 0; e < areas.count(); ++e) {
        const Polygons   &area = areas.printable[e];
        const BoundingBox box  = get_extents(area);
        out[e].area      = &area;
        out[e].box       = BoundingBoxf(unscale(box.min), unscale(box.max));
        out[e].rectangle = area.size() == 1 && area.front().size() == 4 &&
                           std::abs(std::abs(area.front().area()) - double(box.size().x()) * double(box.size().y())) <= scaled<double>(1.);
        out[e].height    = areas.height_limit(e);
    }
    return out;
}

} // namespace

ReachCheckResult find_reach_misses(const std::vector<GCodeProcessorResult::MoveVertex> &moves, const ExtruderAreas &areas,
                                   const Vec2d &plate_origin, const std::function<int(int, int)> &extruder_of)
{
    constexpr double SPOT_MM = 5.;
    ReachCheckResult         out;
    const std::vector<Reach> reaches = make_reaches(areas);

    std::map<std::tuple<int, int, ReachPart>, size_t> index;
    std::vector<std::set<std::pair<int, int>>>        seen_spots; // per miss
    auto add_point = [&](const Vec3d &p, double outside, int filament, int extruder, ReachPart part, bool new_move) {
        const auto [it, added] = index.try_emplace(std::make_tuple(filament, extruder, part), out.misses.size());
        if (added) {
            ReachMiss &miss = out.misses.emplace_back();
            miss.filament   = filament;
            miss.extruder   = extruder;
            miss.part       = part;
            seen_spots.emplace_back();
        }
        ReachMiss &miss = out.misses[it->second];
        if (new_move)
            ++miss.moves;
        if (outside > miss.outside) {
            miss.outside  = outside;
            miss.furthest = p;
        }
        if (seen_spots[it->second].emplace(int(std::floor(p.x() / SPOT_MM)), int(std::floor(p.y() / SPOT_MM))).second)
            miss.spots.emplace_back(p.x(), p.y());
    };

    // The extruder only changes with the filament and the layer.
    int   filament = -1, layer = -1, extruder = -1;
    Vec3d start      = Vec3d::Zero();
    bool  have_start = false;
    for (const GCodeProcessorResult::MoveVertex &move : moves) {
        // Not positions the nozzle moves to: a point of the speed preview, a seam mark.
        if (move.actual_speed_point || move.type == EMoveType::Seam)
            continue;
        const Vec3d end(double(move.position.x()) - plate_origin.x(), double(move.position.y()) - plate_origin.y(), double(move.position.z()));
        const bool  custom = move.prepare_stage || move.custom_gcode || move.extrusion_role == erCustom;
        if (move.type == EMoveType::Extrude && !custom) {
            const std::optional<ReachPart> part = reach_part_of(move.extrusion_role);
            if (part) {
                if (int(move.extruder_id) != filament || int(move.layer_id) != layer) {
                    filament = int(move.extruder_id);
                    layer    = int(move.layer_id);
                    extruder = extruder_of(filament, layer);
                }
                if (extruder >= 0 && size_t(extruder) < reaches.size()) {
                    ++out.moves_checked;
                    const Reach &reach    = reaches[size_t(extruder)];
                    bool         new_move = true;
                    auto         test     = [&](const Vec3d &p) {
                        const double xy = reach.outside_xy(p.head<2>());
                        const double z  = reach.height > 0. ? p.z() - reach.height : 0.;
                        if (xy > REACH_TOLERANCE_XY || z > REACH_TOLERANCE_Z) {
                            add_point(p, std::max(xy, z), filament, extruder, *part, new_move);
                            new_move = false;
                        }
                    };
                    if (have_start)
                        test(start);
                    test(end);
                }
            }
        }
        start = end;
        // Custom G-code may leave the nozzle anywhere; a travel follows before the next line of the part.
        have_start = !custom;
    }
    return out;
}

bool extruder_reach_check_applies(const Print &print)
{
    const size_t extruders   = print.config().nozzle_diameter.size();
    const bool   fixed_tools = print.has_fixed_tools();
    if (!fixed_tools && (!print.is_BBL_printer() || extruders < 2 || !is_bambu_grouping_machine(print.config(), extruders)))
        return false;
    // These two write their lines themselves, from the bed's size and not per nozzle.
    const CalibMode calib = print.calib_mode();
    if (calib == CalibMode::Calib_PA_Line || calib == CalibMode::Calib_PA_Pattern)
        return false;
    if (fixed_tools)
        return !print.fixed_tool_areas().printable.empty();
    const ExtruderAreas areas = print.get_extruder_areas();
    return areas.multi() && (areas.has_exclusive_regions() || areas.has_height_limits());
}

namespace {

// The objects nearest to `spots` (plate-local), each once. Support and brim lie beside their object, not on it.
std::vector<const PrintObject *> objects_at(const Print &print, const std::vector<Vec2d> &spots)
{
    struct Footprint
    {
        const PrintObject *object;
        Polygon            hull;
    };
    const Vec3d            origin = print.get_plate_origin();
    const Point            shift(scaled(origin.x()), scaled(origin.y()));
    std::vector<Footprint> footprints;
    for (const PrintObject *object : print.objects())
        for (const PrintInstance &instance : object->instances()) {
            Polygon hull = object->model_object()->convex_hull_2d(instance.model_instance->get_matrix());
            hull.translate(-shift);
            footprints.push_back({ object, std::move(hull) });
        }
    std::vector<const PrintObject *> out;
    for (const Vec2d &spot : spots) {
        const Point        pt(scaled(spot.x()), scaled(spot.y()));
        const PrintObject *best          = nullptr;
        double             best_distance = std::numeric_limits<double>::max();
        for (const Footprint &f : footprints) {
            double distance = 0.;
            if (!f.hull.contains(pt)) {
                distance = std::numeric_limits<double>::max();
                for (const Line &line : f.hull.lines())
                    distance = std::min(distance, line.distance_to(pt));
            }
            if (distance < best_distance) {
                best          = f.object;
                best_distance = distance;
            }
        }
        if (best != nullptr && std::find(out.begin(), out.end(), best) == out.end())
            out.push_back(best);
    }
    return out;
}

std::string object_names(const std::vector<const PrintObject *> &objects)
{
    std::string names;
    for (size_t i = 0; i < objects.size() && i < 3; ++i)
        names += (i == 0 ? "" : ", ") + objects[i]->model_object()->name;
    if (objects.size() > 3)
        names += Slic3r::format(_u8L(" and %1% more"), objects.size() - 3);
    return names;
}

std::string part_text(ReachPart part, const std::string &names)
{
    switch (part) {
    case ReachPart::Walls: return Slic3r::format(_u8L("the walls of %1%"), names);
    case ReachPart::Infill: return Slic3r::format(_u8L("the infill of %1%"), names);
    case ReachPart::Support: return Slic3r::format(_u8L("the support of %1%"), names);
    case ReachPart::Brim: return Slic3r::format(_u8L("the brim of %1%"), names);
    default: return _u8L("the skirt");
    }
}

} // namespace

void check_gcode_extruder_reach(const Print &print, const GCodeProcessorResult &result)
{
    if (!extruder_reach_check_applies(print))
        return;
    const auto          t0    = std::chrono::steady_clock::now();
    const bool          fixed_tools = print.has_fixed_tools();
    const ExtruderAreas areas  = fixed_tools ? print.fixed_tool_areas() : print.get_extruder_areas();
    const Vec3d         origin = print.get_plate_origin();

    // The nozzle the G-code uses: the filament's own tool, or the grouping's, which can differ per layer, else the plate's
    // filament map.
    const auto              group = print.get_layered_nozzle_group_result();
    const std::vector<int> &map   = print.config().filament_map.values;
    const auto extruder_of = [&group, &map, &print, fixed_tools](int filament, int layer) {
        if (fixed_tools)
            return filament >= 0 ? print.fixed_tool_of_filament(unsigned(filament)) : -1;
        if (group)
            if (const int extruder = group->get_extruder_id(filament, layer); extruder >= 0)
                return extruder;
        return filament >= 0 && size_t(filament) < map.size() ? map[size_t(filament)] - 1 : -1;
    };
    const ReachCheckResult found = find_reach_misses(result.moves, areas, Vec2d(origin.x(), origin.y()), extruder_of);
    BOOST_LOG_TRIVIAL(info) << "Extruder reach check: " << found.moves_checked << " of " << result.moves.size() << " moves, "
                            << found.misses.size() << " parts out of reach, "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms";
    if (found.misses.empty())
        return;

    std::string text;
    size_t      object_id = 0;
    for (const ReachMiss &miss : found.misses) {
        const std::string nozzle = areas.count() == 2 ? (miss.extruder == 0 ? _u8L("left") : _u8L("right")) :
                                                        Slic3r::format(_u8L("nozzle %1%"), miss.extruder + 1);
        const BoundingBox bb     = get_extents(areas.printable[size_t(miss.extruder)]);
        const double      limit  = areas.height_limit(size_t(miss.extruder));
        const std::string range  = Slic3r::format("X:%1$.0f-%2$.0f, Y:%3$.0f-%4$.0f, Z:0-%5$.0f", unscale<double>(bb.min.x()),
                                                  unscale<double>(bb.max.x()), unscale<double>(bb.min.y()), unscale<double>(bb.max.y()),
                                                  limit > 0. ? limit : print.config().printable_height.value);
        std::vector<const PrintObject *> objects;
        if (miss.part != ReachPart::Skirt)
            objects = objects_at(print, miss.spots);
        if (object_id == 0 && !objects.empty())
            object_id = objects.front()->id().id;

        if (!text.empty())
            text += "\n";
        if (fixed_tools) {
            text += Slic3r::format(_u8L("The tool of filament %1% can reach only %2%, but part of %3% is outside that: "
                                        "up to %4$.1f mm, at X:%5$.1f, Y:%6$.1f, Z:%7$.1f."),
                                   miss.filament + 1, range, part_text(miss.part, object_names(objects)), miss.outside, miss.furthest.x(),
                                   miss.furthest.y(), miss.furthest.z());
            text += " ";
            text += miss.part == ReachPart::Skirt ?
                        _u8L("Move the objects toward the middle of the plate, set the skirt type to Per object, or turn the skirt off.") :
                    print.print_mode().copy_or_mirror() ? _u8L("Move the object into that area.") :
                        _u8L("Move the object into that area, or print it with a filament whose tool reaches it.");
            continue;
        }
        text += Slic3r::format(_u8L("Filament %1% is assigned to the %2% nozzle, but part of %3% is outside what that nozzle can reach (%4%): "
                                    "up to %5$.1f mm, at X:%6$.1f, Y:%7$.1f, Z:%8$.1f."),
                               miss.filament + 1, nozzle, part_text(miss.part, object_names(objects)), range, miss.outside,
                               miss.furthest.x(), miss.furthest.y(), miss.furthest.z());
        text += " ";
        if (miss.part == ReachPart::Skirt)
            text += _u8L("Move the objects toward the middle of the plate, set the skirt type to Per object, or turn the skirt off.");
        else
            text += Slic3r::format(tied_to_rack_nozzle(print.config(), unsigned(miss.filament), size_t(miss.extruder)) ?
                                       _u8L("Move the object into the area the %1% nozzle reaches, or remove the filament's rack nozzle size.") :
                                       _u8L("Move the object into the area the %1% nozzle reaches, or assign the filament to the other nozzle."),
                                   nozzle);
    }
    throw Slic3r::SlicingError(text, object_id);
}

} // namespace Slic3r
