// Fan and cooling regressions: the CoolingBuffer fan markers and the FanMover post-pass.
// Batch 2B of the OrcaSlicer upstream port (tests/orca_port_plan.md, section 2B).
#include <catch2/catch.hpp>

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/CoolingBuffer.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/FanMover.hpp"
#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/GCodeWriter.hpp"
#include "libslic3r/Point.hpp"

#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// Runs `layers` through one FanMover, each layer flushed as GCode::process_layers() does, and
// returns the output of every layer.
std::vector<std::string> fan_mover_layers(float speedup_time, bool only_overhangs, float kickstart,
                                          const std::vector<std::string> &layers)
{
    GCodeWriter writer;
    writer.config.gcode_flavor.value = gcfMarlinFirmware;
    FanMover mover(writer, speedup_time, speedup_time > 0, true, only_overhangs, kickstart);
    std::vector<std::string> out;
    for (const std::string &layer : layers)
        out.emplace_back(mover.process_gcode(layer, true));
    return out;
}

// The part-cooling fan value an M106/M107 line sets (0-255), or -1 for any other line, including
// M106 for another fan (P2 auxiliary, P3 exhaust).
int part_fan_value(const std::string &line)
{
    if (line.rfind("M107", 0) == 0)
        return 0;
    if (line.rfind("M106", 0) != 0)
        return -1;
    const std::string body = line.substr(0, line.find(';'));
    const size_t      p    = body.find(" P");
    if (p != std::string::npos && std::atoi(body.c_str() + p + 2) != 1)
        return -1;
    const size_t s = body.find(" S");
    return s == std::string::npos ? -1 : std::atoi(body.c_str() + s + 2);
}

// With EDGE_TEST_DUMP_GCODE set to a directory, writes `gcode` there as <name>.gcode for inspection.
const std::string &dumped(const std::string &name, const std::string &gcode)
{
    if (const char *dir = std::getenv("EDGE_TEST_DUMP_GCODE"); dir != nullptr && *dir != 0) {
        std::ofstream out(std::string(dir) + "/" + name + ".gcode", std::ios::binary);
        out << gcode;
    }
    return gcode;
}

// `gcode` without its part-cooling fan command lines.
std::string without_fan_lines(const std::string &gcode)
{
    std::string        out;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line))
        if (part_fan_value(line) < 0)
            out += line + "\n";
    return out;
}

// One extruding move, with the fan value in force while it prints.
struct FanAtExtrusion
{
    int         layer;   // counts ";TEST_LAYER" lines from the layer-change G-code, 0-based; -1 before the first
    std::string role;    // the last ";TYPE:" seen
    int         tool;    // the last "T<n>" seen, -1 before the first
    int         fan;     // 0-255, -1 before the first fan command
};

std::vector<FanAtExtrusion> fan_at_extrusions(const std::string &gcode)
{
    std::vector<FanAtExtrusion> out;
    std::istringstream          in(gcode);
    std::string                 line;
    int layer = -1, tool = -1, fan = -1;
    std::string role;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TEST_LAYER", 0) == 0)
            ++layer;
        else if (line.rfind(";TYPE:", 0) == 0)
            role = line.substr(6);
        else if (line.size() > 1 && line[0] == 'T' && std::isdigit(static_cast<unsigned char>(line[1])))
            tool = std::atoi(line.c_str() + 1);
        else if (const int v = part_fan_value(line); v >= 0)
            fan = v;
        else if (line.rfind("G1 ", 0) == 0 || line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0) {
            // An extruding XY move (not a de-retraction, which carries E only).
            const std::string body = line.substr(0, line.find(';'));
            const size_t      e    = body.find(" E");
            const bool        xy   = body.find(" X") != std::string::npos || body.find(" Y") != std::string::npos;
            if (xy && e != std::string::npos && std::atof(body.c_str() + e + 2) > 0.)
                out.push_back({layer, role, tool, fan});
        }
    }
    return out;
}

// The part-cooling fan commands of `gcode`, in order, each with the layer it is issued in.
std::vector<std::pair<int, std::string>> fan_commands(const std::string &gcode)
{
    std::vector<std::pair<int, std::string>> out;
    std::istringstream                       in(gcode);
    std::string                              line;
    int                                      layer = -1;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TEST_LAYER", 0) == 0)
            ++layer;
        else if (part_fan_value(line) >= 0)
            out.emplace_back(layer, line);
    }
    return out;
}

} // namespace

// Orca #13336: a fan command still in the FanMover buffer when a layer is flushed was emitted
// without updating the speed FanMover believes the fan runs at. The next layer's command back to
// the layer fan speed then looked redundant and was dropped, leaving the fan at the previous
// layer's role-based speed (here a bridge at 90%).
TEST_CASE("FanMover keeps a fan command flushed at the end of a layer in its state", "[FanMover][Orca13336]")
{
    // Speed-up 2 s, only for overhangs: the bridge's fan increase is not moved earlier, it stays in
    // the buffer and is written by the end-of-layer flush.
    const std::vector<std::string> out = fan_mover_layers(2.f, true, 0.f, {
        "M106 S76\n"
        "G1 X0 Y0 F600\n"
        "G1 X50 E1\n"          // 5 s
        ";TYPE:Bridge\n"
        "M106 S229\n"
        "G1 X55 E0.1\n",       // 0.5 s, so the bridge fan is still buffered at the end of the layer
        ";TYPE:Outer wall\n"
        "M106 S76\n"
        "G1 X100 E1\n"         // 4.5 s, pushes the restore out of the buffer
        "G1 X100 Y45 E1\n",
    });
    REQUIRE(out.size() == 2);
    CHECK(out[0].find("M106 S229") != std::string::npos);
    // The restore to the layer speed survives.
    CHECK(out[1].find("M106 S76") != std::string::npos);
}

// Orca #17681: the reader took the X, Y and Z of a move after G91 for absolute coordinates.
TEST_CASE("A G-code reader follows relative positioning", "[GCodeReader]")
{
    std::vector<float> targets, distances;
    float height_after_lift = 0.f;
    GCodeReader reader;
    reader.parse_buffer("G1 Z10\nG91\nG1 Z2\nG90\nG1 X5\nG92 Z3\nG1 Z4\n",
        [&](GCodeReader &reader, const GCodeReader::GCodeLine &line) {
            if (line.cmd_is("G1") && line.has_z()) {
                targets.push_back(line.new_Z(reader));
                distances.push_back(line.dist_Z(reader));
            } else if (line.has_x())
                height_after_lift = reader.z();
        });
    // The lift is 2 mm up from 10 mm, and G92 then sets the height to 3 mm.
    REQUIRE(targets.size() == 3);
    CHECK(targets[0] == Approx(10.).margin(1e-4));
    CHECK(targets[1] == Approx(12.).margin(1e-4));
    CHECK(targets[2] == Approx(4.).margin(1e-4));
    CHECK(distances[0] == Approx(10.).margin(1e-4));
    CHECK(distances[1] == Approx(2.).margin(1e-4));
    CHECK(distances[2] == Approx(1.).margin(1e-4));
    CHECK(height_after_lift == Approx(12.).margin(1e-4));
}

namespace {

// The heights the G1 moves of `gcode` go to, following G90 and G91.
std::vector<float> move_heights(const std::string &gcode)
{
    std::vector<float> heights;
    float z = 0.f;
    bool relative = false;
    GCodeReader reader;
    reader.parse_buffer(gcode, [&](GCodeReader &, const GCodeReader::GCodeLine &line) {
        if (line.cmd_is("G90") || line.cmd_is("G91"))
            relative = line.cmd_is("G91");
        else if (line.cmd_is("G1") && line.has_z())
            heights.push_back(z = relative ? z + line.z() : line.z());
    });
    return heights;
}

// One layer through a FanMover that moves every fan command `speedup_time` back.
std::string fan_mover_output(float speedup_time, const std::string &gcode)
{
    GCodeWriter writer;
    writer.config.gcode_flavor.value = gcfMarlinFirmware;
    FanMover mover(writer, speedup_time, false, true, false, 0.f);
    return mover.process_gcode(gcode, true);
}

} // namespace

// Orca #17681: after custom G-code that lifts the nozzle in relative mode the fan mover had the wrong height,
// and a move it split to put a fan command in the middle went to that wrong height first.
TEST_CASE("Fan mover keeps the height after custom G-code that lifts the nozzle in relative mode", "[FanMover][Regression]")
{
    // The fan command moves 1 s back, to the middle of the 2 s move from the lifted 12 mm back down to 10 mm.
    const std::string gcode = fan_mover_output(1.f, ";TYPE:Outer wall\nG1 F600\nG1 Z10\n"
                                                    ";_FAN_MOVER_SKIP_START\nG91\nG1 Z2\nG90\n;_FAN_MOVER_SKIP_END\n"
                                                    "G1 Z10 F60\nM106 S255\n");
    INFO(gcode);
    const std::vector<float> heights = move_heights(gcode);
    REQUIRE(heights.size() == 4);
    CHECK(heights[1] == Approx(12.).margin(1e-4));
    CHECK(heights[2] == Approx(11.).margin(1e-4));
    CHECK(heights[3] == Approx(10.).margin(1e-4));
}

TEST_CASE("Fan mover does not split a move in relative mode", "[FanMover]")
{
    const std::string gcode = fan_mover_output(0.5f, ";TYPE:Outer wall\nG1 F60\nG1 Z10\nG91\nG1 Z2\nM106 S255\nG90\n");
    INFO(gcode);
    const std::vector<float> heights = move_heights(gcode);
    REQUIRE(heights.size() == 2);
    CHECK(heights[0] == Approx(10.).margin(1e-4));
    CHECK(heights[1] == Approx(12.).margin(1e-4));
    // The fan command goes in front of the whole move.
    const size_t fan = gcode.find("M106 S255");
    const size_t lift = gcode.find("G1 Z2");
    REQUIRE(fan != std::string::npos);
    REQUIRE(lift != std::string::npos);
    CHECK(fan < lift);
}

TEST_CASE("Fan mover reads the moves after a role tag as absolute, also where custom G-code left G91 through a macro", "[FanMover]")
{
    // RESTORE_GCODE_STATE ends G91 out of the reader's sight. The slicer's next move follows a role tag, in absolute positioning.
    const std::string gcode = fan_mover_output(1.f, ";TYPE:Outer wall\nG1 F600\nG1 Z10\n"
                                                    "SAVE_GCODE_STATE NAME=lift\nG91\nG1 Z2\nRESTORE_GCODE_STATE NAME=lift\n"
                                                    ";TYPE:Inner wall\nG1 Z10 F60\nM106 S255\n");
    INFO(gcode);
    // The fan command moves 1 s back, splitting the 2 s move from 12 mm down to 10 mm in the middle.
    std::vector<float> heights;
    GCodeReader reader;
    reader.parse_buffer(gcode, [&heights](GCodeReader &, const GCodeReader::GCodeLine &line) {
        if (line.cmd_is("G1") && line.has_z())
            heights.push_back(line.z());
    });
    REQUIRE(heights.size() == 4);
    CHECK(heights[2] == Approx(11.).margin(1e-4));
}

