// What get_layer_shape says of one layer of a sliced object: see LayerShape.hpp.

#include "LayerShape.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Layer.hpp"
#include "libslic3r/Line.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

double rounded(double value) { return std::round(value * 1000.) / 1000.; }

double square_mm(double scaled_area) { return rounded(scaled_area * SCALING_FACTOR * SCALING_FACTOR); }

json point_json(const Point& point, const Point& shift)
{
    const Vec2d mm = unscale(Point(point + shift));
    return json::array({rounded(mm.x()), rounded(mm.y())});
}

json box_json(const BoundingBox& box, const Point& shift)
{
    if (!box.defined)
        return nullptr;
    return {{"min", point_json(box.min, shift)}, {"max", point_json(box.max, shift)}};
}

// The coordinates a reply may still hold, and how many there would be without a limit.
struct PointBudget
{
    std::size_t left  = 0;
    std::size_t total = 0;

    json take(const Points& points, const Point& shift)
    {
        total += points.size();
        json out = json::array();
        for (std::size_t i = 0; i < points.size() && left > 0; ++i, --left)
            out.push_back(point_json(points[i], shift));
        return out;
    }
};

// Areas one by one: size, box and holes of each, and with `points` their coordinates.
json areas_json(const std::vector<const ExPolygon*>& areas, const Point& shift, bool points, PointBudget& budget, bool& left_out)
{
    std::size_t listed_left = kLayerShapeMaxAreas;
    json out = json::array();
    for (const ExPolygon* area : areas) {
        if (listed_left == 0) {
            left_out = true;
            if (points) // still counted
                budget.total += count_points(*area);
            continue;
        }
        --listed_left;
        json one{{"area", square_mm(area->area())}, {"box", box_json(get_extents(area->contour), shift)}, {"hole_count", area->holes.size()}};
        if (points)
            one["contour"] = budget.take(area->contour.points, shift);
        json holes = json::array();
        for (const Polygon& hole : area->holes) {
            if (listed_left == 0) {
                left_out = true;
                if (points)
                    budget.total += hole.points.size();
                continue;
            }
            --listed_left;
            json hollow{{"area", square_mm(std::abs(hole.area()))}, {"box", box_json(get_extents(hole), shift)}};
            if (points)
                hollow["contour"] = budget.take(hole.points, shift);
            holes.push_back(std::move(hollow));
        }
        if (!holes.empty())
            one["holes"] = std::move(holes);
        out.push_back(std::move(one));
    }
    return out;
}

void append_runs(const ExtrusionPaths& paths, bool loop, std::vector<ShapeLine>& out)
{
    std::vector<const ExtrusionPath*> pieces;
    for (const ExtrusionPath& path : paths)
        if (!path.empty())
            pieces.push_back(&path);
    if (loop) {
        // From a change of role on, so that the loop's start does not cut a line in two.
        for (std::size_t i = 1; i < pieces.size(); ++i)
            if (pieces[i]->role() != pieces[i - 1]->role()) {
                std::rotate(pieces.begin(), pieces.begin() + i, pieces.end());
                break;
            }
    }
    const ExtrusionPath* before = nullptr;
    for (const ExtrusionPath* piece : pieces) {
        if (!piece->is_force_no_extrusion()) {
            if (before == nullptr || before->role() != piece->role())
                out.push_back({piece->role(), {}});
            out.back().pieces.push_back(piece);
        }
        before = piece->is_force_no_extrusion() ? nullptr : piece;
    }
}

bool inside(const ExPolygons& areas, const Point& point)
{
    return std::any_of(areas.begin(), areas.end(), [&point](const ExPolygon& area) { return area.contains(point); });
}

double distance_to_edge(const ExPolygons& areas, const Point& point)
{
    double least = std::numeric_limits<double>::max(); // squared
    for (const ExPolygon& area : areas)
        for (std::size_t i = 0; i < area.num_contours(); ++i) {
            const Points& points = area.contour_or_hole(i).points;
            for (std::size_t k = 0; k < points.size(); ++k)
                least = std::min(least, Line::distance_to_squared(point, points[k], points[(k + 1) % points.size()]));
        }
    return std::sqrt(least);
}

json nearest_line_json(const std::vector<ShapeLine>& lines, const Point& point)
{
    double               least = std::numeric_limits<double>::max(); // squared
    const ExtrusionPath* found = nullptr;
    for (const ShapeLine& line : lines)
        for (const ExtrusionPath* piece : line.pieces) {
            const Points& points = piece->polyline.points;
            for (std::size_t k = 0; k + 1 < points.size(); ++k)
                if (const double distance = Line::distance_to_squared(point, points[k], points[k + 1]); distance < least) {
                    least = distance;
                    found = piece;
                }
        }
    if (found == nullptr)
        return nullptr;
    const double distance = unscale<double>(std::sqrt(least));
    return {{"role", ExtrusionEntity::role_to_cstr(found->role())},
            {"distance", rounded(distance)},
            {"width", rounded(found->width)},
            {"height", rounded(found->height)},
            {"covers", distance <= 0.5 * double(found->width)}};
}

