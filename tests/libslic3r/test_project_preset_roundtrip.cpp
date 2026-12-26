// Project presets ("Save to project" in the save-preset dialog, listed under "Project-inside
// presets") live only inside the project 3MF: Metadata/process_settings_N.config,
// filament_settings_N.config and machine_settings_N.config. These tests run the whole cycle the
// GUI runs - save presets to the project, store the 3MF, start a fresh bundle (a new session),
// read the 3MF back the way Plater::load_files does, and save and re-open again - against the
// real BBL profiles in resources/profiles.
#include <catch2/catch.hpp>

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectConfigFill.hpp"
#include "libslic3r/ProjectSwapGuard.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"
#include "libslic3r/miniz_extension.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <memory>

using namespace Slic3r;

namespace {

const std::string X1C        = "Bambu Lab X1 Carbon 0.4 nozzle";
const std::string P1S        = "Bambu Lab P1S 0.4 nozzle";
const std::string H2D        = "Bambu Lab H2D 0.4 nozzle";
const std::string X1C_PROC   = "0.20mm Standard @BBL X1C";
const std::string X1C_PLA    = "Bambu PLA Basic @BBL X1C";
const std::string PROJ_PROC  = "Project process";
const std::string PROJ_PLA   = "Project PLA";

std::string scratch_dir()
{
    static std::string dir;
    if (dir.empty()) {
        const boost::filesystem::path p = boost::filesystem::temp_directory_path() /
            boost::filesystem::unique_path("snorca_projpresets_%%%%-%%%%");
        boost::filesystem::create_directories(p / "datadir");
        Slic3r::set_temporary_dir(p.string());
        dir = p.string();
    }
    return dir;
}

// A fresh bundle with the BBL system presets: what a new session (or another PC) starts with.
// Loading the BBL profiles is most of what a case here costs, so they are loaded once per run into a bundle
// no case ever sees, and every call returns its own copy of it (the copy re-points the presets' vendor
// pointers to its own vendor map, as the GUI's copies do). A case can change its copy as it likes: the next
// call starts from the untouched bundle again.
std::unique_ptr<PresetBundle> bbl_bundle()
{
    static const std::unique_ptr<const PresetBundle> pristine = [] {
        const std::string saved_data_dir = data_dir();
        set_data_dir((boost::filesystem::path(scratch_dir()) / "datadir").string());
        const std::string profiles = (boost::filesystem::path(TEST_DATA_DIR) / ".." / ".." / "resources" / "profiles").string();
        static PresetBundle library; // kept alive, as before: the BBL presets may point into it
        library.load_vendor_configs_from_json(profiles, PresetBundle::ORCA_FILAMENT_LIBRARY, PresetBundle::LoadSystem,
                                              ForwardCompatibilitySubstitutionRule::EnableSilent);
        auto bundle = std::make_unique<PresetBundle>();
        bundle->load_vendor_configs_from_json(profiles, "BBL", PresetBundle::LoadSystem, ForwardCompatibilitySubstitutionRule::EnableSilent,
                                              &library);
        set_data_dir(saved_data_dir);
        return std::unique_ptr<const PresetBundle>(std::move(bundle));
    }();
    return std::make_unique<PresetBundle>(*pristine);
}

// Printer + process + two filament slots, the way the sidebar holds them.
void select_machine(PresetBundle &bundle, const std::string &printer, const std::string &process, const std::string &filament)
{
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
    REQUIRE(bundle.prints.select_preset_by_name(process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(filament, true));
    bundle.set_num_filaments(2, std::vector<std::string>{ "#E01919", "#1943E0" });
    bundle.filament_presets = { filament, filament };
    bundle.update_compatible(PresetSelectCompatibleType::Never);
}

// What Tab::save_preset does after "Save to project": the edited preset becomes a project preset.
// `printers` is the Save Preset dialog's "Use for every printer" (ticked: EveryPrinter, not ticked:
// FollowParent; Keep when the dialog is not involved).
void save_to_project(PresetBundle &bundle, PresetCollection &presets, const std::string &name,
                     ProjectPresetPrinters printers = ProjectPresetPrinters::Keep)
{
    const Preset *printer = presets.type() == Preset::TYPE_FILAMENT ? &bundle.printers.get_selected_preset_base() : nullptr;
    presets.save_current_preset(name, false, /* save_to_project */ true, nullptr, printer, printers);
    bundle.update_compatible(PresetSelectCompatibleType::Never);
}

std::string project_path(const std::string &name) { return (boost::filesystem::path(scratch_dir()) / name).string(); }

// Plater::export_3mf: the full config plus every project preset (stored as a difference to its parent).
void store_project(PresetBundle &bundle, const std::string &path)
{
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(20., 20., 20.))->name = "cube";
    object->add_instance()->set_offset({ 100., 100., 0. });
    object->ensure_on_bed();

    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    plate->objects_and_instances.emplace_back(0, 0);

    DynamicPrintConfig cfg = bundle.full_config_secure();
    std::vector<Preset *> presets = bundle.get_current_project_embedded_presets();

    StoreParams sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &cfg;
    sp.plate_data_list = { plate };
    sp.project_presets = presets;
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary;
    const bool ok = store_bbs_3mf(sp);
    for (Preset *p : presets) delete p;
    release_PlateData_list(sp.plate_data_list);
    REQUIRE(ok);
}

// Plater::priv::load_files for a project: embedded presets first, then the project config.
// Returns how many project presets the 3MF carried.
size_t open_project(PresetBundle &bundle, const std::string &path)
{
    Model                     model;
    DynamicPrintConfig        config_loaded;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::EnableSilent };
    PlateDataPtrs             plates;
    std::vector<Preset *>     project_presets;
    bool                      is_bbl_3mf = false;
    Semver                    file_version;
    const LoadStrategy strategy = LoadStrategy::LoadModel | LoadStrategy::LoadConfig | LoadStrategy::AddDefaultInstances | LoadStrategy::Silence;
    REQUIRE(load_bbs_3mf(path.c_str(), &config_loaded, &ctxt, &model, &plates, &project_presets, &is_bbl_3mf, &file_version, nullptr, strategy));
    release_PlateData_list(plates);

    const size_t count = project_presets.size();
    bundle.load_project_embedded_presets(project_presets, ForwardCompatibilitySubstitutionRule::Enable);
    for (Preset *p : project_presets) delete p;

    const t_config_option_keys file_keys = config_loaded.keys();
    DynamicPrintConfig config;
    config.apply(static_cast<const ConfigBase &>(FullPrintConfig::defaults()));
    config += std::move(config_loaded);
    Preset::normalize(config);
    bundle.load_config_model(path, std::move(config), file_version, &file_keys);
    return count;
}

// Switching printers in the sidebar / printer tab.
void switch_printer(PresetBundle &bundle, const std::string &printer)
{
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    bundle.update_compatible(PresetSelectCompatibleType::Always);
}

const Preset *find(PresetCollection &presets, const std::string &name) { return presets.find_preset(name, false); }

// The project presets are in the bundle, marked as such, and the combos would list them.
void check_project_presets_present(PresetBundle &bundle)
{
    const Preset *proc = find(bundle.prints, PROJ_PROC);
    REQUIRE(proc != nullptr);
    CHECK(proc->is_project_embedded);
    CHECK(proc->is_visible);
    CHECK(proc->config.opt_int("wall_loops") == 5);
    CHECK(proc->inherits() == X1C_PROC);

    const Preset *pla = find(bundle.filaments, PROJ_PLA);
    REQUIRE(pla != nullptr);
    CHECK(pla->is_project_embedded);
    CHECK(pla->is_visible);
    CHECK(pla->config.opt_int("nozzle_temperature", 0) == 231);
    CHECK(pla->inherits() == X1C_PLA);
}

// ... and the project re-opened onto them, unmodified.
void check_project_presets_selected(PresetBundle &bundle)
{
    CHECK(bundle.printers.get_selected_preset_name() == X1C);
    CHECK(bundle.prints.get_selected_preset_name() == PROJ_PROC);
    CHECK_FALSE(bundle.prints.get_edited_preset().is_dirty);
    CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 5);
    REQUIRE(bundle.filament_presets.size() == 2);
    CHECK(bundle.filament_presets[0] == PROJ_PLA);
    CHECK(bundle.filament_presets[1] == X1C_PLA);
    CHECK(find(bundle.filaments, PROJ_PLA)->is_compatible);
    CHECK(find(bundle.prints, PROJ_PROC)->is_compatible);
}

// Session 1: X1C, process and slot-1 filament changed and saved to the project, project stored.
std::string make_project(const std::string &file_name, ProjectPresetPrinters printers = ProjectPresetPrinters::Keep)
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);

    bundle->prints.get_edited_preset().config.set_key_value("wall_loops", new ConfigOptionInt(5));
    bundle->prints.update_dirty();
    save_to_project(*bundle, bundle->prints, PROJ_PROC, printers);

    bundle->filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 231;
    bundle->filaments.update_dirty();
    save_to_project(*bundle, bundle->filaments, PROJ_PLA, printers);
    bundle->set_filament_preset(0, PROJ_PLA);

    REQUIRE(bundle->prints.get_selected_preset_name() == PROJ_PROC);
    REQUIRE(bundle->filament_presets[0] == PROJ_PLA);
    check_project_presets_present(*bundle);

    const std::string path = project_path(file_name);
    store_project(*bundle, path);
    return path;
}

