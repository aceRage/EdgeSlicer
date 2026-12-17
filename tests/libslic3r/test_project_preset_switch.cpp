#include <catch2/catch.hpp>

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/UntrustedInput.hpp"
#include "libslic3r/Utils.hpp"

#include <algorithm>
#include <boost/filesystem.hpp>
#include <fstream>
#include <optional>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// A project 3MF carries its own "Project-inside presets". PresetBundle::load_config_file_config
// splits the project's cummulative config into one filament preset per slot, and the printer
// binding is dropped on the way: clear_compatible_printers() wipes "compatible_printers" up front
// and the scatter loop skips that key (it is a list of printer names, not a per-filament vector).
// is_compatible_with_printer() reads an empty binding as "fits every printer", so such a preset
// stayed selected after switching to a machine it was never made for.
//
// load_external_preset repairs this by accident whenever the preset's "inherits" names an
// installed profile -- it copies every key the project did not explicitly change back from the
// parent, "compatible_printers" included. What is left unrepaired, and is what the bug report
// shows, is a project naming a profile this install does not have and with no inherits to fall
// back on: the preset then claims compatibility with everything.

namespace {

const std::string P1S_PRINTER = "Bambu Lab P1S 0.4 nozzle";
const std::string H2C_PRINTER = "Bambu Lab H2C 0.4 nozzle";
const std::string P1S_MATTE   = "Bambu PLA Matte @BBL X1C";   // the profile that covers the P1S
const std::string H2C_MATTE   = "Bambu PLA Matte @BBL H2C";
const std::string H2C_BASIC   = "Bambu PLA Basic @BBL H2C";

Preset &add_printer(PresetBundle &bundle, const std::string &name, const std::string &default_filament)
{
    DynamicPrintConfig cfg = bundle.printers.default_preset().config;
    cfg.option<ConfigOptionString>("printer_settings_id", true)->value = name;
    cfg.option<ConfigOptionString>("printer_model", true)->value = name;
    cfg.option<ConfigOptionString>("printer_variant", true)->value = "0.4";
    cfg.option<ConfigOptionString>("default_print_profile", true)->value = "";
    cfg.option<ConfigOptionStrings>("default_filament_profile", true)->values = { default_filament };
    Preset &printer = bundle.printers.load_preset(std::string(), name, std::move(cfg), false);
    printer.is_system = true;
    printer.is_visible = true;
    return printer;
}

// A vendor filament preset bound to one printer through compatible_printers, the way the BBL
// profiles under resources/profiles/BBL/filament are written -- they use the explicit list, not
// compatible_printers_condition. The alias is the name stem before '@', as the bundle loader
// derives it.
Preset &add_system_filament(PresetBundle &bundle, const std::string &name, const std::string &compatible_printer,
                            const std::string &alias)
{
    DynamicPrintConfig cfg = bundle.filaments.default_preset().config;
    cfg.option<ConfigOptionStrings>("filament_settings_id", true)->values = { name };
    cfg.option<ConfigOptionStrings>("compatible_printers", true)->values = { compatible_printer };
    cfg.option<ConfigOptionStrings>("filament_type", true)->values = { "PLA" };
    Preset &filament = bundle.filaments.load_preset(std::string(), name, std::move(cfg), false);
    filament.is_system = true;
    filament.is_visible = true;
    filament.alias = alias;
    return filament;
}

PresetBundle make_bundle()
{
    PresetBundle bundle;
    add_printer(bundle, P1S_PRINTER, P1S_MATTE);
    add_printer(bundle, H2C_PRINTER, H2C_BASIC);
    add_system_filament(bundle, P1S_MATTE, P1S_PRINTER, "Bambu PLA Matte");
    add_system_filament(bundle, H2C_MATTE, H2C_PRINTER, "Bambu PLA Matte");
    add_system_filament(bundle, H2C_BASIC, H2C_PRINTER, "Bambu PLA Basic");
    return bundle;
}

// Build what a project 3MF's Metadata/project_settings.config looks like for a P1S project with
// `num_filaments` slots, and load it the way Plater does.
void load_project(PresetBundle &bundle, const std::string &filament_name, const std::string &inherits,
                  size_t num_filaments)
{
    DynamicPrintConfig project;
    project.apply(FullPrintConfig::defaults());
    // Every per-filament vector carries one entry per slot, the way a real 3MF does.
    for (const std::string &key : bundle.filaments.default_preset().config.keys()) {
        ConfigOption *opt = project.option(key, false);
        if (opt != nullptr && !opt->is_scalar())
            static_cast<ConfigOptionVectorBase *>(opt)->resize(num_filaments);
    }
    project.option<ConfigOptionString>("printer_settings_id", true)->value = P1S_PRINTER;
    project.option<ConfigOptionString>("print_settings_id", true)->value = "";

    std::vector<std::string> filament_ids(num_filaments, filament_name);
    project.option<ConfigOptionStrings>("filament_settings_id", true)->values = filament_ids;
    project.option<ConfigOptionStrings>("filament_colour", true)->values.assign(num_filaments, "#FF8800");
    project.option<ConfigOptionStrings>("filament_type", true)->values.assign(num_filaments, "PLA");

    // [print, filament 0 .. n-1, printer]
    std::vector<std::string> inherits_group;
    inherits_group.push_back("");
    inherits_group.insert(inherits_group.end(), num_filaments, inherits);
    inherits_group.push_back(P1S_PRINTER);
    project.option<ConfigOptionStrings>("inherits_group", true)->values = inherits_group;

    // The project changed a filament value. load_external_preset resets every key NOT declared
    // here back to the parent's, so declaring it is what keeps the preset distinct.
    project.option<ConfigOptionInts>("nozzle_temperature", true)->values.assign(num_filaments, 231);
    std::vector<std::string> different;
    different.push_back("");
    different.insert(different.end(), num_filaments, "nozzle_temperature");
    different.push_back("");
    project.option<ConfigOptionStrings>("different_settings_to_system", true)->values = different;

    // A real project config states this, and the loader clears it before splitting the filaments.
    project.option<ConfigOptionStrings>("compatible_printers", true)->values = { P1S_PRINTER };

    bundle.load_config_model("project.3mf", std::move(project));
}

const Preset *find_project_filament(PresetBundle &bundle, std::string &name_out)
{
    for (const std::string &name : bundle.filament_presets) {
        const Preset *preset = bundle.filaments.find_preset(name, false);
        if (preset != nullptr && preset->is_project_embedded) {
            name_out = name;
            return preset;
        }
    }
    return nullptr;
}

} // namespace