json at_json(const LayerGeometry& layer, const Vec2d& mm)
{
    const Point point = Point(scaled<coord_t>(mm.x()), scaled<coord_t>(mm.y())) - layer.shift;
    json        out{{"x", mm.x()}, {"y", mm.y()}, {"place", "outside"}, {"island", nullptr}, {"edge_distance", nullptr}};
    for (std::size_t i = 0; i < layer.outline->size(); ++i) {
        const ExPolygon& island = (*layer.outline)[i];
        if (!island.contour.contains(point))
            continue;
        // An island can stand in another one's hole: go on looking.
        const bool solid = island.contains(point);
        out["place"]     = solid ? "island" : "hole";
        out["island"]    = i;
        if (solid)
            break;
    }
    if (!layer.outline->empty())
        out["edge_distance"] = rounded(unscale<double>(distance_to_edge(*layer.outline, point)));
    out["surface"] = nullptr;
    for (const ShapeSurface& surface : layer.surfaces)
        if (surface.area->contains(point)) {
            out["surface"] = surface_type_name(surface.type);
            break;
        }
    out["object_above"] = layer.above != nullptr && inside(*layer.above, point);
    out["object_below"] = layer.below != nullptr ? json(inside(*layer.below, point)) : json(nullptr);
    out["nearest_line"] = nearest_line_json(layer.lines, point);
    return out;
}

} // namespace

const char* surface_type_name(SurfaceType type)
{
    switch (type) {
    case stTop:                         return "top";
    case stBottom:                      return "bottom";
    case stBottomBridge:                return "bottom_bridge";
    case stInternalAfterExternalBridge: return "after_bottom_bridge";
    case stInternal:                    return "sparse";
    case stInternalSolid:               return "internal_solid";
    case stInternalBridge:              return "internal_bridge";
    case stSecondInternalBridge:        return "second_internal_bridge";
    case stInternalVoid:                return "void";
    case stPerimeter:                   return "perimeter";
    case stBottomOverSupport:           return "bottom_over_support";
    case stCount:                       break;
    }
    return "unknown";
}

std::vector<std::string> layer_shape_names()
{
    std::vector<std::string> out;
    for (int type = 0; type < int(stCount); ++type)
        out.emplace_back(surface_type_name(SurfaceType(type)));
    // The roles a line of an object or its support can have: the skirt, brim and prime tower belong to no object.
    for (ExtrusionRole role : {erPerimeter, erExternalPerimeter, erOverhangPerimeter, erOverSupportPerimeter, erInternalInfill, erSolidInfill,
                               erTopSolidInfill, erBottomSurface, erBottomSurfaceOverSupport, erIroning, erBridgeInfill, erInternalBridgeInfill,
                               erGapFill, erSupportMaterial, erSupportMaterialInterface, erSupportTransition})
        out.emplace_back(ExtrusionEntity::role_to_cstr(role));
    return out;
}

void append_shape_lines(const ExtrusionEntity& entity, std::vector<ShapeLine>& out)
{
    if (const auto* collection = dynamic_cast<const ExtrusionEntityCollection*>(&entity)) {
        for (const ExtrusionEntity* child : collection->entities)
            append_shape_lines(*child, out);
    } else if (const auto* loop = dynamic_cast<const ExtrusionLoop*>(&entity)) {
        append_runs(loop->paths, true, out);
    } else if (const auto* multi = dynamic_cast<const ExtrusionMultiPath*>(&entity)) {
        append_runs(multi->paths, false, out);
    } else if (const auto* path = dynamic_cast<const ExtrusionPath*>(&entity); path != nullptr && !path->empty() && !path->is_force_no_extrusion()) {
        out.push_back({path->role(), {path}});
    }
}

LayerGeometry layer_geometry(const Layer& layer, const std::vector<const SupportLayer*>& supports, const Point& shift)
{
    LayerGeometry out;
    out.outline = &layer.lslices;
    out.above   = layer.upper_layer != nullptr ? &layer.upper_layer->lslices : nullptr;
    out.below   = layer.lower_layer != nullptr ? &layer.lower_layer->lslices : nullptr;
    out.shift   = shift;
    for (const LayerRegion* region : layer.regions()) {
        for (const Surface& surface : region->fill_surfaces.surfaces)
            out.surfaces.push_back({surface.surface_type, &surface.expolygon});
        append_shape_lines(region->perimeters, out.lines);
        append_shape_lines(region->fills, out.lines); // with the gap fill
    }
    for (const SupportLayer* support : supports) {
        append_shape_lines(support->support_fills, out.lines);
        for (const auto& [extruder, fills] : support->interface_by_extruder)
            append_shape_lines(fills, out.lines);
    }
    return out;
}

