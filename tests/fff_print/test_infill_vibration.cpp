// Infill vibration notice (InfillVibration.hpp): sparse infill in Gyroid, Honeycomb or 3D Honeycomb that really prints at
// 10000 mm/s2 or more raises one slicing warning per plate, on any printer.

#include <catch2/catch.hpp>

#include "libslic3r/libslic3r.h"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/InfillVibration.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "test_data.hpp"

#include <functional>
#include <string>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

// Gyroid at 10000 mm/s2 on a machine that allows 20000: the notice is due unless a test changes something.
DynamicPrintConfig vibrating_config()
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "gcode_flavor", "marlin" },
        { "machine_max_acceleration_extruding", "20000,20000" },
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "wall_loops", "2" },
        { "top_shell_layers", "3" },
        { "bottom_shell_layers", "3" },
        { "enable_prime_tower", "0" },
        { "sparse_infill_density", "15%" },
        { "sparse_infill_pattern", "gyroid" },
        { "default_acceleration", "10000" },
        { "sparse_infill_acceleration", "100%" },
    });
    return config;
}

// The current infill vibration warnings after slicing one 20 mm cube; `edit` may change the object first.
std::vector<std::string> notices(const DynamicPrintConfig &config, const std::function<void(ModelObject &)> &edit = nullptr)
{
    Model        model;
    ModelObject *object = model.add_object();
    object->name        = "cube.stl";
    object->add_volume(TriangleMesh(its_make_cube(20., 20., 20.)));
    object->add_instance()->set_offset(Vec3d(80., 80., 0.));
    if (edit)
        edit(*object);
    object->ensure_on_bed();

    Print print;
    print.apply(model, config);
    print.validate();
    REQUIRE_FALSE(gcode(print).empty());

    std::vector<std::string> out;
    for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
        if (w.current && w.message_id == int(PrintStateBase::SlicingInfillVibration)) {
            CHECK(w.level == PrintStateBase::WarningLevel::NON_CRITICAL);
            out.push_back(w.message);
        }
    return out;
}

size_t notice_count(std::initializer_list<ConfigBase::SetDeserializeItem> changes)
{
    DynamicPrintConfig config = vibrating_config();
    config.set_deserialize_strict(changes);
    return notices(config).size();
}

bool has_text(const std::string &text, const std::string &what) { return text.find(what) != std::string::npos; }

} // namespace

TEST_CASE("Infill vibration: the patterns and the threshold", "[InfillVibration]")
{
    for (int i = 0; i < int(ipCount); ++i) {
        const InfillPattern pattern = InfillPattern(i);
        INFO("pattern " << i);
        const bool expected = pattern == ipGyroid || pattern == ipHoneycomb || pattern == ip3DHoneycomb;
        CHECK(infill_pattern_vibrates(pattern) == expected);
        InfillVibrationCheck check;
        check.note(pattern, INFILL_VIBRATION_ACCELERATION - 1);
        CHECK_FALSE(check.found());
        CHECK(check.message().empty());
        check.note(pattern, INFILL_VIBRATION_ACCELERATION);
        CHECK(check.found() == expected);
        CHECK(check.message().empty() == !expected);
    }
}

TEST_CASE("Infill vibration: one text names each pattern once, with the highest acceleration", "[InfillVibration]")
{
    InfillVibrationCheck check;
    check.note(ipGyroid, 12000);
    check.note(ipHoneycomb, 15000);
    check.note(ipGyroid, 10000);
    check.note(ipCrossHatch, 20000);
    const std::string text = check.message();
    CHECK(has_text(text, "Honeycomb, Gyroid infill at 15000 mm/s"));
    CHECK(has_text(text, "below 10000 mm/s"));
    CHECK(has_text(text, "Cross Hatch"));
    // Another path order gives the same text: a closed notice is recognised by it.
    InfillVibrationCheck other;
    other.note(ipHoneycomb, 15000);
    other.note(ipGyroid, 12000);
    CHECK(other.message() == text);
    check.reset();
    CHECK_FALSE(check.found());
}

