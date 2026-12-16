#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <memory>
#include <sstream>
#include <string>

using namespace Slic3r;
using Catch::Matchers::Contains;

// Ooze prevention never acts on a Bambu Lab printer (design u1_precool_preheat, PR 3 / D8). The single-nozzle Bambu
// printers (X1, P1, A1, H3C, P3C) have single_extruder_multi_material on and were covered already; H2D, H2D Pro, H2C and
// X2D keep it at 0, so the generator wrote standby / pre-heat lines there and validate() said nothing. Now the generator
// ignores the setting on every Bambu printer and validate() refuses it, with or without the prime tower. Non-Bambu tool
// changers (the U1, whose shipped processes turn it on) are unchanged.

namespace {

const char *const OOZE_ERROR = "Ooze prevention is not supported on this printer";

std::unique_ptr<PresetBundle> load_vendor(const char *vendor)
{
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("oozebbl_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    auto bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, vendor, PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return bundle;
}

PresetBundle &bundle_for(bool bbl)
{
    static std::unique_ptr<PresetBundle> bbl_bundle;
    static std::unique_ptr<PresetBundle> snapmaker_bundle;
    std::unique_ptr<PresetBundle> &b = bbl ? bbl_bundle : snapmaker_bundle;
    if (!b)
        b = load_vendor(bbl ? "BBL" : "Snapmaker");
    return *b;
}

struct Machine
{
    const char *name;
    bool        bbl;
    const char *printer;
    const char *process;
    const char *filament;
};

const Machine H2D{ "H2D", true, "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D" };
const Machine H2C{ "H2C", true, "Bambu Lab H2C 0.4 nozzle", "0.20mm Standard @BBL H2C", "Bambu PLA Basic @BBL H2C" };
const Machine X1C{ "X1C", true, "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C" };
const Machine U1{ "U1", false, "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker U1 (0.4 nozzle)", "Generic PLA @U1 0.4 nozzle" };

DynamicPrintConfig machine_config(const Machine &m, size_t filaments, bool ooze, bool tower)
{
    PresetBundle &b = bundle_for(m.bbl);
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    static const std::vector<std::string> colours{ "#E01919", "#1943E0" };
    b.filament_presets = { m.filament };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    cfg.set_deserialize_strict({
        { "ooze_prevention", ooze ? "1" : "0" },
        { "enable_prime_tower", tower ? "1" : "0" },
        { "wipe_tower_x", 160. },
        { "wipe_tower_y", 180. },
        { "gcode_comments", 0 },
    });
    // Bambu two-nozzle printers (H2D, H2C): one filament on each nozzle.
    if (filaments == 2 && m.bbl && cfg.option<ConfigOptionFloats>("nozzle_diameter")->values.size() >= 2 &&
        cfg.option("filament_map") != nullptr)
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", "1,2" } });
    return cfg;
}

// One 20 x 20 x 2 mm cube per filament, added to an empty model (a model that has objects is used as it is). Returns
// validate()'s error text (empty when it accepts the plate).
std::string apply_and_validate(Print &print, Model &model, const DynamicPrintConfig &cfg, size_t filaments, bool bbl)
{
    const bool add_objects = model.objects.empty();
    for (size_t i = 0; add_objects && i < filaments; ++i) {
        TriangleMesh cube = Test::mesh(Test::TestMesh::cube_20x20x20);
        cube.scale(Vec3f(1.f, 1.f, 0.1f));
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(cube);
        object->volumes.front()->name = object->name;
        object->config.set("extruder", int(i) + 1);
        object->add_instance();
        object->center_around_origin();
        object->instances.front()->set_offset(Vec3d(110. + 30. * double(i), 140., 0.));
        object->ensure_on_bed();
    }
    print.is_BBL_printer() = bbl;
    print.apply(model, cfg);
    return print.validate().string;
}

// Drops the config block and the "; generated by ... at <time>" header line.
std::string without_config_block(const std::string &gcode)
{
    std::istringstream ss(gcode);
    std::string        out;
    bool               in_config = false;
    for (std::string line; std::getline(ss, line);) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0)
            in_config = true;
        if (!in_config && line.find("ooze_prevention") == std::string::npos && line.rfind("; generated by ", 0) != 0)
            out += line + "\n";
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0)
            in_config = false;
    }
    return out;
}

} // namespace