// The reported case: the project names "Bambu PLA Matte @BBL P1S 0.4 nozzle" profiles, which this
// install does not have (it ships the "@BBL X1C" ones), and they were system presets in the
// install that saved the project, so there is no "inherits" either.
TEST_CASE("A project-inside filament with no binding of its own is bound to the project's printer",
          "[Preset][Bundle][ProjectPreset]")
{
    PresetBundle bundle = make_bundle();
    load_project(bundle, "Bambu PLA Matte @BBL P1S 0.4 nozzle", std::string(), 4);

    REQUIRE(bundle.filament_presets.size() == 4);
    std::string slot_name;
    const Preset *embedded = find_project_filament(bundle, slot_name);
    REQUIRE(embedded != nullptr);
    INFO("project-inside preset = " << slot_name);

    // Nothing in the project stated a binding, so the loader falls back to the project's printer.
    const auto *compatible = embedded->config.option<ConfigOptionStrings>("compatible_printers");
    REQUIRE(compatible != nullptr);
    CHECK(compatible->values == std::vector<std::string>{ P1S_PRINTER });

    SECTION("On the project's own printer it stays selected") {
        CHECK(bundle.filaments.find_preset(slot_name, false)->is_compatible);
        for (const std::string &name : bundle.filament_presets)
            CHECK(name == slot_name);
    }

    SECTION("Switching to a printer it was never made for deselects it in every slot") {
        bundle.printers.select_preset_by_name(H2C_PRINTER, true);
        bundle.update_compatible(PresetSelectCompatibleType::Always);

        CHECK_FALSE(bundle.filaments.find_preset(slot_name, false)->is_compatible);
        for (size_t idx = 0; idx < bundle.filament_presets.size(); ++idx) {
            INFO("filament slot " << idx);
            CHECK(bundle.filament_presets[idx] != slot_name);
            const Preset *chosen = bundle.filaments.find_preset(bundle.filament_presets[idx], false);
            REQUIRE(chosen != nullptr);
            CHECK(chosen->is_compatible);
        }
        // Deselected, never deleted: the project keeps its presets.
        CHECK(bundle.filaments.find_preset(slot_name, false) != nullptr);
    }

    SECTION("Switching back makes it usable again") {
        bundle.printers.select_preset_by_name(H2C_PRINTER, true);
        bundle.update_compatible(PresetSelectCompatibleType::Always);
        bundle.printers.select_preset_by_name(P1S_PRINTER, true);
        bundle.update_compatible(PresetSelectCompatibleType::Always);

        CHECK(bundle.filaments.find_preset(slot_name, false)->is_compatible);
    }
}

TEST_CASE("A single-slot project keeps its filament bound to the project's printer",
          "[Preset][Bundle][ProjectPreset]")
{
    PresetBundle bundle = make_bundle();
    load_project(bundle, "Bambu PLA Matte @BBL P1S 0.4 nozzle", std::string(), 1);

    REQUIRE(!bundle.filament_presets.empty());
    const std::string loaded_name = bundle.filament_presets.front();
    const Preset *loaded = bundle.filaments.find_preset(loaded_name, false);
    REQUIRE(loaded != nullptr);
    INFO("single-slot filament = " << loaded_name);

    // Bound to the printer the project was saved with, so it is usable there ...
    const auto *compatible = loaded->config.option<ConfigOptionStrings>("compatible_printers");
    REQUIRE(compatible != nullptr);
    CHECK(compatible->values == std::vector<std::string>{ P1S_PRINTER });
    CHECK(loaded->is_compatible);

    bundle.printers.select_preset_by_name(H2C_PRINTER, true);
    bundle.update_compatible(PresetSelectCompatibleType::Always);

    // ... and not on the H2C. Without the binding it would claim to fit this printer too and stay put.
    CHECK_FALSE(bundle.filaments.find_preset(loaded_name, false)->is_compatible);
    CHECK(bundle.filament_presets.front() != loaded_name);
    const Preset *chosen = bundle.filaments.find_preset(bundle.filament_presets.front(), false);
    REQUIRE(chosen != nullptr);
    CHECK(chosen->is_compatible);
}

