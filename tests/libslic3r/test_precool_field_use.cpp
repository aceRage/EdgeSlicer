#include <catch2/catch.hpp>

#include "libslic3r/PrintConfig.hpp"

#include <string>
#include <vector>

using namespace Slic3r;

// Edge (U1 pre-cool design D7, tests/design_u1_precool_preheat.md 6.6): which filament precooling fields are live on
// the filament Multimaterial page. "Extruder change" target: enable_pre_heating on a Bambu Lab multi-nozzle printer or a
// non-Bambu tool changer on the Type 2 tower. "Extruder change" travel time: Bambu multi-nozzle always, the tool changer
// with the switch. "Hotend change": the Bambu rack not driven as separate extruders (H2C).

namespace {

DynamicPrintConfig printer(size_t nozzles, bool pre_heating)
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.option<ConfigOptionFloats>("nozzle_diameter", true)->values = std::vector<double>(nozzles, 0.4);
    cfg.set_key_value("enable_pre_heating", new ConfigOptionBool(pre_heating));
    cfg.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    return cfg;
}

} // namespace

TEST_CASE("Precool fields on a non-Bambu tool changer", "[PreCoolFields]")
{
    SECTION("U1-like, four tools, Type 2 tower, switch off: all grey")
    {
        const PreCoolFieldUse use = precool_field_use(printer(4, false), false);
        CHECK_FALSE(use.extruder_change_target);
        CHECK_FALSE(use.extruder_change_travel);
        CHECK_FALSE(use.hotend_change);
        CHECK(tower_precool_printer(printer(4, false), false));
    }
    SECTION("switch on: the extruder change pair is live, the hotend change pair stays grey")
    {
        const PreCoolFieldUse use = precool_field_use(printer(4, true), false);
        CHECK(use.extruder_change_target);
        CHECK(use.extruder_change_travel);
        CHECK_FALSE(use.hotend_change);
    }
    SECTION("single extruder: grey")
    {
        const PreCoolFieldUse use = precool_field_use(printer(1, true), false);
        CHECK_FALSE(use.extruder_change_target);
        CHECK_FALSE(use.extruder_change_travel);
    }
    SECTION("single-extruder multi-material: grey")
    {
        DynamicPrintConfig cfg = printer(4, true);
        cfg.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        CHECK_FALSE(tower_precool_printer(cfg, false));
        CHECK_FALSE(precool_field_use(cfg, false).extruder_change_target);
    }
    SECTION("Type 1 tower override: grey")
    {
        DynamicPrintConfig cfg = printer(4, true);
        cfg.set_key_value("wipe_tower_type", new ConfigOptionEnum<WipeTowerType>(WipeTowerType::Type1));
        CHECK_FALSE(tower_precool_printer(cfg, false));
        CHECK_FALSE(precool_field_use(cfg, false).extruder_change_target);
        CHECK_FALSE(precool_field_use(cfg, false).extruder_change_travel);
    }
    SECTION("virtual tools (U1 multiACE, D12): grey")
    {
        DynamicPrintConfig cfg = printer(4, true);
        std::vector<int>   map(20);
        for (size_t i = 0; i < map.size(); ++i)
            map[i] = int(i);
        cfg.option<ConfigOptionInts>("physical_extruder_map", true)->values = map;
        REQUIRE(has_virtual_tools(cfg));
        CHECK_FALSE(tower_precool_printer(cfg, false));
        CHECK_FALSE(precool_field_use(cfg, false).extruder_change_target);
    }
}

TEST_CASE("Precool fields on Bambu Lab printers", "[PreCoolFields]")
{
    SECTION("two nozzles (H2D), switch on")
    {
        const PreCoolFieldUse use = precool_field_use(printer(2, true), true);
        CHECK(use.extruder_change_target);
        CHECK(use.extruder_change_travel);
        CHECK_FALSE(use.hotend_change);
        CHECK_FALSE(tower_precool_printer(printer(2, true), true));
    }
    SECTION("two nozzles, switch off: the target greys, the travel time stays live")
    {
        const PreCoolFieldUse use = precool_field_use(printer(2, false), true);
        CHECK_FALSE(use.extruder_change_target);
        CHECK(use.extruder_change_travel);
    }
    SECTION("two nozzles with a rack (H2C): the hotend change pair is live too")
    {
        DynamicPrintConfig cfg = printer(2, true);
        cfg.option<ConfigOptionInts>("extruder_max_nozzle_count", true)->values = { 1, 6 };
        const PreCoolFieldUse use = precool_field_use(cfg, true);
        CHECK(use.extruder_change_target);
        CHECK(use.hotend_change);
    }
    SECTION("one extruder with rack hotends driven as extruders (H3C): extruder change only")
    {
        DynamicPrintConfig cfg = printer(1, true);
        cfg.option<ConfigOptionInts>("extruder_max_nozzle_count", true)->values = { 6 };
        const PreCoolFieldUse use = precool_field_use(cfg, true);
        CHECK(use.extruder_change_target);
        CHECK(use.extruder_change_travel);
        CHECK_FALSE(use.hotend_change);
    }
    SECTION("single nozzle (X1C): all grey")
    {
        const PreCoolFieldUse use = precool_field_use(printer(1, true), true);
        CHECK_FALSE(use.extruder_change_target);
        CHECK_FALSE(use.extruder_change_travel);
        CHECK_FALSE(use.hotend_change);
    }
}

// Edge (tower cool phase 3, tests/design_u1_tower_cool_phase3.md 5.3): the printer's hotend_cooling_rate and
// tower_precool_max_time are live only where the Type 2 tower reads them for the outgoing tool's dwell.
TEST_CASE("Tower dwell fields", "[PreCoolFields]")
{
    SECTION("tool changer, switch on: live")
    {
        CHECK(precool_field_use(printer(4, true), false).tower_dwell);
    }
    SECTION("tool changer, switch off: grey")
    {
        CHECK_FALSE(precool_field_use(printer(4, false), false).tower_dwell);
    }
    SECTION("single extruder, SEMM, Type 1 tower: grey")
    {
        CHECK_FALSE(precool_field_use(printer(1, true), false).tower_dwell);
        DynamicPrintConfig semm = printer(4, true);
        semm.set_key_value("single_extruder_multi_material", new ConfigOptionBool(true));
        CHECK_FALSE(precool_field_use(semm, false).tower_dwell);
        DynamicPrintConfig type1 = printer(4, true);
        type1.set_key_value("wipe_tower_type", new ConfigOptionEnum<WipeTowerType>(WipeTowerType::Type1));
        CHECK_FALSE(precool_field_use(type1, false).tower_dwell);
    }
    SECTION("Bambu Lab two nozzles: not this dwell (its own ram timing)")
    {
        CHECK_FALSE(precool_field_use(printer(2, true), true).tower_dwell);
    }
    SECTION("defaults: rate 2 C/s, cap 15 s")
    {
        const DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
        REQUIRE(cfg.option("hotend_cooling_rate") != nullptr);
        CHECK(cfg.option("hotend_cooling_rate")->serialize() == "2");
        CHECK(cfg.opt_float("tower_precool_max_time") == 15.);
        const ConfigOptionDef *def = print_config_def.get("tower_precool_max_time");
        REQUIRE(def != nullptr);
        CHECK(def->min == 0.);
        CHECK_FALSE(print_config_def.get("hotend_cooling_rate")->label.empty());
    }
}
