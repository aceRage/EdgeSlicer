// Ultra: carrying process settings across a printer switch (PresetBundle.hpp, PrintSettingsCarry).
#include <catch2/catch.hpp>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <iostream>
#include <map>
#include <memory>

using namespace Slic3r;

namespace {

bool contains(const std::vector<std::string> &keys, const std::string &key)
{
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// A process config with the given values on top of an otherwise identical base.
DynamicPrintConfig process_config(int wall_loops, double infill_percent, double line_width, double layer_height, int standby_delta,
                                  bool prime_tower, const std::string &filename_format)
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("wall_loops", new ConfigOptionInt(wall_loops));
    cfg.set_key_value("sparse_infill_density", new ConfigOptionPercent(infill_percent));
    cfg.set_key_value("line_width", new ConfigOptionFloatOrPercent(line_width, false));
    cfg.set_key_value("outer_wall_line_width", new ConfigOptionFloatOrPercent(line_width, false));
    cfg.set_key_value("layer_height", new ConfigOptionFloat(layer_height));
    cfg.set_key_value("initial_layer_print_height", new ConfigOptionFloat(layer_height));
    cfg.set_key_value("support_top_z_distance", new ConfigOptionFloat(layer_height));
    cfg.set_key_value("standby_temperature_delta", new ConfigOptionInt(standby_delta));
    cfg.set_key_value("ooze_prevention", new ConfigOptionBool(standby_delta < -100));
    cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(prime_tower));
    cfg.set_key_value("prime_tower_width", new ConfigOptionFloat(prime_tower ? 35. : 60.));
    cfg.set_key_value("wipe_tower_rotation_angle", new ConfigOptionFloat(prime_tower ? 0. : 90.));
    cfg.set_key_value("filename_format", new ConfigOptionString(filename_format));
    cfg.set_key_value("enable_arc_fitting", new ConfigOptionBool(prime_tower));
    cfg.set_key_value("compatible_printers_condition", new ConfigOptionString(filename_format));
    cfg.set_key_value("print_extruder_variant", new ConfigOptionStrings({ filename_format }));
    cfg.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 50. * wall_loops }));
    return cfg;
}

void set_nozzles(PresetBundle &bundle, std::vector<double> nozzles)
{
    bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter", true)->values = std::move(nozzles);
}

} // namespace

TEST_CASE("Print settings carry: key classification", "[Preset][PrintSettingsCarry]")
{
    for (const char *key : { "inherits", "compatible_printers", "compatible_printers_condition", "print_extruder_id", "print_extruder_variant",
                             "process_flow_support", "standby_temperature_delta", "ooze_prevention", "enable_prime_tower", "prime_volume",
                             "prime_tower_width", "prime_tower_brim_width", "wipe_tower_rotation_angle", "wipe_tower_x", "wipe_tower_no_sparse_layers",
                             "filename_format", "enable_arc_fitting", "timelapse_type", "exclude_object", "gcode_label_objects",
                             "flush_into_infill", "flush_light_wall_protection", "toolchange_ordering", "default_jerk", "default_junction_deviation", "post_process",
                             "xy_hole_compensation", "elefant_foot_compensation", "elefant_foot_layers_density" }) {
        INFO(key);
        CHECK(print_carry_is_printer_coupled(key));
    }
    for (const char *key : { "wall_loops", "outer_wall_speed", "sparse_infill_density", "sparse_infill_pattern", "enable_support",
                             "support_type", "layer_height", "line_width", "default_acceleration", "brim_width", "seam_position" }) {
        INFO(key);
        CHECK_FALSE(print_carry_is_printer_coupled(key));
    }
    for (const char *key : { "line_width", "initial_layer_line_width", "outer_wall_line_width", "inner_wall_line_width", "sparse_infill_line_width",
                             "internal_solid_infill_line_width", "top_surface_line_width", "support_line_width", "layer_height",
                             "initial_layer_print_height", "support_top_z_distance", "support_bottom_z_distance" }) {
        INFO(key);
        CHECK(print_carry_is_nozzle_geometry(key));
    }
    for (const char *key : { "wall_loops", "outer_wall_speed", "sparse_infill_density", "enable_support", "top_shell_thickness" }) {
        INFO(key);
        CHECK_FALSE(print_carry_is_nozzle_geometry(key));
    }
    // The listed keys are real process options, so the lists cannot silently rot.
    for (const char *key : { "standby_temperature_delta", "ooze_prevention", "enable_prime_tower", "filename_format", "enable_arc_fitting",
                             "print_extruder_id", "print_extruder_variant", "timelapse_type", "exclude_object", "support_top_z_distance",
                             "support_bottom_z_distance", "initial_layer_print_height", "elefant_foot_layers_density" }) {
        INFO(key);
        CHECK(contains(Preset::print_options(), key));
    }
}

TEST_CASE("Print settings carry: same nozzle size", "[Preset][PrintSettingsCarry]")
{
    CHECK(print_carry_same_nozzle_size({ 0.4 }, { 0.4 }));
    CHECK(print_carry_same_nozzle_size({ 0.4 }, { 0.4, 0.4 }));             // X1C -> H2D
    CHECK(print_carry_same_nozzle_size({ 0.4 }, { 0.4, 0.4, 0.4, 0.4 }));   // X1C -> U1
    CHECK(print_carry_same_nozzle_size({ 0.4 }, { 0.4000000001 }));
    CHECK_FALSE(print_carry_same_nozzle_size({ 0.4 }, { 0.2 }));           // X1C 0.4 -> X1C 0.2
    CHECK_FALSE(print_carry_same_nozzle_size({ 0.4 }, { 0.4, 0.6 }));      // mixed nozzles
    CHECK_FALSE(print_carry_same_nozzle_size({ 0.4, 0.6 }, { 0.4 }));
    CHECK_FALSE(print_carry_same_nozzle_size({}, { 0.4 }));
    CHECK_FALSE(print_carry_same_nozzle_size({ 0.4 }, {}));
}

TEST_CASE("Print settings carry: config rules", "[Preset][PrintSettingsCarry]")
{
    const DynamicPrintConfig previous = process_config(4, 25., 0.42, 0.2, -5, true, "x1c");
    const DynamicPrintConfig matched  = process_config(2, 15., 0.22, 0.1, -150, false, "u1");

    SECTION("same nozzle size carries everything but the printer-coupled keys") {
        DynamicPrintConfig dst     = matched;
        const auto         changed = carry_print_settings(dst, previous, true);
        CHECK(dst.opt_int("wall_loops") == 4);
        CHECK(dst.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(25.));
        CHECK(dst.option<ConfigOptionFloatOrPercent>("line_width")->value == Approx(0.42));
        CHECK(dst.opt_float("layer_height") == Approx(0.2));
        CHECK(dst.opt_float("support_top_z_distance") == Approx(0.2));
        CHECK(dst.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200. });
        // Printer-coupled: the matched profile's values stay.
        CHECK(dst.opt_int("standby_temperature_delta") == -150);
        CHECK(dst.opt_bool("ooze_prevention"));
        CHECK_FALSE(dst.opt_bool("enable_prime_tower"));
        CHECK(dst.opt_float("prime_tower_width") == Approx(60.));
        CHECK(dst.opt_float("wipe_tower_rotation_angle") == Approx(90.));
        CHECK(dst.opt_string("filename_format") == "u1");
        CHECK_FALSE(dst.opt_bool("enable_arc_fitting"));
        CHECK(dst.opt_string("compatible_printers_condition") == "u1");
        CHECK(dst.option<ConfigOptionStrings>("print_extruder_variant")->values == std::vector<std::string>{ "u1" });

        CHECK(contains(changed, "wall_loops"));
        CHECK(contains(changed, "line_width"));
        CHECK_FALSE(contains(changed, "standby_temperature_delta"));
        CHECK_FALSE(contains(changed, "filename_format"));
        CHECK(changed.size() == 8); // wall_loops, density, 2 line widths, 2 layer heights, z distance, outer_wall_speed
    }

    SECTION("different nozzle size also keeps the nozzle geometry of the matched profile") {
        DynamicPrintConfig dst     = matched;
        const auto         changed = carry_print_settings(dst, previous, false);
        CHECK(dst.opt_int("wall_loops") == 4);
        CHECK(dst.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(25.));
        CHECK(dst.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200. });
        CHECK(dst.option<ConfigOptionFloatOrPercent>("line_width")->value == Approx(0.22));
        CHECK(dst.option<ConfigOptionFloatOrPercent>("outer_wall_line_width")->value == Approx(0.22));
        CHECK(dst.opt_float("layer_height") == Approx(0.1));
        CHECK(dst.opt_float("initial_layer_print_height") == Approx(0.1));
        CHECK(dst.opt_float("support_top_z_distance") == Approx(0.1));
        CHECK(dst.opt_int("standby_temperature_delta") == -150);
        CHECK(changed.size() == 3); // wall_loops, density, outer_wall_speed
    }

    SECTION("vectors of a different length without a variant layout keep the matched profile's value") {
        DynamicPrintConfig src = previous, dst = matched;
        src.set_key_value("per_extruder_test_values", new ConfigOptionFloats({ 1. }));
        dst.set_key_value("per_extruder_test_values", new ConfigOptionFloats({ 10., 20. }));
        carry_print_settings(dst, src, true);
        CHECK(dst.option<ConfigOptionFloats>("per_extruder_test_values")->values == std::vector<double>{ 10., 20. });
    }

    SECTION("a per-flow-mode vector whose length fits no layout still takes the standard (first) entry") {
        DynamicPrintConfig dst = matched;
        dst.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 10., 20. }));
        carry_print_settings(dst, previous, true);
        CHECK(dst.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200., 20. });
    }

    SECTION("per-flow-mode values are matched up by flow mode") {
        DynamicPrintConfig src = previous;
        src.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard" }));
        src.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 200. }));
        DynamicPrintConfig dst = matched;
        dst.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard", "high_flow" }));
        dst.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 150., 250. }));
        const auto changed = carry_print_settings(dst, src, true);
        CHECK(dst.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200., 250. });
        CHECK(dst.option<ConfigOptionStrings>("process_flow_support")->values == std::vector<std::string>{ "standard", "high_flow" });
        CHECK(contains(changed, "outer_wall_speed"));

        // And back, from a two-mode profile to a reordered one.
        DynamicPrintConfig back = matched;
        back.set_key_value("process_flow_support", new ConfigOptionStrings({ "high_flow", "standard" }));
        back.set_key_value("outer_wall_speed", new ConfigOptionFloats({ 1., 2. }));
        carry_print_settings(back, dst, true);
        CHECK(back.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 250., 200. });
    }

    SECTION("nothing to do when the profiles already agree") {
        DynamicPrintConfig dst = previous;
        CHECK(carry_print_settings(dst, previous, true).empty());
    }
}

