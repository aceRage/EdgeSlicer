// EDGE: filament_max_print_speed, a plain mm/s limit of a filament. No printing move with the filament is faster, whatever
// the feature, layer height or line width, and no later stage takes a speed past it. 0 (the default) changes nothing.
#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/PresetFlowVariant.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/calib.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <map>
#include <set>
#include <sstream>
#include <string>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;
using namespace Slic3r::Test;

namespace {

// The F words are whole mm/min.
constexpr double F_ROUNDING = 0.51 / 60.;

// A wide foot with a thin post on it: long layers next to short ones.
TriangleMesh foot_with_post()
{
    TriangleMesh mesh(make_cube(24., 24., 4.));
    TriangleMesh post(make_cube(10., 10., 8.));
    post.translate(7.f, 7.f, 0.f);
    mesh.merge(post);
    return mesh;
}

// Everything faster than any limit used below, so only the limit can hold a feature back.
DynamicPrintConfig fast_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" }, { "initial_layer_print_height", "0.2" },
        { "filament_max_volumetric_speed", "200" }, { "slow_down_for_layer_cooling", "0" }, { "slow_down_layer_time", "0" },
        { "slow_down_layers", "0" }, { "machine_start_gcode", "" }, { "use_relative_e_distances", "1" },
        { "outer_wall_speed", "150" }, { "inner_wall_speed", "160" }, { "sparse_infill_speed", "170" },
        { "internal_solid_infill_speed", "170" }, { "top_surface_speed", "140" }, { "gap_infill_speed", "130" },
        { "bridge_speed", "120" }, { "internal_bridge_speed", "150%" }, { "ironing_speed", "110" },
        { "support_speed", "150" }, { "support_interface_speed", "140" }, { "skirt_speed", "125" },
        { "initial_layer_speed", "115" }, { "initial_layer_infill_speed", "135" }, { "small_perimeter_speed", "90" },
        { "overhang_1_4_speed", "100" }, { "overhang_2_4_speed", "100" }, { "overhang_3_4_speed", "95" },
        { "overhang_4_4_speed", "95" }, { "enable_overhang_speed", "1" },
        { "skirt_loops", "2" }, { "brim_type", "outer_only" }, { "brim_width", "4" },
    });
    return config;
}

DynamicPrintConfig two_filaments(DynamicPrintConfig config, const char *limits)
{
    config.set_num_extruders(2);
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("filament_diameter")->values = { 1.75, 1.75 };
    config.option<ConfigOptionFloats>("nozzle_diameter")->values   = { 0.4, 0.4 };
    config.option<ConfigOptionStrings>("filament_colour")->values  = { "#FF0000", "#00FF00" };
    config.set_deserialize_strict({ { "filament_max_volumetric_speed", "200,200" }, { "single_extruder_multi_material", "1" },
                                    { "filament_max_print_speed", limits } });
    return config;
}

std::string slice_two_cubes(const DynamicPrintConfig &config)
{
    Print print;
    Model model;
    for (int tool = 1; tool <= 2; ++tool) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(tool);
        object->add_volume(make_cube(20., 20., 4.));
        object->add_instance()->set_offset(Vec3d(60. + 40. * tool, 80., 0.));
        object->config.set("extruder", tool);
        object->ensure_on_bed();
    }
    print.apply(model, config);
    print.set_status_silent();
    return Test::gcode(print);
}

} // namespace

TEST_CASE("A TPU keeps its max print speed at every layer height, Standard and High Flow", "[FilamentMaxPrintSpeed][GCode]")
{
    std::map<bool, std::map<std::string, double>> free_speed;
    for (const bool high_flow : { false, true })
        for (const char *layer_height : { "0.08", "0.12", "0.20" }) {
            CAPTURE(high_flow, layer_height);
            DynamicPrintConfig config = u1_tpu_config(layer_height, high_flow);
            // The flow limit alone: the thinner the layer, the faster.
            free_speed[high_flow][layer_height] = peak_speed(Test::slice({ make_cube(30., 30., 3.) }, config), config);
            // Each flow type has its own limit.
            config.option<ConfigOptionFloats>("filament_max_print_speed", true)->values = { 20., 28. };
            const double limit = high_flow ? 28. : 20.;
            const double held  = peak_speed(Test::slice({ make_cube(30., 30., 3.) }, config), config);
            CHECK(held <= limit + F_ROUNDING);
            // The limit is the one that acts, not the flow, except where the flow limit is already slower.
            CHECK(held >= std::min(limit, free_speed[high_flow][layer_height]) - F_ROUNDING);
        }
    for (const bool high_flow : { false, true }) {
        CAPTURE(high_flow);
        CHECK(free_speed[high_flow]["0.08"] > 1.6 * free_speed[high_flow]["0.20"]);
        CHECK(free_speed[high_flow]["0.12"] > 1.2 * free_speed[high_flow]["0.20"]);
    }
}

