// EDGE: the user's table of adaptive volumetric speed (filament_adaptive_flow_table, AdaptiveFlowTable): its text form, the
// limit it gives, who wins against Bambu's formula, and how presets, per-nozzle values and Bambu exports take it.
#include <catch2/catch.hpp>

#include "libslic3r/AdaptiveFlowTable.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Format/BambuExport.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetFlowVariant.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ToolSlots.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

DynamicPrintConfig three_filaments()
{
    DynamicPrintConfig cfg = DynamicPrintConfig::full_print_config();
    cfg.set_deserialize_strict("filament_diameter", "1.75,1.75,1.75");
    cfg.option<ConfigOptionFloats>("filament_max_volumetric_speed", true)->values = { 10., 10., 10. };
    cfg.option<ConfigOptionFloats>("filament_flow_ratio", true)->values           = { 1., 1., 1. };
    cfg.option<ConfigOptionBools>("enable_pressure_advance", true)->values        = { 0, 0, 0 };
    return cfg;
}

} // namespace

TEST_CASE("The adaptive flow table reads and writes plain text", "[AdaptiveFlowTable]")
{
    const AdaptiveFlowTable table = AdaptiveFlowTable::parse("0.2=9 0.08=4.5  0.12=6");
    REQUIRE(table.rows.size() == 3);
    CHECK_THAT(table.rows.front().layer_height, WithinAbs(0.08, 1e-6));
    CHECK_THAT(table.rows.back().max_flow, WithinAbs(9., 1e-6));
    CHECK(table.serialize() == "0.08=4.5 0.12=6 0.2=9");
    CHECK(AdaptiveFlowTable::parse(table.serialize()).rows == table.rows);

    // Anything else is no table at all, never half of one.
    for (const char *bad : { "", "   ", "0.2", "0.2=", "=9", "0.2=9 0.2=8", "0.2=9 0.2001=8", "0.2=0", "0=9", "-0.2=9", "0.2=-9", "0.2=nan", "0.2=inf",
                             "0.2=1e3", "0.2=9 x", "0.2=9,0.3=10", "0.2:9", "0.2=9=3", "0.2=9mm", "0.2.1=9", "11=9", "0.2=1001" }) {
        CAPTURE(bad);
        CHECK(AdaptiveFlowTable::parse(bad).empty());
    }
}

TEST_CASE("The adaptive flow table interpolates between rows and keeps the nearest outside", "[AdaptiveFlowTable]")
{
    const AdaptiveFlowTable table = AdaptiveFlowTable::parse("0.08=4 0.12=6 0.2=8");
    CHECK_THAT(table.max_flow_at(0.08), WithinAbs(4., 1e-6));
    CHECK_THAT(table.max_flow_at(0.10), WithinAbs(5., 1e-6));
    CHECK_THAT(table.max_flow_at(0.12), WithinAbs(6., 1e-6));
    CHECK_THAT(table.max_flow_at(0.16), WithinAbs(7., 1e-6));
    CHECK_THAT(table.max_flow_at(0.2), WithinAbs(8., 1e-6));
    CHECK_THAT(table.max_flow_at(0.), WithinAbs(4., 1e-6));
    CHECK_THAT(table.max_flow_at(0.02), WithinAbs(4., 1e-6));
    CHECK_THAT(table.max_flow_at(0.4), WithinAbs(8., 1e-6));
    CHECK(AdaptiveFlowTable().max_flow_at(0.2) == 0.);
    CHECK_THAT(AdaptiveFlowTable::parse("0.2=5").max_flow_at(0.08), WithinAbs(5., 1e-6));

    AdaptiveFlowTable edited = table;
    CHECK(edited.set_row(0.12, 5.5));
    CHECK(edited.set_row(0.16, 7.5));
    CHECK(edited.serialize() == "0.08=4 0.12=5.5 0.16=7.5 0.2=8");
    CHECK_FALSE(edited.set_row(0., 5.));
    CHECK_FALSE(edited.set_row(0.24, 0.));
    CHECK_FALSE(edited.set_row(0.24, std::nan("")));
    CHECK(edited.rows.size() == 4);
    // The speed column is the speed the slicer prints that flow at.
    CHECK_THAT(extrusion_line_area(0.42, 0.2), WithinRel(Flow(0.42f, 0.2f, 0.4f).mm3_per_mm(), 1e-4));
    CHECK_THAT(extrusion_line_area(0.42, 0.08), WithinRel(Flow(0.42f, 0.08f, 0.4f).mm3_per_mm(), 1e-4));
}