std::string zip_entry(const std::string &zip_path, const std::string &entry_name)
{
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!open_zip_reader(&archive, zip_path))
        return {};
    size_t      size = 0;
    void       *data = mz_zip_reader_extract_file_to_heap(&archive, entry_name.c_str(), &size, 0);
    std::string result;
    if (data != nullptr) {
        result.assign(static_cast<const char *>(data), size);
        mz_free(data);
    }
    close_zip_reader(&archive);
    return result;
}

bool fits_every_printer(const Preset *preset) { return preset != nullptr && Preset::fits_every_printer(preset->config); }

} // namespace

TEST_CASE("Project presets come back when the project is re-opened, again and again", "[Preset][Bundle][ProjectPreset][slow]")
{
    const std::string first = make_project("roundtrip.3mf");

    // Session 2: a fresh start on the same printer.
    auto second = bbl_bundle();
    select_machine(*second, X1C, X1C_PROC, X1C_PLA);
    CHECK(open_project(*second, first) == 2);
    check_project_presets_present(*second);
    check_project_presets_selected(*second);

    // Saved again unchanged, and re-opened in session 3.
    const std::string again = project_path("roundtrip_again.3mf");
    store_project(*second, again);
    auto third = bbl_bundle();
    select_machine(*third, X1C, X1C_PROC, X1C_PLA);
    CHECK(open_project(*third, again) == 2);
    check_project_presets_present(*third);
    check_project_presets_selected(*third);
}

TEST_CASE("Project presets come back when the app last used another printer", "[Preset][Bundle][ProjectPreset]")
{
    const std::string path = make_project("other_printer.3mf");

    auto bundle = bbl_bundle();
    select_machine(*bundle, H2D, "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
    CHECK(open_project(*bundle, path) == 2);
    check_project_presets_present(*bundle);
    check_project_presets_selected(*bundle);
}

TEST_CASE("Project presets survive a printer switch and a save on that printer", "[Preset][Bundle][ProjectPreset]")
{
    const std::string path = make_project("switch.3mf");

    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    REQUIRE(open_project(*bundle, path) == 2);

    SECTION("A printer their parent profiles cover keeps them selected") {
        switch_printer(*bundle, P1S);
        CHECK(find(bundle->prints, PROJ_PROC)->is_compatible);
        CHECK(find(bundle->filaments, PROJ_PLA)->is_compatible);
        CHECK(bundle->prints.get_selected_preset_name() == PROJ_PROC);
        CHECK(bundle->filament_presets[0] == PROJ_PLA);
    }

    SECTION("Saved while another printer is active, they are still in the project") {
        switch_printer(*bundle, H2D);
        const std::string saved = project_path("switch_saved_on_h2d.3mf");
        store_project(*bundle, saved);

        auto next = bbl_bundle();
        select_machine(*next, X1C, X1C_PROC, X1C_PLA);
        CHECK(open_project(*next, saved) == 2);
        check_project_presets_present(*next);
        // Back on the printer they were made for, they can be picked again.
        switch_printer(*next, X1C);
        CHECK(find(next->prints, PROJ_PROC)->is_compatible);
        CHECK(find(next->filaments, PROJ_PLA)->is_compatible);
    }
}

// "Keep my printer" (keep_printer_on_open, on by default) switched a re-opened project to the
// last printer the user picked, and every project preset that printer could not use was
// deselected, hidden and replaced: the project's own settings were gone on each re-open.
// Plater now keeps the project's printer when this list is not empty.
TEST_CASE("Project presets a printer cannot use are reported before a Keep-my-printer switch", "[Preset][Bundle][ProjectPreset]")
{
    const std::string path = make_project("keep_printer.3mf");
    auto bundle = bbl_bundle();
    select_machine(*bundle, H2D, "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
    REQUIRE(open_project(*bundle, path) == 2);
    REQUIRE(bundle->printers.get_selected_preset_name() == X1C);

    // The parents cover the P1S: switching loses nothing, so Keep my printer may switch.
    CHECK(bundle->project_presets_lost_on_printer(P1S).empty());
    // The H2D can use neither: switching would drop both.
    const std::vector<std::string> lost = bundle->project_presets_lost_on_printer(H2D);
    CHECK(lost.size() == 2);
    CHECK(std::find(lost.begin(), lost.end(), PROJ_PROC) != lost.end());
    CHECK(std::find(lost.begin(), lost.end(), PROJ_PLA) != lost.end());
    // The project's own printer, or one that does not exist, loses nothing.
    CHECK(bundle->project_presets_lost_on_printer(X1C).empty());
    CHECK(bundle->project_presets_lost_on_printer("No such printer").empty());

    // Without the check this is what the switch did: both deselected and out of the combos.
    switch_printer(*bundle, H2D);
    CHECK(bundle->prints.get_selected_preset_name() != PROJ_PROC);
    CHECK_FALSE(find(bundle->prints, PROJ_PROC)->is_compatible);
    CHECK(bundle->filament_presets[0] != PROJ_PLA);
}

TEST_CASE("Presets the loader made up for a project do not hold Keep-my-printer back", "[Preset][Bundle][ProjectPreset]")
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    // What load_external_preset() names a slot whose values matched no preset.
    bundle->filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 233;
    save_to_project(*bundle, bundle->filaments, X1C_PLA + "(downloaded.3mf)");
    bundle->set_filament_preset(0, X1C_PLA + "(downloaded.3mf)");
    REQUIRE(find(bundle->filaments, X1C_PLA + "(downloaded.3mf)")->is_project_embedded);

    CHECK(bundle->project_presets_lost_on_printer(H2D).empty());
}

// The Orca rule pins a filament saved from a system profile with an empty printer list to the
// current printer. A project preset is not pinned: it keeps its parent's list.
TEST_CASE("A filament saved to the project is not pinned to the printer it was saved on", "[Preset][Bundle][ProjectPreset]")
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    // A parent that fits every printer, like the Orca filament library's.
    for (Preset *p : { &bundle->filaments.get_selected_preset(), &bundle->filaments.get_edited_preset() }) {
        p->config.option<ConfigOptionStrings>("compatible_printers", true)->values.clear();
        p->config.option<ConfigOptionString>("compatible_printers_condition", true)->value.clear();
    }
    bundle->filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 231;
    save_to_project(*bundle, bundle->filaments, PROJ_PLA);
    bundle->set_filament_preset(0, PROJ_PLA);

    const Preset *pla = find(bundle->filaments, PROJ_PLA);
    REQUIRE(pla != nullptr);
    CHECK(pla->config.option<ConfigOptionStrings>("compatible_printers")->values.empty());

    switch_printer(*bundle, H2D);
    CHECK(find(bundle->filaments, PROJ_PLA)->is_compatible);
    CHECK(bundle->filament_presets[0] == PROJ_PLA);
}

TEST_CASE("A printer saved to the project comes back and keeps its project on it", "[Preset][Bundle][ProjectPreset]")
{
    const std::string PROJ_X1C = "Project X1C";
    std::string path;
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length")->values[0] = 1.5;
        bundle->printers.update_dirty();
        save_to_project(*bundle, bundle->printers, PROJ_X1C);
        REQUIRE(bundle->printers.get_selected_preset_name() == PROJ_X1C);
        // The process and filament still fit: the project printer stands in for its parent.
        CHECK(bundle->prints.get_selected_preset().is_compatible);
        CHECK(bundle->filaments.find_preset(X1C_PLA, false)->is_compatible);
        path = project_path("project_printer.3mf");
        store_project(*bundle, path);
    }

    auto bundle = bbl_bundle();
    select_machine(*bundle, H2D, "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
    CHECK(open_project(*bundle, path) == 1);
    const Preset *printer = find(bundle->printers, PROJ_X1C);
    REQUIRE(printer != nullptr);
    CHECK(printer->is_project_embedded);
    CHECK(bundle->printers.get_selected_preset_name() == PROJ_X1C);
    CHECK(bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length")->values[0] == Approx(1.5));
    CHECK(bundle->prints.get_selected_preset_name() == X1C_PROC);
    CHECK(bundle->filament_presets[0] == X1C_PLA);

    const std::vector<std::string> lost = bundle->project_presets_lost_on_printer(H2D);
    CHECK(std::find(lost.begin(), lost.end(), PROJ_X1C) != lost.end());
}

// Printer identity (printer_identity_keys()): the address, the keys and the serial number of the user's printer stay in
// the printer preset. They are not in a 3MF, whoever stores it, and one that has them (an older file) changes nothing.
namespace {

const std::string MADE_UP = "MADEUP4711-";

void set_identity(DynamicPrintConfig &config, const std::string &prefix)
{
    for (const std::string &key : printer_identity_keys())
        config.set_key_value(key, new ConfigOptionString(prefix + key));
}

// The names of the archive's files that hold `text`.
std::vector<std::string> entries_with(const std::string &zip_path, const std::string &text)
{
    std::vector<std::string> out;
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    REQUIRE(open_zip_reader(&archive, zip_path));
    std::vector<std::string> names;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive); ++i) {
        mz_zip_archive_file_stat stat;
        REQUIRE(mz_zip_reader_file_stat(&archive, i, &stat));
        names.emplace_back(stat.m_filename);
    }
    close_zip_reader(&archive);
    REQUIRE(names.size() > 3);
    for (const std::string &name : names)
        if (zip_entry(zip_path, name).find(text) != std::string::npos)
            out.push_back(name);
    return out;
}