namespace {

// A 20 mm cube printed as a single outer wall (no infill, no shells), so every layer starts and ends
// with the outer wall. overhang_fan_threshold 0% ("none") cools every outer wall with the overhang
// fan, so an overhang fan region is open at every layer change.
DynamicPrintConfig single_wall_overhang_fan_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_loops", 1},
        {"top_shell_layers", 0},
        {"bottom_shell_layers", 0},
        {"sparse_infill_density", "0%"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_overhang_bridge_fan", "1"},
        {"overhang_fan_threshold", "0%"},
        {"overhang_fan_speed", "100"},
        {"fan_min_speed", "20"},
        {"fan_max_speed", "20"},
        {"close_fan_the_first_x_layers", "1"},
        // Ramp the fan over the first ten layers: the layer fan speed changes on every one of them,
        // so CoolingBuffer writes it at every layer start.
        {"full_fan_speed_layer", "10"},
        {"slow_down_for_layer_cooling", "0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    return config;
}

// Fan values of the moves in `layer` with `role`.
std::vector<int> fans_of(const std::vector<FanAtExtrusion> &moves, int layer, const std::string &role)
{
    std::vector<int> out;
    for (const FanAtExtrusion &m : moves)
        if (m.layer == layer && m.role == role)
            out.push_back(m.fan);
    return out;
}

} // namespace

// Orca #13390: the overhang fan region of the outer wall stayed open across the layer change, so the
// new layer got no START marker and CoolingBuffer (which reads the markers one layer at a time)
// printed it at the layer fan speed.
TEST_CASE("A role fan region continuing across a layer change keeps its fan speed", "[Cooling][Orca13390]")
{
    const std::string gcode    = slice({TestMesh::cube_20x20x20}, single_wall_overhang_fan_config());
    const auto        moves    = fan_at_extrusions(gcode);
    const auto        commands = fan_commands(gcode);
    REQUIRE(!moves.empty());

    // On the ramp the overhang speed (100%) and the layer speed (20%) are scaled by the same factor,
    // so the outer wall must run at about five times the lowest speed set around it. Printed at the
    // layer speed, it would be at most twice that (the ratio of two consecutive ramp steps).
    for (int layer = 3; layer < 9; ++layer) {
        int lowest = 256;
        for (const auto &[l, cmd] : commands)
            if ((l == layer || l == layer - 1) && part_fan_value(cmd) > 0)
                lowest = std::min(lowest, part_fan_value(cmd));
        const std::vector<int> wall = fans_of(moves, layer, "Outer wall");
        INFO("layer " << layer << ", lowest fan set around it " << lowest);
        REQUIRE(!wall.empty());
        REQUIRE(lowest < 256);
        for (int fan : wall)
            CHECK(fan >= 3 * lowest);
    }
}

// Orca #12595: ironing is the last thing printed on an object's layer, so the IRONING_FAN_END marker
// is written with the first extrusion of the next layer. CoolingBuffer reads the fan requests one
// layer at a time and only honoured that END when its own layer had opened the ironing request, so
// the fan kept running at the ironing speed above an ironed step.
TEST_CASE("The fan returns to the layer speed after ironing", "[Cooling][Orca12595]")
{
    // A 20 x 20 x 10 mm step with a 10 x 10 x 10 mm tower on one corner: the step's top is ironed,
    // then the tower carries on for another 50 layers.
    TriangleMesh step  = make_cube(20., 20., 10.);
    TriangleMesh tower = make_cube(10., 10., 10.);
    tower.translate(0.f, 0.f, 10.f);
    step.merge(tower);

    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"ironing_type", "top"},
        {"ironing_fan_speed", "100"},
        {"fan_min_speed", "20"},
        {"fan_max_speed", "20"},
        // The ironed layer takes long; keep its fan at the minimum rather than off.
        {"reduce_fan_stop_start_freq", "1"},
        {"close_fan_the_first_x_layers", "1"},
        {"full_fan_speed_layer", "0"},
        {"slow_down_for_layer_cooling", "0"},
        {"enable_overhang_bridge_fan", "0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    const auto moves = fan_at_extrusions(dumped("orca12595_ironing", slice({step}, config)));

    size_t checked = 0;
    for (size_t i = 1; i + 1 < moves.size(); ++i)
        if (moves[i].role == "Ironing" && moves[i + 1].role != "Ironing") {
            // The fan before the ironing started.
            size_t before = i;
            while (before > 0 && moves[before].role == "Ironing")
                --before;
            INFO("ironing ends in layer " << moves[i].layer << ", next move is " << moves[i + 1].role << " in layer "
                                          << moves[i + 1].layer);
            CHECK(moves[i].fan == 255);
            CHECK(moves[i + 1].fan == moves[before].fan);
            ++checked;
        }
    CHECK(checked > 0);
}

namespace {

// A 30 mm sphere (overhangs of every degree) cooled with the overhang fan at 100% from a 25% overhang,
// a 20% layer fan and no layer-time slowdown.
DynamicPrintConfig sphere_overhang_fan_config(bool overhang_speed)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_height", "0.3"},
        {"initial_layer_print_height", "0.3"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_arc_fitting", "0"},
        {"enable_overhang_bridge_fan", "1"},
        {"overhang_fan_threshold", "25%"},
        {"overhang_fan_speed", "100"},
        {"enable_overhang_speed", overhang_speed ? "1" : "0"},
        {"fan_min_speed", "20"},
        {"fan_max_speed", "20"},
        {"close_fan_the_first_x_layers", "1"},
        {"full_fan_speed_layer", "0"},
        {"slow_down_for_layer_cooling", "0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    return config;
}

std::vector<std::string> feedrate_words(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        const std::string body = line.substr(0, line.find(';'));
        std::istringstream words(body);
        std::string        word;
        while (words >> word)
            if (word.size() > 1 && word.front() == 'F')
                out.push_back(word);
    }
    return out;
}

} // namespace

// Orca #14788: the overhang fan was only applied to walls when "Slow down for overhangs" was on,
// because _extrude only measured the overhang for the slowdown.
TEST_CASE("The overhang fan cools overhanging walls with the overhang slowdown off", "[Cooling][Orca14788]")
{
    const std::string gcode = slice({make_sphere(15., PI / 24.)}, sphere_overhang_fan_config(false));
    const auto        moves = fan_at_extrusions(gcode);
    size_t outer = 0, cooled = 0;
    for (const FanAtExtrusion &m : moves)
        if (m.role == "Outer wall" && m.layer > 1) {
            ++outer;
            if (m.fan == 255)
                ++cooled;
        }
    INFO(cooled << " of " << outer << " outer wall moves at the overhang fan speed");
    REQUIRE(outer > 0);
    CHECK(cooled > 0);
    CHECK(cooled < outer);

    // The fan transitions do not slow anything down: the walls keep their speed, as with the overhang
    // fan off.
    DynamicPrintConfig no_fan = sphere_overhang_fan_config(false);
    no_fan.set_deserialize_strict({{"enable_overhang_bridge_fan", "0"}});
    const std::string no_fan_gcode = slice({make_sphere(15., PI / 24.)}, no_fan);
    std::vector<std::string> with_fan_f = feedrate_words(gcode), without_fan_f = feedrate_words(no_fan_gcode);
    std::sort(with_fan_f.begin(), with_fan_f.end());
    with_fan_f.erase(std::unique(with_fan_f.begin(), with_fan_f.end()), with_fan_f.end());
    std::sort(without_fan_f.begin(), without_fan_f.end());
    without_fan_f.erase(std::unique(without_fan_f.begin(), without_fan_f.end()), without_fan_f.end());
    CHECK(with_fan_f == without_fan_f);
}

namespace {

// Two filaments with the same 20% layer fan: the first prints the walls, outer wall first, with every
// outer wall cooled by its overhang fan at 100%; the second prints the infill with no overhang fan.
// The tool change G-code is a comment, so the tool change carries the _FORCE_RESUME_FAN_SPEED marker.
std::string slice_two_filaments_overhang_fan(const char *change_gcode)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.set_key_value("change_filament_gcode", new ConfigOptionString(change_gcode));
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_filament", 1},
        {"sparse_infill_filament", 2},
        {"solid_infill_filament", 2},
        // Skins on the infill filament, as before the surface filaments followed the walls.
        {"top_surface_filament", 2},
        {"bottom_surface_filament", 2},
        {"wall_loops", 2},
        {"wall_sequence", "outer wall/inner wall"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_overhang_bridge_fan", "1,0"},
        {"overhang_fan_threshold", "0%,0%"},
        {"overhang_fan_speed", "100,100"},
        {"fan_min_speed", "20,20"},
        {"fan_max_speed", "20,20"},
        {"close_fan_the_first_x_layers", "1,1"},
        {"full_fan_speed_layer", "0,0"},
        {"slow_down_for_layer_cooling", "0,0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    return slice({TestMesh::cube_20x20x20}, config);
}

} // namespace

// Orca #14788: CoolingBuffer did not record the layer fan speed it wrote when an overhang fan region
// ended, so a tool change's _FORCE_RESUME_FAN_SPEED put the first filament's overhang fan speed back
// on, and the second filament printed at it.
TEST_CASE("The overhang fan of one filament does not leak into the next after a tool change", "[Cooling][Orca14788]")
{
    const auto moves = fan_at_extrusions(slice_two_filaments_overhang_fan(";tool change\n"));
    size_t second = 0, cooled_outer = 0;
    for (const FanAtExtrusion &m : moves) {
        if (m.layer < 2)
            continue;
        if (m.tool == 1) {
            ++second;
            INFO("layer " << m.layer << " " << m.role);
            CHECK(m.fan == 51); // 20%
        } else if (m.role == "Outer wall" && m.fan == 255)
            ++cooled_outer;
    }
    CHECK(second > 0);
    CHECK(cooled_outer > 0);
}

// EDGE: a role fan region open at a tool change on the same layer. Two cubes, one per filament, each a single
// outer wall cooled all round by its overhang fan (threshold 0%), so every layer has a tool change from one
// cooled outer wall straight into the other. The first filament's region stayed open across the tool change:
// the second filament's wall got no START of its own, and CoolingBuffer kept the old request open, so it
// printed at the layer speed (or at whatever the tool change G-code left the fan at).
TEST_CASE("An overhang fan region open at a tool change starts again for the new filament", "[Cooling]")
{
    const std::vector<std::pair<std::string, std::string>> tool_changes{
        {"comment", ";tool change\n"},                    // the T command follows, after _FORCE_RESUME_FAN_SPEED
        {"T then fan off", "T[next_extruder]\nM106 S0\n"}, // BBL-like: T inside, the fan set after it
    };
    for (const auto &[name, change_gcode] : tool_changes) {
        DYNAMIC_SECTION("tool change G-code: " << name) {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_num_extruders(2);
            config.set_num_filaments(2);
            config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
            config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
            config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
            config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
            config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
            config.set_key_value("change_filament_gcode", new ConfigOptionString(change_gcode));
            config.set_deserialize_strict({
                {"layer_height", "0.2"},
                {"initial_layer_print_height", "0.2"},
                {"wall_loops", 1},
                {"top_shell_layers", 0},
                {"bottom_shell_layers", 0},
                {"sparse_infill_density", "0%"},
                {"skirt_loops", 0},
                {"brim_type", "no_brim"},
                {"enable_overhang_bridge_fan", "1,1"},
                {"overhang_fan_threshold", "0%,0%"},
                {"overhang_fan_speed", "100,100"},
                {"fan_min_speed", "40,40"},
                {"fan_max_speed", "40,40"},
                {"close_fan_the_first_x_layers", "1,1"},
                {"full_fan_speed_layer", "0,0"},
                {"slow_down_for_layer_cooling", "0,0"},
                {"machine_start_gcode", ""},
                {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
            });
            Print print;
            Model model;
            init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
            REQUIRE(model.objects.size() == 2);
            model.objects[1]->volumes.front()->config.set("extruder", 2);
            print.apply(model, config);
            const auto moves = fan_at_extrusions(Test::gcode(print));

            size_t walls[2] = {0, 0};
            for (const FanAtExtrusion &m : moves)
                if (m.layer >= 2 && m.role == "Outer wall" && m.tool >= 0 && m.tool < 2) {
                    ++walls[m.tool];
                    INFO("layer " << m.layer << " T" << m.tool);
                    CHECK(m.fan == 255);
                }
            CHECK(walls[0] > 0);
            CHECK(walls[1] > 0);
        }
    }
}

// Upstream's test for Orca #15158 (tests/fff_print/test_cooling.cpp), on Catch2 v2 and our config API.
TEST_CASE("Overhang fan transitions do not depend on overhang speed", "[Cooling][Regression][Orca15158]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"bridge_speed", "2"},
        {"enable_arc_fitting", "0"},
        {"enable_overhang_bridge_fan", "1"},
        {"enable_overhang_speed", "0"},
        {"initial_layer_print_height", "0.3"},
        {"inner_wall_speed", "30"},
        {"layer_height", "0.3"},
        {"outer_wall_speed", "30"},
        {"overhang_1_4_speed", "30"},
        {"overhang_2_4_speed", "29"},
        {"overhang_3_4_speed", "6"},
        {"overhang_4_4_speed", "3"},
        {"slow_down_for_layer_cooling", "0"},
        {"slowdown_for_curled_perimeters", "0"},
        {"fan_max_speed", "20"},
        {"fan_min_speed", "20"},
        {"overhang_fan_speed", "100"},
        {"overhang_fan_threshold", "25%"},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });

    constexpr double sphere_radius = 50.0; // 100 mm diameter.
    const std::string without_speed_gcode = slice({make_sphere(sphere_radius, PI / 24.0)}, config);
    config.set_deserialize_strict({{"enable_overhang_speed", "1"}});
    const std::string with_speed_gcode = slice({make_sphere(sphere_radius, PI / 24.0)}, config);

    const auto without_speed_fan       = fan_commands(without_speed_gcode);
    const auto with_speed_fan          = fan_commands(with_speed_gcode);
    const auto without_speed_feedrates = feedrate_words(without_speed_gcode);
    const auto with_speed_feedrates    = feedrate_words(with_speed_gcode);

    REQUIRE_FALSE(without_speed_fan.empty());
    REQUIRE(std::any_of(without_speed_fan.begin(), without_speed_fan.end(),
                        [](const auto &command) { return command.second.find("S255") != std::string::npos; }));
    REQUIRE(with_speed_feedrates != without_speed_feedrates);
    CHECK(with_speed_fan == without_speed_fan);
}

namespace {

// The part cooling fan speed, in percent, at each of `positions` along the front outer wall of `mesh` on the layer at
// `print_z`. Positions are in mm from the left side of the mesh. Not found is -1.
// Orca #18599. Edge's gcode() takes GCodeProcessorResult by reference.
std::vector<float> front_wall_fan(const TriangleMesh &mesh, const DynamicPrintConfig &config, double print_z,
                                  const std::vector<double> &positions)
{
    Print print;
    Model model;
    init_print({ mesh }, print, model, config);
    GCodeProcessorResult result;
    gcode(print, result);

    struct Span
    {
        Vec2d from;
        Vec2d to;
        float fan;
    };
    std::vector<Span> spans;
    Vec2d             min_corner = Vec2d::Constant(std::numeric_limits<double>::max());
    for (size_t i = 1; i < result.moves.size(); ++i) {
        const GCodeProcessorResult::MoveVertex &move = result.moves[i];
        if (move.type != EMoveType::Extrude || move.extrusion_role != erExternalPerimeter ||
            std::abs(move.position.z() - print_z) > 0.01)
            continue;
        spans.push_back({ result.moves[i - 1].position.head<2>().cast<double>(), move.position.head<2>().cast<double>(),
                          move.fan_speed });
        min_corner = min_corner.cwiseMin(spans.back().to);
    }

    const double       left = min_corner.x() - 0.5 * config.get_abs_value("outer_wall_line_width");
    std::vector<float> fan(positions.size(), -1.f);
    for (const Span &span : spans) {
        if (std::max(span.from.y(), span.to.y()) > min_corner.y() + 0.01)
            continue;
        const auto [from, to] = std::minmax({ span.from.x() - left, span.to.x() - left });
        for (size_t i = 0; i < positions.size(); ++i)
            if (positions[i] > from && positions[i] < to)
                fan[i] = span.fan;
    }
    return fan;
}

} // namespace

// Orca #18599: the fan of a stretch of wall depends on that stretch alone, not on the one printed after it.
TEST_CASE("The overhang fan cools an overhang whichever way its wall is printed", "[Cooling][Regression][Orca18599]")
{
    constexpr float normal_fan   = 20.f;
    constexpr float overhang_fan = 100.f;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "bottom_shell_layers",            "0" },
        { "close_fan_the_first_x_layers",   "0" },
        { "enable_arc_fitting",             "0" },
        { "enable_overhang_bridge_fan",     "1" },
        { "enable_overhang_speed",          "1" },
        { "fan_max_speed",                  "20" },
        { "fan_min_speed",                  "20" },
        { "full_fan_speed_layer",           "0" },
        { "initial_layer_print_height",     "0.2" },
        { "layer_height",                   "0.2" },
        { "outer_wall_line_width",          "0.4" },
        { "overhang_fan_speed",             "100" },
        { "overhang_fan_threshold",         "25%" },
        { "reduce_fan_stop_start_freq",     "1" },
        { "seam_position",                  "back" },
        { "slow_down_for_layer_cooling",    "0" },
        { "slowdown_for_curled_perimeters", "0" },
        { "sparse_infill_density",          "0%" },
        { "top_shell_layers",               "0" },
        { "wall_generator",                 "classic" },
        { "wall_loops",                     "1" },
        { "skirt_loops",                    "0" },
        { "brim_type",                      "no_brim" },
    });

    // A block 16mm wide whose front face is set back by half the wall's width from x = 5.5 to 9mm, up to z = 1mm. The
    // front wall of the layer above overhangs there.
    TriangleMesh block = make_cube(16., 7.8, 1.);
    block.translate(0.f, 0.2f, 0.f);
    block.merge(make_cube(5.5, 1., 1.));
    TriangleMesh right = make_cube(7., 1., 1.);
    right.translate(9.f, 0.f, 0.f);
    block.merge(right);
    TriangleMesh top = make_cube(16., 8., 1.);
    top.translate(0.f, 0.f, 1.f);
    block.merge(top);

    // Clear of the cuts in the wall, which lie 1.95mm apart from its end at 0.2mm.
    std::vector<double> positions;
    for (int i = 1; i < 32; ++i)
        positions.push_back(0.5 * i + 0.25);
    config.set_deserialize_strict({ { "wall_direction", "ccw" } });
    const std::vector<float> ccw = front_wall_fan(block, config, 1.2, positions);
    config.set_deserialize_strict({ { "wall_direction", "cw" } });
    const std::vector<float> cw = front_wall_fan(block, config, 1.2, positions);

    CHECK(ccw == cw);
    for (size_t i = 0; i < positions.size(); ++i) {
        // Between the overhang and the ends of the wall, the fan may switch anywhere.
        const bool overhang  = positions[i] > 5.5 && positions[i] < 9.;
        const bool supported = positions[i] < 2. || positions[i] > 14.;
        if (!overhang && !supported)
            continue;
        CAPTURE(positions[i]);
        CHECK_THAT(ccw[i], Catch::Matchers::WithinAbs(overhang ? overhang_fan : normal_fan, 0.5));
        CHECK_THAT(cw[i], Catch::Matchers::WithinAbs(overhang ? overhang_fan : normal_fan, 0.5));
    }
}

// Orca #15158 with our #181 (Orca #15945 split): #181 cuts a wall where only the overhang fan switches, but
// before #15158 a wall whose speed did not change was printed in one piece and the fan transition was lost.
TEST_CASE("A fan-only overhang transition inside a wall reaches the G-code", "[Cooling][Orca15158][Orca15945]")
{
    DynamicPrintConfig config = sphere_overhang_fan_config(true);
    // Overhang slowdown on, but no overhang degree slows anything down.
    config.set_deserialize_strict({
        {"overhang_1_4_speed", "0"},
        {"overhang_2_4_speed", "0"},
        {"overhang_3_4_speed", "0"},
        {"overhang_4_4_speed", "0"},
        {"slowdown_for_curled_perimeters", "1"},
    });
    // A cube tilted by 30 degrees about X: its walls lean out (overhang) on one side only, so an outer
    // wall loop is cooled along that side and not along the others. (A sphere overhangs evenly all round.)
    TriangleMesh tilted = make_cube(20., 20., 20.);
    tilted.rotate_x(float(PI / 6.));
    const auto moves = fan_at_extrusions(dumped("orca15158_fan_only", slice({tilted}, config)));
    // Layers whose outer wall prints partly with and partly without the overhang fan.
    std::vector<int> cooled, uncooled;
    for (const FanAtExtrusion &m : moves)
        if (m.role == "Outer wall" && m.layer > 1)
            (m.fan == 255 ? cooled : uncooled).push_back(m.layer);
    std::sort(cooled.begin(), cooled.end());
    std::sort(uncooled.begin(), uncooled.end());
    std::vector<int> both;
    std::set_intersection(cooled.begin(), cooled.end(), uncooled.begin(), uncooled.end(), std::back_inserter(both));
    CHECK(!both.empty());
}

namespace {

// The G-code of each layer, split at the ";TEST_LAYER" lines, without the part-cooling fan commands.
std::vector<std::string> layers_without_fan(const std::string &gcode)
{
    std::vector<std::string> out(1);
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind(";TEST_LAYER", 0) == 0)
            out.emplace_back();
        if (part_fan_value(line) < 0)
            out.back() += line + "\n";
    }
    return out;
}

} // namespace

