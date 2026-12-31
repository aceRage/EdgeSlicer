// Object filament overrides PR 1 (tests/design_object_filament_overrides.md): the obj_* keys, how an object's
// value is resolved (object > Process tab > filament), how the values go into one filament's slot, and the 3MF
// round trip of object-level and process-level values. The G-code side is in fff_print/test_object_filament_overrides.cpp.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/ObjectFilamentOverrides.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <string_view>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

std::vector<std::string> obj_override_keys()
{
    std::vector<std::string> out;
    for (const std::string &key : PrintObjectConfig().keys())
        if (key.rfind("obj_", 0) == 0)
            out.push_back(key);
    return out;
}

// PrintObject::object_config_from_model_object: the Process tab's object options, then the object's own.
PrintObjectConfig resolve_levels(const DynamicPrintConfig &process, const DynamicPrintConfig &object)
{
    PrintObjectConfig config;
    config.apply(process, true);
    config.apply(object, true);
    return config;
}

} // namespace

TEST_CASE("Object filament overrides follow the filament by default", "[ObjectFilamentOverrides][Config]")
{
    const std::vector<std::string> keys = obj_override_keys();
    REQUIRE(keys.size() == 32);
    CHECK_FALSE(resolve_object_filament_overrides(PrintObjectConfig()).any());

    const std::vector<std::string> &process_keys = Preset::print_options();
    for (const std::string &key : keys) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        CHECK(def->category == "Filament overrides");
        // The Process tab (global) level: a process preset option.
        CHECK(std::find(process_keys.begin(), process_keys.end(), key) != process_keys.end());
    }
}

TEST_CASE("An object's filament override wins over the Process tab's", "[ObjectFilamentOverrides][Config]")
{
    DynamicPrintConfig process;
    process.set_deserialize_strict({ { "obj_retraction_length", "1.5" }, { "obj_z_hop", "0.3" }, { "obj_wipe", "off" } });
    DynamicPrintConfig object;
    object.set_deserialize_strict({ { "obj_retraction_length", "2" }, { "obj_wipe", "on" }, { "obj_z_hop_types", "Spiral Lift" } });

    SECTION("nothing set: every value follows the filament")
    {
        CHECK_FALSE(resolve_object_filament_overrides(resolve_levels(DynamicPrintConfig(), DynamicPrintConfig())).any());
    }
    SECTION("Process tab only: its values for every object")
    {
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, DynamicPrintConfig()));
        REQUIRE(v.retraction_length);
        CHECK_THAT(*v.retraction_length, WithinAbs(1.5, 1e-9));
        REQUIRE(v.z_hop);
        CHECK_THAT(*v.z_hop, WithinAbs(0.3, 1e-9));
        REQUIRE(v.wipe);
        CHECK_FALSE(*v.wipe);
        CHECK_FALSE(v.z_hop_type);
        CHECK_FALSE(v.retraction_speed);
    }
    SECTION("object and Process tab: the object wins where it sets a value")
    {
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
        REQUIRE(v.retraction_length);
        CHECK_THAT(*v.retraction_length, WithinAbs(2., 1e-9));
        REQUIRE(v.wipe);
        CHECK(*v.wipe);
        REQUIRE(v.z_hop_type);
        CHECK(*v.z_hop_type == int(ZHopType::zhtSpiral));
        // Not set on the object: the Process tab's.
        REQUIRE(v.z_hop);
        CHECK_THAT(*v.z_hop, WithinAbs(0.3, 1e-9));
    }
    SECTION("an object set back to -1 / Follow follows the filament again, not the Process tab")
    {
        DynamicPrintConfig follow;
        follow.set_deserialize_strict({ { "obj_retraction_length", "-1" }, { "obj_wipe", "follow" } });
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, follow));
        CHECK_FALSE(v.retraction_length);
        CHECK_FALSE(v.wipe);
    }
}

