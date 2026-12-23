// GUI::change_opt_value() is where every settings-tab edit lands in the preset config
// (ConfigOptionsGroup::on_change_OG). The per-flow-mode "mm/s or %" options became
// coFloatsOrPercents vectors with the High Flow work, and the function had no case for that type:
// edits to the overhang speeds, the internal bridge speed and the rest were dropped silently while
// the field went on showing the typed value, so saving the preset and switching away and back
// "lost" them (owner, 2026-10-30, Process > Speed > Overhang speed).
#include <catch2/catch.hpp>

#include <boost/any.hpp>

#include <string>

#include "slic3r/GUI/FlowVariantEdit.hpp"
#include "slic3r/GUI/GUI.hpp"

#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;

namespace {

DynamicPrintConfig two_mode_process()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("process_flow_support", new ConfigOptionStrings{ "standard", "high_flow" });
    config.set_key_value("overhang_1_4_speed", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 60, false }, FloatOrPercent{ 60, false } });
    config.set_key_value("internal_bridge_speed", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 150, true }, FloatOrPercent{ 150, true } });
    config.set_key_value("bridge_speed", new ConfigOptionFloats{ 50., 50. });
    return config;
}

const FloatOrPercent &slot(const DynamicPrintConfig &config, const std::string &key, size_t idx)
{
    return config.option<ConfigOptionFloatsOrPercents>(key)->values.at(idx);
}

} // namespace

TEST_CASE("An edit of a mm/s-or-% flow-mode option reaches the config", "[GUI][ChangeOptValue][FlowVariant]")
{
    DynamicPrintConfig config = two_mode_process();

    SECTION("A plain value in the Standard slot leaves High flow alone") {
        GUI::change_opt_value(config, "overhang_1_4_speed", boost::any(std::string("45")), 0);
        CHECK(slot(config, "overhang_1_4_speed", 0) == FloatOrPercent{ 45, false });
        CHECK(slot(config, "overhang_1_4_speed", 1) == FloatOrPercent{ 60, false });
    }

    SECTION("A percentage in the High flow slot leaves Standard alone") {
        GUI::change_opt_value(config, "internal_bridge_speed", boost::any(std::string("120%")), 1);
        CHECK(slot(config, "internal_bridge_speed", 0) == FloatOrPercent{ 150, true });
        CHECK(slot(config, "internal_bridge_speed", 1) == FloatOrPercent{ 120, true });
    }

    SECTION("A slot past the end grows the vector, as the other vector types do") {
        GUI::change_opt_value(config, "overhang_1_4_speed", boost::any(std::string("33")), 2);
        REQUIRE(config.option<ConfigOptionFloatsOrPercents>("overhang_1_4_speed")->values.size() == 3);
        CHECK(slot(config, "overhang_1_4_speed", 2) == FloatOrPercent{ 33, false });
        CHECK(slot(config, "overhang_1_4_speed", 0) == FloatOrPercent{ 60, false });
    }

    SECTION("A key the config does not carry yet is created first") {
        config.erase("small_perimeter_speed");
        GUI::change_opt_value(config, "small_perimeter_speed", boost::any(std::string("40%")), 0);
        REQUIRE(config.has("small_perimeter_speed"));
        CHECK(slot(config, "small_perimeter_speed", 0) == FloatOrPercent{ 40, true });
    }
}

// The rest of the owner's section went through types that always worked; kept here so the whole
// Overhang speed group is covered by one test.
TEST_CASE("The rest of the Overhang speed section reaches the config", "[GUI][ChangeOptValue][FlowVariant]")
{
    DynamicPrintConfig config = two_mode_process();
    GUI::change_opt_value(config, "overhang_shadow_speed_ratio", boost::any(55.), 0);
    GUI::change_opt_value(config, "overhang_shadow_distance", boost::any(150.), 0);
    GUI::change_opt_value(config, "bridge_speed", boost::any(30.), 0);
    CHECK(config.option<ConfigOptionPercent>("overhang_shadow_speed_ratio")->value == Approx(55.));
    CHECK(config.option<ConfigOptionPercent>("overhang_shadow_distance")->value == Approx(150.));
    CHECK(config.option<ConfigOptionFloats>("bridge_speed")->values == std::vector<double>{ 30., 50. });
}

// Every option of this type, so one added later cannot fall through the same way.
TEST_CASE("Every coFloatsOrPercents option can be edited", "[GUI][ChangeOptValue][FlowVariant]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    size_t             checked = 0;
    for (const auto &[key, def] : print_config_def.options) {
        if (def.type != coFloatsOrPercents || !config.has(key))
            continue;
        INFO("option " << key);
        GUI::change_opt_value(config, key, boost::any(std::string("77%")), 0);
        const auto *vec = dynamic_cast<const ConfigOptionVector<FloatOrPercent> *>(config.option(key));
        REQUIRE(vec != nullptr);
        REQUIRE(!vec->values.empty());
        CHECK(vec->values.front() == FloatOrPercent{ 77, true });
        ++checked;
    }
    // overhang_1_4..4_4_speed, internal_bridge_speed, small_perimeter_speed, ... (11 on 2026-10-30).
    CHECK(checked >= 10);
}