// One cube, `config` and one printer preset saved inside the project, stored with `strategy`.
void store_with_identity(const std::string &path, DynamicPrintConfig &config, Preset &printer, SaveStrategy strategy, bool bambu)
{
    Model model;
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(20., 20., 20.))->name = "cube";
    object->add_instance()->set_offset({ 100., 100., 0. });
    object->ensure_on_bed();
    PlateData *plate   = new PlateData();
    plate->plate_index = 0;
    plate->objects_and_instances.emplace_back(0, 0);

    StoreParams sp;
    sp.path            = path.c_str();
    sp.model           = &model;
    sp.config          = &config;
    sp.plate_data_list = { plate };
    sp.project_presets = { &printer };
    sp.strategy        = SaveStrategy::Zip64 | SaveStrategy::Silence | SaveStrategy::SkipAuxiliary | strategy;
    sp.bambu_compat    = bambu;
    const bool ok = store_bbs_3mf(sp);
    release_PlateData_list(sp.plate_data_list);
    REQUIRE(ok);
    // The caller's own settings are untouched.
    CHECK(config.opt_string("flashforge_serial_number") == MADE_UP + "flashforge_serial_number");
    CHECK(printer.config.opt_string("flashforge_serial_number") == MADE_UP + "flashforge_serial_number");
}

} // namespace

TEST_CASE("A 3MF carries no printer address, key or serial number", "[Preset][Bundle][ProjectPreset][PrinterIdentity]")
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    DynamicPrintConfig config = bundle->full_config();
    set_identity(config, MADE_UP);
    Preset printer(Preset::TYPE_PRINTER, "Project X1C");
    printer.is_project_embedded = true;
    printer.config.set_key_value("inherits", new ConfigOptionString(X1C));
    printer.config.set_key_value("printer_settings_id", new ConfigOptionString("Project X1C"));
    set_identity(printer.config, MADE_UP);

    const std::string path = project_path("identity.3mf");
    SECTION("a project or an exported plate") {
        store_with_identity(path, config, printer, SaveStrategy::Default, false);
        REQUIRE(zip_entry(path, "Metadata/machine_settings_1.config").find("Project X1C") != std::string::npos);
        REQUIRE(zip_entry(path, "Metadata/project_settings.config").find("\"layer_height\"") != std::string::npos);
        CHECK(entries_with(path, MADE_UP).empty());
    }
    SECTION("the Bambu Studio flavour") {
        store_with_identity(path, config, printer, SaveStrategy::Default, true);
        CHECK(entries_with(path, MADE_UP).empty());
    }
    SECTION("the session's own files keep what a printer preset inside the project needs") {
        CHECK((int(SaveStrategy::Backup) & int(SaveStrategy::KeepPrinterIdentity)) != 0);
        CHECK((int(project_park_save_strategy()) & int(SaveStrategy::KeepPrinterIdentity)) != 0);
        store_with_identity(path, config, printer, SaveStrategy::KeepPrinterIdentity, false);
        CHECK(zip_entry(path, "Metadata/machine_settings_1.config").find(MADE_UP + "print_host") != std::string::npos);
    }
}

TEST_CASE("Opening a project leaves the printer's own address and serial number alone", "[Preset][Bundle][ProjectPreset][PrinterIdentity]")
{
    // The user's printer: the preset as it is stored, and the edited copy of it that sending reads.
    auto own_printer = [] {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        set_identity(bundle->printers.get_selected_preset().config, MADE_UP);
        set_identity(bundle->printers.get_edited_preset().config, MADE_UP);
        bundle->printers.update_dirty();
        REQUIRE_FALSE(bundle->printers.get_edited_preset().is_dirty);
        return bundle;
    };
    auto check_own = [](PresetBundle &bundle) {
        CHECK(bundle.printers.get_selected_preset_name() == X1C);
        CHECK_FALSE(bundle.printers.get_edited_preset().is_dirty);
        for (const std::string &key : printer_identity_keys()) {
            INFO(key);
            CHECK(bundle.printers.get_edited_preset().config.opt_string(key) == MADE_UP + key);
        }
    };

    auto bundle = own_printer();
    const std::string path = project_path("own_printer.3mf");
    SECTION("the user's own project, saved now: without the serial number") {
        store_project(*bundle, path);
        CHECK(entries_with(path, MADE_UP).empty());
        open_project(*bundle, path);
        check_own(*bundle);
    }
    SECTION("an older project of someone else: with their serial number") {
        auto other = bbl_bundle();
        select_machine(*other, X1C, X1C_PROC, X1C_PLA);
        DynamicPrintConfig config = other->full_config();
        set_identity(config, MADE_UP);
        config.set_key_value("printer_settings_id", new ConfigOptionString(X1C));
        Preset their_printer(Preset::TYPE_PRINTER, "Their printer");
        set_identity(their_printer.config, MADE_UP);
        store_with_identity(path, config, their_printer, SaveStrategy::KeepPrinterIdentity, false);
        REQUIRE(zip_entry(path, "Metadata/project_settings.config").find(MADE_UP + "flashforge_serial_number") != std::string::npos);

        for (const std::string &key : printer_identity_keys()) {
            bundle->printers.get_selected_preset().config.set_key_value(key, new ConfigOptionString("OWN-" + key));
            bundle->printers.get_edited_preset().config.set_key_value(key, new ConfigOptionString("OWN-" + key));
        }
        open_project(*bundle, path);
        CHECK(bundle->printers.get_selected_preset_name() == X1C);
        CHECK_FALSE(bundle->printers.get_edited_preset().is_dirty);
        for (const std::string &key : printer_identity_keys()) {
            INFO(key);
            CHECK(bundle->printers.get_edited_preset().config.opt_string(key) == "OWN-" + key);
        }
    }
}

// The owner's choice on PR #357 (option B): "Use for every printer" next to "Preset Inside Project"
// in the Save Preset dialog. The project preset then has no printer list and no condition of its
// own, so it is listed for every printer and a printer switch keeps it selected. Not ticked, nothing
// changes.
TEST_CASE("A project preset saved for every printer stays selected across printer switches and re-opens", "[Preset][Bundle][ProjectPreset][slow]")
{
    const std::string path = make_project("every_printer.3mf", ProjectPresetPrinters::EveryPrinter);

    // Stored as the preset's own empty list and condition: the shape a user preset set to "All"
    // printers has, which older builds and Bambu Studio read as "compatible with everything".
    const nlohmann::json proc = nlohmann::json::parse(zip_entry(path, "Metadata/process_settings_1.config"));
    CHECK(proc["name"] == PROJ_PROC);
    CHECK(proc["inherits"] == X1C_PROC);
    REQUIRE(proc.contains("compatible_printers"));
    CHECK(proc["compatible_printers"].empty());
    const nlohmann::json pla = nlohmann::json::parse(zip_entry(path, "Metadata/filament_settings_1.config"));
    CHECK(pla["name"] == PROJ_PLA);
    REQUIRE(pla.contains("compatible_printers"));
    CHECK(pla["compatible_printers"].empty());

    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    REQUIRE(open_project(*bundle, path) == 2);
    check_project_presets_present(*bundle);
    check_project_presets_selected(*bundle);
    CHECK(fits_every_printer(find(bundle->prints, PROJ_PROC)));
    CHECK(fits_every_printer(find(bundle->filaments, PROJ_PLA)));
    // Nothing for Keep my printer to protect either.
    CHECK(bundle->project_presets_lost_on_printer(H2D).empty());

    // A manual switch to a printer neither parent covers keeps both selected and listed.
    switch_printer(*bundle, H2D);
    CHECK(bundle->prints.get_selected_preset_name() == PROJ_PROC);
    CHECK(find(bundle->prints, PROJ_PROC)->is_compatible);
    CHECK(find(bundle->prints, PROJ_PROC)->is_visible);
    CHECK(bundle->prints.get_edited_preset().config.opt_int("wall_loops") == 5);
    CHECK(bundle->filament_presets[0] == PROJ_PLA);
    CHECK(find(bundle->filaments, PROJ_PLA)->is_compatible);
    // The second slot held an X1C system filament: that one is replaced as before.
    CHECK(bundle->filament_presets[1] != X1C_PLA);

    // Saved on the H2D and opened again: still for every printer, still selected.
    const std::string again = project_path("every_printer_on_h2d.3mf");
    store_project(*bundle, again);
    auto next = bbl_bundle();
    select_machine(*next, X1C, X1C_PROC, X1C_PLA);
    REQUIRE(open_project(*next, again) == 2);
    CHECK(next->printers.get_selected_preset_name() == H2D);
    CHECK(next->prints.get_selected_preset_name() == PROJ_PROC);
    CHECK(next->filament_presets[0] == PROJ_PLA);
    CHECK(fits_every_printer(find(next->prints, PROJ_PROC)));
    CHECK(fits_every_printer(find(next->filaments, PROJ_PLA)));
    switch_printer(*next, P1S);
    CHECK(next->prints.get_selected_preset_name() == PROJ_PROC);
    CHECK(next->filament_presets[0] == PROJ_PLA);
}

