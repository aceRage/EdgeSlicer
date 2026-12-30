#include <catch2/catch.hpp>

// Edge (mcp gaps 23): what get_layer_shape says of a layer (LayerShape.hpp): sizes, counts and places on hand-made
// layers. A sliced object is in slic3rutils/mcp_layer_shape_tests.cpp: Print needs more than this suite links.

#include "slic3r/GUI/Mcp/LayerShape.hpp"

#include "libslic3r/ExtrusionEntityCollection.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI::Mcp;
using Catch::Matchers::WithinAbs;
using nlohmann::json;

namespace {

Point mm(double x, double y) { return Point(scaled<coord_t>(x), scaled<coord_t>(y)); }

Points square(double x0, double y0, double x1, double y1) { return {mm(x0, y0), mm(x1, y0), mm(x1, y1), mm(x0, y1)}; }

// 20 x 20 with a hole of 6 x 4, and an island of 2 x 2 in that hole.
ExPolygons ring_and_island()
{
    Points hole = square(5, 5, 11, 9);
    std::reverse(hole.begin(), hole.end());
    return {ExPolygon(square(0, 0, 20, 20), hole), ExPolygon(square(7, 6, 9, 8))};
}

ExtrusionPath path(ExtrusionRole role, const Points& points, float width = 0.4f, bool travel = false)
{
    ExtrusionPath out(role, 0.1, width, 0.2f, travel);
    out.polyline.points = points;
    return out;
}

void check_box(const json& box, double x0, double y0, double x1, double y1)
{
    INFO(box.dump());
    REQUIRE(box.is_object());
    CHECK_THAT(box["min"][0].get<double>(), WithinAbs(x0, 0.0011));
    CHECK_THAT(box["min"][1].get<double>(), WithinAbs(y0, 0.0011));
    CHECK_THAT(box["max"][0].get<double>(), WithinAbs(x1, 0.0011));
    CHECK_THAT(box["max"][1].get<double>(), WithinAbs(y1, 0.0011));
}

LayerShapeQuery ask(const std::vector<Vec2d>& at)
{
    LayerShapeQuery query;
    query.at = at;
    return query;
}

} // namespace

TEST_CASE("get_layer_shape: the outline's numbers are millimetres on the plate", "[McpLayerShape]")
{
    const ExPolygons outline = ring_and_island();
    LayerGeometry    layer;
    layer.outline = &outline;
    layer.shift   = mm(100, 50);

    json out = layer_shape_json(layer, {});
    CHECK_THAT(out["outline"]["area"].get<double>(), WithinAbs(400. - 24. + 4., 0.001));
    CHECK(out["outline"]["island_count"] == 2);
    CHECK(out["outline"]["hole_count"] == 1);
    check_box(out["outline"]["box"], 100, 50, 120, 70);
    const json& ring = out["outline"]["islands"][0];
    CHECK_THAT(ring["area"].get<double>(), WithinAbs(376., 0.001));
    CHECK_THAT(ring["holes"][0]["area"].get<double>(), WithinAbs(24., 0.001));
    check_box(ring["holes"][0]["box"], 105, 55, 111, 59);
    CHECK_FALSE(ring.contains("contour"));
    CHECK_FALSE(out.contains("surfaces"));
    CHECK_FALSE(out.contains("lines"));
    CHECK_FALSE(out.contains("at"));
    CHECK_FALSE(out.contains("point_count"));
    CHECK(out["truncated"] == false);

    LayerShapeQuery query;
    query.points = true;
    out          = layer_shape_json(layer, query);
    CHECK(out["point_count"] == 12);
    CHECK(out["truncated"] == false);
    CHECK(out["outline"]["islands"][0]["contour"][2] == json::array({120., 70.}));
    CHECK(out["outline"]["islands"][0]["holes"][0]["contour"].size() == 4);

    query.max_points = 6;
    out              = layer_shape_json(layer, query);
    CHECK(out["point_count"] == 12);
    CHECK(out["truncated"] == true);
    CHECK(out["outline"]["islands"][0]["contour"].size() == 4);
    CHECK(out["outline"]["islands"][0]["holes"][0]["contour"].size() == 2);
    CHECK(out["outline"]["islands"][1]["contour"].empty());
    CHECK(out["outline"]["hole_count"] == 1);
}