TEST_CASE("Object filament overrides go into the printing filament's slot only", "[ObjectFilamentOverrides]")
{
    // The generator's copy after Print::apply: one value per filament, the filament overrides already in.
    PrintConfig config;
    config.retraction_length.values  = { 0.8, 1.2 };
    config.retraction_speed.values   = { 30., 40. };
    config.z_hop.values              = { 0.4, 0.6 };
    config.z_hop_types.values        = { int(ZHopType::zhtSlope), int(ZHopType::zhtSlope) };
    config.wipe.values               = { 0, 0 };
    config.wipe_distance.values      = { 1., 1. };
    config.retraction_minimum_travel.values = { 2., 2. };

    ObjectFilamentOverrideValues v;
    v.retraction_length         = 2.;
    v.retraction_speed          = 25.;
    v.z_hop                     = 0.;
    v.z_hop_type                = int(ZHopType::zhtNormal);
    v.wipe                      = true;
    v.retraction_minimum_travel = 5.;

    SECTION("every filament: the printing one's slot")
    {
        apply_object_filament_overrides_to_print_config(v, 1, false, config);
        CHECK(config.retraction_length.values == std::vector<double>{ 0.8, 2. });
        CHECK(config.retraction_speed.values == std::vector<double>{ 30., 25. });
        CHECK(config.z_hop.values == std::vector<double>{ 0.4, 0. });
        CHECK(config.z_hop_types.values == std::vector<int>{ int(ZHopType::zhtSlope), int(ZHopType::zhtNormal) });
        CHECK(config.wipe.get_at(0) == false);
        CHECK(config.wipe.get_at(1) == true);
        CHECK(config.retraction_minimum_travel.values == std::vector<double>{ 2., 5. });
        // Not overridden: unchanged.
        CHECK(config.wipe_distance.values == std::vector<double>{ 1., 1. });
    }
    SECTION("the filament selector: only filament 1 (1-based) takes the values")
    {
        v.filament = 1;
        CHECK(v.applies_to(0));
        CHECK_FALSE(v.applies_to(1));
        apply_object_filament_overrides_to_print_config(v, 1, false, config);
        CHECK(config.retraction_length.values == std::vector<double>{ 0.8, 1.2 });
        apply_object_filament_overrides_to_print_config(v, 0, false, config);
        CHECK(config.retraction_length.values == std::vector<double>{ 2., 1.2 });
    }
    SECTION("firmware retraction keeps the printer's length and speeds (D12), the z-hop still applies")
    {
        apply_object_filament_overrides_to_print_config(v, 1, true, config);
        CHECK(config.retraction_length.values == std::vector<double>{ 0.8, 1.2 });
        CHECK(config.retraction_speed.values == std::vector<double>{ 30., 40. });
        CHECK(config.z_hop.values == std::vector<double>{ 0.4, 0. });
    }
    SECTION("a one-value vector grows, so the other filaments still read the value they read before")
    {
        config.retraction_length.values = { 0.8 };
        apply_object_filament_overrides_to_print_config(v, 2, false, config);
        CHECK(config.retraction_length.values == std::vector<double>{ 0.8, 0.8, 2. });
    }
    SECTION("the writer's copy takes the keys it reads")
    {
        GCodeConfig writer;
        writer.retraction_length.values = { 0.8, 1.2 };
        writer.z_hop.values             = { 0.4, 0.6 };
        apply_object_filament_overrides(v, 0, false, writer);
        CHECK(writer.retraction_length.values == std::vector<double>{ 2., 1.2 });
        CHECK(writer.z_hop.values == std::vector<double>{ 0., 0.6 });
    }
}