TEST_CASE("Print settings carry: printer switch in a preset bundle", "[Preset][PrintSettingsCarry][Bundle]")
{
    PresetBundle bundle;
    // Loaded through the const& overload, which fills in every other process option from the defaults.
    const DynamicPrintConfig x1c = process_config(4, 25., 0.42, 0.2, -5, true, "x1c");
    const DynamicPrintConfig u1  = process_config(2, 15., 0.22, 0.1, -150, false, "u1");
    bundle.prints.load_preset(std::string(), "Process X1C", x1c, false);
    bundle.prints.load_preset(std::string(), "Process U1", u1, false);
    REQUIRE(bundle.prints.select_preset_by_name("Process X1C", true));
    // A modification on top of the previous profile is carried as well.
    bundle.prints.get_edited_preset().config.set_key_value("sparse_infill_density", new ConfigOptionPercent(40.));
    set_nozzles(bundle, { 0.4 });
    const PrintSettingsCarry carry = bundle.capture_print_settings_carry();
    REQUIRE(carry.from_preset == "Process X1C");
    REQUIRE(carry.nozzle_diameters == std::vector<double>{ 0.4 });

    // The printer switch re-matches the process preset, which drops the previous values.
    auto switch_to_u1 = [&bundle](std::vector<double> nozzles) {
        set_nozzles(bundle, std::move(nozzles));
        REQUIRE(bundle.prints.select_preset_by_name("Process U1", true));
        REQUIRE_FALSE(bundle.prints.current_is_dirty());
    };

    SECTION("same nozzle size: all process settings carried, dirty and revertable") {
        switch_to_u1({ 0.4, 0.4, 0.4, 0.4 });
        const auto changed = bundle.apply_print_settings_carry(carry);
        const DynamicPrintConfig &edited = bundle.prints.get_edited_preset().config;
        CHECK(edited.opt_int("wall_loops") == 4);
        CHECK(edited.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(40.));
        CHECK(edited.option<ConfigOptionFloatOrPercent>("line_width")->value == Approx(0.42));
        CHECK(edited.opt_int("standby_temperature_delta") == -150);
        CHECK_FALSE(edited.opt_bool("enable_prime_tower"));

        CHECK(bundle.prints.current_is_dirty());
        const auto dirty = bundle.prints.current_dirty_options();
        for (const std::string &key : changed) {
            INFO(key);
            CHECK(contains(dirty, key));
        }
        CHECK_FALSE(contains(dirty, "standby_temperature_delta"));

        // Reverting one value restores the matched profile's value for it only.
        bundle.prints.get_edited_preset().config.apply_only(bundle.prints.get_selected_preset().config, { "wall_loops" });
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 2);
        CHECK(bundle.prints.current_is_dirty());

        // Discarding everything restores the matched profile exactly.
        bundle.prints.discard_current_changes();
        CHECK_FALSE(bundle.prints.current_is_dirty());
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 2);
        CHECK(bundle.prints.get_edited_preset().config.option<ConfigOptionFloatOrPercent>("line_width")->value == Approx(0.22));
    }

    SECTION("different nozzle size: geometry follows the matched profile") {
        switch_to_u1({ 0.2 });
        bundle.apply_print_settings_carry(carry);
        const DynamicPrintConfig &edited = bundle.prints.get_edited_preset().config;
        CHECK(edited.opt_int("wall_loops") == 4);
        CHECK(edited.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(40.));
        CHECK(edited.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 200. });
        CHECK(edited.option<ConfigOptionFloatOrPercent>("line_width")->value == Approx(0.22));
        CHECK(edited.opt_float("layer_height") == Approx(0.1));
        CHECK_FALSE(contains(bundle.prints.current_dirty_options(), "line_width"));
        CHECK_FALSE(contains(bundle.prints.current_dirty_options(), "layer_height"));
    }

    SECTION("round trip A -> B -> A restores the previous settings") {
        switch_to_u1({ 0.4, 0.4 });
        bundle.apply_print_settings_carry(carry);
        const PrintSettingsCarry back = bundle.capture_print_settings_carry();
        set_nozzles(bundle, { 0.4 });
        REQUIRE(bundle.prints.select_preset_by_name("Process X1C", true));
        bundle.apply_print_settings_carry(back);
        const auto dirty = bundle.prints.current_dirty_options();
        // Only the modification made before the first switch is left as a change.
        CHECK(dirty == std::vector<std::string>{ "sparse_infill_density" });
    }
}

// ---------------------------------------------------------------------------------------------
// Per-variant vectors, settings conflicts, round trips (review of the first hand test, 2026-09-28)
// ---------------------------------------------------------------------------------------------

namespace {

const std::string DDS  = "Direct Drive Standard";
const std::string DDHF = "Direct Drive High Flow";
const std::string E3D  = "Direct Drive E3D High Flow";
const std::string TPU  = "Direct Drive TPU High Flow";

// A process config with a Bambu per-extruder-variant layout and one value per variant.
DynamicPrintConfig variant_config(const std::vector<int> &ids, const std::vector<std::string> &variants, const std::vector<double> &speeds)
{
    DynamicPrintConfig cfg;
    cfg.set_key_value("print_extruder_id", new ConfigOptionInts(ids));
    cfg.set_key_value("print_extruder_variant", new ConfigOptionStrings(variants));
    cfg.set_key_value("initial_layer_speed", new ConfigOptionFloats(speeds));
    cfg.set_key_value("overhang_2_4_speed", new ConfigOptionFloats(speeds));
    return cfg;
}

} // namespace

TEST_CASE("Print settings carry: per-variant speeds", "[Preset][PrintSettingsCarry]")
{
    // X1C: one variant (the defaults), H2S: three variants of one extruder, H2D: seven over two.
    const DynamicPrintConfig x1c = variant_config({ 1 }, { DDS }, { 30. });
    const DynamicPrintConfig h2s = variant_config({ 1, 1, 1 }, { DDS, DDHF, E3D }, { 50., 51., 52. });
    const DynamicPrintConfig h2d = variant_config({ 1, 1, 1, 2, 2, 2, 2 }, { DDS, DDHF, E3D, DDS, DDHF, TPU, E3D }, { 50., 51., 52., 53., 54., 55., 56. });

    SECTION("one variant onto three: the standard entry takes it, the others keep the matched values") {
        DynamicPrintConfig                 dst = h2s;
        std::map<std::string, std::string> kept;
        const auto                         changed = carry_print_settings(dst, x1c, true, nullptr, &kept);
        CHECK(dst.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 30., 51., 52. });
        CHECK(dst.option<ConfigOptionFloats>("overhang_2_4_speed")->values == std::vector<double>{ 30., 51., 52. });
        CHECK(contains(changed, "initial_layer_speed"));
        REQUIRE(kept.count("initial_layer_speed") == 1);
        CHECK(kept["initial_layer_speed"].find("without a counterpart") != std::string::npos);
        // The layout itself stays the matched profile's.
        CHECK(dst.option<ConfigOptionStrings>("print_extruder_variant")->values == std::vector<std::string>{ DDS, DDHF, E3D });
    }

    SECTION("one variant onto two extruders: every standard entry takes it") {
        DynamicPrintConfig dst = h2d;
        carry_print_settings(dst, x1c, true);
        CHECK(dst.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 30., 51., 52., 30., 54., 55., 56. });
    }

    SECTION("same extruder and variant first, then the same variant on another extruder") {
        DynamicPrintConfig dst = h2d;
        carry_print_settings(dst, h2s, true);
        CHECK(dst.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 50., 51., 52., 50., 51., 55., 52. });
        DynamicPrintConfig back = h2s;
        carry_print_settings(back, h2d, true);
        CHECK(back.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 50., 51., 52. });
    }

    SECTION("three variants onto one: the standard entry") {
        DynamicPrintConfig src = h2s;
        src.option<ConfigOptionFloats>("initial_layer_speed")->values = { 41., 42., 43. };
        DynamicPrintConfig dst = x1c;
        carry_print_settings(dst, src, true);
        CHECK(dst.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 41. });
    }

    SECTION("Bambu variants onto flow modes (U1: standard + high flow)") {
        DynamicPrintConfig dst;
        dst.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard", "high_flow" }));
        dst.set_key_value("initial_layer_speed", new ConfigOptionFloats({ 20., 21. }));
        carry_print_settings(dst, h2s, true);
        CHECK(dst.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 50., 51. });
        DynamicPrintConfig back = h2s;
        carry_print_settings(back, dst, true);
        CHECK(back.option<ConfigOptionFloats>("initial_layer_speed")->values == std::vector<double>{ 50., 51., 52. });
    }
}

