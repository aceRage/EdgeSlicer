#include <catch2/catch.hpp>

#include <algorithm>
#include <string>
#include <vector>

#include "slic3r/GUI/ExtruderSync.hpp"

#include "libslic3r/NozzleProcess.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

namespace {

bool plan_has_key(const ExtruderSyncPlan &plan, const std::string &key)
{
    return std::any_of(plan.rows.begin(), plan.rows.end(), [&](const ExtruderSyncRow &row) { return row.key == key; });
}

const ExtruderSyncRow *plan_row(const ExtruderSyncPlan &plan, const std::string &key)
{
    for (const ExtruderSyncRow &row : plan.rows)
        if (row.key == key)
            return &row;
    return nullptr;
}

DynamicPrintConfig make_u1_printer()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.4, 0.4, 0.4 });
    config.set_key_value("nozzle_volume_type", new ConfigOptionEnumsGeneric{ int(nvtStandard), int(nvtStandard), int(nvtStandard), int(nvtStandard) });
    config.set_key_value("extruder_type", new ConfigOptionEnumsGeneric{ int(etDirectDrive), int(etDirectDrive), int(etDirectDrive), int(etDirectDrive) });
    config.set_key_value("retraction_length", new ConfigOptionFloats{ 0.8, 0.8, 1.0, 0.8 });
    config.set_key_value("z_hop", new ConfigOptionFloats{ 0.4, 0.4, 0.6, 0.4 });
    config.set_key_value("min_layer_height", new ConfigOptionFloats{ 0.08, 0.08, 0.08, 0.08 });
    config.set_key_value("extruder_offset", new ConfigOptionPoints{ Vec2d(0, 0), Vec2d(0, 0), Vec2d(0, 0), Vec2d(0, 0) });
    return config;
}

ExtruderSyncRequest printer_request(const DynamicPrintConfig &edited, const DynamicPrintConfig &saved, int source)
{
    ExtruderSyncRequest request;
    request.type            = Preset::TYPE_PRINTER;
    request.edited          = &edited;
    request.saved           = &saved;
    request.printer         = &edited;
    request.keys            = { "retraction_length", "z_hop", "min_layer_height", "nozzle_diameter", "extruder_offset",
                                "extruder_rack_nozzle_diameter", "nozzle_volume_type" };
    request.open_page_keys  = { "retraction_length", "z_hop", "min_layer_height", "nozzle_diameter", "extruder_offset" };
    request.source_extruder = source;
    return request;
}

} // namespace

TEST_CASE("U1 four tools list saved and unsaved differences and skip hardware", "[ExtruderSync]")
{
    DynamicPrintConfig saved  = make_u1_printer();
    DynamicPrintConfig edited = saved;
    edited.option<ConfigOptionFloats>("retraction_length")->values[0] = 0.5;
    edited.option<ConfigOptionFloats>("nozzle_diameter")->values[1]   = 0.6;

    const ExtruderSyncPlan plan = plan_extruder_sync(printer_request(edited, saved, 0));
    REQUIRE(plan.scope == ExtruderSyncScope::PrinterExtruder);
    REQUIRE(plan.columns.size() == 4);
    REQUIRE(plan.source_column == 0);
    REQUIRE(plan_has_key(plan, "retraction_length"));
    REQUIRE(plan_has_key(plan, "z_hop"));
    REQUIRE_FALSE(plan_has_key(plan, "nozzle_diameter"));
    REQUIRE_FALSE(plan_has_key(plan, "extruder_offset"));
    REQUIRE_FALSE(plan_has_key(plan, "min_layer_height"));

    const ExtruderSyncRow *retraction = plan_row(plan, "retraction_length");
    REQUIRE(retraction != nullptr);
    REQUIRE(retraction->modified);
    REQUIRE(retraction->initially_ticked);
    REQUIRE(retraction->target_indexes[2] == 2);

    const ExtruderSyncRow *zhop = plan_row(plan, "z_hop");
    REQUIRE(zhop != nullptr);
    REQUIRE_FALSE(zhop->modified);
    REQUIRE_FALSE(zhop->initially_ticked);
    REQUIRE(zhop->target_indexes[2] == 2);
}

