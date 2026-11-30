// EdgeSlicer Bed leveling tool: the printer setting bed_leveling_tool (0 = Auto, N = tool N) resolved to the start
// G-code placeholders bed_leveling_extruder and bed_leveling_nozzle_temperature (GCode.cpp, _do_export).
#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/PlaceholderParser.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <algorithm>
#include <vector>

using namespace Slic3r;

TEST_CASE("Bed leveling tool: Auto is the first tool the print uses", "[BedLevelingTool]")
{
    bool out_of_range = true;
    CHECK(resolve_bed_leveling_extruder(0, 4, 0, &out_of_range) == 0);
    CHECK_FALSE(out_of_range);
    CHECK(resolve_bed_leveling_extruder(0, 4, 2, &out_of_range) == 2);
    CHECK_FALSE(out_of_range);
    // A single-tool printer.
    CHECK(resolve_bed_leveling_extruder(0, 1, 0, &out_of_range) == 0);
    CHECK_FALSE(out_of_range);
}

TEST_CASE("Bed leveling tool: an explicit tool is that tool, zero-based", "[BedLevelingTool]")
{
    bool out_of_range = true;
    for (int tool = 1; tool <= 4; ++tool) {
        INFO("tool " << tool);
        CHECK(resolve_bed_leveling_extruder(tool, 4, 0, &out_of_range) == tool - 1);
        CHECK_FALSE(out_of_range);
        // The first tool the print uses does not matter.
        CHECK(resolve_bed_leveling_extruder(tool, 4, 3, &out_of_range) == tool - 1);
        CHECK_FALSE(out_of_range);
    }
    // Leaving out the flag is fine.
    CHECK(resolve_bed_leveling_extruder(2, 4, 0) == 1);
}

TEST_CASE("Bed leveling tool: a tool the printer does not have falls back to Auto", "[BedLevelingTool]")
{
    bool out_of_range = false;
    CHECK(resolve_bed_leveling_extruder(5, 4, 1, &out_of_range) == 1);
    CHECK(out_of_range);
    out_of_range = false;
    CHECK(resolve_bed_leveling_extruder(2, 1, 0, &out_of_range) == 0);
    CHECK(out_of_range);
    out_of_range = false;
    CHECK(resolve_bed_leveling_extruder(-1, 4, 2, &out_of_range) == 2);
    CHECK(out_of_range);
}

TEST_CASE("Bed leveling tool: the nozzle temperature of the leveling tool's filament", "[BedLevelingTool]")
{
    const std::vector<int> temps{ 200, 210, 220, 230 };
    CHECK(bed_leveling_nozzle_temperature(temps, 0, 0) == 200);
    CHECK(bed_leveling_nozzle_temperature(temps, 2, 0) == 220);
    CHECK(bed_leveling_nozzle_temperature(temps, 3, 1) == 230);
    // No filament for the leveling tool: the first tool's.
    const std::vector<int> two{ 200, 210 };
    CHECK(bed_leveling_nozzle_temperature(two, 3, 1) == 210);
    // Read as the placeholder parser reads nozzle_temperature[initial_extruder] past the list: entry 0.
    CHECK(bed_leveling_nozzle_temperature(two, 3, 3) == 200);
    CHECK(bed_leveling_nozzle_temperature(two, 3, 2) == 200);
    CHECK(bed_leveling_nozzle_temperature({}, 0, 0) == 0);
}

TEST_CASE("Bed leveling tool: Auto reads exactly what nozzle_temperature[initial_extruder] reads", "[BedLevelingTool]")
{
    // The U1 start G-code moved from nozzle_temperature[initial_extruder] to bed_leveling_nozzle_temperature; with
    // Auto the two must expand the same, also when initial_extruder is past the filament list.
    const std::vector<int> temps{ 215, 225 };
    for (int initial = 0; initial < 4; ++initial) {
        INFO("initial_extruder " << initial);
        PlaceholderParser parser;
        parser.set("nozzle_temperature", new ConfigOptionInts(temps));
        parser.set("initial_extruder", initial);
        const int leveling = resolve_bed_leveling_extruder(0, 4, initial);
        parser.set("bed_leveling_extruder", leveling);
        parser.set("bed_leveling_nozzle_temperature", bed_leveling_nozzle_temperature(temps, leveling, initial));
        const std::string before = parser.process("T{initial_extruder} S{nozzle_temperature[initial_extruder] - 90}");
        const std::string after  = parser.process("T{bed_leveling_extruder} S{bed_leveling_nozzle_temperature - 90}");
        CHECK(after == before);
        CHECK(parser.process("{if bed_leveling_extruder != initial_extruder}SWITCH{endif}").empty());
    }
}

TEST_CASE("Bed leveling tool: the setting and the placeholders are defined", "[BedLevelingTool][Config]")
{
    const ConfigOptionDef *def = print_config_def.get("bed_leveling_tool");
    REQUIRE(def != nullptr);
    CHECK(def->type == coInt);
    CHECK(def->default_value->getInt() == 0);
    CHECK(custom_gcode_specific_config_def.has("bed_leveling_extruder"));
    CHECK(custom_gcode_specific_config_def.has("bed_leveling_nozzle_temperature"));
    const auto &start = custom_gcode_specific_placeholders().at("machine_start_gcode");
    CHECK(std::find(start.begin(), start.end(), "bed_leveling_extruder") != start.end());
    // A printer setting, saved with the printer preset.
    const auto &printer_options = Preset::printer_options();
    CHECK(std::find(printer_options.begin(), printer_options.end(), "bed_leveling_tool") != printer_options.end());
}