TEST_CASE("A table caps the flow by layer height, below the filament's own limit and instead of the formula", "[AdaptiveFlowTable][AdaptiveVolumetricSpeed]")
{
    DynamicPrintConfig cfg = three_filaments();
    cfg.option<ConfigOptionStrings>("volumetric_speed_coefficients", true)->values = { "0 0 0 0 0 3", "0 0 0 0 0 3", "0 0 0 0 0 3" };
    cfg.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values  = { "0.1=5 0.2=20", "", "0.1=5" };

    SECTION("off: neither is read")
    {
        cfg.set_deserialize_strict("filament_adaptive_volumetric_speed", "0,0,nil");
        const ResolvedFilamentFlow flow = ResolvedFilamentFlow::resolve(cfg);
        CHECK(flow.adaptive_table.empty());
        CHECK(flow.adaptive_fit.empty());
        CHECK(flow.adaptive_max_volumetric_speed(0, 10., 0.1, 0.42) == 10.);
    }
    SECTION("on")
    {
        cfg.set_deserialize_strict("filament_adaptive_volumetric_speed", "1,1,0");
        const ResolvedFilamentFlow flow = ResolvedFilamentFlow::resolve(cfg);
        // Filament 1: the table, up to the filament's limit; the formula (3) no longer acts.
        CHECK_THAT(flow.adaptive_max_volumetric_speed(0, 10., 0.1, 0.42), WithinAbs(5., 1e-6));
        CHECK_THAT(flow.adaptive_max_volumetric_speed(0, 10., 0.12, 0.42), WithinAbs(8., 1e-6));
        CHECK_THAT(flow.adaptive_max_volumetric_speed(0, 10., 0.2, 0.42), WithinAbs(10., 1e-6));
        CHECK_THAT(flow.adaptive_max_volumetric_speed(0, 0., 0.2, 0.42), WithinAbs(20., 1e-6)); // no limit of its own
        // Filament 2: no table, the formula. Filament 3: a table that is off.
        CHECK_THAT(flow.adaptive_max_volumetric_speed(1, 10., 0.1, 0.42), WithinAbs(3., 1e-6));
        CHECK(flow.adaptive_max_volumetric_speed(2, 10., 0.1, 0.42) == 10.);
        CHECK(flow.table_max_flow(1, 0.1) == 0.);
        CHECK(flow.table_max_flow(2, 0.1) == 0.);
    }
    SECTION("malformed text is no table: the formula again")
    {
        cfg.set_deserialize_strict("filament_adaptive_volumetric_speed", "1,1,1");
        cfg.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values = { "0.1=5 0.2", "junk", "" };
        const ResolvedFilamentFlow flow = ResolvedFilamentFlow::resolve(cfg);
        CHECK(flow.adaptive_table.empty());
        for (unsigned id = 0; id < 3; ++id)
            CHECK_THAT(flow.adaptive_max_volumetric_speed(id, 10., 0.1, 0.42), WithinAbs(3., 1e-6));
    }
}

TEST_CASE("The rows shown without a table are the limit already in force", "[AdaptiveFlowTable]")
{
    // No formula: one row, the flow limit, which holds at every layer height.
    const AdaptiveFlowTable single = default_adaptive_flow_rows("", 3.2, 0.12, 0.42, 0.4);
    CHECK(single.serialize() == "0.12=3.2");
    CHECK_THAT(single.max_flow_at(0.28), WithinAbs(3.2, 1e-6));
    CHECK(default_adaptive_flow_rows("0 0 0 0 0 0", 3.2, 0.12, 0.42, 0.4).serialize() == "0.12=3.2");

    // Bambu's formula: its values at the line width.
    const std::string        coefficients = "12.4717 -2.8601 9.7830 2.9503 3.9235 -1.8644";
    const VolumetricSpeedFit fit          = parse_volumetric_speed_coefficients(coefficients);
    const AdaptiveFlowTable  rows         = default_adaptive_flow_rows(coefficients, 12., 0.2, 0.42, 0.4);
    REQUIRE(!rows.empty());
    REQUIRE(rows.find(0.2) >= 0);
    CHECK_THAT(rows.max_flow_at(0.2), WithinAbs(fit.max_volumetric_speed(0.2, 0.42), 1e-3));
    CHECK(rows.rows.front().layer_height >= 0.08 - 1e-9);
    CHECK(rows.rows.back().layer_height <= 0.28 + 1e-9);
}