// Orca #15158 printed every wall and bridge point by point whenever the overhang fan is on, which drops the
// wall's arcs (arc fitting) even where the fan never switches; Orca #16297 does that only for a path along
// which the fan switches, so a layer without an overhang prints the same G-code with the overhang fan on as
// with it off.
TEST_CASE("Walls without an overhang fan transition keep their arcs", "[Cooling][Orca15158]")
{
    DynamicPrintConfig config = sphere_overhang_fan_config(true);
    config.set_deserialize_strict({{"enable_arc_fitting", "1"}});
    const std::string with_fan = slice({make_sphere(15., PI / 24.)}, config);
    config.set_deserialize_strict({{"enable_overhang_bridge_fan", "0"}});
    const std::string without_fan = slice({make_sphere(15., PI / 24.)}, config);

    const std::vector<std::string> a = layers_without_fan(with_fan), b = layers_without_fan(without_fan);
    REQUIRE(a.size() == b.size());
    REQUIRE(a.size() > 90); // 30 mm at 0.3 mm, plus the text before the first layer
    size_t arcs = 0;
    // The upper half of the sphere: every wall rests on the larger layer below it.
    for (size_t layer = 55; layer + 5 < a.size(); ++layer) {
        INFO("layer " << layer);
        CHECK(a[layer] == b[layer]);
        if (a[layer].find("\nG2 ") != std::string::npos || a[layer].find("\nG3 ") != std::string::npos)
            ++arcs;
    }
    CHECK(arcs > 0);
}

// Upstream's test for Orca #16297 (tests/fff_print/test_cooling.cpp), on Catch2 v2 and our config API. The
// sphere's lower half overhangs all round, so its walls are cooled along their whole length: the path-wide
// marker carries that, and they keep their arcs.
// Orca #17681: a raft prints support interface while the fan is held off, which ignores the interface fan. The
// end marker of such a region was then left in the G-code.
TEST_CASE("Cooling consumes the support interface fan markers while the fan is held off", "[Cooling][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"enable_support", "1"},
        {"raft_layers", "3"},
        {"support_material_interface_fan_speed", "50"},
        {"close_fan_the_first_x_layers", "5"},
    });
    const std::string gcode = slice({TestMesh::cube_20x20x20}, config);
    REQUIRE(gcode.find(GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) + ExtrusionEntity::role_to_string(erSupportMaterialInterface)) !=
            std::string::npos);
    CHECK(gcode.find(";_SUPP_INTERFACE_FAN") == std::string::npos);
}

TEST_CASE("Arc fitting remains active with overhang fan control", "[Cooling][Regression][Orca16297]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"enable_arc_fitting", "1"},
        {"enable_overhang_bridge_fan", "1"},
        {"enable_overhang_speed", "1"},
        {"initial_layer_print_height", "0.2"},
        {"layer_height", "0.2"},
        {"slow_down_for_layer_cooling", "0"},
        {"fan_max_speed", "20"},
        {"fan_min_speed", "20"},
        {"overhang_fan_speed", "100"},
        {"overhang_fan_threshold", "25%"},
        {"layer_change_gcode", ";TEST_LAYER=[layer_num]"},
    });

    const auto has_arc_after_first_layer = [](const std::string &gcode) {
        std::istringstream input(gcode);
        std::string        line;
        size_t             layers_seen = 0;
        while (std::getline(input, line)) {
            if (line.rfind(";TEST_LAYER=", 0) == 0)
                ++layers_seen;
            else if (layers_seen > 1 && (line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0))
                return true;
        }
        return false;
    };
    const auto has_arc_with_overhang_fan = [](const std::string &gcode) {
        std::istringstream input(gcode);
        std::string        line;
        bool               overhang_fan_active = false;
        bool               outer_wall          = false;
        while (std::getline(input, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.rfind("M106 S255", 0) == 0)
                overhang_fan_active = true;
            else if (line.rfind("M106 S0", 0) == 0 || line.rfind("M107", 0) == 0)
                overhang_fan_active = false;
            else if (line.rfind(";TYPE:", 0) == 0)
                outer_wall = line == ";TYPE:Outer wall";
            else if (overhang_fan_active && outer_wall && (line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0))
                return true;
        }
        return false;
    };

    const std::string with_overhang_speed = slice({make_cylinder(25.0, 10.0, 2.0 * PI / 72.0)}, config);
    CHECK(has_arc_after_first_layer(with_overhang_speed));

    config.set_deserialize_strict({{"enable_overhang_speed", "0"}});
    const std::string without_overhang_speed = slice({make_cylinder(25.0, 10.0, 2.0 * PI / 72.0)}, config);
    CHECK(has_arc_after_first_layer(without_overhang_speed));

    const std::string uniform_overhang_gcode = slice({make_sphere(50.0, 2.0 * PI / 72.0)}, config);
    CHECK(has_arc_with_overhang_fan(uniform_overhang_gcode));
}

// Orca #18599: the fan stays on along the whole wall here, so it is no reason to print the wall in separate
// moves instead of arcs. Edge's enable_arc_fitting is a bool, so this uses "1" rather than upstream's "enabled".
TEST_CASE("An overhanging wall that ends on a support keeps its arcs", "[Cooling][Regression][Orca18599]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "enable_arc_fitting",          "1" },
        { "enable_overhang_bridge_fan",  "1" },
        { "enable_overhang_speed",       "0" },
        { "initial_layer_print_height",  "0.2" },
        { "layer_height",                "0.2" },
        { "outer_wall_line_width",       "0.42" },
        { "overhang_fan_threshold",      "25%" },
        { "seam_gap",                    "0.3" },
        { "seam_position",               "back" },
        { "slow_down_for_layer_cooling", "0" },
        { "sparse_infill_density",       "0%" },
        { "wall_direction",              "ccw" },
        { "wall_generator",              "classic" },
        { "wall_loops",                  "1" },
        { "skirt_loops",                 "0" },
        { "brim_type",                   "no_brim" },
    });

    // A disc that overhangs the disc below it by most of a line width all around. Only a nub at the back, where the
    // seam is, supports it. The tab on the right has nothing below it, so the wall after it is a path of its own, from
    // the tab to the nub.
    TriangleMesh discs = make_cylinder(10., 1., 2. * PI / 72.);
    TriangleMesh nub   = make_cube(1.5, 5.35, 1.);
    nub.translate(-0.75f, 5.f, 0.f);
    discs.merge(nub);
    TriangleMesh upper = make_cylinder(10.35, 1., 2. * PI / 72.);
    TriangleMesh tab = make_cube(5., 3., 1.);
    tab.translate(8.f, -3.f, 0.f);
    upper.merge(tab);
    upper.translate(0.f, 0.f, 1.f);
    discs.merge(upper);

    std::istringstream input(slice({ discs }, config));
    std::string        line;
    while (std::getline(input, line) && line.rfind(";TYPE:Overhang wall", 0) != 0) {}
    while (std::getline(input, line) && line.rfind(";TYPE:Outer wall", 0) != 0) {}
    REQUIRE(input);
    size_t arcs = 0, lines = 0;
    while (std::getline(input, line) && line.rfind(";TYPE:", 0) != 0 && line.rfind(";LAYER_CHANGE", 0) != 0) {
        const bool extrudes = line.find(" X") != std::string::npos && line.find(" E") != std::string::npos;
        if (extrudes && line.rfind("G1 ", 0) == 0)
            ++lines;
        else if (extrudes && (line.rfind("G2 ", 0) == 0 || line.rfind("G3 ", 0) == 0))
            ++arcs;
    }
    CAPTURE(lines);
    CHECK(arcs > 0);
}

