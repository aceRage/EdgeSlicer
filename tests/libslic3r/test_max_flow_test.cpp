// EDGE: Calibration > Max flowrate at a chosen layer height (MaxFlowTest): the test's numbers, what the printer reaches, the
// result, the row it becomes, the list of tests in the data folder, and the preset that takes the row.
#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/Flow.hpp"
#include "libslic3r/MaxFlowTest.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <boost/filesystem.hpp>

#include <cmath>
#include <fstream>
#include <string>
#include <vector>

namespace fs = boost::filesystem;
using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

struct ScopedTemporaryDir
{
    fs::path root = edge_test::snorca_tests_dir() / fs::unique_path("max_flow_%%%%%%%%");
    ScopedTemporaryDir() { fs::create_directories(root); }
    ~ScopedTemporaryDir()
    {
        boost::system::error_code ec;
        fs::remove_all(root, ec);
    }
};

// One config for the three presets: 0.4 nozzle, 500 mm/s, 5000 mm/s2 for the outer wall, a wide bed.
DynamicPrintConfig setup()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.option<ConfigOptionFloats>("nozzle_diameter", true)->values                    = { 0.4 };
    config.option<ConfigOptionFloats>("min_layer_height", true)->values                   = { 0.08 };
    config.option<ConfigOptionFloats>("max_layer_height", true)->values                   = { 0.28 };
    config.option<ConfigOptionFloats>("machine_max_speed_x", true)->values                = { 500., 200. };
    config.option<ConfigOptionFloats>("machine_max_speed_y", true)->values                = { 500., 200. };
    config.option<ConfigOptionFloats>("machine_max_speed_e", true)->values                = { 30., 25. };
    config.option<ConfigOptionFloats>("machine_max_acceleration_extruding", true)->values = { 20000., 20000. };
    config.option<ConfigOptionFloats>("machine_max_acceleration_x", true)->values         = { 20000., 20000. };
    config.option<ConfigOptionFloats>("machine_max_acceleration_y", true)->values         = { 20000., 20000. };
    config.option<ConfigOptionFloats>("default_acceleration", true)->values               = { 10000. };
    config.option<ConfigOptionFloats>("outer_wall_acceleration", true)->values            = { 5000. };
    config.option<ConfigOptionFloats>("filament_flow_ratio", true)->values                = { 0.98 };
    config.option<ConfigOptionFloats>("filament_max_volumetric_speed", true)->values      = { 12. };
    config.option<ConfigOptionPoints>("printable_area", true)->values = { { 0., 0. }, { 256., 0. }, { 256., 256. }, { 0., 256. } };
    return config;
}

MaxFlowTest plan(const DynamicPrintConfig &c, double start, double end, double step, double layer_height = 0., FilamentVolumeType type = fvtStandard)
{
    return plan_max_flow_test(c, c, c, type, start, end, step, layer_height);
}

struct TestFilaments : public PresetCollection
{
    TestFilaments()
        : PresetCollection(Preset::TYPE_FILAMENT, Preset::filament_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()),
                           "Default Filament")
    {
        DynamicPrintConfig config = this->default_preset().config;
        this->load_preset("", "System PLA", config, false);
        Preset *parent     = this->find_preset("System PLA", false, true);
        parent->is_system  = true;
        parent->is_visible = true;
    }
};

} // namespace

TEST_CASE("The default max flowrate test keeps its numbers", "[MaxFlowTest][Calib]")
{
    const DynamicPrintConfig config = setup();
    const MaxFlowTest        test   = plan(config, 5., 20., 0.5);
    // What Plater::calib_max_vol_speed computed before, to the last bit.
    const double nozzle = 0.4, line_width = nozzle * 1.75, layer_height = nozzle * 0.8;
    const double mm3 = Flow(line_width, layer_height, nozzle).mm3_per_mm() * 0.98;
    CHECK(test.layer_height == layer_height);
    CHECK(test.line_width == line_width);
    CHECK(test.mm3_per_mm == mm3);
    CHECK(test.height == (20. - 5. + 1) / 0.5);
    CHECK_FALSE(test.capped);
    // The dialog's "0.32" is the same test.
    CHECK(plan(config, 5., 20., 0.5, 0.32).layer_height == layer_height);
    CHECK(test.speed_at(10.) == std::round(5. / mm3 + 10. * (0.5 / mm3)));
    CHECK_THAT(test.flow_at(10.), WithinAbs(10., 0.5 * mm3 + 1e-9));
    CHECK_THAT(test.top_flow(), WithinAbs(21. - 0.5 * layer_height, 0.5 * mm3 + 1e-9));
}

