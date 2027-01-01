#include <catch2/catch.hpp>

// Edge, MCP settings reach (2026-12-12): the wx-free rules of settings_get / settings_set targets,
// project_set_settings, settings_page_select and view_set's layer fields (McpReach.hpp). Which keys a target takes
// (override_target_takes) reads the print config and is tested in slic3rutils_tests (mcp_reach_tools_tests.cpp).

#include "slic3r/GUI/Mcp/McpReach.hpp"

#include <nlohmann/json.hpp>

#include <limits>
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

TEST_CASE("a height range keeps its layer height", "[McpReach]")
{
    CHECK(override_key_required(OverrideTarget::HeightRange, "layer_height"));
    CHECK_FALSE(override_key_required(OverrideTarget::Object, "layer_height"));
    CHECK_FALSE(override_key_required(OverrideTarget::HeightRange, "wall_loops"));
}

TEST_CASE("a list with one value per extruder or flow type is never shortened", "[McpReach]")
{
    const std::string why = short_list_refusal("outer_wall_speed", 2, 1, "200,300");
    CHECK(why.find("outer_wall_speed holds 2 values") != std::string::npos);
    CHECK(why.find("now 200,300") != std::string::npos);
    CHECK(why.find("1 was given") != std::string::npos);
    CHECK(why.find("give all 2 as a list") != std::string::npos);
    CHECK(short_list_refusal("nozzle_diameter", 4, 2, "0.4,0.4,0.4,0.4").find("2 were given") != std::string::npos);
    CHECK_FALSE(short_list_refusal("outer_wall_speed", 2, 0, "200,300").empty());
    CHECK(short_list_refusal("outer_wall_speed", 2, 2, "200,300").empty());
    CHECK(short_list_refusal("outer_wall_speed", 1, 1, "200").empty());
    CHECK(short_list_refusal("outer_wall_speed", 1, 2, "200").empty()); // longer is the caller's business, as before
    CHECK(short_list_refusal("outer_wall_speed", 0, 0, "").empty());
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

TEST_CASE("a plate's own filament map is checked before it is set", "[McpReach]")
{
    using V = std::vector<double>;
    using I = std::vector<int>;
    const V both{2, 1};
    SECTION("a map alone is a manual one")
    {
        const PlateMapRequest r = resolve_plate_map("", &both, {}, 2, 2);
        CHECK(r.ok);
        CHECK(r.map == I{2, 1});
    }
    SECTION("a map with Manual")
    {
        const PlateMapRequest r = resolve_plate_map("Manual", &both, I{1, 1}, 2, 2);
        CHECK(r.ok);
        CHECK(r.map == I{2, 1});
    }
    SECTION("Manual alone keeps the plate's map, and needs one")
    {
        const PlateMapRequest kept = resolve_plate_map("Manual", nullptr, I{1, 2}, 2, 2);
        CHECK(kept.ok);
        CHECK(kept.map == I{1, 2});
        const PlateMapRequest none = resolve_plate_map("Manual", nullptr, {}, 2, 2);
        CHECK_FALSE(none.ok);
        CHECK(none.key == "filament_map_mode");
    }
    SECTION("automatic takes the map away")
    {
        const PlateMapRequest r = resolve_plate_map("Auto For Flush", nullptr, I{1, 2}, 2, 2);
        CHECK(r.ok);
        CHECK(r.map.empty());
        const PlateMapRequest with_map = resolve_plate_map("Auto For Flush", &both, {}, 2, 2);
        CHECK_FALSE(with_map.ok);
        CHECK(with_map.key == "filament_map");
    }
    SECTION("a mode a plate does not take")
    {
        for (const char* mode : {"Auto For Match", "Nozzle Manual", "Auto For Quality"}) {
            INFO(mode);
            const PlateMapRequest r = resolve_plate_map(mode, &both, {}, 2, 2);
            CHECK_FALSE(r.ok);
            CHECK(r.key == "filament_map_mode");
        }
    }
    SECTION("the map holds one extruder for each filament")
    {
        const V short_one{1}, long_one{1, 2, 1}, zero{0, 1}, third{1, 3}, half{1.5, 1};
        CHECK_FALSE(resolve_plate_map("", &short_one, {}, 2, 2).ok);
        CHECK_FALSE(resolve_plate_map("", &long_one, {}, 2, 2).ok);
        CHECK_FALSE(resolve_plate_map("", &zero, {}, 2, 2).ok);
        CHECK_FALSE(resolve_plate_map("", &third, {}, 2, 2).ok);
        CHECK_FALSE(resolve_plate_map("", &half, {}, 2, 2).ok);
        CHECK(resolve_plate_map("", &half, {}, 2, 2).why.rfind("filament_map: ", 0) == 0);
    }
    SECTION("a printer with one extruder has none")
    {
        const V ones{1, 1};
        CHECK_FALSE(resolve_plate_map("", &ones, {}, 2, 1).ok);
        CHECK_FALSE(resolve_plate_map("Manual", nullptr, I{1, 1}, 2, 1).ok);
        CHECK(resolve_plate_map("Auto For Flush", nullptr, {}, 2, 1).ok);
    }
    SECTION("nothing asked for") { CHECK_FALSE(resolve_plate_map("", nullptr, {}, 2, 2).ok); }
}

TEST_CASE("a settings page is found by its title or label, case and spacing aside", "[McpReach]")
{
    const std::vector<PageName> pages{{"Quality", "Quality"}, {"Strength", "Festigkeit"}, {"Speed", "Speed"}, {"Support", "Support"},
                                      {"Multimaterial", "Multimaterial"}, {"Others", "Others"}, {"Filament", "Filament"}};
    CHECK(match_settings_page(pages, "Quality") == 0);
    CHECK(match_settings_page(pages, "support") == 3);
    CHECK(match_settings_page(pages, "SUPPORT") == 3);
    CHECK(match_settings_page(pages, "multi material") == 4);
    CHECK(match_settings_page(pages, "multi_material") == 4);
    CHECK(match_settings_page(pages, "filament") == 6);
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

// ---- set_layer_height_profile's check (review fix 2026-12-18) ------------------------------------
// The rules on made-up limits here; profiles the app makes itself (Adaptive, Smooth, ...) and the layer series an
// accepted profile slices to are in slic3rutils_tests (mcp_reach_tools_tests.cpp): they need all of libslic3r.

namespace {

std::string profile_rule(const std::vector<double>& profile, const LayerProfileLimits& limits)
{
    return check_layer_height_profile(profile, limits).rule;
}

} // namespace

TEST_CASE("a layer height profile is checked rule by rule", "[McpReach][VLH]")
{
    LayerProfileLimits limits;
    limits.object_height = 20.;
    limits.min_height    = 0.08;
    limits.max_height    = 0.28;

    CHECK(profile_rule({0, 0.2, 20, 0.2}, limits).empty());
    CHECK(check_layer_height_profile({0, 0.2, 20, 0.2}, limits).ok());
    // Equal z next to each other is a step, as Adaptive writes the first layer's top.
    CHECK(profile_rule({0, 0.2, 0.2, 0.2, 0.2, 0.1, 20, 0.28}, limits).empty());
    // Within the tolerances.
    CHECK(profile_rule({0.0009, 0.2, 20.0009, 0.08}, limits).empty());
    CHECK(profile_rule({0, 0.27999, 20, 0.08001}, limits).empty());

    SECTION("pair count")
    {
        CHECK(profile_rule({0, 0.2}, limits) == "pair_count");
        CHECK(profile_rule({0, 0.2, 20}, limits) == "pair_count");
        CHECK(profile_rule({}, limits) == "pair_count");
    }
    SECTION("finite numbers")
    {
        const double inf = std::numeric_limits<double>::infinity();
        const double nan = std::numeric_limits<double>::quiet_NaN();
        CHECK(profile_rule({0, 0.2, 20, inf}, limits) == "finite");
        CHECK(profile_rule({0, nan, 20, 0.2}, limits) == "finite");
        CHECK(profile_rule({0, 0.2, inf, 0.2}, limits) == "finite");
    }
    SECTION("first z at 0")
    {
        CHECK(profile_rule({0.5, 0.2, 20, 0.2}, limits) == "first_z");
        CHECK(profile_rule({-0.5, 0.2, 20, 0.2}, limits) == "first_z");
    }
    SECTION("z never goes down")
    {
        CHECK(profile_rule({0, 0.2, 10, 0.2, 5, 0.2, 20, 0.2}, limits) == "ascending");
        const LayerProfileCheck check = check_layer_height_profile({0, 0.2, 10, 0.2, 5, 0.2, 20, 0.2}, limits);
        CHECK(check.message.find("pair 2") != std::string::npos);
    }
    SECTION("last z at the object's top")
    {
        CHECK(profile_rule({0, 0.2, 10, 0.2}, limits) == "last_z");
        CHECK(profile_rule({0, 0.2, 20.01, 0.2}, limits) == "last_z");
        const LayerProfileCheck check = check_layer_height_profile({0, 0.2, 10, 0.2}, limits);
        CHECK(check.message.find("20.000") != std::string::npos);
    }
    SECTION("heights within min / max")
    {
        CHECK(profile_rule({0, 0.2, 20, 0}, limits) == "height");
        CHECK(profile_rule({0, -0.2, 20, 0.2}, limits) == "height");
        CHECK(profile_rule({0, 1e-9, 20, 0.2}, limits) == "height");
        CHECK(profile_rule({0, 0.2, 20, 0.3}, limits) == "height");
        CHECK(profile_rule({0, 0.07, 20, 0.2}, limits) == "height");
        const LayerProfileCheck check = check_layer_height_profile({0, 0.2, 20, 0.3}, limits);
        CHECK(check.message.find("0.080") != std::string::npos);
        CHECK(check.message.find("0.280") != std::string::npos);
    }
}

TEST_CASE("a layer height profile is capped at kMaxLayerProfilePairs pairs", "[McpReach][VLH]")
{
    LayerProfileLimits limits;
    limits.object_height = 20.;
    limits.min_height    = 0.08;
    limits.max_height    = 0.28;
    auto profile_of = [](std::size_t pairs) {
        std::vector<double> profile;
        for (std::size_t i = 0; i < pairs; ++i) {
            profile.push_back(20. * double(i) / double(pairs - 1));
            profile.push_back(0.2);
        }
        return profile;
    };
    CHECK(kMaxLayerProfilePairs == 20000);
    CHECK(profile_rule(profile_of(kMaxLayerProfilePairs), limits).empty());
    CHECK(profile_rule(profile_of(kMaxLayerProfilePairs + 1), limits) == "pair_count");
}