std::optional<std::size_t> layer_at_height(const std::vector<std::pair<double, double>>& bounds, double z)
{
    for (std::size_t i = 0; i < bounds.size(); ++i)
        if (z <= bounds[i].second + EPSILON) {
            return z >= bounds[i].first - EPSILON ? std::optional<std::size_t>(i) : std::nullopt;
        }
    return std::nullopt;
}

json layer_shape_json(const LayerGeometry& layer, const LayerShapeQuery& query)
{
    const auto wanted = [&query](const char* name) { return query.only.empty() || query.only.count(name) != 0; };
    PointBudget budget;
    budget.left             = query.points ? query.max_points : 0;
    bool        left_out    = false;
    json        out;

    std::vector<const ExPolygon*> islands;
    std::size_t                   holes = 0;
    double                        area  = 0.;
    for (const ExPolygon& island : *layer.outline) {
        islands.push_back(&island);
        holes += island.holes.size();
        area += island.area();
    }
    out["outline"] = {{"area", square_mm(area)},
                      {"box", box_json(get_extents(*layer.outline), layer.shift)},
                      {"island_count", islands.size()},
                      {"hole_count", holes},
                      {"islands", areas_json(islands, layer.shift, query.points && query.outline, budget, left_out)}};

    if (query.surfaces) {
        std::map<SurfaceType, std::vector<const ExPolygon*>> by_type;
        for (const ShapeSurface& surface : layer.surfaces)
            if (wanted(surface_type_name(surface.type)))
                by_type[surface.type].push_back(surface.area);
        json surfaces = json::object();
        for (const auto& [type, areas] : by_type) {
            double      size = 0.;
            BoundingBox box;
            for (const ExPolygon* one : areas) {
                size += one->area();
                box.merge(get_extents(*one));
            }
            json listed{{"count", areas.size()}, {"area", square_mm(size)}, {"box", box_json(box, layer.shift)}};
            if (query.points)
                listed["areas"] = areas_json(areas, layer.shift, true, budget, left_out);
            surfaces[surface_type_name(type)] = std::move(listed);
        }
        out["surfaces"] = std::move(surfaces);
    }

    if (query.lines) {
        struct Sum
        {
            std::size_t count  = 0;
            double      length = 0.;
            double      narrow = std::numeric_limits<double>::max();
            double      wide   = 0.;
            BoundingBox box;
            json        paths = json::array();
        };
        std::map<ExtrusionRole, Sum> by_role;
        for (const ShapeLine& line : layer.lines) {
            if (!wanted(ExtrusionEntity::role_to_cstr(line.role)))
                continue;
            Sum& sum = by_role[line.role];
            ++sum.count;
            Points points;
            for (const ExtrusionPath* piece : line.pieces) {
                sum.length += unscale<double>(piece->length());
                sum.narrow = std::min(sum.narrow, double(piece->width));
                sum.wide   = std::max(sum.wide, double(piece->width));
                for (const Point& point : piece->polyline.points) // the box of a line along an axis has no area: get_extents() drops it
                    sum.box.merge(point);
                if (query.points)
                    for (const Point& point : piece->polyline.points)
                        if (points.empty() || points.back() != point) // a piece starts where the last one ended
                            points.push_back(point);
            }
            if (query.points)
                if (json path = budget.take(points, layer.shift); !path.empty())
                    sum.paths.push_back(std::move(path));
        }
        json lines = json::object();
        for (auto& [role, sum] : by_role) {
            json listed{{"count", sum.count},
                        {"length", rounded(sum.length)},
                        {"width", json::array({rounded(sum.narrow), rounded(sum.wide)})},
                        {"box", box_json(sum.box, layer.shift)}};
            if (query.points)
                listed["paths"] = std::move(sum.paths);
            lines[ExtrusionEntity::role_to_cstr(role)] = std::move(listed);
        }
        out["lines"] = std::move(lines);
    }

    if (!query.at.empty()) {
        json answers = json::array();
        for (const Vec2d& mm : query.at)
            answers.push_back(at_json(layer, mm));
        out["at"] = std::move(answers);
    }

    if (query.points)
        out["point_count"] = budget.total;
    out["truncated"] = left_out || (query.points && budget.total > query.max_points);
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