TEST_CASE("Initially ticked copies are the unsaved open-page values", "[ExtruderSync]")
{
    DynamicPrintConfig saved  = make_u1_printer();
    DynamicPrintConfig edited = saved;
    edited.option<ConfigOptionFloats>("retraction_length")->values[0] = 0.5;

    ExtruderSyncRequest request = printer_request(edited, saved, 0);
    const ExtruderSyncPlan plan = plan_extruder_sync(request);
    const auto ticked = initially_ticked_selection(plan);
    REQUIRE_FALSE(ticked.empty());
    for (const auto &item : ticked)
        REQUIRE(item.first == "retraction_length");

    request.open_page_keys.clear();
    const ExtruderSyncPlan hidden = plan_extruder_sync(request);
    REQUIRE(plan_row(hidden, "retraction_length") != nullptr);
    REQUIRE_FALSE(plan_row(hidden, "retraction_length")->initially_ticked);
    REQUIRE(initially_ticked_selection(hidden).empty());
}

TEST_CASE("Filament variants list differences and start with nothing ticked", "[ExtruderSync]")
{
    DynamicPrintConfig saved = DynamicPrintConfig::full_print_config();
    saved.set_key_value("filament_flow_support", new ConfigOptionStrings{ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW });
    saved.set_key_value("nozzle_temperature", new ConfigOptionInts{ 210, 230 });
    saved.set_key_value("filament_flow_ratio", new ConfigOptionFloats{ 0.95, 0.95 });
    DynamicPrintConfig edited = saved;
    edited.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 215;

    ExtruderSyncRequest request;
    request.type             = Preset::TYPE_FILAMENT;
    request.edited           = &edited;
    request.saved            = &saved;
    request.keys             = { "nozzle_temperature", "filament_flow_ratio", "filament_flow_support" };
    request.open_page_keys   = { "nozzle_temperature", "filament_flow_ratio" };
    request.source_flow_mode = FLOW_MODE_STANDARD;
    request.flow_modes       = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };

    const ExtruderSyncPlan plan = plan_extruder_sync(request);
    REQUIRE(plan.scope == ExtruderSyncScope::FilamentFlow);
    REQUIRE(plan.columns.size() == 2);
    REQUIRE(plan_has_key(plan, "nozzle_temperature"));
    REQUIRE_FALSE(plan_has_key(plan, "filament_flow_ratio"));
    REQUIRE_FALSE(plan_has_key(plan, "filament_flow_support"));
    REQUIRE(plan_row(plan, "nozzle_temperature")->modified);
    REQUIRE_FALSE(plan_row(plan, "nozzle_temperature")->initially_ticked);
    REQUIRE(initially_ticked_selection(plan).empty());
}

TEST_CASE("Discard leaves the preset and save writes only the chosen slots", "[ExtruderSync]")
{
    DynamicPrintConfig saved  = make_u1_printer();
    DynamicPrintConfig edited = saved;
    edited.option<ConfigOptionFloats>("retraction_length")->values[0] = 0.5;
    const ExtruderSyncPlan plan = plan_extruder_sync(printer_request(edited, saved, 0));

    DynamicPrintConfig discarded = edited;
    REQUIRE_FALSE(apply_extruder_sync(discarded, plan, {}));
    REQUIRE(discarded.option<ConfigOptionFloats>("retraction_length")->values == edited.option<ConfigOptionFloats>("retraction_length")->values);
    REQUIRE(discarded.option<ConfigOptionFloats>("z_hop")->values == edited.option<ConfigOptionFloats>("z_hop")->values);

    DynamicPrintConfig copied = edited;
    REQUIRE(apply_extruder_sync(copied, plan, initially_ticked_selection(plan)));
    REQUIRE(copied.option<ConfigOptionFloats>("retraction_length")->values == std::vector<double>{ 0.5, 0.5, 0.5, 0.5 });
    // The saved z-hop difference was listed and left unticked, so T3 keeps 0.6.
    REQUIRE(copied.option<ConfigOptionFloats>("z_hop")->values[2] == Approx(0.6));
    REQUIRE(copied.option<ConfigOptionFloats>("nozzle_diameter")->values[1] == Approx(0.4));
}

