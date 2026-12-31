// EDGE: the max flowrate test prints the flow it names. Real presets (X1C, H3C, U1), three layer heights, both flow types:
// the flow of the wall in the G-code at a height is the one the dialog planned and "Save result" reads back.
#include <catch2/catch.hpp>

#include "libslic3r/MaxFlowTest.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/calib.hpp"

#include "filament_speed_helpers.hpp"
#include "test_data.hpp"

#include <string>

using namespace Slic3r;
using namespace Slic3r::Test;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

struct Setup
{
    const char *vendor, *printer, *process, *filament;
};

// Both flow types in the filament, with values of their own.
DynamicPrintConfig with_high_flow(DynamicPrintConfig filament)
{
    const double ratio = filament.option<ConfigOptionFloats>("filament_flow_ratio")->get_at(0);
    filament.option<ConfigOptionStrings>("filament_flow_support", true)->values   = { FLOW_MODE_STANDARD, FLOW_MODE_HIGH_FLOW };
    filament.option<ConfigOptionFloats>("filament_flow_ratio")->values            = { ratio, ratio * 0.95 };
    filament.option<ConfigOptionFloats>("filament_max_volumetric_speed")->values  = { 12., 24. };
    // Limits the test has to lift.
    filament.option<ConfigOptionFloats>("filament_max_print_speed", true)->values                  = { 30., 30. };
    filament.option<ConfigOptionStrings>("filament_adaptive_flow_table", true)->values             = { "0.2=3", "0.2=3" };
    filament.option<ConfigOptionBoolsNullable>("filament_adaptive_volumetric_speed", true)->values = { 1, 1 };
    return filament;
}

void check_test(const Setup &setup, double layer_height, bool high_flow)
{
    CAPTURE(setup.printer, layer_height, high_flow);
    PresetBundle &bundle = vendor_bundle(setup.vendor);
    REQUIRE(bundle.printers.select_preset_by_name(setup.printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(setup.process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(setup.filament, true));
    bundle.filament_presets = { setup.filament };

    DynamicPrintConfig printer  = bundle.printers.get_edited_preset().config;
    DynamicPrintConfig process  = bundle.prints.get_edited_preset().config;
    DynamicPrintConfig filament = with_high_flow(bundle.filaments.get_edited_preset().config);
    const auto         type     = high_flow ? fvtHighFlow : fvtStandard;
    const MaxFlowTest  test     = plan_max_flow_test(printer, process, filament, type, 4., 60., 2., layer_height);
    REQUIRE(test.valid());
    DynamicPrintConfig object;
    apply_max_flow_test_config(test, process, filament, printer, object, type);

    DynamicPrintConfig config = bundle.full_config_secure();
    config.apply(printer, true);
    config.apply(process, true);
    config.apply(filament, true);
    config.option<ConfigOptionInts>("filament_flow_step_size", true)->values      = { 2 };
    config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true)->values = { int(type) };
    // The filament's type is that of the nozzle it prints on; an H3C slices the type of its nozzle.
    for (int &nozzle : config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values)
        nozzle = int(type);
    config.set_deserialize_strict({ { "machine_start_gcode", "" }, { "enable_prime_tower", "0" }, { "enable_arc_fitting", "0" } });

    Print        print;
    Model        model;
    ModelObject *model_object = model.add_object();
    model_object->name        = "wall.stl";
    model_object->add_volume(TriangleMesh(make_cube(150., 60., test.height)));
    model_object->add_instance()->set_offset(Vec3d(120., 120., 0.));
    model_object->ensure_on_bed();
    model_object->config.apply(object);
    print.is_BBL_printer() = false;
    print.apply(model, config);
    print.set_status_silent();
    Calib_Params params;
    params.mode  = CalibMode::Calib_Vol_speed_Tower;
    params.start = test.start / test.mm3_per_mm;
    params.end   = test.end / test.mm3_per_mm;
    params.step  = test.step / test.mm3_per_mm;
    print.set_calib_params(params);

    size_t       measured = 0;
    double       top      = 0.;
    const double per_layer = test.step * test.layer_height;
    for_each_printed_move(Test::gcode(print), config, [&](const PrintedMove &move) {
        // Above the first layers, whose speed is the process's.
        if (move.role != "Outer wall" || move.length < 20. || move.z < 2.)
            return;
        // The last layer of a spiral fades out.
        if (move.z > test.height - test.layer_height)
            return;
        ++measured;
        CAPTURE(move.z, move.flow, move.speed);
        CHECK_THAT(move.flow, WithinAbs(test.flow_at(move.z), per_layer + 0.02 * move.flow));
        // What "Save result" makes of this height.
        CHECK_THAT(max_flow_result(test, move.z, false, 0.).failed_flow, WithinAbs(move.flow, per_layer + 0.02 * move.flow));
        top = std::max(top, move.flow);
    });
    CHECK(measured > 20);
    CHECK_THAT(top, WithinRel(test.top_flow(), 0.03));
    CHECK(top <= test.reachable * 1.02);
}

} // namespace

TEST_CASE("The max flowrate test prints the flow it names", "[MaxFlowTest][Calib][GCode]")
{
    const Setup setups[] = {
        { "BBL", "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Generic PLA" },
        { "BBL", "Bambu Lab H3C 0.4 nozzle", "0.20mm Standard @BBL H3C", "Bambu PLA Basic @BBL H3C" },
        { "Snapmaker", "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle" },
    };
    for (const Setup &setup : setups)
        for (const double layer_height : { 0.08, 0.2, 0. })
            for (const bool high_flow : { false, true })
                check_test(setup, layer_height, high_flow);
}
