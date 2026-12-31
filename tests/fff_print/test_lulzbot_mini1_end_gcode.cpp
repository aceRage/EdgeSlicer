#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <memory>
#include <string>

using namespace Slic3r;
using Catch::Matchers::Contains;

// Port of OrcaSlicer #18555. The Lulzbot Mini 1 end G-code came from CuraLE, which
// assumes absolute extrusion: G92 E5, then G1 ... E0, then G1 E5. Edge defaults to
// relative extrusion, so the "retract" moved 0 mm and the "re-prime" pushed 5 mm
// of filament out of the cooling nozzle. The slicer already retracts by
// retraction_length before machine_end_gcode runs, so the end G-code now only
// moves to the cooling position.

namespace {

const char *const MINI1_PRINTER  = "Lulzbot Mini 1 0.5 nozzle";
const char *const MINI1_PROCESS  = "0.25mm Standard @Lulzbot Mini 1";
const char *const MINI1_FILAMENT = "Generic PLA @Lulzbot Mini 1";

PresetBundle &lulzbot_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch =
        boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("lulzbot_mini1_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library                    = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "Lulzbot", PresetBundle::LoadSystem,
                                          ForwardCompatibilitySubstitutionRule::EnableSilent, library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

DynamicPrintConfig mini1_config()
{
    PresetBundle &b = lulzbot_bundle();
    REQUIRE(b.printers.select_preset_by_name(MINI1_PRINTER, true));
    REQUIRE(b.prints.select_preset_by_name(MINI1_PROCESS, true));
    REQUIRE(b.filaments.select_preset_by_name(MINI1_FILAMENT, true));
    b.filament_presets = { MINI1_FILAMENT };
    return b.full_config_secure();
}

std::string end_gcode_block(const std::string &gcode)
{
    const auto begin = gcode.find(";End G-Code Begin");
    REQUIRE(begin != std::string::npos);
    const auto end = gcode.find(";End G-Code End", begin);
    REQUIRE(end != std::string::npos);
    return gcode.substr(begin, end - begin);
}

} // namespace

TEST_CASE("Lulzbot Mini 1 profile loads with end G-code that does not re-prime", "[LulzbotMini1]")
{
    const DynamicPrintConfig cfg = mini1_config();
    const auto              *end = cfg.option<ConfigOptionString>("machine_end_gcode");
    REQUIRE(end != nullptr);
    CHECK_THAT(end->value, Contains("G1 X5 Y5 Z158 F10000"));
    CHECK_THAT(end->value, !Contains("G92 E5"));
    CHECK_THAT(end->value, !Contains("G1 E5"));
    CHECK_THAT(end->value, !Contains("re-prime extruder"));
    CHECK(cfg.opt_bool("use_relative_e_distances"));
}

TEST_CASE("Lulzbot Mini 1 slice end G-code has no G1 E5 re-prime", "[LulzbotMini1]")
{
    const DynamicPrintConfig cfg = mini1_config();
    REQUIRE(cfg.opt_bool("use_relative_e_distances"));

    Print print;
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(Test::mesh(Test::TestMesh::cube_20x20x20));
    object->volumes.front()->name = object->name;
    object->add_instance();
    object->center_around_origin();
    object->instances.front()->set_offset(Vec3d(77., 77., 0.));
    object->ensure_on_bed();
    print.apply(model, cfg);
    print.set_status_silent();
    const std::string err = print.validate().string;
    INFO("validate: " << err);
    REQUIRE(err.empty());

    const std::string gcode = Test::gcode(print);
    REQUIRE_FALSE(gcode.empty());
    const std::string end = end_gcode_block(gcode);
    CHECK_THAT(end, Contains("G1 X5 Y5 Z158 F10000"));
    CHECK_THAT(end, !Contains("G92 E5"));
    CHECK_THAT(end, !Contains("G1 E5"));
    CHECK_THAT(end, !Contains("re-prime extruder"));
    CHECK_THAT(gcode, !Contains("G1 E5; re-prime extruder"));
}
