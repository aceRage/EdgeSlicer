#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/WipeTower.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Utils.hpp"

#include "test_data.hpp"

#include <boost/filesystem.hpp>

#include <cmath>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// Bambu Studio's purge mode (prime_volume_mode, a process setting in Edge): Saving primes 15 mm3 per change on a Bambu Lab
// tower instead of the filaments' filament_prime_volume, Fast flushes by flush_multiplier_fast (and at the fast flush
// temperature) on a printer with support_fast_purge_mode (A2L 0.4). A project's old project-level value loads into the
// process.

namespace {

PresetBundle &purge_bundle()
{
    static std::unique_ptr<PresetBundle> bundle;
    if (bundle)
        return *bundle;
    const std::string             saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("purgemode_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
    auto              library  = std::make_unique<PresetBundle>();
    library->load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                           ForwardCompatibilitySubstitutionRule::EnableSilent);
    bundle = std::make_unique<PresetBundle>();
    bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                          library.get());
    set_data_dir(saved_data_dir);
    return *bundle;
}

struct Machine
{
    const char *printer;
    const char *process;
    const char *filament;
};

const Machine H2D{ "Bambu Lab H2D 0.4 nozzle", "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D" };
const Machine A2L{ "Bambu Lab A2L 0.4 nozzle", "0.20mm Standard @BBL A2L", "Bambu PLA Basic @BBL A2L 0.4 nozzle" };
const Machine X1C{ "Bambu Lab X1 Carbon 0.4 nozzle", "0.20mm Standard @BBL X1C", "Bambu PLA Basic @BBL X1C" };

DynamicPrintConfig machine_config(const Machine &m, size_t filaments, const char *mode, const char *filament_map = nullptr)
{
    PresetBundle &b = purge_bundle();
    REQUIRE(b.printers.select_preset_by_name(m.printer, true));
    REQUIRE(b.prints.select_preset_by_name(m.process, true));
    REQUIRE(b.filaments.select_preset_by_name(m.filament, true));
    b.filament_presets = { m.filament };
    static const std::vector<std::string> colours{ "#E01919", "#1943E0", "#19E043", "#E0E019" };
    b.set_num_filaments(unsigned(filaments), std::vector<std::string>(colours.begin(), colours.begin() + filaments));
    b.filament_presets = std::vector<std::string>(filaments, m.filament);
    DynamicPrintConfig cfg = b.full_config_secure();
    std::string        matrix;
    for (size_t i = 0; i < filaments; ++i)
        for (size_t j = 0; j < filaments; ++j)
            matrix += std::string(matrix.empty() ? "" : ",") + (i == j ? "0" : "200");
    cfg.set_deserialize_strict({
        { "enable_prime_tower", "1" },
        { "wipe_tower_x", 160. },
        { "wipe_tower_y", 180. },
        { "wipe_tower_rotation_angle", 0 },
        { "gcode_comments", 0 },
        { "wipe_tower_wall_type", "rectangle" },
        { "prime_tower_width", "35" },
        { "flush_into_infill", "0" },
        { "flush_into_objects", "0" },
        { "flush_into_support", "0" },
        { "flush_into_prime_tower", "0" },
        { "flush_volumes_matrix", matrix },
        { "flush_multiplier", "1" },
        { "flush_multiplier_fast", "1.2" },
        { "prime_volume_mode", mode },
    });
    if (filament_map != nullptr && cfg.option("filament_map") != nullptr)
        cfg.set_deserialize_strict({ { "filament_map_mode", "Manual" }, { "filament_map", filament_map } });
    return cfg;
}

// One 20 x 20 x 2 mm cube per filament: every layer changes filament (filaments - 1) times or more.
std::string slice(Print &print, Model &model, const DynamicPrintConfig &cfg, size_t filaments, bool bbl = true)
{
    for (size_t i = 0; i < filaments; ++i) {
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
    print.validate();
    print.set_status_silent();
    return Test::gcode(print);
}

// mm of filament a tower change's purge rows extrude (relative E, between "; CP TOOLCHANGE WIPE" and the wipe tower end tag).
double purge_filament_length(const std::string &gcode)
{
    const std::string  end_tag = ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Wipe_Tower_End);
    std::istringstream ss(gcode);
    bool               in_purge = false;
    double             e        = 0.;
    for (std::string line; std::getline(ss, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.rfind("; CP TOOLCHANGE WIPE", 0) == 0) {
            in_purge = true;
            continue;
        }
        if (line.rfind(end_tag, 0) == 0)
            in_purge = false;
        if (!in_purge || line.size() < 2 || line[0] != 'G' || (line[1] != '1' && line[1] != '2' && line[1] != '3'))
            continue;
        if (const size_t pos = line.find(" E"); pos != std::string::npos)
            e += std::stod(line.substr(pos + 2));
    }
    return e;
}