TEST_CASE("A project preset saved without Use-for-every-printer behaves as before", "[Preset][Bundle][ProjectPreset]")
{
    const std::string path = make_project("follow_parent.3mf", ProjectPresetPrinters::FollowParent);

    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    REQUIRE(open_project(*bundle, path) == 2);
    check_project_presets_selected(*bundle);
    // The parents' printer lists, as with the dialog's default.
    CHECK_FALSE(fits_every_printer(find(bundle->prints, PROJ_PROC)));
    CHECK_FALSE(fits_every_printer(find(bundle->filaments, PROJ_PLA)));

    switch_printer(*bundle, H2D);
    CHECK(bundle->prints.get_selected_preset_name() != PROJ_PROC);
    CHECK_FALSE(find(bundle->prints, PROJ_PROC)->is_compatible);
    CHECK(bundle->filament_presets[0] != PROJ_PLA);
    CHECK_FALSE(find(bundle->filaments, PROJ_PLA)->is_compatible);
}

TEST_CASE("Unticking Use-for-every-printer gives a project preset its parent's printers back", "[Preset][Bundle][ProjectPreset]")
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    bundle->prints.get_edited_preset().config.set_key_value("wall_loops", new ConfigOptionInt(5));
    save_to_project(*bundle, bundle->prints, PROJ_PROC, ProjectPresetPrinters::EveryPrinter);
    REQUIRE(fits_every_printer(find(bundle->prints, PROJ_PROC)));

    // Saved again under the same name, box not ticked.
    save_to_project(*bundle, bundle->prints, PROJ_PROC, ProjectPresetPrinters::FollowParent);
    const Preset *proc = find(bundle->prints, PROJ_PROC);
    REQUIRE(proc != nullptr);
    CHECK(proc->config.option<ConfigOptionStrings>("compatible_printers")->values ==
          find(bundle->prints, X1C_PROC)->config.option<ConfigOptionStrings>("compatible_printers")->values);
    // Saved without the dialog (Keep), the preset's list is left alone.
    save_to_project(*bundle, bundle->prints, PROJ_PROC, ProjectPresetPrinters::Keep);
    CHECK_FALSE(fits_every_printer(find(bundle->prints, PROJ_PROC)));

    // Only project presets take the choice.
    Preset user = *find(bundle->prints, PROJ_PROC);
    user.is_project_embedded = false;
    bundle->prints.set_project_preset_printers(user, ProjectPresetPrinters::EveryPrinter);
    CHECK_FALSE(Preset::fits_every_printer(user.config));
}