TEST_CASE("Object filament overrides survive a project 3MF round trip", "[ObjectFilamentOverrides][3mf]")
{
    Model        src_model;
    ModelObject *with   = src_model.add_object();
    with->name          = "with_overrides";
    with->add_volume(make_cube(10., 10., 10.))->name = "with_overrides";
    with->add_instance();
    with->ensure_on_bed();
    {
        DynamicPrintConfig values;
        values.set_deserialize_strict({ { "obj_z_hop", "0" },
                                        { "obj_z_hop_types", "Spiral Lift" },
                                        { "obj_retraction_length", "2.5" },
                                        { "obj_wipe", "off" },
                                        { "obj_retract_before_wipe", "40%" },
                                        { "obj_override_filament", "2" } });
        with->config.apply(values);
    }
    ModelObject *without = src_model.add_object();
    without->name        = "without";
    without->add_volume(make_cube(10., 10., 10.))->name = "without";
    without->add_instance()->set_offset(Vec3d(30., 0., 0.));
    without->ensure_on_bed();

    // Process (global) level values travel with the project settings.
    DynamicPrintConfig store_config = DynamicPrintConfig::full_print_config();
    store_config.set_num_filaments(2);
    store_config.set_deserialize_strict({ { "obj_retraction_speed", "20" }, { "obj_wipe", "on" } });

    const boost::filesystem::path tmp_root = edge_test::snorca_tests_dir();
    boost::filesystem::create_directories(tmp_root);
    Slic3r::set_temporary_dir(tmp_root.string());
    const std::string test_file = (tmp_root / "object_filament_overrides.3mf").string();

    StoreParams store_params;
    store_params.path     = test_file.c_str();
    store_params.model    = &src_model;
    store_params.config   = &store_config;
    store_params.strategy = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool stored     = store_bbs_3mf(store_params);

    Model                     dst_model;
    DynamicPrintConfig        dst_config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plate_data;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const bool loaded = stored && load_bbs_3mf(test_file.c_str(), &dst_config, &ctxt, &dst_model, &plate_data, &project_presets,
                                               &is_bbl_3mf, &file_version, nullptr,
                                               LoadStrategy::LoadModel | LoadStrategy::LoadConfig |
                                                   LoadStrategy::AddDefaultInstances | LoadStrategy::Silence);
    release_PlateData_list(plate_data);
    boost::filesystem::remove(test_file);

    REQUIRE(stored);
    REQUIRE(loaded);
    REQUIRE(dst_model.objects.size() == 2);

    const ModelObject *dst_with    = dst_model.objects[0]->name == "with_overrides" ? dst_model.objects[0] : dst_model.objects[1];
    const ModelObject *dst_without = dst_with == dst_model.objects[0] ? dst_model.objects[1] : dst_model.objects[0];
    REQUIRE(dst_with->name == "with_overrides");

    const DynamicPrintConfig &oc = dst_with->config.get();
    REQUIRE(oc.has("obj_z_hop"));
    CHECK_THAT(oc.opt_float("obj_z_hop"), WithinAbs(0., 1e-9));
    REQUIRE(oc.has("obj_z_hop_types"));
    CHECK(oc.opt_serialize("obj_z_hop_types") == "Spiral Lift");
    CHECK_THAT(oc.opt_float("obj_retraction_length"), WithinAbs(2.5, 1e-9));
    CHECK(oc.opt_serialize("obj_wipe") == "off");
    CHECK(oc.opt_serialize("obj_retract_before_wipe") == "40%");
    CHECK(oc.opt_int("obj_override_filament") == 2);
    // An object without overrides carries none of the keys.
    for (const std::string &key : obj_override_keys())
        CHECK_FALSE(dst_without->config.has(key));

    REQUIRE(dst_config.has("obj_retraction_speed"));
    CHECK_THAT(dst_config.opt_float("obj_retraction_speed"), WithinAbs(20., 1e-9));
    CHECK(dst_config.opt_serialize("obj_wipe") == "on");
    // Not set at the process level: the default, follow the filament.
    CHECK_THAT(dst_config.opt_float("obj_retraction_length"), WithinAbs(-1., 1e-9));

    // The whole chain: Process tab < object.
    PrintObjectConfig resolved = resolve_levels(dst_config, oc);
    const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolved);
    REQUIRE(v.wipe);
    CHECK_FALSE(*v.wipe);
    REQUIRE(v.retraction_speed);
    CHECK_THAT(*v.retraction_speed, WithinAbs(20., 1e-9));
    CHECK(v.filament == 2);
}

TEST_CASE("A project with an unknown obj_ key still loads its config", "[ObjectFilamentOverrides][Config]")
{
    // A later version's override key in an object's config: dropped like any unknown key (design section 5).
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    REQUIRE_NOTHROW(config.set_deserialize("obj_some_future_override", "1", ctxt));
    REQUIRE_NOTHROW(config.set_deserialize("obj_z_hop", "0.2", ctxt));
    CHECK_FALSE(config.has("obj_some_future_override"));
    CHECK_THAT(config.opt_float("obj_z_hop"), WithinAbs(0.2, 1e-9));
}