// When the project does name a parent this install has, load_external_preset already copies the
// parent's compatible_printers back, so the binding was never lost. The replacement should then
// land on the same filament family rather than on the printer's generic default, which is what
// the alias lookup through "inherits" in PresetBundle::update_compatible is for.
TEST_CASE("A project-inside filament that inherits an installed profile follows that profile",
          "[Preset][Bundle][ProjectPreset]")
{
    PresetBundle bundle = make_bundle();
    load_project(bundle, "Bambu PLA Matte @BBL P1S 0.4 nozzle", P1S_MATTE, 2);

    std::string slot_name;
    const Preset *embedded = find_project_filament(bundle, slot_name);
    REQUIRE(embedded != nullptr);
    // Inherited from the parent, not from the project-printer fallback.
    CHECK(embedded->config.option<ConfigOptionStrings>("compatible_printers")->values
          == std::vector<std::string>{ P1S_PRINTER });

    bundle.printers.select_preset_by_name(H2C_PRINTER, true);
    bundle.update_compatible(PresetSelectCompatibleType::Always);

    CHECK_FALSE(bundle.filaments.find_preset(slot_name, false)->is_compatible);
    for (size_t idx = 0; idx < bundle.filament_presets.size(); ++idx) {
        INFO("filament slot " << idx);
        CHECK(bundle.filament_presets[idx] != slot_name);
        // The parent's alias ("Bambu PLA Matte") wins over the H2C's default filament.
        CHECK(bundle.filament_presets[idx] == H2C_MATTE);
    }
}

TEST_CASE("A project filament that states its own printers keeps deciding for itself",
          "[Preset][Bundle][ProjectPreset]")
{
    PresetBundle bundle = make_bundle();
    load_project(bundle, "Bambu PLA Matte @BBL P1S 0.4 nozzle", std::string(), 2);

    std::string slot_name;
    REQUIRE(find_project_filament(bundle, slot_name) != nullptr);

    // Re-point it at the H2C by hand: the fallback must not override an explicit binding.
    Preset *embedded = bundle.filaments.find_preset(slot_name, false);
    embedded->config.option<ConfigOptionStrings>("compatible_printers", true)->values = { H2C_PRINTER };

    bundle.printers.select_preset_by_name(H2C_PRINTER, true);
    bundle.update_compatible(PresetSelectCompatibleType::Always);

    CHECK(bundle.filaments.find_preset(slot_name, false)->is_compatible);
}

// Orca #16331: a multi-toolhead project saved without filament_self_index (the config is loaded
// over the full defaults, so the key arrives as the one-entry default) must still load every
// filament. Upstream fixed this in its per-variant loader; ours has no filament_self_index
// plumbing in load_config_file_config, so this is a regression test, not a fix.
TEST_CASE("A multi-toolhead project saved without filament self indices loads every filament",
          "[Preset][Bundle][ProjectPreset]")
{
    const std::vector<std::string> colors = { "#FF0000", "#000000", "#FFFFFF", "#FFFF00" };
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.opt<ConfigOptionStrings>("filament_colour")->values = colors;
    config.opt<ConfigOptionFloats>("nozzle_diameter")->values = std::vector<double>(colors.size(), 0.4);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    // What an old project reads back as: the key absent from the file leaves the default entry.
    REQUIRE(config.opt<ConfigOptionInts>("filament_self_index")->values == std::vector<int>{ 1 });
    Preset::normalize(config);

    PresetBundle bundle;
    REQUIRE_NOTHROW(bundle.load_config_model("test.3mf", std::move(config)));
    CHECK(bundle.filament_presets.size() == colors.size());
    CHECK(bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values == colors);
}

// The same for a Snapmaker U1 project: four toolheads, four filaments of different types, saved
// by a build that wrote no filament_self_index / filament_extruder_variant.
TEST_CASE("A four-filament U1 project without filament self indices keeps each filament slot",
          "[Preset][Bundle][ProjectPreset]")
{
    const std::vector<std::string> colors = { "#FF0000", "#00FF00", "#0000FF", "#FFFF00" };
    const std::vector<std::string> types  = { "PLA", "PETG", "ABS", "TPU" };
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.opt<ConfigOptionStrings>("filament_colour")->values = colors;
    config.opt<ConfigOptionStrings>("filament_type")->values   = types;
    config.opt<ConfigOptionFloats>("nozzle_diameter")->values  = std::vector<double>(colors.size(), 0.4);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    config.erase("filament_self_index");
    Preset::normalize(config);

    PresetBundle bundle;
    REQUIRE_NOTHROW(bundle.load_config_model("u1_project.3mf", std::move(config)));
    REQUIRE(bundle.filament_presets.size() == colors.size());
    REQUIRE(bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values == colors);
    for (size_t i = 0; i < colors.size(); ++i) {
        INFO("filament slot " << i);
        const Preset *preset = bundle.filaments.find_preset(bundle.filament_presets[i], false);
        REQUIRE(preset != nullptr);
        CHECK(preset->config.opt_string("filament_type", 0u) == types[i]);
    }
}

namespace {

// Every per-filament list of the project must follow the filament count, or slicing fails on the
// flush matrix (OrcaSlicer #17330) and a later sync indexes past the end.
void check_filament_lists_sized(const PresetBundle &bundle, size_t count)
{
    INFO("filament count " << count);
    CHECK(bundle.filament_presets.size() == count);
    CHECK(bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values.size() == count);
    CHECK(bundle.project_config.opt<ConfigOptionStrings>("filament_multi_colors")->values.size() == count);
    CHECK(bundle.project_config.opt<ConfigOptionInts>("filament_colour_mode")->values.size() == count);
    CHECK(bundle.project_config.option<ConfigOptionEnumsGeneric>("filament_volume_type")->values.size() == count);
    CHECK(bundle.project_config.opt<ConfigOptionFloats>("flush_volumes_vector")->values.size() == 2 * count);
    CHECK(bundle.project_config.opt<ConfigOptionFloats>("flush_volumes_matrix")->values.size() == count * count);
}

} // namespace