struct Changes
{
    std::vector<double> laid;   // mm3 each change purges on the tower, first layer left out (its own flow)
    std::vector<double> chute;  // mm3 each change leaves to the chute flush (ToolChangeResult::purge_volume)
};

Changes changes_of(const Print &print)
{
    const PrintConfig &config = print.config();
    Changes            out;
    const auto        &layers = print.wipe_tower_data().tool_changes;
    for (size_t li = 1; li < layers.size(); ++li)
        for (const WipeTower::ToolChangeResult &tcr : layers[li]) {
            if (tcr.initial_tool < 0 || tcr.new_tool < 0 || tcr.initial_tool == tcr.new_tool)
                continue;
            const double d = config.filament_diameter.get_at(size_t(tcr.new_tool));
            out.laid.push_back(purge_filament_length(tcr.gcode) * M_PI / 4. * d * d);
            out.chute.push_back(tcr.purge_volume);
        }
    return out;
}

// Also drops the "; generated by ... at <time>" header line: two slices can straddle a second.
std::string without_config_block(const std::string &gcode)
{
    std::istringstream ss(gcode);
    std::string        out;
    bool               in_config = false;
    for (std::string line; std::getline(ss, line);) {
        if (line.rfind("; CONFIG_BLOCK_START", 0) == 0)
            in_config = true;
        if (!in_config && line.find("prime_volume_mode") == std::string::npos && line.rfind("; generated by ", 0) != 0)
            out += line + "\n";
        if (line.rfind("; CONFIG_BLOCK_END", 0) == 0)
            in_config = false;
    }
    return out;
}

} // namespace

TEST_CASE("Purge mode: Saving primes 15 mm3 per change on a Bambu Lab tower, Default the filament prime volume", "[PurgeMode]")
{
    // Three filaments over the H2D's two nozzles.
    const DynamicPrintConfig standard = machine_config(H2D, 3, "Default", "1,2,1");
    const DynamicPrintConfig saving   = machine_config(H2D, 3, "Saving", "1,2,1");
    REQUIRE(standard.option<ConfigOptionFloats>("filament_prime_volume")->get_at(0) > 40.);

    Print             p_std, p_sav;
    Model             m_std, m_sav;
    slice(p_std, m_std, standard, 3);
    slice(p_sav, m_sav, saving, 3);
    REQUIRE(p_std.has_wipe_tower());
    REQUIRE(p_sav.has_wipe_tower());

    const Changes c_std = changes_of(p_std);
    const Changes c_sav = changes_of(p_sav);
    REQUIRE(c_std.laid.size() >= 4);
    REQUIRE(c_sav.laid.size() == c_std.laid.size());
    const double prime = p_std.config().filament_prime_volume.get_at(0);
    for (size_t i = 0; i < c_std.laid.size(); ++i) {
        INFO("change " << i << ": default " << c_std.laid[i] << " mm3, saving " << c_sav.laid[i] << " mm3");
        // Whole purge rows: never less than the prime, at most a few rows more.
        CHECK(c_std.laid[i] >= prime - 1.);
        CHECK(c_sav.laid[i] >= 15. - 1.);
        CHECK(c_sav.laid[i] < 15. + 0.5 * (prime - 15.));
    }

    // The estimate the plate preview, arrange and the tower placement use shrinks with the sliced tower, and covers it.
    const double             height = 2.;
    const WipeTowerFootprint e_std  = estimate_wipe_tower_footprint(p_std.full_print_config(), WipeTowerType::Type1, { 0, 1, 2 }, 0.2, height);
    const WipeTowerFootprint e_sav  = estimate_wipe_tower_footprint(p_sav.full_print_config(), WipeTowerType::Type1, { 0, 1, 2 }, 0.2, height);
    const double             d_std  = p_std.wipe_tower_data().depth;
    const double             d_sav  = p_sav.wipe_tower_data().depth;
    INFO("sliced depth " << d_std << " -> " << d_sav << ", estimate " << e_std.depth << " -> " << e_sav.depth);
    CHECK(d_sav < d_std - 1.);
    CHECK(e_sav.depth < e_std.depth - 1.);
    CHECK(e_std.depth >= 0.9 * d_std);
    // The estimate runs a little shallower than the sliced tower in both modes (by the same amount, so not the mode's
    // doing); it shrinks by what the sliced tower does.
    CHECK_THAT(e_std.depth - e_sav.depth, WithinAbs(d_std - d_sav, 1.5));
}

