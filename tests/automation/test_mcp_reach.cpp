#include <catch2/catch.hpp>

// Edge, MCP settings reach (2026-12-12): the wx-free rules of settings_get / settings_set targets,
// project_set_settings, settings_page_select and view_set's layer fields (McpReach.hpp).

#include "slic3r/GUI/Mcp/McpReach.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r::GUI::Mcp;

TEST_CASE("settings targets are read by their names", "[McpReach]")
{
    OverrideTarget t = OverrideTarget::Global;
    CHECK(parse_override_target("object", t));
    CHECK(t == OverrideTarget::Object);
    CHECK(parse_override_target("part", t));
    CHECK(t == OverrideTarget::Part);
    CHECK(parse_override_target("height_range", t));
    CHECK(t == OverrideTarget::HeightRange);
    CHECK(parse_override_target("global", t));
    CHECK(t == OverrideTarget::Global);
    CHECK_FALSE(parse_override_target("Object", t));
    CHECK_FALSE(parse_override_target("range", t));
    for (OverrideTarget each : {OverrideTarget::Global, OverrideTarget::Object, OverrideTarget::Part, OverrideTarget::HeightRange}) {
        OverrideTarget back = OverrideTarget::Global;
        CHECK(parse_override_target(override_target_name(each), back));
        CHECK(back == each);
    }
}

TEST_CASE("an object, a part and a height range take the keys their rows offer", "[McpReach]")
{
    // Region settings: all three.
    for (const char* key : {"wall_loops", "sparse_infill_density", "top_shell_layers", "extruder"}) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
        CHECK(override_target_takes(OverrideTarget::Part, key));
        CHECK(override_target_takes(OverrideTarget::HeightRange, key));
    }
    // Object settings: the object only (layer_height also a height range).
    for (const char* key : {"enable_support", "support_type", "brim_type", "brim_fins", "raft_layers"}) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::HeightRange, key));
    }
    CHECK_FALSE(override_target_takes(OverrideTarget::Part, "enable_support"));
    CHECK(override_target_takes(OverrideTarget::Object, "layer_height"));
    CHECK(override_target_takes(OverrideTarget::HeightRange, "layer_height"));
    CHECK_FALSE(override_target_takes(OverrideTarget::Part, "layer_height"));
    // Printer, filament and project keys: none of them, and Global takes nothing by this rule.
    for (const char* key : {"nozzle_diameter", "nozzle_temperature", "wipe_tower_x", "print_host", "no_such_key", ""}) {
        INFO(key);
        CHECK_FALSE(override_target_takes(OverrideTarget::Object, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::Part, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::HeightRange, key));
    }
    CHECK_FALSE(override_target_takes(OverrideTarget::Global, "wall_loops"));
}

TEST_CASE("a height range keeps its layer height", "[McpReach]")
{
    CHECK(override_key_required(OverrideTarget::HeightRange, "layer_height"));
    CHECK_FALSE(override_key_required(OverrideTarget::Object, "layer_height"));
    CHECK_FALSE(override_key_required(OverrideTarget::HeightRange, "wall_loops"));
}

TEST_CASE("the per-plate keys are the prime tower's position", "[McpReach]")
{
    CHECK(plate_position_keys() == std::vector<std::string>{"wipe_tower_x", "wipe_tower_y"});
    CHECK(is_plate_position_key("wipe_tower_x"));
    CHECK(is_plate_position_key("wipe_tower_y"));
    CHECK_FALSE(is_plate_position_key("wipe_tower_z"));
    CHECK_FALSE(is_plate_position_key("prime_tower_width"));
    CHECK_FALSE(is_plate_position_key("curr_bed_type"));
}

TEST_CASE("a settings page is found by its title or label, case and spacing aside", "[McpReach]")
{
    const std::vector<PageName> pages{{"Quality", "Quality"}, {"Strength", "Festigkeit"}, {"Speed", "Speed"}, {"Support", "Support"},
                                      {"Multimaterial", "Multimaterial"}, {"Others", "Others"}};
    CHECK(match_settings_page(pages, "Quality") == 0);
    CHECK(match_settings_page(pages, "support") == 3);
    CHECK(match_settings_page(pages, "SUPPORT") == 3);
    CHECK(match_settings_page(pages, "multi material") == 4);
    CHECK(match_settings_page(pages, "multi_material") == 4);
    CHECK(match_settings_page(pages, "festigkeit") == 1);
    CHECK(match_settings_page(pages, "Strength") == 1);
    CHECK(match_settings_page(pages, "Other") == -1);
    CHECK(match_settings_page(pages, "") == -1);
    CHECK(match_settings_page(pages, "  ") == -1);
    CHECK(match_settings_page({}, "Quality") == -1);
}