// OrcaSlicer #17330: a two-colour project on a four-tool printer (Snapmaker U1). Upstream pads the
// filament list to one per tool and left the colour lists short; Edge keeps the project's own two
// filaments, so every list must stay at two, and the U1 sync (set_num_filaments, as
// Sidebar::sync_ams_list and the extruder-count change in Tab.cpp call it) must size them all.
TEST_CASE("A two-filament project on a four-tool U1 keeps every filament list sized",
          "[Preset][Bundle][ProjectPreset][Regression]")
{
    const size_t tool_count = 4;
    const std::vector<std::string> colors = { "#FF0000", "#00FF00" };
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.opt<ConfigOptionStrings>("filament_colour")->values = colors;
    config.opt<ConfigOptionFloats>("nozzle_diameter")->values  = std::vector<double>(tool_count, 0.4);
    config.option<ConfigOptionBool>("single_extruder_multi_material")->value = false;
    Preset::normalize(config);

    PresetBundle bundle;
    REQUIRE_NOTHROW(bundle.load_config_model("u1_two_colours.3mf", std::move(config)));
    check_filament_lists_sized(bundle, colors.size());
    CHECK(bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values == colors);

    SECTION("a sync that fills all four tools sizes every list to four and keeps the project's colours")
    {
        bundle.set_num_filaments(unsigned(tool_count), std::vector<std::string>{ "#0000FF", "#FFFF00" });
        check_filament_lists_sized(bundle, tool_count);
        const auto &now = bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values;
        CHECK(now == std::vector<std::string>{ "#FF0000", "#00FF00", "#0000FF", "#FFFF00" });
        const auto &matrix = bundle.project_config.opt<ConfigOptionFloats>("flush_volumes_matrix")->values;
        for (size_t i = 0; i < tool_count; ++i)
            CHECK(matrix[i * tool_count + i] == 0.);

        SECTION("and a sync back to two tools shrinks them again")
        {
            bundle.set_num_filaments(unsigned(colors.size()), std::string());
            check_filament_lists_sized(bundle, colors.size());
            CHECK(bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values == colors);
        }
    }

    SECTION("a sync with no new colours still fills the new slots")
    {
        bundle.set_num_filaments(unsigned(tool_count), std::vector<std::string>{});
        check_filament_lists_sized(bundle, tool_count);
        for (const std::string &color : bundle.project_config.opt<ConfigOptionStrings>("filament_colour")->values)
            CHECK_FALSE(color.empty());
    }
}

namespace {

DynamicPrintConfig sender_gcode_config(size_t filament_count)
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.opt<ConfigOptionFloats>("filament_diameter")->values.assign(filament_count, 1.75);
    config.opt<ConfigOptionStrings>("filament_colour")->values.assign(filament_count, "#FF0000");
    Preset::normalize(config);
    config.opt_string("print_settings_id", true)   = "Sender Process";
    config.opt_string("printer_settings_id", true) = "Sender Printer";
    std::vector<std::string> &filaments            = config.option<ConfigOptionStrings>("filament_settings_id", true)->values;
    for (size_t i = 0; i < filament_count; ++i)
        filaments.push_back("Sender Filament " + std::to_string(i + 1));
    return config;
}

size_t project_preset_count(const PresetBundle &bundle)
{
    size_t count = 0;
    for (const PresetCollection *presets : {&bundle.prints, &bundle.filaments, static_cast<const PresetCollection *>(&bundle.printers)})
        count += std::count_if(presets->begin(), presets->end(), [](const Preset &preset) { return preset.is_project_embedded; });
    return count;
}

size_t files_under(const boost::filesystem::path &dir)
{
    size_t count = 0;
    if (!boost::filesystem::exists(dir))
        return 0;
    for (const boost::filesystem::directory_entry &entry : boost::filesystem::recursive_directory_iterator(dir))
        count += boost::filesystem::is_regular_file(entry.path()) ? 1 : 0;
    return count;
}

Preset &add_inmemory_print(PresetBundle &bundle, const std::string &name)
{
    DynamicPrintConfig cfg = bundle.prints.default_preset().config;
    cfg.option<ConfigOptionString>("print_settings_id", true)->value = name;
    Preset &preset = bundle.prints.load_preset(std::string(), name, std::move(cfg), false);
    preset.is_visible = true;
    return preset;
}

struct ScopedDataDir
{
    explicit ScopedDataDir(const std::string &next) : prev(data_dir()) { set_data_dir(next); }
    ~ScopedDataDir() { set_data_dir(prev); }
    std::string prev;
};

} // namespace

TEST_CASE("Presets a G-code names but the receiver lacks load as temporary project presets", "[Preset][Bundle]")
{
    // A G-code's settings select presets the way a .gcode.3mf's do, without adding to the user's library.
    const std::string source = GENERATE(std::string("part.gcode"), std::string("part.gcode.3mf"));
    INFO("source=" << source);
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("edge_gcode_presets_%%%%%%%%");
    boost::filesystem::create_directories(dir);
    ScopedDataDir data(dir.string());
    PresetBundle  bundle;
    bundle.update_user_presets_directory(DEFAULT_USER_FOLDER_NAME);

    bundle.load_config_model(source, sender_gcode_config(1));

    for (const PresetCollection *presets : std::initializer_list<const PresetCollection *>{&bundle.prints, &bundle.filaments, &bundle.printers}) {
        INFO(presets->get_selected_preset_name());
        CHECK(presets->get_selected_preset().is_project_embedded);
    }
    CHECK(files_under(dir) == 0);

    bundle.reset_project_embedded_presets();
    CHECK(project_preset_count(bundle) == 0);
    boost::system::error_code ec;
    boost::filesystem::remove_all(dir, ec);
}