TEST_CASE("Infill vibration: the preference is on by default and hides only this warning", "[InfillVibration]")
{
    const int id = int(PrintStateBase::SlicingInfillVibration);
    AppConfig config;
    CHECK(config.get_bool(INFILL_VIBRATION_WARN_CONFIG_KEY));
    CHECK_FALSE(slicing_warning_switched_off(&config, id));
    config.set_bool(INFILL_VIBRATION_WARN_CONFIG_KEY, false);
    CHECK(slicing_warning_switched_off(&config, id));
    CHECK_FALSE(slicing_warning_switched_off(&config, int(PrintStateBase::SlicingHeadCollision)));
    CHECK_FALSE(slicing_warning_switched_off(&config, int(PrintStateBase::SlicingDefaultNotification)));
    config.set_bool(INFILL_VIBRATION_WARN_CONFIG_KEY, true);
    CHECK_FALSE(slicing_warning_switched_off(&config, id));
    // No config at all (the CLI): the warning is given.
    CHECK_FALSE(slicing_warning_switched_off(nullptr, id));
}

TEST_CASE("Infill vibration: a slice warns once, for the acceleration in force", "[InfillVibration]")
{
    SECTION("Gyroid at the threshold: one notice that names it") {
        const std::vector<std::string> found = notices(vibrating_config());
        REQUIRE(found.size() == 1);
        CHECK(has_text(found.front(), "Gyroid infill at 10000 mm/s"));
    }
    SECTION("the other two patterns") {
        CHECK(notice_count({ { "sparse_infill_pattern", "honeycomb" } }) == 1);
        CHECK(notice_count({ { "sparse_infill_pattern", "3dhoneycomb" } }) == 1);
    }
    SECTION("patterns that are not on the list") {
        CHECK(notice_count({ { "sparse_infill_pattern", "crosshatch" } }) == 0);
        CHECK(notice_count({ { "sparse_infill_pattern", "tpmsd" } }) == 0);
    }
    SECTION("just below the threshold") {
        CHECK(notice_count({ { "sparse_infill_acceleration", "9999" } }) == 0);
        CHECK(notice_count({ { "default_acceleration", "9999" } }) == 0);
    }
    SECTION("a percentage of the default acceleration") {
        CHECK(notice_count({ { "default_acceleration", "20000" }, { "sparse_infill_acceleration", "50%" } }) == 1);
        CHECK(notice_count({ { "default_acceleration", "20000" }, { "sparse_infill_acceleration", "49%" } }) == 0);
    }
    SECTION("0 means the default acceleration") {
        CHECK(notice_count({ { "sparse_infill_acceleration", "0" } }) == 1);
        CHECK(notice_count({ { "sparse_infill_acceleration", "0" }, { "default_acceleration", "5000" } }) == 0);
    }
    SECTION("acceleration control off: the slicer sets none") {
        CHECK(notice_count({ { "default_acceleration", "0" }, { "sparse_infill_acceleration", "12000" } }) == 0);
    }
    SECTION("the machine limit caps it") {
        CHECK(notice_count({ { "machine_max_acceleration_extruding", "9000,9000" } }) == 0);
        DynamicPrintConfig config = vibrating_config();
        config.set_deserialize_strict({ { "sparse_infill_acceleration", "15000" }, { "machine_max_acceleration_extruding", "12000,12000" } });
        const std::vector<std::string> found = notices(config);
        REQUIRE(found.size() == 1);
        CHECK(has_text(found.front(), "at 12000 mm/s"));
        // Klipper: the X and Y limits count too.
        CHECK(notice_count({ { "gcode_flavor", "klipper" }, { "machine_max_acceleration_x", "20000,20000" }, { "machine_max_acceleration_y", "20000,20000" } }) == 1);
        CHECK(notice_count({ { "gcode_flavor", "klipper" }, { "machine_max_acceleration_x", "20000,20000" }, { "machine_max_acceleration_y", "5000,5000" } }) == 0);
    }
}

TEST_CASE("Infill vibration: nothing when the pattern is not printed as sparse infill", "[InfillVibration]")
{
    CHECK(notice_count({ { "sparse_infill_density", "0%" } }) == 0);
    // All solid: 100 % density, or solid layers through the whole part.
    CHECK(notice_count({ { "sparse_infill_density", "100%" } }) == 0);
    CHECK(notice_count({ { "bottom_shell_layers", "1000" } }) == 0);
}

