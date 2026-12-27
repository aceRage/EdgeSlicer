#include <catch2/catch.hpp>

// Edge: the window-less part of canvas_state, canvas_click and canvas_drag (CanvasRules.hpp): how a place is named,
// where a point of the scene is on screen, and which pixels a drag goes through.

#include "slic3r/GUI/Mcp/CanvasRules.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r;
using namespace Slic3r::GUI::Mcp;
using Catch::Matchers::WithinAbs;

namespace {

CanvasTarget place(const json& value)
{
    CanvasTarget out;
    std::string  err;
    INFO(value.dump());
    const bool ok = parse_canvas_target(value, out, err);
    INFO(err);
    REQUIRE(ok);
    return out;
}

// Why the place is refused; empty when it is taken.
std::string refusal(const json& value)
{
    CanvasTarget out;
    std::string  err;
    return parse_canvas_target(value, out, err) ? std::string() : err.empty() ? std::string("no reason given") : err;
}

// Looks straight down on a 200 x 100 mm piece of the bed around the origin, in 800 x 400 pixels.
ViewCamera from_above()
{
    ViewCamera c;
    c.view(2, 3)       = -500.;
    c.projection(0, 0) = 1. / 100.;
    c.projection(1, 1) = 1. / 50.;
    c.projection(2, 2) = -1. / 1000.;
    c.viewport         = {0, 0, 800, 400};
    return c;
}

} // namespace

TEST_CASE("canvas place: each form is read as what it names", "[Mcp][McpCanvas]")
{
    const CanvasTarget pixel = place({{"x", 12.5}, {"y", 40}});
    CHECK(pixel.kind == CanvasTarget::Kind::Pixel);
    CHECK_THAT(pixel.x, WithinAbs(12.5, 1e-12));

    const CanvasTarget surface = place({{"object", 2}, {"part", 1}, {"instance", 3}, {"position", {1, 2, 3}}, {"space", "object"}});
    CHECK(surface.kind == CanvasTarget::Kind::Surface);
    CHECK(surface.object == 2);
    CHECK(surface.part == 1);
    CHECK(surface.instance == 3);
    CHECK(surface.object_space);
    CHECK_FALSE(place({{"object", 0}, {"position", {1, 2, 3}}}).object_space);
    CHECK(place({{"object", 0}, {"position", {1, 2, 3}}}).part == -1);

    const CanvasTarget front = place({{"object", 0}, {"direction", "front"}});
    CHECK(front.kind == CanvasTarget::Kind::Direction);
    CHECK_THAT(front.direction.y(), WithinAbs(-1., 1e-12));
    CHECK_THAT(place({{"object", 0}, {"direction", {0, 3, 4}}}).direction.z(), WithinAbs(0.8, 1e-12));

    const CanvasTarget handle = place({{"handle", "x"}, {"offset", {20, 0, 0}}});
    CHECK(handle.kind == CanvasTarget::Kind::Handle);
    CHECK(handle.handle == "x");
    CHECK_THAT(handle.offset.x(), WithinAbs(20., 1e-12));
    CHECK_FALSE(handle.turn.has_value());
    const CanvasTarget ring = place({{"handle", "z"}, {"turn", 30}, {"reach", 1.05}});
    REQUIRE(ring.turn.has_value());
    CHECK_THAT(*ring.turn, WithinAbs(30., 1e-12));

    CHECK(place({{"position", {1, 2, 3}}}).kind == CanvasTarget::Kind::World);
}

TEST_CASE("canvas place: what names no place, or two, is refused with a reason", "[Mcp][McpCanvas]")
{
    for (const char* text : {R"({})", R"([1, 2])", R"("top")", R"({"x": 1})", R"({"x": "1", "y": 2})", R"({"x": 1, "y": 2, "object": 0})",
                             R"({"object": 0})", R"({"object": -1, "direction": "top"})", R"({"object": 0, "direction": "up"})",
                             R"({"object": 0, "direction": [0, 0, 0]})", R"({"object": 0, "direction": "top", "position": [0, 0, 0]})",
                             R"({"object": 0, "direction": "top", "space": "object"})", R"({"object": 0, "position": [0, 0]})",
                             R"({"object": 0, "position": [0, 0, "1"]})", R"({"object": 0, "position": [0, 0, 1e300]})",
                             R"({"object": 0, "position": [0, 0, 1], "space": "part"})", R"({"object": 0.5, "direction": "top"})",
                             R"({"handle": ""})", R"({"handle": 1})", R"({"handle": "x", "object": 0})", R"({"handle": "x", "reach": 1})",
                             R"({"handle": "x", "turn": 10, "offset": [1, 0, 0]})", R"({"handle": "x", "turn": 10, "reach": 0})",
                             R"({"position": [0, 0, 0], "part": 1})", R"({"direction": "top"})"}) {
        INFO(text);
        const std::string why = refusal(json::parse(text));
        CHECK_FALSE(why.empty());
        CHECK(why != "no reason given");
    }
}

