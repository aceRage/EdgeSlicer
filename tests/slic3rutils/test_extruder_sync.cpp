#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include "slic3r/GUI/ExtruderSync.hpp"

#include "libslic3r/Point.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

const std::vector<std::string> page_keys{ "nozzle_diameter", "min_layer_height", "extruder_offset", "tool_part_fan_name",
                                          "retraction_length", "wipe", "z_hop_types", "z_hop" };

const ExtruderSyncRow *find_row(const ExtruderSyncPlan &plan, const std::string &key)
{
    for (const ExtruderSyncRow &row : plan.rows)
        if (row.key == key)
            return &row;
    return nullptr;
}

// One value per tool, as the Snapmaker U1 presets.
DynamicPrintConfig u1_printer()
{
    DynamicPrintConfig config;
    config.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.4, 0.6, 0.4 });
    config.set_key_value("min_layer_height", new ConfigOptionFloats{ 0.08, 0.08, 0.08, 0.08 });
    config.set_key_value("extruder_offset", new ConfigOptionPoints{ Vec2d(0, 0), Vec2d(1, 0), Vec2d(2, 0), Vec2d(3, 0) });
    config.set_key_value("tool_part_fan_name", new ConfigOptionStrings{ "fan", "e1_fan", "e2_fan", "e3_fan" });
    config.set_key_value("retraction_length", new ConfigOptionFloats{ 0.8, 0.8, 1.0, 0.8 });
    config.set_key_value("wipe", new ConfigOptionBools{ true, true, true, false });
    config.set_key_value("z_hop_types", new ConfigOptionEnumsGeneric(&ConfigOptionEnum<ZHopType>::get_enum_values(), 4, int(zhtAuto)));
    config.set_key_value("z_hop", new ConfigOptionFloats{ 0.4, 0.4, 0.6, 0.4 });
    return config;
}

// One retraction value per extruder and nozzle variant, as the Bambu Lab H2D 0.4 preset: three variants left, four right.
DynamicPrintConfig h2d_printer()
{
    DynamicPrintConfig config;
    config.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.4 });
    config.set_key_value("min_layer_height", new ConfigOptionFloats{ 0.08, 0.1 });
    config.set_key_value("printer_extruder_id", new ConfigOptionInts{ 1, 1, 1, 2, 2, 2, 2 });
    config.set_key_value("printer_extruder_variant",
                         new ConfigOptionStrings{ "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive E3D High Flow",
                                                  "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive TPU High Flow",
                                                  "Direct Drive E3D High Flow" });
    config.set_key_value("extruder_variant_list",
                         new ConfigOptionStrings{ "Direct Drive Standard,Direct Drive High Flow,Direct Drive E3D High Flow",
                                                  "Direct Drive Standard,Direct Drive High Flow,Direct Drive TPU High Flow,"
                                                  "Direct Drive E3D High Flow" });
    config.set_key_value("retraction_length", new ConfigOptionFloats{ 0.5, 0.8, 0.8, 0.8, 0.8, 0.8, 0.8 });
    return config;
}

const std::vector<int> standard_flow(4, int(nvtStandard));

} // namespace

TEST_CASE("An extruder page's copy lists the settings that differ on another tool", "[ExtruderSync]")
{
    const DynamicPrintConfig saved  = u1_printer();
    DynamicPrintConfig       edited = saved;
    edited.option<ConfigOptionFloats>("retraction_length")->values[0] = 0.5;

    const ExtruderSyncPlan plan = plan_extruder_sync(edited, saved, {}, standard_flow, 0, page_keys);
    REQUIRE(plan.rows.size() == 3);
    REQUIRE_FALSE(plan.withheld);

    // In the page's order. The unsaved change is marked, a saved difference is only listed.
    REQUIRE(plan.rows[0].key == "retraction_length");
    REQUIRE(plan.rows[0].modified);
    REQUIRE(plan.rows[0].from == 0);
    REQUIRE(plan.rows[0].to == std::vector<int>{ -1, 1, 2, 3 });
    REQUIRE(plan.rows[1].key == "wipe");
    REQUIRE_FALSE(plan.rows[1].modified);
    REQUIRE(plan.rows[1].to == std::vector<int>{ -1, -1, -1, 3 });
    REQUIRE(plan.rows[2].key == "z_hop");
    REQUIRE_FALSE(plan.rows[2].modified);
    REQUIRE(plan.rows[2].to == std::vector<int>{ -1, -1, 2, -1 });
}

TEST_CASE("An extruder's hardware settings are never offered", "[ExtruderSync]")
{
    const DynamicPrintConfig config = u1_printer();
    const ExtruderSyncPlan   plan   = plan_extruder_sync(config, config, {}, standard_flow, 2, page_keys);
    REQUIRE(find_row(plan, "retraction_length") != nullptr);
    for (const char *key : { "nozzle_diameter", "extruder_offset", "tool_part_fan_name" })
        REQUIRE(find_row(plan, key) == nullptr);
}

