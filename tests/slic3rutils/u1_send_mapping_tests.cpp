#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/GUI/RemoteSend.hpp"
#include "slic3r/GUI/SnapmakerLan.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;
using json = nlohmann::json;

namespace {

SnapmakerLan::FileFilament filament(int index, const std::string& color)
{
    SnapmakerLan::FileFilament f;
    f.index = index;
    f.color = color;
    f.type  = "PLA";
    return f;
}

SnapmakerLan::Toolhead head(int index, const std::string& color, bool loaded = true)
{
    SnapmakerLan::Toolhead t;
    t.index  = index;
    t.type   = "PLA";
    t.color  = color;
    t.loaded = loaded;
    return t;
}

const char* RED   = "#D93A2B";
const char* WHITE = "#F5F5F5";

} // namespace

// Two filaments put on each other's tool (filament_nozzle_assignment = 2,1): the G-code's T0 is filament 2
// and its T1 filament 1 (GCodeProcessorResult::output_tool_filaments = { 1, 0 }).
TEST_CASE("U1 send: the extruder map names the G-code's tools when filaments moved to other tools", "[SnapmakerLan][U1Mapping]")
{
    const std::vector<int> tool_filaments = { 1, 0, 2, 3 };
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 0) == 1);
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 1) == 0);
    CHECK(GcodeArchive::gcode_tool_of(tool_filaments, 2) == -1); // its own number
    CHECK(GcodeArchive::gcode_tool_of({}, 1) == -1);             // nothing moved

    std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE) };
    for (auto& f : fils) f.tool = GcodeArchive::gcode_tool_of(tool_filaments, f.index);
    // Red is loaded on toolhead 1, white on toolhead 3.
    const std::vector<SnapmakerLan::Toolhead> heads = { head(0, RED), head(1, "#0000FF"), head(2, WHITE), head(3, "", false) };
    const std::vector<int>                    byfil = SnapmakerLan::auto_match(fils, heads);
    CHECK(byfil == std::vector<int>{ 0, 2 }); // the phone's mapping stays by project filament
    const std::vector<int> bytool = SnapmakerLan::gcode_mapping(fils, byfil);
    CHECK(bytool == std::vector<int>{ 2, 0 }); // T0 is the white filament, T1 the red one
    CHECK(SnapmakerLan::mapping_script(bytool).find("SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=0 MAP_EXTRUDER=2\n"
                                                    "SET_PRINT_EXTRUDER_MAP CONFIG_EXTRUDER=1 MAP_EXTRUDER=0\n") == 0);
}

TEST_CASE("U1 send: a filament moved to a tool past the filament count", "[SnapmakerLan][U1Mapping]")
{
    std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE) };
    fils[0].tool = 3;
    CHECK(SnapmakerLan::gcode_mapping(fils, { 2, 1 }) == std::vector<int>{ -1, 1, -1, 2 });
}

TEST_CASE("U1 send: without moved filaments the mapping is unchanged", "[SnapmakerLan][U1Mapping]")
{
    const std::vector<SnapmakerLan::FileFilament> fils = { filament(0, RED), filament(1, WHITE), filament(2, RED) };
    CHECK(SnapmakerLan::gcode_mapping(fils, { 1, -1, 0 }) == std::vector<int>{ 1, -1, 0 });
    CHECK(SnapmakerLan::gcode_mapping(fils, {}).empty());
}

TEST_CASE("U1 reprint: the archive keeps the tool a filament moved to, and only then", "[SnapmakerLan][U1Mapping]")
{
    GcodeArchive::Meta m;
    m.filaments = { { 0, "PLA", RED, 5.0, 1 }, { 1, "PLA", WHITE, 6.0, 0 }, { 2, "PLA", RED, 1.0 } };
    const json side = GcodeArchive::sidecar_json(m);
    CHECK(side["filaments"][0]["tool"] == 1);
    CHECK(side["filaments"][1]["tool"] == 0);
    CHECK_FALSE(side["filaments"][2].contains("tool"));

    const std::vector<SnapmakerLan::FileFilament> fils = RemoteSend::file_filaments_of_record(side);
    REQUIRE(fils.size() == 3);
    CHECK(SnapmakerLan::gcode_mapping(fils, { 0, 2, 3 }) == std::vector<int>{ 2, 0, 3 });
}