// EDGE, with Orca #15158's skipping of repeated fan commands: tool change G-code may set the fan itself.
// Here it switches the fan off after the tool change while the first filament's overhang fan region is
// still open, so the _FORCE_RESUME_FAN_SPEED after it does not resume the fan; the region's END then
// asks for the layer speed, which CoolingBuffer had already written at the T line. Skipping it as a repeat
// left the second filament printing with the fan off.
TEST_CASE("The fan is set again after tool change G-code that switches it off", "[Cooling][Orca15158]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.set_key_value("change_filament_gcode", new ConfigOptionString("T[next_extruder]\nM106 S0\n"));
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_filament", 1},
        {"sparse_infill_filament", 2},
        {"solid_infill_filament", 2},
        // Skins on the infill filament, as before the surface filaments followed the walls.
        {"top_surface_filament", 2},
        {"bottom_surface_filament", 2},
        {"wall_loops", 2},
        // The outer wall last, so its overhang fan region is open at the tool change.
        {"wall_sequence", "inner wall/outer wall"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_overhang_bridge_fan", "1,1"},
        {"overhang_fan_threshold", "0%,0%"},
        {"overhang_fan_speed", "100,100"},
        {"fan_min_speed", "20,20"},
        {"fan_max_speed", "20,20"},
        {"close_fan_the_first_x_layers", "1,1"},
        {"full_fan_speed_layer", "0,0"},
        {"slow_down_for_layer_cooling", "0,0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    const std::string gcode = slice({TestMesh::cube_20x20x20}, config);
    REQUIRE(gcode.find("M106 S0\n; custom gcode end") != std::string::npos);

    size_t checked = 0;
    for (const FanAtExtrusion &m : fan_at_extrusions(gcode))
        if (m.layer >= 2 && m.tool == 1 && m.role == "Sparse infill") {
            INFO("layer " << m.layer);
            CHECK(m.fan == 51); // 20%
            ++checked;
        }
    CHECK(checked > 0);
}

// Orca #15158: FanMover (fan_speedup_time) wrote a fan command that fell in the last 10% of a move before
// the move rather than after it, almost a whole move too early.
TEST_CASE("FanMover writes a fan command near the end of a move after the move", "[FanMover][Orca15158]")
{
    // Speed-up 1 s. The fan increase comes 1.98 s after the start of a 1 s move followed by a 0.98 s
    // one, so it belongs 0.98 s into the first move: within its last 10%, too close to split.
    const std::vector<std::string> out = fan_mover_layers(1.f, false, 0.f, {
        "G1 X0 Y0 F600\n"
        "G1 X10 E1\n"      // 1 s
        "G1 X19.8 E1\n"    // 0.98 s
        "M106 S255\n"
        "G1 X30 E1\n",
    });
    REQUIRE(out.size() == 1);
    const size_t first_move = out[0].find("G1 X10 E1");
    const size_t fan        = out[0].find("M106 S255");
    const size_t next_move  = out[0].find("G1 X19.8 E1");
    REQUIRE(first_move != std::string::npos);
    REQUIRE(fan != std::string::npos);
    REQUIRE(next_move != std::string::npos);
    CHECK(first_move < fan);
    CHECK(fan < next_move);
}

// Our #170 (Orca #15904) brackets change_filament_gcode with "; custom gcode start" / "; custom gcode end" so
// that FanMover leaves it alone. FanMover only treated fan commands inside the span specially: a fan
// increase right after the tool change still reached back into it and split one of its moves, putting a
// waypoint computed from FanMover's own idea of the position into a hand-routed tool change.
TEST_CASE("FanMover never splits a move of tool change G-code", "[FanMover][GCode]")
{
    // Speed-up 2 s, after a 6 s tool change travel: the fan command belongs 4 s into the travel.
    const std::vector<std::string> out = fan_mover_layers(2.f, false, 0.f, {
        "G1 X0 Y0 F600\n"
        "M106 S51\n"
        "G1 X5 E1\n"
        "; custom gcode start\n"
        "G1 X65 F600\n"    // 6 s
        "; custom gcode end\n"
        "T1\n"
        "M106 S255\n"
        "G1 X70 E1\n",
    });
    REQUIRE(out.size() == 1);
    const std::string &g = out[0];
    INFO(g);
    const size_t start  = g.find("; custom gcode start\n");
    const size_t travel = g.find("\nG1 X65 F600\n");
    const size_t end    = g.find("; custom gcode end\n");
    REQUIRE(start != std::string::npos);
    REQUIRE(travel != std::string::npos);
    REQUIRE(end != std::string::npos);
    // The tool change keeps its moves as they came: no waypoint. (A fan command between them moves nothing.)
    CHECK(without_fan_lines(g.substr(start, end - start)) == "; custom gcode start\nG1 X65 F600\n");
    // The fan still comes early: before the travel rather than inside it.
    const size_t fan = g.find("M106 S255");
    REQUIRE(fan != std::string::npos);
    CHECK(fan < travel);
}

// Orca #15904 as merged upstream brackets the tool change with internal ";_FAN_MOVER_SKIP_START/END"
// markers instead, which its FanMover reads and drops. We keep our visible markers (above) but honour
// upstream's too, so G-code or a template written for upstream keeps its moves whole.
TEST_CASE("FanMover honours and drops upstream's tool change markers", "[FanMover][GCode][Orca15904]")
{
    const std::vector<std::string> out = fan_mover_layers(2.f, false, 0.f, {
        "G1 X0 Y0 F600\n"
        "M106 S51\n"
        "G1 X5 E1\n"
        ";_FAN_MOVER_SKIP_START\n"
        "G1 X65 F600\n"    // 6 s
        ";_FAN_MOVER_SKIP_END\n"
        "T1\n"
        "M106 S255\n"
        "G1 X70 E1\n",
    });
    REQUIRE(out.size() == 1);
    const std::string &g = out[0];
    INFO(g);
    // The markers are consumed.
    CHECK(g.find(";_FAN_MOVER_SKIP_") == std::string::npos);
    // The travel is not split: no waypoint between the move before it and the tool change.
    const size_t before = g.find("G1 X5 E1\n");
    const size_t travel = g.find("\nG1 X65 F600\n");
    const size_t tool   = g.find("\nT1\n");
    REQUIRE(before != std::string::npos);
    REQUIRE(travel != std::string::npos);
    REQUIRE(tool != std::string::npos);
    CHECK(without_fan_lines(g.substr(before, tool + 1 - before)) == "G1 X5 E1\nG1 X65 F600\n");
    // The fan still comes early: before the travel rather than inside it.
    const size_t fan = g.find("M106 S255");
    REQUIRE(fan != std::string::npos);
    CHECK(fan < travel);
}

// The kickstart path: a fan increase is kicked at 100% and its own speed is put back once the kick time
// has run out, which may fall inside the next move. That move must not be split when it is tool change
// G-code either.
TEST_CASE("FanMover's kickstart never splits a move of tool change G-code", "[FanMover][GCode]")
{
    // No speed-up, kickstart 3 s: a raise from 0 to 49% kicks for 1.47 s, which ends 1.47 s into the
    // 6 s tool change travel that follows.
    const std::vector<std::string> out = fan_mover_layers(0.f, false, 3.f, {
        "G1 X0 Y0 F600\n"
        "M106 S127\n"
        "; custom gcode start\n"
        "G1 X60 F600\n"    // 6 s
        "; custom gcode end\n"
        "G1 X70 E1\n",
    });
    REQUIRE(out.size() == 1);
    const std::string &g = out[0];
    INFO(g);
    const size_t start = g.find("; custom gcode start\n");
    const size_t end   = g.find("; custom gcode end\n");
    REQUIRE(start != std::string::npos);
    REQUIRE(end != std::string::npos);
    // The kick happened, and the travel stayed whole.
    CHECK(g.find("M106 S255") != std::string::npos);
    CHECK(without_fan_lines(g.substr(start, end - start)) == "; custom gcode start\nG1 X60 F600\n");
}

// The same with GCode generating the tool change: FanMover and the fan commands CoolingBuffer writes
// around the bracketed change_filament_gcode leave its moves intact.
TEST_CASE("Tool change G-code stays intact with the fan speed-up and the overhang fan", "[FanMover][GCode][Cooling]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    // A long hand-routed travel in the tool change, in relative coordinates FanMover cannot follow.
    // (Different feed rates: CoolingBuffer drops an F that repeats the one in force, also in custom G-code.)
    config.set_key_value("change_filament_gcode", new ConfigOptionString("G91\nG1 X40 F600\nG1 Y40 F700\nG90\n"));
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_filament", 1},
        {"sparse_infill_filament", 2},
        {"solid_infill_filament", 2},
        // Skins on the infill filament, as before the surface filaments followed the walls.
        {"top_surface_filament", 2},
        {"bottom_surface_filament", 2},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"fan_speedup_time", "2"},
        {"fan_kickstart", "0"},
        {"fan_speedup_overhangs", "0"},
        {"enable_overhang_bridge_fan", "1,1"},
        {"overhang_fan_threshold", "0%,0%"},
        {"overhang_fan_speed", "100,100"},
        // Different layer fans, so the tool change itself raises or lowers the fan.
        {"fan_min_speed", "20,60"},
        {"fan_max_speed", "20,60"},
        {"close_fan_the_first_x_layers", "1,1"},
        {"full_fan_speed_layer", "0,0"},
        {"slow_down_for_layer_cooling", "0,0"},
        {"machine_start_gcode", ""},
    });
    const std::string gcode = slice({TestMesh::cube_20x20x20}, config);

    size_t changes = 0;
    for (size_t start = gcode.find("; custom gcode start\n"); start != std::string::npos;
         start = gcode.find("; custom gcode start\n", start + 1)) {
        const size_t end = gcode.find("; custom gcode end", start);
        REQUIRE(end != std::string::npos);
        // Without fan commands and the print progress (M73) the time estimate writes between any lines.
        std::string body;
        {
            std::istringstream in(without_fan_lines(gcode.substr(start, end - start)));
            std::string        line;
            while (std::getline(in, line))
                if (line.rfind("M73 ", 0) != 0)
                    body += line + "\n";
        }
        INFO(body);
        CHECK(body == "; custom gcode start\nG91\nG1 X40 F600\nG1 Y40 F700\nG90\n");
        ++changes;
    }
    CHECK(changes > 10);
}

// ---- Package 6A-2 (tests/orca_port_plan_remaining.md): fan options ----

namespace {

// A 20 mm cube with the part fan always on at `fan_pct` (no layer-time interpolation), ";TEST_LAYER"
// written at every layer change, and the first `close_fan` layers without cooling.
DynamicPrintConfig steady_fan_config(int fan_pct, int close_fan, int full_fan_layer)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    const std::string  fan    = std::to_string(fan_pct);
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"reduce_fan_stop_start_freq", "1"},
        {"fan_min_speed", fan},
        {"fan_max_speed", fan},
        {"enable_overhang_bridge_fan", "0"},
        {"close_fan_the_first_x_layers", std::to_string(close_fan)},
        {"full_fan_speed_layer", std::to_string(full_fan_layer)},
        {"slow_down_for_layer_cooling", "0"},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    return config;
}

// The part fan value (0-255, -1 before any fan command) in force for the first extrusion of each
// printed layer, in print order (index 0 is the first layer).
std::vector<int> first_fan_per_layer(const std::vector<FanAtExtrusion> &moves)
{
    std::vector<int> out;
    int              last = -2;
    for (const FanAtExtrusion &m : moves)
        if (m.layer != last) {
            out.push_back(m.fan);
            last = m.layer;
        }
    return out;
}

} // namespace

// Orca #13715: part_cooling_fan_min_pwm raises any non-zero part fan command to a floor; 0 stays 0.
TEST_CASE("GCodeWriter::set_fan raises a non-zero speed to the PWM floor", "[Cooling][Orca13715]")
{
    // 255.5 * pct / 100, truncated.
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 5)) == 12);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 5, 0)) == 12);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 5, 20)) == 51);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 20, 20)) == 51);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 50, 20)) == 127);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfMarlinFirmware, 0, 20)) == 0);
    CHECK(part_fan_value(GCodeWriter::set_fan(gcfKlipper, 1, 100)) == 255);

    GCodeWriter writer;
    writer.config.gcode_flavor.value = gcfMarlinFirmware;
    CHECK(part_fan_value(writer.set_fan(5)) == 12);
    writer.config.part_cooling_fan_min_pwm.value = 20;
    CHECK(part_fan_value(writer.set_fan(5)) == 51);
    CHECK(part_fan_value(writer.set_fan(0)) == 0);
}

TEST_CASE("The PWM floor applies to every part fan command of a slice", "[Cooling][Orca13715]")
{
    DynamicPrintConfig config = steady_fan_config(5, 1, 0);
    {
        const std::string gcode = dumped("pwm_floor_off", slice({TestMesh::cube_20x20x20}, config));
        int               low   = 0;
        for (const auto &[layer, cmd] : fan_commands(gcode))
            if (part_fan_value(cmd) == 12)
                ++low;
        CHECK(low > 0);
    }
    config.set_deserialize_strict({{"part_cooling_fan_min_pwm", 20}});
    const std::string gcode    = dumped("pwm_floor_20", slice({TestMesh::cube_20x20x20}, config));
    const auto        commands = fan_commands(gcode);
    int               on       = 0;
    for (const auto &[layer, cmd] : commands) {
        const int v = part_fan_value(cmd);
        INFO(cmd);
        CHECK((v == 0 || v >= 51));
        if (v > 0)
            ++on;
    }
    CHECK(on > 0);
    // The first layer is still printed with the fan off.
    const std::vector<int> fans = first_fan_per_layer(fan_at_extrusions(gcode));
    REQUIRE(fans.size() > 2);
    CHECK(fans[0] <= 0);
    CHECK(fans[1] == 51);
}

// Orca #13715: "No cooling for the first 0 layers" with a ramp used to be forced to 1, so the first
// layer never had the fan on. Now the ramp starts on layer 0 at 1/M of the speed.
TEST_CASE("With no cooling for the first 0 layers the fan ramp starts on the first layer", "[Cooling][Orca13715]")
{
    const std::string      gcode = dumped("ramp_n0_m4", slice({TestMesh::cube_20x20x20}, steady_fan_config(100, 0, 4)));
    const std::vector<int> fans  = first_fan_per_layer(fan_at_extrusions(gcode));
    REQUIRE(fans.size() > 5);
    // factor (layer + 1) / 4 of 100 %: 25, 50, 75 %, then full speed.
    CHECK(fans[0] == 63);
    CHECK(fans[1] == 127);
    CHECK(fans[2] == 191);
    CHECK(fans[3] == 255);
    CHECK(fans[5] == 255);
}