TEST_CASE("Print settings carry: never leave a combination the settings page rewrites", "[Preset][PrintSettingsCarry]")
{
    auto support = [](SupportType type, SupportMaterialStyle style) {
        DynamicPrintConfig cfg;
        cfg.set_key_value("enable_support", new ConfigOptionBool(true));
        cfg.set_key_value("support_type", new ConfigOptionEnum<SupportType>(type));
        cfg.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(style));
        return cfg;
    };

    SECTION("a tree style under normal support is not carried") {
        DynamicPrintConfig                 dst = support(stNormalAuto, smsGrid);
        std::map<std::string, std::string> kept;
        const auto changed = carry_print_settings(dst, support(stNormalAuto, smsTreeHybrid), true, nullptr, &kept);
        CHECK(dst.opt_enum<SupportMaterialStyle>("support_style") == smsGrid);
        CHECK(changed.empty());
        CHECK(kept["support_style"].find("conflict") != std::string::npos);
    }

    SECTION("type and style travel together when they fit") {
        DynamicPrintConfig dst = support(stNormalAuto, smsGrid);
        carry_print_settings(dst, support(stTreeAuto, smsTreeHybrid), true);
        CHECK(dst.opt_enum<SupportType>("support_type") == stTreeAuto);
        CHECK(dst.opt_enum<SupportMaterialStyle>("support_style") == smsTreeHybrid);
    }

    SECTION("a matched profile that already breaks a rule is left alone") {
        DynamicPrintConfig dst = support(stNormalAuto, smsTreeHybrid);
        DynamicPrintConfig src = support(stNormalAuto, smsTreeSlim);
        carry_print_settings(dst, src, true);
        CHECK(dst.opt_enum<SupportMaterialStyle>("support_style") == smsTreeSlim);
    }

    SECTION("spiral vase is not carried onto a profile whose timelapse mode forbids it") {
        DynamicPrintConfig vase;
        vase.set_key_value("spiral_mode", new ConfigOptionBool(true));
        vase.set_key_value("wall_loops", new ConfigOptionInt(1));
        vase.set_key_value("top_shell_layers", new ConfigOptionInt(0));
        vase.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
        vase.set_key_value("enable_support", new ConfigOptionBool(false));
        vase.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
        DynamicPrintConfig dst = vase;
        dst.set_key_value("spiral_mode", new ConfigOptionBool(false));
        dst.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlSmooth)); // printer-coupled, stays
        carry_print_settings(dst, vase, true);
        CHECK_FALSE(dst.opt_bool("spiral_mode"));
    }

    SECTION("spiral vase is not carried together with side stabilizers") {
        DynamicPrintConfig base;
        base.set_key_value("spiral_mode", new ConfigOptionBool(false));
        base.set_key_value("wall_loops", new ConfigOptionInt(1));
        base.set_key_value("top_shell_layers", new ConfigOptionInt(0));
        base.set_key_value("sparse_infill_density", new ConfigOptionPercent(0));
        base.set_key_value("enable_support", new ConfigOptionBool(false));
        base.set_key_value("timelapse_type", new ConfigOptionEnum<TimelapseType>(tlTraditional));
        base.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));
        DynamicPrintConfig src = base;
        src.set_key_value("spiral_mode", new ConfigOptionBool(true));
        src.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smAuto));
        DynamicPrintConfig dst = base;
        std::map<std::string, std::string> kept;
        carry_print_settings(dst, src, true, nullptr, &kept);
        CHECK_FALSE(dst.opt_bool("spiral_mode"));
        CHECK(kept["spiral_mode"].find("conflict") != std::string::npos);
        // Stabilizers off in the source: nothing blocks the vase.
        src.set_key_value("stabilizer_supports", new ConfigOptionEnum<StabilizerMode>(smOff));
        dst = base;
        carry_print_settings(dst, src, true);
        CHECK(dst.opt_bool("spiral_mode"));
    }

    SECTION("extrusion rate smoothing is not carried onto a profile with arc fitting") {
        DynamicPrintConfig src;
        src.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloats({ 300. }));
        src.set_key_value("enable_arc_fitting", new ConfigOptionBool(false));
        DynamicPrintConfig dst;
        dst.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloats({ 0. }));
        dst.set_key_value("enable_arc_fitting", new ConfigOptionBool(true)); // printer-coupled, stays
        carry_print_settings(dst, src, true);
        CHECK(dst.option<ConfigOptionFloats>("max_volumetric_extrusion_rate_slope")->values == std::vector<double>{ 0. });
    }
}

namespace {

Preset &add_printer(PresetBundle &bundle, const std::string &name, std::vector<double> nozzles)
{
    DynamicPrintConfig cfg = bundle.printers.default_preset().config;
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values = std::move(nozzles);
    Preset &printer = bundle.printers.load_preset(std::string(), name, cfg, false);
    printer.is_visible = true;
    return printer;
}

void add_process(PresetBundle &bundle, const std::string &name, const std::string &printer, int wall_loops, SupportMaterialStyle style)
{
    DynamicPrintConfig cfg = bundle.prints.default_preset().config;
    cfg.set_key_value("compatible_printers", new ConfigOptionStrings({ printer }));
    cfg.set_key_value("wall_loops", new ConfigOptionInt(wall_loops));
    cfg.set_key_value("enable_support", new ConfigOptionBool(true));
    cfg.set_key_value("support_type", new ConfigOptionEnum<SupportType>(stNormalAuto));
    cfg.set_key_value("support_style", new ConfigOptionEnum<SupportMaterialStyle>(style));
    bundle.prints.load_preset(std::string(), name, cfg, false).is_visible = true;
}

// A GUI printer switch: snapshot, select the printer, re-match (optionally overridden, like
// "Remember printer configuration" does), prefer the carry origin, apply.
void switch_printer(PresetBundle &bundle, const std::string &printer, const std::string &matcher_pick = std::string())
{
    const PrintSettingsCarry carry = bundle.capture_print_settings_carry();
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    if (!matcher_pick.empty())
        REQUIRE(bundle.prints.select_preset_by_name(matcher_pick, true));
    bundle.select_print_carry_target(carry);
    bundle.apply_print_settings_carry(carry);
}

} // namespace

TEST_CASE("Print settings carry: round trips land on the original preset", "[Preset][PrintSettingsCarry][Bundle]")
{
    PresetBundle bundle;
    add_printer(bundle, "Printer A", { 0.4 });
    add_printer(bundle, "Printer B", { 0.4, 0.4 });
    add_printer(bundle, "Printer C", { 0.4 });
    // Proc A stores a tree style under normal support, like an old user preset can.
    add_process(bundle, "Proc A", "Printer A", 4, smsTreeHybrid);
    add_process(bundle, "Proc A nearest", "Printer A", 3, smsGrid);
    add_process(bundle, "Proc B", "Printer B", 2, smsGrid);
    add_process(bundle, "Proc C", "Printer C", 5, smsSnug);

    REQUIRE(bundle.printers.select_preset_by_name("Printer A", true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(bundle.prints.select_preset_by_name("Proc A", true));
    // The user's own edit.
    bundle.prints.get_edited_preset().config.set_key_value("sparse_infill_density", new ConfigOptionPercent(42.));
    const std::vector<std::string> own_edit { "sparse_infill_density" };

    SECTION("A -> B -> A, the matcher picking another A preset") {
        switch_printer(bundle, "Printer B");
        CHECK(bundle.prints.get_edited_preset().name == "Proc B");
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 4);
        // The tree style cannot live under normal support on B: B's style is kept, not rewritten later.
        CHECK(bundle.prints.get_edited_preset().config.opt_enum<SupportMaterialStyle>("support_style") == smsGrid);

        switch_printer(bundle, "Printer A", "Proc A nearest");
        CHECK(bundle.prints.get_edited_preset().name == "Proc A");
        CHECK(bundle.prints.current_dirty_options() == own_edit);
        CHECK(bundle.prints.get_edited_preset().config.opt_enum<SupportMaterialStyle>("support_style") == smsTreeHybrid);
    }

    SECTION("A -> B -> C -> A") {
        switch_printer(bundle, "Printer B");
        switch_printer(bundle, "Printer C");
        CHECK(bundle.prints.get_edited_preset().name == "Proc C");
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 4);
        switch_printer(bundle, "Printer A", "Proc A nearest");
        CHECK(bundle.prints.get_edited_preset().name == "Proc A");
        CHECK(bundle.prints.current_dirty_options() == own_edit);
    }

    SECTION("the process last used on a printer wins when the origin does not fit") {
        // A -> B -> C -> B: the origin (Proc A) does not fit B, so B's last used process wins over
        // whatever the matcher offers.
        add_process(bundle, "Proc B other", "Printer B", 6, smsGrid);
        switch_printer(bundle, "Printer B");
        switch_printer(bundle, "Printer C");
        switch_printer(bundle, "Printer B", "Proc B other");
        CHECK(bundle.prints.get_edited_preset().name == "Proc B");
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 4);
    }

    SECTION("a manual process change starts a new origin") {
        switch_printer(bundle, "Printer B");
        // The user picks another process on A's printer later: simulate by going back and choosing
        // "Proc A nearest" by hand, then round-tripping again.
        switch_printer(bundle, "Printer A");
        REQUIRE(bundle.prints.select_preset_by_name("Proc A nearest", true));
        switch_printer(bundle, "Printer B");
        switch_printer(bundle, "Printer A", "Proc A");
        CHECK(bundle.prints.get_edited_preset().name == "Proc A nearest");
        CHECK_FALSE(bundle.prints.current_is_dirty());
    }
}