TEST_CASE("Max print speed holds every feature", "[FilamentMaxPrintSpeed][GCode]")
{
    DynamicPrintConfig config = fast_config();
    config.set_deserialize_strict({ { "enable_support", "1" }, { "ironing_type", "top" }, { "support_threshold_angle", "50" },
                                    { "sparse_infill_density", "15%" }, { "raft_layers", "0" } });
    DynamicPrintConfig limited = config;
    limited.set_deserialize_strict({ { "filament_max_print_speed", "25.5" } });

    std::set<std::string> roles;
    for (const TestMesh shape : { TestMesh::bridge, TestMesh::overhang, TestMesh::sloping_hole }) {
        CAPTURE(int(shape));
        const auto free_speeds = peak_speeds(Test::slice({ shape }, config), config);
        const auto speeds      = peak_speeds(Test::slice({ shape }, limited), limited);
        REQUIRE(!speeds.empty());
        for (const auto &[key, speed] : speeds) {
            CAPTURE(key.second);
            CHECK(speed <= 25.5 + F_ROUNDING);
            roles.insert(key.second);
        }
        for (const auto &[key, speed] : free_speeds) {
            CAPTURE(key.second);
            CHECK(speed > 60.);
        }
    }
    for (const char *role : { "Outer wall", "Inner wall", "Sparse infill", "Internal solid infill", "Top surface", "Bottom surface", "Ironing",
                              "Bridge", "Skirt", "Brim", "Support" }) {
        CAPTURE(role);
        CHECK(roles.count(role) == 1);
    }

    SECTION("a speed of 0 falls back to the flow limit, and is held too")
    {
        limited.set_deserialize_strict({ { "outer_wall_speed", "0" }, { "inner_wall_speed", "0" }, { "sparse_infill_speed", "0" } });
        CHECK(peak_speed(Test::slice({ TestMesh::overhang }, limited), limited) <= 25.5 + F_ROUNDING);
    }
    SECTION("extrusion rate smoothing rounds to whole mm/s, but not past the limit")
    {
        limited.set_deserialize_strict({ { "max_volumetric_extrusion_rate_slope", "100" }, { "outer_wall_speed", "10" } });
        CHECK(peak_speed(Test::slice({ TestMesh::cube_20x20x20 }, limited), limited) <= 25.5 + F_ROUNDING);
    }
}

TEST_CASE("Resonance avoidance does not lift a wall past the max print speed", "[FilamentMaxPrintSpeed][GCode]")
{
    DynamicPrintConfig config = fast_config();
    config.set_deserialize_strict({ { "resonance_avoidance", "1" }, { "min_resonance_avoidance_speed", "70" },
                                    { "max_resonance_avoidance_speed", "120" }, { "outer_wall_speed", "110" }, { "initial_layer_speed", "60" },
                                    { "small_perimeter_speed", "110" } });
    // The nearer way out of the band is up.
    CHECK_THAT(peak_speed(Test::slice({ TestMesh::cube_20x20x20 }, config), config, -1, "Outer wall"), WithinAbs(120., F_ROUNDING));
    // Not with a filament that may not: down, though 110 is in the upper half.
    config.set_deserialize_strict({ { "filament_max_print_speed", "115" } });
    CHECK_THAT(peak_speed(Test::slice({ TestMesh::cube_20x20x20 }, config), config, -1, "Outer wall"), WithinAbs(70., F_ROUNDING));
}