TEST_CASE("Restoring a selection undoes a G-code settings import", "[Preset][Bundle]")
{
    PresetBundle bundle;
    add_inmemory_print(bundle, "My Process");
    add_inmemory_print(bundle, "Sender Process");
    bundle.prints.find_preset("Sender Process", false, true)->is_visible = false;
    REQUIRE(bundle.prints.select_preset_by_name("My Process", true));
    bundle.prints.get_edited_preset().config.opt_float("layer_height") = 0.12;
    bundle.prints.update_dirty();
    bundle.prints.update_saved_preset_from_current_preset();
    REQUIRE(bundle.prints.get_edited_preset().is_dirty);
    REQUIRE_FALSE(bundle.prints.saved_is_dirty());

    const std::string                    printer_before   = bundle.printers.get_selected_preset_name();
    const std::vector<std::string>       filaments_before = bundle.filament_presets;
    const DynamicPrintConfig             project_before   = bundle.project_config;
    const std::optional<PresetBundle::Selection> previous = bundle.selection();
    REQUIRE(previous);

    bundle.load_config_model("part.gcode", sender_gcode_config(1));
    REQUIRE(bundle.prints.get_selected_preset_name() == "Sender Process");

    bundle.restore_selection(*previous);

    CHECK(bundle.prints.get_selected_preset_name() == "My Process");
    CHECK_THAT(bundle.prints.get_edited_preset().config.opt_float("layer_height"), WithinAbs(0.12, 1e-9));
    CHECK(bundle.prints.get_edited_preset().is_dirty);
    CHECK_FALSE(bundle.prints.saved_is_dirty());
    CHECK_FALSE(bundle.prints.find_preset("Sender Process", false, true)->is_visible);
    CHECK(bundle.printers.get_selected_preset_name() == printer_before);
    CHECK_FALSE(bundle.printers.saved_is_dirty());
    CHECK(bundle.filament_presets == filaments_before);
    CHECK(bundle.project_config == project_before);
    CHECK(project_preset_count(bundle) == 0);
}

TEST_CASE("A selection is not taken while project presets are loaded", "[Preset][Bundle]")
{
    PresetBundle bundle;
    bundle.load_config_model("project.3mf", sender_gcode_config(1));
    REQUIRE(project_preset_count(bundle) > 0);

    CHECK_FALSE(bundle.selection());
}

TEST_CASE("Selections reach the app config only while no export blocker lives", "[Preset][Bundle]")
{
    PresetBundle bundle;
    AppConfig    app_config;
    {
        PresetBundle::SelectionExportBlocker blocker(bundle);
        bundle.export_selections(app_config);
        CHECK(app_config.get("presets", PRESET_PRINTER_NAME).empty());
    }
    bundle.export_selections(app_config);
    CHECK(app_config.get("presets", PRESET_PRINTER_NAME) == bundle.printers.get_selected_preset_name());
}

TEST_CASE("An empty choice list in a G-code's settings keeps the value it had before the file was read", "[Preset][Bundle]")
{
    const DynamicPrintConfig block = DynamicPrintConfig::full_print_config();
    const boost::filesystem::path file = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path("edge_gcode_empty_enum_%%%%%%%%.gcode");
    {
        std::ofstream os(file.string());
        os << "; generated by OrcaSlicer\n; CONFIG_BLOCK_START\n";
        for (const std::string &key : block.keys())
            if (key != "nozzle_volume_type" && key != "filament_multi_colors")
                os << "; " << key << " = " << block.opt_serialize(key) << '\n';
        os << "; nozzle_volume_type = \n; filament_multi_colors = \n; CONFIG_BLOCK_END\n";
        REQUIRE(os.good());
    }

    PresetBundle bundle;
    bundle.project_config.set_deserialize_strict("nozzle_volume_type", "High Flow");
    bundle.project_config.option<ConfigOptionStrings>("filament_multi_colors", true)->values = { "#FF0000 #0000FF" };
    ConfigSubstitutions      substitutions;
    const DynamicPrintConfig config = bundle.config_from_gcode(file.string(), ForwardCompatibilitySubstitutionRule::Enable, substitutions);

    CHECK(config.opt_serialize("nozzle_volume_type") == "High Flow");
    // An empty text list is the file's own value and is not replaced by the bundle's. Edge's Preset::normalize pads
    // the per-filament list to one (empty) entry for the one filament, so it is not literally empty here.
    const std::vector<std::string> &multi_colors = config.option<ConfigOptionStrings>("filament_multi_colors")->values;
    REQUIRE(multi_colors.size() == 1);
    CHECK(multi_colors.front().empty());
    boost::system::error_code ec;
    boost::filesystem::remove(file, ec);
}

namespace {

// A G-code with the given settings as its config block, as the slicer writes it.
std::string write_gcode_with_block(const DynamicPrintConfig &block, const char *tag)
{
    const boost::filesystem::path file = boost::filesystem::temp_directory_path() /
        boost::filesystem::unique_path(std::string(tag) + "_%%%%%%%%.gcode");
    std::ofstream os(file.string());
    os << "; generated by OrcaSlicer\n; CONFIG_BLOCK_START\n";
    for (const std::string &key : block.keys())
        os << "; " << key << " = " << block.opt_serialize(key) << '\n';
    os << "; CONFIG_BLOCK_END\n";
    REQUIRE(os.good());
    return file.string();
}

// What the GUI installs as PresetBundle::untrusted_config_filter, minus the dialog: the rules
// of UntrustedSettingsGuard applied with none of the user's own presets to vouch for a script.
void strip_untrusted(const std::string &, DynamicPrintConfig &config)
{
    const untrusted::TrustedValues none{};
    untrusted::neutralize_settings(config, untrusted::find_untrusted_settings(config, "project settings", none), nullptr);
}

} // namespace

