#include <catch2/catch.hpp>

#include "libslic3r/GCode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <algorithm>
#include <cctype>
#include <cstdlib>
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

// A 20 x 20 x 1 mm plate printed with the 1-based filament `filament`.
void add_cube(Model &model, unsigned int filament)
{
    TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
    cube.scale(Vec3f(1.f, 1.f, 0.05f));
    ModelObject *object = model.add_object();
    object->name        = "cube" + std::to_string(filament);
    object->add_volume(cube);
    object->config.set("extruder", int(filament));
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(40. + 30. * double(filament - 1), 40., 0.));
    object->center_around_origin();
    object->ensure_on_bed();
}

// `chamber_warnings` gets the number of "cannot control its chamber temperature" warnings.
std::string slice_model(const DynamicPrintConfig &cfg, Model &model, size_t *chamber_warnings = nullptr)
{
    Print print;
    print.is_BBL_printer() = false;
    print.apply(model, cfg);
    const StringObjectException err = print.validate();
    REQUIRE(err.string.empty());
    print.set_status_silent();
    print.process();
    const std::string gcode = Test::gcode(print);
    if (chamber_warnings != nullptr) {
        *chamber_warnings = 0;
        for (const PrintStateBase::Warning &w : print.step_state_with_warnings(psGCodeExport).warnings)
            if (w.message_id == int(PrintStateBase::SlicingChamberNoControl))
                ++*chamber_warnings;
    }
    return gcode;
}

// One cube per filament.
std::string slice_plate(const DynamicPrintConfig &cfg, unsigned int filaments, size_t *chamber_warnings = nullptr)
{
    Model model;
    for (unsigned int i = 1; i <= filaments; ++i)
        add_cube(model, i);
    return slice_model(cfg, model, chamber_warnings);
}

std::vector<std::string> lines_of(const std::string &gcode)
{
    std::vector<std::string> out;
    for (size_t pos = 0; pos < gcode.size();) {
        size_t eol = gcode.find('\n', pos);
        if (eol == std::string::npos)
            eol = gcode.size();
        std::string line = gcode.substr(pos, eol - pos);
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        out.emplace_back(std::move(line));
        pos = eol + 1;
    }
    return out;
}

bool starts_with(const std::string &line, const std::string &prefix) { return line.compare(0, prefix.size(), prefix) == 0; }

// Indices of the lines that start with `prefix`. The settings block at the end repeats the start G-code in a comment, so a
// plain substring search would find the commands there too.
std::vector<size_t> lines_with_prefix(const std::vector<std::string> &lines, const std::string &prefix)
{
    std::vector<size_t> out;
    for (size_t i = 0; i < lines.size(); ++i)
        if (starts_with(lines[i], prefix))
            out.push_back(i);
    return out;
}

// The tool a "T<n>" line selects, -1 for any other line.
int tool_of(const std::string &line)
{
    if (line.size() < 2 || line[0] != 'T' || !std::isdigit(static_cast<unsigned char>(line[1])))
        return -1;
    return std::atoi(line.c_str() + 1);
}

