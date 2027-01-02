// EdgeSlicer, acceleration near overhangs (overhang_ramp_acceleration): on outer walls the lower acceleration is in force
// beside every speed step of a slowed stretch, and nothing else about the print changes.
//
// The slicing tests print a standing plate with two counterbored holes with the setting off and on, and compare the two
// move by move: the same line, flow and speeds, only the acceleration differs and some moves are cut in two.

#include <catch2/catch.hpp>

#include "test_data.hpp"

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/OverhangRamp.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/libslic3r.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// ---- the zones ---------------------------------------------------------------------------------------------------------

namespace {

// 200 mm/s and 50 at 2000 mm/s2: (200^2 - 50^2) / (2 * 2000) = 9.375 mm, 11.72 with the margin.
constexpr double LEAD = 9.375 * OVERHANG_RAMP_MARGIN;

} // namespace

TEST_CASE("Overhang ramp zones reach as far as the speed change needs", "[OverhangRamp]")
{
    const std::vector<OverhangRampMove> moves{ { 50., 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } };
    for (bool closed : { false, true }) {
        INFO("closed " << closed);
        const auto zones = overhang_ramp_zones(moves, closed, 2000., 0.42);
        REQUIRE(zones.size() == 1);
        CHECK_THAT(zones[0].start, WithinAbs(50. - LEAD, 1e-6));
        CHECK_THAT(zones[0].end, WithinAbs(55. + LEAD, 1e-6));
    }
}