namespace {

std::vector<std::string> project_different_keys(const std::string &path, size_t slot)
{
    const nlohmann::json cfg = nlohmann::json::parse(zip_entry(path, "Metadata/project_settings.config"));
    std::vector<std::string> keys;
    if (cfg.contains("different_settings_to_system") && cfg["different_settings_to_system"].size() > slot)
        unescape_strings_cstyle(cfg["different_settings_to_system"][slot].get<std::string>(), keys);
    return keys;
}

bool has_key(const std::vector<std::string> &keys, const std::string &key)
{
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

} // namespace

// Hand test 2026-11-15 (curved tops spike, PR #1021): a changed SYSTEM process (edited, not saved as
// a preset) was stored with no "different_settings_to_system" entry for the process. Per-nozzle
// process P8 asked get_preset_parent(), which has no parent for a system preset, so every open put
// the changed values back to the system preset's. Filaments and printers use the selected preset's
// parent and were not affected; they are checked here too.
TEST_CASE("Edited system process, filament and printer keep their changes through save and re-open", "[Preset][Bundle][ProjectPreset][slow]")
{
    auto check_values = [](PresetBundle &bundle, const std::string &where) {
        INFO(where);
        CHECK(bundle.prints.get_selected_preset_name() == X1C_PROC);
        CHECK(bundle.prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(bundle.prints.get_edited_preset().config.opt_int("wall_loops") == 5);
        CHECK(bundle.prints.get_edited_preset().is_dirty);
        REQUIRE(!bundle.filament_presets.empty());
        const Preset *pla = bundle.filaments.find_preset(bundle.filament_presets[0], true);
        REQUIRE(pla != nullptr);
        CHECK(pla->config.opt_int("nozzle_temperature", 0) == 231);
        CHECK(bundle.printers.get_selected_preset_name() == X1C);
        CHECK(bundle.printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length")->values[0] == Approx(1.5));
    };

    std::string path;
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        REQUIRE(bundle->prints.get_selected_preset().is_system);
        REQUIRE(bundle->filaments.get_selected_preset().is_system);
        REQUIRE(bundle->printers.get_selected_preset().is_system);
        REQUIRE(bundle->prints.get_edited_preset().config.opt_int("top_shell_layers") != 9);
        REQUIRE(bundle->filaments.get_edited_preset().config.opt_int("nozzle_temperature", 0) != 231);
        REQUIRE(bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length")->values[0] != Approx(1.5));
        bundle->prints.get_edited_preset().config.set_key_value("top_shell_layers", new ConfigOptionInt(9));
        bundle->prints.get_edited_preset().config.set_key_value("wall_loops", new ConfigOptionInt(5));
        bundle->prints.update_dirty();
        bundle->filaments.get_edited_preset().config.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 231;
        bundle->filaments.update_dirty();
        bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("retraction_length")->values[0] = 1.5;
        bundle->printers.update_dirty();
        REQUIRE(bundle->prints.get_edited_preset().is_dirty);
        REQUIRE(bundle->filaments.get_edited_preset().is_dirty);
        REQUIRE(bundle->printers.get_edited_preset().is_dirty);
        path = project_path("edited_system_presets.3mf");
        store_project(*bundle, path);
    }
    // [process, filament 1, filament 2, printer]
    CHECK(has_key(project_different_keys(path, 0), "top_shell_layers"));
    CHECK(has_key(project_different_keys(path, 0), "wall_loops"));
    CHECK(has_key(project_different_keys(path, 1), "nozzle_temperature"));
    CHECK(has_key(project_different_keys(path, 3), "retraction_length"));

    // Opened in a new session: the changes are there, shown as changes to the system presets.
    auto second = bbl_bundle();
    select_machine(*second, X1C, X1C_PROC, X1C_PLA);
    open_project(*second, path);
    check_values(*second, "first re-open");

    // Saved again (as after a slice) and opened once more.
    const std::string again = project_path("edited_system_presets_again.3mf");
    store_project(*second, again);
    CHECK(has_key(project_different_keys(again, 0), "top_shell_layers"));
    auto third = bbl_bundle();
    select_machine(*third, X1C, X1C_PROC, X1C_PLA);
    open_project(*third, again);
    check_values(*third, "second re-open");
}

// The CLI's side: a setting given on the command line over a named system process. Without a
// record the GUI loader resets it; with the record_cli_overrides_as_different() entry it stays.
TEST_CASE("A CLI project's command-line setting survives opening it in the GUI", "[Preset][Bundle][ProjectPreset][slow]")
{
    DynamicPrintConfig project;
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        project = bundle->full_config_secure();
    }
    // The CLI's project carries no profile_vendor_versions: unnamed values follow the system preset.
    project.erase("profile_vendor_versions");
    REQUIRE(project.opt_int("top_shell_layers") != 9);
    // What the CLI holds: one empty slot per preset (process, 2 filaments, printer), then the override.
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values = { "", "", "", "" };
    DynamicPrintConfig overrides;
    overrides.set_key_value("top_shell_layers", new ConfigOptionInt(9));
    project.apply(overrides);

    SECTION("not recorded: the loader puts the system value back")
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        bundle->load_config_model("cli.3mf", DynamicPrintConfig(project));
        CHECK(bundle->prints.get_edited_preset().config.opt_int("top_shell_layers") != 9);
    }
    SECTION("recorded: kept")
    {
        CHECK(record_cli_overrides_as_different(project, overrides, Preset::print_options(), Preset::filament_options(),
                                                Preset::printer_options()) == 1);
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        bundle->load_config_model("cli.3mf", DynamicPrintConfig(project));
        CHECK(bundle->prints.get_selected_preset_name() == X1C_PROC);
        CHECK(bundle->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
    }
}

// Snapmaker #996: a 3MF pads filament_settings_id to the machine's slot count with empty names
// (e.g. a dual-head Bambu project using two of four slots). validate_presets() took each empty
// name for a preset that inherits from nothing and reported the project as using customized
// presets. An empty name is an unused slot and is skipped; a real non-system name still counts.
TEST_CASE("validate_presets skips the empty names of padded filament slots", "[Preset][Bundle][Regression]")
{
    PresetBundle      bundle;
    const std::string printer  = bundle.printers.default_preset().name;
    const std::string filament = bundle.filaments.default_preset().name;
    REQUIRE_FALSE(printer.empty());
    REQUIRE_FALSE(filament.empty());

    DynamicPrintConfig config;
    config.set_key_value("printer_settings_id", new ConfigOptionString(printer));
    config.set_key_value("filament_diameter", new ConfigOptionFloats({ 1.75, 1.75, 1.75, 1.75 }));

    config.set_key_value("filament_settings_id", new ConfigOptionStrings({ filament, filament, "", "" }));
    std::set<std::string> different;
    CHECK(bundle.validate_presets("padded.3mf", config, different) == VALIDATE_PRESETS_SUCCESS);
    CHECK(different.empty());

    // Control: a named filament that is neither a system nor a default preset is still reported.
    config.set_key_value("filament_settings_id", new ConfigOptionStrings({ filament, "Edge Test Custom PLA", "", "" }));
    different.clear();
    CHECK(bundle.validate_presets("padded.3mf", config, different) == VALIDATE_PRESETS_FILAMENTS_NOT_FOUND);
    CHECK(different == std::set<std::string>{ "Edge Test Custom PLA" });
}

// Owner, 2026-10-30: an H2S project preset saved "for every printer", with every option of
// Process > Speed > Overhang speed changed - Inner wall slowdown / reach (Edge-only percents), the
// four overhang speeds and the external / internal bridge speeds (per-flow-mode vectors) - lost
// them after switching to another preset and back. The cause was in the settings tab
// (GUI::change_opt_value dropped coFloatsOrPercents edits, see slic3rutils change_opt_value_tests);
// this pins the library side: once the edit is in the config, the project preset keeps all eight
// through a process switch, a printer switch and a store / re-open, in the flow slot that was edited.
TEST_CASE("A project preset keeps the whole Overhang speed section", "[Preset][Bundle][ProjectPreset][FlowVariant]")
{
    const std::string H2S          = "Bambu Lab H2S 0.4 nozzle";
    const std::string H2S_PROC     = "0.16mm High Quality @BBL H2S";
    const std::string H2S_OTHER    = "0.20mm Standard @BBL H2S";
    const std::string H2S_PLA      = "Bambu PLA Basic @BBL H2S";
    const std::string PROJ_H2S     = "0.16mm @H2S - Custom HQ";
    const char       *fop_keys[]   = { "overhang_1_4_speed", "overhang_2_4_speed", "overhang_3_4_speed", "overhang_4_4_speed", "internal_bridge_speed" };
    const FloatOrPercent fop_vals[] = { { 41, false }, { 32, false }, { 23, false }, { 14, false }, { 135, true } };

    auto check_section = [&](const DynamicPrintConfig &cfg, const std::string &where) {
        INFO(where);
        CHECK(cfg.option<ConfigOptionPercent>("overhang_shadow_speed_ratio")->value == Approx(55.));
        CHECK(cfg.option<ConfigOptionPercent>("overhang_shadow_distance")->value == Approx(150.));
        REQUIRE(cfg.option<ConfigOptionFloats>("bridge_speed") != nullptr);
        CHECK(cfg.option<ConfigOptionFloats>("bridge_speed")->values.front() == Approx(31.));
        for (size_t i = 0; i < 5; ++i) {
            INFO(fop_keys[i]);
            const auto *opt = cfg.option<ConfigOptionFloatsOrPercents>(fop_keys[i]);
            REQUIRE(opt != nullptr);
            REQUIRE(!opt->values.empty());
            CHECK(opt->values.front() == fop_vals[i]);
        }
    };

    auto bundle = bbl_bundle();
    select_machine(*bundle, H2S, H2S_PROC, H2S_PLA);

    // What the settings tab writes into the edited preset: the Standard (first) flow slot of each
    // vector, the scalars as they are.
    DynamicPrintConfig &edited = bundle->prints.get_edited_preset().config;
    edited.set_key_value("overhang_shadow_inner_wall", new ConfigOptionBool(true));
    edited.set_key_value("overhang_shadow_speed_ratio", new ConfigOptionPercent(55.));
    edited.set_key_value("overhang_shadow_distance", new ConfigOptionPercent(150.));
    edited.option<ConfigOptionFloats>("bridge_speed")->values.front() = 31.;
    for (size_t i = 0; i < 5; ++i)
        edited.option<ConfigOptionFloatsOrPercents>(fop_keys[i], true)->values.front() = fop_vals[i];
    bundle->prints.update_dirty();
    REQUIRE(bundle->prints.current_is_dirty());

    save_to_project(*bundle, bundle->prints, PROJ_H2S, ProjectPresetPrinters::EveryPrinter);
    REQUIRE(bundle->prints.get_selected_preset_name() == PROJ_H2S);
    REQUIRE(fits_every_printer(find(bundle->prints, PROJ_H2S)));
    check_section(find(bundle->prints, PROJ_H2S)->config, "saved");

    // Another process preset and back.
    REQUIRE(bundle->prints.select_preset_by_name(H2S_OTHER, true));
    bundle->update_compatible(PresetSelectCompatibleType::Never);
    REQUIRE(bundle->prints.select_preset_by_name(PROJ_H2S, true));
    bundle->update_compatible(PresetSelectCompatibleType::Never);
    CHECK_FALSE(bundle->prints.current_is_dirty());
    check_section(bundle->prints.get_edited_preset().config, "after switching presets and back");

    // Another printer and back: "for every printer" keeps it selected throughout.
    switch_printer(*bundle, X1C);
    CHECK(bundle->prints.get_selected_preset_name() == PROJ_H2S);
    check_section(bundle->prints.get_edited_preset().config, "on another printer");
    switch_printer(*bundle, H2S);
    CHECK(bundle->prints.get_selected_preset_name() == PROJ_H2S);
    check_section(bundle->prints.get_edited_preset().config, "back on the H2S");

    // Stored and opened in a new session (restart).
    const std::string path = project_path("overhang_section.3mf");
    store_project(*bundle, path);
    auto next = bbl_bundle();
    select_machine(*next, H2S, H2S_OTHER, H2S_PLA);
    REQUIRE(open_project(*next, path) >= 1);
    REQUIRE(find(next->prints, PROJ_H2S) != nullptr);
    check_section(find(next->prints, PROJ_H2S)->config, "re-opened, project preset");
    CHECK(next->prints.get_selected_preset_name() == PROJ_H2S);
    check_section(next->prints.get_edited_preset().config, "re-opened, selected");
}

// ---------------------------------------------------------------------------------------------------
// Project values the list of changed settings does not name (owner bug 2026-12-05, h2d_ooze_abc).
// load_external_preset() puts a project key that "different_settings_to_system" does not name back to
// the system preset's value, as Bambu Studio and OrcaSlicer do, so that a project follows later
// system profile updates. A project changed by a script (or by hand) lost those values, silently when
// a user preset of the same name matched what was left. Now: a project saved against the installed
// profile versions ("profile_vendor_versions") keeps them; otherwise every value put back is reported
// (project_value_resets()) and keep_project_values() opens the project again keeping them.
// ---------------------------------------------------------------------------------------------------
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>

namespace {

const std::string USER_PROC = "0.20mm Standard @BBL X1C - Custom";
const std::string H2D_PROC  = "0.20mm Standard @BBL H2D";
const std::string H2D_PLA   = "Bambu PLA Basic @BBL H2D";

// A user process of the given name over a system one, holding the system values (the owner's
// "0.12+0.4mm Mixed @H2D - Custom" changes none of the keys the project lost).
void add_user_process(PresetBundle &bundle, const std::string &name, const std::string &parent)
{
    const Preset *sys = bundle.prints.find_preset(parent, false);
    REQUIRE(sys != nullptr);
    DynamicPrintConfig cfg = sys->config;
    cfg.option<ConfigOptionString>("inherits", true)->value          = parent;
    cfg.option<ConfigOptionString>("print_settings_id", true)->value = name;
    Preset &user = bundle.prints.load_preset(std::string(), name, std::move(cfg), false);
    user.is_visible = true;
    bundle.update_compatible(PresetSelectCompatibleType::Never);
}

const PresetBundle::ProjectValueReset *find_reset(const PresetBundle &bundle, Preset::Type type, int slot = -1)
{
    for (const PresetBundle::ProjectValueReset &reset : bundle.project_value_resets())
        if (reset.type == type && (type != Preset::TYPE_FILAMENT || reset.filament_slot == slot))
            return &reset;
    return nullptr;
}

const DynamicPrintConfig &slot_config(PresetBundle &bundle, size_t slot)
{
    REQUIRE(bundle.filament_presets.size() > slot);
    const Preset *preset = bundle.filaments.find_preset(bundle.filament_presets[slot], true);
    REQUIRE(preset != nullptr);
    return preset->config;
}

std::string opt_string(const DynamicPrintConfig &config, const std::string &key) { return config.option(key)->serialize(); }

// The project the owner's script made: values changed without naming them in the list.
DynamicPrintConfig script_project(bool user_process)
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    if (user_process) {
        add_user_process(*bundle, USER_PROC, X1C_PROC);
        REQUIRE(bundle->prints.select_preset_by_name(USER_PROC, true));
    }
    DynamicPrintConfig project = bundle->full_config_secure();
    REQUIRE(project.has("profile_vendor_versions"));
    const auto &versions = project.option<ConfigOptionStrings>("profile_vendor_versions")->values;
    CHECK(std::any_of(versions.begin(), versions.end(), [](const std::string &v) { return boost::algorithm::starts_with(v, "BBL="); }));
    REQUIRE(project.opt_int("top_shell_layers") != 9);
    REQUIRE(project.option<ConfigOptionInts>("nozzle_temperature")->values[0] != 231);
    project.set_key_value("top_shell_layers", new ConfigOptionInt(9));
    project.option<ConfigOptionInts>("nozzle_temperature")->values[0] = 231;
    return project;
}

std::unique_ptr<PresetBundle> x1c_loader(bool user_process)
{
    auto bundle = bbl_bundle();
    select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
    if (user_process)
        add_user_process(*bundle, USER_PROC, X1C_PROC);
    return bundle;
}

} // namespace

TEST_CASE("A script-made project's unnamed values: kept on matching profiles, reported and keepable otherwise",
          "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    const bool user_process = GENERATE(true, false);
    INFO("same-named user process: " << user_process);
    DynamicPrintConfig project = script_project(user_process);
    const std::string  process = user_process ? USER_PROC : X1C_PROC;

    SECTION("profile versions match: the project's values are kept, the presets come up modified")
    {
        auto loader = x1c_loader(user_process);
        loader->load_config_model("script.3mf", DynamicPrintConfig(project));
        CHECK(loader->project_value_resets().empty());
        CHECK(loader->prints.get_selected_preset_name() == process);
        CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(loader->prints.get_edited_preset().is_dirty);
        CHECK(slot_config(*loader, 0).opt_int("nozzle_temperature", 0) == 231);
        CHECK_FALSE(loader->keep_project_values());
    }

    SECTION("no fingerprint or older profiles: the system values come back, never silently, and Keep restores")
    for (const std::string fingerprint : { "missing", "older" }) {
        INFO("fingerprint " << fingerprint);
        DynamicPrintConfig file = project;
        if (fingerprint == "missing")
            file.erase("profile_vendor_versions");
        else
            file.option<ConfigOptionStrings>("profile_vendor_versions")->values = { "BBL=0.0.0.1" };
        auto loader = x1c_loader(user_process);
        loader->load_config_model("script.3mf", std::move(file));
        // What Bambu Studio and OrcaSlicer do with such a file.
        CHECK(loader->prints.get_selected_preset_name() == process);
        CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") != 9);
        CHECK(slot_config(*loader, 0).opt_int("nozzle_temperature", 0) != 231);
        // The same-named user process matches what is left and is selected unmodified: only the report tells.
        if (user_process)
            CHECK_FALSE(loader->prints.get_edited_preset().is_dirty);
        const PresetBundle::ProjectValueReset *print = find_reset(*loader, Preset::TYPE_PRINT);
        REQUIRE(print != nullptr);
        CHECK(print->preset_name == process);
        CHECK(print->keys == std::vector<std::string>{ "top_shell_layers" });
        const PresetBundle::ProjectValueReset *pla = find_reset(*loader, Preset::TYPE_FILAMENT, 0);
        REQUIRE(pla != nullptr);
        CHECK(has_key(pla->keys, "nozzle_temperature"));
        CHECK(find_reset(*loader, Preset::TYPE_FILAMENT, 1) == nullptr);
        CHECK(find_reset(*loader, Preset::TYPE_PRINTER) == nullptr);

        // Keep project values.
        CHECK(loader->can_keep_project_values());
        REQUIRE(loader->keep_project_values());
        CHECK(loader->project_value_resets().empty());
        CHECK(loader->prints.get_selected_preset_name() == process);
        CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(loader->prints.get_edited_preset().is_dirty);
        CHECK(slot_config(*loader, 0).opt_int("nozzle_temperature", 0) == 231);
        CHECK_FALSE(loader->keep_project_values());

        // Saved and opened again: the values are named now, nothing is put back.
        DynamicPrintConfig saved = loader->full_config_secure();
        auto next = x1c_loader(user_process);
        next->load_config_model("script_saved.3mf", std::move(saved));
        CHECK(next->project_value_resets().empty());
        CHECK(next->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(slot_config(*next, 0).opt_int("nozzle_temperature", 0) == 231);
    }
}

TEST_CASE("A project with its list filled in opens as before; an unnamed value still follows the system preset",
          "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    DynamicPrintConfig project;
    int                system_walls = 0;
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, X1C, X1C_PROC, X1C_PLA);
        system_walls = bundle->prints.get_edited_preset().config.opt_int("wall_loops");
        bundle->prints.get_edited_preset().config.set_key_value("top_shell_layers", new ConfigOptionInt(9));
        bundle->prints.update_dirty();
        project = bundle->full_config_secure();
    }
    std::vector<std::string> listed;
    unescape_strings_cstyle(project.option<ConfigOptionStrings>("different_settings_to_system")->values[0], listed);
    REQUIRE(has_key(listed, "top_shell_layers"));