TEST_CASE("The max flowrate test stops where the printer does", "[MaxFlowTest][Calib]")
{
    DynamicPrintConfig config = setup();
    // 0.08 mm: 500 mm/s with a 0.7 x 0.08 mm wall.
    MaxFlowTest thin = plan(config, 5., 40., 0.5, 0.08);
    CHECK_THAT(thin.reachable, WithinRel(500. * thin.mm3_per_mm, 1e-9));
    CHECK_THAT(thin.reachable, WithinAbs(26.8, 0.3));
    CHECK(thin.capped);
    CHECK_THAT(thin.top_flow(), WithinAbs(thin.reachable, 0.05));
    CHECK(thin.speed_at(thin.height) <= 500.);
    // Only the margin above the end is out of reach: shorter, but the asked-for range is there.
    const MaxFlowTest close = plan(config, 5., thin.reachable - 0.3, 0.5, 0.08);
    CHECK_FALSE(close.capped);
    CHECK(close.speed_at(close.height) <= 500.);
    CHECK(close.top_flow() >= close.end);

    // A slow outer wall acceleration: half of a 140 mm straight at full speed.
    config.option<ConfigOptionFloats>("outer_wall_acceleration")->values = { 2000. };
    thin = plan(config, 5., 40., 0.5, 0.08);
    CHECK_THAT(thin.reachable / thin.mm3_per_mm, WithinAbs(std::sqrt(2000. * 70.), 1e-6));
    // The process leaves the acceleration to the printer.
    config.option<ConfigOptionFloats>("default_acceleration")->values = { 0. };
    CHECK_THAT(plan(config, 5., 40., 0.5, 0.08).reachable / thin.mm3_per_mm, WithinAbs(500., 1e-6));
    // A narrow bed narrows the model and its straights.
    config = setup();
    config.option<ConfigOptionPoints>("printable_area")->values = { { 0., 0. }, { 100., 0. }, { 100., 100. }, { 0., 100. } };
    CHECK_THAT(plan(config, 5., 40., 0.5, 0.08).reachable / thin.mm3_per_mm, WithinAbs(std::sqrt(5000. * 35.), 1e-6));
    // The extruder's own top speed.
    config = setup();
    config.option<ConfigOptionFloats>("machine_max_speed_e")->values = { 5. };
    CHECK_THAT(plan(config, 5., 40., 0.5).reachable, WithinRel(5. * 0.25 * M_PI * 1.75 * 1.75, 1e-6));
    // Nothing above the start is reachable: no test.
    CHECK_FALSE(plan(setup(), 30., 40., 0.5, 0.08).valid());

    CHECK_THAT(max_flow_test_min_layer_height(setup(), 0.4), WithinAbs(0.08, 1e-9));
    config.option<ConfigOptionFloats>("min_layer_height")->values = { 0. };
    CHECK_THAT(max_flow_test_min_layer_height(config, 0.4), WithinAbs(0.04, 1e-9));
}

TEST_CASE("The measured height becomes the flow the G-code had there", "[MaxFlowTest][Calib]")
{
    const MaxFlowTest test = plan(setup(), 5., 20., 0.5, 0.2);
    REQUIRE(test.valid());
    const MaxFlowResult ten = max_flow_result(test, 10., false, 10.);
    REQUIRE(ten.valid);
    CHECK_FALSE(ten.at_least);
    CHECK_THAT(ten.failed_flow, WithinAbs(10., 0.1));
    CHECK(ten.saved_flow <= ten.failed_flow * 0.9);
    CHECK_THAT(ten.saved_flow, WithinAbs(ten.failed_flow * 0.9, 0.1));
    CHECK_THAT(max_flow_result(test, 10., false, 0.).saved_flow, WithinAbs(ten.failed_flow, 0.1));
    // A good wall says "at least", and needs no margin.
    const MaxFlowResult top = max_flow_result(test, 0., true, 10.);
    REQUIRE(top.valid);
    CHECK(top.at_least);
    CHECK_THAT(top.saved_flow, WithinAbs(test.top_flow(), 0.1));
    for (const double height : { 0., -1., test.height + 1., std::nan("") })
        CHECK_FALSE(max_flow_result(test, height, false, 10.).valid);
    CHECK_FALSE(max_flow_result(test, 10., false, 100.).valid);
    CHECK_FALSE(max_flow_result(MaxFlowTest(), 10., false, 10.).valid);
}