TEST_CASE("Ooze prevention: validate refuses it on Bambu Lab printers, with and without the prime tower", "[OozePrevention]")
{
    // H2D and H2C keep single_extruder_multi_material at 0 (the gap this closes); the X1C has it on.
    for (const Machine *m : { &H2D, &H2C, &X1C }) {
        for (bool tower : { true, false }) {
            const size_t filaments = 2;
            DYNAMIC_SECTION(m->name << (tower ? ", tower on" : ", tower off"))
            {
                const DynamicPrintConfig on = machine_config(*m, filaments, true, tower);
                if (m != &X1C)
                    CHECK_FALSE(on.opt_bool("single_extruder_multi_material"));
                {
                    Print print;
                    Model model;
                    const std::string err = apply_and_validate(print, model, on, filaments, true);
                    INFO("validate: " << err);
                    REQUIRE_THAT(err, Contains(OOZE_ERROR));
                    CHECK_THAT(err, Contains("Ooze prevention > Enable"));
                }
                // With it off the error is gone.
                {
                    Print print;
                    Model model;
                    const std::string err = apply_and_validate(print, model, machine_config(*m, filaments, false, tower), filaments, true);
                    INFO("validate: " << err);
                    CHECK_THAT(err, !Contains("Ooze prevention"));
                }
            }
        }
    }
}

TEST_CASE("Ooze prevention: the U1 and other non-Bambu tool changers still accept it", "[OozePrevention]")
{
    SECTION("Snapmaker U1, two tools, tower on and off")
    {
        for (bool tower : { true, false }) {
            Print print;
            Model model;
            const DynamicPrintConfig cfg = machine_config(U1, 2, true, tower);
            REQUIRE(cfg.opt_bool("ooze_prevention"));
            REQUIRE_FALSE(cfg.opt_bool("single_extruder_multi_material"));
            const std::string err = apply_and_validate(print, model, cfg, 2, false);
            INFO("tower " << tower << ", validate: " << err);
            CHECK_THAT(err, !Contains("Ooze prevention"));
        }
    }
    SECTION("A plain two-extruder printer")
    {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.set_deserialize_strict({ { "ooze_prevention", "1" }, { "enable_prime_tower", "1" }, { "wipe_tower_x", 20. },
                                        { "wipe_tower_y", 20. }, { "single_extruder_multi_material", "0" } });
        Print print;
        Model model;
        const std::string err = apply_and_validate(print, model, config, 2, false);
        INFO("validate: " << err);
        CHECK_THAT(err, !Contains("Ooze prevention"));
    }
    SECTION("A non-Bambu single-extruder multi-material printer: refused with the tower only, as before")
    {
        // Shipped processes turn it on for SEMM single-nozzle printers (Lulzbot Taz Pro S, FELIX): no tower, no error.
        for (bool tower : { true, false }) {
            DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
            config.set_num_extruders(1);
            config.set_num_filaments(2);
            config.set_deserialize_strict({ { "ooze_prevention", "1" }, { "enable_prime_tower", tower ? "1" : "0" },
                                            { "wipe_tower_x", 20. }, { "wipe_tower_y", 20. },
                                            { "single_extruder_multi_material", "1" } });
            Print print;
            Model model;
            const std::string err = apply_and_validate(print, model, config, 2, false);
            INFO("tower " << tower << ", validate: " << err);
            if (tower)
                CHECK_THAT(err, Contains(OOZE_ERROR));
            else
                CHECK_THAT(err, !Contains("Ooze prevention"));
        }
    }
}

TEST_CASE("Ooze prevention: the generator ignores it on an H2D (an old project that skips validate)", "[OozePrevention]")
{
    // Prime tower off: that is where main wrote ooze prevention's ";cooldown" standby lines on an H2D (with the tower on
    // the slice came out the same either way). One model for both slices: the object label ids in the G-code come from
    // the model objects.
    std::string gcode[2];
    Model       model;
    for (int ooze = 0; ooze < 2; ++ooze) {
        Print print;
        apply_and_validate(print, model, machine_config(H2D, 2, ooze == 1, false), 2, true);
        print.set_status_silent();
        gcode[ooze] = without_config_block(Test::gcode(print));
    }
    REQUIRE_FALSE(gcode[0].empty());
    // Two filaments change on every layer, so ooze prevention would have parked the idle nozzle.
    CHECK_THAT(gcode[1], !Contains(";cooldown"));
    CHECK(gcode[1] == gcode[0]);
}