    SECTION("nothing unnamed changed: no report, with or without the fingerprint")
    for (const bool erase : { false, true }) {
        INFO("fingerprint erased: " << erase);
        DynamicPrintConfig file = project;
        if (erase)
            file.erase("profile_vendor_versions");
        auto loader = x1c_loader(false);
        loader->load_config_model("listed.3mf", std::move(file));
        CHECK(loader->project_value_resets().empty());
        CHECK(loader->prints.get_selected_preset_name() == X1C_PROC);
        CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(loader->prints.get_edited_preset().is_dirty);
    }
    SECTION("an older file: the named value stays, the unnamed one follows the system preset and is reported")
    {
        project.erase("profile_vendor_versions");
        project.set_key_value("wall_loops", new ConfigOptionInt(system_walls + 2));
        auto loader = x1c_loader(false);
        loader->load_config_model("listed.3mf", DynamicPrintConfig(project));
        CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
        CHECK(loader->prints.get_edited_preset().config.opt_int("wall_loops") == system_walls);
        const PresetBundle::ProjectValueReset *print = find_reset(*loader, Preset::TYPE_PRINT);
        REQUIRE(print != nullptr);
        CHECK(print->keys == std::vector<std::string>{ "wall_loops" });
    }
    SECTION("the purge mode of an older file is the file's, not reported")
    {
        project.erase("profile_vendor_versions");
        const std::string system_mode = opt_string(project, "prime_volume_mode");
        const std::string other_mode  = system_mode == "Saving" ? "Default" : "Saving";
        project.set_deserialize_strict({ { "prime_volume_mode", other_mode } });
        auto loader = x1c_loader(false);
        loader->load_config_model("purge.3mf", DynamicPrintConfig(project));
        CHECK(opt_string(loader->prints.get_edited_preset().config, "prime_volume_mode") == other_mode);
        CHECK(loader->project_value_resets().empty());
    }
    SECTION("shared tool pass S3: a project saved with the key off, when off was the default, stays off")
    for (const bool erase : { false, true }) {
        INFO("fingerprint erased: " << erase);
        // Saved on an S1/S2 build: "0" was the default, so the list does not name the key.
        DynamicPrintConfig file = project;
        if (erase)
            file.erase("profile_vendor_versions");
        REQUIRE(file.opt_bool("mixed_layering_shared_pass"));
        file.set_key_value("mixed_layering_shared_pass", new ConfigOptionBool(false));
        auto loader = x1c_loader(false);
        REQUIRE(loader->prints.find_preset(X1C_PROC, false)->config.opt_bool("mixed_layering_shared_pass"));
        loader->load_config_model("shared_off.3mf", std::move(file));
        CHECK_FALSE(loader->prints.get_edited_preset().config.opt_bool("mixed_layering_shared_pass"));
        CHECK(loader->project_value_resets().empty());
    }
    SECTION("shared tool pass S3: a project that never had the key takes the new default, on")
    {
        DynamicPrintConfig file = project;
        file.erase("profile_vendor_versions");
        file.erase("mixed_layering_shared_pass");
        const t_config_option_keys file_keys = file.keys();
        DynamicPrintConfig config;
        config.apply(static_cast<const ConfigBase &>(FullPrintConfig::defaults()));
        config += std::move(file);
        auto loader = x1c_loader(false);
        loader->load_config_model("shared_nokey.3mf", std::move(config), Semver(), &file_keys);
        CHECK(loader->prints.get_edited_preset().config.opt_bool("mixed_layering_shared_pass"));
        CHECK(loader->project_value_resets().empty());
    }
    SECTION("a key the file does not hold takes the system value, kept profiles or not, and is not reported")
    for (const bool erase : { false, true }) {
        INFO("fingerprint erased: " << erase);
        // CostOverrides::strip_prices() leaves the costs out of a sliced-plate 3MF; Plater::load_files fills
        // the missing keys in with defaults first.
        DynamicPrintConfig file = project;
        if (erase)
            file.erase("profile_vendor_versions");
        file.erase("filament_cost");
        const t_config_option_keys file_keys = file.keys();
        DynamicPrintConfig config;
        config.apply(static_cast<const ConfigBase &>(FullPrintConfig::defaults()));
        config += std::move(file);
        auto loader = x1c_loader(false);
        const double system_cost = loader->filaments.find_preset(X1C_PLA, false)->config.option<ConfigOptionFloats>("filament_cost")->values[0];
        REQUIRE(config.option<ConfigOptionFloats>("filament_cost")->values[0] != Approx(system_cost));
        loader->load_config_model("prices.3mf", std::move(config), Semver(), &file_keys);
        CHECK(slot_config(*loader, 0).option<ConfigOptionFloats>("filament_cost")->values[0] == Approx(system_cost));
        CHECK(loader->project_value_resets().empty());
    }
}