// Per-nozzle process P1/P2: on a process split per nozzle ("Edit nozzles separately"), the Speed page writes
// the shown nozzle's slot through change_opt_value(). Before #795 an overhang speed edited for Right was
// dropped like every other mm/s-or-% edit; now it lands in Right's slot only and the slicer reads it there.
TEST_CASE("A per-nozzle edit of an overhang speed sticks to that nozzle", "[GUI][ChangeOptValue][NozzleProcess]")
{
    // An H2D-like two-extruder process: Bambu's 7-slot layout, filament 1 on Left, filament 2 on Right.
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4, 0.4 };
    config.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
    config.option<ConfigOptionStrings>("extruder_variant_list", true)->values      = { "Direct Drive Standard,Direct Drive High Flow",
                                                                                     "Direct Drive Standard,Direct Drive High Flow" };
    config.option<ConfigOptionInts>("print_extruder_id", true)->values             = { 1, 1, 1, 2, 2, 2, 2 };
    config.option<ConfigOptionStrings>("print_extruder_variant", true)->values     = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                                     "Direct Drive E3D High Flow", "Direct Drive Standard",
                                                                                     "Direct Drive High Flow", "Direct Drive TPU High Flow",
                                                                                     "Direct Drive E3D High Flow" };
    config.option<ConfigOptionStrings>("process_flow_support", true)->values       = { "standard", "high_flow" };
    config.option<ConfigOptionInts>("filament_map", true)->values                  = { 1, 2 };
    config.set_key_value("overhang_1_4_speed", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 60, false }, FloatOrPercent{ 70, false } });

    REQUIRE(split_process_per_nozzle(config, 2));
    const int right = process_nozzle_slot(config, "overhang_1_4_speed", 1, fvtStandard);
    const int left  = process_nozzle_slot(config, "overhang_1_4_speed", 0, fvtStandard);
    REQUIRE(right >= 0);
    REQUIRE(left >= 0);
    REQUIRE(right != left);

    // What the Speed page does for a field bound to Right's Standard slot.
    GUI::change_opt_value(config, "overhang_1_4_speed", boost::any(std::string("25")), right);
    CHECK(slot(config, "overhang_1_4_speed", size_t(right)) == FloatOrPercent{ 25, false });
    CHECK(slot(config, "overhang_1_4_speed", size_t(left)) == FloatOrPercent{ 60, false });
    // The slicer reads it for a filament on Right only.
    const auto &opt = *config.option<ConfigOptionFloatsOrPercents>("overhang_1_4_speed");
    CHECK(opt.get_at(process_config_idx(config, opt.size(), 1)) == FloatOrPercent{ 25, false });
    CHECK(opt.get_at(process_config_idx(config, opt.size(), 0)) == FloatOrPercent{ 60, false });
}

// ---- Object, part, modifier and height range settings (flaw G6) ----
// Their tabs have no flow-type selector: a field edits slot 0 and TabPrintModel::on_value_change() then calls
// fill_process_flow_slots(). Before that a High Flow filament kept printing the object at the process speed.

// Filament 1 prints Standard, filament 2 High Flow, on the U1's two-column process.
static DynamicPrintConfig u1_standard_and_high_flow()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_num_filaments(2);
    config.option<ConfigOptionStrings>("process_flow_support", true)->values = { "standard", "high_flow" };
    config.set_key_value("filament_volume_type", new ConfigOptionEnumsGeneric(&ConfigOptionEnum<FilamentVolumeType>::get_enum_values(),
                                                                              { int(fvtStandard), int(fvtHighFlow) }));
    config.set_key_value("outer_wall_speed", new ConfigOptionFloats{ 200., 500. });
    config.set_key_value("inner_wall_speed", new ConfigOptionFloats{ 300., 600. });
    config.set_key_value("overhang_1_4_speed", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 60, false }, FloatOrPercent{ 70, false } });
    config.set_key_value("enable_overhang_speed", new ConfigOptionBools{ true, true });
    return config;
}

TEST_CASE("A speed typed on an object is what Standard and High Flow filaments print", "[GUI][ChangeOptValue][FlowVariant][ObjectOverride]")
{
    DynamicPrintConfig config = u1_standard_and_high_flow();
    auto printed = [&config](const char *key, unsigned int filament) {
        return get_value_at(config, *config.option<ConfigOptionFloats>(key), ConfigFlowDomain::Process, filament);
    };
    REQUIRE(printed("outer_wall_speed", 0) == Approx(200.));
    REQUIRE(printed("outer_wall_speed", 1) == Approx(500.));

    GUI::change_opt_value(config, "outer_wall_speed", boost::any(33.), 0);
    CHECK(printed("outer_wall_speed", 1) == Approx(500.)); // the flaw: the field alone reaches Standard only
    CHECK(GUI::fill_process_flow_slots(config, "outer_wall_speed"));
    CHECK(printed("outer_wall_speed", 0) == Approx(33.));
    CHECK(printed("outer_wall_speed", 1) == Approx(33.));
    CHECK_FALSE(GUI::fill_process_flow_slots(config, "outer_wall_speed"));

    // The other option types of the list, mm/s-or-% and on/off.
    GUI::change_opt_value(config, "overhang_1_4_speed", boost::any(std::string("25%")), 0);
    CHECK(GUI::fill_process_flow_slots(config, "overhang_1_4_speed"));
    CHECK(slot(config, "overhang_1_4_speed", 1) == FloatOrPercent{ 25, true });
    GUI::change_opt_value(config, "enable_overhang_speed", boost::any((unsigned char) 0), 0);
    CHECK(GUI::fill_process_flow_slots(config, "enable_overhang_speed"));
    CHECK(config.option<ConfigOptionBools>("enable_overhang_speed")->values == std::vector<unsigned char>{ 0, 0 });

    // A setting nobody typed keeps its High Flow value.
    CHECK(config.option<ConfigOptionFloats>("inner_wall_speed")->values == std::vector<double>{ 300., 600. });
}

