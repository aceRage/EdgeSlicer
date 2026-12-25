#include <catch2/catch.hpp>

#include "libslic3r/ExtruderAreas.hpp"
#include "libslic3r/GCode/ExtruderReachCheck.hpp"

#include <cmath>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// The finished G-code against what each nozzle reaches: which moves count and what is reported. The whole path, from a
// plate to the refused export, is in tests/fff_print/test_extruder_reach_gcode.cpp.

namespace {

using Move = GCodeProcessorResult::MoveVertex;

// H2D: left nozzle X 0..325 up to 320 mm, right nozzle X 25..350 up to 325 mm.
ExtruderAreas h2d_areas()
{
    return compute_extruder_areas({ { 0, 0 }, { 350, 0 }, { 350, 320 }, { 0, 320 } },
                                  { { { 0, 0 }, { 325, 0 }, { 325, 320 }, { 0, 320 } }, { { 25, 0 }, { 350, 0 }, { 350, 320 }, { 25, 320 } } },
                                  { 320., 325. });
}

Move move(EMoveType type, ExtrusionRole role, int filament, double x, double y, double z = 0.2, unsigned layer = 0)
{
    Move m;
    m.type           = type;
    m.extrusion_role = role;
    m.extruder_id    = (unsigned char) filament;
    m.position       = Vec3f(float(x), float(y), float(z));
    m.layer_id       = layer;
    return m;
}
Move travel(int filament, double x, double y, double z = 0.2) { return move(EMoveType::Travel, erNone, filament, x, y, z); }
Move extrude(ExtrusionRole role, int filament, double x, double y, double z = 0.2) { return move(EMoveType::Extrude, role, filament, x, y, z); }

// Filament 1 on the left nozzle, filament 2 on the right one.
ReachCheckResult check(const std::vector<Move> &moves, const Vec2d &origin = Vec2d(0., 0.))
{
    return find_reach_misses(moves, h2d_areas(), origin, [](int filament, int) { return filament < 2 ? filament : -1; });
}

} // namespace

TEST_CASE("Reach check: a line outside its nozzle's area is reported with its part", "[ExtruderReachCheck]")
{
    const ReachCheckResult r = check({ travel(1, 30, 100), extrude(erSupportMaterial, 1, 40, 100), extrude(erSupportMaterial, 1, 6.31, 100),
                                       extrude(erSupportMaterialInterface, 1, 8, 110), extrude(erExternalPerimeter, 1, 100, 100) });
    CHECK(r.moves_checked == 4);
    REQUIRE(r.misses.size() == 2); // the wall starts where the interface line ended
    CHECK(r.misses[0].part == ReachPart::Support);
    CHECK(r.misses[0].filament == 1);
    CHECK(r.misses[0].extruder == 1);
    CHECK(r.misses[0].moves == 2);
    CHECK_THAT(r.misses[0].outside, WithinAbs(18.69, 0.001));
    CHECK_THAT(r.misses[0].furthest.x(), WithinAbs(6.31, 0.001));
    CHECK(r.misses[1].part == ReachPart::Walls);
    // The same lines with the nozzle that reaches them.
    CHECK(check({ travel(0, 30, 100), extrude(erSupportMaterial, 0, 40, 100), extrude(erSupportMaterial, 0, 6.31, 100) }).misses.empty());
}

TEST_CASE("Reach check: the start of a line counts too", "[ExtruderReachCheck]")
{
    const ReachCheckResult r = check({ travel(1, 10, 100), extrude(erBrim, 1, 40, 100) });
    REQUIRE(r.misses.size() == 1);
    CHECK(r.misses[0].part == ReachPart::Brim);
    CHECK_THAT(r.misses[0].outside, WithinAbs(15., 0.001));
}

TEST_CASE("Reach check: travels, custom G-code, flushes and the prime tower do not count", "[ExtruderReachCheck]")
{
    std::vector<Move> moves{ travel(1, 5, 5), travel(1, 5, 300) };
    // The start G-code's purge line.
    Move start          = extrude(erCustom, 1, 2, -0.5);
    start.prepare_stage = true;
    moves.push_back(start);
    // A custom line and a tower line.
    moves.push_back(extrude(erCustom, 1, 3, 100));
    moves.push_back(extrude(erWipeTower, 1, 4, 100));
    // A filament change's own line keeps the role of the wall printed before it.
    Move change        = extrude(erExternalPerimeter, 1, 5, 100);
    change.custom_gcode = true;
    moves.push_back(change);
    // Neither is where that G-code left the nozzle the start of the next line.
    moves.push_back(extrude(erExternalPerimeter, 1, 100, 100));
    // Points that are not moves.
    Move speed_point               = extrude(erExternalPerimeter, 1, 1, 100);
    speed_point.actual_speed_point = true;
    moves.push_back(speed_point);
    moves.push_back(move(EMoveType::Seam, erExternalPerimeter, 1, 1, 100));
    moves.push_back(extrude(erExternalPerimeter, 1, 110, 100));
    const ReachCheckResult r = check(moves);
    CHECK(r.moves_checked == 2);
    CHECK(r.misses.empty());
}

