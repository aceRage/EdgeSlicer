// EdgeSlicer Bed leveling tool: the printer setting bed_leveling_tool (0 = Auto, N = tool N) resolved to the start
// G-code placeholders bed_leveling_extruder and bed_leveling_nozzle_temperature (GCode.cpp, _do_export).
#include <catch2/catch.hpp>

#include "libslic3r/Config.hpp"
#include "libslic3r/GCode.hpp"
#include "libslic3r/GCode/BedLevelingTool.hpp"
#include "libslic3r/PlaceholderParser.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <vector>

using namespace Slic3r;

namespace {

boost::filesystem::path repo_root() { return boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path(); }

std::string read_file(const boost::filesystem::path &path)
{
    boost::nowide::ifstream ifs(path.string(), std::ios::binary);
    std::string             body((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    body.erase(std::remove(body.begin(), body.end(), '\r'), body.end());
    return body;
}

// machine_start_gcode of a shipped Snapmaker U1 machine profile, as the preset loader decodes it (JSON string, then
// ConfigOptionString::deserialize).
std::string u1_start_gcode(const char *profile)
{
    const std::string body = read_file(repo_root() / "resources" / "profiles" / "Snapmaker" / "machine" / profile);
    const std::string key  = "\"machine_start_gcode\"";
    const size_t      k    = body.find(key);
    if (k == std::string::npos)
        return std::string();
    const size_t q = body.find('"', body.find(':', k + key.size()));
    std::string  json;
    for (size_t i = q + 1; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '\\' && i + 1 < body.size()) {
            const char n = body[++i];
            json.push_back(n == 'n' ? '\n' : n == 't' ? '\t' : n);
        } else if (c == '"')
            break;
        else
            json.push_back(c);
    }
    ConfigOptionString opt;
    opt.deserialize(json);
    return opt.value;
}

void replace_once(std::string &s, const std::string &from, const std::string &to)
{
    const size_t pos = s.find(from);
    REQUIRE(pos != std::string::npos);
    s.replace(pos, from.size(), to);
}

// The pre-#1273 form of a shipped U1 start G-code: the placeholders back to initial_extruder, no switch-back block.
std::string pre_1273(std::string s)
{
    const size_t begin = s.find("{if bed_leveling_extruder != initial_extruder}");
    REQUIRE(begin != std::string::npos);
    const size_t end = s.find("{endif}", begin);
    REQUIRE(end != std::string::npos);
    s.erase(begin, end + 7 - begin);
    for (size_t pos; (pos = s.find("{bed_leveling_extruder}")) != std::string::npos;)
        s.replace(pos, 23, "{initial_extruder}");
    for (size_t pos; (pos = s.find("bed_leveling_nozzle_temperature")) != std::string::npos;)
        s.replace(pos, 31, "nozzle_temperature[initial_extruder]");
    REQUIRE(s.find("bed_leveling") == std::string::npos);
    return s;
}

} // namespace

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

TEST_CASE("Bed leveling tool: the warning condition (a tool picked, start G-code without the placeholder)", "[BedLevelingTool]")
{
    const std::string with    = "T{bed_leveling_extruder}\nBED_MESH_CALIBRATE\n";
    const std::string without = "T{initial_extruder}\nBED_MESH_CALIBRATE\n";
    CHECK_FALSE(BedLevelingTool::setting_ignored(0, without));
    CHECK_FALSE(BedLevelingTool::setting_ignored(0, with));
    CHECK(BedLevelingTool::setting_ignored(2, without));
    CHECK_FALSE(BedLevelingTool::setting_ignored(2, with));
    CHECK(BedLevelingTool::setting_ignored(4, std::string()));
    // Every shipped U1 start G-code reads it.
    for (const char *profile : { "Snapmaker U1 (0.2 nozzle).json", "Snapmaker U1 (0.4 nozzle).json", "Snapmaker U1 (0.4+0.6 nozzle).json",
                                 "Snapmaker U1 (0.6 nozzle).json", "Snapmaker U1 (0.8 nozzle).json" }) {
        INFO(profile);
        const std::string start = u1_start_gcode(profile);
        REQUIRE_FALSE(start.empty());
        CHECK_FALSE(BedLevelingTool::setting_ignored(2, start));
    }
}

TEST_CASE("Bed leveling tool: a pre-#1273 stock U1 start G-code is updated to the parent's", "[BedLevelingTool]")
{
    for (const char *profile : { "Snapmaker U1 (0.2 nozzle).json", "Snapmaker U1 (0.4 nozzle).json", "Snapmaker U1 (0.8 nozzle).json" }) {
        INFO(profile);
        const std::string parent = u1_start_gcode(profile);
        const std::string old    = pre_1273(parent);
        CHECK(BedLevelingTool::setting_ignored(2, old));
        const std::optional<std::string> updated = BedLevelingTool::update_start_gcode_blocks(old, parent);
        REQUIRE(updated.has_value());
        CHECK(*updated == parent);
    }
}

TEST_CASE("Bed leveling tool: user edits outside the leveling blocks are kept", "[BedLevelingTool]")
{
    const std::string parent = u1_start_gcode("Snapmaker U1 (0.4 nozzle).json");
    std::string       old    = pre_1273(parent);
    old = "; my start\n" + old + "\nSET_VELOCITY_LIMIT SQUARE_CORNER_VELOCITY=3";
    replace_once(old, "G28 X Y\n", "G28 X Y ; mine\n");
    std::string expected = "; my start\n" + parent + "\nSET_VELOCITY_LIMIT SQUARE_CORNER_VELOCITY=3";
    replace_once(expected, "G28 X Y\n", "G28 X Y ; mine\n");

    const std::optional<std::string> updated = BedLevelingTool::update_start_gcode_blocks(old, parent);
    REQUIRE(updated.has_value());
    CHECK(*updated == expected);
}

TEST_CASE("Bed leveling tool: leveling blocks that differ from stock are not patched", "[BedLevelingTool]")
{
    const std::string parent = u1_start_gcode("Snapmaker U1 (0.4 nozzle).json");
    const std::string old    = pre_1273(parent);
    SECTION("rough home on a fixed tool")
    {
        std::string edited = old;
        replace_once(edited, "=================\nT{initial_extruder}\nM106 S255", "=================\nT0\nM106 S255");
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(edited, parent).has_value());
    }
    SECTION("deep clean at another temperature")
    {
        std::string edited = old;
        replace_once(edited, "M109 S{nozzle_temperature[initial_extruder] - 50}", "M109 S{nozzle_temperature[initial_extruder] - 40}");
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(edited, parent).has_value());
    }
    SECTION("no purge line header")
    {
        std::string edited = old;
        replace_once(edited, ";===== \xE7\x94\xBB\xE8\xB5\xB7\xE5\xA7\x8B\xE7\xBA\xBF =================", "; purge");
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(edited, parent).has_value());
    }
    SECTION("a block twice")
    {
        const std::string edited = old + "\nM109 S{nozzle_temperature[initial_extruder] - 50}\nROUGHLY_CLEAN_NOZZLE\n";
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(edited, parent).has_value());
    }
    SECTION("a parent without the placeholder")
    {
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(old, old).has_value());
    }
    SECTION("already using the placeholder")
    {
        CHECK_FALSE(BedLevelingTool::update_start_gcode_blocks(parent, parent).has_value());
    }
}

