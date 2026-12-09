// EdgeSlicer, part fan per tool (tool_part_fan_name): on Klipper printers whose tools have their own part fans
// (Sovol M1D: T0 fan0, T1-T6 fan1), every tool change sets the new tool's fan to the part fan speed in force and
// the other fans to 0, right after the T line, as SovolSlicer 2.5.1 writes it:
//   M106 S127
//   T3
//   SET_FAN_SPEED FAN=fan1 SPEED=0.5
//   SET_FAN_SPEED FAN=fan0 SPEED=0
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "test_data.hpp"

#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

std::vector<std::string> gcode_lines(const std::string &gcode)
{
    std::vector<std::string> out;
    std::istringstream       in(gcode);
    std::string              line;
    while (std::getline(in, line)) {
        if (! line.empty() && line.back() == '\r')
            line.pop_back();
        out.push_back(line);
    }
    return out;
}

// Two cubes, the first printed by tool 0 and the second by tool `second_tool`, on a toolchanger with `tools` tools.
std::string slice_two_tools(size_t tools, int second_tool, const std::vector<std::string> &fan_names, const char *flavor)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_extruders(unsigned(tools));
    config.set_num_filaments(unsigned(tools));
    config.option<ConfigOptionFloats>("filament_diameter")->values = std::vector<double>(tools, 1.75);
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = std::vector<double>(tools, 0.4);
    std::vector<std::string> colours;
    for (size_t i = 0; i < tools; ++ i)
        colours.push_back(i % 2 ? "#0000FF" : "#FF0000");
    config.option<ConfigOptionStrings>("filament_colour")->values            = colours;
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.option<ConfigOptionBool>("enable_prime_tower")->value             = false;
    config.option<ConfigOptionStrings>("tool_part_fan_name")->values         = fan_names;
    auto per_tool = [tools](const char *value) {
        std::string out;
        for (size_t i = 0; i < tools; ++ i)
            out += (i ? "," : "") + std::string(value);
        return out;
    };
    config.set_deserialize_strict({
        {"gcode_flavor", flavor},
        {"layer_height", "0.2"},
        {"initial_layer_print_height", "0.2"},
        {"wall_loops", 1},
        {"top_shell_layers", 0},
        {"bottom_shell_layers", 0},
        {"sparse_infill_density", "0%"},
        {"skirt_loops", 0},
        {"brim_type", "no_brim"},
        {"enable_overhang_bridge_fan", per_tool("0")},
        {"fan_min_speed", per_tool("50")},
        {"fan_max_speed", per_tool("50")},
        {"close_fan_the_first_x_layers", per_tool("1")},
        {"full_fan_speed_layer", per_tool("0")},
        {"slow_down_for_layer_cooling", per_tool("0")},
        {"machine_start_gcode", ""},
        {"machine_end_gcode", ""},
    });
    Print print;
    Model model;
    init_print({TestMesh::cube_20x20x20, TestMesh::cube_20x20x20}, print, model, config);
    REQUIRE(model.objects.size() == 2);
    model.objects[1]->volumes.front()->config.set("extruder", second_tool + 1);
    print.apply(model, config);
    return Test::gcode(print);
}

struct ToolChange
{
    int                      tool;
    int                      last_m106; // S of the last M106 before the T line, -1 if none
    std::vector<std::string> after;     // the two lines after the T line
};

// Every T line whose tool differs from the previous T line's (the first T of the print excluded).
std::vector<ToolChange> tool_changes(const std::vector<std::string> &lines)
{
    std::vector<ToolChange> out;
    int                     tool = -1, last_m106 = -1;
    for (size_t i = 0; i < lines.size(); ++ i) {
        const std::string &l = lines[i];
        if (l.rfind("M106 S", 0) == 0)
            last_m106 = std::atoi(l.c_str() + 6);
        else if (l.rfind("M107", 0) == 0)
            last_m106 = 0;
        else if (l.size() >= 2 && l[0] == 'T' && std::isdigit((unsigned char) l[1])) {
            const int t = std::atoi(l.c_str() + 1);
            if (tool >= 0 && t != tool) {
                ToolChange change{t, last_m106, {}};
                for (size_t j = i + 1; j < lines.size() && j <= i + 2; ++ j)
                    change.after.push_back(lines[j]);
                out.push_back(std::move(change));
            }
            tool = t;
        }
    }
    return out;
}

