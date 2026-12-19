#include <catch2/catch.hpp>

// Edge, MCP settings reach (2026-12-12): the wx-free rules of settings_get / settings_set targets,
// project_set_settings, settings_page_select and view_set's layer fields (McpReach.hpp). Which keys a target takes
// (override_target_takes) reads the print config and is tested in slic3rutils_tests (mcp_reach_tools_tests.cpp).

#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"
#include "slic3r/GUI/Mcp/McpReach.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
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

// ---- set_layer_height_profile's check (review fix 2026-12-18) ------------------------------------

namespace {

std::string profile_rule(const std::vector<double>& profile, const LayerProfileLimits& limits)
{
    return check_layer_height_profile(profile, limits).rule;
}

// The profile as get_layer_height_profile's client reads it: [[z, h], ...] through the reply's number rounding.
std::vector<double> as_client_reads(const std::vector<double>& profile)
{
    json pairs = json::array();
    for (std::size_t i = 0; i + 1 < profile.size(); i += 2)
        pairs.push_back(json::array({profile[i], profile[i + 1]}));
    const std::string text =
        McpProtocol::result_to_json(Slic3r::GUI::ToolResult::ok(json{{"profile", pairs}}))["content"][0]["text"];
    std::vector<double> out;
    for (const json& pair : json::parse(text).at("profile")) {
        out.push_back(pair.at(0).get<double>());
        out.push_back(pair.at(1).get<double>());
    }
    return out;
}

// A 20 mm cube standing on the bed, and the slicing parameters the Prepare editor would use for it.
struct CubeObject
{
    Slic3r::Model              model;
    Slic3r::ModelObject*       object = nullptr;
    Slic3r::SlicingParameters  params;

    explicit CubeObject(const Slic3r::DynamicPrintConfig& config, const Slic3r::Vec3d& shrinkage = Slic3r::Vec3d::Ones())
    {
        object = model.add_object();
        // Not centred: the cube spans z 0..20 and stands on the bed.
        object->add_volume(Slic3r::make_cube(20., 20., 20.), Slic3r::ModelVolumeType::MODEL_PART, false);
        object->add_instance();
        params = Slic3r::PrintObject::slicing_parameters(config, *object, float(object->max_z()), shrinkage);
    }
};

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

TEST_CASE("an accepted profile at the edges of the rules slices to a bounded layer series", "[McpReach][VLH]")
{
    // The finding behind the check: a height of 0 (or a tiny one) made generate_object_layers loop without end.
    // Whatever passes the check gives at most about height / min height layers, all finite.
    CubeObject cube(Slic3r::DynamicPrintConfig::full_print_config());
    const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
    const double             top    = limits.object_height;
    const double             lo     = limits.min_height;
    const double             hi     = limits.max_height;
    REQUIRE(lo > 0.);
    REQUIRE(top == Approx(20.));
    const double tol = kLayerProfileHeightTolerance;

    const std::vector<std::vector<double>> profiles = {
        // three equal z in a row, and the top twice
        {0, lo, top / 2, lo, top / 2, hi, top / 2, lo, top, hi, top, lo},
        // every height at the minimum, and just under it within the tolerance
        {0, lo, top, lo},
        {0, lo - 0.9 * tol, top, lo - 0.9 * tol},
        // first and last z at the edge of the z tolerance
        {kLayerProfileZTolerance * 0.9, hi, top - kLayerProfileZTolerance * 0.9, hi},
        {0, hi, top + kLayerProfileZTolerance * 0.9, lo},
    };
    for (const std::vector<double>& profile : profiles) {
        const LayerProfileCheck check = check_layer_height_profile(profile, limits);
        INFO(check.message);
        REQUIRE(check.ok());
        const std::vector<Slic3r::coordf_t> series = Slic3r::generate_object_layers(cube.params, profile, false);
        REQUIRE(series.size() % 2 == 0);
        CHECK(series.size() / 2 <= std::size_t(top / (lo - tol)) + 2);
        CHECK(series.size() / 2 + 2 >= std::size_t(top / (hi + tol)));
        for (Slic3r::coordf_t z : series)
            CHECK(std::isfinite(z));
        REQUIRE_FALSE(series.empty());
        CHECK(series.back() <= top + hi + tol);
    }
}

TEST_CASE("profiles the app makes itself pass the check (get then set round trip)", "[McpReach][VLH]")
{
    Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();

    // Both the stored numbers and what a client reads back (4 decimals) pass.
    auto passes = [](const std::vector<double>& profile, const LayerProfileLimits& limits) {
        const LayerProfileCheck check = check_layer_height_profile(profile, limits);
        INFO(check.message);
        CHECK(check.ok());
        const std::vector<double> read = as_client_reads(profile);
        REQUIRE(read.size() == profile.size());
        const LayerProfileCheck read_check = check_layer_height_profile(read, limits);
        INFO(read_check.message);
        CHECK(read_check.ok());
    };

    SECTION("plain cube")
    {
        CubeObject cube(config);
        REQUIRE(cube.params.valid);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        CHECK(limits.object_height == Approx(20.));
        CHECK(limits.min_height <= cube.params.min_layer_height);
        CHECK(limits.max_height >= cube.params.max_layer_height);

        for (float quality : {0.f, 0.5f, 1.f}) {
            const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, quality);
            passes(adaptive, limits);
            for (bool keep_min : {false, true}) {
                const std::vector<double> smoothed =
                    Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, keep_min});
                passes(smoothed, limits);
            }
        }

        // What the editor starts from (no stored profile, no ranges), and an editor stroke on it.
        std::vector<double> flat = Slic3r::layer_height_profile_from_ranges(cube.params, cube.object->layer_config_ranges);
        passes(flat, limits);
        Slic3r::adjust_layer_height_profile(*cube.object, cube.params, flat, 10., 0.05, 4.,
                                            Slic3r::LAYER_HEIGHT_EDIT_ACTION_INCREASE);
        passes(flat, limits);
        Slic3r::adjust_layer_height_profile(*cube.object, cube.params, flat, 5., 0.05, 4.,
                                            Slic3r::LAYER_HEIGHT_EDIT_ACTION_DECREASE);
        passes(flat, limits);
    }

    SECTION("a height range whose layer height is outside the printer's min / max")
    {
        CubeObject cube(config);
        Slic3r::ModelConfig range_config;
        range_config.set_key_value("layer_height", new Slic3r::ConfigOptionFloat(0.04));
        cube.object->layer_config_ranges[{5., 10.}].assign_config(range_config);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {0.04});
        CHECK(limits.min_height == Approx(0.04));
        passes(Slic3r::layer_height_profile_from_ranges(cube.params, cube.object->layer_config_ranges), limits);
        passes(Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f), limits);
    }

    SECTION("a first layer height above the printer's max layer height")
    {
        config.set_deserialize_strict({{"max_layer_height", "0.28"}, {"initial_layer_print_height", "0.35"}});
        CubeObject cube(config);
        REQUIRE(cube.params.first_object_layer_height > cube.params.max_layer_height);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        CHECK(limits.max_height == Approx(0.35));
        const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f);
        passes(adaptive, limits);
        passes(Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, true}), limits);
    }

    SECTION("a raft and Z shrinkage compensation")
    {
        config.set_deserialize_strict({{"raft_layers", "3"}});
        CubeObject cube(config, Slic3r::Vec3d(1., 1., 1.1));
        REQUIRE(cube.params.object_print_z_min > 0.);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        // The profile is measured without the raft and without the compensation.
        CHECK(limits.object_height == Approx(20.));
        const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f);
        passes(adaptive, limits);
        passes(Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, false}), limits);
    }
}
