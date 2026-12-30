#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <memory>
#include <string>
#include <vector>

// Creality K3 system profiles adapted from CrealityPrint v8.0.0. The K3 is a four-nozzle
// KliTek toolchanger (single_extruder_multi_material = false), the same independent-extruder
// path Edge already uses for the Snapmaker U1. These cases load the Creality vendor bundle
// and slice a one-colour plate and a four-colour plate.

using namespace Slic3r;

namespace {

const char *const PRINTER  = "Creality K3 0.4 nozzle";
const char *const PROCESS  = "0.20mm Standard @Creality K3 0.4 nozzle";
const char *const FILAMENT = "Hyper PLA @Creality K3 0.4 nozzle";

PresetBundle &creality_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch =
        boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("k3_slice_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles =
        (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "Creality", PresetBundle::LoadSystem,
                                          ForwardCompatibilitySubstitutionRule::EnableSilent, library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

const std::vector<std::string> COLOURS{ "#E01919", "#1943E0", "#19E043", "#E0D019" };

DynamicPrintConfig plate_config(unsigned int filaments)
{
    PresetBundle &b = creality_bundle();
    REQUIRE(b.printers.select_preset_by_name(PRINTER, true));
    REQUIRE(b.prints.select_preset_by_name(PROCESS, true));
    REQUIRE(b.filaments.select_preset_by_name(FILAMENT, true));
    b.filament_presets = { FILAMENT };
    b.set_num_filaments(filaments, std::vector<std::string>(COLOURS.begin(), COLOURS.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, FILAMENT);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", filaments > 1 ? "1" : "0" },
        { "wipe_tower_x", "180" },
        { "wipe_tower_y", "180" },
        { "print_sequence", "by layer" },
    });
    return cfg;
}

void add_cubes(Model &model, unsigned int filaments)
{
    for (unsigned int i = 0; i < filaments; ++i) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.05f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i + 1);
        object->add_volume(cube);
        object->config.set("extruder", int(i + 1));
        ModelInstance *instance = object->add_instance();
        instance->set_offset(Vec3d(40. + 30. * double(i), 40., 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
}

std::string slice_plate(const DynamicPrintConfig &cfg, unsigned int filaments)
{
    Model model;
    add_cubes(model, filaments);
    Print print;
    print.apply(model, cfg);
    const StringObjectException err = print.validate();
    REQUIRE(err.string.empty());
    print.set_status_silent();
    print.process();
    return Test::gcode(print);
}

size_t count_of(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

} // namespace

TEST_CASE("Creality K3 vendor bundle loads the four nozzle variants", "[CrealityK3]")
{
    PresetBundle &b = creality_bundle();
    const auto    vit = b.vendors.find("Creality");
    REQUIRE(vit != b.vendors.end());

    const VendorProfile::PrinterModel *model = nullptr;
    for (const VendorProfile::PrinterModel &m : vit->second.models)
        if (m.name == "Creality K3")
            model = &m;
    REQUIRE(model != nullptr);
    CHECK(model->model_id == "Creality_K3");
    REQUIRE(model->variants.size() == 4);

    for (const char *variant : { "0.2", "0.4", "0.6", "0.8" }) {
        const std::string printer = std::string("Creality K3 ") + variant + " nozzle";
        const Preset     *preset  = b.printers.find_preset(printer, false);
        REQUIRE(preset != nullptr);
        const auto *nozzles = preset->config.option<ConfigOptionFloats>("nozzle_diameter");
        REQUIRE(nozzles != nullptr);
        REQUIRE(nozzles->values.size() == 4);
        CHECK(nozzles->values[0] == nozzles->values[3]);
        CHECK_FALSE(preset->config.opt_bool("single_extruder_multi_material"));
        CHECK(preset->config.opt_serialize("host_type") == "crealityprint");
        CHECK(preset->config.opt_serialize("gcode_flavor") == "klipper");
    }

    const Preset *printer = b.printers.find_preset(PRINTER, false);
    REQUIRE(printer != nullptr);
    const std::string start = printer->config.opt_string("machine_start_gcode");
    CHECK(start.find("startup_prime_filament") == std::string::npos);
    CHECK(start.find("initial_no_support_extruder") != std::string::npos);
    CHECK(start.find("START_PRINT EXTRUDER_TEMP=") != std::string::npos);
}

TEST_CASE("Creality K3 0.4 slices a one colour plate", "[CrealityK3]")
{
    const DynamicPrintConfig cfg   = plate_config(1);
    const std::string        gcode = slice_plate(cfg, 1);
    REQUIRE_FALSE(gcode.empty());
    CHECK(gcode.find("START_PRINT EXTRUDER_TEMP=") != std::string::npos);
    CHECK(gcode.find("startup_prime_filament") == std::string::npos);
    CHECK(gcode.find("END_PRINT") != std::string::npos);
}

TEST_CASE("Creality K3 0.4 slices a four colour plate", "[CrealityK3]")
{
    const DynamicPrintConfig cfg   = plate_config(4);
    const std::string        gcode = slice_plate(cfg, 4);
    REQUIRE_FALSE(gcode.empty());
    CHECK(gcode.find("START_PRINT EXTRUDER_TEMP=") != std::string::npos);
    for (int tool = 0; tool < 4; ++tool) {
        INFO("tool T" << tool);
        CHECK(count_of(gcode, "\nT" + std::to_string(tool) + "\n") > 0);
    }
    CHECK(gcode.find("END_PRINT") != std::string::npos);
}