namespace {

const std::vector<double> zs{0.2, 0.4, 0.6, 0.8, 1.0};

LayerPick pick(const char* args, LayerSpan current = {0, 4}) { return resolve_layer_request(json::parse(args), zs, current); }

} // namespace

TEST_CASE("view_set's layer fields are told apart", "[McpReach]")
{
    CHECK_FALSE(has_layer_request(json::object()));
    CHECK_FALSE(has_layer_request(json{{"tab", "preview"}, {"zoom", 2}}));
    for (const char* key : {"layer", "layer_range", "layer_z", "layer_z_range"})
        CHECK(has_layer_request(json{{key, 1}}));
    CHECK_FALSE(has_layer_request(json::array()));

    const LayerPick none = pick("{}");
    CHECK_FALSE(none.ok);
    CHECK(none.code == "invalid_argument");
    const LayerPick two = pick(R"({"layer": 2, "layer_z": 0.5})");
    CHECK_FALSE(two.ok);
    CHECK(two.code == "invalid_argument");
    const LayerPick empty = resolve_layer_request(json{{"layer", 1}}, {}, {0, 0});
    CHECK_FALSE(empty.ok);
    CHECK(empty.code == "not_sliced");
}

TEST_CASE("layer and layer_range pick slider positions, 1-based", "[McpReach]")
{
    LayerPick p = pick(R"({"layer": 3})");
    REQUIRE(p.ok);
    CHECK(p.span.first == 0);
    CHECK(p.span.last == 2);
    // The bottom is kept, and lowered to the new top when it was above it.
    p = pick(R"({"layer": 4})", {1, 4});
    REQUIRE(p.ok);
    CHECK(p.span.first == 1);
    CHECK(p.span.last == 3);
    p = pick(R"({"layer": 2})", {3, 4});
    REQUIRE(p.ok);
    CHECK(p.span.first == 1);
    CHECK(p.span.last == 1);

    p = pick(R"({"layer_range": [3, 3]})");
    REQUIRE(p.ok);
    CHECK(p.span.first == 2);
    CHECK(p.span.last == 2);
    p = pick(R"({"layer_range": [1, 5]})");
    REQUIRE(p.ok);
    CHECK(p.span.first == 0);
    CHECK(p.span.last == 4);

    CHECK(pick(R"({"layer": 0})").code == "out_of_range");
    CHECK(pick(R"({"layer": 6})").code == "out_of_range");
    CHECK(pick(R"({"layer": 2.5})").code == "invalid_argument");
    CHECK(pick(R"({"layer": "2"})").code == "invalid_argument");
    CHECK(pick(R"({"layer_range": [4, 2]})").code == "invalid_argument");
    CHECK(pick(R"({"layer_range": [2]})").code == "invalid_argument");
    CHECK(pick(R"({"layer_range": [0, 2]})").code == "out_of_range");
    CHECK(pick(R"({"layer_range": [2, 9]})").code == "out_of_range");
}

TEST_CASE("layer_z and layer_z_range pick the first layer whose top reaches the height", "[McpReach]")
{
    LayerPick p = pick(R"({"layer_z": 0.5})");
    REQUIRE(p.ok);
    CHECK(p.span.last == 2); // 0.6 is the first top at or above 0.5
    p = pick(R"({"layer_z": 0.6})");
    REQUIRE(p.ok);
    CHECK(p.span.last == 2);
    p = pick(R"({"layer_z": 0})");
    REQUIRE(p.ok);
    CHECK(p.span.last == 0);
    p = pick(R"({"layer_z_range": [0.4, 0.4]})");
    REQUIRE(p.ok);
    CHECK(p.span.first == 1);
    CHECK(p.span.last == 1);
    p = pick(R"({"layer_z_range": [0.3, 0.9]})");
    REQUIRE(p.ok);
    CHECK(p.span.first == 1);
    CHECK(p.span.last == 4);

    CHECK(pick(R"({"layer_z": 1.2})").code == "out_of_range");
    CHECK(pick(R"({"layer_z": -1})").code == "invalid_argument");
    CHECK(pick(R"({"layer_z_range": [0.8, 0.4]})").code == "invalid_argument");
    CHECK(pick(R"({"layer_z_range": [0.4, 3]})").code == "out_of_range");
    CHECK(pick(R"({"layer_z_range": "0.4"})").code == "invalid_argument");
}