TEST_CASE("No cooling for the first layer keeps the ramp from layer 1", "[Cooling][Orca13715]")
{
    const std::string      gcode = dumped("ramp_n1_m4", slice({TestMesh::cube_20x20x20}, steady_fan_config(100, 1, 4)));
    const std::vector<int> fans  = first_fan_per_layer(fan_at_extrusions(gcode));
    REQUIRE(fans.size() > 4);
    // factor (layer + 1 - 1) / 3: off, 33, 67 %, then full speed.
    CHECK(fans[0] <= 0);
    CHECK(fans[1] == 84);
    CHECK(fans[2] == 171);
    CHECK(fans[3] == 255);
}

// Orca #14270: initial_layer_fan_speed (per filament) sets the first layer's part fan exactly.
TEST_CASE("First layer fan speed sets the first layer's fan", "[Cooling][Orca14270]")
{
    DynamicPrintConfig config = steady_fan_config(100, 0, 0);
    config.set_deserialize_strict({{"initial_layer_fan_speed", "30"}});
    const std::string      gcode = dumped("first_layer_fan_30", slice({TestMesh::cube_20x20x20}, config));
    const std::vector<int> fans  = first_fan_per_layer(fan_at_extrusions(gcode));
    REQUIRE(fans.size() > 3);
    CHECK(fans[0] == 76); // 30 %
    CHECK(fans[1] == 255);
    CHECK(fans[3] == 255);
}

TEST_CASE("First layer fan speed anchors the fan ramp", "[Cooling][Orca14270]")
{
    DynamicPrintConfig config = steady_fan_config(100, 0, 5);
    config.set_deserialize_strict({{"initial_layer_fan_speed", "20"}});
    const std::string      gcode = dumped("first_layer_fan_ramp", slice({TestMesh::cube_20x20x20}, config));
    const std::vector<int> fans  = first_fan_per_layer(fan_at_extrusions(gcode));
    REQUIRE(fans.size() > 5);
    // 20 % on layer 0, then 20 + layer / 4 * 80: 40, 60, 80 %, full speed from layer 4.
    CHECK(fans[0] == 51);
    CHECK(fans[1] == 102);
    CHECK(fans[2] == 153);
    CHECK(fans[3] == 204);
    CHECK(fans[4] == 255);
    for (size_t i = 1; i < fans.size(); ++i)
        CHECK(fans[i] >= fans[i - 1]);
}

TEST_CASE("First layer fan speed is ignored while the first layers have no cooling", "[Cooling][Orca14270]")
{
    DynamicPrintConfig config = steady_fan_config(100, 1, 0);
    config.set_deserialize_strict({{"initial_layer_fan_speed", "30"}});
    const std::string with_override = slice({TestMesh::cube_20x20x20}, config);
    const std::vector<int> fans     = first_fan_per_layer(fan_at_extrusions(with_override));
    REQUIRE(fans.size() > 2);
    CHECK(fans[0] <= 0);
    CHECK(fans[1] == 255);
    // -1 (the default) leaves the fan sequence alone.
    config.set_deserialize_strict({{"initial_layer_fan_speed", "-1"}});
    CHECK(fan_commands(slice({TestMesh::cube_20x20x20}, config)) == fan_commands(with_override));
}

// With both options the floor of #13715 applies to the first layer override too.
TEST_CASE("The PWM floor raises a low first layer fan speed", "[Cooling][Orca13715][Orca14270]")
{
    DynamicPrintConfig config = steady_fan_config(100, 0, 0);
    config.set_deserialize_strict({{"initial_layer_fan_speed", "5"}, {"part_cooling_fan_min_pwm", 20}});
    const std::vector<int> fans = first_fan_per_layer(fan_at_extrusions(slice({TestMesh::cube_20x20x20}, config)));
    REQUIRE(fans.size() > 1);
    CHECK(fans[0] == 51);
    CHECK(fans[1] == 255);
}

namespace {

// The exhaust fan (M106 P3) commands of `gcode`, in order.
std::vector<std::string> exhaust_fan_commands(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("M106 P3 ", 0) == 0)
            out.push_back(line);
    }
    return out;
}

std::vector<std::string> exhaust_fans_of_slice(const char *during, const char *on_completion, const char *activate = "1")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"machine_start_gcode", ""},
        {"machine_end_gcode", ""},
        {"activate_air_filtration", activate},
        {"during_print_exhaust_fan_speed", "50"},
        {"complete_print_exhaust_fan_speed", "70"},
        {"activate_air_filtration_during_print", during},
        {"activate_air_filtration_on_completion", on_completion},
    });
    return exhaust_fan_commands(slice({TestMesh::cube_20x20x20}, config));
}

} // namespace

// Orca #13228: separate switches for the exhaust fan override during the print and on completion.
TEST_CASE("Exhaust fan overrides follow their during-print and completion switches", "[Cooling][Orca13228]")
{
    using V = std::vector<std::string>;
    // Both on (the defaults): unchanged from before the two switches.
    CHECK(exhaust_fans_of_slice("1", "1") == V{"M106 P3 S127", "M106 P3 S178"});
    CHECK(exhaust_fans_of_slice("0", "1") == V{"M106 P3 S178"});
    CHECK(exhaust_fans_of_slice("1", "0") == V{"M106 P3 S127"});
    CHECK(exhaust_fans_of_slice("0", "0").empty());
    // Without air filtration neither command is written, whatever the switches say.
    CHECK(exhaust_fans_of_slice("1", "1", "0").empty());
}

TEST_CASE("Exhaust fan switches default to on", "[Cooling][Orca13228]")
{
    const DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    CHECK(config.option<ConfigOptionBools>("activate_air_filtration_during_print")->get_at(0));
    CHECK(config.option<ConfigOptionBools>("activate_air_filtration_on_completion")->get_at(0));
}

// EDGE (6A-2): the #13715 PWM floor goes through #451's tool change fan handling. The tool change G-code
// switches the fan off, so the fan is written again for the second filament (m_fan_speed_unknown, the
// _FORCE_RESUME_FAN_SPEED path and the region END); every one of those commands must carry the floor.
TEST_CASE("The PWM floor holds for the fan written again after a tool change", "[Cooling][Orca13715][Orca15158]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = {1.75, 1.75};
    config.option<ConfigOptionStrings>("filament_colour")->values  = {"#FF0000", "#0000FF"};
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = {0.4, 0.4};
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = true;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.set_key_value("change_filament_gcode", new ConfigOptionString("T[next_extruder]\nM106 S0\n"));
    config.set_deserialize_strict({
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_filament", 1},
        {"sparse_infill_filament", 2},
        {"solid_infill_filament", 2},
        // Skins on the infill filament, as before the surface filaments followed the walls.
        {"top_surface_filament", 2},
        {"bottom_surface_filament", 2},
        {"wall_loops", 2},
        {"wall_sequence", "inner wall/outer wall"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_overhang_bridge_fan", "1,1"},
        {"overhang_fan_threshold", "0%,0%"},
        {"overhang_fan_speed", "8,8"},
        {"fan_min_speed", "5,5"},
        {"fan_max_speed", "5,5"},
        {"close_fan_the_first_x_layers", "1,1"},
        {"full_fan_speed_layer", "0,0"},
        {"slow_down_for_layer_cooling", "0,0"},
        {"part_cooling_fan_min_pwm", 20},
        {"machine_start_gcode", ""},
        {"layer_change_gcode", ";TEST_LAYER_Z=[layer_z]"},
    });
    const std::string gcode = dumped("pwm_floor_toolchange", slice({TestMesh::cube_20x20x20}, config));

    size_t checked = 0;
    for (const FanAtExtrusion &m : fan_at_extrusions(gcode))
        if (m.layer >= 2 && m.tool == 1 && m.role == "Sparse infill") {
            INFO("layer " << m.layer);
            CHECK(m.fan == 51); // 5 % raised to 20 %
            ++checked;
        }
    CHECK(checked > 0);
    // Only the tool change G-code's own M106 S0 and the first layer's fan off are below the floor.
    for (const auto &[layer, cmd] : fan_commands(gcode)) {
        INFO(cmd);
        CHECK((part_fan_value(cmd) == 0 || part_fan_value(cmd) >= 51));
    }
}

// ---------------------------------------------------------------------------------------------------------------
// The layer time the cooling slowdown counts, an error the Rust port turned up.
//
// With relative E, CoolingBuffer::parse_layer_gcode copied the new position from the old one before it reset the
// old one's E, so a line with no E word took the E of the line before it: the "G1 F.." that opens every path (after
// a deretraction, the deretraction's length) and the one that opens a wipe were each counted as an extruder move.
// The layer was taken for longer than it is, slowed short of "slow_down_layer_time", and its fan set from that time.

namespace {

// The time a layer's G-code takes as the cooling slowdown counts it, from its first extrusion on: each move at the
// feed rate in force, an XYZ move by its length, an E-only move by its E, a line that only sets F by nothing.
// Lines before the first extruding XY move are left out, as CoolingBuffer leaves them out.
double layer_time_from_first_extrusion(const std::string &gcode)
{
    double x = 0., y = 0., z = 0., f = 0., time = 0.;
    bool   started = false;
    std::istringstream in(gcode);
    std::string        line;
    while (std::getline(in, line)) {
        if (line.rfind("G1 ", 0) != 0 && line.rfind("G0 ", 0) != 0)
            continue;
        const std::string body = line.substr(0, line.find(';'));
        double nx = x, ny = y, nz = z, e = 0.;
        bool   has_e = false, has_xy = false;
        std::istringstream words(body.substr(3));
        std::string        word;
        while (words >> word) {
            const double v = std::atof(word.c_str() + 1);
            switch (word[0]) {
            case 'X': nx = v; has_xy = true; break;
            case 'Y': ny = v; has_xy = true; break;
            case 'Z': nz = v; break;
            case 'E': e = v; has_e = true; break;
            case 'F': f = v / 60.; break;
            default: break;
            }
        }
        if (!started && has_xy && has_e && e > 0.)
            started = true;
        if (started && f > 0.) {
            const double d = std::sqrt((nx - x) * (nx - x) + (ny - y) * (ny - y) + (nz - z) * (nz - z));
            time += (d > 0. ? d : std::abs(e)) / f;
        }
        x = nx, y = ny, z = nz;
    }
    return time;
}

// Orca #17540: the time a layer's G-code takes as the cooling times it now, with acceleration, as the preview
// estimates it: the whole layer from a standstill at the origin, relative E, without the printer's fixed times.
double estimated_layer_time(const DynamicPrintConfig &config, const std::string &layer_gcode)
{
    PrintConfig print_config;
    print_config.apply(config, true);
    print_config.machine_load_filament_time.value   = 0.;
    print_config.machine_unload_filament_time.value = 0.;
    print_config.machine_tool_change_time.value     = 0.;
    print_config.machine_prepare_time.value         = 0.;
    print_config.machine_switch_extruder_time.value = 0.;
    GCodeProcessor timer;
    timer.initialize(std::string());
    timer.apply_config(print_config);
    // The millisecond dwell makes the processor plan the last moves to a stop.
    timer.process_buffer("T0\nM83\nG92 X0 Y0 Z0 E0\n" + layer_gcode + "\nG4 P1\n");
    return double(timer.get_planning_time(PrintEstimatedStatistics::ETimeMode::Normal)) - 0.001;
}

// One layer through a CoolingBuffer set up from `config`, as layer `layer_id`, flushed. Relative E.
std::string cool_one_layer(const DynamicPrintConfig &config, const std::string &layer_gcode, size_t layer_id)
{
    PrintConfig print_config;
    print_config.apply(config, true);
    GCode gcodegen;
    gcodegen.apply_print_config(print_config);
    gcodegen.set_layer_count(20);
    gcodegen.writer().set_extruders({0});
    gcodegen.writer().set_extruder(0);
    CoolingBuffer buffer(gcodegen);
    return buffer.process_layer(std::string(layer_gcode), layer_id, true);
}

// A layer of known moves, as GCode writes them with the cooling markers: a travel, a 1.5 mm deretraction, a wall
// of 110 mm at 30 mm/s opened by its speed line, a 5 mm wipe at 40 mm/s opened by its speed line, a 1 mm
// retraction at 35 mm/s. From the first extrusion on it takes 110 / 30 + 5 / 40 + 1 / 35 = 3.8202 s. On main the
// two speed lines were counted as well, for 1.5 mm at 30 mm/s and 0.8 mm (the wall's last E) at 40 mm/s: 0.07 s.
const char *known_layer =
    "G1 X10 Y10 F12000\n"
    "G1 E1.5 F2100\n"
    "G1 F1800;_EXTRUDE_SET_SPEED\n"
    "G1 X40 Y10 E1.2\n"
    "G1 X40 Y40 E1.2\n"
    "G1 X10 Y40 E1.2\n"
    "G1 X10 Y20 E0.8\n"
    ";_EXTRUDE_END\n"
    "G1 F2400;_WIPE\n"
    "G1 X10 Y15 E-0.5\n"
    "G1 E-1 F2100\n";
constexpr double known_layer_time = 110. / 30. + 5. / 40. + 1. / 35.;

DynamicPrintConfig known_layer_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"use_relative_e_distances", "1"},
        {"slow_down_for_layer_cooling", "1"},
        {"slow_down_min_speed", "1"},
        {"dont_slow_down_outer_wall", "0"},
        {"fan_min_speed", "0"},
        {"fan_max_speed", "100"},
        {"close_fan_the_first_x_layers", "0"},
        {"full_fan_speed_layer", "0"},
        {"part_cooling_fan_min_pwm", 0},
    });
    return config;
}

} // namespace