TEST_CASE("Reach check: the tolerance is the one of the checks before slicing", "[ExtruderReachCheck]")
{
    CHECK(check({ travel(1, 24.91, 100), extrude(erExternalPerimeter, 1, 24.91, 120) }).misses.empty());
    CHECK(check({ travel(1, 24.89, 100), extrude(erExternalPerimeter, 1, 24.89, 120) }).misses.size() == 1);
    CHECK(check({ travel(0, 325.09, 100), extrude(erExternalPerimeter, 0, 325.09, 120) }).misses.empty());
    CHECK(check({ travel(0, 325.11, 100), extrude(erExternalPerimeter, 0, 325.11, 120) }).misses.size() == 1);
}

TEST_CASE("Reach check: a nozzle's own height limit", "[ExtruderReachCheck]")
{
    CHECK(check({ travel(0, 100, 100, 320.), extrude(erExternalPerimeter, 0, 120, 100, 320.) }).misses.empty());
    const ReachCheckResult r = check({ travel(0, 100, 100, 320.2), extrude(erExternalPerimeter, 0, 120, 100, 320.2) });
    REQUIRE(r.misses.size() == 1);
    CHECK_THAT(r.misses[0].outside, WithinAbs(0.2, 0.001));
    CHECK(check({ travel(1, 100, 100, 320.2), extrude(erExternalPerimeter, 1, 120, 100, 320.2) }).misses.empty());
}

TEST_CASE("Reach check: moves lie in the plate grid, areas on the plate", "[ExtruderReachCheck]")
{
    const Vec2d origin(420., -384.);
    const auto  on_plate = [&origin](std::vector<Move> moves) {
        for (Move &m : moves)
            m.position += Vec3f(float(origin.x()), float(origin.y()), 0.f);
        return moves;
    };
    const std::vector<Move> good{ travel(1, 30, 100), extrude(erBrim, 1, 340, 100) };
    const std::vector<Move> bad{ travel(1, 30, 100), extrude(erBrim, 1, 20, 100) };
    CHECK(check(on_plate(good), origin).misses.empty());
    const ReachCheckResult r = check(on_plate(bad), origin);
    REQUIRE(r.misses.size() == 1);
    CHECK_THAT(r.misses[0].furthest.x(), WithinAbs(20., 0.001));
    CHECK_THAT(r.misses[0].outside, WithinAbs(5., 0.001));
}

TEST_CASE("Reach check: the nozzle of a filament can change with the layer", "[ExtruderReachCheck]")
{
    std::vector<Move> moves{ travel(0, 10, 100), extrude(erExternalPerimeter, 0, 10, 120), extrude(erExternalPerimeter, 0, 10, 140) };
    moves[2].layer_id        = 1;
    const ReachCheckResult r = find_reach_misses(moves, h2d_areas(), Vec2d(0., 0.), [](int, int layer) { return layer == 0 ? 0 : 1; });
    REQUIRE(r.misses.size() == 1);
    CHECK(r.misses[0].extruder == 1);
    CHECK(r.misses[0].moves == 1);
    // A filament no nozzle is known for is left alone.
    CHECK(find_reach_misses(moves, h2d_areas(), Vec2d(0., 0.), [](int, int) { return -1; }).moves_checked == 0);
}

TEST_CASE("Reach check: an area that is not a rectangle", "[ExtruderReachCheck]")
{
    // The right nozzle loses the corner at the origin: X + Y >= 100.
    const ExtruderAreas areas = compute_extruder_areas({ { 0, 0 }, { 300, 0 }, { 300, 300 }, { 0, 300 } },
                                                       { { { 0, 0 }, { 300, 0 }, { 300, 300 }, { 0, 300 } },
                                                         { { 100, 0 }, { 300, 0 }, { 300, 300 }, { 0, 300 }, { 0, 100 } } },
                                                       {});
    const auto right = [](int, int) { return 1; };
    CHECK(find_reach_misses({ travel(0, 60, 60), extrude(erBrim, 0, 0, 100) }, areas, Vec2d(0., 0.), right).misses.empty());
    const ReachCheckResult r = find_reach_misses({ travel(0, 60, 60), extrude(erBrim, 0, 40, 40) }, areas, Vec2d(0., 0.), right);
    REQUIRE(r.misses.size() == 1);
    CHECK_THAT(r.misses[0].outside, WithinAbs(std::sqrt(200.), 0.01));
}

TEST_CASE("Reach check: every printed role belongs to a part", "[ExtruderReachCheck]")
{
    for (int role = 0; role < int(erCount); ++role) {
        const bool skipped = role == int(erNone) || role == int(erWipeTower) || role == int(erCustom) || role == int(erMixed);
        INFO("role " << role);
        CHECK(reach_part_of(ExtrusionRole(role)).has_value() == !skipped);
    }
}

TEST_CASE("G-code processor marks the moves of a filament change's custom G-code", "[ExtruderReachCheck]")
{
    FullPrintConfig config;
    config.gcode_flavor.value = gcfMarlinFirmware;
    GCodeProcessor processor;
    processor.apply_config(config);
    processor.initialize("custom.gcode");
    processor.process_buffer("M83\nG1 X10 Y10 F6000\n;TYPE:Outer wall\nG1 X20 E1\n; custom gcode start\nG1 X30 E1\n; custom gcode end\n"
                             "G1 X40 E1\n; FLUSH_START\nG1 X50 E1\n; FLUSH_END\nG1 X60 E1\n");
    processor.finalize(false);
    std::vector<bool> flags;
    for (const Move &m : processor.get_result().moves)
        if (m.type == EMoveType::Extrude && !m.actual_speed_point)
            flags.push_back(m.custom_gcode);
    CHECK(flags == std::vector<bool>{ false, true, false, true, false });
}