// ---------------------------------------------------------------------------------------------
// Audit with the bundled profiles: X1C 0.4 -> H2S / H2D / H2C / U1 0.4. Lists every process key
// whose previous value was not (fully) carried, with the reason, and fails on any reason outside
// the deliberate ones (denylist, nozzle geometry, variant entries without a counterpart, conflicts).
// ---------------------------------------------------------------------------------------------

namespace {

std::unique_ptr<PresetBundle> vendor_bundle(const std::string &vendor)
{
    const std::string saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("carry_audit_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    static PresetBundle library;
    static bool         library_loaded = false;
    if (!library_loaded) {
        library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSilent);
        library_loaded = true;
    }
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent, &library);
    set_data_dir(saved_data_dir);
    return bundle;
}

bool deliberate(const std::string &reason)
{
    return reason.rfind("printer-coupled", 0) == 0 || reason.rfind("nozzle geometry", 0) == 0 ||
           reason.rfind("variant entries without a counterpart", 0) == 0 || reason.rfind("conflict:", 0) == 0 ||
           reason.rfind("off on the previous printer", 0) == 0;
}

} // namespace

TEST_CASE("Print settings carry: audit X1C 0.4 onto the bundled H2S, H2D, H2C and U1 profiles", "[PrintSettingsCarry][Audit]")
{
    auto bbl = vendor_bundle("BBL");
    REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab X1 Carbon 0.4 nozzle", true));
    bbl->update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(bbl->prints.select_preset_by_name("0.20mm Standard @BBL X1C", true));
    // Make every carried key observable: the X1C values must differ from any target's.
    DynamicPrintConfig &x1c = bbl->prints.get_edited_preset().config;
    for (const char *key : { "initial_layer_speed", "top_surface_speed", "overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed",
                             "overhang_4_4_speed", "outer_wall_speed", "inner_wall_speed", "travel_speed", "default_acceleration" })
        if (auto *opt = dynamic_cast<ConfigOptionFloats *>(x1c.option(key)))
            for (double &v : opt->values)
                v = v + 7.;
        else if (auto *fp = dynamic_cast<ConfigOptionFloatsOrPercents *>(x1c.option(key)))
            for (FloatOrPercent &v : fp->values)
                v.value = v.value + 7.;
    const PrintSettingsCarry carry = bbl->capture_print_settings_carry();

    auto snapmaker = vendor_bundle("Snapmaker");
    struct Target { PresetBundle *bundle; const char *printer; const char *process; };
    for (const Target &t : { Target{ bbl.get(), "Bambu Lab H2S 0.4 nozzle", "0.20mm Standard @BBL H2S" },
                             Target{ bbl.get(), "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D" },
                             Target{ bbl.get(), "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C" },
                             Target{ snapmaker.get(), "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)" } }) {
        INFO(t.printer);
        REQUIRE(t.bundle->printers.select_preset_by_name(t.printer, true));
        t.bundle->update_compatible(PresetSelectCompatibleType::Always);
        // What the matcher lands on from an X1C 0.20mm Standard (a fresh bundle starts on the default preset).
        REQUIRE(t.bundle->prints.select_preset_by_name(t.process, true));
        const std::string matched = t.bundle->prints.get_edited_preset().name;
        std::map<std::string, std::string> kept;
        const auto changed = t.bundle->apply_print_settings_carry(carry, &kept);
        std::cout << "CARRY-AUDIT " << t.printer << " (matched \"" << matched << "\"): " << changed.size() << " carried, " << kept.size()
                  << " not (fully) carried\n";
        for (const auto &[key, reason] : kept) {
            std::cout << "CARRY-AUDIT   " << key << ": " << reason << "\n";
            INFO(key << ": " << reason);
            CHECK(deliberate(reason));
        }
        // Nothing may differ silently: every key that still differs from the X1C value is explained.
        const DynamicPrintConfig &dst = t.bundle->prints.get_edited_preset().config;
        for (const std::string &key : carry.config.keys()) {
            const ConfigOption *a = carry.config.option(key);
            const ConfigOption *b = dst.option(key);
            if (b != nullptr && !(*a == *b)) {
                INFO("silently skipped: " << key);
                CHECK(kept.count(key) == 1);
            }
        }
        for (const char *key : { "initial_layer_speed", "top_surface_speed", "overhang_2_4_speed", "overhang_3_4_speed", "outer_wall_speed" }) {
            INFO(key);
            CHECK(contains(changed, key));
        }
        // Re-select the target's matched preset for the next printer (the carry dirtied it).
        t.bundle->prints.discard_current_changes();
    }
}

// ---------------------------------------------------------------------------------------------
// Realistic user presets (the owner's third hand test): a user preset stores only the keys it
// overrides, as single values or with its own variant list, on top of a system parent. The target
// "0.24mm H2S - HexBase" declares two variants, overrides some speeds with ONE value and inherits
// the rest with THREE, so top_surface_speed / overhang_1_4_speed (inherited, 3 values, layout not
// matching the declared 2 variants) were skipped while inner_wall_speed / overhang_3_4/4_4_speed
// (overridden, 1 value) carried.
// ---------------------------------------------------------------------------------------------

namespace {

const char *USER_X1C_DRAFT_CUSTOM = R"({
    "from": "User", "inherits": "0.24mm Draft @BBL X1C", "name": "0.24mm Draft @BBL X1C - Custom",
    "print_settings_id": "0.24mm Draft @BBL X1C - Custom", "version": "2.0.0.75", "is_custom_defined": "0",
    "gap_infill_speed": ["200"], "initial_layer_infill_speed": ["50"], "initial_layer_print_height": "0.24",
    "inner_wall_speed": ["200"], "internal_solid_infill_speed": ["200"], "outer_wall_acceleration": ["2000"],
    "outer_wall_line_width": "0.5", "outer_wall_speed": ["60"], "overhang_1_4_speed": ["50"], "overhang_4_4_speed": ["20"],
    "overhang_3_4_speed": ["30"], "slowdown_for_curled_perimeters": ["0"], "sparse_infill_density": "10%",
    "sparse_infill_speed": ["200"], "top_surface_acceleration": ["200"], "top_surface_line_width": "0.5",
    "top_surface_speed": ["150"], "wall_loops": "3"
})";

const char *USER_H2S_HEXBASE = R"({
    "from": "User", "inherits": "0.24mm Standard @BBL H2S", "name": "0.24mm H2S - HexBase",
    "print_settings_id": "0.24mm H2S - HexBase", "version": "2.5.0.7",
    "gap_infill_speed": ["200"], "initial_layer_infill_speed": ["40"], "initial_layer_print_height": "0.24",
    "initial_layer_speed": ["40", "50", "50"], "inner_wall_speed": ["160"], "internal_solid_infill_speed": ["200"],
    "outer_wall_acceleration": ["2000"], "outer_wall_line_width": "0.5", "outer_wall_speed": ["60"],
    "overhang_3_4_speed": ["50"], "overhang_4_4_speed": ["30"],
    "print_extruder_id": ["1", "1"], "print_extruder_variant": ["Direct Drive Standard", "Direct Drive High Flow"],
    "slowdown_for_curled_perimeters": ["0"], "sparse_infill_density": "10%", "sparse_infill_speed": ["200"],
    "top_surface_acceleration": ["500"], "top_surface_line_width": "0.5", "wall_loops": "3"
})";

// The X1C HexBase preset as the owner has it: two declared variants on an X1C, mixed lengths.
const char *USER_X1C_HEXBASE = R"({
    "from": "User", "inherits": "0.20mm Standard @BBL X1C", "name": "0.24mm @X1C - HexBase",
    "print_settings_id": "0.24mm @X1C - HexBase", "version": "2.4.0.7", "layer_height": "0.24",
    "default_acceleration": ["5000", "5000"], "inner_wall_acceleration": ["1000"], "outer_wall_acceleration": ["2000", "1000"],
    "outer_wall_speed": ["60"], "overhang_4_4_speed": ["20", "20"], "print_extruder_id": ["1", "1"],
    "print_extruder_variant": ["Direct Drive Standard", "Direct Drive High Flow"], "sparse_infill_speed": ["350"],
    "support_interface_speed": ["50", "30"], "top_surface_acceleration": ["1000", "500"], "wall_loops": "3"
})";