size_t count_set_fan_speed(const std::vector<std::string> &lines)
{
    size_t n = 0;
    for (const std::string &l : lines)
        if (l.rfind("SET_FAN_SPEED FAN=", 0) == 0)
            ++ n;
    return n;
}

// The SPEED value of a SET_FAN_SPEED line, as a percent.
int speed_percent(const std::string &line)
{
    const size_t at = line.find(" SPEED=");
    REQUIRE(at != std::string::npos);
    return int(std::lround(std::atof(line.c_str() + at + 7) * 100.));
}

} // namespace

TEST_CASE("Without tool part fan names no SET_FAN_SPEED is written", "[Cooling][ToolPartFans]")
{
    SECTION("names empty") {
        const auto lines = gcode_lines(slice_two_tools(2, 1, {"", ""}, "klipper"));
        REQUIRE(tool_changes(lines).size() > 2);
        CHECK(count_set_fan_speed(lines) == 0);
    }
    SECTION("one name only") {
        const auto lines = gcode_lines(slice_two_tools(2, 1, {"fan0", "fan0"}, "klipper"));
        REQUIRE(tool_changes(lines).size() > 2);
        CHECK(count_set_fan_speed(lines) == 0);
    }
    SECTION("not Klipper") {
        const auto lines = gcode_lines(slice_two_tools(2, 1, {"fan0", "fan1"}, "marlin2"));
        REQUIRE(tool_changes(lines).size() > 2);
        CHECK(count_set_fan_speed(lines) == 0);
    }
}

TEST_CASE("Each tool change sets the new tool's part fan and stops the others", "[Cooling][ToolPartFans]")
{
    // The M1D layout: tool 0 has fan0, the other tools share fan1. Two tools, or tools 0 and 2 of three.
    const bool three_tools = GENERATE(false, true);
    const auto lines       = three_tools ? gcode_lines(slice_two_tools(3, 2, {"fan0", "fan1", "fan1"}, "klipper")) :
                                           gcode_lines(slice_two_tools(2, 1, {"fan0", "fan1"}, "klipper"));
    const int  second_tool = three_tools ? 2 : 1;
    const auto changes     = tool_changes(lines);
    INFO("three tools: " << three_tools);
    REQUIRE(changes.size() > 2);
    // Two lines per tool change, no others.
    CHECK(count_set_fan_speed(lines) == 2 * changes.size());
    size_t on = 0;
    for (const ToolChange &change : changes) {
        INFO("T" << change.tool << " after M106 S" << change.last_m106);
        REQUIRE(change.after.size() == 2);
        // fan1 first, then fan0, whichever tool takes over.
        REQUIRE(change.after[0].rfind("SET_FAN_SPEED FAN=fan1 SPEED=", 0) == 0);
        REQUIRE(change.after[1].rfind("SET_FAN_SPEED FAN=fan0 SPEED=", 0) == 0);
        const bool left    = change.tool == 0;
        CHECK((change.tool == 0 || change.tool == second_tool));
        const int  active  = speed_percent(change.after[left ? 1 : 0]);
        const int  stopped = speed_percent(change.after[left ? 0 : 1]);
        CHECK(stopped == 0);
        // The active fan runs at the speed of the M106 in force (50 %, M106 S127; off on the first layer).
        REQUIRE(change.last_m106 >= 0);
        CHECK(int(255.5 * active / 100.) == change.last_m106);
        CHECK((active == 0 || active == 50));
        if (active == 50) {
            CHECK(change.after[left ? 1 : 0].substr(change.after[left ? 1 : 0].find(" SPEED=")) == " SPEED=0.5");
            ++ on;
        }
    }
    CHECK(on > 0);
}