TEST_CASE("PR 2: the flow cap and pressure advance overrides", "[ObjectFilamentOverrides][Config]")
{
    for (const char *key : { "obj_filament_max_volumetric_speed", "obj_pressure_advance" }) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        // Developer mode (design D15), -1 = follow the filament.
        CHECK(def->mode == comDevelop);
        CHECK_THAT(def->get_default_value<ConfigOptionFloat>()->value, WithinAbs(-1., 1e-9));
    }

    DynamicPrintConfig process;
    process.set_deserialize_strict({ { "obj_pressure_advance", "0.04" } });
    DynamicPrintConfig object;
    object.set_deserialize_strict({ { "obj_filament_max_volumetric_speed", "0" } });
    const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
    CHECK(v.any());
    // 0 is a value (no cap), not "follow".
    REQUIRE(v.max_volumetric_speed);
    CHECK_THAT(*v.max_volumetric_speed, WithinAbs(0., 1e-9));
    REQUIRE(v.pressure_advance);
    CHECK_THAT(*v.pressure_advance, WithinAbs(0.04, 1e-9));
    // Neither is a travel value: the filament slots stay untouched.
    CHECK_FALSE(v.retraction_length);
    CHECK_FALSE(v.z_hop);

    DynamicPrintConfig follow;
    follow.set_deserialize_strict({ { "obj_pressure_advance", "-1" } });
    const ObjectFilamentOverrideValues f = resolve_object_filament_overrides(resolve_levels(process, follow));
    CHECK_FALSE(f.pressure_advance);
    CHECK_FALSE(f.any());
}

TEST_CASE("PR 3: the part fan and auxiliary fan overrides", "[ObjectFilamentOverrides][Config]")
{
    std::vector<std::string> labels;
    for (const char *key : { "obj_fan_min_speed", "obj_fan_max_speed", "obj_fan_cooling_layer_time",
                             "obj_additional_cooling_fan_speed", "obj_optional_cooling_fan_speed" }) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        // Advanced mode (design D15), -1 = follow the filament.
        CHECK(def->mode == comAdvanced);
        CHECK_THAT(def->get_default_value<ConfigOptionFloat>()->value, WithinAbs(-1., 1e-9));
        // Each has its own label (the base keys are all "Fan speed").
        CHECK(std::find(labels.begin(), labels.end(), def->label) == labels.end());
        labels.push_back(def->label);
    }

    DynamicPrintConfig process;
    process.set_deserialize_strict({ { "obj_fan_max_speed", "70" } });
    DynamicPrintConfig object;
    object.set_deserialize_strict({ { "obj_additional_cooling_fan_speed", "0" } });
    const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
    CHECK(v.any());
    CHECK(v.any_fan());
    // 0 is a value (fan off), not "follow".
    REQUIRE(v.additional_cooling_fan_speed);
    CHECK_THAT(*v.additional_cooling_fan_speed, WithinAbs(0., 1e-9));
    REQUIRE(v.fan_max_speed);
    CHECK_THAT(*v.fan_max_speed, WithinAbs(70., 1e-9));
    CHECK_FALSE(v.fan_min_speed);
    CHECK_FALSE(v.retraction_length);

    // The tag CoolingBuffer reads: the values in order, -1 for the filament's.
    const std::string tag = ObjectFilamentOverrides::fan_tag(&v);
    REQUIRE(tag.rfind(ObjectFilamentOverrides::FAN_TAG, 0) == 0);
    REQUIRE(tag.back() == '\n');
    const std::array<float, ObjectFilamentOverrides::FAN_VALUES> read = ObjectFilamentOverrides::parse_fan_tag(
        std::string_view(tag).substr(strlen(ObjectFilamentOverrides::FAN_TAG), tag.size() - strlen(ObjectFilamentOverrides::FAN_TAG) - 1));
    CHECK_THAT(read[0], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[1], WithinAbs(70., 1e-6));
    CHECK_THAT(read[2], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[3], WithinAbs(0., 1e-6));
    CHECK_THAT(read[4], WithinAbs(-1., 1e-6));
    // No fan value: every value -1, the same tag as "the filament's again".
    const ObjectFilamentOverrideValues none;
    CHECK(ObjectFilamentOverrides::fan_tag(&none) == ObjectFilamentOverrides::fan_tag(nullptr));
    for (float f : ObjectFilamentOverrides::parse_fan_tag("-1 -1 -1 -1 -1"))
        CHECK(f < 0.f);
}