TEST_CASE("Each filament keeps its own max print speed, on the prime tower too", "[FilamentMaxPrintSpeed][GCode]")
{
    for (const char *tower : { "none", "type1", "type2" }) {
        CAPTURE(tower);
        DynamicPrintConfig config = two_filaments(fast_config(), "20,45");
        config.set_deserialize_strict({ { "enable_prime_tower", std::string(tower) == "none" ? "0" : "1" },
                                        { "wipe_tower_type", std::string(tower) == "type1" ? "type1" : "type2" },
                                        { "change_filament_gcode", "T{next_extruder}" }, { "prime_tower_brim_width", "4" },
                                        { "wipe_tower_x", "15" }, { "wipe_tower_y", "15" }, { "prime_tower_width", "35" } });
        const std::string gcode = slice_two_cubes(config);
        CHECK_THAT(peak_speed(gcode, config, 0), WithinAbs(20., F_ROUNDING));
        CHECK_THAT(peak_speed(gcode, config, 1), WithinAbs(45., F_ROUNDING));
        if (std::string(tower) == "none")
            continue;
        // The tower's wall and fill are laid at the limit; its purge lines keep their own speed.
        std::map<int, std::set<int>> tower_speeds;
        for_each_printed_move(gcode, config, [&tower_speeds](const PrintedMove &move) {
            if (move.role == "Prime tower")
                tower_speeds[move.tool].insert(int(std::lround(move.speed)));
        });
        const bool wall_held = tower_speeds[0].count(20) > 0 || tower_speeds[1].count(45) > 0;
        CHECK(wall_held);
        CHECK(*tower_speeds[1].rbegin() > 45);
        // The brim loops of the first layer.
        if (std::string(tower) == "type2") {
            const size_t begin = gcode.find("; WIPE_TOWER_BRIM_START");
            REQUIRE(begin != std::string::npos);
            const std::string brim = gcode.substr(begin, gcode.find("; WIPE_TOWER_BRIM_END", begin) - begin);
            CHECK(peak_speed(";TYPE:Brim\n" + brim, config) <= 45. + F_ROUNDING);
        }
    }
}

TEST_CASE("Layer time smoothing speeds up only to the max print speed", "[FilamentMaxPrintSpeed][LayerTimeSpeedSmoothing][GCode]")
{
    auto slice = [](const char *mode, const char *limits) {
        DynamicPrintConfig config = two_filaments(fast_config(), limits);
        config.set_deserialize_strict({ { "layer_time_speed_smoothing", mode }, { "layer_time_speed_max_variation", "10" },
                                        { "layer_time_speed_max_speedup", "100" }, { "slow_down_min_speed", "10,10" },
                                        { "skirt_loops", "0" }, { "brim_type", "no_brim" }, { "enable_prime_tower", "0" },
                                        { "outer_wall_speed", "40" }, { "inner_wall_speed", "40" }, { "sparse_infill_speed", "40" },
                                        { "internal_solid_infill_speed", "40" }, { "gap_infill_speed", "40" }, { "small_perimeter_speed", "40" },
                                        { "wall_filament", "2" }, { "sparse_infill_filament", "2" }, { "solid_infill_filament", "2" } });
        const std::string gcode = Test::slice({ foot_with_post() }, config);
        double peak = 0.; // above the first layer, of a feature the mode may speed up
        for_each_printed_move(gcode, config, [&peak](const PrintedMove &move) {
            if (move.z > 0.3 && (move.role == "Inner wall" || move.role == "Sparse infill" || move.role == "Outer wall"))
                peak = std::max(peak, move.speed);
        });
        return peak;
    };
    CHECK(slice("off", "0,0") <= 40. + F_ROUNDING);
    CHECK(slice("speed_up_all", "0,0") > 60.);
    // The limit of the filament that prints (2), not of filament 1.
    CHECK_THAT(slice("speed_up_all", "10,50"), WithinAbs(50., 1.));
    CHECK(slice("speed_up_all", "10,50") <= 50. + F_ROUNDING);
    // A limit below the feature speeds: nothing is sped up.
    CHECK(slice("speed_up_all", "0,30") <= 30. + F_ROUNDING);
}

TEST_CASE("Consistent layer time speeds up only to the max print speed", "[FilamentMaxPrintSpeed][ConsistentLayerTime][GCode]")
{
    auto slice = [](const char *limit, int target) {
        DynamicPrintConfig config = fast_config();
        config.set_deserialize_strict({ { "skirt_loops", "0" }, { "brim_type", "no_brim" }, { "slow_down_min_speed", "5" },
                                        { "outer_wall_speed", "40" }, { "inner_wall_speed", "40" }, { "sparse_infill_speed", "40" },
                                        { "internal_solid_infill_speed", "40" }, { "gap_infill_speed", "40" }, { "small_perimeter_speed", "40" },
                                        { "consistent_layer_time", "1" }, { "consistent_layer_time_target", std::to_string(target) },
                                        { "consistent_layer_time_tolerance", "1" }, { "consistent_layer_time_max_speedup", "100%" },
                                        { "consistent_layer_time_wait", "off" }, { "filament_max_print_speed", limit } });
        const std::string gcode = Test::slice({ foot_with_post() }, config);
        double peak = 0.;
        for_each_printed_move(gcode, config, [&peak](const PrintedMove &move) {
            if (move.z > 0.3 && (move.role == "Inner wall" || move.role == "Sparse infill" || move.role == "Internal solid infill"))
                peak = std::max(peak, move.speed);
        });
        return peak;
    };
    CHECK(slice("0", 3) > 60.);
    // A layer that cannot reach the target within its limits is left alone, so some target has to need a small speed-up.
    double peak = 0.;
    for (int target = 3; target <= 12; ++target) {
        CAPTURE(target);
        const double speed = slice("50", target);
        CHECK(speed <= 50. + F_ROUNDING);
        peak = std::max(peak, speed);
    }
    CHECK(peak > 44.);
}