TEST_CASE("get_layer_shape: many islands are counted, and listed up to a limit", "[McpLayerShape]")
{
    ExPolygons outline;
    for (int i = 0; i < int(kLayerShapeMaxAreas) + 20; ++i)
        outline.emplace_back(square(3 * i, 0, 3 * i + 1, 1));
    LayerGeometry layer;
    layer.outline = &outline;

    LayerShapeQuery query;
    query.points = true;
    const json out = layer_shape_json(layer, query);
    CHECK(out["outline"]["island_count"] == outline.size());
    CHECK(out["outline"]["islands"].size() == kLayerShapeMaxAreas);
    CHECK_THAT(out["outline"]["area"].get<double>(), WithinAbs(double(outline.size()), 0.001));
    CHECK(out["point_count"] == 4 * outline.size());
    CHECK(out["truncated"] == true);

    // An empty layer has no box and nothing near a place.
    const ExPolygons none;
    layer.outline    = &none;
    const json empty = layer_shape_json(layer, ask({{1, 1}}));
    CHECK(empty["outline"]["island_count"] == 0);
    CHECK(empty["outline"]["box"].is_null());
    CHECK(empty["at"][0]["place"] == "outside");
    CHECK(empty["at"][0]["edge_distance"].is_null());
    CHECK(empty["at"][0]["nearest_line"].is_null());
}

TEST_CASE("get_layer_shape: a line is what the nozzle draws in one role", "[McpLayerShape]")
{
    // A square wall whose first and last side are outer wall, with an overhang between: two lines, not three.
    ExtrusionLoop loop;
    loop.paths.push_back(path(erExternalPerimeter, {mm(0, 0), mm(10, 0)}));
    loop.paths.push_back(path(erOverhangPerimeter, {mm(10, 0), mm(10, 10)}, 0.5f));
    loop.paths.push_back(path(erExternalPerimeter, {mm(10, 10), mm(0, 10), mm(0, 0)}, 0.45f));
    ExtrusionEntityCollection inner;
    inner.append(loop);
    ExtrusionEntityCollection all;
    all.append(inner);
    all.append(path(erTopSolidInfill, {mm(1, 1), mm(9, 1)}));
    all.append(path(erTopSolidInfill, {mm(1, 2), mm(9, 2)}));
    all.append(path(erTopSolidInfill, {mm(1, 5), mm(9, 5)}, 0.4f, true)); // extrudes nothing

    const ExPolygons outline{ExPolygon(square(0, 0, 10, 10))};
    LayerGeometry    layer;
    layer.outline = &outline;
    append_shape_lines(all, layer.lines);
    CHECK(layer.lines.size() == 4);

    LayerShapeQuery query;
    query.lines   = true;
    query.outline = false;
    query.points  = true;
    json out = layer_shape_json(layer, query);
    const json& wall = out["lines"]["Outer wall"];
    CHECK(wall["count"] == 1);
    CHECK_THAT(wall["length"].get<double>(), WithinAbs(30., 0.001));
    CHECK(wall["width"] == json::array({0.4, 0.45}));
    // Drawn on from the overhang's end, over the loop's start.
    CHECK(wall["paths"] == json::parse("[[[10.0,10.0],[0.0,10.0],[0.0,0.0],[10.0,0.0]]]"));
    CHECK(out["lines"]["Overhang wall"]["count"] == 1);
    CHECK(out["lines"]["Top surface"]["count"] == 2);
    CHECK_THAT(out["lines"]["Top surface"]["length"].get<double>(), WithinAbs(16., 0.001));
    CHECK(out["point_count"] == 4 + 2 + 4); // none of the outline
    CHECK_FALSE(out["outline"]["islands"][0].contains("contour"));

    query.only = {"Top surface"};
    out        = layer_shape_json(layer, query);
    CHECK(out["lines"].size() == 1);
    CHECK(out["point_count"] == 4);
}