TEST_CASE("A calibration writes rows into the table of one flow variant", "[AdaptiveFlowTable]")
{
    DynamicPrintConfig filament = DynamicPrintConfig::full_print_config();
    filament.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values                 = { "", "" };
    filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true)->values = { 0, 0 };
    CHECK(set_adaptive_flow_row(filament, 1, 0.2, 18.25));
    CHECK(set_adaptive_flow_row(filament, 1, 0.08, 9.));
    CHECK(set_adaptive_flow_row(filament, 1, 0.2, 17.));
    CHECK_FALSE(set_adaptive_flow_row(filament, 1, 0.12, 0.));
    CHECK(filament.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values == std::vector<std::string>{ "", "0.08=9 0.2=17" });
    CHECK(filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed")->values == std::vector<unsigned char>{ 0, 1 });

    // A max flowrate or speed test prints past the table.
    calib_lift_filament_flow_limits(filament);
    CHECK(filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed")->values == std::vector<unsigned char>{ 0, 0 });
    CHECK(filament.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values.back() == "0.08=9 0.2=17");
}

TEST_CASE("The table is a filament preset value per flow variant", "[AdaptiveFlowTable]")
{
    const ConfigOptionDef *def = print_config_def.get("filament_adaptive_flow_table");
    REQUIRE(def != nullptr);
    CHECK(def->type == coStrings);
    CHECK(def->mode == comAdvanced);
    CHECK(is_filament_flow_variant_option("filament_adaptive_flow_table"));
    const auto &options = Preset::filament_options();
    CHECK(std::find(options.begin(), options.end(), "filament_adaptive_flow_table") != options.end());

    // Through the text of a config file and the G-code's config block, spaces and all.
    DynamicPrintConfig cfg;
    cfg.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values = { "0.08=4.5 0.2=9", "" };
    DynamicPrintConfig back;
    back.set_deserialize_strict("filament_adaptive_flow_table", cfg.opt_serialize("filament_adaptive_flow_table"));
    CHECK(back.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values == std::vector<std::string>{ "0.08=4.5 0.2=9", "" });
}

TEST_CASE("A per-nozzle filament value can be a table", "[AdaptiveFlowTable][FilamentValues]")
{
    CHECK(validate_filament_nozzle_value("filament_adaptive_flow_table", "0.2=12 0.4=22").empty());
    const auto variants = parse_filament_nozzle_variants("0.6: filament_adaptive_flow_table=0.2=12 0.4=22, nozzle_temperature=230");
    REQUIRE(variants.size() == 1);
    REQUIRE(variants[0].values.size() == 2);
    CHECK(variants[0].values[0].second == "0.2=12 0.4=22");
}

TEST_CASE("A Bambu export leaves the table and the speed limit out and keeps Bambu's own keys", "[AdaptiveFlowTable][BambuExport]")
{
    CHECK(BambuExport::find_key("filament_adaptive_flow_table") == nullptr);
    CHECK(BambuExport::find_key("filament_max_print_speed") == nullptr);

    DynamicPrintConfig project = DynamicPrintConfig::full_print_config();
    project.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values                = { "0.08=4 0.2=9" };
    project.option<ConfigOptionFloats>("filament_max_print_speed", true)->values                     = { 30. };
    project.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true)->values   = { 1 };
    project.option<ConfigOptionStrings>("volumetric_speed_coefficients", true)->values               = { "1 2 3 4 5 6" };
    BambuExport::Context context = BambuExport::Context::from_project(project);
    BambuExport::Report  report;
    const BambuExport::Config out = BambuExport::convert_project(project, context, report);
    CHECK(out.count("filament_adaptive_flow_table") == 0);
    CHECK(out.count("filament_max_print_speed") == 0);
    CHECK(report.dropped.count("filament_adaptive_flow_table") == 1);
    REQUIRE(out.count("filament_adaptive_volumetric_speed") == 1);
    CHECK(out.at("filament_adaptive_volumetric_speed").values.front() == "1");
    REQUIRE(out.count("volumetric_speed_coefficients") == 1);
    CHECK(out.at("volumetric_speed_coefficients").values.front() == "1 2 3 4 5 6");
}

TEST_CASE("Reads the layer height tag of both G-code styles", "[AdaptiveFlowTable]")
{
    float height = 0.1f;
    CHECK(read_layer_height_tag(";HEIGHT:0.24", height));
    CHECK_THAT(height, WithinAbs(0.24f, 1e-6));
    CHECK(read_layer_height_tag("; LAYER_HEIGHT: 0.08", height));
    CHECK_THAT(height, WithinAbs(0.08f, 1e-6));
    for (const char *other : { "", ";Z:0.4", "G1 X1", "; layer_height = 0.2", ";HEIGHT:", ";HEIGHT:x" }) {
        CAPTURE(other);
        CHECK_FALSE(read_layer_height_tag(other, height));
    }
    CHECK_THAT(height, WithinAbs(0.08f, 1e-6));
}