// A move that extrudes (relative E; a retraction has a negative E, a deretraction no X or Y).
bool is_extrusion(const std::string &line)
{
    if (!starts_with(line, "G1 ") && !starts_with(line, "G2 ") && !starts_with(line, "G3 "))
        return false;
    const size_t e = line.find(" E");
    return e != std::string::npos && e + 2 < line.size() && line[e + 2] != '-' &&
           (line.find(" X") != std::string::npos || line.find(" Y") != std::string::npos);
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

// CrealityPrint writes a no-wait M141 before the start G-code on its own printers and M141 S0 at the end. Edge's own
// automatic command would be a blocking M191, which the M141 line in the K3 start G-code keeps away.
TEST_CASE("Creality K3 heats the chamber without waiting for it", "[CrealityK3]")
{
    DynamicPrintConfig cfg              = plate_config(1);
    size_t             chamber_warnings = 0;

    SECTION("the filament's chamber temperature is set before START_PRINT and switched off at the end")
    {
        REQUIRE(cfg.option<ConfigOptionBools>("activate_chamber_temp_control")->get_at(0));
        const int temperature = cfg.option<ConfigOptionInts>("chamber_temperature")->get_at(0);
        REQUIRE(temperature > 0);

        const std::vector<std::string> lines   = lines_of(slice_plate(cfg, 1, &chamber_warnings));
        const std::vector<size_t>      chamber = lines_with_prefix(lines, "M141 ");
        const std::vector<size_t>      start   = lines_with_prefix(lines, "START_PRINT ");
        const std::vector<size_t>      end     = lines_with_prefix(lines, "END_PRINT");
        REQUIRE(start.size() == 1);
        REQUIRE(end.size() == 1);
        REQUIRE(chamber.size() == 2);
        CHECK(lines[chamber[0]] == "M141 S" + std::to_string(temperature));
        CHECK(chamber[0] < start[0]);
        CHECK(starts_with(lines[chamber[1]], "M141 S0"));
        CHECK(chamber[1] > end[0]);
        CHECK(lines_with_prefix(lines, "M191").empty());
        CHECK(chamber_warnings == 0);
    }

    SECTION("a filament with chamber temperature 0 writes no chamber command")
    {
        cfg.set_deserialize_strict({ { "chamber_temperature", "0" } });
        const std::vector<std::string> lines = lines_of(slice_plate(cfg, 1, &chamber_warnings));
        REQUIRE(lines_with_prefix(lines, "START_PRINT ").size() == 1);
        CHECK(lines_with_prefix(lines, "M141").empty());
        CHECK(lines_with_prefix(lines, "M191").empty());
        CHECK(chamber_warnings == 0);
    }

    SECTION("a filament with chamber temperature control off writes no chamber command")
    {
        cfg.set_deserialize_strict({ { "activate_chamber_temp_control", "0" } });
        REQUIRE(cfg.option<ConfigOptionInts>("chamber_temperature")->get_at(0) > 0);
        const std::vector<std::string> lines = lines_of(slice_plate(cfg, 1, &chamber_warnings));
        REQUIRE(lines_with_prefix(lines, "START_PRINT ").size() == 1);
        CHECK(lines_with_prefix(lines, "M141").empty());
        CHECK(lines_with_prefix(lines, "M191").empty());
        CHECK(chamber_warnings == 0);
    }
}

TEST_CASE("Creality K3 preheats the next nozzle below the print temperature and does not wait after a tool change", "[CrealityK3]")
{
    const DynamicPrintConfig cfg = plate_config(4);
    CHECK_FALSE(cfg.opt_bool("tool_change_temprature_wait"));
    REQUIRE(cfg.option<ConfigOptionInt>("delta_temperature") != nullptr);
    CHECK(cfg.option<ConfigOptionInt>("delta_temperature")->value == -20);

    const std::vector<std::string> lines = lines_of(slice_plate(cfg, 4));
    const std::vector<size_t>      start = lines_with_prefix(lines, "START_PRINT ");
    REQUIRE(start.size() == 1);

    // No blocking heat-up between a tool change and the next extrusion.
    size_t changes = 0;
    for (size_t i = start[0]; i < lines.size(); ++i) {
        if (tool_of(lines[i]) < 0)
            continue;
        ++changes;
        for (size_t j = i + 1; j < lines.size() && !is_extrusion(lines[j]); ++j) {
            INFO("line " << j << " after " << lines[i] << ": " << lines[j]);
            CHECK_FALSE(starts_with(lines[j], "M109"));
        }
    }
    CHECK(changes > 4);

    // "M104 S<temperature> T<n> ; preheat T<n> time: ...". The filament prints every layer at one temperature.
    const int print_temperature = cfg.option<ConfigOptionInts>("nozzle_temperature")->get_at(0);
    REQUIRE(cfg.option<ConfigOptionInts>("nozzle_temperature_initial_layer")->get_at(0) == print_temperature);
    const std::string preheat_command = "M104 S" + std::to_string(print_temperature - 20) + " T";
    size_t            preheats        = 0;
    for (const std::string &line : lines)
        if (line.find("; preheat T") != std::string::npos) {
            ++preheats;
            INFO(line);
            CHECK(starts_with(line, preheat_command));
        }
    CHECK(preheats > 0);
}

TEST_CASE("Creality K3 process presets set what CrealityPrint takes from its own defaults", "[CrealityK3]")
{
    PresetBundle &b = creality_bundle();
    // The default process of the 0.6 nozzle sets neither gap fill nor the fully overhanging wall speed itself; the default
    // process of the 0.4 nozzle sets both.
    struct Expected
    {
        const char *process;
        double      overhang_totally_speed;
    };
    for (const Expected &expected : { Expected{ "0.30mm Standard @Creality K3 0.6 nozzle", 10. }, Expected{ PROCESS, 25. } }) {
        INFO(expected.process);
        const Preset *preset = b.prints.find_preset(expected.process, false);
        REQUIRE(preset != nullptr);
        CHECK(preset->config.opt_serialize("wipe_tower_wall_type") == "rib");
        CHECK(preset->config.opt_serialize("sparse_infill_pattern") == "crosshatch");
        CHECK(preset->config.opt_serialize("gap_fill_target") == "everywhere");
        const auto *speed = preset->config.option<ConfigOptionFloatsOrPercents>("overhang_totally_speed");
        REQUIRE(speed != nullptr);
        REQUIRE_FALSE(speed->values.empty());
        CHECK(speed->values.front().value == Approx(expected.overhang_totally_speed));
        CHECK_FALSE(speed->values.front().percent);
    }
}

TEST_CASE("Creality K3 primes the tool of a plate that uses only the third filament", "[CrealityK3]")
{
    DynamicPrintConfig cfg = plate_config(4);
    cfg.set_deserialize_strict({ { "enable_prime_tower", "0" } });
    Model model;
    add_cube(model, 3);
    const std::vector<std::string> lines = lines_of(slice_model(cfg, model));

    const std::vector<size_t> start = lines_with_prefix(lines, "START_PRINT ");
    const std::vector<size_t> prime = lines_with_prefix(lines, "G1 X120 Y0 E15 ");
    REQUIRE(start.size() == 1);
    REQUIRE(prime.size() == 1);
    REQUIRE(start[0] < prime[0]);

    std::vector<int> start_tools;
    for (size_t i = start[0]; i < prime[0]; ++i)
        if (const int tool = tool_of(lines[i]); tool >= 0)
            start_tools.push_back(tool);
    REQUIRE(start_tools.size() == 1);
    CHECK(start_tools.front() == 2);
    // No other tool is picked later on.
    CHECK(std::none_of(lines.begin(), lines.end(), [](const std::string &line) { return tool_of(line) >= 0 && tool_of(line) != 2; }));
}

// CrealityPrint refuses to slice these on a K3 (filament_extruder_compatibility 585 forbids all four nozzles, and
// filament_allowed_nozzle_variants leaves 0.4 out for TPU 90A).
TEST_CASE("Creality K3 does not offer the TPU presets CrealityPrint refuses", "[CrealityK3]")
{
    PresetBundle &b = creality_bundle();
    for (const char *name : { "Generic TPU 85A @Creality K3 0.4 nozzle", "Generic TPU 85A @Creality K3 0.6 nozzle",
                              "Generic TPU 85A @Creality K3 0.8 nozzle", "Generic TPU 90A @Creality K3 0.4 nozzle" }) {
        INFO(name);
        CHECK(b.filaments.find_preset(name, false) == nullptr);
    }
    for (const char *name : { "Generic TPU 90A @Creality K3 0.6 nozzle", "Generic TPU 90A @Creality K3 0.8 nozzle",
                              "Generic TPU 95A @Creality K3 0.4 nozzle" }) {
        INFO(name);
        CHECK(b.filaments.find_preset(name, false) != nullptr);
    }

    // Every default material of the printer exists.
    const auto vit = b.vendors.find("Creality");
    REQUIRE(vit != b.vendors.end());
    const auto model = std::find_if(vit->second.models.begin(), vit->second.models.end(),
                                    [](const VendorProfile::PrinterModel &m) { return m.name == "Creality K3"; });
    REQUIRE(model != vit->second.models.end());
    REQUIRE_FALSE(model->default_materials.empty());
    for (const std::string &material : model->default_materials) {
        INFO(material);
        CHECK(b.filaments.find_preset(material, false) != nullptr);
    }
}
