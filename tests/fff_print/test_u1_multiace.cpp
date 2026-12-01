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

// U1 multiACE step 1 (docs/wiki/U1-multiACE.md): the bundled "Snapmaker U1 (0.4 nozzle) multiACE" printer preset is the
// U1 0.4 with a tool list of 20 (physical_extruder_map: T0-T3 the heads, T4-T19 the slots of up to four filament
// changers). A plate with eight filaments slices on it with tools T4-T7 in the G-code and a prime tower, and leaves the
// head temperatures to the printer. The stock U1 keeps its behaviour, and a plate with more filaments than its flush
// matrix has rows no longer crashes the Type 2 tower.

using namespace Slic3r;

namespace {

const char *const PRINTER_STOCK   = "Snapmaker U1 (0.4 nozzle)";
const char *const PRINTER_MACE    = "Snapmaker U1 (0.4 nozzle) multiACE";
const char *const PROCESS         = "0.20mm Standard @Snapmaker U1 (0.4 nozzle)";
const char *const FILAMENT        = "Generic PLA @U1 0.4 nozzle";

PresetBundle &snapmaker_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    static std::unique_ptr<PresetBundle> library;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("multiace_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    library = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "Snapmaker", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

const std::vector<std::string> COLOURS{ "#E01919", "#1943E0", "#19E043", "#E0D019", "#E019C8", "#19D0E0", "#202020", "#F0F0F0",
                                        "#804000", "#408000", "#004080", "#800040", "#C08040", "#40C080", "#8040C0", "#C0C0C0",
                                        "#600000", "#006000", "#000060", "#606000", "#600060" };

DynamicPrintConfig plate_config(const char *printer, unsigned int filaments)
{
    PresetBundle &b = snapmaker_bundle();
    REQUIRE(b.printers.select_preset_by_name(printer, true));
    REQUIRE(b.prints.select_preset_by_name(PROCESS, true));
    REQUIRE(b.filaments.select_preset_by_name(FILAMENT, true));
    b.filament_presets = { FILAMENT };
    b.set_num_filaments(filaments, std::vector<std::string>(COLOURS.begin(), COLOURS.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, FILAMENT);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", "200" },
        { "wipe_tower_y", "200" },
        { "wipe_tower_rotation_angle", "0" },
        { "print_sequence", "by layer" },
        { "gcode_comments", "1" },
    });
    return cfg;
}

// One 20 x 20 x 1 mm cube per filament, filament i printing all of cube i.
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
        instance->set_offset(Vec3d(40. + 30. * double(i % 5), 40. + 30. * double(i / 5), 0.));
        object->center_around_origin();
        object->ensure_on_bed();
    }
}

size_t count_of(const std::string &text, const std::string &needle)
{
    size_t n = 0;
    for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + needle.size()))
        ++n;
    return n;
}

std::string slice(const DynamicPrintConfig &cfg, unsigned int filaments, std::string *error = nullptr)
{
    Model model;
    add_cubes(model, filaments);
    Print print;
    print.apply(model, cfg);
    const StringObjectException err = print.validate();
    if (error != nullptr) {
        *error = err.string;
        if (!err.string.empty())
            return {};
    } else
        REQUIRE(err.string.empty());
    print.set_status_silent();
    print.process();
    return Test::gcode(print);
}

} // namespace

TEST_CASE("U1 multiACE printer preset", "[U1MultiAce]")
{
    PresetBundle &b = snapmaker_bundle();
    const Preset *mace  = b.printers.find_preset(PRINTER_MACE, false);
    const Preset *stock = b.printers.find_preset(PRINTER_STOCK, false);
    REQUIRE(mace != nullptr);
    REQUIRE(stock != nullptr);

    // Four heads, twenty tools; the stock U1 has no virtual tools.
    CHECK(mace->config.option<ConfigOptionFloats>("nozzle_diameter")->values.size() == 4);
    CHECK(virtual_tool_count(mace->config) == 20);
    CHECK(virtual_tool_count(stock->config) == 0);
    // Its own printer model (its own row in Add/Remove printers), so ordinary U1 users never see it; the stock U1 0.4 stays
    // on "Snapmaker U1".
    CHECK(mace->config.opt_string("printer_model") == "Snapmaker U1 multiACE");
    CHECK(stock->config.opt_string("printer_model") == "Snapmaker U1");
    CHECK(mace->config.opt_string("printer_variant") == "0.4");
    REQUIRE(mace->vendor != nullptr);
    const VendorProfile::PrinterModel *model = nullptr;
    for (const VendorProfile::PrinterModel &m : mace->vendor->models)
        if (m.name == "Snapmaker U1 multiACE" || m.id == "Snapmaker U1 multiACE")
            model = &m;
    REQUIRE(model != nullptr);
    CHECK(model->model_id == "SM_U1_MULTIACE");
    REQUIRE(model->variants.size() == 1);
    CHECK(model->variants.front().name == "0.4");
    // The U1 model keeps its own variants, and no U1 model preset is the multiACE one.
    for (const Preset &printer : b.printers)
        if (printer.is_system && printer.config.opt_string("printer_model") == "Snapmaker U1")
            CHECK(virtual_tool_count(printer.config) == 0);
    // T4-T19 name the heads by multi mode (slot N of every changer feeds head N).
    const std::vector<int> &map = mace->config.option<ConfigOptionInts>("physical_extruder_map")->values;
    for (size_t tool = 0; tool < map.size(); ++tool)
        CHECK(map[tool] == int(tool % 4));
    // Everything else, the G-code templates included, is the U1 0.4's.
    for (const char *key : { "change_filament_gcode", "machine_start_gcode", "machine_end_gcode", "printable_area", "retraction_length" })
        CHECK(mace->config.opt_serialize(key) == stock->config.opt_serialize(key));

    // The U1 0.4 processes and filaments are offered on it.
    REQUIRE(b.printers.select_preset_by_name(PRINTER_MACE, true));
    b.update_compatible(PresetSelectCompatibleType::Never);
    const Preset *process  = b.prints.find_preset(PROCESS, false);
    const Preset *filament = b.filaments.find_preset(FILAMENT, false);
    REQUIRE(process != nullptr);
    REQUIRE(filament != nullptr);
    CHECK(process->is_compatible);
    CHECK(filament->is_compatible);
}