TEST_CASE("Overhang ramp zones: what counts as slowed", "[OverhangRamp]")
{
    CHECK(overhang_ramp_zones({}, true, 2000., 0.42).empty());
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 191., 200. }, { 50., 200., 200. } }, true, 2000., 0.42).empty());
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 190., 200. }, { 50., 200., 200. } }, true, 2000., 0.42).size() == 1);
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 5., 50., 200. } }, true, 0., 0.42).empty());
    // A wall that is slow all along because of its own speed (a small perimeter) is not slowed.
    CHECK(overhang_ramp_zones({ { 20., 40., 40. }, { 5., 40., 40. } }, true, 2000., 0.42).empty());
    // A loop that is slowed all along at one speed has no speed step.
    CHECK(overhang_ramp_zones({ { 20., 50., 200. }, { 5., 50., 200. } }, true, 2000., 0.42).empty());
    // At two speeds it has two.
    const auto two = overhang_ramp_zones({ { 20., 50., 200. }, { 15., 20., 200. } }, true, 2000., 0.42);
    REQUIRE(two.size() == 3);
    CHECK_THAT(two[0].start, WithinAbs(0., 1e-6));
    CHECK_THAT(two[0].end, WithinAbs(OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(two[1].start, WithinAbs(20. - OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(two[1].end, WithinAbs(20. + OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(two[2].start, WithinAbs(35. - OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(two[2].end, WithinAbs(35., 1e-6));
}

TEST_CASE("Overhang ramp zones leave out the middle of a long slowed stretch", "[OverhangRamp]")
{
    const auto zones = [](double slowed) {
        return overhang_ramp_zones({ { 50., 200., 200. }, { slowed, 50., 200. }, { 50., 200., 200. } }, false, 2000., 0.42);
    };
    const auto apart = zones(20.);
    REQUIRE(apart.size() == 2);
    CHECK_THAT(apart[0].start, WithinAbs(50. - LEAD, 1e-6));
    CHECK_THAT(apart[0].end, WithinAbs(50. + OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(apart[1].start, WithinAbs(70. - OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(apart[1].end, WithinAbs(70. + LEAD, 1e-6));
    // Not for less than OVERHANG_RAMP_MIN_GAP between the two.
    CHECK(zones(2. * OVERHANG_RAMP_PAD + OVERHANG_RAMP_MIN_GAP - 0.1).size() == 1);
    CHECK(zones(2. * OVERHANG_RAMP_PAD + OVERHANG_RAMP_MIN_GAP + 0.1).size() == 2);
    // The steps inside a stretch have zones too: 50 to 20 mm/s and back.
    const auto inside = overhang_ramp_zones({ { 50., 200., 200. }, { 20., 50., 200. }, { 20., 20., 200. }, { 20., 50., 200. }, { 50., 200., 200. } },
                                            false, 2000., 0.42);
    REQUIRE(inside.size() == 4);
    CHECK_THAT(inside[1].start, WithinAbs(70. - OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(inside[1].end, WithinAbs(70. + OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(inside[2].start, WithinAbs(90. - OVERHANG_RAMP_PAD, 1e-6));
    CHECK_THAT(inside[2].end, WithinAbs(90. + OVERHANG_RAMP_PAD, 1e-6));
}

TEST_CASE("Overhang ramp zones hold a speed change made of small steps", "[OverhangRamp]")
{
    // From 200 to 101 mm/s in steps of 9 every half millimetre: none is a big one.
    std::vector<OverhangRampMove> moves{ { 50., 200., 200. } };
    for (int i = 1; i < 11; ++i)
        moves.push_back({ 0.5, 200. - 9. * i, 200. });
    moves.push_back({ 50., 101., 200. });
    const auto zones = overhang_ramp_zones(moves, false, 2000., 0.42);
    REQUIRE(zones.size() == 1);
    // The step to 101 mm/s is at 55. (200^2 - 101^2) / 4000 = 7.45 mm before it the head has to brake.
    CHECK(zones[0].start < 55. - 7.45);
    CHECK_THAT(zones[0].end, WithinAbs(55. + OVERHANG_RAMP_PAD, 1e-6));
}

TEST_CASE("Overhang ramp zones end at a hard corner", "[OverhangRamp]")
{
    const auto after = [](double corner_speed, double corner_at) {
        return overhang_ramp_zones({ { 50., 200., 200. }, { 20., 50., 200. }, { corner_at, 200., 200. }, { 50., 200., 200., corner_speed } },
                                   false, 2000., 0.42).back();
    };
    // Taken no faster than the overhang.
    CHECK_THAT(after(9., 4.).end, WithinAbs(74., 1e-6));
    CHECK_THAT(after(50., 4.).end, WithinAbs(74., 1e-6));
    // Inside the margin too.
    CHECK_THAT(after(9., 10.5).end, WithinAbs(80.5, 1e-6));
    // Faster than the overhang: the speed change goes on behind it. And one behind the zone is nothing to it.
    CHECK_THAT(after(51., 4.).end, WithinAbs(70. + LEAD, 1e-6));
    CHECK_THAT(after(9., 13.).end, WithinAbs(70. + LEAD, 1e-6));

    // In front of the stretch: the corner is where the 4 mm move starts.
    const auto before = overhang_ramp_zones({ { 46., 200., 200. }, { 4., 200., 200., 9. }, { 20., 50., 200. }, { 50., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(before.size() == 2);
    CHECK_THAT(before[0].start, WithinAbs(46., 1e-6));

    // At the step itself nothing is left of the speed change: a wall that is slow from corner to corner has no zone.
    CHECK(overhang_ramp_zones({ { 50., 200., 200. }, { 20., 50., 200., 9. }, { 50., 200., 200., 9. } }, false, 2000., 0.42).empty());

    // Taken no faster than the head is there, which can be slower than the wall is written: 50 mm/s, 0.5 mm at 100 behind a
    // hard corner, then 200. The head leaves the 0.5 mm at sqrt(50^2 + 2 * 2000 * 0.5) = 67 mm/s.
    const auto behind = [](double corner_speed) {
        return overhang_ramp_zones({ { 50., 200., 200. }, { 20., 50., 200. }, { 0.5, 100., 200., 9. }, { 50., 200., 200., corner_speed } },
                                   false, 2000., 0.42);
    };
    CHECK(behind(60.).size() == 1);
    REQUIRE(behind(90.).size() == 2);
    CHECK_THAT(behind(90.)[1].end, WithinAbs(70.5 + (200. * 200. - 4500.) / 4000. * OVERHANG_RAMP_MARGIN, 1e-6));

    // Across the first point of a loop, both ways round.
    const auto forward = overhang_ramp_zones({ { 40., 200., 200., 9. }, { 40., 200., 200. }, { 20., 50., 200. }, { 4., 200., 200. } }, true, 2000., 0.42);
    REQUIRE(forward.size() == 2);
    CHECK_THAT(forward[1].end, WithinAbs(104., 1e-6));
    const auto backward = overhang_ramp_zones({ { 4., 200., 200., 9. }, { 20., 50., 200. }, { 80., 200., 200. } }, true, 2000., 0.42);
    REQUIRE(backward.size() == 2);
    CHECK_THAT(backward[0].start, WithinAbs(0., 1e-6));
    CHECK_THAT(backward[1].end, WithinAbs(24. + LEAD, 1e-6));
}

TEST_CASE("Overhang ramp corner speed is never below the printer's", "[OverhangRamp]")
{
    const auto turned = [](double degrees) { return Vec2d(std::cos(degrees * PI / 180.), std::sin(degrees * PI / 180.)); };
    CHECK(std::isinf(overhang_ramp_corner_speed(turned(30.), turned(30.), 9.)));
    CHECK_THAT(overhang_ramp_corner_speed(turned(0.), turned(90.), 9.), WithinAbs(9., 1e-6));
    double last = 1e9;
    for (int turn = 5; turn <= 175; turn += 5) {
        const double speed = overhang_ramp_corner_speed(turned(0.), turned(turn), 9.);
        INFO("turn " << turn << ": " << speed << " mm/s");
        CHECK(speed < last);
        last = speed;
        // Klipper, v^2 = scv^2 (sqrt(2) - 1) sin(t / 2) / (1 - sin(t / 2)) with t the angle between the lines.
        const double half = std::sin((180. - turn) / 2. * PI / 180.);
        CHECK(speed > 9. * std::sqrt((std::sqrt(2.) - 1.) * half / (1. - half)) - 1e-6);
        // Jerk: neither axis changes by more than 9 mm/s, whichever way the corner points.
        for (int way = 0; way < 90; way += 7) {
            const Vec2d change = turned(way + turn) - turned(way);
            CHECK(speed > 9. / std::max(std::abs(change.x()), std::abs(change.y())) - 1e-6);
        }
    }
}

TEST_CASE("Overhang ramp zones count from the speed the head can have", "[OverhangRamp]")
{
    // 10 mm/s, then 0.2 mm at 150: the head leaves them at sqrt(100 + 2 * 2000 * 0.2) = 30 mm/s, not at 150.
    const double lead  = (200. * 200. - 100.) / 4000. * OVERHANG_RAMP_MARGIN;
    const auto   after = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 10., 200. }, { .2, 150., 200. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(after.size() == 1);
    CHECK_THAT(after[0].end, WithinAbs(65. + lead, 1e-6));
    // The same before it, mirrored.
    const auto before = overhang_ramp_zones({ { 60., 200., 200. }, { .2, 150., 200. }, { 5., 10., 200. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(before.size() == 1);
    CHECK_THAT(before[0].start, WithinAbs(60.2 - lead, 1e-6));
    // The wall's own speed is not the same all along (its width changes): the zone goes on until the head has it.
    const auto widths = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 10., 200. }, { 2., 150., 150. }, { 60., 200., 200. } }, false, 2000., 0.42);
    REQUIRE(widths.size() == 1);
    CHECK_THAT(widths[0].end, WithinAbs(65. + lead, 1e-6));
    // A move of no length is no speed step.
    const auto point = overhang_ramp_zones({ { 60., 200., 200. }, { 15., 50., 200. }, { 0., 200., 200. }, { 15., 50., 200. }, { 60., 200., 200. } },
                                           false, 2000., 0.42);
    CHECK(point.size() == 2);
}

TEST_CASE("Overhang ramp zones carry the speed through the next slowed stretch", "[OverhangRamp]")
{
    // 20 mm/s, 1 mm at the wall's speed, 1 mm at 180: the head is still at 91 mm/s there, sqrt(400 + 2 * 2000 * 2).
    const auto zones = overhang_ramp_zones({ { 60., 200., 200. }, { 5., 20., 200. }, { 1., 200., 200. }, { 1., 180., 200. }, { 60., 200., 200. } },
                                           true, 2000., 0.42);
    REQUIRE(zones.size() == 1);
    CHECK_THAT(zones[0].end, WithinAbs(65. + (200. * 200. - 400.) / 4000. * OVERHANG_RAMP_MARGIN, 1e-6));
}

TEST_CASE("Overhang ramp zones of two close overhangs are one", "[OverhangRamp]")
{
    const auto zones = [](double between) {
        return overhang_ramp_zones({ { 50., 200., 200. }, { 5., 50., 200. }, { between, 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } },
                                   false, 2000., 0.42);
    };
    CHECK(zones(5.).size() == 1);   // the head never gets to the wall's speed
    CHECK(zones(15.).size() == 1);  // the margins meet
    CHECK(zones(2. * LEAD + OVERHANG_RAMP_MIN_GAP - 0.1).size() == 1);
    CHECK(zones(2. * LEAD + OVERHANG_RAMP_MIN_GAP + 0.1).size() == 2);
}

TEST_CASE("Overhang ramp zones run on across the start of a loop", "[OverhangRamp]")
{
    // Slowed right behind the start: the lead-in is at the end of the loop.
    const std::vector<OverhangRampMove> moves{ { 2., 200., 200. }, { 5., 50., 200. }, { 93., 200., 200. } };
    const auto loop = overhang_ramp_zones(moves, true, 2000., 0.42);
    REQUIRE(loop.size() == 2);
    CHECK_THAT(loop[0].start, WithinAbs(0., 1e-6));
    CHECK_THAT(loop[0].end, WithinAbs(7. + LEAD, 1e-6));
    CHECK_THAT(loop[1].start, WithinAbs(102. - LEAD, 1e-6));
    CHECK_THAT(loop[1].end, WithinAbs(100., 1e-6));
    // An open wall starts there.
    const auto open = overhang_ramp_zones(moves, false, 2000., 0.42);
    REQUIRE(open.size() == 1);
    CHECK_THAT(open[0].start, WithinAbs(0., 1e-6));
    // A slowed stretch that holds the start itself.
    const auto over = overhang_ramp_zones({ { 2., 50., 200. }, { 96., 200., 200. }, { 2., 50., 200. } }, true, 2000., 0.42);
    REQUIRE(over.size() == 2);
    CHECK_THAT(over[0].start, WithinAbs(0., 1e-6));
    CHECK_THAT(over[0].end, WithinAbs(2. + LEAD, 1e-6));
    CHECK_THAT(over[1].start, WithinAbs(98. - LEAD, 1e-6));
    CHECK_THAT(over[1].end, WithinAbs(100., 1e-6));
}

TEST_CASE("Overhang ramp zone edges leave no short move", "[OverhangRamp]")
{
    // The zone would start at 38.28; a move ends 0.09 mm from there, and another 0.15 mm.
    const auto start = [](double first) {
        return overhang_ramp_zones({ { first, 200., 200. }, { 50. - first, 200., 200. }, { 5., 50., 200. }, { 50., 200., 200. } },
                                   false, 2000., 0.42).front().start;
    };
    CHECK_THAT(start(38.19), WithinAbs(38.19, 1e-6));
    CHECK_THAT(start(38.37), WithinAbs(38.37, 1e-6));
    CHECK_THAT(start(38.13), WithinAbs(50. - LEAD, 1e-6));
}

// ---- in the G-code -----------------------------------------------------------------------------------------------------

namespace {

using Items = std::vector<ConfigBase::SetDeserializeItem>;

constexpr int WALL_ACC = 7000;
constexpr int RAMP_ACC = 2000;
constexpr double JERK = 9.;

TriangleMesh counterbore_plate()
{
    TriangleMesh mesh;
    REQUIRE(mesh.ReadSTLFile((std::string(TEST_DATA_DIR) + "/overhang_ramp/counterbore_plate.stl").c_str()));
    return mesh;
}

// Walls at 200 mm/s and 7000 mm/s2, overhangs at 50 / 30 / 10 mm/s, as the P3C's Standard process. Layer cooling is off, so
// the speeds are those the generator decided.
// The layer fan is the same whatever the layer time, which the lower acceleration makes
// longer: a fan that differs is then the overhang fan.
DynamicPrintConfig plate_config(const Items &items)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "gcode_flavor", "marlin2" },
        { "use_relative_e_distances", "1" },
        { "before_layer_change_gcode", "G92 E0" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "outer_wall_speed", "200" },
        { "inner_wall_speed", "300" },
        { "bridge_speed", "50" },
        { "enable_overhang_speed", "1" },
        { "overhang_1_4_speed", "0" },
        { "overhang_2_4_speed", "50" },
        { "overhang_3_4_speed", "30" },
        { "overhang_4_4_speed", "10" },
        { "slowdown_for_curled_perimeters", "0" },
        { "slow_down_for_layer_cooling", "0" },
        { "slow_down_layers", "0" },
        { "fan_min_speed", "20" },
        { "fan_max_speed", "20" },
        { "small_perimeter_threshold", "0" },
        { "filament_max_volumetric_speed", "100" },
        { "default_acceleration", "10000" },
        { "outer_wall_acceleration", "7000" },
        { "inner_wall_acceleration", "9000" },
        { "bridge_acceleration", "50%" },
        { "travel_acceleration", "10000" },
        { "machine_max_acceleration_extruding", "20000,20000" },
        { "machine_max_acceleration_travel", "20000,20000" },
        { "machine_max_acceleration_x", "20000,20000" },
        { "machine_max_acceleration_y", "20000,20000" },
        { "default_jerk", "0" },
        { "machine_max_jerk_x", "9,9" },
        { "machine_max_jerk_y", "9,9" },
        { "wipe_on_loops", "0" },
        { "enable_arc_fitting", "0" },
        { "skirt_loops", "0" },
        { "brim_type", "no_brim" },
        { "seam_position", "aligned" },
        { "gcode_label_objects", "0" },
    });
    for (const ConfigBase::SetDeserializeItem &item : items)
        config.set_deserialize_strict({ item });
    return config;
}

std::string slice_plate(const Items &items) { return Test::slice({ counterbore_plate() }, plate_config(items)); }

Items with(Items items, const std::string &ramp)
{
    items.push_back({ "overhang_ramp_acceleration", ramp });
    return items;
}

struct Move
{
    double      x0, y0, z0, x1, y1, z1, e;
    double      speed; // mm/s
    int         acc;   // the print acceleration in force
    std::string role;
    int         layer;
    int         wall;  // moves without a travel between them have the same number
    int         fan;   // the part cooling fan in force, 0 to 255

    double length() const { return std::hypot(x1 - x0, y1 - y0); }
    bool   extrudes() const { return e > 0. && length() > 0.; }
};

// The XY moves of the print.
std::vector<Move> read_moves(const std::string &gcode)
{
    std::vector<Move>  out;
    std::istringstream in(gcode);
    std::string        line, role;
    double             x = 0., y = 0., z = 0., f = 0.;
    int                acc = 0, layer = -1, wall = 0, fan = 0;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        // At the end of the file, at its start for a Bambu printer.
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0)
            while (std::getline(in, line) && line.rfind("; CONFIG_BLOCK_END", 0) != 0) {}
        if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.rfind("; FEATURE: ", 0) == 0)
            role = line.substr(11);
        else if (line.rfind(";LAYER_CHANGE", 0) == 0 || line.rfind("; CHANGE_LAYER", 0) == 0) {
            ++layer;
            ++wall;
        }
        const std::string code = line.substr(0, line.find(';'));
        if (code.rfind("M204 ", 0) == 0) {
            for (const char *word : { " P", " S" })
                if (const size_t pos = code.find(word); pos != std::string::npos)
                    acc = std::atoi(code.c_str() + pos + 2);
            continue;
        }
        if (const size_t pos = code.find(" ACCEL="); code.rfind("SET_VELOCITY_LIMIT", 0) == 0 && pos != std::string::npos) {
            acc = std::atoi(code.c_str() + pos + 7);
            continue;
        }
        // The part cooling fan has no number, or 1 on a Bambu printer. The others are not along the wall.
        if (code.rfind("M107", 0) == 0) {
            fan = 0;
            continue;
        }
        if (code.rfind("M106", 0) == 0) {
            if (const size_t pos = code.find(" S"); pos != std::string::npos && (code.find(" P") == std::string::npos || code.find(" P1 ") != std::string::npos))
                fan = std::atoi(code.c_str() + pos + 2);
            continue;
        }
        if (code.rfind("G1 ", 0) != 0 && code.rfind("G0 ", 0) != 0)
            continue;
        std::istringstream words(code.substr(3));
        std::string        w;
        Move               m{ x, y, z, x, y, z, 0., 0., acc, role, layer, wall, fan };
        while (words >> w) {
            const double v = std::atof(w.c_str() + 1);
            switch (w[0]) {
            case 'X': m.x1 = v; break;
            case 'Y': m.y1 = v; break;
            case 'Z': m.z1 = v; break;
            case 'E': m.e = v; break;
            case 'F': f = v; break;
            default: break;
            }
        }
        m.speed = f / 60.;
        x       = m.x1;
        y       = m.y1;
        z       = m.z1;
        if (m.length() == 0.)
            continue;
        if (!m.extrudes())
            ++wall;
        out.push_back(m);
    }
    return out;
}

bool is_outer(const Move &m) { return m.role == "Outer wall"; }
bool is_wall(const Move &m) { return is_outer(m) || m.role == "Overhang wall"; }

// Outer walls: every run of wall extrusions that holds an outer wall move.
std::vector<std::vector<Move>> outer_walls(const std::vector<Move> &moves)
{
    std::map<int, std::vector<Move>> walls;
    std::set<int>                    outer;
    for (const Move &m : moves)
        if (m.extrudes() && is_wall(m)) {
            walls[m.wall].push_back(m);
            if (is_outer(m))
                outer.insert(m.wall);
        }
    std::vector<std::vector<Move>> out;
    for (auto &[id, wall] : walls)
        if (outer.count(id) > 0)
            out.push_back(std::move(wall));
    return out;
}

// The same print but for the acceleration of the outer walls: `on` may only cut moves of `off` in pieces.
void check_same_print(const std::vector<Move> &off, const std::vector<Move> &on)
{
    REQUIRE(off.size() > 1000);
    size_t      j = 0, wrong = 0, cut = 0, other_acc = 0;
    std::string first;
    for (size_t i = 0; i < off.size() && wrong == 0; ++i) {
        const Move &a      = off[i];
        double      length = 0., e = 0.;
        size_t      pieces = 0;
        bool        ok     = true;
        for (bool there = false; ok && !there; ++j, ++pieces) {
            if (j == on.size()) {
                ok = false;
                break;
            }
            const Move &b = on[j];
            ok            = b.role == a.role && b.layer == a.layer && std::abs(b.speed - a.speed) < 1e-3 && b.fan == a.fan;
            length += b.length();
            e += b.e;
            there = std::hypot(b.x1 - a.x1, b.y1 - a.y1) < 1e-3 && std::abs(b.z1 - a.z1) < 2e-3 && length > a.length() - 2e-3;
            ok &= length < a.length() + 3e-3;
            if (!is_wall(a) && b.acc != a.acc)
                ++other_acc;
        }
        // Five decimals of E in every piece.
        ok &= std::abs(e - a.e) < 3e-5;
        cut += pieces > 0 ? pieces - 1 : 0;
        if (!ok) {
            std::ostringstream what;
            what << "layer " << a.layer << " " << a.role << " X" << a.x1 << " Y" << a.y1 << " F" << a.speed << " fan " << a.fan << " E" << a.e << " length " << a.length()
                 << ": pieces " << pieces << " length " << length << " E " << e;
            first = what.str();
            ++wrong;
        }
    }
    INFO(first);
    CHECK(wrong == 0);
    CHECK(j == on.size());
    CHECK(other_acc == 0);
    CHECK(cut > 0);
}

struct ZoneCount
{
    size_t walls = 0, with_zone = 0, steps = 0, in_zone = 0, outside = 0, slowed_outside = 0, cut_leads = 0;
};

// The rules, for every outer wall above the first layer: the lower acceleration on both sides of every speed step of a slowed
// stretch and on its fast side as long as the speed change needs, or up to a corner that ends the speed change; and
// nowhere else, but for the margins and short gaps. Such a corner is one taken no faster than the head is, at the lower
// acceleration, at the last step in front of it.
ZoneCount check_zones(const std::vector<Move> &moves, int ramp, int normal, bool scarf = false)
{
    struct Step
    {
        double at;     // mm from the start of the wall
        double side;   // 1: the fast side is behind it, -1: in front of it
        double slow;   // mm/s
        double head;   // the squared speed the head can have there
        double first;  // mm to the corner that ends the speed change on the fast side, 1e9 without one
        double last;   // mm to the one that ends the zone of this step
    };
    ZoneCount n;
    size_t    step_wrong = 0, too_long = 0, too_short = 0, first_layer = 0, other = 0;
    double    longest = 0.;
    for (const std::vector<Move> &wall : outer_walls(moves)) {
        if (wall.front().layer <= 0) {
            first_layer += std::count_if(wall.begin(), wall.end(), [ramp](const Move &m) { return m.acc == ramp; });
            continue;
        }
        ++n.walls;
        double own = 0., total = 0.;
        for (const Move &m : wall) {
            if (is_outer(m))
                own = std::max(own, m.speed);
            total += m.length();
        }
        const auto slowed = [own](const Move &m) { return own - m.speed >= 10. - 0.02; };
        if (std::none_of(wall.begin(), wall.end(), slowed)) {
            other += std::count_if(wall.begin(), wall.end(), [normal](const Move &m) { return m.acc != normal; });
            continue;
        }
        // The two ends of a loop meet, those of an open wall do not. A scarf joint lays the stretch at the seam twice, so
        // its zones do not run on across the start (on a short loop the ends meet all the same).
        const bool closed = !scarf && std::hypot(wall.front().x0 - wall.back().x1, wall.front().y0 - wall.back().y1) < 0.5;
        const int  count  = int(wall.size());
        // The highest speed at the start of every move.
        std::vector<double> corners(wall.size(), 1e9);
        const auto          direction = [](const Move &m) { return Vec2d(Vec2d(m.x1 - m.x0, m.y1 - m.y0) / m.length()); };
        const Move         *before    = nullptr;
        for (int i = closed ? -count : 0; i < count; ++i) {
            const Move &m = wall[(i + count) % count];
            if (m.length() < OVERHANG_RAMP_MIN_CORNER_MOVE)
                continue;
            if (before != nullptr)
                corners[(i + count) % count] = overhang_ramp_corner_speed(direction(*before), direction(m), JERK);
            before = &m;
        }
        // The squared speed the head can have where it leaves a move and (backwards) where it enters one.
        std::vector<double> leave, enter;
        for (const Move &m : wall)
            leave.push_back(m.speed * m.speed);
        enter = leave;
        for (int k = 1; k < (closed ? 2 * count : count); ++k) {
            const int i = k % count, r = count - 1 - k % count;
            leave[i] = std::min(leave[i], leave[(i + count - 1) % count] + 2. * ramp * wall[i].length());
            enter[r] = std::min(enter[r], enter[(r + 1) % count] + 2. * ramp * wall[r].length());
        }
        std::vector<Step> steps;
        double            pos = 0.;
        for (int i = 0; i < count; ++i) {
            const int   p = (i + count - 1) % count;
            const Move &m = wall[i], &prev = wall[p];
            if ((i > 0 || closed) && std::abs(m.speed - prev.speed) > 1.02 && (slowed(m) || slowed(prev))) {
                const bool   up   = m.speed > prev.speed;
                const double head = up ? leave[p] : enter[i];
                Step         step{ pos, up ? 1. : -1., std::min(m.speed, prev.speed), head, 1e9, 1e9 };
                double       walked = 0., level = std::sqrt(head);
                for (int k = 0; k < count && step.last == 1e9; ++k) {
                    int j = up ? i + k : i - 1 - k;
                    if (!closed && (j < 0 || j >= count))
                        break;
                    j                = (j + count) % count;
                    const int   next = (j + 1) % count, last = (j + count - 1) % count;
                    const Move &from = wall[up ? last : next];
                    // The next speed step on the way: the head is faster by then.
                    if (k > 0 && wall[j].speed > from.speed + 1.02)
                        level = std::max(level, std::sqrt(up ? leave[last] : enter[next]));
                    // The coordinates have three decimals: a corner near the limit is read as the slicer did, whichever way.
                    const double corner = corners[up ? j : next];
                    if (corner <= level * 1.02)
                        step.first = std::min(step.first, walked);
                    if (corner <= std::sqrt(head) * 0.98)
                        step.last = walked;
                    walked += wall[j].length();
                }
                if (step.first < (own * own - step.slow * step.slow) / (2. * ramp))
                    ++n.cut_leads;
                ++n.steps;
                if (i > 0 && step.first > 0. && (m.acc > ramp || prev.acc > ramp))
                    ++step_wrong;
                steps.push_back(step);
            }
            pos += m.length();
        }
        n.with_zone += std::any_of(wall.begin(), wall.end(), [ramp](const Move &m) { return m.acc <= ramp; });
        const std::vector<double> turns = closed ? std::vector<double>{ -total, 0., total } : std::vector<double>{ 0. };
        pos                             = 0.;
        for (const Move &m : wall) {
            const int points = std::max(1, int(m.length() / 0.25));
            double    reach = 0., spare = 1e9;
            for (int k = 0; k <= points; ++k) {
                double nearest = 1e9;
                for (const Step &step : steps)
                    for (double turn : turns) {
                        // How far the point is on the fast side of the step, and how far beyond what it may reach.
                        const double at   = step.side * (pos + m.length() * k / points - step.at - turn);
                        const double lead = std::min(std::max((own * own - step.head) / (2. * ramp) * OVERHANG_RAMP_MARGIN, OVERHANG_RAMP_PAD), step.last);
                        nearest = std::min(nearest, at > 0. ? at - lead : -at - OVERHANG_RAMP_PAD);
                    }
                reach = std::max(reach, nearest);
            }
            for (const Step &step : steps)
                for (double turn : turns) {
                    const double from = step.side * (pos - step.at - turn), to = step.side * (pos + m.length() - step.at - turn);
                    // A last rise of less than 10 mm/s may be outside.
                    const double target = std::max(step.slow, m.speed - 10.);
                    if (std::max(from, to) > 1e-6)
                        spare = std::min(spare, std::max(std::min(from, to), 0.) -
                                                    std::min((target * target - step.slow * step.slow) / (2. * ramp), step.first));
                }
            if (m.acc == ramp) {
                ++n.in_zone;
                longest = std::max(longest, reach);
                // Moving to a point adds up to a quarter line width, and a gap can be closed.
                if (reach > 0.11 + 0.5 * OVERHANG_RAMP_MIN_GAP)
                    ++too_long;
            } else if (m.acc > ramp) { // an overhang wall's own can be lower
                ++n.outside;
                n.slowed_outside += slowed(m);
                if (is_outer(m) && m.acc != normal)
                    ++other;
                if (spare < -0.005) // the coordinates have three decimals
                    ++too_short;
            }
            pos += m.length();
        }
    }
    INFO("walls " << n.walls << ", with a zone " << n.with_zone << ", steps " << n.steps << ", farthest beyond a lead " << longest);
    CHECK(step_wrong == 0);
    CHECK(too_long == 0);
    CHECK(too_short == 0);
    CHECK(first_layer == 0);
    CHECK(other == 0);
    return n;
}

// Without the lines that name the setting or the time of the slice.
std::string without_key(const std::string &gcode)
{
    std::istringstream in(gcode);
    std::string        line, out;
    while (std::getline(in, line))
        if (line.find("overhang_ramp_acceleration") == std::string::npos && line.find("generated by") == std::string::npos)
            out += line + "\n";
    return out;
}

} // namespace

TEST_CASE("Acceleration near overhangs changes the acceleration of outer walls and nothing else", "[OverhangRamp]")
{
    struct Case
    {
        const char *name;
        Items       items;
    };
    const std::vector<Case> cases{
        { "Arachne", { { "wall_generator", "arachne" } } },
        { "Classic", { { "wall_generator", "classic" } } },
        { "Klipper", { { "wall_generator", "arachne" }, { "gcode_flavor", "klipper" } } },
        { "Marlin legacy", { { "wall_generator", "arachne" }, { "gcode_flavor", "marlin" } } },
        { "scarf seam", { { "wall_generator", "arachne" }, { "seam_slope_type", "all" }, { "seam_slope_conditional", "0" } } },
        { "overhang slowdown off", { { "wall_generator", "arachne" }, { "enable_overhang_speed", "0" } } },
    };
    for (const Case &c : cases)
        DYNAMIC_SECTION(c.name) {
            const std::vector<Move> off = read_moves(slice_plate(c.items));
            const std::vector<Move> on  = read_moves(slice_plate(with(c.items, "2000")));
            check_same_print(off, on);
            const ZoneCount n = check_zones(on, RAMP_ACC, WALL_ACC, std::string(c.name) == "scarf seam");
            CHECK(n.with_zone >= 5);
            CHECK(n.steps >= 10);
            CHECK(n.in_zone > 40);
            CHECK(n.outside > 20);
            // Off, the walls keep the full acceleration right up to the step.
            size_t off_wrong = 0;
            for (const std::vector<Move> &wall : outer_walls(off))
                for (const Move &m : wall)
                    off_wrong += m.layer > 0 && is_outer(m) && m.acc != WALL_ACC;
            CHECK(off_wrong == 0);
        }
}

TEST_CASE("Acceleration near overhangs leaves out the middle of a long overhang and what is behind a corner", "[OverhangRamp]")
{
    // A gate: two posts and a beam on them, 70 mm long. The beam's first layer hangs over for 30 mm, far from its corners.
    TriangleMesh gate = make_cube(20., 6., 4.), post = make_cube(20., 6., 4.), beam = make_cube(70., 6., 4.);
    post.translate(50.f, 0.f, 0.f);
    beam.translate(0.f, 0.f, 3.99f);
    gate.merge(post);
    gate.merge(beam);
    const std::vector<Move> off = read_moves(Test::slice({ gate }, plate_config({})));
    const std::vector<Move> on  = read_moves(Test::slice({ gate }, plate_config(with({}, "2000"))));
    check_same_print(off, on);
    const ZoneCount n = check_zones(on, RAMP_ACC, WALL_ACC);
    CHECK(n.with_zone >= 1);
    CHECK(n.slowed_outside >= 2);
    double slowed = 0., gentle = 0.;
    for (const std::vector<Move> &wall : outer_walls(on))
        for (const Move &m : wall)
            if (m.layer > 0 && m.speed <= 190.) {
                slowed += m.length();
                gentle += m.acc == RAMP_ACC ? m.length() : 0.;
            }
    INFO(gentle << " mm of " << slowed << " mm");
    CHECK(slowed > 50.);
    CHECK(gentle > 2.);
    CHECK(gentle < 0.3 * slowed);

    // A narrow block that leans over: one side is slow from corner to corner, and the sides next to it are shorter than the
    // 10 mm the speed change needs. It ends at their other corners, taken at 9 mm/s.
    indexed_triangle_set its;
    its.vertices = { { 0, 0, 0 }, { 40, 0, 0 }, { 40, 8, 0 }, { 0, 8, 0 }, { 0, -8, 8 }, { 40, -8, 8 }, { 40, 0, 8 }, { 0, 0, 8 } };
    its.indices  = { { 0, 2, 1 }, { 0, 3, 2 }, { 4, 5, 6 }, { 4, 6, 7 }, { 0, 1, 5 }, { 0, 5, 4 }, { 1, 2, 6 }, { 1, 6, 5 },
                     { 2, 3, 7 }, { 2, 7, 6 }, { 3, 0, 4 }, { 3, 4, 7 } };
    const std::vector<Move> lean = read_moves(Test::slice({ TriangleMesh(its) }, plate_config(with({}, "2000"))));
    const ZoneCount         l    = check_zones(lean, RAMP_ACC, WALL_ACC);
    CHECK(l.steps > 20);
    CHECK(l.cut_leads > 20);
}

// Orca #18599: a move takes the fan of the overhang it starts at. The edge of a zone may fall inside the last move with the
// overhang fan on, and what is left of that move must keep the fan, whichever way the wall is printed.
TEST_CASE("Acceleration near overhangs leaves the overhang fan as it is in both wall directions", "[OverhangRamp][OverhangRampFan][Orca18599]")
{
    // A block 60 mm wide whose front face is set back by half the wall's width from x = 15 to 45 mm, up to z = 1 mm. The
    // front wall of the layer above overhangs there. 30 mm are long enough for a zone of its own at each end of the
    // overhang, and every zone reaches OVERHANG_RAMP_PAD into it.
    TriangleMesh block = make_cube(60., 7.8, 1.);
    block.translate(0.f, 0.2f, 0.f);
    block.merge(make_cube(15., 1., 1.));
    TriangleMesh right = make_cube(15., 1., 1.);
    right.translate(45.f, 0.f, 0.f);
    block.merge(right);
    TriangleMesh top = make_cube(60., 8., 1.);
    top.translate(0.f, 0.f, 1.f);
    block.merge(top);

    constexpr int FAN = 51, OVERHANG_FAN = 255; // 20 % and 100 %
    const auto front_wall = [&block](const std::string &direction, const std::string &ramp) {
        const Items items{
            { "wall_direction", direction },
            { "wall_generator", "classic" },
            { "wall_loops", "1" },
            { "outer_wall_line_width", "0.4" },
            { "top_shell_layers", "0" },
            { "bottom_shell_layers", "0" },
            { "sparse_infill_density", "0%" },
            { "seam_position", "back" },
            { "close_fan_the_first_x_layers", "0" },
            { "full_fan_speed_layer", "0" },
            { "reduce_fan_stop_start_freq", "1" },
            { "enable_overhang_bridge_fan", "1" },
            { "overhang_fan_speed", "100" },
            { "overhang_fan_threshold", "25%" },
        };
        std::vector<Move> wall;
        for (const Move &m : read_moves(Test::slice({ block }, plate_config(with(items, ramp)))))
            if (m.extrudes() && is_outer(m) && std::abs(m.z1 - 1.2) < 0.01)
                wall.push_back(m);
        double front = 1e9;
        for (const Move &m : wall)
            front = std::min(front, m.y1);
        wall.erase(std::remove_if(wall.begin(), wall.end(), [front](const Move &m) { return std::max(m.y0, m.y1) > front + 0.01; }), wall.end());
        return wall;
    };
    // Where along the wall the overhang fan is on, from the left end of the line, each way round.
    const auto cooled = [&](const std::vector<Move> &wall) {
        double left = 1e9, from = 1e9, to = -1e9, length = 0.;
        for (const Move &m : wall)
            left = std::min({ left, m.x0, m.x1 });
        for (const Move &m : wall)
            if (m.fan == OVERHANG_FAN) {
                from = std::min({ from, m.x0 - left, m.x1 - left });
                to   = std::max({ to, m.x0 - left, m.x1 - left });
                length += m.length();
            }
        return std::array<double, 3>{ from, to, length };
    };

    std::vector<std::array<double, 3>> spans;
    for (const std::string direction : { "ccw", "cw" }) {
        INFO(direction);
        const std::vector<Move> off = front_wall(direction, "0");
        const std::vector<Move> on  = front_wall(direction, "2000");
        REQUIRE(off.size() >= 3);
        CHECK((off.front().x1 > off.front().x0) == (direction == "ccw"));

        // Every piece has the fan of the move it was cut from.
        size_t j = 0, wrong_fan = 0, last_cooled_cut = 0;
        for (size_t i = 0; i < off.size(); ++i) {
            const Move &a      = off[i];
            size_t      pieces = 0;
            for (bool there = false; !there; ++j, ++pieces) {
                REQUIRE(j < on.size());
                wrong_fan += on[j].fan != a.fan;
                there = std::abs(on[j].x1 - a.x1) < 1e-3;
            }
            if (i + 1 < off.size() && a.fan == OVERHANG_FAN && off[i + 1].fan == FAN && pieces > 1)
                ++last_cooled_cut;
        }
        CHECK(j == on.size());
        CHECK(wrong_fan == 0);
        // Else this test shows nothing: the last move with the overhang fan is the one that could lose it.
        REQUIRE(last_cooled_cut == 1);

        spans.push_back(cooled(off));
        spans.push_back(cooled(on));
    }
    // The line starts half its width inside the block. The fan is on all along the overhang and may run on for one move.
    for (const std::array<double, 3> &span : spans) {
        INFO("fan on from " << span[0] << " to " << span[1] << " mm, " << span[2] << " mm in all");
        CHECK(span[0] < 15.);
        CHECK(span[0] > 12.);
        CHECK(span[1] > 44.6);
        CHECK(span[1] < 47.6);
        CHECK_THAT(span[2], WithinAbs(span[1] - span[0], 0.01));
        for (size_t i = 0; i < span.size(); ++i)
            CHECK_THAT(span[i], WithinAbs(spans.front()[i], 0.01));
    }
}

TEST_CASE("Acceleration near overhangs has a lowest value", "[OverhangRamp]")
{
    // 30 for 30 % would be a crawl.
    const std::string lowest = without_key(slice_plate({ { "overhang_ramp_acceleration", "500" } }));
    CHECK(without_key(slice_plate({ { "overhang_ramp_acceleration", "30" } })) == lowest);
    CHECK(without_key(slice_plate({ { "overhang_ramp_acceleration", "0.01%" } })) == lowest);
    CHECK(without_key(slice_plate({ { "overhang_ramp_acceleration", "600" } })) != lowest);
    CHECK(check_zones(read_moves(lowest), 500, WALL_ACC).with_zone > 10);
}

TEST_CASE("Acceleration near overhangs on an open wall", "[OverhangRamp]")
{
    // A wall one line thick, 20 mm long and from half way up 60 mm: the first long line hangs over at both ends.
    TriangleMesh low = make_cube(20., 0.45, 4.), high = make_cube(60., 0.45, 4.);
    low.translate(20.f, 0.f, 0.f);
    high.translate(0.f, 0.f, 3.99f);
    low.merge(high);
    const std::string generator = GENERATE(as<std::string>{}, "arachne", "classic");
    INFO(generator);
    const Items items{ { "wall_generator", generator }, { "detect_thin_wall", "1" }, { "detect_overhang_wall", "1" } };
    const std::vector<Move> off = read_moves(Test::slice({ low }, plate_config(items)));
    const std::vector<Move> on  = read_moves(Test::slice({ low }, plate_config(with(items, "2000"))));
    REQUIRE(off.size() > 30);
    REQUIRE(on.size() >= off.size());
    const ZoneCount n = check_zones(on, RAMP_ACC, WALL_ACC);
    CHECK(n.walls > 10);
    CHECK(n.with_zone >= 1);
}

TEST_CASE("Acceleration near overhangs as a percentage is of the outer wall acceleration", "[OverhangRamp]")
{
    const std::vector<Move> on = read_moves(slice_plate({ { "overhang_ramp_acceleration", "30%" } }));
    CHECK(check_zones(on, 2100, WALL_ACC).with_zone > 10);
}

TEST_CASE("Acceleration near overhangs does nothing where it does not apply", "[OverhangRamp]")
{
    struct Case
    {
        const char *name;
        Items       items;
        const char *ramp;
    };
    const std::vector<Case> cases{
        { "0 is off", {}, "0" },
        { "acceleration control off", { { "default_acceleration", "0" } }, "2000" },
        { "spiral vase", { { "spiral_mode", "1" }, { "wall_loops", "1" }, { "top_shell_layers", "0" }, { "sparse_infill_density", "0%" } }, "2000" },
        { "not lower than the wall's own", {}, "7000" },
        { "a wall gentler than the lowest value", { { "outer_wall_acceleration", "400" } }, "300" },
    };
    for (const Case &c : cases)
        DYNAMIC_SECTION(c.name) {
            const std::string off = without_key(slice_plate(c.items));
            REQUIRE(off.size() > 100000);
            CHECK(without_key(slice_plate(with(c.items, c.ramp))) == off);
        }
}

TEST_CASE("Acceleration near overhangs is set per object", "[OverhangRamp]")
{
    Print              print;
    Model              model;
    DynamicPrintConfig config = plate_config({});
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->add_volume(counterbore_plate());
        object->add_instance()->set_offset(Vec3d(100., 60. + 40. * i, 0.));
        if (i == 1)
            object->config.set_key_value("overhang_ramp_acceleration", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 2000., false } });
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    size_t in_zone[2] = { 0, 0 };
    for (const std::vector<Move> &wall : outer_walls(read_moves(Test::gcode(print))))
        for (const Move &m : wall)
            if (m.acc == RAMP_ACC)
                ++in_zone[m.y0 > 80. ? 1 : 0];
    CHECK(in_zone[0] == 0);
    CHECK(in_zone[1] > 100);
}

TEST_CASE("Acceleration near overhangs and the height slowdown: the lower acceleration wins", "[OverhangRamp]")
{
    // From 20 mm up no more than 1000 mm/s2; the hole in the middle is above that, the other one below.
    const Items items{ { "enable_height_slowdown", "1" }, { "slowdown_start_height", "20" }, { "slowdown_end_height", "20.1" },
                       { "slowdown_start_speed", "500" }, { "slowdown_end_speed", "500" }, { "slowdown_start_acc", "1000" }, { "slowdown_end_acc", "1000" } };
    const std::vector<Move> on = read_moves(slice_plate(with(items, "2000")));
    size_t low = 0, high = 0, high_wrong = 0;
    for (const std::vector<Move> &wall : outer_walls(on))
        for (const Move &m : wall)
            if (m.z1 < 19.9)
                low += m.acc == RAMP_ACC;
            else if (m.z1 > 20.3) {
                ++high;
                high_wrong += m.acc != 1000;
            }
    CHECK(low > 100);
    CHECK(high > 100);
    CHECK(high_wrong == 0);
}

TEST_CASE("Acceleration near overhangs is in the time estimate", "[OverhangRamp]")
{
    double time[3];
    int    i = 0;
    for (const char *ramp : { "0", "2000", "1000" }) {
        Print                print;
        Model                model;
        GCodeProcessorResult result;
        Test::init_print({ counterbore_plate() }, print, model, plate_config({ { "overhang_ramp_acceleration", ramp } }));
        Test::gcode(print, result);
        time[i++] = result.print_statistics.modes.front().time;
    }
    INFO(time[0] << " s, " << time[1] << " s, " << time[2] << " s");
    CHECK(time[1] > time[0] + 1.);
    CHECK(time[2] > time[1] + 1.);
    CHECK(time[2] < time[0] * 1.2);
}

TEST_CASE("Acceleration near overhangs keeps arcs on walls without a zone", "[OverhangRamp]")
{
    // A cylinder on a narrower one: arcs all the way up, but for the slowed walls where it gets wider.
    TriangleMesh low = make_cylinder(10., 4.), high = make_cylinder(10.25, 4.);
    high.translate(0.f, 0.f, 3.99f);
    low.merge(high);
    const auto arcs = [&low](const char *ramp) {
        const std::string gcode = Test::slice({ low }, plate_config({ { "enable_arc_fitting", "1" }, { "overhang_ramp_acceleration", ramp } }));
        size_t            n     = 0;
        for (const char *arc : { "\nG2 ", "\nG3 " })
            for (size_t pos = gcode.find(arc); pos != std::string::npos; pos = gcode.find(arc, pos + 1))
                ++n;
        return n;
    };
    const size_t off = arcs("0");
    REQUIRE(off > 50);
    CHECK(arcs("2000") > off * 8 / 10);
}

TEST_CASE("Adaptive pressure advance is evaluated for the acceleration near overhangs", "[OverhangRamp][AdaptivePA]")
{
    const std::string overhangs = GENERATE(as<std::string>{}, "0", "1");
    INFO("adaptive_pressure_advance_overhangs " << overhangs);
    // The PA depends on the acceleration only.
    const Items items{ { "enable_pressure_advance", "1" }, { "adaptive_pressure_advance", "1" }, { "pressure_advance", "0.1" },
                       { "adaptive_pressure_advance_overhangs", overhangs }, { "gcode_comments", "1" } };
    DynamicPrintConfig config = plate_config(with(items, "2000"));
    config.option<ConfigOptionStrings>("adaptive_pressure_advance_model")->values = {
        "0.060,0.1,1000\n0.060,5,1000\n0.060,50,1000\n0.020,0.1,10000\n0.020,5,10000\n0.020,50,10000" };
    std::istringstream in(Test::slice({ counterbore_plate() }, config));
    const std::regex   tag(R"(^; PA_CHANGE:T0 .* ACCEL:(\d+) )");
    std::string        line, role;
    std::smatch        m;
    int                acc = 0, tagged = 0;
    size_t             wrong = 0, ramp_tags = 0, normal_tags = 0, checked = 0;
    std::string        first;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.rfind("M204 P", 0) == 0)
            acc = std::atoi(line.c_str() + 6);
        else if (std::regex_search(line, m, tag)) {
            tagged = std::atoi(m[1].str().c_str());
            if (role == "Outer wall")
                ++(tagged == RAMP_ACC ? ramp_tags : normal_tags);
        } else if (line.rfind("G1 X", 0) == 0 && line.find(" E") != std::string::npos && line.find(" E-") == std::string::npos &&
                   (role == "Outer wall" || role == "Overhang wall")) {
            ++checked;
            if (tagged != acc && wrong++ == 0)
                first = "tag " + std::to_string(tagged) + " at " + std::to_string(acc) + ": " + line;
        }
    }
    INFO(first);
    CHECK(checked > 1000);
    CHECK(wrong == 0);
    CHECK(ramp_tags > 20);
    CHECK(normal_tags > 20);
}

TEST_CASE("Skipping an object on a Bambu printer leaves the acceleration near overhangs right", "[OverhangRamp]")
{
    // Three plates; a Bambu printer that skips one drops its blocks (M624 ... M625) whole, M204 lines included.
    Print              print;
    Model              model;
    DynamicPrintConfig config = plate_config({ { "gcode_flavor", "marlin" }, { "gcode_label_objects", "1" }, { "exclude_object", "1" },
                                               { "overhang_ramp_acceleration", "2000" }, { "printable_area", "0x0,200x0,200x200,0x200" } });
    for (int i = 0; i < 3; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "plate_" + std::to_string(i + 1);
        object->add_volume(counterbore_plate());
        object->add_instance()->set_offset(Vec3d(100., 40. + 40. * i, 0.));
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = true;
    print.apply(model, config);
    print.is_BBL_printer() = true;
    print.validate();
    print.set_status_silent();
    const std::string gcode    = Test::gcode(print);
    const auto        plate_of = [](const Move &m) { return m.y1 < 60. ? 0 : m.y1 < 100. ? 1 : 2; };
    // The outer walls of the plates that are left.
    const auto walls = [&gcode, &plate_of](int skipped) {
        std::istringstream in(gcode);
        std::string        line, left, block;
        bool               in_block = false;
        while (std::getline(in, line)) {
            in_block |= line.rfind("M624", 0) == 0;
            (in_block ? block : left) += line + "\n";
            if (in_block && line.rfind("M625", 0) == 0) {
                bool keep = true;
                for (const Move &m : read_moves(block))
                    keep &= !m.extrudes() || plate_of(m) != skipped;
                // The comments stay: a line type may be named in the block that is dropped.
                std::istringstream lines(block);
                while (std::getline(lines, line))
                    if (keep || line.rfind(";", 0) == 0)
                        left += line + "\n";
                block.clear();
                in_block = false;
            }
        }
        std::vector<Move> out;
        for (const std::vector<Move> &wall : outer_walls(read_moves(left)))
            for (const Move &m : wall)
                if (plate_of(m) != skipped)
                    out.push_back(m);
        return out;
    };
    const std::vector<Move> full = walls(-1);
    REQUIRE(full.size() > 1000);
    REQUIRE(gcode.find("\nM625") != std::string::npos);
    CHECK(std::count_if(full.begin(), full.end(), [](const Move &m) { return m.acc == RAMP_ACC; }) > 300);
    for (int skipped = 0; skipped < 3; ++skipped) {
        INFO("skipping plate " << skipped + 1);
        const std::vector<Move> left = walls(skipped);
        std::vector<Move>       expected;
        for (const Move &m : full)
            if (plate_of(m) != skipped)
                expected.push_back(m);
        REQUIRE(left.size() == expected.size());
        size_t wrong = 0;
        for (size_t i = 0; i < left.size(); ++i)
            wrong += left[i].acc != expected[i].acc || std::abs(left[i].x1 - expected[i].x1) > 1e-3;
        CHECK(wrong == 0);
    }
}

// Object filament overrides (obj_filament_max_volumetric_speed, obj_pressure_advance) on one of two plates.
namespace {

std::string slice_two_plates(const Items &items, const Items &second_object, const std::string &pa_model = {})
{
    Print              print;
    Model              model;
    DynamicPrintConfig config = plate_config(items);
    if (!pa_model.empty())
        config.option<ConfigOptionStrings>("adaptive_pressure_advance_model")->values = { pa_model };
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "plate_" + std::to_string(i + 1);
        object->add_volume(counterbore_plate());
        object->add_instance()->set_offset(Vec3d(100., 60. + 40. * i, 0.));
        if (i == 1) {
            DynamicPrintConfig own;
            for (const ConfigBase::SetDeserializeItem &item : second_object)
                own.set_deserialize_strict({ item });
            object->config.apply(own);
        }
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

std::vector<Move> extrusions_of(const std::vector<Move> &moves, bool second)
{
    std::vector<Move> out;
    for (const Move &m : moves)
        if (m.extrudes() && is_wall(m) && (m.y1 > 80.) == second)
            out.push_back(m);
    return out;
}

} // namespace

TEST_CASE("Acceleration near overhangs follows an object's own flow cap", "[OverhangRamp][ObjectFilamentOverrides]")
{
    // 5 mm3/s is about 60 mm/s on these walls: the step down to an overhang, and with it the zone, is much shorter than at
    // 200 mm/s. The capped plate must get the zones it gets when the filament has that cap.
    const std::string       cap      = "5";
    const std::vector<Move> off      = read_moves(slice_two_plates({}, { { "obj_filament_max_volumetric_speed", cap } }));
    const std::vector<Move> on       = read_moves(slice_two_plates(with({}, "2000"), { { "obj_filament_max_volumetric_speed", cap } }));
    const std::vector<Move> plain    = read_moves(slice_two_plates(with({}, "2000"), {}));
    const std::vector<Move> filament = read_moves(slice_two_plates(with({ { "filament_max_volumetric_speed", cap } }, "2000"), {}));
    check_same_print(off, on);

    const auto compare = [](const std::vector<Move> &a, const std::vector<Move> &b) {
        REQUIRE(a.size() > 1000);
        REQUIRE(a.size() == b.size());
        size_t wrong = 0;
        for (size_t i = 0; i < a.size(); ++i)
            wrong += a[i].acc != b[i].acc || std::abs(a[i].speed - b[i].speed) > 0.1 || std::abs(a[i].length() - b[i].length()) > 2e-3;
        CHECK(wrong == 0);
        return std::count_if(a.begin(), a.end(), [](const Move &m) { return m.acc == RAMP_ACC; });
    };
    {
        INFO("the capped plate, as with the filament's cap");
        CHECK(compare(extrusions_of(on, true), extrusions_of(filament, true)) > 20);
    }
    {
        INFO("the other plate, as without the override");
        CHECK(compare(extrusions_of(on, false), extrusions_of(plain, false)) > 100);
    }
    // The cap changes the zones, so the comparison can tell the two apart.
    const auto zone_length = [](const std::vector<Move> &moves) {
        double out = 0.;
        for (const Move &m : moves)
            if (m.acc == RAMP_ACC)
                out += m.length();
        return out;
    };
    CHECK(zone_length(extrusions_of(on, true)) < 0.7 * zone_length(extrusions_of(plain, true)));
}

TEST_CASE("Acceleration near overhangs keeps an object's own pressure advance", "[OverhangRamp][AdaptivePA][ObjectFilamentOverrides]")
{
    // The filament's pressure advance follows the acceleration; the second plate has its own fixed one,
    // above every value the filament's table gives.
    const std::string gcode = slice_two_plates(with({ { "enable_pressure_advance", "1" }, { "adaptive_pressure_advance", "1" },
                                                      { "pressure_advance", "0.1" }, { "adaptive_pressure_advance_overhangs", "1" },
                                                      { "gcode_comments", "1" } }, "2000"),
                                               { { "obj_pressure_advance", "0.111" } },
                                               "0.060,0.1,1000\n0.060,5,1000\n0.060,50,1000\n0.020,0.1,10000\n0.020,5,10000\n0.020,50,10000");
    std::istringstream in(gcode);
    std::string        line;
    double             y = 0., pa = -1.;
    size_t             own = 0, own_wrong = 0;
    std::set<double>   first_plate;
    std::string        first;
    while (std::getline(in, line)) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0)
            break;
        if (const size_t pos = line.find(" K"); line.rfind("M900 ", 0) == 0 && pos != std::string::npos)
            pa = std::atof(line.c_str() + pos + 2);
        else if (line.rfind("G1 ", 0) == 0) {
            const std::string code = line.substr(0, line.find(';'));
            if (const size_t pos = code.find(" Y"); pos != std::string::npos)
                y = std::atof(code.c_str() + pos + 2);
            const size_t e = code.find(" E");
            if (e == std::string::npos || code[e + 2] == '-' || code.find(" X") == std::string::npos)
                continue;
            if (y > 80.) {
                ++own;
                if (std::abs(pa - 0.111) > 1e-6 && own_wrong++ == 0)
                    first = "PA " + std::to_string(pa) + " at " + line;
            } else
                first_plate.insert(pa);
        }
    }
    INFO(first);
    CHECK(own > 1000);
    CHECK(own_wrong == 0);
    // The other plate keeps the filament's: more than one value, never the object's.
    CHECK(first_plate.size() > 1);
    CHECK(first_plate.count(0.111) == 0);
}