TEST_CASE("A post_process line in a G-code's settings is dropped", "[Preset][Bundle][Untrusted]")
{
    DynamicPrintConfig block = DynamicPrintConfig::full_print_config();
    block.option<ConfigOptionStrings>("post_process", true)->values = { "calc.exe --from-a-gcode-header" };
    const std::string file   = write_gcode_with_block(block, "edge_gcode_post_process");
    ConfigSubstitutions substitutions;

    SECTION("a bundle with the filter installed (the GUI) opens the file without the script")
    {
        PresetBundle bundle;
        bundle.untrusted_config_filter = strip_untrusted;
        const DynamicPrintConfig config = bundle.config_from_gcode(file, ForwardCompatibilitySubstitutionRule::Enable, substitutions);
        CHECK(config.option<ConfigOptionStrings>("post_process")->values.empty());

        // And so no preset made from it carries the script to the next slice or export.
        bundle.load_config_model(file, DynamicPrintConfig(config));
        CHECK(bundle.prints.get_edited_preset().config.option<ConfigOptionStrings>("post_process")->values.empty());
    }

    SECTION("the file really holds the script, so the filter is what removes it")
    {
        PresetBundle bundle;   // no filter: the CLI and the tests
        const DynamicPrintConfig config = bundle.config_from_gcode(file, ForwardCompatibilitySubstitutionRule::Enable, substitutions);
        REQUIRE(config.option<ConfigOptionStrings>("post_process")->values.size() == 1);
        CHECK(config.option<ConfigOptionStrings>("post_process")->values.front() == "calc.exe --from-a-gcode-header");
    }

    boost::system::error_code ec;
    boost::filesystem::remove(file, ec);
}

TEST_CASE("A G-code's flush multipliers are loaded as the file holds them", "[Preset][Bundle]")
{
    // Edge's block holds the plain flush_volumes_matrix next to the multiplier the slice applied to it
    // (GCode.cpp multiplies when it uses the matrix), so neither may be reset on the way in.
    DynamicPrintConfig block = DynamicPrintConfig::full_print_config();
    block.opt<ConfigOptionFloat>("flush_multiplier")->value = 0.5;
    block.opt<ConfigOptionFloats>("flush_multiplier_fast")->values = { 0.7 };
    const std::string file = write_gcode_with_block(block, "edge_gcode_flush");

    PresetBundle        bundle;
    ConfigSubstitutions substitutions;
    const DynamicPrintConfig config = bundle.config_from_gcode(file, ForwardCompatibilitySubstitutionRule::Enable, substitutions);

    CHECK_THAT(config.opt_float("flush_multiplier"), WithinAbs(0.5, 1e-9));
    REQUIRE(config.option<ConfigOptionFloats>("flush_multiplier_fast")->values.size() == 1);
    CHECK_THAT(config.option<ConfigOptionFloats>("flush_multiplier_fast")->values.front(), WithinAbs(0.7, 1e-9));
    CHECK(config.option<ConfigOptionFloats>("flush_volumes_matrix")->values == block.option<ConfigOptionFloats>("flush_volumes_matrix")->values);

    // Loading it into the presets keeps the multiplier too.
    bundle.load_config_model(file, DynamicPrintConfig(config));
    CHECK_THAT(bundle.project_config.opt_float("flush_multiplier"), WithinAbs(0.5, 1e-9));

    boost::system::error_code ec;
    boost::filesystem::remove(file, ec);
}

TEST_CASE("A G-code's filament lists are sized to its filaments when its settings are loaded", "[Preset][Bundle]")
{
    for (const size_t count : { size_t(1), size_t(2), size_t(3) }) {
        DYNAMIC_SECTION(count << " filaments")
        {
            const std::string file = write_gcode_with_block(sender_gcode_config(count), "edge_gcode_lists");
            PresetBundle        bundle;
            ConfigSubstitutions substitutions;
            bundle.load_config_model(file, bundle.config_from_gcode(file, ForwardCompatibilitySubstitutionRule::Enable, substitutions));

            CHECK(bundle.filament_presets.size() == count);
            CHECK(bundle.project_config.option<ConfigOptionStrings>("filament_colour")->values.size() == count);
            CHECK(bundle.project_config.option<ConfigOptionEnumsGeneric>("filament_volume_type")->values.size() == count);
            CHECK(bundle.project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values.size() == count * count);

            boost::system::error_code ec;
            boost::filesystem::remove(file, ec);
        }
    }
}

// Port of OrcaSlicer #15830: new_project() at startup skips the preset reload, because the presets
// were just loaded. Edge adaptation: our restore handler also starts a new project after
// recreate_GUI(), when a project's embedded presets may still be loaded. Plater::priv::reset()
// asks has_project_embedded_presets() and reloads the tabs anyway in that case.
TEST_CASE("has_project_embedded_presets reports a project's own presets until they are reset",
          "[Preset][Bundle][ProjectPreset][StartupReload]")
{
    PresetBundle bundle = make_bundle();
    CHECK_FALSE(bundle.has_project_embedded_presets());

    load_project(bundle, "Bambu PLA Matte @BBL P1S 0.4 nozzle", P1S_MATTE, 2);
    std::string slot_name;
    REQUIRE(find_project_filament(bundle, slot_name) != nullptr);
    CHECK(bundle.has_project_embedded_presets());

    bundle.reset_project_embedded_presets();
    CHECK_FALSE(bundle.has_project_embedded_presets());
    CHECK(find_project_filament(bundle, slot_name) == nullptr);
}

