// EdgeSlicer Bed leveling tool: slices with the real Snapmaker U1 start G-code. Auto writes the start G-code main
// wrote; an explicit tool cleans that nozzle, homes Z and probes the bed with it, then switches to the first tool
// before the purge line.
#include <catch2/catch.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/libslic3r.h"

#include "test_data.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <string>
#include <vector>

using namespace Slic3r;

namespace {

const char *const U1_PROFILE = "Snapmaker U1 (0.4 nozzle).json";

// machine_start_gcode of the shipped U1 profile, JSON-unescaped only: what the preset loader hands to
// ConfigOptionString::deserialize (set_deserialize_strict below does the same).
std::string read_u1_start_gcode()
{
    const boost::filesystem::path preset = boost::filesystem::path(TEST_DATA_DIR).parent_path().parent_path() / "resources" /
                                           "profiles" / "Snapmaker" / "machine" / U1_PROFILE;
    if (!boost::filesystem::exists(preset))
        return std::string();
    boost::nowide::ifstream ifs(preset.string(), std::ios::binary);
    const std::string body((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    const std::string key = "\"machine_start_gcode\"";
    const size_t      k   = body.find(key);
    if (k == std::string::npos)
        return std::string();
    const size_t q = body.find('"', body.find(':', k + key.size()));
    std::string  out;
    for (size_t i = q + 1; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '\\' && i + 1 < body.size()) {
            const char n = body[++i];
            if (n == 'n')
                out.push_back('\n');
            else if (n == 't')
                out.push_back('\t');
            else if (n == 'r')
                out.push_back('\r');
            else
                out.push_back(n);
        } else if (c == '"')
            break;
        else
            out.push_back(c);
    }
    return out;
}

void replace_all(std::string &s, const std::string &from, const std::string &to)
{
    for (size_t pos = s.find(from); pos != std::string::npos; pos = s.find(from, pos + to.size()))
        s.replace(pos, from.size(), to);
}

// The start G-code as main had it: the placeholders back to initial_extruder and the switch-back block left out.
std::string main_start_gcode(std::string templ)
{
    const size_t begin = templ.find("{if bed_leveling_extruder != initial_extruder}");
    const size_t end   = templ.find("{endif}", begin);
    REQUIRE(begin != std::string::npos);
    REQUIRE(end != std::string::npos);
    templ.erase(begin, end + 7 - begin);
    replace_all(templ, "{bed_leveling_extruder}", "{initial_extruder}");
    replace_all(templ, "bed_leveling_nozzle_temperature", "nozzle_temperature[initial_extruder]");
    REQUIRE(templ.find("bed_leveling") == std::string::npos);
    return templ;
}

// Four 0.4 tools like the U1, `filaments` filaments with their own temperatures.
DynamicPrintConfig u1_config(const std::string &start_gcode, unsigned int filaments, int bed_leveling_tool)
{
    static const int print_temps[] = { 200, 210, 220, 230 };
    std::string      temps, first_temps, colours;
    for (unsigned int i = 0; i < filaments; ++i) {
        temps += (i ? "," : "") + std::to_string(print_temps[i]);
        first_temps += (i ? "," : "") + std::to_string(print_temps[i] + 5);
        colours += (i ? ";" : "") + std::string(i % 2 ? "#00FF00" : "#FF0000");
    }
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(filaments);
    config.set_deserialize_strict({
        { "nozzle_diameter", "0.4,0.4,0.4,0.4" },
        { "single_extruder_multi_material", "0" },
        { "gcode_flavor", "klipper" },
        { "enable_prime_tower", "0" },
        { "nozzle_temperature", temps },
        { "nozzle_temperature_initial_layer", first_temps },
        { "filament_colour", colours },
        { "layer_change_gcode", "G92 E0" },
        { "machine_start_gcode", start_gcode },
        { "bed_leveling_tool", std::to_string(bed_leveling_tool) },
    });
    return config;
}

std::string slice_cube(const DynamicPrintConfig &config) { return Slic3r::Test::slice({ TriangleMesh(make_cube(20., 20., 20.)) }, config); }

// The G-code up to the config block (the block lists machine_start_gcode itself and bed_leveling_tool).
std::string before_config_block(const std::string &gcode)
{
    const size_t pos = gcode.find("; CONFIG_BLOCK_START");
    return pos == std::string::npos ? gcode : gcode.substr(0, pos);
}

// The lines of the start G-code: from PRINT_START to the end of the purge line section.
std::vector<std::string> start_lines(const std::string &gcode)
{
    std::vector<std::string> out;
    const size_t             begin = gcode.find("\nPRINT_START");
    const size_t             end   = gcode.find("G1 X185 E15 F360", begin);
    if (begin == std::string::npos || end == std::string::npos)
        return out;
    std::string line;
    for (size_t i = begin + 1; i < end; ++i) {
        if (gcode[i] == '\n') {
            while (!line.empty() && (line.back() == ' ' || line.back() == '\r'))
                line.pop_back();
            if (!line.empty())
                out.push_back(line);
            line.clear();
        } else
            line.push_back(gcode[i]);
    }
    return out;
}

size_t index_of(const std::vector<std::string> &lines, const std::string &line, size_t from = 0)
{
    for (size_t i = from; i < lines.size(); ++i)
        if (lines[i] == line)
            return i;
    return std::string::npos;
}

size_t index_starting(const std::vector<std::string> &lines, const std::string &prefix, size_t from = 0)
{
    for (size_t i = from; i < lines.size(); ++i)
        if (lines[i].rfind(prefix, 0) == 0)
            return i;
    return std::string::npos;
}

} // namespace

TEST_CASE("Bed leveling tool Auto: the U1 start G-code writes what main wrote", "[BedLevelingTool][GCode]")
{
    const std::string templ = read_u1_start_gcode();
    REQUIRE(templ.find("bed_leveling_extruder") != std::string::npos);
    for (unsigned int filaments : { 1u, 4u }) {
        INFO(filaments << " filaments");
        const std::string now    = before_config_block(slice_cube(u1_config(templ, filaments, 0)));
        const std::string before = before_config_block(slice_cube(u1_config(main_start_gcode(templ), filaments, 0)));
        REQUIRE(now.find("BED_MESH_CALIBRATE") != std::string::npos);
        CHECK(now == before);
        CHECK(now.find("bed leveling tool -> first print tool") == std::string::npos);
    }
}

TEST_CASE("Bed leveling tool 2 on a U1: tool 2 is cleaned, homes Z and levels, then the print switches to tool 1",
          "[BedLevelingTool][GCode]")
{
    const std::string              templ = read_u1_start_gcode();
    const std::vector<std::string> lines = start_lines(slice_cube(u1_config(templ, 4, 2)));
    REQUIRE_FALSE(lines.empty());

    // Tool 1 (T0) still gets its pre-extrude.
    const size_t preextrude = index_of(lines, "SM_PRINT_PREEXTRUDE_FILAMENT INDEX=0");
    REQUIRE(preextrude != std::string::npos);
    CHECK(index_of(lines, "M109 T0 S200") < preextrude);

    // Rough home with tool 2 (T1), heated from its own filament (210 - 90).
    const size_t rough = index_starting(lines, ";===== 粗回零");
    REQUIRE(rough != std::string::npos);
    REQUIRE(rough + 1 < lines.size());
    CHECK(lines[rough + 1] == "T1");
    const size_t rough_heat = index_of(lines, "M109 T1 S120", rough);
    REQUIRE(rough_heat != std::string::npos);
    CHECK(index_of(lines, "ROUGHLY_CLEAN_NOZZLE_WITH_DISCARD", rough_heat) == rough_heat + 1);
    const size_t home_rough = index_of(lines, "G28 Z I140 J140", rough_heat);
    CHECK(home_rough != std::string::npos);

    // Deep clean and fine home at tool 2's temperatures; no tool change in between.
    const size_t deep = index_of(lines, "M109 S160", home_rough);
    CHECK(deep != std::string::npos);
    const size_t fine = index_of(lines, "M109 S120", deep);
    CHECK(fine != std::string::npos);
    const size_t mesh = index_starting(lines, "BED_MESH_CALIBRATE", fine);
    REQUIRE(mesh != std::string::npos);
    for (size_t i = rough + 2; i < mesh; ++i) {
        INFO(lines[i]);
        CHECK_FALSE((lines[i].size() == 2 && lines[i][0] == 'T'));
    }

    // Then back to tool 1 (T0) at its first-layer temperature, tool 2 off, before the purge line.
    const size_t sw = index_starting(lines, ";===== bed leveling tool -> first print tool", mesh);
    REQUIRE(sw != std::string::npos);
    REQUIRE(sw + 4 < lines.size());
    CHECK(lines[sw + 1] == "M104 T0 S205");
    CHECK(lines[sw + 2] == "T0");
    CHECK(lines[sw + 3] == "M104 T1 S0");
    CHECK(lines[sw + 4] == "M109 T0 S205");
    const size_t purge = index_starting(lines, ";===== 画起始线", sw);
    CHECK(purge != std::string::npos);
}

TEST_CASE("Bed leveling tool 4 with two filaments: tool 4 levels at the first tool's temperature", "[BedLevelingTool][GCode]")
{
    const std::vector<std::string> lines = start_lines(slice_cube(u1_config(read_u1_start_gcode(), 2, 4)));
    REQUIRE_FALSE(lines.empty());
    const size_t rough = index_starting(lines, ";===== 粗回零");
    REQUIRE(rough != std::string::npos);
    CHECK(lines[rough + 1] == "T3");
    CHECK(index_of(lines, "M109 T3 S110", rough) != std::string::npos);
    const size_t sw = index_starting(lines, ";===== bed leveling tool -> first print tool", rough);
    REQUIRE(sw != std::string::npos);
    CHECK(lines[sw + 2] == "T0");
    CHECK(lines[sw + 3] == "M104 T3 S0");
}

TEST_CASE("Bed leveling tool past the printer's tools: Auto", "[BedLevelingTool][GCode]")
{
    const std::string templ = read_u1_start_gcode();
    const std::string over  = before_config_block(slice_cube(u1_config(templ, 4, 7)));
    const std::string autov = before_config_block(slice_cube(u1_config(templ, 4, 0)));
    CHECK(over.find("bed leveling tool -> first print tool") == std::string::npos);
    CHECK(over == autov);
}