void load_user_processes(PresetBundle &bundle)
{
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("carry_user_%%%%-%%%%");
    boost::filesystem::create_directories(dir / "process");
    for (const auto &[name, json] : std::vector<std::pair<std::string, const char *>>{ { "0.24mm Draft @BBL X1C - Custom", USER_X1C_DRAFT_CUSTOM },
                                                                                      { "0.24mm H2S - HexBase", USER_H2S_HEXBASE },
                                                                                      { "0.24mm @X1C - HexBase", USER_X1C_HEXBASE } }) {
        boost::nowide::ofstream out((dir / "process" / (name + ".json")).string());
        out << json;
    }
    PresetsConfigSubstitutions substitutions;
    bundle.prints.load_presets(dir.string(), "process", substitutions, ForwardCompatibilitySubstitutionRule::EnableSilent);
}

double first(const DynamicPrintConfig &cfg, const char *key)
{
    if (const auto *f = dynamic_cast<const ConfigOptionFloats *>(cfg.option(key)))
        return f->values.front();
    if (const auto *fp = dynamic_cast<const ConfigOptionFloatsOrPercents *>(cfg.option(key)))
        return fp->values.front().value;
    return -1.;
}

void audit(const char *what, const std::vector<std::string> &changed, const std::map<std::string, std::string> &kept)
{
    std::cout << "CARRY-AUDIT " << what << ": " << changed.size() << " carried, " << kept.size() << " not (fully) carried\n";
    for (const auto &[key, reason] : kept) {
        std::cout << "CARRY-AUDIT   " << key << ": " << reason << "\n";
        INFO(key << ": " << reason);
        CHECK(deliberate(reason));
    }
}

} // namespace

TEST_CASE("Print settings carry: the owner's user presets, X1C -> H2S / H2D", "[PrintSettingsCarry][Audit]")
{
    auto bbl = vendor_bundle("BBL");
    load_user_processes(*bbl);
    REQUIRE(bbl->prints.find_preset("0.24mm H2S - HexBase", false) != nullptr);

    auto start_on = [&bbl](const char *process) {
        REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab X1 Carbon 0.4 nozzle", true));
        bbl->update_compatible(PresetSelectCompatibleType::Always);
        REQUIRE(bbl->prints.select_preset_by_name(process, true));
        return bbl->capture_print_settings_carry();
    };

    SECTION("0.24mm Draft @BBL X1C - Custom -> 0.24mm H2S - HexBase") {
        const PrintSettingsCarry carry = start_on("0.24mm Draft @BBL X1C - Custom");
        CHECK(first(carry.config, "top_surface_speed") == Approx(150.));
        CHECK(first(carry.config, "overhang_1_4_speed") == Approx(50.));
        REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab H2S 0.4 nozzle", true));
        bbl->update_compatible(PresetSelectCompatibleType::Always);
        REQUIRE(bbl->prints.select_preset_by_name("0.24mm H2S - HexBase", true));
        // The shape that broke it: two declared variants, inherited speeds with three values.
        const DynamicPrintConfig &before = bbl->prints.get_edited_preset().config;
        CHECK(before.option<ConfigOptionStrings>("print_extruder_variant")->values.size() == 2);
        CHECK(before.option<ConfigOptionFloats>("top_surface_speed")->values.size() == 3);
        std::map<std::string, std::string> kept;
        const auto changed = bbl->apply_print_settings_carry(carry, &kept);
        audit("user X1C Draft Custom -> user H2S HexBase", changed, kept);
        const DynamicPrintConfig &after = bbl->prints.get_edited_preset().config;
        CHECK(first(after, "top_surface_speed") == Approx(150.));
        CHECK(first(after, "overhang_1_4_speed") == Approx(50.));
        CHECK(first(after, "inner_wall_speed") == Approx(200.));
        CHECK(first(after, "overhang_3_4_speed") == Approx(30.));
        CHECK(first(after, "overhang_4_4_speed") == Approx(20.));
        const auto dirty = bbl->prints.current_dirty_options();
        for (const char *key : { "top_surface_speed", "overhang_1_4_speed", "inner_wall_speed", "overhang_4_4_speed" }) {
            INFO(key);
            CHECK(contains(dirty, key));
        }
    }

    SECTION("0.24mm @X1C - HexBase -> the H2D match") {
        const PrintSettingsCarry carry = start_on("0.24mm @X1C - HexBase");
        REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab H2D 0.4 nozzle", true));
        bbl->update_compatible(PresetSelectCompatibleType::Always);
        std::map<std::string, std::string> kept;
        const auto changed = bbl->apply_print_settings_carry(carry, &kept);
        audit((std::string("user X1C HexBase -> ") + bbl->prints.get_edited_preset().name).c_str(), changed, kept);
        const DynamicPrintConfig &after = bbl->prints.get_edited_preset().config;
        const auto *outer = after.option<ConfigOptionFloats>("outer_wall_speed");
        const auto &variants = after.option<ConfigOptionStrings>("print_extruder_variant")->values;
        REQUIRE(outer->values.size() == variants.size());
        for (size_t i = 0; i < variants.size(); ++i)
            if (variants[i] == DDS) {
                INFO("entry " << i);
                CHECK(outer->values[i] == Approx(60.));
            }
        CHECK(first(after, "sparse_infill_speed") == Approx(350.));
    }
}

// Owner decision 2026-11-05 (#854): an H2C -> H3C switch carried the H2C's accelerations and travel speed into the H3C's
// Standard column (travel 1000, default 8000, outer 5000, inner 0). Accelerations and travel speed / jerk now stay with
// the matched profile when the printer model changes; infill and everything else still carry.
TEST_CASE("Print settings carry: accelerations and travel stay with the printer model", "[Preset][PrintSettingsCarry]")
{
    SECTION("the key set")
    {
        for (const char *key : { "default_acceleration", "outer_wall_acceleration", "inner_wall_acceleration", "travel_acceleration",
                                 "initial_layer_acceleration", "initial_layer_travel_acceleration", "first_layer_travel_acceleration",
                                 "top_surface_acceleration", "bridge_acceleration", "sparse_infill_acceleration",
                                 "internal_solid_infill_acceleration", "travel_speed", "travel_speed_z", "initial_layer_travel_speed",
                                 "travel_jerk", "first_layer_travel_jerk" }) {
            INFO(key);
            CHECK(print_carry_is_motion_key(key));
        }
        for (const char *key : { "outer_wall_speed", "sparse_infill_pattern", "sparse_infill_density", "wall_loops", "initial_layer_speed",
                                 "overhang_ramp_acceleration" }) {
            INFO(key);
            CHECK_FALSE(print_carry_is_motion_key(key));
        }
    }
    SECTION("config rule: another model keeps them, the same model carries them")
    {
        DynamicPrintConfig src, dst;
        for (DynamicPrintConfig *c : { &src, &dst }) {
            c->set_key_value("default_acceleration", new ConfigOptionFloats{ c == &src ? 8000. : 20000. });
            c->set_key_value("travel_speed", new ConfigOptionFloats{ c == &src ? 1000. : 1400. });
            c->set_key_value("sparse_infill_density", new ConfigOptionPercent(c == &src ? 25. : 15.));
        }
        DynamicPrintConfig other = dst;
        std::map<std::string, std::string> kept;
        const auto changed = carry_print_settings(other, src, true, nullptr, &kept, false);
        CHECK(other.option<ConfigOptionFloats>("default_acceleration")->values.front() == Approx(20000.));
        CHECK(other.option<ConfigOptionFloats>("travel_speed")->values.front() == Approx(1400.));
        CHECK(other.option<ConfigOptionPercent>("sparse_infill_density")->value == Approx(25.));
        CHECK(kept.at("default_acceleration").rfind("printer-coupled", 0) == 0);
        CHECK(std::find(changed.begin(), changed.end(), "sparse_infill_density") != changed.end());
        DynamicPrintConfig same = dst;
        carry_print_settings(same, src, true, nullptr, nullptr, true);
        CHECK(same.option<ConfigOptionFloats>("default_acceleration")->values.front() == Approx(8000.));
    }
    SECTION("H2C 0.20mm Standard -> H3C 0.4: the H3C keeps its accelerations and travel, every column")
    {
        auto bbl = vendor_bundle("BBL");
        REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab H2C 0.4 nozzle", true));
        bbl->update_compatible(PresetSelectCompatibleType::Always);
        REQUIRE(bbl->prints.select_preset_by_name("0.20mm Standard @BBL H2C", true));
        const PrintSettingsCarry carry = bbl->capture_print_settings_carry();
        CHECK(carry.from_printer_model == "Bambu Lab H2C");
        REQUIRE(bbl->printers.select_preset_by_name("Bambu Lab H3C 0.4 nozzle", true));
        bbl->update_compatible(PresetSelectCompatibleType::Always);
        REQUIRE(bbl->prints.select_preset_by_name("0.20mm Standard @BBL H3C", true));
        std::map<std::string, std::string> kept;
        bbl->apply_print_settings_carry(carry, &kept);
        const DynamicPrintConfig &h3c = bbl->prints.get_edited_preset().config;
        for (const auto &[key, values] : std::vector<std::pair<const char *, double>>{ { "default_acceleration", 20000. },
                                                                                       { "travel_acceleration", 25000. },
                                                                                       { "outer_wall_acceleration", 7000. },
                                                                                       { "inner_wall_acceleration", 12000. },
                                                                                       { "travel_speed", 1400. },
                                                                                       { "initial_layer_travel_acceleration", 6000. } }) {
            INFO(key);
            const auto *opt = h3c.option<ConfigOptionFloats>(key);
            REQUIRE(opt != nullptr);
            REQUIRE(opt->values.size() == 3);
            for (double v : opt->values)
                CHECK(v == Approx(values));
        }
        for (const auto &[key, reason] : kept) {
            INFO(key << ": " << reason);
            CHECK(deliberate(reason));
        }
        bbl->prints.discard_current_changes();
    }
}