TEST_CASE("PR 4: role fan, first layers and slowdown overrides", "[ObjectFilamentOverrides][Config]")
{
    using OFO = ObjectFilamentOverrides;
    // Role fans and the first layers' fan: Advanced mode. Slowdown: Developer mode (design D15).
    for (const char *key : { "obj_overhang_fan_speed", "obj_internal_bridge_fan_speed", "obj_support_material_interface_fan_speed",
                             "obj_ironing_fan_speed", "obj_close_fan_the_first_x_layers", "obj_full_fan_speed_layer" }) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        CHECK(def->mode == comAdvanced);
        CHECK_THAT(def->get_default_value<ConfigOptionFloat>()->value, WithinAbs(-1., 1e-9));
    }
    for (const char *key : { "obj_slow_down_layer_time", "obj_slow_down_min_speed" }) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        CHECK(def->mode == comDevelop);
        CHECK_THAT(def->get_default_value<ConfigOptionFloat>()->value, WithinAbs(-1., 1e-9));
    }
    {
        const ConfigOptionDef *def = print_config_def.get("obj_overhang_fan_threshold");
        REQUIRE(def != nullptr);
        CHECK(def->mode == comAdvanced);
        CHECK(def->get_default_value<ConfigOptionEnum<FilamentOverrideOverhangThreshold>>()->value ==
              FilamentOverrideOverhangThreshold::Follow);
        DynamicPrintConfig t;
        t.set_deserialize_strict({ { "obj_overhang_fan_threshold", "95%" } });
        const ObjectFilamentOverrideValues tv = resolve_object_filament_overrides(resolve_levels(DynamicPrintConfig(), t));
        REQUIRE(tv.overhang_fan_threshold);
        CHECK(*tv.overhang_fan_threshold == int(Overhang_threshold_bridge));
        t.set_deserialize_strict({ { "obj_overhang_fan_threshold", "0%" } });
        CHECK(*resolve_object_filament_overrides(resolve_levels(DynamicPrintConfig(), t)).overhang_fan_threshold ==
              int(Overhang_threshold_none));
    }
    for (const char *key : { "obj_dont_slow_down_outer_wall", "obj_slow_down_for_layer_cooling" }) {
        INFO("option " << key);
        const ConfigOptionDef *def = print_config_def.get(key);
        REQUIRE(def != nullptr);
        CHECK(def->mode == comDevelop);
        CHECK(def->get_default_value<ConfigOptionEnum<FilamentOverrideSwitch>>()->value == FilamentOverrideSwitch::Follow);
    }

    // Nothing set: no value, so no tag on the plate.
    CHECK_FALSE(resolve_object_filament_overrides(PrintObjectConfig()).any_fan());

    DynamicPrintConfig process;
    process.set_deserialize_strict({ { "obj_overhang_fan_speed", "30" }, { "obj_slow_down_layer_time", "12" } });
    DynamicPrintConfig object;
    object.set_deserialize_strict({ { "obj_close_fan_the_first_x_layers", "0" }, { "obj_slow_down_for_layer_cooling", "off" },
                                    { "obj_dont_slow_down_outer_wall", "on" }, { "obj_ironing_fan_speed", "0" } });
    const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
    CHECK(v.any());
    CHECK(v.any_fan());
    REQUIRE(v.close_fan_the_first_x_layers);
    CHECK_THAT(*v.close_fan_the_first_x_layers, WithinAbs(0., 1e-9));
    REQUIRE(v.slow_down_for_layer_cooling);
    CHECK_FALSE(*v.slow_down_for_layer_cooling);
    REQUIRE(v.dont_slow_down_outer_wall);
    CHECK(*v.dont_slow_down_outer_wall);
    CHECK_FALSE(v.slow_down_min_speed);

    // The tag carries them after PR 3's five values; on/off as 1/0.
    const std::string tag = OFO::fan_tag(&v);
    const std::array<float, OFO::FAN_VALUES> read = OFO::parse_fan_tag(
        std::string_view(tag).substr(strlen(OFO::FAN_TAG), tag.size() - strlen(OFO::FAN_TAG) - 1));
    CHECK_THAT(read[OFO::FAN_MAX], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[OFO::FAN_OVERHANG], WithinAbs(30., 1e-6));
    CHECK_THAT(read[OFO::FAN_INTERNAL_BRIDGE], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[OFO::FAN_IRONING], WithinAbs(0., 1e-6));
    CHECK_THAT(read[OFO::FAN_FIRST_LAYERS], WithinAbs(0., 1e-6));
    CHECK_THAT(read[OFO::FAN_FULL_SPEED_LAYER], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[OFO::FAN_SLOW_DOWN_LAYER_TIME], WithinAbs(12., 1e-6));
    CHECK_THAT(read[OFO::FAN_SLOW_DOWN_MIN_SPEED], WithinAbs(-1., 1e-6));
    CHECK_THAT(read[OFO::FAN_DONT_SLOW_OUTER_WALL], WithinAbs(1., 1e-6));
    CHECK_THAT(read[OFO::FAN_SLOW_DOWN_ENABLED], WithinAbs(0., 1e-6));
    // A PR 3 tag (five values) still reads, the rest as the filament's.
    const std::array<float, OFO::FAN_VALUES> old = OFO::parse_fan_tag("-1 70 -1 0 -1");
    CHECK_THAT(old[OFO::FAN_MAX], WithinAbs(70., 1e-6));
    for (size_t i = OFO::FAN_OVERHANG; i < OFO::FAN_VALUES; ++i)
        CHECK(old[i] < 0.f);
}

