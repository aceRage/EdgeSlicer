#include <catch2/catch.hpp>

#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/GUI/SnapmakerLan.hpp"

using namespace Slic3r::GUI;
using json = nlohmann::json;

namespace {

// What sw_GetFileFilamentMapping answers for a red and a white filament, by project filament.
json answer()
{
    return json::parse(R"({
        "filament_color": [14236203, 16119285], "filament_color_rgba": ["#D93A2B", "#F5F5F5"],
        "filament_color_multi": [{"colors": ["D93A2B"], "mode": 0, "nums": 1}, {"colors": ["F5F5F5"], "mode": 0, "nums": 1}],
        "filament_type": ["PLA", "PETG"], "filament_volume_type": ["high_flow", "standard"], "filament_weight": [6.5, 7.25], "filament_used_mm": [2193.2, 2238.8],
        "filament_weight_total": 13.75, "nozzle_info": ["0.4", "0.6", "0.4", "0.4"], "nozzle_diameters": ["0.4", "0.6", "0.4", "0.4"],
        "filament_extruder_map": {"0": "2", "1": "0"}, "filename": "a.gcode"})");
}

} // namespace

TEST_CASE("Device page: two swapped filaments are listed by the G-code's tools", "[SnapmakerLan][U1Page]")
{
    json a = answer();
    SnapmakerLan::filament_answer_by_tool(a, { 1, 0 }); // T0 prints filament 2, T1 filament 1
    CHECK(a["filament_color_rgba"] == json({ "#F5F5F5", "#D93A2B" }));
    CHECK(a["filament_color"] == json({ 16119285, 14236203 }));
    CHECK(a["filament_color_multi"][0]["colors"][0] == "F5F5F5");
    CHECK(a["filament_type"] == json({ "PETG", "PLA" }));
    CHECK(a["filament_volume_type"] == json({ "standard", "high_flow" }));
    CHECK(a["filament_weight"] == json({ 7.25, 6.5 }));
    CHECK(a["filament_used_mm"] == json({ 2238.8, 2193.2 }));
    CHECK(a["filament_extruder_map"] == json({ { "0", "0" }, { "1", "2" } })); // red (T1) was put on toolhead 3
    // By tool already, or about the whole file.
    CHECK(a["nozzle_info"] == answer()["nozzle_info"]);
    CHECK(a["nozzle_diameters"] == answer()["nozzle_diameters"]);
    CHECK(a["filament_weight_total"] == 13.75);
    CHECK(a["filename"] == "a.gcode");
}

TEST_CASE("Device page: a filament on a tool past the filament count leaves an unused row", "[SnapmakerLan][U1Page]")
{
    json a = answer();
    SnapmakerLan::filament_answer_by_tool(a, { -1, 1, -1, 0 }); // filament 1 on T3, filament 2 on T1
    CHECK(a["filament_weight"] == json({ 0.0, 7.25, 0.0, 6.5 }));
    CHECK(a["filament_used_mm"] == json({ 0.0, 2238.8, 0.0, 2193.2 }));
    CHECK(a["filament_color_rgba"][1] == "#F5F5F5");
    CHECK(a["filament_color_rgba"][3] == "#D93A2B");
    CHECK(a["filament_type"].size() == 4);
    CHECK(a["filament_extruder_map"] == json({ { "1", "0" }, { "3", "2" } }));
}

TEST_CASE("Device page: two filaments on one tool both ask for its nozzle", "[SnapmakerLan][U1Page]")
{
    json a = answer();
    SnapmakerLan::nozzle_answer_by_filament(a, { 1, 1 });
    CHECK(a["nozzle_info"] == json({ "0.6", "0.6", "0.4", "0.4" }));
    CHECK(a["nozzle_diameters"] == json({ "0.6", "0.6", "0.4", "0.4" }));
    CHECK(a["filament_color_rgba"] == answer()["filament_color_rgba"]);
    // A fifth filament gets a row of its own.
    a = answer();
    SnapmakerLan::nozzle_answer_by_filament(a, { 0, 0, 2, 3, 1 });
    CHECK(a["nozzle_info"] == json({ "0.4", "0.4", "0.4", "0.4", "0.6" }));
    a = answer();
    SnapmakerLan::nozzle_answer_by_filament(a, {});
    CHECK(a.dump() == answer().dump());
}

TEST_CASE("Device page: with no filament moved the answer is untouched", "[SnapmakerLan][U1Page]")
{
    json a = answer();
    SnapmakerLan::filament_answer_by_tool(a, {});
    CHECK(a.dump() == answer().dump());
    json empty = json::object();
    SnapmakerLan::filament_answer_by_tool(empty, { 1, 0 });
    CHECK(empty == json::object());
}