TEST_CASE("canvas projection: millimetres to pixels from the top left", "[Mcp][McpCanvas]")
{
    const ViewCamera camera = from_above();
    const auto       middle = project_point(camera, Vec3d(0., 0., 7.));
    REQUIRE(middle.has_value());
    CHECK_THAT(middle->x, WithinAbs(400., 1e-9));
    CHECK_THAT(middle->y, WithinAbs(200., 1e-9));
    // 4 pixels to a millimetre; up on the bed is up on screen, so a smaller y. Not rounded.
    const auto off = project_point(camera, Vec3d(10.1, 20., 0.));
    REQUIRE(off.has_value());
    CHECK_THAT(off->x, WithinAbs(440.4, 1e-9));
    CHECK_THAT(off->y, WithinAbs(120., 1e-9));
}

TEST_CASE("canvas projection: a point behind a perspective camera is nowhere", "[Mcp][McpCanvas]")
{
    ViewCamera camera;
    camera.projection       = Matrix4d::Zero();
    camera.projection(0, 0) = 1.;
    camera.projection(1, 1) = 1.;
    camera.projection(2, 2) = -1.;
    camera.projection(2, 3) = -2.;
    camera.projection(3, 2) = -1.; // w is the distance in front of the camera, which looks along -z
    camera.viewport         = {0, 0, 200, 200};
    const auto ahead        = project_point(camera, Vec3d(1., 0., -2.));
    REQUIRE(ahead.has_value());
    CHECK_THAT(ahead->x, WithinAbs(150., 1e-9));
    CHECK_FALSE(project_point(camera, Vec3d(1., 0., 2.)).has_value());
    CHECK_FALSE(project_point(camera, Vec3d(1., 0., 0.)).has_value());
}

TEST_CASE("canvas pixels: the edges of the view", "[Mcp][McpCanvas]")
{
    CHECK(on_canvas({0., 0.}, 800, 400));
    CHECK(on_canvas({799.4, 399.4}, 800, 400));
    CHECK_FALSE(on_canvas({799.6, 10.}, 800, 400));
    CHECK_FALSE(on_canvas({10., 400.}, 800, 400));
    CHECK_FALSE(on_canvas({-1., 10.}, 800, 400));
}

TEST_CASE("canvas drag: whole pixels, every stop met, no pixel twice in a row", "[Mcp][McpCanvas]")
{
    const auto moves = drag_moves({{0., 0.}, {10., 0.}, {10., 5.}}, 4);
    REQUIRE(moves.size() == 8);
    CHECK_THAT(moves[3].x, WithinAbs(10., 1e-12)); // the middle stop
    CHECK_THAT(moves[3].y, WithinAbs(0., 1e-12));
    CHECK_THAT(moves.back().x, WithinAbs(10., 1e-12));
    CHECK_THAT(moves.back().y, WithinAbs(5., 1e-12));
    ScreenPoint last{0., 0.};
    for (const ScreenPoint& p : moves) {
        CHECK(p.x == std::round(p.x));
        CHECK(p.y == std::round(p.y));
        CHECK((p.x != last.x || p.y != last.y));
        last = p;
    }

    CHECK(drag_moves({{0., 0.}, {2., 0.}}, 12).size() == 2); // shorter than its steps
    CHECK(drag_moves({{5., 5.}, {5.2, 5.}}, 12).size() == 1); // still a drag: one move, onto its last stop
    CHECK(drag_moves({{0., 0.}, {100., 0.}}, 0).size() == 1);
    CHECK(drag_moves({{1., 1.}}, 12).empty());
}

TEST_CASE("canvas drag: a turn about a ring", "[Mcp][McpCanvas]")
{
    const Vec3d center(100., 100., 10.), start(111.5, 100., 10.); // the handle of a ring of radius 10
    const Vec3d quarter = turned_about(start, center, Vec3d(0., 0., 2.), 90., 0., 10.);
    CHECK_THAT(quarter.x(), WithinAbs(100., 1e-9));
    CHECK_THAT(quarter.y(), WithinAbs(111.5, 1e-9));
    CHECK_THAT(quarter.z(), WithinAbs(10., 1e-9));
    const Vec3d inside = turned_about(start, center, Vec3d(0., 0., 1.), 180., 0.5, 10.);
    CHECK_THAT(inside.x(), WithinAbs(95., 1e-9));
    CHECK_THAT(inside.y(), WithinAbs(100., 1e-9));
    const Vec3d other_way = turned_about(start, center, Vec3d(0., 0., -1.), 90., 0., 10.);
    CHECK_THAT(other_way.y(), WithinAbs(88.5, 1e-9));
}

TEST_CASE("canvas drag: a turn reads as its shorter angles", "[Mcp][McpCanvas]")
{
    const auto same = [](const Vec3d& given, const Vec3d& wanted) {
        const Vec3d got = short_angles(given);
        INFO(got.transpose());
        CHECK((got - wanted).norm() < 1e-9);
    };
    same({180., -180., 150.}, {0., 0., -30.});
    same({0., 0., 300.}, {0., 0., -60.});
    same({0., 0., 30.}, {0., 0., 30.});
    same({90., 0., 0.}, {90., 0., 0.});
    same({10., 20., 30.}, {10., 20., 30.});
}

TEST_CASE("canvas handles: names of the move, rotate and scale tools", "[Mcp][McpCanvas]")
{
    CHECK(handle_name("move", 0) == "x");
    CHECK(handle_name("rotate", 2) == "z");
    CHECK(handle_name("scale", 1) == "+x");
    CHECK(handle_name("scale", 5) == "+z");
    CHECK(handle_name("scale", 9) == "-x+y");
    CHECK(handle_name("scale", 10) == "10");
    CHECK(handle_name("cut", 3) == "3");
}