// Bambu Studio #12582: update_system_preset_setting_ids() routed every type to the printers, so a
// print or filament preset never received its setting id.
TEST_CASE("System preset setting ids reach the print, filament and printer collections", "[Preset][Bundle][Regression]")
{
    PresetBundle bundle;
    // Names, not references: a later load can move the presets.
    auto add = [](PresetCollection &presets, const std::string &name) {
        presets.load_preset(std::string(), name, DynamicPrintConfig(presets.default_preset().config), false).setting_id.clear();
    };
    add(bundle.prints, "W5C Print");
    add(bundle.filaments, "W5C Filament");
    add(bundle.printers, "W5C Printer");

    std::map<std::string, std::map<std::string, std::string>> system_presets = {
        { "W5C Print",    { { BBL_JSON_KEY_TYPE, PRESET_IOT_PRINT_TYPE },    { BBL_JSON_KEY_SETTING_ID, "GP-W5C" } } },
        { "W5C Filament", { { BBL_JSON_KEY_TYPE, PRESET_IOT_FILAMENT_TYPE }, { BBL_JSON_KEY_SETTING_ID, "GF-W5C" } } },
        { "W5C Printer",  { { BBL_JSON_KEY_TYPE, PRESET_IOT_PRINTER_TYPE },  { BBL_JSON_KEY_SETTING_ID, "GM-W5C" } } },
    };
    bundle.update_system_preset_setting_ids(system_presets);

    const Preset *print    = bundle.prints.find_preset("W5C Print", false, true);
    const Preset *filament = bundle.filaments.find_preset("W5C Filament", false, true);
    const Preset *printer  = bundle.printers.find_preset("W5C Printer", false, true);
    REQUIRE(print != nullptr);
    REQUIRE(filament != nullptr);
    REQUIRE(printer != nullptr);
    CHECK(print->setting_id == "GP-W5C");
    CHECK(filament->setting_id == "GF-W5C");
    CHECK(printer->setting_id == "GM-W5C");
}

// Owner report 2026-12-08: an H3C user opened a project last saved on a U1 with "Keep my printer"
// on. The project's process, a user preset saved for the U1 only, stayed selected on the H3C. A
// sliced export names the printer's system preset in print_compatible_printers when the process
// has no list (Bambu Connect needs one), and the loader drops a list that is only that name. A user
// process bound to that one printer saves exactly the same list, so its own binding was dropped
// too: the project's process then had no binding at all, which reads as "fits every printer".
namespace {

const std::string U1_PRINTER      = "Test U1 (0.4 nozzle)";
const std::string U1_PRINTER_COPY = "Test U1 (0.4 nozzle) - Copy";
const std::string H3C_PRINTER     = "Test H3C 0.4 nozzle";
const std::string X1C_PROCESS     = "0.12mm Fine @Test X1C";
const std::string H3C_PROCESS     = "0.20mm Standard @Test H3C";
const std::string U1_PROCESS      = "0.12 @U1 Medium - Fast";
const std::string ANY_PROCESS     = "0.12 Any printer";
const std::string ANY_FILAMENT    = "Test PLA";

Preset &add_test_printer(PresetBundle &bundle, const std::string &name, const std::string &inherits, const std::string &default_print)
{
    DynamicPrintConfig cfg = bundle.printers.default_preset().config;
    cfg.option<ConfigOptionString>("printer_settings_id", true)->value = name;
    cfg.option<ConfigOptionString>("printer_model", true)->value = inherits.empty() ? name : inherits;
    cfg.option<ConfigOptionString>("printer_variant", true)->value = "0.4";
    cfg.option<ConfigOptionString>("default_print_profile", true)->value = default_print;
    cfg.option<ConfigOptionStrings>("default_filament_profile", true)->values = { ANY_FILAMENT };
    cfg.option<ConfigOptionString>("inherits", true)->value = inherits;
    Preset &printer = bundle.printers.load_preset(std::string(), name, std::move(cfg), false);
    printer.is_system = inherits.empty();
    printer.is_visible = true;
    return printer;
}

Preset &add_test_process(PresetBundle &bundle, const std::string &name, const std::vector<std::string> &compatible,
                         const std::string &inherits, bool system)
{
    DynamicPrintConfig cfg = bundle.prints.default_preset().config;
    cfg.option<ConfigOptionString>("print_settings_id", true)->value = name;
    cfg.option<ConfigOptionStrings>("compatible_printers", true)->values = compatible;
    cfg.option<ConfigOptionString>("inherits", true)->value = inherits;
    cfg.opt_float("layer_height") = 0.12;
    Preset &process = bundle.prints.load_preset(std::string(), name, std::move(cfg), false);
    process.is_system = system;
    process.is_visible = true;
    return process;
}

PresetBundle make_u1_h3c_bundle()
{
    PresetBundle bundle;
    {
        DynamicPrintConfig cfg = bundle.filaments.default_preset().config;
        cfg.option<ConfigOptionStrings>("filament_settings_id", true)->values = { ANY_FILAMENT };
        cfg.option<ConfigOptionStrings>("filament_type", true)->values = { "PLA" };
        Preset &filament = bundle.filaments.load_preset(std::string(), ANY_FILAMENT, std::move(cfg), false);
        filament.is_system = true;
        filament.is_visible = true;
    }
    add_test_printer(bundle, U1_PRINTER, "", "");
    add_test_printer(bundle, U1_PRINTER_COPY, U1_PRINTER, "");
    add_test_printer(bundle, H3C_PRINTER, "", H3C_PROCESS);
    add_test_process(bundle, X1C_PROCESS, { "Test X1 Carbon 0.4 nozzle" }, "", true);
    add_test_process(bundle, H3C_PROCESS, { H3C_PRINTER }, "", true);
    // A user process made from another vendor's system process and saved for the U1 only.
    add_test_process(bundle, U1_PROCESS, { U1_PRINTER }, X1C_PROCESS, false);
    // A user process with no printer list of its own: it fits every printer.
    add_test_process(bundle, ANY_PROCESS, {}, X1C_PROCESS, false);
    return bundle;
}

// What a save writes: the selected presets, the process changed in the project (the starred name).
DynamicPrintConfig save_project(PresetBundle &bundle, const std::string &printer, const std::string &process, bool sliced)
{
    REQUIRE(bundle.printers.select_preset_by_name(printer, true));
    REQUIRE(bundle.prints.select_preset_by_name(process, true));
    REQUIRE(bundle.filaments.select_preset_by_name(ANY_FILAMENT, true));
    bundle.filament_presets = { ANY_FILAMENT };
    bundle.update_compatible(PresetSelectCompatibleType::Never);
    bundle.prints.get_edited_preset().config.opt_float("layer_height") = 0.14;
    bundle.prints.update_dirty();
    DynamicPrintConfig cfg = bundle.full_config();
    if (sliced)
        bundle.fill_print_compatible_printers_for_export(cfg);
    return cfg;
}

// Opening the project, then "Keep my printer" switching it to the H3C.
void open_then_switch_to_h3c(PresetBundle &bundle, DynamicPrintConfig &&project, PresetSelectCompatibleType select_other)
{
    // The app sits on the H3C before the open.
    REQUIRE(bundle.printers.select_preset_by_name(H3C_PRINTER, true));
    REQUIRE(bundle.prints.select_preset_by_name(H3C_PROCESS, true));
    bundle.update_compatible(PresetSelectCompatibleType::Never);
    bundle.load_config_model("project.3mf", std::move(project));
    bundle.printers.select_preset_by_name(H3C_PRINTER, true);
    bundle.update_compatible(select_other);
}

const std::vector<std::string> &edited_compatible_printers(PresetBundle &bundle)
{
    static const std::vector<std::string> none;
    const auto *opt = bundle.prints.get_edited_preset().config.option<ConfigOptionStrings>("compatible_printers");
    return opt != nullptr ? opt->values : none;
}

} // namespace