TEST_CASE("Purge mode: printers outside Bambu Lab ignore it", "[PurgeMode]")
{
    // The H2D config with another printer model: the Bambu Lab prime rule (and so Saving) is off for it.
    DynamicPrintConfig standard = machine_config(H2D, 3, "Default", "1,2,1");
    standard.set_deserialize_strict({ { "printer_model", "Voron 2.4" } });
    DynamicPrintConfig saving = standard;
    saving.set_deserialize_strict({ { "prime_volume_mode", "Saving" } });
    const WipeTowerFootprint a = estimate_wipe_tower_footprint(standard, WipeTowerType::Type1, { 0, 1, 2 }, 0.2, 2.);
    const WipeTowerFootprint b = estimate_wipe_tower_footprint(saving, WipeTowerType::Type1, { 0, 1, 2 }, 0.2, 2.);
    CHECK_THAT(b.depth, WithinAbs(a.depth, 1e-9));
    CHECK_THAT(b.width, WithinAbs(a.width, 1e-9));

    // A plain multi-extruder printer slices the same G-code in every mode.
    auto generic = [](const char *mode) {
        DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
        config.set_num_extruders(2);
        config.set_num_filaments(2);
        config.set_deserialize_strict({ { "enable_prime_tower", "1" }, { "prime_volume", "45" }, { "prime_tower_width", "35" },
                                        { "wipe_tower_x", 20. }, { "wipe_tower_y", 20. }, { "gcode_comments", 0 },
                                        { "prime_volume_mode", mode } });
        return config;
    };
    std::string gcode[3];
    const char *modes[3] = { "Default", "Saving", "Fast" };
    for (int i = 0; i < 3; ++i) {
        Print print;
        Model model;
        gcode[i] = without_config_block(slice(print, model, generic(modes[i]), 2, false));
    }
    CHECK(gcode[1] == gcode[0]);
    CHECK(gcode[2] == gcode[0]);
}

TEST_CASE("Purge mode: Fast flushes by flush_multiplier_fast only where the printer supports it", "[PurgeMode]")
{
    {
        PrintConfig config;
        config.apply(machine_config(A2L, 2, "Fast"), true);
        REQUIRE(config.support_fast_purge_mode.value);
        CHECK(effective_prime_volume_mode(config) == PrimeVolumeMode::pvmFast);
        CHECK_THAT(effective_flush_multiplier(config), WithinAbs(1.2, 1e-9));
        config.prime_volume_mode.value = PrimeVolumeMode::pvmDefault;
        CHECK_THAT(effective_flush_multiplier(config), WithinAbs(1., 1e-9));
    }
    {
        // The X1C cannot purge fast: Fast slices as Standard.
        PrintConfig config;
        config.apply(machine_config(X1C, 2, "Fast"), true);
        CHECK_FALSE(config.support_fast_purge_mode.value);
        CHECK(effective_prime_volume_mode(config) == PrimeVolumeMode::pvmDefault);
        CHECK_THAT(effective_flush_multiplier(config), WithinAbs(1., 1e-9));
    }

    // The A2L's chute flush of every change: (matrix x multiplier) less what the change's grab extrudes.
    Print             p_std, p_fast;
    Model             m_std, m_fast;
    const std::string g_std  = slice(p_std, m_std, machine_config(A2L, 2, "Default"), 2);
    const std::string g_fast = slice(p_fast, m_fast, machine_config(A2L, 2, "Fast"), 2);
    const Changes     c_std  = changes_of(p_std);
    const Changes     c_fast = changes_of(p_fast);
    REQUIRE(c_std.chute.size() >= 4);
    REQUIRE(c_fast.chute.size() == c_std.chute.size());
    const double grab = p_std.config().grab_length.get_at(0) * 2.4;
    for (size_t i = 0; i < c_std.chute.size(); ++i) {
        INFO("change " << i << ": default " << c_std.chute[i] << ", fast " << c_fast.chute[i]);
        CHECK_THAT(c_std.chute[i], WithinAbs(std::max(0., 200. - grab), 0.01));
        CHECK_THAT(c_fast.chute[i], WithinAbs(std::max(0., 240. - grab), 0.01));
    }
    // And at the fast flush temperature (filament_flush_temp_fast), not filament_flush_temp.
    CHECK(without_config_block(g_fast) != without_config_block(g_std));
}