TEST_CASE("A result writes one row of one flow type", "[MaxFlowTest][AdaptiveFlowTable]")
{
    DynamicPrintConfig filament = setup();
    filament.option<ConfigOptionStrings>("filament_flow_support", true)->values                    = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    filament.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values             = { "0.08=5 0.2=9", "0.2=20" };
    filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true)->values = { 0, 0 };
    filament.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values                   = { 12., 24. };
    filament.option<ConfigOptionStrings>("filament_nozzle_variants", true)->values                 = { "0.6: filament_max_volumetric_speed=30" };

    CHECK_THAT(filament_flow_row(filament, fvtHighFlow, 0.2), WithinAbs(20., 1e-9));
    CHECK(filament_flow_row(filament, fvtHighFlow, 0.08) == 0.);
    REQUIRE(save_filament_flow_row(filament, fvtHighFlow, 0.12, 15.5, false, 0.4, 0.42));
    CHECK(filament.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values == std::vector<std::string>{ "0.08=5 0.2=9", "0.12=15.5 0.2=20" });
    CHECK(filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed")->values == std::vector<unsigned char>{ 0, 1 });
    CHECK(filament.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values == std::vector<double>{ 12., 24. });
    CHECK(filament.option<ConfigOptionStrings>("filament_nozzle_variants")->values.front() == "0.6: filament_max_volumetric_speed=30");

    REQUIRE(save_filament_flow_row(filament, fvtStandard, 0.2, 14., true, 0.4, 0.42));
    CHECK(filament.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values.front() == "0.08=5 0.2=14");
    CHECK(filament.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values == std::vector<double>{ 14., 24. });
    CHECK_FALSE(save_filament_flow_row(filament, fvtStandard, 0.2, 0., false, 0.4, 0.42));

    SECTION("a filament without High Flow values gets them")
    {
        DynamicPrintConfig standard = setup();
        standard.option<ConfigOptionStrings>("filament_flow_support", true)->values        = { FLOW_MODE_STANDARD };
        standard.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values = { "0.2=9" };
        CHECK(filament_flow_row(standard, fvtHighFlow, 0.2) == 0.);
        REQUIRE(save_filament_flow_row(standard, fvtHighFlow, 0.2, 22., true, 0.4, 0.42));
        CHECK(standard.option<ConfigOptionStrings>("filament_flow_support")->values == std::vector<std::string>{ FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW });
        CHECK(standard.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values == std::vector<std::string>{ "0.2=9", "0.2=22" });
        CHECK(standard.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values == std::vector<double>{ 12., 22. });
    }
    SECTION("a filament that follows Bambu's formula keeps it at the other layer heights")
    {
        DynamicPrintConfig formula = setup();
        formula.option<ConfigOptionStrings>("volumetric_speed_coefficients", true)->values            = { "0 0 0 0 0 9" };
        formula.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true)->values = { 1 };
        REQUIRE(save_filament_flow_row(formula, fvtStandard, 0.2, 7., false, 0.4, 0.42));
        CHECK(formula.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values.front() == "0.08=9 0.12=9 0.16=9 0.2=7 0.24=9 0.28=9");
    }
}