TEST_CASE("PR 5: the nozzle temperature delta", "[ObjectFilamentOverrides][Config]")
{
    // The delta: Advanced, 0 = the filament's temperatures. The in-layer opt-in: Developer, off (design D8 / D15).
    {
        const ConfigOptionDef *def = print_config_def.get("obj_nozzle_temperature_delta");
        REQUIRE(def != nullptr);
        CHECK(def->mode == comAdvanced);
        CHECK(def->get_default_value<ConfigOptionInt>()->value == 0);
        const ConfigOptionDef *opt_in = print_config_def.get("obj_temperature_change_in_layers");
        REQUIRE(opt_in != nullptr);
        CHECK(opt_in->mode == comDevelop);
        CHECK_FALSE(opt_in->get_default_value<ConfigOptionBool>()->value);
    }
    // Nothing set: no override at all.
    CHECK_FALSE(resolve_object_filament_overrides(PrintObjectConfig()).nozzle_temperature_delta);

    DynamicPrintConfig process;
    process.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "10" } });
    SECTION("the Process tab value applies to every filament of an object")
    {
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, DynamicPrintConfig()));
        CHECK(v.any());
        CHECK_FALSE(v.any_fan());
        CHECK(v.temperature_delta_for(0) == 10);
        CHECK(v.temperature_delta_for(3) == 10);
        CHECK_FALSE(v.temperature_change_in_layers);
    }
    SECTION("an object at 0 asks for no change, whatever the Process tab sets")
    {
        DynamicPrintConfig object;
        object.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "0" } });
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
        CHECK_FALSE(v.nozzle_temperature_delta);
        CHECK_FALSE(v.any());
        CHECK(v.temperature_delta_for(0) == 0);
    }
    SECTION("the filament selector limits the delta to one filament")
    {
        DynamicPrintConfig object;
        object.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "-15" }, { "obj_override_filament", "2" },
                                        { "obj_temperature_change_in_layers", "1" } });
        const ObjectFilamentOverrideValues v = resolve_object_filament_overrides(resolve_levels(process, object));
        CHECK(v.temperature_delta_for(1) == -15);
        CHECK(v.temperature_delta_for(0) == 0);
        CHECK(v.temperature_change_in_layers);
    }
}