TEST_CASE("Filling the flow slots leaves one-value vectors and other settings alone", "[GUI][ChangeOptValue][FlowVariant][ObjectOverride]")
{
    DynamicPrintConfig config = u1_standard_and_high_flow();
    // One value (a printer without flow types, or settings_set {"outer_wall_speed": "33"}): every reader takes it as it is.
    config.set_key_value("outer_wall_speed", new ConfigOptionFloats{ 33. });
    CHECK_FALSE(GUI::fill_process_flow_slots(config, "outer_wall_speed"));
    CHECK(config.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>{ 33. });
    CHECK(get_value_at(config, *config.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process, 1) == Approx(33.));
    // Not process flow settings: a per-filament and a per-extruder vector, a scalar, and a missing key.
    config.set_key_value("nozzle_temperature", new ConfigOptionInts{ 210, 230 });
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.6 });
    for (const char *key : { "nozzle_temperature", "nozzle_diameter", "wall_loops" })
        CHECK_FALSE(GUI::fill_process_flow_slots(config, key));
    CHECK(config.option<ConfigOptionInts>("nozzle_temperature")->values == std::vector<int>{ 210, 230 });
    config.erase("inner_wall_speed");
    CHECK_FALSE(GUI::fill_process_flow_slots(config, "inner_wall_speed"));
}

// H2D / H2C: a process split per nozzle has one slot per nozzle and variant, more than process_flow_support names.
TEST_CASE("A speed typed on an object reaches every nozzle of a process split per nozzle", "[GUI][ChangeOptValue][NozzleProcess][ObjectOverride]")
{
    DynamicPrintConfig process = u1_standard_and_high_flow();
    process.option<ConfigOptionFloats>("nozzle_diameter", true)->values             = { 0.4, 0.4 };
    process.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
    process.option<ConfigOptionStrings>("extruder_variant_list", true)->values      = { "Direct Drive Standard,Direct Drive High Flow",
                                                                                      "Direct Drive Standard,Direct Drive High Flow" };
    process.option<ConfigOptionInts>("print_extruder_id", true)->values             = { 1, 1, 1, 2, 2, 2, 2 };
    process.option<ConfigOptionStrings>("print_extruder_variant", true)->values     = { "Direct Drive Standard", "Direct Drive High Flow",
                                                                                      "Direct Drive E3D High Flow", "Direct Drive Standard",
                                                                                      "Direct Drive High Flow", "Direct Drive TPU High Flow",
                                                                                      "Direct Drive E3D High Flow" };
    process.option<ConfigOptionInts>("filament_map", true)->values                  = { 1, 2 };
    REQUIRE(split_process_per_nozzle(process, 2));
    for (const char *key : { "outer_wall_speed", "inner_wall_speed" })
        GUI::change_opt_value(process, key, boost::any(150.), process_nozzle_slot(process, key, 1, fvtHighFlow)); // Right differs on purpose

    DynamicPrintConfig object(process); // what the object tab shows and writes
    auto printed = [](const DynamicPrintConfig &config, const char *key, unsigned int filament) {
        const auto &opt = *config.option<ConfigOptionFloats>(key);
        return opt.get_at(process_config_idx(config, opt.size(), filament));
    };
    REQUIRE(printed(object, "outer_wall_speed", 1) == Approx(150.));

    GUI::change_opt_value(object, "outer_wall_speed", boost::any(33.), 0);
    CHECK(GUI::fill_process_flow_slots(object, "outer_wall_speed"));
    CHECK(object.option<ConfigOptionFloats>("outer_wall_speed")->values == std::vector<double>(7, 33.));
    CHECK(printed(object, "outer_wall_speed", 0) == Approx(33.));
    CHECK(printed(object, "outer_wall_speed", 1) == Approx(33.));
    // The setting not typed, and the process itself, keep their left / right difference.
    CHECK(printed(object, "inner_wall_speed", 0) == Approx(300.));
    CHECK(printed(object, "inner_wall_speed", 1) == Approx(150.));
    CHECK(printed(process, "outer_wall_speed", 0) == Approx(200.));
    CHECK(printed(process, "outer_wall_speed", 1) == Approx(150.));
}