// Owner hand test 2026-12-24 (#1636): "Acceleration near overhangs" went back to 0 on a switch to another printer model.
namespace {

const char *RAMP = "overhang_ramp_acceleration";

std::vector<FloatOrPercent> ramp_values(const DynamicPrintConfig &config)
{
    const auto *opt = config.option<ConfigOptionFloatsOrPercents>(RAMP);
    REQUIRE(opt != nullptr);
    REQUIRE_FALSE(opt->values.empty());
    return opt->values;
}

void check_ramp(const DynamicPrintConfig &config, const FloatOrPercent &expected)
{
    for (const FloatOrPercent &v : ramp_values(config)) {
        CHECK(v.percent == expected.percent);
        CHECK(v.value == expected.value);
    }
}

void set_ramp(DynamicPrintConfig &config, const FloatOrPercent &value)
{
    auto *opt = config.option<ConfigOptionFloatsOrPercents>(RAMP, true);
    opt->values.assign(std::max<size_t>(1, opt->values.size()), value);
}

void select_printer(PresetBundle &bundle, const char *printer, const char *process)
{
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(bundle.prints.select_preset_by_name(process, true));
}

} // namespace

TEST_CASE("Print settings carry: acceleration near overhangs stays on over a printer switch", "[Preset][PrintSettingsCarry][OverhangRamp]")
{
    auto bbl       = vendor_bundle("BBL");
    auto snapmaker = vendor_bundle("Snapmaker");
    struct Target { PresetBundle *bundle; const char *printer; const char *process; };
    const std::vector<Target> targets { { bbl.get(), "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D" },
                                        { bbl.get(), "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C" },
                                        { snapmaker.get(), "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)" },
                                        { bbl.get(), "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C" } };
    for (const FloatOrPercent &value : { FloatOrPercent{ 2000., false }, FloatOrPercent{ 30., true } }) {
        select_printer(*bbl, "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C");
        set_ramp(bbl->prints.get_edited_preset().config, value);
        PrintSettingsCarry carry = bbl->capture_print_settings_carry();
        for (const Target &t : targets) {
            INFO(t.printer);
            select_printer(*t.bundle, t.printer, t.process);
            check_ramp(t.bundle->prints.get_edited_preset().config, { 0., false });
            const double outer = first(t.bundle->prints.get_edited_preset().config, "outer_wall_acceleration");
            t.bundle->apply_print_settings_carry(carry);
            check_ramp(t.bundle->prints.get_edited_preset().config, value);
            // Marked as a change of the preset, so a project saved now names it.
            CHECK(contains(t.bundle->prints.current_dirty_options(), RAMP));
            // The printer's own accelerations still stay.
            CHECK(first(t.bundle->prints.get_edited_preset().config, "outer_wall_acceleration") == outer);
            // On to the next printer from here, as the user would.
            carry = t.bundle->capture_print_settings_carry();
            t.bundle->prints.discard_current_changes();
        }
    }
}

TEST_CASE("Print settings carry: acceleration near overhangs per flow type", "[Preset][PrintSettingsCarry][OverhangRamp]")
{
    const FloatOrPercent off{ 0., false }, on{ 2000., false }, other{ 1500., false };
    DynamicPrintConfig   src, dst;
    src.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard" }));
    dst.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard", "high_flow" }));
    src.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ on });
    dst.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ off, off });

    SECTION("a flow type the previous printer lacks is switched on too")
    {
        std::map<std::string, std::string> kept;
        const auto changed = carry_print_settings(dst, src, true, nullptr, &kept, false);
        check_ramp(dst, on);
        CHECK(contains(changed, RAMP));
        CHECK(kept.count(RAMP) == 0);
    }
    SECTION("off for one flow type stays off for that one")
    {
        src.set_key_value("process_flow_support", new ConfigOptionStrings({ "standard", "high_flow" }));
        src.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ on, off });
        dst.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ off, other });
        carry_print_settings(dst, src, true, nullptr, nullptr, false);
        CHECK(ramp_values(dst)[0].value == 2000.);
        CHECK(ramp_values(dst)[1].value == 0.);
    }
    SECTION("off on the previous printer does not switch it off in the new printer's own preset")
    {
        src.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ off });
        dst.set_key_value(RAMP, new ConfigOptionFloatsOrPercents{ other, other });
        for (const bool same_model : { false, true }) {
            const auto changed = carry_print_settings(dst, src, true, nullptr, nullptr, same_model);
            check_ramp(dst, other);
            CHECK_FALSE(contains(changed, RAMP));
        }
    }
}

TEST_CASE("A project with acceleration near overhangs keeps it when opened and on the next printer", "[Preset][PrintSettingsCarry][OverhangRamp]")
{
    const FloatOrPercent value{ 2000., false };
    DynamicPrintConfig   project;
    {
        auto bbl = vendor_bundle("BBL");
        select_printer(*bbl, "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C");
        set_ramp(bbl->prints.get_edited_preset().config, value);
        bbl->prints.update_dirty();
        project = bbl->full_config_secure();
    }
    // The project names it as changed; what it does not name goes back to the profile when it is opened.
    const auto *different = project.option<ConfigOptionStrings>("different_settings_to_system");
    REQUIRE(different != nullptr);
    REQUIRE_FALSE(different->values.empty());
    CHECK(different->values.front().find(RAMP) != std::string::npos);

    auto bundle = vendor_bundle("BBL");
    const t_config_option_keys file_keys = project.keys();
    DynamicPrintConfig         config;
    config.apply(FullPrintConfig::defaults());
    config += std::move(project);
    bundle->load_config_model("overhang_ramp_project.3mf", std::move(config), Semver(), &file_keys);
    REQUIRE(bundle->printers.get_edited_preset().config.opt_string("printer_model") == "Bambu Lab H3C");
    check_ramp(bundle->prints.get_edited_preset().config, value);

    const PrintSettingsCarry carry = bundle->capture_print_settings_carry();
    select_printer(*bundle, "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C");
    bundle->apply_print_settings_carry(carry);
    check_ramp(bundle->prints.get_edited_preset().config, value);
    check_ramp(bundle->full_config_secure(), value);
}