TEST_CASE("Process nozzle split copies the selected flow mode between tools", "[ExtruderSync]")
{
    DynamicPrintConfig printer = make_u1_printer();
    DynamicPrintConfig process = DynamicPrintConfig::full_print_config();
    process.set_key_value("process_flow_support", new ConfigOptionStrings{ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW });
    process.set_key_value("outer_wall_speed", new ConfigOptionFloats{ 60.0, 120.0 });
    process.set_key_value("inner_wall_speed", new ConfigOptionFloats{ 80.0, 160.0 });
    REQUIRE(split_process_per_nozzle(process, 4));
    const int t3 = process_nozzle_slot(process, "outer_wall_speed", 2, fvtStandard);
    REQUIRE(t3 >= 0);
    process.option<ConfigOptionFloats>("outer_wall_speed")->values[size_t(t3)] = 45.0;
    DynamicPrintConfig saved = process;
    process.option<ConfigOptionFloats>("outer_wall_speed")->values[0] = 70.0;

    ExtruderSyncRequest request;
    request.type                 = Preset::TYPE_PRINT;
    request.edited               = &process;
    request.saved                = &saved;
    request.printer              = &printer;
    request.keys                 = { "outer_wall_speed", "inner_wall_speed" };
    request.open_page_keys       = { "outer_wall_speed" };
    request.source_flow_mode     = FLOW_MODE_STANDARD;
    request.source_nozzle        = 0;
    request.process_split_nozzle = true;

    const ExtruderSyncPlan plan = plan_extruder_sync(request);
    REQUIRE(plan.scope == ExtruderSyncScope::ProcessNozzle);
    REQUIRE(plan.columns.size() == 4);
    REQUIRE(plan_has_key(plan, "outer_wall_speed"));
    REQUIRE(plan_row(plan, "outer_wall_speed")->initially_ticked);
    REQUIRE_FALSE(plan_has_key(plan, "inner_wall_speed"));
}