TEST_CASE("U1 multiACE: an eight-filament plate slices with tools T4-T7", "[U1MultiAce]")
{
    const DynamicPrintConfig cfg   = plate_config(PRINTER_MACE, 8);
    const std::string        gcode = slice(cfg, 8);
    REQUIRE_FALSE(gcode.empty());
    for (int tool = 0; tool < 8; ++tool) {
        INFO("tool T" << tool);
        CHECK(count_of(gcode, "\nT" + std::to_string(tool) + "\n") > 0);
    }
    CHECK(count_of(gcode, "\nT8\n") == 0);
    // The prime tower prints.
    CHECK(count_of(gcode, "WIPE_TOWER_START") > 0);
    // The printer owns the head temperatures: no preheat, standby or last-use lines for tools that share a head.
    CHECK(count_of(gcode, "preheat T") == 0);
    CHECK(count_of(gcode, ";cooldown") == 0);
    // The change G-code heats each incoming tool itself (M109 S.. T<n>).
    CHECK(count_of(gcode, " T5\n") > 0);
}

TEST_CASE("U1 multiACE: a 4 x 4 flush matrix with eight filaments", "[U1MultiAce]")
{
    // The CLI keeps the 4 x 4 default when it has no colours; the Type 2 tower read past its filament table (crash).
    for (const char *printer : { PRINTER_MACE, PRINTER_STOCK }) {
        DYNAMIC_SECTION(printer)
        {
            DynamicPrintConfig cfg = plate_config(printer, 8);
            cfg.option<ConfigOptionFloats>("flush_volumes_matrix")->values = std::vector<double>{ 0, 200, 200, 200, 200, 0, 200, 200,
                                                                                                  200, 200, 0, 200, 200, 200, 200, 0 };
            std::string gcode;
            REQUIRE_NOTHROW(gcode = slice(cfg, 8));
            CHECK(count_of(gcode, "\nT7\n") > 0);
            CHECK(count_of(gcode, "WIPE_TOWER_START") > 0);
        }
    }
}

TEST_CASE("U1 multiACE: the stock U1 keeps its tool change temperatures", "[U1MultiAce]")
{
    // Same eight-filament plate on the stock preset: T4-T7 as before, with its ooze prevention lines.
    const std::string gcode = slice(plate_config(PRINTER_STOCK, 8), 8);
    CHECK(count_of(gcode, "\nT7\n") > 0);
    CHECK(count_of(gcode, ";cooldown") > 0);
}

TEST_CASE("U1 multiACE: guards", "[U1MultiAce]")
{
    SECTION("more filaments than tools")
    {
        std::string error;
        slice(plate_config(PRINTER_MACE, 21), 21, &error);
        CHECK(error.find("20 tools") != std::string::npos);
    }
    SECTION("twenty filaments are fine")
    {
        // No tower: twenty tool changes a layer make one deeper than this plate has room for.
        DynamicPrintConfig cfg = plate_config(PRINTER_MACE, 20);
        cfg.set_deserialize_strict({ { "enable_prime_tower", "0" } });
        Model model;
        add_cubes(model, 20);
        Print print;
        print.apply(model, cfg);
        const std::string error = print.validate().string;
        INFO(error);
        CHECK(error.empty());
    }
    SECTION("mixed nozzle sizes")
    {
        DynamicPrintConfig cfg = plate_config(PRINTER_MACE, 8);
        cfg.set_deserialize_strict({ { "nozzle_diameter", "0.4,0.4,0.6,0.6" } });
        std::string error;
        slice(cfg, 8, &error);
        CHECK(error.find("same nozzle size") != std::string::npos);
    }
}