TEST_CASE("A copy writes the chosen tools only", "[ExtruderSync]")
{
    DynamicPrintConfig config = u1_printer();
    config.option<ConfigOptionEnumsGeneric>("z_hop_types")->values[0] = int(zhtSpiral);
    const DynamicPrintConfig before = config;

    SECTION("nothing chosen")
    {
        apply_extruder_sync(config, {});
        REQUIRE(config.diff(before).empty());
    }
    SECTION("one setting to two tools, another to one")
    {
        apply_extruder_sync(config, { { "retraction_length", 2, 0 }, { "retraction_length", 2, 3 }, { "z_hop_types", 0, 1 } });
        REQUIRE(config.option<ConfigOptionFloats>("retraction_length")->values == std::vector<double>{ 1.0, 0.8, 1.0, 1.0 });
        REQUIRE(config.option<ConfigOptionEnumsGeneric>("z_hop_types")->values ==
                std::vector<int>{ int(zhtSpiral), int(zhtSpiral), int(zhtAuto), int(zhtAuto) });
        REQUIRE(config.diff(before).size() == 2);
    }
    SECTION("a position the setting does not have")
    {
        apply_extruder_sync(config, { { "retraction_length", 0, 4 }, { "retraction_length", 4, 0 }, { "no_such_key", 0, 1 } });
        REQUIRE(config.diff(before).empty());
    }
}

TEST_CASE("A tool without a value of its own is not offered", "[ExtruderSync]")
{
    DynamicPrintConfig config = u1_printer();
    config.set_key_value("z_hop", new ConfigOptionFloats{ 0.4, 0.2 });
    const ExtruderSyncPlan plan = plan_extruder_sync(config, config, {}, standard_flow, 0, { "z_hop" });
    REQUIRE(plan.rows.size() == 1);
    REQUIRE(plan.rows[0].to == std::vector<int>{ -1, 1, -1, -1 });
    REQUIRE(plan_extruder_sync(config, config, {}, standard_flow, 3, { "z_hop" }).rows.empty());
}

TEST_CASE("A per-variant preset copies the value each extruder page edits", "[ExtruderSync]")
{
    DynamicPrintConfig        config  = h2d_printer();
    const std::vector<size_t> sources = printer_extruder_variant_sources(config);
    REQUIRE(sources.size() == 2);
    const size_t left  = printer_extruder_variant_value_index(config, sources, "retraction_length", 0);
    const size_t right = printer_extruder_variant_value_index(config, sources, "retraction_length", 1);
    REQUIRE(left != right);

    const ExtruderSyncPlan plan = plan_extruder_sync(config, config, sources, standard_flow, 0, page_keys);
    const ExtruderSyncRow *row  = find_row(plan, "retraction_length");
    REQUIRE(row != nullptr);
    REQUIRE(row->from == int(left));
    REQUIRE(row->to == std::vector<int>{ -1, int(right) });

    std::vector<double> expected = config.option<ConfigOptionFloats>("retraction_length")->values;
    expected[right]              = expected[left];
    apply_extruder_sync(config, { { row->key, row->from, row->to[1] } });
    REQUIRE(config.option<ConfigOptionFloats>("retraction_length")->values == expected);
    REQUIRE(config.option<ConfigOptionInts>("printer_extruder_id")->size() == 7);
}

TEST_CASE("A per-variant value is not offered to another nozzle flow type", "[ExtruderSync]")
{
    const DynamicPrintConfig  h2d     = h2d_printer();
    const std::vector<size_t> sources = printer_extruder_variant_sources(h2d);

    const ExtruderSyncPlan mixed = plan_extruder_sync(h2d, h2d, sources, { int(nvtStandard), int(nvtHighFlow) }, 0, page_keys);
    REQUIRE(mixed.withheld);
    REQUIRE(find_row(mixed, "retraction_length") == nullptr);
    REQUIRE(find_row(mixed, "min_layer_height") != nullptr); // kept per extruder

    const ExtruderSyncPlan hybrid = plan_extruder_sync(h2d, h2d, sources, { int(nvtStandard), int(nvtHybrid) }, 0, page_keys);
    REQUIRE_FALSE(hybrid.withheld);
    REQUIRE(find_row(hybrid, "retraction_length") != nullptr);

    // The U1 keeps one value per tool, whatever nozzle it carries.
    const DynamicPrintConfig u1   = u1_printer();
    const ExtruderSyncPlan   plan = plan_extruder_sync(u1, u1, printer_extruder_variant_sources(u1),
                                                       { int(nvtStandard), int(nvtStandard), int(nvtHighFlow), int(nvtStandard) }, 0, page_keys);
    REQUIRE_FALSE(plan.withheld);
    REQUIRE(find_row(plan, "retraction_length") != nullptr);
}

TEST_CASE("A printer with one extruder has nothing to copy", "[ExtruderSync]")
{
    DynamicPrintConfig config = u1_printer();
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4 });
    REQUIRE(plan_extruder_sync(config, config, {}, standard_flow, 0, page_keys).rows.empty());
}