TEST_CASE("A project's process saved for one printer keeps that binding on open", "[Preset][Bundle][ProjectPreset][KeepPrinter]")
{
    const std::string project_printer = GENERATE(U1_PRINTER_COPY, U1_PRINTER);
    const bool        sliced          = GENERATE(false, true);
    CAPTURE(project_printer, sliced);
    PresetBundle bundle = make_u1_h3c_bundle();
    DynamicPrintConfig project = save_project(bundle, project_printer, U1_PROCESS, sliced);
    REQUIRE(project.option<ConfigOptionStrings>("print_compatible_printers") != nullptr);
    REQUIRE(project.option<ConfigOptionStrings>("print_compatible_printers")->values == std::vector<std::string>{ U1_PRINTER });

    SECTION("on the project's own printer the process is selected, modified and bound to the U1") {
        REQUIRE(bundle.printers.select_preset_by_name(H3C_PRINTER, true));
        REQUIRE(bundle.prints.select_preset_by_name(H3C_PROCESS, true));
        bundle.update_compatible(PresetSelectCompatibleType::Never);
        bundle.load_config_model("project.3mf", std::move(project));
        CHECK(bundle.printers.get_selected_preset_name() == project_printer);
        REQUIRE(bundle.prints.get_selected_preset_name() == U1_PROCESS);
        CHECK(bundle.prints.get_edited_preset().is_dirty);
        CHECK(edited_compatible_printers(bundle) == std::vector<std::string>{ U1_PRINTER });
        CHECK(bundle.prints.get_edited_preset().is_compatible);
    }

    SECTION("Keep my printer switching to the H3C replaces it (Always)") {
        open_then_switch_to_h3c(bundle, std::move(project), PresetSelectCompatibleType::Always);
        CHECK(bundle.prints.get_selected_preset_name() == H3C_PROCESS);
    }

    SECTION("Keep my printer switching to the H3C replaces it (show incompatible on: OnlyIfWasCompatible)") {
        open_then_switch_to_h3c(bundle, std::move(project), PresetSelectCompatibleType::OnlyIfWasCompatible);
        CHECK(bundle.prints.get_selected_preset_name() == H3C_PROCESS);
    }
}

TEST_CASE("A sliced export's printer name is still no binding for a process that has none", "[Preset][Bundle][ProjectPreset][BambuConnect]")
{
    PresetBundle bundle = make_u1_h3c_bundle();
    DynamicPrintConfig project = save_project(bundle, U1_PRINTER_COPY, ANY_PROCESS, true);
    // The export named the printer for Bambu Connect (e72103bdfa).
    REQUIRE(project.option<ConfigOptionStrings>("print_compatible_printers")->values == std::vector<std::string>{ U1_PRINTER });

    open_then_switch_to_h3c(bundle, std::move(project), PresetSelectCompatibleType::Always);
    CHECK(edited_compatible_printers(bundle).empty());
    CHECK(bundle.prints.get_selected_preset_name() == ANY_PROCESS);
}

TEST_CASE("A project preset saved for every printer stays selected on another printer", "[Preset][Bundle][ProjectPreset][KeepPrinter]")
{
    PresetBundle bundle = make_u1_h3c_bundle();
    const std::string project_process = "0.12 Project process";
    Preset &embedded = add_test_process(bundle, project_process, {}, X1C_PROCESS, false);
    embedded.is_project_embedded = true;
    const bool sliced = GENERATE(false, true);
    CAPTURE(sliced);
    DynamicPrintConfig project = save_project(bundle, U1_PRINTER_COPY, project_process, sliced);

    open_then_switch_to_h3c(bundle, std::move(project), PresetSelectCompatibleType::Always);
    CHECK(bundle.prints.get_selected_preset_name() == project_process);
    CHECK(edited_compatible_printers(bundle).empty());
}