TEST_CASE("get_layer_shape: what is at a place", "[McpLayerShape]")
{
    const ExPolygons outline = ring_and_island();
    const ExPolygons above{ExPolygon(square(0, 0, 10, 20))};
    const ExPolygon  top(square(12, 1, 19, 19)), sparse(square(1, 10, 4, 19));
    ExtrusionEntityCollection lines;
    lines.append(path(erTopSolidInfill, {mm(15, 1), mm(15, 19)}));
    lines.append(path(erExternalPerimeter, {mm(19.8, 0), mm(19.8, 20)}));

    LayerGeometry layer;
    layer.outline  = &outline;
    layer.above    = &above;
    layer.shift    = mm(100, 50);
    layer.surfaces = {{stTop, &top}, {stInternal, &sparse}};
    append_shape_lines(lines, layer.lines);

    const json at = layer_shape_json(layer, ask({{115.1, 60}, {102, 65}, {106, 56}, {108, 57}, {119.5, 60}, {125, 60}}))["at"];
    REQUIRE(at.size() == 6);
    // On the top surface, on its line.
    CHECK(at[0]["place"] == "island");
    CHECK(at[0]["island"] == 0);
    CHECK(at[0]["surface"] == "top");
    CHECK(at[0]["object_above"] == false);
    CHECK(at[0]["object_below"].is_null()); // the first layer
    CHECK(at[0]["nearest_line"]["role"] == "Top surface");
    CHECK_THAT(at[0]["nearest_line"]["distance"].get<double>(), WithinAbs(0.1, 0.001));
    CHECK(at[0]["nearest_line"]["covers"] == true);
    CHECK_THAT(at[0]["edge_distance"].get<double>(), WithinAbs(std::hypot(4.1, 1.), 0.001)); // the hole's corner
    // Over sparse infill, under the next layer.
    CHECK(at[1]["surface"] == "sparse");
    CHECK(at[1]["object_above"] == true);
    CHECK(at[1]["nearest_line"]["covers"] == false);
    // In the hole, then on the island in it.
    CHECK(at[2]["place"] == "hole");
    CHECK(at[2]["island"] == 0);
    CHECK(at[2]["surface"].is_null());
    CHECK_THAT(at[2]["edge_distance"].get<double>(), WithinAbs(1., 0.001));
    CHECK(at[3]["place"] == "island");
    CHECK(at[3]["island"] == 1);
    // Where the wall runs, and beside the object.
    CHECK(at[4]["place"] == "island");
    CHECK(at[4]["surface"].is_null());
    CHECK(at[4]["nearest_line"]["role"] == "Outer wall");
    CHECK(at[5]["place"] == "outside");
    CHECK(at[5]["island"].is_null());
    CHECK_THAT(at[5]["edge_distance"].get<double>(), WithinAbs(5., 0.001));
}

TEST_CASE("get_layer_shape: a height names one layer", "[McpLayerShape]")
{
    const std::vector<std::pair<double, double>> bounds{{0., 0.2}, {0.2, 0.5}, {0.9, 1.1}}; // nothing from 0.5 to 0.9
    CHECK(layer_at_height(bounds, 0.) == std::optional<std::size_t>(0));
    CHECK(layer_at_height(bounds, 0.2) == std::optional<std::size_t>(0));
    CHECK(layer_at_height(bounds, 0.21) == std::optional<std::size_t>(1));
    CHECK(layer_at_height(bounds, 0.5) == std::optional<std::size_t>(1));
    CHECK_FALSE(layer_at_height(bounds, 0.7));
    CHECK(layer_at_height(bounds, 1.1) == std::optional<std::size_t>(2));
    CHECK_FALSE(layer_at_height(bounds, 1.2));
    CHECK_FALSE(layer_at_height({{0.6, 0.8}}, 0.3)); // on a raft
    CHECK_FALSE(layer_at_height({}, 0.));
}

TEST_CASE("get_layer_shape: every surface type and role has a name of its own", "[McpLayerShape]")
{
    const std::vector<std::string> names = layer_shape_names();
    CHECK(std::set<std::string>(names.begin(), names.end()).size() == names.size());
    CHECK(std::count(names.begin(), names.end(), "unknown") == 0);
    CHECK(std::count(names.begin(), names.end(), "") == 0);
}