TEST_CASE("Purge mode: a project's prime_volume_mode opens in the process", "[PurgeMode][Preset]")
{
    // Bambu Studio and older EdgeSlicer projects keep the mode with the project settings, so the process's list of changed
    // settings (different_settings_to_system) does not name it.
    DynamicPrintConfig cfg = machine_config(H2D, 2, "Saving", "1,2");
    cfg.option<ConfigOptionStrings>("different_settings_to_system", true)->values = { "", "", "", "" };

    Model model;
    for (int i = 0; i < 2; ++i) {
        ModelObject *object = model.add_object();
        object->name        = "cube" + std::to_string(i);
        object->add_volume(Test::mesh(Test::TestMesh::cube_20x20x20));
        object->volumes.front()->name = object->name;
        object->config.set("extruder", i + 1);
        object->add_instance();
        object->instances.front()->set_offset(Vec3d(100. + 30. * i, 100., 0.));
        object->ensure_on_bed();
    }
    const boost::filesystem::path path = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("purgemode_%%%%-%%%%.3mf");
    {
        PlateData *plate   = new PlateData();
        plate->plate_index = 0;
        for (int i = 0; i < 2; ++i)
            plate->objects_and_instances.emplace_back(i, 0);
        StoreParams       sp;
        const std::string path_str = path.string();
        sp.path            = path_str.c_str();
        sp.model           = &model;
        sp.config          = &cfg;
        sp.plate_data_list = { plate };
        sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
        REQUIRE(store_bbs_3mf(sp));
        release_PlateData_list(sp.plate_data_list);
    }

    DynamicPrintConfig        loaded;
    ConfigSubstitutionContext substitutions(ForwardCompatibilitySubstitutionRule::EnableSilent);
    En3mfType                 type = En3mfType::From_BBS;
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    Semver                    version;
    Model reloaded = Model::read_from_archive(path.string(), &loaded, &substitutions, type,
                                              LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::Silence, &plates,
                                              &project_presets, &version);
    release_PlateData_list(plates);
    boost::filesystem::remove(path);
    REQUIRE(loaded.option("prime_volume_mode") != nullptr);
    REQUIRE(loaded.option("prime_volume_mode")->serialize() == "Saving");

    PresetBundle &bundle = purge_bundle();
    REQUIRE(bundle.prints.select_preset_by_name(H2D.process, true));
    REQUIRE(bundle.prints.get_edited_preset().config.option("prime_volume_mode")->serialize() == "Default");
    const std::string saved_data_dir = data_dir();
    const boost::filesystem::path scratch = boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("purgemode_load_%%%%-%%%%");
    boost::filesystem::create_directories(scratch);
    set_data_dir(scratch.string());
    DynamicPrintConfig config;
    config.apply(FullPrintConfig::defaults());
    config += std::move(loaded);
    bundle.load_config_model(path.string(), std::move(config), version);
    set_data_dir(saved_data_dir);

    CHECK(bundle.prints.get_edited_preset().config.option("prime_volume_mode")->serialize() == "Saving");
    CHECK(bundle.project_config.option("prime_volume_mode") == nullptr);
    CHECK(bundle.full_config_secure().option("prime_volume_mode")->serialize() == "Saving");
    // Selecting the system process again brings Standard back: the mode belongs to the process now.
    REQUIRE(bundle.prints.select_preset_by_name(H2D.process, true));
    CHECK(bundle.prints.get_edited_preset().config.option("prime_volume_mode")->serialize() == "Default");
}