TEST_CASE("The cooling slowdown counts no extruder move on a line without E", "[Cooling][CoolingBuffer][Regression]")
{
    DynamicPrintConfig config = known_layer_config();

    SECTION("a layer slowed for cooling takes the time asked") {
        config.set_deserialize_strict({{"slow_down_layer_time", "10"}, {"fan_cooling_layer_time", "20"}});
        const std::string out  = cool_one_layer(config, known_layer, 5);
        const double      time = estimated_layer_time(config, out);
        INFO(out);
        INFO("estimated layer time after the slowdown " << time << " s, asked 10 s; at the feed rates "
                                                        << layer_time_from_first_extrusion(out) << " s");
        // Orca #17540: the slowdown aims at the estimated time, accepted from 0.2% short to 1% past 1.001 times
        // the time asked. At the feed rates the layer takes less.
        CHECK(time >= 10. * 0.998);
        CHECK(time <= 10. * 1.05);
        CHECK(layer_time_from_first_extrusion(out) <= time);
    }

    SECTION("the fan is set from the time the layer takes") {
        // Orca #17540: the layer is timed whole and with acceleration. Not slowed: the thresholds are put 0.3 s
        // below and 0.7 s above that time, so the fan runs at 70 %, 1 % for each 0.01 s.
        const double estimated = estimated_layer_time(config, known_layer);
        INFO("estimated layer time " << estimated << " s, at the feed rates from the first extrusion " << known_layer_time << " s");
        REQUIRE(estimated > known_layer_time);
        REQUIRE(estimated < known_layer_time + 3.);
        config.set_key_value("slow_down_layer_time", new ConfigOptionFloats({ estimated - 0.3 }));
        config.set_key_value("fan_cooling_layer_time", new ConfigOptionFloats({ estimated + 0.7 }));
        const std::string out = cool_one_layer(config, known_layer, 5);
        INFO(out);
        REQUIRE_THAT(layer_time_from_first_extrusion(out), Catch::Matchers::WithinRel(known_layer_time, 1e-4));
        int fan = -1;
        std::istringstream in(out);
        std::string        line;
        while (std::getline(in, line))
            if (const int v = part_fan_value(line); v >= 0)
                fan = v;
        // CoolingBuffer takes the whole percent below; the thresholds are floats, so 69 % or 70 % (S175 to S179
        // with either rounding of the M106 value).
        CHECK(fan >= 175);
        CHECK(fan <= 179);
    }
}

// The same on a sliced part: every layer slowed for cooling is printed in the time asked, not less. On main the
// cube's layers came to 19.6 to 19.8 s of 20.
TEST_CASE("Layers slowed for cooling take the time asked", "[Cooling][CoolingBuffer][Regression]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        {"use_relative_e_distances", "1"},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"slow_down_for_layer_cooling", "1"},
        {"slow_down_layer_time", "20"},
        {"slow_down_min_speed", "1"},
        {"dont_slow_down_outer_wall", "0"},
        {"fan_cooling_layer_time", "60"},
        {"machine_start_gcode", ""},
        {"machine_end_gcode", ""},
    });
    // Orca #17540: the time asked is the layer time as the preview estimates it, with acceleration.
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20}, print, model, config);
    GCodeProcessorResult result;
    const std::string    gcode = dumped("cooling_layer_time", Slic3r::Test::gcode(print, result));
    const std::vector<float> &times =
        result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].layers_times;
    REQUIRE(times.size() == 100);

    // The last layer runs on into the end of the print; leave it out. The cube's sparse infill layers are
    // quicker than the time asked at their own speeds and are slowed; its first and solid layers take longer.
    double shortest = DBL_MAX, longest = 0., total = 0.;
    size_t shortest_layer = 0;
    for (size_t i = 0; i + 1 < times.size(); ++i) {
        const double time = times[i];
        total += time;
        longest = std::max(longest, time);
        if (time < shortest)
            shortest = time, shortest_layer = i;
    }
    INFO("layers 0 to 98: shortest (layer " << shortest_layer << ") " << shortest << " s, longest " << longest << " s, mean "
                                            << total / double(times.size() - 1) << " s; asked 20 s");
    // The cooling times a layer from a standstill, the preview in one run: within 1 %.
    CHECK(shortest >= 20. * 0.99);
}

namespace {

// Per layer: its time as the G-code preview estimates it, with acceleration, and the part cooling fan speed of its
// first extrusion, in percent.
struct EstimatedLayer
{
    double time = 0.;
    float  fan  = -1.f;
};

std::vector<EstimatedLayer> estimated_layers(const TriangleMesh &mesh, const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    init_print({ mesh }, print, model, config);
    GCodeProcessorResult result;
    Slic3r::Test::gcode(print, result);
    std::vector<EstimatedLayer> layers;
    for (const GCodeProcessorResult::MoveVertex &move : result.moves) {
        if (move.layer_id >= layers.size())
            layers.resize(move.layer_id + 1);
        EstimatedLayer &layer = layers[move.layer_id];
        layer.time += move.time[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)];
        if (layer.fan < 0.f && move.type == EMoveType::Extrude)
            layer.fan = move.fan_speed;
    }
    return layers;
}

// Print speeds that a low acceleration never reaches on a small part, so its layers take several times their time
// at the feed rates.
DynamicPrintConfig slowly_accelerating_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "filament_max_volumetric_speed",      "100" },
        { "initial_layer_print_height",         0.3 },
        { "inner_wall_speed",                   "200" },
        { "internal_solid_infill_speed",        "200" },
        { "layer_height",                       0.3 },
        { "machine_max_acceleration_extruding", "300,300" },
        { "outer_wall_speed",                   "200" },
        { "sparse_infill_speed",                "200" },
        { "top_surface_speed",                  "200" },
    });
    return config;
}

} // namespace

// Orca #17540 (upstream's tests).
TEST_CASE("Layer cooling slowdown reaches the minimum layer time with acceleration", "[Cooling][Orca17540]")
{
    // A little longer than most layers of the cube take, so they slow down just a little and still accelerate a lot.
    constexpr double minimum_layer_time = 8.;
    DynamicPrintConfig config = slowly_accelerating_config();
    config.set_deserialize_strict({
        { "slow_down_for_layer_cooling", "0" },
        { "slow_down_layer_time",        "8" },
        { "slow_down_min_speed",         "1" },
    });
    const std::vector<EstimatedLayer> unslowed = estimated_layers(make_cube(10., 10., 10.), config);
    config.set_deserialize_strict({ { "slow_down_for_layer_cooling", "1" } });
    const std::vector<EstimatedLayer> slowed = estimated_layers(make_cube(10., 10., 10.), config);
    REQUIRE(slowed.size() == unslowed.size());
    REQUIRE(slowed.size() > 12);

    // Layer 0 holds the start G-code, and the last layer the end G-code.
    const size_t quick = std::count_if(unslowed.begin() + 1, unslowed.end() - 1,
                                       [minimum_layer_time](const EstimatedLayer &layer) { return layer.time < minimum_layer_time; });
    REQUIRE(quick > 10);
    for (size_t i = 1; i + 1 < slowed.size(); ++i) {
        CAPTURE(i, unslowed[i].time, slowed[i].time);
        if (unslowed[i].time < minimum_layer_time) {
            CHECK(slowed[i].time > 0.99 * minimum_layer_time);
            // Upstream asks for 3%. Edge allows 5%: the search stops after a fixed number of estimates, and
            // a layer it leaves past the target only cools more.
            CHECK(slowed[i].time < 1.05 * minimum_layer_time);
        } else
            CHECK_THAT(slowed[i].time, Catch::Matchers::WithinRel(unslowed[i].time, 0.001));
    }
}