TEST_CASE("The max flowrate tests are remembered", "[MaxFlowTest]")
{
    ScopedTemporaryDir temp;
    const std::string  file = (temp.root / "max_flow_tests.json").string();
    CHECK(load_max_flow_test_records(file).empty());
    MaxFlowTestRecord record;
    record.test            = plan(setup(), 5., 40., 0.5, 0.08);
    record.time            = 1766500000;
    record.filament_preset = "My \"TPU\" \xC3\xA9";
    record.printer_preset  = "X1C";
    record.flow_type       = fvtHighFlow;
    REQUIRE(add_max_flow_test_record(file, record));
    record.test = plan(setup(), 5., 20., 0.5);
    REQUIRE(add_max_flow_test_record(file, record));

    std::vector<MaxFlowTestRecord> records = load_max_flow_test_records(file);
    REQUIRE(records.size() == 2);
    CHECK_FALSE(records[0].test.capped); // newest first
    CHECK(records[1].test.capped);
    CHECK(records[1].filament_preset == record.filament_preset);
    CHECK(records[1].flow_type == fvtHighFlow);
    // The same flow at the same height, after the round trip.
    CHECK(records[0].test.flow_at(12.3) == record.test.flow_at(12.3));

    for (size_t i = 0; i < 2 * MAX_FLOW_TEST_RECORDS; ++i)
        REQUIRE(add_max_flow_test_record(file, record));
    CHECK(load_max_flow_test_records(file).size() == MAX_FLOW_TEST_RECORDS);
    for (const char *bad : { "", "nonsense", "[]", R"({"tests":[{}, {"time":"x"}, 3]})", R"({"tests":{}})" }) {
        CAPTURE(bad);
        CHECK(parse_max_flow_test_records(bad).empty());
    }
}

TEST_CASE("A stored user filament takes the row without losing the open preset's edits", "[MaxFlowTest][Preset]")
{
    ScopedTemporaryDir temp;
    fs::create_directories(temp.root / PRESET_FILAMENT_NAME);
    for (const char *name : { "Mine", "Other" })
        std::ofstream((temp.root / PRESET_FILAMENT_NAME / (std::string(name) + ".json")).string())
            << R"({"type":"filament","name":")" << name << R"(","from":"User","version":"1.0.0","inherits":"System PLA","filament_adaptive_flow_table":["0.2=9"]})";
    TestFilaments              filaments;
    PresetsConfigSubstitutions substitutions;
    filaments.load_presets(temp.root.string(), PRESET_FILAMENT_NAME, substitutions, ForwardCompatibilitySubstitutionRule::EnableSilent);
    REQUIRE(filaments.find_preset("Mine", false, true) != nullptr);

    auto table = [](const DynamicPrintConfig &config) { return config.option<ConfigOptionStrings>("filament_adaptive_flow_table")->values.front(); };
    auto save  = [&filaments](const std::string &name) {
        return filaments.update_user_preset(name, [](DynamicPrintConfig &config) { save_filament_flow_row(config, fvtStandard, 0.08, 6., false, 0.4, 0.42); });
    };
    REQUIRE(filaments.select_preset_by_name("Mine", true));
    filaments.get_edited_preset().config.option<ConfigOptionFloats>("filament_cost")->values = { 77. };

    // Another preset than the open one: stored, nothing selected.
    REQUIRE(save("Other"));
    CHECK(filaments.get_edited_preset().name == "Mine");
    CHECK(table(filaments.get_edited_preset().config) == "0.2=9");
    CHECK(table(filaments.find_preset("Other", false, true)->config) == "0.08=6 0.2=9");

    // The open one: the row is stored and shown, the unsaved edit stays unsaved.
    const DynamicPrintConfig before = filaments.find_preset("Mine", false, true)->config;
    REQUIRE(save("Mine"));
    CHECK(table(filaments.get_edited_preset().config) == "0.08=6 0.2=9");
    CHECK(filaments.current_dirty_options() == std::vector<std::string>{ "filament_cost" });
    CHECK(filaments.find_preset("Mine", false, true)->config.option<ConfigOptionFloats>("filament_cost")->values !=
          std::vector<double>{ 77. });
    // On disk: read back.
    {
        std::ifstream     in((temp.root / PRESET_FILAMENT_NAME / "Mine.json").string());
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(text.find("0.08=6 0.2=9") != std::string::npos);
    }
    // Undo puts the stored values back.
    REQUIRE(filaments.update_user_preset("Mine", [&before](DynamicPrintConfig &config) {
        config.apply_only(before, { "filament_adaptive_flow_table", "filament_adaptive_volumetric_speed" });
    }));
    CHECK(filaments.find_preset("Mine", false, true)->config == before);

    CHECK_FALSE(save("System PLA"));
    CHECK_FALSE(save("Default Filament"));
    CHECK_FALSE(save("Nobody"));
}