// Orca #18556: the stock presets hold a 100% overhang speed that was dropped on load until the setting was ported.
TEST_CASE("Stock processes load their 100% overhang speed", "[Preset][Bundle][orca18556]")
{
    struct Stock { const char *vendor; const char *process; double value; };
    std::map<std::string, std::unique_ptr<PresetBundle>> bundles;
    for (const Stock &stock : { Stock{ "BBL", "0.20mm Standard @BBL X1C", 50. },        // a scalar
                                Stock{ "BBL", "0.20mm Standard @BBL H2D", 10. },        // one value per nozzle and flow variant
                                Stock{ "Anycubic", "0.20mm High Quality @Anycubic Kobra 4 0.4 nozzle", 10. },
                                Stock{ "Creality", "0.20mm Standard @Creality K2 0.4 nozzle", 25. },
                                Stock{ "Z-Bolt", "0.20mm Standard @Z-Bolt S800", 50. },
                                Stock{ "Snapmaker", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", 50. },
                                Stock{ "Creality", "0.08mm HueForge @Creality K2 0.4 nozzle", 0. } }) { // holds none
        INFO(stock.process);
        std::unique_ptr<PresetBundle> &bundle = bundles[stock.vendor];
        if (!bundle)
            bundle = vendor_bundle(stock.vendor);
        const Preset *preset = bundle->prints.find_preset(stock.process, false);
        REQUIRE(preset != nullptr);
        const auto *speed = preset->config.option<ConfigOptionFloatsOrPercents>("overhang_totally_speed");
        const auto *other = preset->config.option<ConfigOptionFloatsOrPercents>("overhang_4_4_speed");
        REQUIRE(speed != nullptr);
        REQUIRE(other != nullptr);
        CHECK(speed->values.size() == other->values.size());
        for (const FloatOrPercent &value : speed->values)
            CHECK(value == FloatOrPercent{ stock.value, false });
    }
}

TEST_CASE("A project saved without the 100% overhang speed takes its preset's", "[Preset][ProjectPreset][orca18556]")
{
    DynamicPrintConfig project;
    {
        auto bbl = vendor_bundle("BBL");
        select_printer(*bbl, "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C");
        project = bbl->full_config_secure();
    }
    project.erase("overhang_totally_speed");
    auto                       bundle    = vendor_bundle("BBL");
    const t_config_option_keys file_keys = project.keys();
    DynamicPrintConfig         config;
    config.apply(FullPrintConfig::defaults());
    config += std::move(project);
    bundle->load_config_model("no_totally_speed.3mf", std::move(config), Semver(), &file_keys);
    const Preset &edited = bundle->prints.get_edited_preset();
    REQUIRE(edited.name == "0.20mm Standard @BBL X1C");
    CHECK(edited.config.option<ConfigOptionFloatsOrPercents>("overhang_totally_speed")->values.front() == FloatOrPercent{ 50., false });
    CHECK_FALSE(bundle->prints.current_is_dirty());
}

// ---------------------------------------------------------------------------------------------
// Each printer's own values (owner report 2026-12-31): a U1 project with the prime tower off, flush into infill on and
// Exclude objects off lost all three on the way U1 -> X1C -> U1.
// ---------------------------------------------------------------------------------------------

namespace {

void add_model_printer(PresetBundle &bundle, const std::string &name, const std::string &model, std::vector<double> nozzles)
{
    add_printer(bundle, name, std::move(nozzles)).config.set_key_value("printer_model", new ConfigOptionString(model));
}

// A process with the prime tower on, flushing into infill off and Exclude objects on, as the U1 profiles have them.
void add_tower_process(PresetBundle &bundle, const std::string &name, const std::vector<std::string> &printers, double tower_width)
{
    DynamicPrintConfig cfg = bundle.prints.default_preset().config;
    cfg.set_key_value("compatible_printers", new ConfigOptionStrings(printers));
    cfg.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    cfg.set_key_value("prime_tower_width", new ConfigOptionFloat(tower_width));
    cfg.set_key_value("flush_into_infill", new ConfigOptionBool(false));
    cfg.set_key_value("exclude_object", new ConfigOptionBool(true));
    cfg.set_key_value("enable_arc_fitting", new ConfigOptionBool(true));
    bundle.prints.load_preset(std::string(), name, cfg, false).is_visible = true;
}

const std::vector<std::string> OWN_KEYS { "enable_prime_tower", "exclude_object", "flush_into_infill" };

void set_own_values(DynamicPrintConfig &config)
{
    config.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    config.set_key_value("flush_into_infill", new ConfigOptionBool(true));
    config.set_key_value("exclude_object", new ConfigOptionBool(false));
}

// own: the values of set_own_values(), otherwise the profile's.
void check_own_values(const PresetBundle &bundle, bool own)
{
    const DynamicPrintConfig &config = bundle.prints.get_edited_preset().config;
    CHECK(config.opt_bool("enable_prime_tower") == !own);
    CHECK(config.opt_bool("flush_into_infill") == own);
    CHECK(config.opt_bool("exclude_object") == !own);
}

PresetBundle own_values_bundle()
{
    PresetBundle bundle;
    add_model_printer(bundle, "U1", "Snapmaker U1", { 0.4, 0.4, 0.4, 0.4 });
    add_model_printer(bundle, "U1 - Copy", "Snapmaker U1", { 0.4, 0.4, 0.4, 0.4 });
    add_model_printer(bundle, "U1 0.6", "Snapmaker U1", { 0.6, 0.6, 0.6, 0.6 });
    add_model_printer(bundle, "U1 one tool 0.6", "Snapmaker U1", { 0.4, 0.4, 0.4, 0.6 });
    add_model_printer(bundle, "U1 two tools", "Snapmaker U1", { 0.4, 0.4 });
    add_model_printer(bundle, "X1C", "Bambu Lab X1 Carbon", { 0.4 });
    add_model_printer(bundle, "Other four tools", "Other", { 0.4, 0.4, 0.4, 0.4 });
    add_tower_process(bundle, "Proc U1", { "U1", "U1 - Copy", "U1 0.6", "U1 one tool 0.6", "U1 two tools" }, 35.);
    add_tower_process(bundle, "Proc U1 other", { "U1", "U1 - Copy" }, 20.);
    add_tower_process(bundle, "Proc X1C", { "X1C" }, 60.);
    add_tower_process(bundle, "Proc Other", { "Other four tools" }, 50.);
    select_printer(bundle, "U1", "Proc U1");
    return bundle;
}

// switch_printer(), returning the keys the "Kept N process settings" note counts.
std::vector<std::string> switch_printer_counted(PresetBundle &bundle, const std::string &printer)
{
    const PrintSettingsCarry carry = bundle.capture_print_settings_carry();
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    bundle.select_print_carry_target(carry);
    return bundle.apply_print_settings_carry(carry);
}

} // namespace

TEST_CASE("Print settings carry: which values return with their printer", "[Preset][PrintSettingsCarry][PrinterOwnValues]")
{
    for (const char *key : { "enable_prime_tower", "prime_tower_width", "wipe_tower_rotation_angle", "flush_into_infill", "exclude_object",
                             "ooze_prevention", "timelapse_type", "enable_arc_fitting", "xy_hole_compensation", "notes" }) {
        INFO(key);
        CHECK(print_carry_returns_with_printer(key));
    }
    // Which printers the preset is for, its layout, the calibration's switch; and everything that is carried anyway.
    for (const char *key : { "inherits", "compatible_printers", "compatible_printers_condition", "compatible_prints", "compatible_prints_condition",
                             "print_extruder_id", "print_extruder_variant", "process_flow_support", "calib_flowrate_topinfill_special_order",
                             "wall_loops", "outer_wall_speed", "default_acceleration", "overhang_ramp_acceleration" }) {
        INFO(key);
        CHECK_FALSE(print_carry_returns_with_printer(key));
    }
}

TEST_CASE("Print settings carry: a printer gets its own values back when it is selected again", "[Preset][PrintSettingsCarry][PrinterOwnValues]")
{
    PresetBundle        bundle = own_values_bundle();
    DynamicPrintConfig &edited = bundle.prints.get_edited_preset().config;
    set_own_values(edited);

    SECTION("U1 -> X1C -> U1: put back as unsaved changes, and the X1C never had them")
    {
        switch_printer(bundle, "X1C");
        CHECK(bundle.prints.get_edited_preset().name == "Proc X1C");
        check_own_values(bundle, false);
        CHECK_FALSE(bundle.prints.current_is_dirty());

        const auto counted = switch_printer_counted(bundle, "U1");
        CHECK(bundle.prints.get_edited_preset().name == "Proc U1");
        check_own_values(bundle, true);
        CHECK(bundle.prints.current_dirty_options() == OWN_KEYS);
        for (const std::string &key : OWN_KEYS) {
            INFO(key);
            CHECK(std::count(counted.begin(), counted.end(), key) == 1);
        }

        // Revertable: one by one, and all of them.
        edited.apply_only(bundle.prints.get_selected_preset().config, { "enable_prime_tower" });
        CHECK(edited.opt_bool("enable_prime_tower"));
        CHECK(edited.opt_bool("flush_into_infill"));
        bundle.prints.discard_current_changes();
        check_own_values(bundle, false);
    }

    SECTION("U1 -> X1C -> a user's copy of the U1, the owner's case")
    {
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1 - Copy");
        check_own_values(bundle, true);
        CHECK(bundle.prints.current_dirty_options() == OWN_KEYS);
        // And the U1 itself is that same printer.
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1");
        check_own_values(bundle, true);
    }

    SECTION("straight from the U1 to its copy")
    {
        switch_printer(bundle, "U1 - Copy");
        check_own_values(bundle, true);
        CHECK(bundle.prints.current_dirty_options() == OWN_KEYS);
    }

    SECTION("through several other printers")
    {
        for (const char *other : { "X1C", "Other four tools", "X1C" }) {
            INFO(other);
            switch_printer(bundle, other);
            check_own_values(bundle, false);
        }
        switch_printer(bundle, "U1");
        check_own_values(bundle, true);
    }

    SECTION("not on other nozzle sizes, another number of tools or another model")
    {
        for (const char *other : { "U1 0.6", "U1 one tool 0.6", "U1 two tools", "Other four tools" }) {
            DYNAMIC_SECTION(other)
            {
                switch_printer(bundle, other);
                check_own_values(bundle, false);
                switch_printer(bundle, "X1C");
                switch_printer(bundle, other);
                check_own_values(bundle, false);
            }
        }
    }

    SECTION("each printer has its own: a change on the X1C stays there")
    {
        switch_printer(bundle, "X1C");
        edited.set_key_value("prime_tower_width", new ConfigOptionFloat(44.));
        edited.set_key_value("flush_into_infill", new ConfigOptionBool(true));
        edited.set_key_value("exclude_object", new ConfigOptionBool(true));
        switch_printer(bundle, "U1");
        check_own_values(bundle, true);
        CHECK_THAT(edited.opt_float("prime_tower_width"), Catch::Matchers::WithinAbs(35., 1e-9));
        switch_printer(bundle, "X1C");
        CHECK_THAT(edited.opt_float("prime_tower_width"), Catch::Matchers::WithinAbs(44., 1e-9));
        CHECK(edited.opt_bool("flush_into_infill"));
        CHECK(edited.opt_bool("enable_prime_tower"));
    }

    SECTION("discarding everything on the X1C is about the X1C")
    {
        switch_printer(bundle, "X1C");
        bundle.prints.discard_current_changes();
        switch_printer(bundle, "U1");
        check_own_values(bundle, true);
    }

    SECTION("discarded on the U1: they do not come back later")
    {
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1");
        bundle.prints.discard_current_changes();
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1");
        check_own_values(bundle, false);
        CHECK_FALSE(bundle.prints.current_is_dirty());
    }

    SECTION("one reverted on the U1: the others still come back")
    {
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1");
        edited.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
        switch_printer(bundle, "X1C");
        switch_printer(bundle, "U1");
        CHECK(bundle.prints.current_dirty_options() == std::vector<std::string>{ "exclude_object", "flush_into_infill" });
    }

    SECTION("another process on the way back gets them too; what that process sets itself stays")
    {
        switch_printer(bundle, "X1C");
        // The process the values were set on can no longer be picked.
        bundle.prints.find_preset("Proc U1", false, true)->is_visible = false;
        const PrintSettingsCarry carry = bundle.capture_print_settings_carry();
        REQUIRE(bundle.printers.select_preset_by_name("U1", true));
        bundle.update_compatible(PresetSelectCompatibleType::Never);
        REQUIRE(bundle.prints.select_preset_by_name("Proc U1 other", true));
        bundle.select_print_carry_target(carry);
        bundle.apply_print_settings_carry(carry);
        REQUIRE(bundle.prints.get_edited_preset().name == "Proc U1 other");
        check_own_values(bundle, true);
        CHECK_THAT(edited.opt_float("prime_tower_width"), Catch::Matchers::WithinAbs(20., 1e-9));
    }

    SECTION("a carried setting that needs the printer's own value comes back with it")
    {
        // Extrusion rate smoothing needs arc fitting off, which the X1C's process has on.
        edited.set_key_value("enable_arc_fitting", new ConfigOptionBool(false));
        edited.set_key_value("max_volumetric_extrusion_rate_slope", new ConfigOptionFloats({ 300. }));
        switch_printer(bundle, "X1C");
        CHECK(edited.opt_bool("enable_arc_fitting"));
        CHECK(edited.option<ConfigOptionFloats>("max_volumetric_extrusion_rate_slope")->values == std::vector<double>{ 0. });
        switch_printer(bundle, "U1");
        CHECK_FALSE(edited.opt_bool("enable_arc_fitting"));
        CHECK(edited.option<ConfigOptionFloats>("max_volumetric_extrusion_rate_slope")->values == std::vector<double>{ 300. });
    }

    SECTION("a list of another length is left alone")
    {
        PrintSettingsCarry carry = bundle.capture_print_settings_carry();
        carry.own_values.set_key_value("wiping_volumes_extruders", new ConfigOptionFloats({ 1., 2., 3. }));
        const auto before = edited.option<ConfigOptionFloats>("wiping_volumes_extruders")->values;
        REQUIRE(before.size() != 3);
        bundle.prints.discard_current_changes();
        bundle.apply_print_settings_carry(carry);
        CHECK(edited.option<ConfigOptionFloats>("wiping_volumes_extruders")->values == before);
        check_own_values(bundle, true);
    }

    SECTION("a new project does not get them")
    {
        switch_printer(bundle, "X1C");
        bundle.reset_project_embedded_presets(); // what Plater::priv::reset() does
        switch_printer(bundle, "U1");
        check_own_values(bundle, false);
    }
}

TEST_CASE("Print settings carry: generic printers are told apart by preset", "[Preset][PrintSettingsCarry][PrinterOwnValues]")
{
    PresetBundle bundle;
    VendorProfile custom(PRESET_CUSTOM_VENDOR);
    VendorProfile::PrinterModel model;
    model.id = model.name = "Generic Klipper Printer";
    custom.models.push_back(model);
    bundle.vendors.emplace(custom.id, custom);
    add_model_printer(bundle, "My first machine", "Generic Klipper Printer", { 0.4 });
    add_model_printer(bundle, "My second machine", "Generic Klipper Printer", { 0.4 });
    add_model_printer(bundle, "No model", "", { 0.4 });
    add_model_printer(bundle, "No model either", "", { 0.4 });
    add_tower_process(bundle, "Proc", { "My first machine", "My second machine", "No model", "No model either" }, 35.);

    for (const auto &[one, other] : std::vector<std::pair<std::string, std::string>>{ { "My first machine", "My second machine" },
                                                                                      { "No model", "No model either" } }) {
        INFO(one);
        select_printer(bundle, one.c_str(), "Proc");
        bundle.prints.discard_current_changes();
        set_own_values(bundle.prints.get_edited_preset().config);
        // The process fits both and stays selected; its tower settings do not go along.
        switch_printer(bundle, other);
        check_own_values(bundle, false);
        switch_printer(bundle, one);
        check_own_values(bundle, true);
    }
}

TEST_CASE("Print settings carry: a printer's own values belong to the open project", "[Preset][PrintSettingsCarry][PrinterOwnValues][ProjectPresetState]")
{
    // Two open projects, both left on the X1C with the same presets; only the first one was on the U1 with changes.
    PresetBundle bundle = own_values_bundle();
    set_own_values(bundle.prints.get_edited_preset().config);
    switch_printer(bundle, "X1C");
    const PresetBundle::ProjectPresetState first = bundle.capture_project_presets();
    CHECK(bundle.project_presets_current(first));

    bundle.reset_project_embedded_presets(); // the second project starts
    const PresetBundle::ProjectPresetState second = bundle.capture_project_presets();
    CHECK_FALSE(bundle.project_presets_current(first));
    switch_printer(bundle, "U1");
    check_own_values(bundle, false);

    bundle.restore_project_presets(first);
    CHECK(bundle.project_presets_current(first));
    switch_printer(bundle, "U1");
    check_own_values(bundle, true);

    bundle.restore_project_presets(second);
    CHECK(bundle.project_presets_current(second));
    switch_printer(bundle, "U1");
    check_own_values(bundle, false);
}

TEST_CASE("A U1 project opened on another printer gives the U1 its settings back", "[Preset][PrintSettingsCarry][PrinterOwnValues]")
{
    const char *U1       = "Snapmaker U1 (0.4 nozzle)";
    const char *U1_COPY  = "Snapmaker U1 (0.4 nozzle) - Copy";
    const char *J1       = "Snapmaker J1 (0.4 nozzle)";
    const char *PROCESS  = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)";

    DynamicPrintConfig project, plain_project;
    {
        auto bundle = vendor_bundle("Snapmaker");
        select_printer(*bundle, U1, PROCESS);
        check_own_values(*bundle, false);
        plain_project = bundle->full_config_secure();
        set_own_values(bundle->prints.get_edited_preset().config);
        bundle->prints.update_dirty();
        project = bundle->full_config_secure();
    }

    auto bundle = vendor_bundle("Snapmaker");
    {
        // What "Save as" on the U1 makes.
        DynamicPrintConfig copy = bundle->printers.find_preset(U1, false, true)->config;
        copy.set_key_value("inherits", new ConfigOptionString(U1));
        Preset &preset    = bundle->printers.load_preset(std::string(), U1_COPY, copy, false);
        preset.is_visible = true;
    }
    auto open = [&bundle](DynamicPrintConfig settings) {
        const t_config_option_keys file_keys = settings.keys();
        DynamicPrintConfig         config;
        config.apply(FullPrintConfig::defaults());
        config += std::move(settings);
        bundle->load_config_model("u1_project.3mf", std::move(config), Semver(), &file_keys);
    };
    // The printer's own values among the unsaved changes.
    auto own_changes = [&bundle]() {
        std::vector<std::string> keys = bundle->prints.current_dirty_options();
        keys.erase(std::remove_if(keys.begin(), keys.end(), [](const std::string &key) { return !print_carry_returns_with_printer(key); }), keys.end());
        return keys;
    };
    open(project);
    REQUIRE(bundle->printers.get_edited_preset().name == U1);
    REQUIRE(bundle->prints.get_edited_preset().name == PROCESS);
    check_own_values(*bundle, true);
    REQUIRE(own_changes() == OWN_KEYS);

    SECTION("the app switches to the J1, the user picks the copy of the U1")
    {
        switch_printer(*bundle, J1);
        CHECK(own_changes().empty());
        switch_printer(*bundle, U1_COPY);
        CHECK(bundle->prints.get_edited_preset().name == PROCESS);
        check_own_values(*bundle, true);
        CHECK(own_changes() == OWN_KEYS);
    }

    SECTION("the app switches to the copy of the U1")
    {
        switch_printer(*bundle, U1_COPY);
        check_own_values(*bundle, true);
        CHECK(own_changes() == OWN_KEYS);
    }

    SECTION("another U1 project opened from the J1 keeps its own")
    {
        switch_printer(*bundle, J1);
        open(plain_project);
        check_own_values(*bundle, false);
        switch_printer(*bundle, J1);
        switch_printer(*bundle, U1);
        check_own_values(*bundle, false);
    }
}