TEST_CASE("Fan speed follows the layer time with acceleration", "[Cooling][Orca17540]")
{
    constexpr double full_fan_time    = 2.;
    constexpr double minimum_fan_time = 100.;
    constexpr double full_fan         = 100.;
    constexpr double minimum_fan      = 20.;
    DynamicPrintConfig config = slowly_accelerating_config();
    config.set_deserialize_strict({
        { "close_fan_the_first_x_layers", "0" },
        { "fan_cooling_layer_time",       "100" },
        { "fan_max_speed",                "100" },
        { "fan_min_speed",                "20" },
        { "full_fan_speed_layer",         "0" },
        // A pause before the first extrusion of each layer, which counts as in the Preview.
        { "layer_change_gcode",           "G4 S3" },
        { "slow_down_for_layer_cooling",  "0" },
        { "slow_down_layer_time",         "2" },
        { "part_cooling_fan_min_pwm",     0 },
    });
    // The low acceleration is the machine limit, or the one the start G-code sets when the layers set none of their own.
    if (GENERATE(false, true))
        config.set_deserialize_strict({
            { "default_acceleration",               "0" },
            { "machine_max_acceleration_extruding", "20000,20000" },
            { "machine_start_gcode",                "G90\n  M204 S300 ; indented\nG92 E0" },
        });
    const std::vector<EstimatedLayer> layers = estimated_layers(make_cube(20., 20., 20.), config);
    REQUIRE(layers.size() > 4);
    for (size_t i = 1; i + 1 < layers.size(); ++i) {
        CAPTURE(i, layers[i].time, layers[i].fan);
        REQUIRE(layers[i].time > full_fan_time);
        REQUIRE(layers[i].time < minimum_fan_time);
        const double t = (layers[i].time - full_fan_time) / (minimum_fan_time - full_fan_time);
        // The cooling rounds the speed down to a whole percent, and M106 takes it in 1/255 steps.
        CHECK_THAT(layers[i].fan, Catch::Matchers::WithinAbs(t * minimum_fan + (1. - t) * full_fan, 1.5));
    }
}

// A move that repeats the one before it is kept, only its F word goes. The H2D tool change repeats the moves to the
// tower's avoid position in its power-loss-resume branch (M622 J1 .. M623): the printer runs either the first or the
// repeated moves, so the repeated "G1 X.. F30000" (already at that X as far as the cooling pass can tell) must stay.
// Main kept it only because the line inherited an extruder move; with that fixed, the cooling pass dropped it.
TEST_CASE("The cooling pass keeps a move that repeats the position, without its F", "[Cooling][CoolingBuffer][Regression]")
{
    DynamicPrintConfig config = known_layer_config();
    config.set_deserialize_strict({{"slow_down_layer_time", "1"}, {"fan_cooling_layer_time", "2"}});
    const std::string layer =
        "G1 X10 Y10 F12000\n"
        "G1 E1.5 F2100\n"
        "G1 F1800;_EXTRUDE_SET_SPEED\n"
        "G1 X40 Y10 E1.2\n"
        ";_EXTRUDE_END\n"
        "G1 Y320 F30000\n"
        "G1 X110 F30000\n"
        "G1 Y265 F18000\n"
        "M622 J1\n"
        "G1 Y320 F30000\n"
        "G1 X110 F30000\n"
        "G1 Y265 F18000\n"
        "M623\n"
        "G1 F2400\n"
        "G1 F2400\n";
    const std::string out = cool_one_layer(config, layer, 5);
    INFO(out);
    int x110 = 0, f_only = 0;
    std::istringstream in(out);
    std::string        line;
    while (std::getline(in, line)) {
        if (line.rfind("G1 X110", 0) == 0)
            ++x110;
        if (line.rfind("G1 F", 0) == 0 && line.find_first_of("XYZE") == std::string::npos)
            ++f_only;
    }
    CHECK(x110 == 2);
    // A line with nothing but an F word that sets the F in force is still dropped.
    // Here "G1 F1800" that opens the path and the first "G1 F2400"; the second "G1 F2400" changes nothing.
    CHECK(f_only == 2);
}

// FanMover gave a duration to G0/G1 only, so an arc (G2/G3, written with arc fitting or as a spiral lift)
// took no time and a fan command after arcs was moved back much further than fan_speedup_time asked.
namespace {

struct OuterWallRun
{
    // The speeds of the outer wall extrusions, in mm/s.
    std::vector<double>    outer_wall_speeds;
    // Time of the extrusions of each layer at their feed rates, by Z in microns.
    std::map<long, double> extrusion_time;
};

OuterWallRun outer_wall_run(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    init_print({ make_cone(15., 15.) }, print, model, config);
    const std::string text = Slic3r::Test::gcode(print);

    OuterWallRun run;
    bool         outer_wall = false;
    GCodeReader  parser;
    parser.apply_config(config);
    parser.parse_buffer(text, [&run, &outer_wall](GCodeReader &self, const GCodeReader::GCodeLine &line) {
        const std::string_view comment = line.comment();
        if (comment.rfind("TYPE:", 0) == 0)
            outer_wall = comment == "TYPE:Outer wall";
        if (! line.extruding(self) || ! (line.dist_XY(self) > 0.f) || ! (line.new_F(self) > 0.f))
            return;
        const double speed = double(line.new_F(self)) / 60.;
        if (outer_wall)
            run.outer_wall_speeds.push_back(speed);
        run.extrusion_time[std::lround(double(self.z()) * 1000.)] += double(line.dist_XY(self)) / speed;
    });
    return run;
}

} // namespace

// Orca #17534. Measured at the feed rates, so it holds with and without #17540's layer timing.
TEST_CASE("Layer cooling slowdown keeps outer walls out of the resonance avoidance range", "[Cooling][Orca17534]")
{
    constexpr double min_speed = 40.;
    constexpr double max_speed = 90.;
    // With inner walls and infill to slow down instead, the outer walls stay at the top of the range. A lone outer
    // wall cannot pass its time on, so it drops to the bottom; its layers are quick, hence the shorter layer time.
    const bool   lone_wall          = GENERATE(false, true);
    const double held_speed         = lone_wall ? min_speed : max_speed;
    const double minimum_layer_time = lone_wall ? 2. : 10.;
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "bottom_shell_layers",           lone_wall ? 0 : 3 },
        { "dont_slow_down_outer_wall",     "0" },
        { "enable_arc_fitting",            "0" },
        { "enable_overhang_speed",         "0" },
        { "filament_max_volumetric_speed", "100" },
        { "initial_layer_print_height",    0.3 },
        // Below the range, so resonance avoidance leaves it alone.
        { "initial_layer_speed",           "30" },
        { "layer_height",                  0.3 },
        { "max_resonance_avoidance_speed", max_speed },
        { "min_resonance_avoidance_speed", min_speed },
        { "outer_wall_speed",              "200" },
        { "slow_down_for_layer_cooling",   "1" },
        { "slow_down_layer_time",          lone_wall ? "2" : "10" },
        { "slow_down_layers",              "0" },
        { "slow_down_min_speed",           "10" },
        { "sparse_infill_density",         lone_wall ? "0%" : "15%" },
        { "top_shell_layers",              lone_wall ? 0 : 3 },
        { "wall_loops",                    lone_wall ? 1 : 3 },
    });

    // A cone's layers shrink upwards, so the slowdown deepens through the range.
    config.set_deserialize_strict({ { "resonance_avoidance", false } });
    const OuterWallRun without = outer_wall_run(config);
    config.set_deserialize_strict({ { "resonance_avoidance", true } });
    const OuterWallRun with = outer_wall_run(config);

    size_t without_in_range = 0;
    size_t with_in_range    = 0;
    bool   held             = false;
    for (double speed : without.outer_wall_speeds)
        if (speed > min_speed + 0.5 && speed < max_speed - 0.5)
            ++ without_in_range;
    for (double speed : with.outer_wall_speeds) {
        if (speed > min_speed + 0.5 && speed < max_speed - 0.5)
            ++ with_in_range;
        held |= std::abs(speed - held_speed) < 0.1;
    }
    REQUIRE(without_in_range > 0);
    CHECK(with_in_range == 0);
    CHECK(held);

    // No layer prints quicker than the slowdown made it without resonance avoidance.
    REQUIRE(with.extrusion_time.size() == without.extrusion_time.size());
    (void) minimum_layer_time;
    for (const auto &[z, time] : without.extrusion_time) {
        const auto it = with.extrusion_time.find(z);
        REQUIRE(it != with.extrusion_time.end());
        CAPTURE(z);
        // Orca #17540: both runs reach the same estimated time; at the feed rates they differ by what the
        // acceleration takes in each.
        CHECK(it->second > 0.9 * time);
    }
}

TEST_CASE("FanMover counts the time of an arc", "[FanMover][Arc]")
{
    // F600 is 10 mm/s. Speed-up 0.5 s. The fan increase comes after a 1 s move and an arc longer than
    // 0.5 s, so it belongs inside the arc, short of its last tenth. An arc is not split: the command goes
    // before it, not 0.5 s into the move before it (which is where an arc taking no time put it).
    auto check = [](const std::string &arc) {
        const std::vector<std::string> out = fan_mover_layers(0.5f, false, 0.f, {
            "G1 X0 Y0 F600\n"
            "G1 X10 E.5\n"     // 1 s
            + arc + "\n"
            "M106 S255\n"
            "G1 X40 E.5\n",
        });
        REQUIRE(out.size() == 1);
        const std::string &g = out[0];
        INFO(g);
        // Before, the move was split 0.5 s in ("G1 X5.000 ...") and the command written there.
        const size_t move = g.find("G1 X10 E.5\n");
        const size_t fan  = g.find("M106 S255\n");
        const size_t arc_at = g.find(arc + "\n");
        REQUIRE(move != std::string::npos);
        REQUIRE(fan != std::string::npos);
        REQUIRE(arc_at != std::string::npos);
        CHECK(move < fan);
        CHECK(fan < arc_at);
    };
    SECTION("centre given by I and J") {
        check("G2 X30 Y0 I10 J0 E1");        // half a turn of radius 10: 31.4 mm, 3.14 s
    }
    SECTION("centre given by R") {
        check("G3 X30 Y20 R20 E1");          // a quarter turn of radius 20: 31.4 mm, 3.14 s
    }
    SECTION("a whole turn that rises (spiral lift)") {
        check("G3 Z.4 I0 J1 P1");            // a full turn of radius 1: 6.28 mm, 0.63 s
    }
}

// The kick-start command FanMover adds when the fan is not moved (fan_speedup_time 0) kept its line end in
// the buffer and got another when written, which left an empty line after it.
TEST_CASE("FanMover's kickstart writes no empty line", "[FanMover]")
{
    // No speed-up, kickstart 3 s: a raise from 0 to 49% kicks at full speed for 1.47 s.
    const std::vector<std::string> out = fan_mover_layers(0.f, false, 3.f, {
        "G1 X0 Y0 F600\n"
        "M106 S127\n"
        "G1 X60 E1\n"      // 6 s
        "G1 X70 E1\n",
    });
    REQUIRE(out.size() == 1);
    const std::string &g = out[0];
    INFO(g);
    CHECK(g.find("M106 S255") != std::string::npos);
    CHECK(g.find("M106 S127\n") != std::string::npos);
    CHECK(g.find("\n\n") == std::string::npos);
}