// The owner's file: an H2D project, a script turned side scrape on, line ironing off and set the
// filaments' pre-cool temperature and ramming travel time, without naming them.
TEST_CASE("H2D script project: the prime tower and filament values are reported, kept, and stay kept after a save",
          "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    auto h2d_loader = [] {
        auto bundle = bbl_bundle();
        select_machine(*bundle, H2D, H2D_PROC, H2D_PLA);
        return bundle;
    };
    DynamicPrintConfig project = h2d_loader()->full_config_secure();

    // An unchanged H2D project read without the fingerprint reports nothing (no per-variant noise).
    {
        DynamicPrintConfig plain = project;
        plain.erase("profile_vendor_versions");
        auto loader = h2d_loader();
        loader->load_config_model("plain.3mf", std::move(plain));
        for (const PresetBundle::ProjectValueReset &reset : loader->project_value_resets()) {
            UNSCOPED_INFO(reset.preset_name << " slot " << reset.filament_slot << ": " << boost::algorithm::join(reset.keys, ", "));
            for (size_t i = 0; i < reset.keys.size() && i < 4; ++i)
                UNSCOPED_INFO("  " << reset.keys[i] << " project " << project.opt_serialize(reset.keys[i]) << " now "
                                   << (reset.filament_slot >= 0 ? slot_config(*loader, size_t(reset.filament_slot)).opt_serialize(reset.keys[i]) : std::string()));
        }
        CHECK(loader->project_value_resets().empty());
    }

    REQUIRE(opt_string(project, "prime_tower_side_scrape") == "0");
    REQUIRE(opt_string(project, "prime_tower_line_ironing") == "1");
    project.set_deserialize_strict({ { "prime_tower_side_scrape", "1" }, { "prime_tower_side_scrape_face", "left_right" },
                                     { "prime_tower_line_ironing", "0" } });
    for (int &t : project.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values)
        t = 220;
    for (double &t : project.option<ConfigOptionFloatsNullable>("filament_ramming_travel_time")->values)
        t = 8.;
    project.erase("profile_vendor_versions");

    auto check_kept = [](PresetBundle &bundle, const std::string &where) {
        INFO(where);
        const DynamicPrintConfig &process = bundle.prints.get_edited_preset().config;
        CHECK(opt_string(process, "prime_tower_side_scrape") == "1");
        CHECK(opt_string(process, "prime_tower_side_scrape_face") == "left_right");
        CHECK(opt_string(process, "prime_tower_line_ironing") == "0");
        for (size_t slot = 0; slot < 2; ++slot) {
            INFO("filament slot " << slot);
            CHECK(slot_config(bundle, slot).option<ConfigOptionInts>("filament_pre_cooling_temperature")->values[0] == 220);
            CHECK(slot_config(bundle, slot).option<ConfigOptionFloatsNullable>("filament_ramming_travel_time")->values[0] == Approx(8.));
        }
    };

    auto loader = h2d_loader();
    loader->load_config_model("arm_E.3mf", DynamicPrintConfig(project));
    CHECK(opt_string(loader->prints.get_edited_preset().config, "prime_tower_side_scrape") == "0");
    const PresetBundle::ProjectValueReset *print = find_reset(*loader, Preset::TYPE_PRINT);
    REQUIRE(print != nullptr);
    CHECK(has_key(print->keys, "prime_tower_side_scrape"));
    CHECK(has_key(print->keys, "prime_tower_side_scrape_face"));
    CHECK(has_key(print->keys, "prime_tower_line_ironing"));
    for (int slot = 0; slot < 2; ++slot) {
        INFO("filament slot " << slot);
        const PresetBundle::ProjectValueReset *filament = find_reset(*loader, Preset::TYPE_FILAMENT, slot);
        REQUIRE(filament != nullptr);
        CHECK(has_key(filament->keys, "filament_pre_cooling_temperature"));
        CHECK(has_key(filament->keys, "filament_ramming_travel_time"));
    }

    REQUIRE(loader->keep_project_values());
    check_kept(*loader, "after Keep project values");
    CHECK(loader->prints.get_edited_preset().is_dirty);

    DynamicPrintConfig saved = loader->full_config_secure();
    REQUIRE(saved.has("profile_vendor_versions"));
    auto next = h2d_loader();
    next->load_config_model("arm_E_saved.3mf", std::move(saved));
    CHECK(next->project_value_resets().empty());
    check_kept(*next, "saved and opened again");
}

// An Edge project read with its fingerprint loads exactly as without it: the values the app composes into
// the file (project-wide colours, a tool's own process in the per-nozzle slots) are not taken for edits.
TEST_CASE("An unedited mixed-nozzle project loads the same with and without its profile fingerprint",
          "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    auto h2d_loader = [] {
        auto bundle = bbl_bundle();
        select_machine(*bundle, H2D, H2D_PROC, H2D_PLA);
        return bundle;
    };
    DynamicPrintConfig project;
    {
        auto bundle = h2d_loader();
        REQUIRE(bundle->set_nozzle_diameter_override({ 0.8, 0.4 }));
        REQUIRE(bundle->set_nozzle_process(0, "0.40mm Standard @BBL H2D 0.8 nozzle"));
        project = bundle->full_config_secure();
    }
    REQUIRE(project.opt_bool("process_extruder_values"));

    auto with = h2d_loader();
    with->load_config_model("mixed.3mf", DynamicPrintConfig(project));
    DynamicPrintConfig without_fingerprint = project;
    without_fingerprint.erase("profile_vendor_versions");
    auto without = h2d_loader();
    without->load_config_model("mixed.3mf", std::move(without_fingerprint));

    for (PresetBundle *bundle : { with.get(), without.get() })
        for (const PresetBundle::ProjectValueReset &reset : bundle->project_value_resets())
            UNSCOPED_INFO(reset.preset_name << ": " << boost::algorithm::join(reset.keys, ", "));
    CHECK(with->project_value_resets().empty());
    CHECK(without->project_value_resets().empty());

    auto same = [](const Preset &a, const Preset &b, const std::string &what) {
        INFO(what << ": " << a.name << " / " << b.name);
        CHECK(a.name == b.name);
        CHECK(a.is_dirty == b.is_dirty);
        const t_config_option_keys diff = a.config.diff(b.config);
        INFO("differs in " << boost::algorithm::join(diff, ", "));
        for (size_t i = 0; i < diff.size() && i < 6; ++i)
            UNSCOPED_INFO(diff[i] << ": " << a.config.opt_serialize(diff[i]) << " / " << b.config.opt_serialize(diff[i]));
        CHECK(diff.empty());
    };
    same(with->prints.get_edited_preset(), without->prints.get_edited_preset(), "process");
    same(with->printers.get_edited_preset(), without->printers.get_edited_preset(), "printer");
    same(with->filaments.get_edited_preset(), without->filaments.get_edited_preset(), "filament");
    CHECK(with->filament_presets == without->filament_presets);
}

TEST_CASE("The profile fingerprint tells profile versions apart down to the last part", "[Preset][ProjectValues]")
{
    const auto a = Semver::parse("02.00.00.95");
    const auto b = Semver::parse("02.00.00.96");
    REQUIRE(bool(a));
    REQUIRE(bool(b));
    CHECK(a->to_string() != b->to_string());
    CHECK(a->to_string() == Semver::parse(a->to_string())->to_string());
}

TEST_CASE("Keep project values is refused after a printer switch, and forgotten on save", "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    DynamicPrintConfig project = script_project(false);
    project.erase("profile_vendor_versions");
    auto loader = x1c_loader(false);
    loader->load_config_model("script.3mf", DynamicPrintConfig(project));
    REQUIRE_FALSE(loader->project_value_resets().empty());
    REQUIRE(loader->can_keep_project_values());

    SECTION("another printer: the project's settings are not reloaded over it")
    {
        switch_printer(*loader, P1S);
        CHECK_FALSE(loader->can_keep_project_values());
        CHECK_FALSE(loader->keep_project_values());
        CHECK(loader->printers.get_selected_preset_name() == P1S);
    }
    SECTION("saved: nothing to keep")
    {
        loader->forget_project_value_resets();
        CHECK(loader->project_value_resets().empty());
        CHECK_FALSE(loader->keep_project_values());
    }
}