TEST_CASE("Infill vibration: object, modifier and height range overrides count", "[InfillVibration]")
{
    DynamicPrintConfig calm = vibrating_config();
    calm.set_deserialize_strict({ { "sparse_infill_pattern", "crosshatch" } });
    REQUIRE(notices(calm).empty());
    const auto gyroid = [] { return new ConfigOptionEnum<InfillPattern>(ipGyroid); };

    SECTION("the object's own pattern, both ways") {
        CHECK(notices(calm, [&](ModelObject &o) { o.config.set_key_value("sparse_infill_pattern", gyroid()); }).size() == 1);
        CHECK(notices(vibrating_config(), [](ModelObject &o) {
                  o.config.set_key_value("sparse_infill_pattern", new ConfigOptionEnum<InfillPattern>(ipCrossHatch));
              }).empty());
    }
    SECTION("the object's own acceleration") {
        CHECK(notices(vibrating_config(), [](ModelObject &o) {
                  o.config.set_key_value("sparse_infill_acceleration", new ConfigOptionFloatsOrPercents{ FloatOrPercent{ 4000., false } });
              }).empty());
    }
    SECTION("a modifier inside the part, and one beside it") {
        const auto modifier = [&](const Vec3d &corner) {
            return [&, corner](ModelObject &o) {
                ModelVolume *v = o.add_volume(TriangleMesh(its_make_cube(8., 8., 8.)));
                v->set_type(ModelVolumeType::PARAMETER_MODIFIER);
                v->set_offset(corner);
                v->config.set_key_value("sparse_infill_pattern", gyroid());
            };
        };
        CHECK(notices(calm, modifier(Vec3d(6., 6., 6.))).size() == 1);
        CHECK(notices(calm, modifier(Vec3d(60., 6., 6.))).empty());
    }
    SECTION("a height range in the sparse layers, and one that is all solid") {
        const auto range = [&](double from, double to) {
            return [&, from, to](ModelObject &o) {
                DynamicPrintConfig r;
                r.set_key_value("layer_height", new ConfigOptionFloat(0.2));
                r.set_key_value("sparse_infill_pattern", gyroid());
                o.layer_config_ranges[{ from, to }].assign_config(std::move(r));
            };
        };
        CHECK(notices(calm, range(8., 12.)).size() == 1);
        CHECK(notices(calm, range(0., 0.4)).empty());
    }
}

TEST_CASE("Infill vibration: the value of the nozzle that prints the infill", "[InfillVibration]")
{
    // Two nozzles with their own process values: 5000 on the first, 12000 on the second.
    const auto config_for = [](int infill_filament) {
        DynamicPrintConfig config = vibrating_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.option<ConfigOptionFloats>("filament_diameter")->values               = { 1.75, 1.75 };
        config.option<ConfigOptionStrings>("filament_colour")->values                = { "#FF0000", "#00FF00" };
        config.option<ConfigOptionFloats>("nozzle_diameter")->values                 = { 0.4, 0.4 };
        config.option<ConfigOptionInts>("printer_extruder_id", true)->values         = { 1, 2 };
        config.option<ConfigOptionStrings>("printer_extruder_variant", true)->values = { "Direct Drive Standard", "Direct Drive Standard" };
        config.option<ConfigOptionInts>("print_extruder_id", true)->values           = { 1, 2 };
        config.option<ConfigOptionStrings>("print_extruder_variant", true)->values   = { "Direct Drive Standard", "Direct Drive Standard" };
        config.option<ConfigOptionBool>("process_extruder_values", true)->value      = true;
        config.option<ConfigOptionBool>("single_extruder_multi_material", true)->value = false;
        if (auto *flush = config.option<ConfigOptionFloats>("flush_volumes_matrix"))
            if (flush->values.size() < 4)
                flush->values.assign(4, 0.);
        config.set_deserialize_strict({
            { "filament_map_mode", "Manual" },
            { "filament_map", "1,2" },
            { "default_acceleration", "5000,5000" },
            { "sparse_infill_acceleration", "5000,12000" },
            { "sparse_infill_filament", infill_filament },
        });
        return config;
    };
    CHECK(notices(config_for(1)).empty());
    const std::vector<std::string> found = notices(config_for(2));
    REQUIRE(found.size() == 1);
    CHECK(has_text(found.front(), "at 12000 mm/s"));
}

TEST_CASE("Infill vibration: the value of the nozzle's flow type", "[InfillVibration]")
{
    // One nozzle, process values for Standard (5000) and High Flow (12000).
    const auto config_for = [](FilamentVolumeType flow) {
        DynamicPrintConfig config = vibrating_config();
        config.option<ConfigOptionStrings>("process_flow_support", true)->values       = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
        config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values  = { int(flow) };
        config.set_deserialize_strict({
            { "default_acceleration", "5000,5000" },
            { "sparse_infill_acceleration", "5000,12000" },
        });
        return config;
    };
    CHECK(notices(config_for(fvtStandard)).empty());
    const std::vector<std::string> found = notices(config_for(fvtHighFlow));
    REQUIRE(found.size() == 1);
    CHECK(has_text(found.front(), "at 12000 mm/s"));
}