TEST_CASE("Bed leveling tool: the owner's U1 copy (older custom start G-code) is patched to use the placeholder", "[BedLevelingTool]")
{
    // machine_start_gcode of "Snapmaker U1 (0.4 nozzle) - Copy" from the owner's hand-test project: an older Snapmaker
    // start G-code (no chamber or pre-extrude steps) with which bed_leveling_tool = 2 still leveled on T0.
    const std::string copy   = read_file(repo_root() / "tests" / "data" / "bed_leveling_tool" / "u1_copy_start_gcode.txt");
    const std::string parent = u1_start_gcode("Snapmaker U1 (0.4 nozzle).json");
    REQUIRE_FALSE(copy.empty());
    CHECK(BedLevelingTool::setting_ignored(2, copy));

    const std::optional<std::string> updated = BedLevelingTool::update_start_gcode_blocks(copy, parent);
    REQUIRE(updated.has_value());
    CHECK_FALSE(BedLevelingTool::setting_ignored(2, *updated));
    // The owner's own lines stay.
    CHECK(updated->find("SET_VELOCITY_LIMIT SQUARE_CORNER_VELOCITY=3") != std::string::npos);
    CHECK(updated->find("{if bed_leveling_extruder != initial_extruder}") != std::string::npos);
    // Back to the old text when the placeholders are read as Auto: nothing else moved.
    CHECK(pre_1273(*updated) == copy);

    // Expanded with tool 2 picked: tool 2 homes, then the switch back to tool 1.
    PlaceholderParser parser;
    parser.apply_config(DynamicPrintConfig::full_print_config());
    parser.set("initial_extruder", 0);
    parser.set("bed_leveling_extruder", 1);
    parser.set("bed_leveling_nozzle_temperature", 220);
    parser.set("nozzle_temperature", new ConfigOptionInts({ 220, 220, 220, 220 }));
    parser.set("nozzle_temperature_initial_layer", new ConfigOptionInts({ 225, 225, 225, 225 }));
    parser.set("bed_temperature_initial_layer_single", 60);
    parser.set("total_layer_count", 10);
    parser.set("curr_bed_type", "Textured PEI Plate");
    const std::string out = parser.process(*updated);
    const size_t rough = out.find("=================\nT1\nM106 S255");
    const size_t mesh  = out.find("BED_MESH_CALIBRATE", rough);
    const size_t back  = out.find("M104 T0 S225\nT0\nM104 T1 S0\nM109 T0 S225\n", mesh);
    CHECK(rough != std::string::npos);
    CHECK(out.find("M109 T1 S130\nROUGHLY_CLEAN_NOZZLE_WITH_DISCARD") != std::string::npos);
    CHECK(mesh != std::string::npos);
    CHECK(back != std::string::npos);
}