// Rust port finding A34 and its siblings: filament_max_volumetric_speed 0 means no limit, not a flow of 0.
TEST_CASE("A filament without a flow limit gives the custom G-codes a usable flow", "[FilamentMaxPrintSpeed][NoFlowLimit]")
{
    auto flows = [](const char *limits, const char *flush) {
        DynamicPrintConfig config = two_filaments(fast_config(), "0,0");
        config.set_deserialize_strict({ { "filament_max_volumetric_speed", limits }, { "filament_flush_volumetric_speed", flush },
            { "machine_start_gcode", "; FLOWS {filament_max_volumetric_speed[0]} {filament_max_volumetric_speed[1]} "
                                     "{flush_volumetric_speeds[0]} {flush_volumetric_speeds[1]} {outer_wall_volumetric_speed} END" } });
        const std::string gcode = Test::slice({ TestMesh::cube_20x20x20 }, config);
        // The G-code's config block still says what is set.
        CHECK(gcode.find(std::string("; filament_max_volumetric_speed = ") + limits) != std::string::npos);
        std::vector<double> out;
        const size_t        at = gcode.find("; FLOWS ");
        REQUIRE(at != std::string::npos);
        std::istringstream ss(gcode.substr(at + 8, 200));
        for (double v; ss >> v;)
            out.push_back(v);
        REQUIRE(out.size() == 5);
        return out;
    };
    // The wall's own flow: 150 mm/s of a 0.2 mm high line, 0.4 to 0.5 mm wide.
    const std::vector<double> none = flows("0,0", "0,0");
    const double              wall = none[4];
    CHECK(wall > 150. * 0.2 * 0.35);
    CHECK(wall < 150. * 0.2 * 0.5);
    for (size_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK_THAT(none[i], WithinRel(wall, 1e-3));
    }
    // Only the filament without a limit gets it, and a flush flow that is set stays.
    const std::vector<double> mixed = flows("5,0", "0,7");
    CHECK_THAT(mixed[0], WithinRel(5., 1e-6));
    CHECK_THAT(mixed[1], WithinRel(wall, 1e-3));
    CHECK_THAT(mixed[2], WithinRel(5., 1e-6));
    CHECK_THAT(mixed[3], WithinRel(7., 1e-6));
    CHECK_THAT(mixed[4], WithinRel(5., 1e-6));
    // Limits everywhere: as they are.
    const std::vector<double> limited = flows("5,6", "0,0");
    CHECK_THAT(limited[0], WithinRel(5., 1e-6));
    CHECK_THAT(limited[1], WithinRel(6., 1e-6));
    CHECK_THAT(limited[3], WithinRel(6., 1e-6));

    // The pressure advance pattern is printed at the wall's speed, not at 0.
    DynamicPrintConfig config = fast_config();
    config.set_deserialize_strict({ { "filament_max_volumetric_speed", "0" } });
    CHECK_THAT(CalibPressureAdvance::find_optimal_PA_speed(config, 0.45, 0.2, 0), WithinAbs(150., 1e-6));
}

TEST_CASE("Max print speed is stored and calibrated like the flow limit", "[FilamentMaxPrintSpeed]")
{
    const ConfigOptionDef *def = print_config_def.get("filament_max_print_speed");
    REQUIRE(def != nullptr);
    CHECK(def->type == coFloats);
    CHECK(def->mode == comAdvanced);
    CHECK(def->get_default_value<ConfigOptionFloats>()->values == std::vector<double>{ 0. });
    CHECK(is_filament_flow_variant_option("filament_max_print_speed"));
    const auto &options = Preset::filament_options();
    CHECK(std::find(options.begin(), options.end(), "filament_max_print_speed") != options.end());

    DynamicPrintConfig config = fast_config();
    config.set_deserialize_strict({ { "filament_max_print_speed", "35" } });
    // The pressure advance test is sized to what the filament prints at.
    CHECK_THAT(CalibPressureAdvance::find_optimal_PA_speed(config, 0.45, 0.2, 0), WithinAbs(35., 1e-6));
    // The speed and flow tests run past it.
    config.option<ConfigOptionFloats>("filament_max_print_speed")->values = { 35., 50. };
    calib_lift_filament_speed_limits(config);
    CHECK(config.option<ConfigOptionFloats>("filament_max_print_speed")->values == std::vector<double>{ 0., 0. });
}