TEST_CASE("H3C rack hardware stays out of the copy and a single tool offers no printer copy", "[ExtruderSync]")
{
    DynamicPrintConfig h3c = DynamicPrintConfig::full_print_config();
    h3c.set_key_value("single_extruder_multi_material", new ConfigOptionBool(false));
    h3c.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4 });
    h3c.set_key_value("extruder_max_nozzle_count", new ConfigOptionInts{ 9 });
    h3c.set_key_value("extruder_rack_nozzle_diameter", new ConfigOptionStrings{ "0.4,0.4,0.2,0.6:high_flow" });
    h3c.set_key_value("printer_extruder_id", new ConfigOptionInts{ 1, 1, 1 });
    h3c.set_key_value("printer_extruder_variant", new ConfigOptionStrings{ "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive TPU285" });
    h3c.set_key_value("extruder_variant_list", new ConfigOptionStrings{ "Direct Drive Standard,Direct Drive High Flow,Direct Drive TPU285" });
    h3c.set_key_value("nozzle_volume_type", new ConfigOptionEnumsGeneric{ int(nvtStandard) });
    h3c.set_key_value("retraction_length", new ConfigOptionFloats{ 0.8, 1.2, 0.6 });
    h3c.set_key_value("z_hop", new ConfigOptionFloats{ 0.4, 0.4, 0.4 });

    ExtruderSyncRequest single = printer_request(h3c, h3c, 0);
    single.keys.push_back("extruder_max_nozzle_count");
    const ExtruderSyncPlan none = plan_extruder_sync(single);
    REQUIRE(none.columns.size() < 2);
    REQUIRE(none.rows.empty());

    DynamicPrintConfig rack = h3c;
    rack.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4, 0.4 });
    rack.set_key_value("extruder_max_nozzle_count", new ConfigOptionInts{ 9, 6 });
    rack.set_key_value("extruder_rack_nozzle_diameter", new ConfigOptionStrings{ "0.4,0.2", "0.4,0.6:high_flow" });
    rack.set_key_value("nozzle_volume_type", new ConfigOptionEnumsGeneric{ int(nvtStandard), int(nvtHighFlow) });
    rack.set_key_value("extruder_type", new ConfigOptionEnumsGeneric{ int(etDirectDrive), int(etDirectDrive) });
    rack.set_key_value("printer_extruder_id", new ConfigOptionInts{ 1, 1, 1, 2, 2, 2 });
    rack.set_key_value("printer_extruder_variant",
                       new ConfigOptionStrings{ "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive TPU285",
                                                "Direct Drive Standard", "Direct Drive High Flow", "Direct Drive TPU285" });
    rack.set_key_value("extruder_variant_list",
                       new ConfigOptionStrings{ "Direct Drive Standard,Direct Drive High Flow,Direct Drive TPU285",
                                                "Direct Drive Standard,Direct Drive High Flow,Direct Drive TPU285" });
    rack.set_key_value("retraction_length", new ConfigOptionFloats{ 0.8, 1.2, 0.6, 0.9, 1.4, 0.7 });
    rack.set_key_value("min_layer_height", new ConfigOptionFloats{ 0.08, 0.12 });
    rack.set_key_value("extruder_offset", new ConfigOptionPoints{ Vec2d(0, 0), Vec2d(1, 0) });

    ExtruderSyncRequest request = printer_request(rack, rack, 0);
    request.printer             = &rack;
    const ExtruderSyncPlan plan = plan_extruder_sync(request);
    REQUIRE(plan.columns.size() == 2);
    REQUIRE_FALSE(plan_has_key(plan, "extruder_rack_nozzle_diameter"));
    REQUIRE_FALSE(plan_has_key(plan, "extruder_max_nozzle_count"));
    REQUIRE_FALSE(plan_has_key(plan, "nozzle_diameter"));
    REQUIRE_FALSE(plan_has_key(plan, "nozzle_volume_type"));
    REQUIRE_FALSE(plan_has_key(plan, "extruder_offset"));
    // T2 carries High Flow, so the Standard retraction slot is not offered to it.
    REQUIRE_FALSE(plan_has_key(plan, "retraction_length"));
    REQUIRE(plan_has_key(plan, "min_layer_height"));
    REQUIRE_FALSE(plan_row(plan, "min_layer_height")->initially_ticked);

    DynamicPrintConfig filament = DynamicPrintConfig::full_print_config();
    filament.set_key_value("filament_flow_support", new ConfigOptionStrings{ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW });
    filament.set_key_value("nozzle_temperature", new ConfigOptionInts{ 220, 240 });
    ExtruderSyncRequest filament_request;
    filament_request.type             = Preset::TYPE_FILAMENT;
    filament_request.edited           = &filament;
    filament_request.saved            = &filament;
    filament_request.keys             = { "nozzle_temperature" };
    filament_request.open_page_keys   = { "nozzle_temperature" };
    filament_request.source_flow_mode = FLOW_MODE_STANDARD;
    filament_request.flow_modes       = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    const ExtruderSyncPlan filament_plan = plan_extruder_sync(filament_request);
    REQUIRE(plan_has_key(filament_plan, "nozzle_temperature"));
    REQUIRE(initially_ticked_selection(filament_plan).empty());
}

TEST_CASE("Hardware keys are never copyable", "[ExtruderSync]")
{
    REQUIRE(is_extruder_sync_hardware_key("nozzle_diameter"));
    REQUIRE(is_extruder_sync_hardware_key("extruder_rack_nozzle_diameter"));
    REQUIRE(is_extruder_sync_hardware_key("extruder_offset"));
    REQUIRE_FALSE(is_extruder_sync_hardware_key("retraction_length"));
    REQUIRE_FALSE(is_extruder_sync_hardware_key("nozzle_temperature"));
}