// arm_E: three slots on one user filament name with their own values (slot 1 pre-cool 220, the others 0).
TEST_CASE("Slots sharing a filament preset name keep their own values", "[Preset][Bundle][ProjectPreset][ProjectValues][slow]")
{
    const std::string USER_PETG = "PolyLite PETG @BBL H2D - Custom";
    int user_nozzle = 0;
    // The user preset differs from its system parent (nozzle temperature), so a slot pointed at the parent shows.
    auto loader = [&] {
        auto bundle = bbl_bundle();
        select_machine(*bundle, H2D, H2D_PROC, H2D_PLA);
        const Preset *sys = bundle->filaments.find_preset(H2D_PLA, false);
        REQUIRE(sys != nullptr);
        DynamicPrintConfig cfg = sys->config;
        cfg.option<ConfigOptionString>("inherits", true)->value = H2D_PLA;
        cfg.option<ConfigOptionStrings>("filament_settings_id", true)->values = { USER_PETG };
        for (int &t : cfg.option<ConfigOptionInts>("nozzle_temperature")->values)
            t += 7;
        user_nozzle = cfg.option<ConfigOptionInts>("nozzle_temperature")->values[0];
        Preset &user = bundle->filaments.load_preset(std::string(), USER_PETG, std::move(cfg), false);
        user.is_visible = true;
        bundle->update_compatible(PresetSelectCompatibleType::Never);
        return bundle;
    };
    auto make_project = [&](const std::string &filament) {
        auto bundle = loader();
        REQUIRE(bundle->filaments.select_preset_by_name(filament, true));
        bundle->set_num_filaments(3, std::vector<std::string>{ "#E01919", "#1943E0", "#19E043" });
        bundle->filament_presets = { filament, filament, filament };
        bundle->update_compatible(PresetSelectCompatibleType::Never);
        return bundle->full_config_secure();
    };
    const auto precool_of = [](const DynamicPrintConfig &config) { return config.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values[0]; };
    const auto nozzle_of  = [](const DynamicPrintConfig &config) { return config.option<ConfigOptionInts>("nozzle_temperature")->values[0]; };

    DynamicPrintConfig project = make_project(USER_PETG);
    REQUIRE(project.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values.size() == 3);
    const int unchanged = project.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values[1];
    REQUIRE(unchanged != 220);
    REQUIRE(unchanged != 230);
    auto with_precool = [&](DynamicPrintConfig config, std::vector<int> precool) {
        config.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values = std::move(precool);
        return config;
    };

    auto check_slots = [&](PresetBundle &bundle, const std::vector<int> &expected, const std::string &where) {
        INFO(where);
        for (const std::string &name : bundle.filament_presets)
            UNSCOPED_INFO("slot preset " << name);
        REQUIRE(bundle.filament_presets.size() == expected.size());
        for (size_t i = 0; i < expected.size(); ++i) {
            INFO("slot " << i + 1);
            CHECK(precool_of(slot_config(bundle, i)) == expected[i]);
            CHECK(nozzle_of(slot_config(bundle, i)) == user_nozzle);
        }
    };

    SECTION("profiles match: each slot comes up with its own value")
    {
        const std::vector<std::vector<int>> cases = { { 220, unchanged, 230 }, { 220, 220, unchanged }, { 220, unchanged, 220 }, { 220, unchanged, unchanged } };
        for (const std::vector<int> &precool : cases) {
            auto bundle = loader();
            bundle->load_config_model("arm_E.3mf", with_precool(project, precool));
            CHECK(bundle->project_value_resets().empty());
            check_slots(*bundle, precool, "opened");
        }
    }
    SECTION("all slots hold the same edited values")
    {
        auto bundle = loader();
        bundle->load_config_model("arm_E.3mf", with_precool(project, { 220, 220, 220 }));
        check_slots(*bundle, { 220, 220, 220 }, "opened");
    }
    SECTION("only slot 1 edited (arm_E): slots 2 and 3 keep the stored values")
    {
        auto bundle = loader();
        bundle->load_config_model("arm_E.3mf", with_precool(project, { 220, unchanged, unchanged }));
        check_slots(*bundle, { 220, unchanged, unchanged }, "opened");
        for (size_t i = 1; i < 3; ++i) {
            const Preset *preset = bundle->filaments.find_preset(bundle->filament_presets[i], false, true);
            REQUIRE(preset != nullptr);
            CHECK(bundle->filaments.get_preset_parent(*preset) != nullptr);
        }
        DynamicPrintConfig saved = bundle->full_config_secure();
        CHECK(saved.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values == std::vector<int>{ 220, unchanged, unchanged });
    }
    SECTION("no fingerprint: slots 1 and 3 reported, Keep gives each slot its own value back")
    {
        DynamicPrintConfig old = with_precool(project, { 220, unchanged, 230 });
        old.erase("profile_vendor_versions");
        auto bundle = loader();
        bundle->load_config_model("arm_E.3mf", DynamicPrintConfig(old));
        REQUIRE(find_reset(*bundle, Preset::TYPE_FILAMENT, 0) != nullptr);
        CHECK(has_key(find_reset(*bundle, Preset::TYPE_FILAMENT, 0)->keys, "filament_pre_cooling_temperature"));
        CHECK(find_reset(*bundle, Preset::TYPE_FILAMENT, 1) == nullptr);
        REQUIRE(find_reset(*bundle, Preset::TYPE_FILAMENT, 2) != nullptr);
        REQUIRE(bundle->keep_project_values());
        check_slots(*bundle, { 220, unchanged, 230 }, "after Keep");

        DynamicPrintConfig saved = bundle->full_config_secure();
        CHECK(saved.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values == std::vector<int>{ 220, unchanged, 230 });
        auto next = loader();
        next->load_config_model("arm_E_saved.3mf", std::move(saved));
        CHECK(next->project_value_resets().empty());
        check_slots(*next, { 220, unchanged, 230 }, "saved and opened again");
    }
    SECTION("system preset shared, only slot 1 edited: slot 2 gets a copy that still inherits the system preset")
    {
        DynamicPrintConfig sys_project = make_project(H2D_PLA);
        const int sys_precool = sys_project.option<ConfigOptionInts>("filament_pre_cooling_temperature")->values[1];
        REQUIRE(sys_precool != 220);
        auto bundle = loader();
        bundle->load_config_model("arm_E.3mf", with_precool(sys_project, { 220, sys_precool, sys_precool }));
        for (const std::string &name : bundle->filament_presets)
            UNSCOPED_INFO("slot preset " << name);
        CHECK(precool_of(slot_config(*bundle, 0)) == 220);
        for (size_t i = 1; i < 3; ++i) {
            INFO("slot " << i + 1);
            CHECK(precool_of(slot_config(*bundle, i)) == sys_precool);
            const Preset *preset = bundle->filaments.find_preset(bundle->filament_presets[i], false, true);
            REQUIRE(preset != nullptr);
            CHECK(bundle->filaments.get_preset_parent(*preset) != nullptr);
        }
    }
}

TEST_CASE("Keep project values still works after the app switched to the preferred printer", "[Preset][Bundle][ProjectPreset][ProjectValues]")
{
    DynamicPrintConfig project = script_project(false);
    project.erase("profile_vendor_versions");
    auto loader = x1c_loader(false);
    loader->load_config_model("script.3mf", DynamicPrintConfig(project));
    REQUIRE(loader->project_values_printer() == X1C);
    switch_printer(*loader, P1S);
    loader->project_values_follow_printer_switch();
    CHECK(loader->can_keep_project_values());
    // The GUI selects the project's printer again first; the reload is allowed there too.
    switch_printer(*loader, X1C);
    REQUIRE(loader->keep_project_values());
    CHECK(loader->printers.get_selected_preset_name() == X1C);
    CHECK(loader->prints.get_edited_preset().config.opt_int("top_shell_layers") == 9);
}

// H2C flush fix PR 2: a project's flush_volumes_matrix as the GUI loader leaves it (PresetBundle::load_config_model,
// before update_multi_material_filament_presets() resizes it). Bambu Studio writes one 3 x 3 block per nozzle on a
// two-extruder printer; earlier versions read that as one 4 x 4 square and saved the scramble.
TEST_CASE("A project's flush matrix loads per its layout and a scrambled one is flagged", "[Preset][Bundle][FlushMatrixLoad]")
{
    DynamicPrintConfig project;
    {
        auto bundle = bbl_bundle();
        select_machine(*bundle, H2D, "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
        bundle->set_num_filaments(3, std::vector<std::string>{ "#E01919", "#1943E0", "#FFFFFF" });
        bundle->filament_presets = { "Bambu PLA Basic @BBL H2D", "Bambu PLA Basic @BBL H2D", "Bambu PLA Basic @BBL H2D" };
        bundle->update_compatible(PresetSelectCompatibleType::Never);
        project = bundle->full_config_secure();
    }
    REQUIRE(project.option<ConfigOptionStrings>("filament_colour")->values.size() == 3);
    REQUIRE(project.option<ConfigOptionFloats>("nozzle_diameter")->values.size() == 2);

    auto open_with_matrix = [&project](const std::vector<double> &matrix) {
        DynamicPrintConfig file = project;
        file.option<ConfigOptionFloats>("flush_volumes_matrix", true)->values = matrix;
        auto bundle = bbl_bundle();
        select_machine(*bundle, H2D, "0.20mm Standard @BBL H2D", "Bambu PLA Basic @BBL H2D");
        bundle->load_config_model("flush.3mf", std::move(file));
        return bundle;
    };
    auto matrix_of = [](const PresetBundle &bundle) { return bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values; };

    SECTION("Bambu's 2 x 3 x 3 list becomes one 3 x 3 with the larger value per pair")
    {
        // block 0 [from][to], then block 1
        const std::vector<double> list = { 0, 500, 120, 130, 0, 610, 140, 150, 0,
                                           0, 110, 520, 530, 0, 160, 540, 550, 0 };
        auto bundle = open_with_matrix(list);
        CHECK_FALSE(bundle->flush_matrix_needs_recalc());
        CHECK(matrix_of(*bundle) == std::vector<double>{ 0, 500, 520, 530, 0, 610, 540, 550, 0 });
    }
    SECTION("a clean 3 x 3 is untouched")
    {
        const std::vector<double> clean = { 0, 210, 220, 230, 0, 240, 250, 260, 0 };
        auto bundle = open_with_matrix(clean);
        CHECK_FALSE(bundle->flush_matrix_needs_recalc());
        CHECK(matrix_of(*bundle) == clean);
    }
    SECTION("the scramble of that list (read as one 4 x 4) is flagged for the recalculation, values as they were")
    {
        const std::vector<double> scrambled = { 0, 500, 120, 0, 0, 610, 0, 110, 520 }; // non-zero diagonal 0 / 0 / 520
        auto bundle = open_with_matrix(scrambled);
        CHECK(bundle->flush_matrix_needs_recalc());
        CHECK(matrix_of(*bundle) == scrambled);
        // The flag belongs to that load only.
        bundle->load_config_model("flush2.3mf", DynamicPrintConfig(project));
        CHECK_FALSE(bundle->flush_matrix_needs_recalc());
    }
}