TEST_CASE("PR 5: the delta is kept inside the filament's range", "[ObjectFilamentOverrides]")
{
    // No range set: the plain sum.
    CHECK(object_nozzle_temperature(220, 15, 0, 0) == 235);
    CHECK(object_nozzle_temperature(220, -15, 0, 0) == 205);
    // A range: the change stops at its edge.
    CHECK(object_nozzle_temperature(220, 15, 190, 230) == 230);
    CHECK(object_nozzle_temperature(200, -15, 190, 230) == 190);
    CHECK(object_nozzle_temperature(220, 5, 190, 230) == 225);
    // A base already outside the range is never moved the other way.
    CHECK(object_nozzle_temperature(240, 10, 190, 230) == 240);
    CHECK(object_nozzle_temperature(240, -5, 190, 230) == 235);
    CHECK(object_nozzle_temperature(180, -5, 190, 230) == 180);
    // A bad range (low > high) is not used.
    CHECK(object_nozzle_temperature(220, 15, 230, 190) == 235);
    // No delta, or no temperature (0 = the first layer's / off): unchanged.
    CHECK(object_nozzle_temperature(220, 0, 190, 230) == 220);
    CHECK(object_nozzle_temperature(0, 10, 190, 230) == 0);
    // Never 0 or below.
    CHECK(object_nozzle_temperature(30, -100, 0, 0) == 1);
}

TEST_CASE("PR 5: the plate-wide delta goes into the filament's temperatures only", "[ObjectFilamentOverrides]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(3);
    config.option<ConfigOptionFloats>("filament_diameter")->values               = { 1.75, 1.75, 1.75 };
    config.option<ConfigOptionInts>("nozzle_temperature")->values               = { 220, 230, 240 };
    config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values = { 225, 235, 245 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_low")->values     = { 190, 190, 190 };
    config.option<ConfigOptionInts>("nozzle_temperature_range_high")->values    = { 240, 240, 250 };
    apply_object_temperature_deltas(config, { { 1u, 8 }, { 2u, -20 } });
    CHECK(config.option<ConfigOptionInts>("nozzle_temperature")->values == std::vector<int>({ 220, 238, 220 }));
    // The first layer's too, each kept inside the range (filament 2: 235 + 8 stops at 240).
    CHECK(config.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->values == std::vector<int>({ 225, 240, 225 }));
    // Nothing to write: unchanged.
    DynamicPrintConfig same = config;
    apply_object_temperature_deltas(same, {});
    CHECK(same.option<ConfigOptionInts>("nozzle_temperature")->values == config.option<ConfigOptionInts>("nozzle_temperature")->values);
}

// ---------------------------------------------------------------------------------------------------------------------
// PR 6: the keys behind the object list badge, and the D9 visit rule of the slice notice.

TEST_CASE("PR 6: the badge lists only the keys that override something", "[ObjectFilamentOverrides]")
{
    SECTION("no key, or every key at its follow value: nothing")
    {
        CHECK(object_filament_override_keys(DynamicPrintConfig()).empty());
        DynamicPrintConfig follow;
        follow.set_deserialize_strict({ { "obj_z_hop", "-1" },
                                        { "obj_z_hop_types", "follow" },
                                        { "obj_wipe", "follow" },
                                        { "obj_retract_before_wipe", "-1%" },
                                        { "obj_overhang_fan_threshold", "follow" },
                                        { "obj_nozzle_temperature_delta", "0" },
                                        { "obj_pressure_advance", "-1" },
                                        { "obj_slow_down_for_layer_cooling", "follow" } });
        CHECK(object_filament_override_keys(follow).empty());
    }
    SECTION("the filament selector and the in-layers opt-in alone are not overrides")
    {
        DynamicPrintConfig config;
        config.set_deserialize_strict({ { "obj_override_filament", "2" }, { "obj_temperature_change_in_layers", "1" } });
        CHECK(object_filament_override_keys(config).empty());
    }
    SECTION("set values are listed with their value, by key name")
    {
        DynamicPrintConfig config;
        config.set_deserialize_strict({ { "obj_nozzle_temperature_delta", "10" },
                                        { "obj_z_hop", "0" },
                                        { "obj_wipe", "off" },
                                        { "obj_additional_cooling_fan_speed", "-1" },
                                        { "obj_override_filament", "1" },
                                        { "layer_height", "0.1" } });
        const auto keys = object_filament_override_keys(config);
        REQUIRE(keys.size() == 3);
        // obj_z_hop 0 turns z-hop off: an override, not "follow".
        CHECK(keys[0] == std::make_pair(std::string("obj_nozzle_temperature_delta"), std::string("10")));
        CHECK(keys[1] == std::make_pair(std::string("obj_wipe"), std::string("off")));
        CHECK(keys[2] == std::make_pair(std::string("obj_z_hop"), std::string("0")));
    }
    SECTION("every obj_ value key can raise the badge (negative control for the list itself)")
    {
        // One overriding value per key; the selector and the opt-in are left out on purpose.
        const std::vector<std::pair<std::string, std::string>> each = {
            { "obj_z_hop", "0.2" }, { "obj_z_hop_types", "Normal Lift" }, { "obj_retract_lift_above", "1" },
            { "obj_retract_lift_below", "1" }, { "obj_retraction_length", "1" }, { "obj_retraction_speed", "30" },
            { "obj_deretraction_speed", "30" }, { "obj_retraction_minimum_travel", "1" }, { "obj_wipe", "on" },
            { "obj_wipe_distance", "1" }, { "obj_retract_before_wipe", "50%" }, { "obj_filament_max_volumetric_speed", "5" },
            { "obj_pressure_advance", "0.02" }, { "obj_fan_min_speed", "10" }, { "obj_fan_max_speed", "10" },
            { "obj_fan_cooling_layer_time", "10" }, { "obj_additional_cooling_fan_speed", "0" },
            { "obj_optional_cooling_fan_speed", "0" }, { "obj_overhang_fan_speed", "50" }, { "obj_overhang_fan_threshold", "25%" },
            { "obj_internal_bridge_fan_speed", "50" }, { "obj_support_material_interface_fan_speed", "50" },
            { "obj_ironing_fan_speed", "50" }, { "obj_close_fan_the_first_x_layers", "2" }, { "obj_full_fan_speed_layer", "3" },
            { "obj_slow_down_layer_time", "8" }, { "obj_slow_down_min_speed", "10" }, { "obj_dont_slow_down_outer_wall", "on" },
            { "obj_slow_down_for_layer_cooling", "off" }, { "obj_nozzle_temperature_delta", "-5" },
        };
        // Every obj_ key but the selector and the opt-in is in the list above.
        size_t obj_keys = 0;
        for (const std::string &key : PrintObjectConfig().keys())
            if (key.rfind("obj_", 0) == 0 && key != "obj_override_filament" && key != "obj_temperature_change_in_layers")
                ++obj_keys;
        CHECK(obj_keys == each.size());
        for (const auto &[key, value] : each) {
            DynamicPrintConfig config;
            config.set_deserialize_strict({ { key, value } });
            INFO(key);
            const auto keys = object_filament_override_keys(config);
            REQUIRE(keys.size() == 1);
            CHECK(keys.front().first == key);
        }
    }
}

TEST_CASE("PR 6: auxiliary fan override visits are reported when they average under 3 s (D9)", "[ObjectFilamentOverrides]")
{
    CHECK(object_aux_fan_visits_too_short(10, 20.));      // 2 s each
    CHECK_FALSE(object_aux_fan_visits_too_short(10, 30.)); // 3 s each: long enough
    CHECK_FALSE(object_aux_fan_visits_too_short(1, 500.));
    CHECK_FALSE(object_aux_fan_visits_too_short(0, 0.));   // no visit, nothing to say

    ObjectFilamentOverrideNotices notices;
    add_object_aux_fan_notice(notices, 4, 6.);
    REQUIRE(notices.count(ObjectFilamentOverrideNotices::Kind::AuxFanShortVisits) == 1);
    CHECK_THAT(notices.entries.front().value, WithinAbs(1.5, 1e-9));
    ObjectFilamentOverrideNotices long_visits;
    add_object_aux_fan_notice(long_visits, 4, 60.);
    CHECK(long_visits.empty());
}
