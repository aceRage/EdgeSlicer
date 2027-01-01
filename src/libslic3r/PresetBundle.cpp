#include <cassert>

#include "PresetBundle.hpp"
#include "AgentTestMode.hpp"
#include "InstanceLock.hpp"
#include "PlateBedTypes.hpp"
#include "PresetFlowVariant.hpp"
#include "StartupProfile.hpp"
#include "FilamentColorLibrary.hpp"
#include "PrintConfig.hpp"
#include "NozzleProcess.hpp"
#include "NozzleOverride.hpp"
#include "ProjectSwapGuard.hpp"
#include "ToolSlots.hpp"
#include "libslic3r.h"
#include "Utils.hpp"
#include "LocalesUtils.hpp"
#include "Model.hpp"
#include "format.hpp"
#include "common_func/common_func.hpp"

#include <algorithm>
#include <optional>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <atomic>
#include <thread>
#include <exception>
#include <filesystem>
#include <memory>
#include <set>
#include <fstream>
#include <tbb/parallel_for.h>
#include <tbb/blocked_range.h>
#include <unordered_map>
#include <unordered_set>
#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>
#include <boost/algorithm/clamp.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/split.hpp>
#include <boost/range/adaptor/transformed.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/locale.hpp>
#include <boost/log/trivial.hpp>
#include <miniz/miniz.h>
#include "miniz_extension.hpp"
#include "Time.hpp"
#include "Zipper.hpp"


// Store the print/filament/printer presets into a "presets" subdirectory of the Slic3rPE config dir.
// This breaks compatibility with the upstream Slic3r if the --datadir is used to switch between the two versions.
//#define SLIC3R_PROFILE_USE_PRESETS_SUBDIR

namespace Slic3r {

namespace {

std::vector<std::string> SplitPrinterSetting(const AppConfig &config, const std::string &printerName, const std::string &key)
{
    std::vector<std::string> values;
    const std::string setting = config.get_printer_setting(printerName, key);
    if (!setting.empty())
        boost::algorithm::split(values, setting, boost::algorithm::is_any_of(","));
    return values;
}

std::vector<FilamentColorMode> LoadFilamentColourModes(const AppConfig &config, const std::string &printerName)
{
    std::vector<FilamentColorMode> modes;
    const std::vector<std::string> modeValues = SplitPrinterSetting(config, printerName, "filament_colour_mode");
    modes.reserve(modeValues.size());
    for (const std::string &modeValue : modeValues)
    {
        const bool isGradient = modeValue == std::to_string(FilamentColorModeToConfig(FilamentColorMode::Gradient));
        modes.emplace_back(isGradient ? FilamentColorMode::Gradient : FilamentColorMode::Segment);
    }
    return modes;
}

std::vector<FilamentColor> BuildFilamentColors(const std::vector<std::string>& colors,
                                               const std::vector<std::string>& multiColors,
                                               const std::vector<FilamentColorMode>& modes, size_t targetCount)
{
    std::vector<FilamentColor> filamentColors;
    filamentColors.reserve(targetCount);

    for (size_t i = 0; i < targetCount; ++i)
    {
        const std::string fallbackColor = i < colors.size() && !colors[i].empty() ? colors[i] : "#26A69A";
        const std::string multiColor = i < multiColors.size() ? multiColors[i] : std::string();
        FilamentColorMode colorMode = FilamentColorMode::Segment;
        if (i < modes.size())
            colorMode = modes[i];
        filamentColors.emplace_back(FilamentColor::FromMultiColors(multiColor, colorMode, fallbackColor));
    }

    return filamentColors;
}

std::vector<FilamentColor> LoadFilamentColors(const AppConfig &config, const std::string &printerName, size_t targetCount)
{
    const std::vector<std::string> colors = SplitPrinterSetting(config, printerName, "filament_colors");
    const std::vector<std::string> multiColors = SplitPrinterSetting(config, printerName, "filament_multi_colors");
    const std::vector<FilamentColorMode> modes = LoadFilamentColourModes(config, printerName);
    return BuildFilamentColors(colors, multiColors, modes, targetCount);
}

void EnsureFilamentColorFieldsAligned(DynamicPrintConfig &config)
{
    ConfigOptionStrings *filamentColor = config.option<ConfigOptionStrings>("filament_colour");
    if (filamentColor == nullptr)
        return;

    const size_t targetCount = filamentColor->values.size();
    ConfigOptionStrings *multiColors = config.option<ConfigOptionStrings>("filament_multi_colors", true);
    ConfigOptionInts *modes = config.option<ConfigOptionInts>("filament_colour_mode", true);

    const size_t oldMultiCount = multiColors->values.size();
    multiColors->resize(targetCount);
    modes->resize(targetCount);
    // The visual-only multi-colour keys (split, angle, twist) follow the same slots.
    visual_only_resize_slots(config, targetCount);

    for (size_t i = 0; i < targetCount; ++i)
    {
        const FilamentColorMode colorMode = FilamentColorModeFromConfig(modes->values[i]);
        modes->values[i] = FilamentColorModeToConfig(colorMode);
        const bool singleOrEmptyMulti = multiColors->values[i].empty() ||
                                        multiColors->values[i].find('|') == std::string::npos;
        const bool shouldRefreshMulti = i >= oldMultiCount || multiColors->values[i].empty() ||
                                        (colorMode == FilamentColorMode::Segment && singleOrEmptyMulti);
        if (shouldRefreshMulti)
            multiColors->values[i] = filamentColor->values[i];
    }
}

void ApplyFilamentColors(DynamicPrintConfig &config, const std::vector<FilamentColor>& filamentColors)
{
    std::vector<std::string> colors;
    std::vector<std::string> multiColors;
    std::vector<int> modes;
    colors.reserve(filamentColors.size());
    multiColors.reserve(filamentColors.size());
    modes.reserve(filamentColors.size());

    for (const FilamentColor& color : filamentColors)
    {
        colors.emplace_back(color.PrimaryColor("#26A69A"));
        multiColors.emplace_back(color.ToMultiColorsString());
        modes.emplace_back(FilamentColorModeToConfig(color.NormalizedMode()));
    }

    config.option<ConfigOptionStrings>("filament_colour")->values = colors;
    config.option<ConfigOptionStrings>("filament_multi_colors", true)->values = multiColors;
    config.option<ConfigOptionInts>("filament_colour_mode", true)->values = modes;
    EnsureFilamentColorFieldsAligned(config);
}

void EraseStringOptionAt(DynamicPrintConfig &config, const std::string &key, size_t index)
{
    ConfigOptionStrings *option = config.option<ConfigOptionStrings>(key, true);
    if (option != nullptr && option->values.size() > index)
        option->values.erase(option->values.begin() + index);
}

void EraseIntOptionAt(DynamicPrintConfig &config, const std::string &key, size_t index)
{
    ConfigOptionInts *option = config.option<ConfigOptionInts>(key, true);
    if (option != nullptr && option->values.size() > index)
        option->values.erase(option->values.begin() + index);
}

void EraseEnumsOptionAt(DynamicPrintConfig &config, const std::string &key, size_t index)
{
    ConfigOptionEnumsGeneric *option = config.option<ConfigOptionEnumsGeneric>(key, true);
    if (option != nullptr && option->values.size() > index)
        option->values.erase(option->values.begin() + index);
}

void EraseFilamentColorFields(DynamicPrintConfig &config, size_t index)
{
    EraseStringOptionAt(config, "filament_multi_colors", index);
    EraseIntOptionAt(config, "filament_colour_mode", index);
    visual_only_erase_slot(config, index);
    EnsureFilamentColorFieldsAligned(config);
}

void EnsureFilamentVolumeTypesAligned(DynamicPrintConfig &config, size_t num_filaments)
{
    auto *volume_types = config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true);
    volume_types->values.resize(std::max<size_t>(num_filaments, 1), fvtStandard);
}

// Clamp mixed_filament_definitions in project (and optional print) config to the
// current physical slot count. Orphan tails that reference IDs beyond that count
// are discarded so a later grow cannot resurrect them as phantom mixed rows.
void normalize_mixed_filament_definitions(DynamicPrintConfig &project_config,
                                          DynamicPrintConfig *print_cfg,
                                          size_t              physical_count)
{
    auto clamp_opt = [physical_count](DynamicPrintConfig &cfg) {
        if (ConfigOptionString *opt = cfg.option<ConfigOptionString>("mixed_filament_definitions")) {
            const std::string clamped =
                MixedFilamentManager::clamp_serialized_entries_to_physical_count(opt->value, physical_count);
            if (clamped != opt->value)
                opt->value = clamped;
        }
    };
    clamp_opt(project_config);
    if (print_cfg != nullptr)
        clamp_opt(*print_cfg);
}

} // namespace

static std::vector<std::string> s_project_options {
    "flush_volumes_vector",
    "flush_volumes_matrix",
    // BBS
    "filament_colour",
    "filament_multi_colors",
    "filament_colour_mode",
    // Multi-colour filaments: visual only, stripped at Print::apply (visual_only_option_keys()).
    "filament_colour_split",
    "filament_colour_angle",
    "filament_colour_twist",
    // Glow-in-the-dark (G1), visual only as well.
    "filament_glow",
    "filament_glow_colour",
    "filament_glow_intensity",
    "filament_gradient_dwell",
    "filament_gradient_transition",
    "wipe_tower_x",
    "wipe_tower_y",
    "curr_bed_type",
    // EdgeSlicer print modes (print_mode_support printers): how this project prints, never part of the process preset.
    "print_mode",
    "print_mode_tool",
    // Bambu two-extruder printers: the printer state synced before slicing (BambuStudio keeps it
    // outside the presets too, PresetBundle::extruder_ams_counts / extruder_nozzle_stat).
    "extruder_ams_count",
    "extruder_nozzle_stats",
    // Snapmaker: flow variants
    "filament_volume_type",
    "filament_grouping_mode",
    "flush_multiplier",
    "flush_multiplier_fast", // Ultra (dual-nozzle) grouping input
    // Ultra: nozzle flow variant declared to the printer (metadata only; auto-matched at send)
    "nozzle_volume_type",
    // Per-nozzle process P1: the process each physical extruder takes its speeds from.
    "nozzle_process_presets",
    // Per-nozzle process P8: each tool's unsaved changes to its own process profile.
    "nozzle_process_edits",
    // Per-nozzle process P2: the nozzle (tool) each filament prints on, on a toolchanger.
    "filament_nozzle_assignment",
    // Per-nozzle process P4: the rack nozzle size each filament prints with (H2C).
    "filament_rack_nozzle_diameter",
    // Per-nozzle process P7: the nozzle size each extruder carries in this project.
    "nozzle_diameter_override",
    // Per-nozzle process P9: the rack slot each filament is pinned to, each slot's process, the rack's sizes in this project.
    "filament_rack_nozzle_slot",
    "filament_side_pin",
    "nozzle_slot_process_presets",
    "extruder_rack_nozzle_override",
    // Ultra (dual-nozzle): plate-level filament grouping state.
    "filament_map", "filament_map_2", "filament_volume_map", "filament_nozzle_map", "filament_map_mode",
    "enable_filament_dynamic_map", "has_filament_switcher",
    // prime_volume_mode (purge mode) is a process setting in Edge (Preset.cpp); a project's value is read into the
    // process on open (load_config_file_config).
    // Mixed filament / local-Z settings
    "mixed_filament_gradient_mode",
    "mixed_filament_height_lower_bound",
    "mixed_filament_height_upper_bound",
    "mixed_filament_advanced_dithering",
    "mixed_filament_component_bias_enabled",
    "mixed_filament_surface_indentation",
    "mixed_filament_region_collapse",
    "mixed_filament_definitions",
    "mixed_filament_auto_gradient_choice",
    "mixed_filament_auto_gradient_physical_count",
    "mixed_color_layer_height_a",
    "mixed_color_layer_height_b",
    "dithering_z_step_size",
    "dithering_local_z_mode",
    "dithering_local_z_whole_objects",
    "dithering_local_z_infill",
    "dithering_local_z_direct_multicolor",
    "dithering_step_painted_zones_only",
};

// SM_FEATURE: add Snapmaker machine as default
const char* PresetBundle::SM_BUNDLE = "Snapmaker";
const char* PresetBundle::SM_DEFAULT_PRINTER_MODEL = "Snapmaker U1";
const char* PresetBundle::SM_DEFAULT_PRINTER_VARIANT = "0.4";
const char* PresetBundle::SM_DEFAULT_FILAMENT        = "Snapmaker PLA SnapSpeed";
const char *PresetBundle::ORCA_FILAMENT_LIBRARY = "OrcaFilamentLibrary";

std::string PresetBundle::variant_to_activate(const std::set<std::string> &previous, const std::set<std::string> &enabled)
{
    for (const std::string &variant : enabled)
        if (previous.find(variant) == previous.end())
            return default_printer_variant(enabled);
    return std::string();
}

std::string PresetBundle::default_printer_variant(const std::set<std::string> &variants)
{
    if (variants.empty())
        return std::string();
    if (variants.find(SM_DEFAULT_PRINTER_VARIANT) != variants.end())
        return SM_DEFAULT_PRINTER_VARIANT;
    return *variants.begin();
}

PresetBundle::PresetBundle()
    : prints(Preset::TYPE_PRINT, Preset::print_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()))
    , filaments(Preset::TYPE_FILAMENT, Preset::filament_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()), "Default Filament")
    , sla_materials(Preset::TYPE_SLA_MATERIAL, Preset::sla_material_options(), static_cast<const SLAMaterialConfig &>(SLAFullPrintConfig::defaults()))
    , sla_prints(Preset::TYPE_SLA_PRINT, Preset::sla_print_options(), static_cast<const SLAPrintObjectConfig &>(SLAFullPrintConfig::defaults()))
    , printers(Preset::TYPE_PRINTER, Preset::printer_options(), static_cast<const PrintRegionConfig &>(FullPrintConfig::defaults()), "Default Printer")
    , physical_printers(PhysicalPrinter::printer_options())
{
    // The following keys are handled by the UI, they do not have a counterpart in any StaticPrintConfig derived classes,
    // therefore they need to be handled differently. As they have no counterpart in StaticPrintConfig, they are not being
    // initialized based on PrintConfigDef(), but to empty values (zeros, empty vectors, empty strings).
    //
    // "compatible_printers", "compatible_printers_condition", "inherits",
    // "print_settings_id", "filament_settings_id", "printer_settings_id", "printer_settings_id"
    // "printer_model", "printer_variant", "default_print_profile", "default_filament_profile"

    // Create the ID config keys, as they are not part of the Static print config classes.
    this->prints.default_preset().config.optptr("print_settings_id", true);
    this->prints.default_preset().compatible_printers_condition();
    this->prints.default_preset().inherits();

    this->filaments.default_preset().config.option<ConfigOptionStrings>("filament_settings_id", true)->values = {""};
    this->filaments.default_preset().compatible_printers_condition();
    this->filaments.default_preset().inherits();
    // Set all the nullable values to nils.
    this->filaments.default_preset().config.null_nullables();
    // BBS: except Bambu's flush settings and pre-tower cooling. They are nullable only because some
    // profiles write "nil" (Anycubic); there is no printer value a nil could fall back to. A filament
    // preset that does not set them holds what Bambu Studio's base filament profile
    // (BBL/filament/fdm_filament_common.json, which every Bambu filament inherits) says: all 0, so flush
    // temperature and speed are derived and there is no cooling before the tower. The option default of
    // filament_cooling_before_tower stays Bambu's 10; the BBL presets that cool say so explicitly.
    for (const char *key : { "filament_flush_temp", "filament_flush_temp_fast", "filament_flush_volumetric_speed" })
        this->filaments.default_preset().config.set_key_value(key, print_config_def.get(key)->default_value->clone());
    this->filaments.default_preset().config.set_key_value("filament_cooling_before_tower", new ConfigOptionFloatsNullable{ 0. });

    this->sla_materials.default_preset().config.optptr("sla_material_settings_id", true);
    this->sla_materials.default_preset().compatible_printers_condition();
    this->sla_materials.default_preset().inherits();

    this->sla_prints.default_preset().config.optptr("sla_print_settings_id", true);
    this->sla_prints.default_preset().config.opt_string("filename_format", true) = "[input_filename_base].sl1";
    this->sla_prints.default_preset().compatible_printers_condition();
    this->sla_prints.default_preset().inherits();

    //this->printers.add_default_preset(Preset::sla_printer_options(), static_cast<const SLAMaterialConfig &>(SLAFullPrintConfig::defaults()), "- default SLA -");
    //this->printers.preset(1).printer_technology_ref() = ptSLA;
    for (size_t i = 0; i < 1; ++i) {
        // The following ugly switch is to avoid printers.preset(0) to return the edited instance, as the 0th default is the current one.
        Preset &preset = this->printers.default_preset(i);
        for (const char *key : {"printer_settings_id", "printer_model", "printer_variant", "thumbnails"}) preset.config.optptr(key, true);
        //if (i == 0) {
            preset.config.optptr("default_print_profile", true);
            preset.config.option<ConfigOptionStrings>("default_filament_profile", true);
        //} else {
        //    preset.config.optptr("default_sla_print_profile", true);
        //    preset.config.optptr("default_sla_material_profile", true);
        //}
        // default_sla_material_profile
        preset.inherits();
    }

    // Re-activate the default presets, so their "edited" preset copies will be updated with the additional configuration values above.
    this->prints.select_preset(0);
    this->sla_prints.select_preset(0);
    this->filaments.select_preset(0);
    this->sla_materials.select_preset(0);
    this->printers.select_preset(0);

    this->project_config.apply_only(FullPrintConfig::defaults(), s_project_options);
    EnsureFilamentColorFieldsAligned(this->project_config);
    EnsureFilamentVolumeTypesAligned(this->project_config, this->filament_presets.size());
}

PresetBundle::PresetBundle(const PresetBundle &rhs)
{
    *this = rhs;
}

PresetBundle& PresetBundle::operator=(const PresetBundle &rhs)
{
    prints              = rhs.prints;
    sla_prints          = rhs.sla_prints;
    filaments           = rhs.filaments;
    sla_materials       = rhs.sla_materials;
    printers            = rhs.printers;
    physical_printers   = rhs.physical_printers;

    filament_presets    = rhs.filament_presets;
    project_config      = rhs.project_config;
    vendors             = rhs.vendors;
    obsolete_presets    = rhs.obsolete_presets;
    m_errors    = rhs.m_errors;

    // Adjust Preset::vendor pointers to point to the copied vendors map.
    prints       .update_vendor_ptrs_after_copy(this->vendors);
    sla_prints   .update_vendor_ptrs_after_copy(this->vendors);
    filaments    .update_vendor_ptrs_after_copy(this->vendors);
    sla_materials.update_vendor_ptrs_after_copy(this->vendors);
    printers     .update_vendor_ptrs_after_copy(this->vendors);

    return *this;
}

void PresetBundle::reset(bool delete_files)
{
    // Clear the existing presets, delete their respective files.
    this->vendors.clear();
    this->prints       .reset(delete_files);
    this->sla_prints   .reset(delete_files);
    this->filaments    .reset(delete_files);
    this->sla_materials.reset(delete_files);
    this->printers     .reset(delete_files);
    // BBS: filament_presets is load from project config, not handled here
    //this->filament_presets.clear();
    if (this->filament_presets.empty())
        this->filament_presets.emplace_back(this->filaments.get_selected_preset_name());
    this->obsolete_presets.prints.clear();
    this->obsolete_presets.sla_prints.clear();
    this->obsolete_presets.filaments.clear();
    this->obsolete_presets.sla_materials.clear();
    this->obsolete_presets.printers.clear();
}

void PresetBundle::setup_directories()
{
    boost::filesystem::path data_dir = boost::filesystem::path(Slic3r::data_dir());
    //BBS: change directoties by design
    std::initializer_list<boost::filesystem::path> paths = {
        data_dir,
        data_dir / "ota",
		data_dir / PRESET_SYSTEM_DIR,
        data_dir / PRESET_USER_DIR,
        data_dir / PRESET_WEB_DIR,
        // Store the print/filament/printer presets at the same location as the upstream Slic3r.
        //data_dir / PRESET_SYSTEM_DIR / PRESET_PRINT_NAME,
        //data_dir / PRESET_SYSTEM_DIR / PRESET_FILAMENT_NAME,
        //data_dir / PRESET_SYSTEM_DIR / PRESET_PRINTER_NAME
    };
    for (const boost::filesystem::path &path : paths) {
		boost::filesystem::path subdir = path;
        subdir.make_preferred();
        if (! boost::filesystem::is_directory(subdir) &&
            ! boost::filesystem::create_directory(subdir)) {
            if (boost::filesystem::is_directory(subdir)) {
                BOOST_LOG_TRIVIAL(warning) << boost::format("creating directory %1% failed, maybe created by other instance, go on!")%subdir.string();
            }
            else
                throw Slic3r::RuntimeError(std::string("Unable to create directory ") + subdir.string());
        }
    }
}

// recursively copy all files and dirs in from_dir to to_dir
static void copy_dir(const boost::filesystem::path& from_dir, const boost::filesystem::path& to_dir)
{
    if(!boost::filesystem::is_directory(from_dir))
        return;
    // i assume to_dir.parent surely exists
    if (!boost::filesystem::is_directory(to_dir))
        boost::filesystem::create_directory(to_dir);
    for (auto& dir_entry : boost::filesystem::directory_iterator(from_dir)) {
        if (!boost::filesystem::is_directory(dir_entry.path())) {
            std::string em;
            CopyFileResult cfr = copy_file(dir_entry.path().string(), (to_dir / dir_entry.path().filename()).string(), em, false);
            if (cfr != SUCCESS) {
                BOOST_LOG_TRIVIAL(error) << "Error when copying files from " << from_dir << " to " << to_dir << ": " << em;
            }
        } else {
            copy_dir(dir_entry.path(), to_dir / dir_entry.path().filename());
        }
    }
}

void PresetBundle::copy_files(const std::string& from)
{
    boost::filesystem::path data_dir = boost::filesystem::path(Slic3r::data_dir());
    // list of searched paths based on current directory system in setup_directories()
    // do not copy cache and snapshots
    boost::filesystem::path from_data_dir = boost::filesystem::path(from);
    //BBS: change directoties by design
    std::initializer_list<boost::filesystem::path> from_dirs= {
        //from_data_dir / "vendor",
        // Store the print/filament/printer presets at the same location as the upstream Slic3r.
        from_data_dir / PRESET_PRINT_NAME,
        from_data_dir / PRESET_FILAMENT_NAME,
        from_data_dir / PRESET_PRINTER_NAME
    };
    // copy recursively all files
    //BBS: change directoties by design
    for (const boost::filesystem::path& from_dir : from_dirs) {
        copy_dir(from_dir, data_dir /"old"/from_dir.filename());
    }
}

namespace {
// -1 = follow the environment, 0 = off, 1 = on. See PresetBundle::set_sequential_load_override().
std::atomic<int> s_sequential_load_override{-1};
std::atomic<int> s_parse_cache_override{-1};

bool env_flag(const char *name, bool default_value)
{
    const char *v = std::getenv(name);
    if (v == nullptr)
        return default_value;
    const std::string s(v);
    if (s == "1" || s == "true")
        return true;
    if (s == "0" || s == "false")
        return false;
    return default_value;
}
} // namespace

void PresetBundle::set_sequential_load_override(std::optional<bool> sequential)
{
    s_sequential_load_override.store(sequential ? int(*sequential) : -1);
}

void PresetBundle::set_parse_cache_override(std::optional<bool> enabled)
{
    s_parse_cache_override.store(enabled ? int(*enabled) : -1);
}

bool PresetBundle::sequential_load()
{
    static const bool from_env = env_flag("ORCA_PRESET_LOAD_SEQUENTIAL", false);
    const int o = s_sequential_load_override.load();
    return o < 0 ? from_env : o != 0;
}

bool PresetBundle::parse_cache_enabled()
{
    static const bool from_env = env_flag("ORCA_PRESET_CACHE", true);
    const int o = s_parse_cache_override.load();
    return o < 0 ? from_env : o != 0;
}

void PresetBundle::set_progress_callback(ProgressCallback cb)
{
    // The user-preset phase does its file walking inside the collections, so they need the hook
    // as well; the system-preset phase ticks from this class directly.
    prints.set_progress_callback(cb);
    filaments.set_progress_callback(cb);
    printers.set_progress_callback(cb);
    m_progress_callback = std::move(cb);
}

PresetsConfigSubstitutions PresetBundle::load_presets(AppConfig &config, ForwardCompatibilitySubstitutionRule substitution_rule,
                                                      const PresetPreferences& preferred_selection/* = PresetPreferences()*/)
{
    const bool startup_profile = startup_profile_enabled();
    const auto total_start     = std::chrono::steady_clock::now();
    auto       phase_start     = total_start;

    // One report for the whole load (system vendors and user presets) of keys that are dropped on
    // purpose, see PrintConfigDef::unsupported_foreign_key().
    Preset::ForeignKeyReportScope foreign_key_scope;

    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preferred printer_model_id %2%")%substitution_rule%preferred_selection.printer_model_id;
    //BBS: change system config to json
    std::tie(substitutions, errors_cummulative) = this->load_system_presets_from_json(substitution_rule);
    if (startup_profile) {
        const auto now = std::chrono::steady_clock::now();
        startup_profile_log("PresetBundle::load_presets step=load_system_presets_from_json step_ms=" +
                            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_start).count()) +
                            " total_ms=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - total_start).count()));
        phase_start = now;
    }

    gcode_sync_auto_apply_clean = config.get_bool("gcode_sync_auto_apply");
    gcode_sync_marks.clear();
    if (config.has_section("gcode_sync"))
        gcode_sync_marks = config.get_section("gcode_sync");

    // BBS load preset from user's folder, load system default if
    // BBS: change directories by design
    std::string dir_user_presets = config.get("preset_folder");
    if (dir_user_presets.empty()) {
        load_user_presets(DEFAULT_USER_FOLDER_NAME, substitution_rule);
    } else {
        load_user_presets(dir_user_presets, substitution_rule);
    }
    if (startup_profile) {
        const auto now = std::chrono::steady_clock::now();
        startup_profile_log("PresetBundle::load_presets step=load_user_presets step_ms=" +
                            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_start).count()) +
                            " total_ms=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - total_start).count()));
        phase_start = now;
    }

    {
        StartupScopedTimer t("PresetBundle::load_presets step=update_multi_material_filament_presets");
        this->update_multi_material_filament_presets();
    }
    {
        StartupScopedTimer t("PresetBundle::load_presets step=update_compatible");
        this->update_compatible(PresetSelectCompatibleType::Never);
    }

    {
        StartupScopedTimer t("PresetBundle::load_presets step=load_selections");
        this->load_selections(config, preferred_selection);
    }
    if (startup_profile) {
        const auto now = std::chrono::steady_clock::now();
        startup_profile_log("PresetBundle::load_presets step=post_load_selection step_ms=" +
                            std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - phase_start).count()) +
                            " total_ms=" + std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(now - total_start).count()));
    }

    set_calibrate_printer("");

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" finished, returned substitutions %1%")%substitutions.size();
    if (startup_profile) {
        const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - total_start).count();
        startup_profile_log("PresetBundle::load_presets end substitutions=" + std::to_string(substitutions.size()) +
                            " total_ms=" + std::to_string(total_ms));
    }
    return substitutions;
}

//BBS: add function to generate differed preset for save
//the pointer should be freed by the caller
Preset* PresetBundle::get_preset_differed_for_save(Preset& preset)
{
    PresetCollection* preset_collection;

    switch(preset.type) {
        case Preset::TYPE_PRINT:
            preset_collection = &(this->prints);
            break;
        case Preset::TYPE_PRINTER:
            preset_collection = &(this->printers);
            break;
        case Preset::TYPE_FILAMENT:
            preset_collection = &(this->filaments);
            break;
        default:
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" invalid type %1%, return directly")%preset.type;
            return nullptr;
    }

    return preset_collection->get_preset_differed_for_save(preset);
}

int PresetBundle::get_differed_values_to_update(Preset& preset, std::map<std::string, std::string>& key_values)
{
    PresetCollection* preset_collection;

    switch(preset.type) {
        case Preset::TYPE_PRINT:
            preset_collection = &(this->prints);
            break;
        case Preset::TYPE_PRINTER:
            preset_collection = &(this->printers);
            break;
        case Preset::TYPE_FILAMENT:
            preset_collection = &(this->filaments);
            break;
        default:
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" invalid type %1%, return directly")%preset.type;
            return -1;
    }

    return preset_collection->get_differed_values_to_update(preset, key_values);
}

//BBS: get vendor's current version
Semver PresetBundle::get_vendor_profile_version(std::string vendor_name)
{
    Semver result_ver;

    auto vendor_profile = vendors.find(vendor_name);
    if (vendor_profile != vendors.end()) {
        result_ver = vendor_profile->second.config_version;
    }

    return result_ver;
}

VendorType PresetBundle::get_current_vendor_type()
{
    auto        t      = VendorType::Unknown;
    auto        config = &printers.get_edited_preset().config;
    std::string vendor_name;
    for (auto vendor_profile : vendors) {
        for (auto vendor_model : vendor_profile.second.models)
            if (vendor_model.name == config->opt_string("printer_model")) {
                vendor_name = vendor_profile.first;
                break;
            }
    }
    if (!vendor_name.empty())
    {
        if(vendor_name.compare("BBL") == 0)
            t = VendorType::Marlin_BBL;
    }
    return t;
}

bool PresetBundle::use_bbl_network()
{
    const auto cfg             = printers.get_edited_preset().config;
    const bool use_bbl_network = is_bbl_vendor() && !cfg.opt_bool("bbl_use_printhost");
    return use_bbl_network;
}

bool PresetBundle::use_bbl_device_tab() {
    if (!is_bbl_vendor()) {
        return false;
    }

    if (use_bbl_network()) {
        return true;
    }

    const auto cfg = printers.get_edited_preset().config;
    // Use bbl device tab if printhost webui url is not set 
    return cfg.opt_string("print_host_webui").empty();
}

bool PresetBundle::backup_user_folder() const
{
    const std::string backup_folderpath = data_dir() + "/" + (boost::format("user_backup-v%1%") % Snapmaker_VERSION).str();

    // Check if backup file already exists
    if (boost::filesystem::exists(boost::filesystem::path(backup_folderpath)))
        return false;

    BOOST_LOG_TRIVIAL(info) << "Backing up user folder to: " << backup_folderpath;
    try {
        // The loader follows symlinked folders, so the backup copies what they hold. boost::filesystem::copy()
        // would instead create each destination directory from the source as a template, which on Windows
        // copies a junction's reparse point into the backup and then copies every file under it onto itself.
        const fs::path user_dir = fs::path(data_dir()) / PRESET_USER_DIR;
        size_t         skipped  = 0;
        fs::create_directories(backup_folderpath);
        for (fs::recursive_directory_iterator it(user_dir, fs::directory_options::follow_directory_symlink), end; it != end; ++it) {
            // A linked folder that leads back into the user folder would recurse without end; no preset tree
            // is this deep.
            if (it.depth() > 32)
                throw Slic3r::RuntimeError("user folder nested deeper than the backup follows at " + it->path().string());
            const fs::file_status status = it->status();
            const fs::path        target = fs::path(backup_folderpath) / it->path().lexically_relative(user_dir);
            if (fs::is_directory(status)) {
                fs::create_directory(target);
            } else if (fs::is_regular_file(status)) {
                fs::copy_file(it->path(), target);
            } else {
                // A link whose target can't be reached, such as one to an offline share, is neither.
                ++skipped;
                BOOST_LOG_TRIVIAL(warning) << "User folder backup skipped " << it->path().string()
                                           << ", which is not a file or a folder";
            }
        }
        if (skipped == 0)
            BOOST_LOG_TRIVIAL(info) << "User folder backup completed successfully";
        else
            BOOST_LOG_TRIVIAL(warning) << "User folder backup completed with " << skipped << " entries skipped";
        return true;
    } catch (const std::exception& ex) {
        BOOST_LOG_TRIVIAL(error) << "Exception during user folder backup: " << ex.what();
        // A throw from this handler reaches OnInit, which reports it and terminates, so the cleanup reports.
        boost::system::error_code ec;
        fs::remove_all(fs::path(backup_folderpath), ec);
        if (ec)
            BOOST_LOG_TRIVIAL(error) << "Could not remove the failed user folder backup: " << ec.message();
        return false;
    }
}

// Per system filament preset of an older release, by its name then, the printers it listed that the preset it
// now loads as does not (resources/info/legacy_compatible_printers.json, written by
// scripts/legacy_compatible_printers.py). Empty if the file is missing or malformed. (OrcaSlicer #16367.)
static std::map<std::string, std::vector<std::string>> legacy_compatible_printers()
{
    const boost::filesystem::path path = boost::filesystem::path(resources_dir()) / "info" / "legacy_compatible_printers.json";
    try {
        boost::nowide::ifstream in(path.string());
        return json::parse(in).at("presets").get<std::map<std::string, std::vector<std::string>>>();
    } catch (const std::exception &err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": can not read " << path.string() << ": " << err.what();
        return {};
    }
}

bool PresetBundle::backup_user_folder_to_zip(const std::string &zip_path) const
{
    namespace bfs = boost::filesystem;
    const bfs::path user_dir = bfs::path(data_dir()) / PRESET_USER_DIR;
    BOOST_LOG_TRIVIAL(info) << "Backing up user folder to: " << zip_path;
    try {
        Zipper zipper(zip_path);
        // Directories get their own entries, which extract_archive_confined() needs to recreate them.
        zipper.add_entry(std::string(PRESET_USER_DIR) + "/", nullptr, 0);
        // The loader follows symlinked folders, and migration writes the presets in them.
        for (const bfs::directory_entry &entry : bfs::recursive_directory_iterator(user_dir, bfs::directory_options::follow_directory_symlink)) {
            const std::string name = (bfs::path(PRESET_USER_DIR) / entry.path().lexically_relative(user_dir)).generic_string();
            if (bfs::is_directory(entry.status())) {
                zipper.add_entry(name + "/", nullptr, 0);
                continue;
            }
            if (!bfs::is_regular_file(entry.status()))
                continue;
            boost::nowide::ifstream in(entry.path().string(), std::ios::binary);
            const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!in.good() && !in.eof())
                throw Slic3r::RuntimeError("can not read " + entry.path().string());
            zipper.add_entry(name, data.data(), data.size());
        }
        zipper.finalize();
        return true;
    } catch (const std::exception &ex) {
        BOOST_LOG_TRIVIAL(error) << "Exception during user folder backup: " << ex.what();
        boost::system::error_code ec;
        bfs::remove(zip_path, ec);
        return false;
    }
}

std::vector<LegacyUserFilamentPreset> PresetBundle::legacy_user_filament_presets()
{
    return filaments.legacy_user_filament_presets(legacy_compatible_printers());
}

PresetBundle::LegacyUserFilamentPresetMigration PresetBundle::migrate_legacy_user_filament_presets(const std::vector<LegacyUserFilamentPreset> &legacy_presets)
{
    LegacyUserFilamentPresetMigration     result;
    std::vector<LegacyUserFilamentPreset> written;
    const std::string zip_path = data_dir() + "/filament_preset_migration_" +
                                 Utils::time2str(Utils::TimeZone::utc, Utils::TimeFormat::iso8601Z) + "_backup.zip";
    // Before the lock: zipping a large folder takes longer than a guard may be held.
    if (!backup_user_folder_to_zip(zip_path))
        return result;
    result.backup = zip_path;
    {
        // One hold for every write, so a lock another instance keeps is one outcome rather than a failure per
        // preset (the lock backs off for a while after a miss). Held without the collection mutex, the order
        // InstanceLock requires; each write re-reads its file, so a save that slipped in before is respected.
        const std::string lock_path = user_presets_lock_path();
        InstanceLock      instance_lock(lock_path);
        if (!lock_path.empty() && !instance_lock.locked())
            return result;
        result.locked = true;
        for (const LegacyUserFilamentPreset &legacy : legacy_presets)
            if (PresetCollection::write_legacy_user_filament_preset(legacy))
                written.push_back(legacy);
            else
                result.failed.push_back(legacy.preset);
    }
    filaments.apply_legacy_user_filament_presets(written);
    return result;
}

//BBS: load project embedded presets
PresetsConfigSubstitutions PresetBundle::load_project_embedded_presets(std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preset toltal count %2%")%substitution_rule% project_presets.size();
    try {
        this->prints.load_project_embedded_presets(project_presets, PRESET_PRINT_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        this->filaments.load_project_embedded_presets(project_presets, PRESET_FILAMENT_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        this->printers.load_project_embedded_presets(project_presets, PRESET_PRINTER_NAME, substitutions, substitution_rule);
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }

    //this->update_multi_material_filament_presets();
    //this->update_compatible(PresetSelectCompatibleType::Never);
    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);

    //this->load_selections(config, "");

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, returned substitutions %1%")%substitutions.size();
    return substitutions;
}

//BBS: get current project embedded presets
std::vector<Preset*> PresetBundle::get_current_project_embedded_presets()
{
    std::vector<Preset*> project_presets;

    project_presets = this->prints.get_project_embedded_presets();

    auto filament_presets = this->filaments.get_project_embedded_presets();
    if (!filament_presets.empty())
        std::copy(filament_presets.begin(), filament_presets.end(), std::back_inserter(project_presets));
    auto printer_presets = this->printers.get_project_embedded_presets();
    if (!printer_presets.empty())
        std::copy(printer_presets.begin(), printer_presets.end(), std::back_inserter(project_presets));

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, returned project_presets count %1%")%project_presets.size();
    return project_presets;
}

// Ultra: "Keep my printer" (keep_printer_on_open) switches a project that was saved for another
// printer over to the user's printer, and the switch deselects every process / filament preset
// the new printer cannot use. For a project preset that means it is gone from the combos -
// project presets follow their parent profile's printer list - and the values the user saved
// into the project are replaced by the new printer's defaults. This lists what would be lost.
std::vector<std::string> PresetBundle::project_presets_lost_on_printer(const std::string &printer_name) const
{
    std::vector<std::string> lost;
    const Preset *target = this->printers.find_preset(printer_name, false);
    if (target == nullptr)
        return lost;
    // Presets load_external_preset() made up while reading a project, for a slot whose values
    // matched no preset: "<name>(<file>.3mf)". They stand for "whatever the file had", which is
    // exactly what Keep my printer is meant to replace, not for something the user saved.
    auto made_up = [](const std::string &name) { return boost::algorithm::iends_with(name, ".3mf)"); };
    auto add = [&lost](const std::string &name) {
        if (std::find(lost.begin(), lost.end(), name) == lost.end())
            lost.push_back(name);
    };

    const Preset &printer = this->printers.get_selected_preset();
    if (printer.is_project_embedded && printer.name != target->name && !made_up(printer.name))
        add(printer.name);

    const PresetWithVendorProfile target_with_vendor = this->printers.get_preset_with_vendor_profile(*target);
    auto check = [&](const PresetCollection &presets, const Preset *preset) {
        if (preset == nullptr || !preset->is_project_embedded || made_up(preset->name))
            return;
        if (!is_compatible_with_printer(presets.get_preset_with_vendor_profile(*preset), target_with_vendor))
            add(preset->name);
    };
    check(this->prints, &this->prints.get_selected_preset());
    for (const std::string &name : this->filament_presets)
        check(this->filaments, this->filaments.find_preset(name, false));
    return lost;
}

// Edge: cheap check (no copies, unlike get_current_project_embedded_presets) for whether a
// project brought presets of its own; Plater::priv::reset() must reload the tabs when it did.
bool PresetBundle::has_project_embedded_presets() const
{
    for (const PresetCollection *presets : { static_cast<const PresetCollection *>(&this->prints),
                                             static_cast<const PresetCollection *>(&this->filaments),
                                             static_cast<const PresetCollection *>(&this->printers) })
        for (const Preset &preset : *presets)
            if (preset.is_project_embedded)
                return true;
    return false;
}

//BBS: reset project embedded presets
void PresetBundle::reset_project_embedded_presets()
{
    // The project closes: what it set on the printers it was on goes with it.
    m_print_carry_own_values.clear();
    std::string prefer_printer;
    Preset& current_printer = this->printers.get_selected_preset();
    ConfigOption* inherits = current_printer.config.option("inherits");
    if (inherits) {
        prefer_printer = dynamic_cast<ConfigOptionString *>(inherits)->value;
    }
    //first printer, then filament, then print
    bool printer_reselect = this->printers.reset_project_embedded_presets();
    bool filament_reselect = this->filaments.reset_project_embedded_presets();
    bool print_reselect = this->prints.reset_project_embedded_presets();

    if (printer_reselect) {
        if (!prefer_printer.empty())
           this->printers.select_preset_by_name(prefer_printer, true);
        else
           this->printers.select_preset(this->printers.first_visible_idx());

        //this->update_multi_material_filament_presets();
        this->update_compatible(PresetSelectCompatibleType::Never);
    }
    else if (filament_reselect || print_reselect) {
        //Preset& current_printer = this->printers.get_selected_preset();
        /*if (filament_reselect) {
            const std::vector<std::string> &prefered_filament_profiles = current_printer.config.option<ConfigOptionStrings>("default_filament_profile")->values;
            const std::string prefered_filament_profile = prefered_filament_profiles.empty() ? std::string() : prefered_filament_profiles.front();
            if (!prefered_filament_profile.empty())
               this->filaments.select_preset_by_name(prefered_filament_profile, true);
            else
               this->filaments.select_preset(this->filaments.first_visible_idx());
        }

        if (print_reselect) {
        }*/
        this->update_compatible(PresetSelectCompatibleType::Never);
    }

    //this->update_multi_material_filament_presets();

    //update filament_presets
    for (size_t i = 0; i < filament_presets.size(); ++ i)
    {
        // Snapmaker #1174: follow renamed_from, so a project naming a renamed system filament keeps it.
        Preset* selected_filament = this->filaments.find_preset2(filament_presets[i], false);
        if (!selected_filament) {
            // The project preset may have been removed. Resolve the printer's default as well,
            // since it may still refer to a renamed system preset.
            Preset& current_printer = this->printers.get_selected_preset();
            const std::vector<std::string> &prefered_filament_profiles = current_printer.config.option<ConfigOptionStrings>("default_filament_profile")->values;
            if (!prefered_filament_profiles.empty())
                selected_filament = this->filaments.find_preset2(prefered_filament_profiles.front(), false);
        }
        filament_presets[i] = selected_filament ? selected_filament->name : this->filaments.first_visible().name;
    }
}

//BBS: get bed texture for printer model
std::string PresetBundle::get_texture_for_printer_model(std::string model_name)
{
    std::string texture_name, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name || vendor_model.id == model_name)
            {
                texture_name = vendor_model.bed_texture;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    if (!texture_name.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + texture_name;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + texture_name;
    }

    return out;
}

//BBS: get stl model for printer model
std::string PresetBundle::get_stl_model_for_printer_model(std::string model_name)
{
    std::string stl_name, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name)
            {
                stl_name = vendor_model.bed_model;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    if (!stl_name.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + stl_name;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + stl_name;
    }

    return out;
}

std::string PresetBundle::get_hotend_model_for_printer_model(std::string model_name)
{
    std::string hotend_stl, vendor_name, out;

    for (auto vendor_profile: this->vendors)
    {
        for (auto vendor_model: vendor_profile.second.models)
        {
            if (vendor_model.name == model_name)
            {
                hotend_stl = vendor_model.hotend_model;
                vendor_name = vendor_profile.first;
                break;
            }
        }
    }

    if (!hotend_stl.empty())
    {
        out = Slic3r::data_dir() + "/vendor/" + vendor_name + "/" + hotend_stl;
        if (!boost::filesystem::exists(boost::filesystem::path(out)))
            out = Slic3r::resources_dir() + "/profiles/" + vendor_name + "/" + hotend_stl;
    }

    if (out.empty() ||!boost::filesystem::exists(boost::filesystem::path(out)))
        out = Slic3r::resources_dir() + "/profiles/hotend.stl";

    return out;
}

PresetsConfigSubstitutions PresetBundle::load_user_presets(std::string user, ForwardCompatibilitySubstitutionRule substitution_rule)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << __LINE__ << " entry and user is: " << user;
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder)) fs::create_directory(user_folder);

    std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/" + user;
    fs::path    folder(user_folder / user);
    if (!fs::exists(folder)) fs::create_directory(folder);

    // BBS do not load sla_print
    // BBS: change directoties by design
    StartupPhase profile("PresetBundle::load_user_presets");
    try {
        std::string print_selected_preset_name = prints.get_selected_preset().name;
        this->prints.load_presets(dir_user_presets, PRESET_PRINT_NAME, substitutions, substitution_rule);
        profile.mark("process load_presets");
        prints.select_preset_by_name(print_selected_preset_name, false);
        profile.mark("process select_preset_by_name");
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        std::string filament_selected_preset_name = filaments.get_selected_preset().name;
        this->filaments.load_presets(dir_user_presets, PRESET_FILAMENT_NAME, substitutions, substitution_rule);
        profile.mark("filament load_presets");
        // Printer G-code sync PR 3: the same for a copied filament's filament G-code. In memory only.
        this->filaments.gcode_history = gcode_history;
        filament_gcode_sync_events = GcodeSync::apply_on_load(
            this->filaments, gcode_history ? *gcode_history : GcodeSync::History::app(), gcode_sync_auto_apply_clean,
            [this](const std::string &filament, const std::string &key, const std::string &parent_text) {
                auto it = gcode_sync_marks.find(filament + "|" + key);
                return it != gcode_sync_marks.end() && it->second == "keep:" + GcodeSync::text_hash(parent_text);
            });
        profile.mark("filament gcode sync");
        filaments.select_preset_by_name(filament_selected_preset_name, false);
        profile.mark("filament select_preset_by_name");
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    try {
        std::string printer_selected_preset_name = printers.get_selected_preset().name;
        this->printers.load_presets(dir_user_presets, PRESET_PRINTER_NAME, substitutions, substitution_rule);
        profile.mark("machine load_presets");
        // A copied printer's stored G-code that is an earlier system text follows its parent
        // (tests/design_printer_gcode_sync.md). In memory only.
        this->printers.gcode_history = gcode_history; // the same history when a printer is saved
        gcode_sync_events = filament_gcode_sync_events;
        std::vector<GcodeSync::LoadEvent> printer_events = GcodeSync::apply_on_load(
            this->printers, gcode_history ? *gcode_history : GcodeSync::History::app(), gcode_sync_auto_apply_clean,
            [this](const std::string &printer, const std::string &key, const std::string &parent_text) {
                auto it = gcode_sync_marks.find(printer + "|" + key);
                return it != gcode_sync_marks.end() && it->second == "keep:" + GcodeSync::text_hash(parent_text);
            });
        gcode_sync_events.insert(gcode_sync_events.end(), printer_events.begin(), printer_events.end());
        profile.mark("machine gcode sync");
        printers.select_preset_by_name(printer_selected_preset_name, false);
        profile.mark("machine select_preset_by_name");
    } catch (const std::runtime_error &err) {
        errors_cummulative += err.what();
    }
    if (!errors_cummulative.empty()) throw Slic3r::RuntimeError(errors_cummulative);
    {
        StartupScopedTimer t("PresetBundle::load_user_presets step=update_multi_material_filament_presets");
        this->update_multi_material_filament_presets();
    }
    {
        StartupScopedTimer t("PresetBundle::load_user_presets step=update_compatible");
        this->update_compatible(PresetSelectCompatibleType::Never);
    }

    set_calibrate_printer("");

    return PresetsConfigSubstitutions();
}

PresetsConfigSubstitutions PresetBundle::load_user_presets(AppConfig &                                                config,
                                                           std::map<std::string, std::map<std::string, std::string>> &my_presets,
                                                           ForwardCompatibilitySubstitutionRule                       substitution_rule)
{
    // First load the vendor specific system presets.
    PresetsConfigSubstitutions substitutions;
    std::string errors_cummulative;
    bool process_added = false, filament_added = false, machine_added = false;

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, substitution_rule %1%, preset toltal count %2%")%substitution_rule%my_presets.size();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" print's selected_idx %1%, selected_name %2%") %prints.get_selected_idx() %prints.get_selected_preset_name();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" filament's selected_idx %1%, selected_name %2%") %filaments.get_selected_idx() %filaments.get_selected_preset_name();
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" printers's selected_idx %1%, selected_name %2%") %printers.get_selected_idx() %printers.get_selected_preset_name();

    // Sync removing
    remove_users_preset(config, &my_presets);

    std::map<std::string, std::map<std::string, std::string>>::iterator it;
    for (int pass = 0; pass < 2; ++pass)
    for (it = my_presets.begin(); it != my_presets.end(); it++) {
        std::string name = it->first;
        std::map<std::string, std::string>& value_map = it->second;
        // Load user root presets at first pass
        std::map<std::string, std::string>::iterator inherits_iter = value_map.find(BBL_JSON_KEY_INHERITS);
        if ((pass == 1) == (inherits_iter == value_map.end() || inherits_iter->second.empty()))
            continue;
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " start load from cloud: " << name;
        //get the type first
        std::map<std::string, std::string>::iterator type_iter = value_map.find(BBL_JSON_KEY_TYPE);
        if (type_iter == value_map.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find type for setting %1%")%name;
            continue;
        }
        try {
            PresetCollection *preset_collection = nullptr;
            if (type_iter->second == PRESET_IOT_PRINT_TYPE) {
                preset_collection = &(this->prints);
                process_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else if (type_iter->second == PRESET_IOT_FILAMENT_TYPE) {
                preset_collection = &(this->filaments);
                filament_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
                preset_collection = &(this->printers);
                machine_added |= preset_collection->load_user_preset(name, value_map, substitutions, substitution_rule);
            }
            else {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("invalid type %1% for setting %2%") %type_iter->second %name;
                continue;
            }
        }
        catch (const std::runtime_error& err) {
            errors_cummulative += err.what();
        }
    }
    /*if (process_added) {
        this->prints.update_after_user_presets_loaded();
    }
    if (filament_added) {
        this->filaments.update_after_user_presets_loaded();
    }
    if (machine_added) {
        this->printers.update_after_user_presets_loaded();
    }*/

    this->update_multi_material_filament_presets();
    this->update_compatible(PresetSelectCompatibleType::Never);
    //this->load_selections(config, PresetPreferences());

    set_calibrate_printer("");

    if (! errors_cummulative.empty())
        throw Slic3r::RuntimeError(errors_cummulative);

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, process_added %1%, filament_added %2%, machine_added %3%")%process_added %filament_added %machine_added;
    return substitutions;
}

PresetsConfigSubstitutions PresetBundle::import_presets(std::vector<std::string> &              files,
                                                        std::function<int(std::string const &)> override_confirm,
                                                        ForwardCompatibilitySubstitutionRule    rule,
                                                        PresetImportReport *                    report)
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " entry";
    PresetsConfigSubstitutions substitutions;
    int overwrite = 0;
    std::vector<std::string>   result;
    // The JSON files given and those extracted from bundles are imported together at the end, in passes: a
    // preset whose parent is another preset of the import (later in the archive, or in another file) waits
    // for a pass after its parent's. Imported in archive order, it used to be skipped.
    std::vector<std::string> json_files;
    std::vector<fs::path>    temp_folders;
    for (auto &file : files) {
        if (Slic3r::is_json_file(file)) {
            json_files.push_back(file);
        }
        // Determine if it is a preset bundle
        if (boost::iends_with(file, ".orca_printer") || boost::iends_with(file, ".orca_filament") || boost::iends_with(file, ".zip")) {
            boost::system::error_code ec;
            // create user folder
            fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
            if (!fs::exists(user_folder)) fs::create_directory(user_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            // create default folder
            fs::path default_folder(user_folder / DEFAULT_USER_FOLDER_NAME);
            if (!fs::exists(default_folder)) fs::create_directory(default_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();
            // Under cache/, per process and per import, so two instances importing
            // at once do not clear each other's extraction and no preset scan reads it.
            static std::atomic<unsigned> import_counter{0};
            fs::path temp_folder(fs::path(data_dir()) / "cache" /
                                 ("import." + std::to_string(get_current_pid()) + "." + std::to_string(import_counter++)));
            fs::create_directories(temp_folder, ec);
            if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " create directory failed: " << ec.message();

            file = boost::filesystem::path(file).make_preferred().string();
            mz_zip_archive zip_archive;
            mz_zip_zero_struct(&zip_archive);
            mz_bool status;

            /*if (!open_zip_reader(&zip_archive, file)) {
                BOOST_LOG_TRIVIAL(info) << "Failed to initialize reader ZIP archive";
                return substitutions;
            } else {
                BOOST_LOG_TRIVIAL(info) << "Success to initialize reader ZIP archive";
            }*/

            FILE *zipFile = boost::nowide::fopen(file.c_str(), "rb");
            status        = mz_zip_reader_init_cfile(&zip_archive, zipFile, 0, MZ_ZIP_FLAG_CASE_SENSITIVE | MZ_ZIP_FLAG_IGNORE_PATH);
            if (MZ_FALSE == status) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to initialize reader ZIP archive";
                if (zipFile != nullptr)
                    std::fclose(zipFile);
                fs::remove_all(temp_folder, ec);
                // The files gathered so far are imported below; this one is left out.
                continue;
            } else {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Success to initialize reader ZIP archive";
            }

            // Extract Files
            int num_files = mz_zip_reader_get_num_files(&zip_archive);
            for (int i = 0; i < num_files; i++) {
                mz_zip_archive_file_stat file_stat;
                status = mz_zip_reader_file_stat(&zip_archive, i, &file_stat);
                if (status) {
                    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Form zip file: " << file << ". Read file name: " << file_stat.m_filename;
                    // Only the entry's own name is used, never its folders. The name is normalised
                    // like every other extractor's (backslashes, "./", "a//b") and then judged:
                    // "..\..\x" used to climb out of the temp folder (zip-slip) and is still refused.
                    std::string normalized_name;
                    const untrusted::ArchiveEntryName verdict = untrusted::normalize_archive_entry_path(file_stat.m_filename, normalized_name);
                    if (verdict == untrusted::ArchiveEntryName::Skip)
                        continue;
                    if (verdict == untrusted::ArchiveEntryName::Reject) {
                        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " skipping bundle entry with an unsafe name: " << file_stat.m_filename;
                        continue;
                    }
                    std::string file_name = untrusted::archive_entry_leaf(normalized_name);
                    if (BUNDLE_STRUCTURE_JSON_NAME == file_name) continue;
                    // create target file path
                    std::string target_file_path = boost::filesystem::path(temp_folder / file_name).make_preferred().string();

                    // Wide API on Windows: the name is never narrowed through the ANSI code page.
                    status = extract_entry_to_file(zip_archive, i, target_file_path) ? MZ_TRUE : MZ_FALSE;
                    // target file is opened
                    if (MZ_FALSE == status) {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Failed to open target file: " << target_file_path;
                    } else {
                        json_files.push_back(target_file_path);
                    }
                }
            }
            fclose(zipFile);
            temp_folders.push_back(temp_folder);
        }
    }

    std::vector<std::string> pending = std::move(json_files);
    while (!pending.empty()) {
        std::vector<std::string> deferred;
        for (std::string &file : pending) {
            PresetImportSkip skipped = PresetImportSkip::None;
            bool is_success = import_json_presets(substitutions, file, override_confirm, rule, overwrite, result, &skipped);
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " import target file: " << file << " import result" << is_success;
            if (skipped == PresetImportSkip::MissingParent)
                deferred.push_back(file);
            else if (skipped == PresetImportSkip::BadVersion && report != nullptr)
                report->bad_version.push_back(file);
        }
        if (deferred.size() == pending.size()) {
            // No parent turned up in this pass: these cannot be imported.
            for (const std::string &file : deferred) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " can not find the inherit preset of " << file << ", not imported";
                if (report != nullptr)
                    report->missing_parent.push_back(file);
            }
            break;
        }
        pending = std::move(deferred);
    }

    for (const fs::path &temp_folder : temp_folders) {
        boost::system::error_code ec;
        if (fs::exists(temp_folder)) fs::remove_all(temp_folder, ec);
        if (ec) BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << " remove directory failed: " << ec.message();
    }
    files = result;
    return substitutions;
}

bool PresetBundle::import_json_presets(PresetsConfigSubstitutions &            substitutions,
                                       std::string &                           file,
                                       std::function<int(std::string const &)> override_confirm,
                                       ForwardCompatibilitySubstitutionRule    rule,
                                       int &                                   overwrite,
                                       std::vector<std::string> &              result,
                                       PresetImportSkip *                      skipped)
{
    try {
        DynamicPrintConfig config;
        // BBS: change to json format
        // ConfigSubstitutions config_substitutions = config.load_from_ini(preset.file, substitution_rule);
        std::map<std::string, std::string> key_values;
        std::string                        reason;
        ConfigSubstitutions                config_substitutions = config.load_from_json(file, rule, key_values, reason);
        std::string                        name                 = key_values[BBL_JSON_KEY_NAME];
        std::string                        version_str          = key_values[BBL_JSON_KEY_VERSION];
        if (untrusted_config_filter)
            untrusted_config_filter(name.empty() ? file : name, config);
        boost::optional<Semver>            version              = Semver::parse(version_str);
        if (!version) {
            // Skipped as before, now with a word in the log and a count in the import's result.
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(" %1% (%2%) not imported: its version \"%3%\" cannot be read") % name % file % version_str;
            if (skipped) *skipped = PresetImportSkip::BadVersion;
            return false;
        }

        PresetCollection *collection = nullptr;
        if (config.has("printer_settings_id"))
            collection = &printers;
        else if (config.has("print_settings_id"))
            collection = &prints;
        else if (config.has("filament_settings_id"))
            collection = &filaments;
        if (collection == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset type is unknown, not loading: " << name;
            return false;
        }
        // The name becomes <preset dir>/<name>.json: a name such as "..\..\x" must not climb out of it (Orca #15608).
        if (!untrusted::is_relative_name_within_root(name, fs::path(collection->m_dir_path))) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset name escapes the preset directory, not loading: " << name;
            return false;
        }
        Preset *           inherit_preset  = nullptr;
        ConfigOption *     inherits_config = config.option(BBL_JSON_KEY_INHERITS);
        std::string        inherits_value;
        if (inherits_config) {
            ConfigOptionString *option_str = dynamic_cast<ConfigOptionString *>(inherits_config);
            inherits_value                 = option_str->value;
            inherit_preset                 = collection->find_preset2(inherits_value);
        }
        if (!inherit_preset) {
            // We support custom root preset now
            auto inherits_config2 = dynamic_cast<ConfigOptionString *>(inherits_config);
            if (inherits_config2 && !inherits_config2->value.empty()) {
                // Not now: the parent may be another preset of this import, imported in a later pass (import_presets).
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(", can not find inherit preset for user preset %1% yet") % name;
                if (skipped) *skipped = PresetImportSkip::MissingParent;
                return false;
            }
        }

        if (overwrite == 0) overwrite = 1;
        if (auto p = collection->find_preset(name, false)) {
            if (p->is_default || p->is_system) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset already present and is system preset, not loading: " << name;
                return false;
            }
            if (overwrite != 2 && overwrite != 3) overwrite = override_confirm(name); //3: yes to all  2: no to all
        }
        if (overwrite == 0 || overwrite == 2) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " Preset already present, not loading: " << name;
            return false;
        }

        DynamicPrintConfig new_config;
        if (inherit_preset) {
            new_config = inherit_preset->config;
        } else {
            // Find a default preset for the config. The PrintPresetCollection provides different default preset based on the "printer_technology" field.
            const Preset &default_preset = collection->default_preset_for(config);
            new_config                   = default_preset.config;
        }
        new_config.apply(std::move(config));

        Preset &preset     = collection->load_preset(collection->path_from_name(name, inherit_preset == nullptr), name, std::move(new_config), false);
        if (key_values.find(BBL_JSON_KEY_FILAMENT_ID) != key_values.end())
            preset.filament_id = key_values[BBL_JSON_KEY_FILAMENT_ID];
        preset.is_external = true;
        preset.version     = *version;
        // Ultra: redone with the renamed_from lookup the first find used, else a preset on a renamed parent
        // lost its base_id and was saved whole instead of as its difference.
        inherit_preset     = collection->find_preset2(inherits_value, false); // pointer maybe wrong after insert, redo find
        if (inherit_preset) preset.base_id = inherit_preset->setting_id;
        if (collection->type() == Preset::TYPE_FILAMENT)
            preset.filament_id = collection->resolve_saved_filament_id(preset.filament_id, inherit_preset, preset.config);
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << preset.name << " have filament_id: " << preset.filament_id << " and base_id: " << preset.base_id;
        Preset::normalize(preset.config);
        // Report configuration fields, which are misplaced into a wrong group.
        const Preset &default_preset = collection->default_preset_for(new_config);
        std::string   incorrect_keys = Preset::remove_invalid_keys(preset.config, default_preset.config);
        if (!incorrect_keys.empty()) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << "Error in a preset file: The preset \"" << preset.file
                                     << "\" contains the following incorrect keys: " << incorrect_keys << ", which were removed";
        }
        Preset::log_ignored_foreign_keys();
        if (!config_substitutions.empty())
            substitutions.push_back({name, collection->type(), PresetConfigSubstitutions::Source::UserFile, file, std::move(config_substitutions)});

        preset.save(inherit_preset ? &inherit_preset->config : nullptr);
        result.push_back(file);
    } catch (const std::ifstream::failure &err) {
        ++m_errors;
        BOOST_LOG_TRIVIAL(error) << boost::format("The config cannot be loaded: %1%. Reason: %2%") % file % err.what();
    } catch (const std::runtime_error &err) {
        ++m_errors;
        BOOST_LOG_TRIVIAL(error) << boost::format("Failed importing config file: %1%. Reason: %2%") % file % err.what();
    }
    return true;
}

//BBS save user preset to user_id preset folder
void PresetBundle::save_user_presets(AppConfig& config, std::vector<std::string>& need_to_delete_list)
{
    std::string user_sub_folder = DEFAULT_USER_FOLDER_NAME;
    if (!config.get("preset_folder").empty())
        user_sub_folder = config.get("preset_folder");
    //BBS: change directory by design
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/"+ user_sub_folder;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, save to %1%")%dir_user_presets;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder))
        fs::create_directory(user_folder);

    fs::path folder(dir_user_presets);
    if (!fs::exists(folder))
        fs::create_directory(folder);

    this->prints.save_user_presets(dir_user_presets, PRESET_PRINT_NAME, need_to_delete_list);
    this->filaments.save_user_presets(dir_user_presets, PRESET_FILAMENT_NAME, need_to_delete_list);
    this->printers.save_user_presets(dir_user_presets, PRESET_PRINTER_NAME, need_to_delete_list);
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished");
}

//BBS: save user preset to user_id preset folder
void PresetBundle::update_user_presets_directory(const std::string preset_folder)
{
    //BBS: change directory by design
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/"+ preset_folder;

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, update directory to %1%")%dir_user_presets;

    fs::path user_folder(data_dir() + "/" + PRESET_USER_DIR);
    if (!fs::exists(user_folder))
        fs::create_directory(user_folder);

    fs::path folder(dir_user_presets);
    if (!fs::exists(folder))
        fs::create_directory(folder);

    this->prints.update_user_presets_directory(dir_user_presets, PRESET_PRINT_NAME);
    this->filaments.update_user_presets_directory(dir_user_presets, PRESET_FILAMENT_NAME);
    this->printers.update_user_presets_directory(dir_user_presets, PRESET_PRINTER_NAME);
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished");
}

void PresetBundle::remove_user_presets_directory(const std::string preset_folder)
{
    const std::string dir_user_presets = data_dir() + "/" + PRESET_USER_DIR + "/" + preset_folder;

    if (preset_folder.empty()) {
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": preset_folder is empty, no need to remove directory : %1%") % dir_user_presets;
        return;
    }
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, delete directory : %1%") % dir_user_presets;
    fs::path folder(dir_user_presets);
    InstanceLock instance_lock(user_presets_lock_path());
    if (fs::exists(folder)) {
        fs::remove_all(folder);
    }
}

void PresetBundle::update_system_preset_setting_ids(std::map<std::string, std::map<std::string, std::string>>& system_presets)
{
    for (auto iterator: system_presets)
    {
        std::string name = iterator.first;
        std::map<std::string, std::string>& value_map = iterator.second;
        //get the type first
        std::map<std::string, std::string>::iterator type_iter = value_map.find(BBL_JSON_KEY_TYPE);
        if (type_iter == value_map.end()) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find type for setting %1%")%name;
            continue;
        }
        PresetCollection *preset_collection = nullptr;
        // Bambu Studio #12582: each type goes to its own collection (all three branches tested "printer").
        if (type_iter->second == PRESET_IOT_PRINT_TYPE) {
            preset_collection = &(this->prints);
        }
        else if (type_iter->second == PRESET_IOT_FILAMENT_TYPE) {
            preset_collection = &(this->filaments);
        }
        else if (type_iter->second == PRESET_IOT_PRINTER_TYPE) {
            preset_collection = &(this->printers);
        }
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("invalid type %1% for setting %2%") %type_iter->second %name;
            continue;
        }
        std::string setting_id;
        if (value_map.count(BBL_JSON_KEY_SETTING_ID) > 0)
            setting_id = value_map[BBL_JSON_KEY_SETTING_ID];
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(" can not find setting_id for setting %1%")%name;
            continue;
        }
        Preset* preset = preset_collection->find_preset(name, false, true);
        if (preset) {
            if (!preset->setting_id.empty() && (preset->setting_id.compare(setting_id) != 0)) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << boost::format("name %1%, local setting_id %2% is different with remote id %3%")
                    %preset->name %preset->setting_id %setting_id;
            }
            else if (preset->setting_id.empty())
                preset->setting_id = setting_id;
        }
        else {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format("can not find setting %1% in system presets, type %2%") %name %type_iter->second;
            continue;
        }
    }
    return;
}

//BBS: validate printers from previous project
static std::set<std::string> gcodes_key_set =  {"filament_end_gcode", "filament_start_gcode", "change_filament_gcode", "layer_change_gcode", "machine_end_gcode", "machine_pause_gcode", "machine_start_gcode",
            "template_custom_gcode", "printing_by_object_gcode", "before_layer_change_gcode", "time_lapse_gcode"};
int PresetBundle::validate_presets(const std::string &file_name, DynamicPrintConfig& config, std::set<std::string>& different_gcodes)
{
    bool    validated = false;
    std::vector<std::string> inherits_values                        = config.option<ConfigOptionStrings>("inherits_group", true)->values;
    std::vector<std::string> filament_preset_name                   = config.option<ConfigOptionStrings>("filament_settings_id", true)->values;
    std::string printer_preset                                      = config.option<ConfigOptionString>("printer_settings_id", true)->value;
    bool has_different_settings_to_system                           = config.option("different_settings_to_system")?true:false;
    std::vector<std::string> different_values;
    int     ret = VALIDATE_PRESETS_SUCCESS;

    if (has_different_settings_to_system)
        different_values = config.option<ConfigOptionStrings>("different_settings_to_system", true)->values;

    //PrinterTechnology printer_technology = Preset::printer_technology(config);
    size_t filament_count = config.option<ConfigOptionFloats>("filament_diameter")->values.size();
    inherits_values.resize(filament_count + 2, std::string());
    different_values.resize(filament_count + 2, std::string());
    filament_preset_name.resize(filament_count, std::string());

    std::string printer_inherits = inherits_values[filament_count + 1];

    validated = this->printers.validate_preset(printer_preset, printer_inherits);
    if (!validated) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found the printer preset not inherit from system") % file_name;
        different_gcodes.emplace(printer_preset);
        ret = VALIDATE_PRESETS_PRINTER_NOT_FOUND;
    }
    for(unsigned int index = 0; index < filament_count; index ++)
    {
        std::string filament_preset = filament_preset_name[index];
        // An empty name marks an unused filament slot (3mf arrays are padded to the machine's slot count), not a customized preset
        if (filament_preset.empty())
            continue;
        std::string filament_inherits = inherits_values[index+1];

        validated = this->filaments.validate_preset(filament_preset, filament_inherits);
        if (!validated) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found the filament %2% preset not inherit from system") % file_name %(index+1);
            different_gcodes.emplace(filament_preset);
            ret = VALIDATE_PRESETS_FILAMENTS_NOT_FOUND;
        }
    }

    //self defined presets, return directly
    if (ret)
    {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found self defined presets, count %2%") %file_name %different_gcodes.size();
        return ret;
    }

    for(unsigned int index = 1; index < filament_count; index ++)
    {
        std::string different_settingss = different_values[index];

        std::vector<std::string> different_keys;

        Slic3r::unescape_strings_cstyle(different_settingss, different_keys);

        for (unsigned int j = 0; j < different_keys.size(); j++) {
            if (gcodes_key_set.find(different_keys[j]) != gcodes_key_set.end()) {
                different_gcodes.emplace(different_keys[j]);
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":preset index %1%, different key %2%") %index %different_keys[j];
            }
        }
    }

    if (!different_gcodes.empty())
    {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(":file_name %1%, found different gcodes count %2%") %file_name %different_gcodes.size();
        return VALIDATE_PRESETS_MODIFIED_GCODES;
    }

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(":file_name %1%, validate presets success!") % file_name;

    return VALIDATE_PRESETS_SUCCESS;
}

void PresetBundle::remove_users_preset(AppConfig &config, std::map<std::string, std::map<std::string, std::string>> *my_presets)
{
    auto check_removed = [my_presets, this](Preset &preset) -> bool {
        if (my_presets == nullptr) return true;
        if (my_presets->find(preset.name) != my_presets->end()) return false;
        if (!preset.sync_info.empty()) return false; // syncing, not remove
        if (preset.setting_id.empty()) return false; // no id, not remove
        // Saved preset is removed by another session
        if (preset.is_dirty) {
            preset.setting_id.clear();
            return false;
        }
        preset.remove_files();
        return true;
    };
    std::string preset_folder_user_id = config.get("preset_folder");
    std::string printer_selected_preset_name = printers.get_selected_preset().name;
    bool need_reset_printer_preset = false;
    for (auto it = printers.begin(); it != printers.end();) {
        if (it->is_user() && it->user_id.compare(preset_folder_user_id) == 0 && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":printers erase %1%, type %2%， user_id %3%") % it->name % Preset::get_type_string(it->type) % it->user_id;
            if (it->name == printer_selected_preset_name)
                need_reset_printer_preset = true;
            it = printers.erase(it);
        }
        else {
            it++;
        }
    }

    if (need_reset_printer_preset) {
        std::string default_printer_model = SM_DEFAULT_PRINTER_MODEL;
        std::string default_printer_name;
        for (auto it = printers.begin(); it != printers.end(); it++) {
            if (it->config.has("printer_model")) {
                if (it->config.opt_string("printer_model") == default_printer_model) {
                    default_printer_name = it->name;
                    break;
                }
            }
        }
        printers.select_preset_by_name(default_printer_name, true);
    } else {
        printers.select_preset_by_name(printer_selected_preset_name, false);
    }

    std::string selected_print_name = prints.get_selected_preset().name;
    bool need_reset_print_preset = false;
    // remove preset if user_id is not current user
    for (auto it = prints.begin(); it != prints.end();) {
        if (it->is_user() && it->user_id.compare(preset_folder_user_id) == 0 && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":prints erase %1%, type %2%， user_id %3%")%it->name %Preset::get_type_string(it->type) %it->user_id;
            if (it->name == selected_print_name)
                need_reset_print_preset = true;
            it = prints.erase(it);
        }
        else {
            it++;
        }
    }
    if (need_reset_print_preset && printers.get_selected_preset().config.has("default_print_profile")) {
        std::string default_print_profile_name = printers.get_selected_preset().config.opt_string("default_print_profile");
        prints.select_preset_by_name(default_print_profile_name, true);
    } else {
        prints.select_preset_by_name(selected_print_name, false);
    }

    std::string selected_filament_name = filaments.get_selected_preset().name;
    bool need_reset_filament_preset = false;
    for (auto it = filaments.begin(); it != filaments.end();) {
        if (it->is_user() && it->user_id.compare(preset_folder_user_id) == 0 && check_removed(*it)) {
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(":filaments erase %1%, type %2%， user_id %3%")%it->name %Preset::get_type_string(it->type) %it->user_id;
            if (it->name == selected_filament_name)
                need_reset_filament_preset = true;
            it = filaments.erase(it);
        }
        else {
            it++;
        }
    }
    if (need_reset_filament_preset && printers.get_selected_preset().config.has("default_filament_profile")) {
        const std::vector<std::string>& prefered_filament_profiles = printers.get_selected_preset().config.option<ConfigOptionStrings>("default_filament_profile")->values;
        if (prefered_filament_profiles.size() > 0)
            filaments.select_preset_by_name(prefered_filament_profiles[0], true);
    } else {
        filaments.select_preset_by_name(selected_filament_name, false);
    }

    update_compatible(PresetSelectCompatibleType::Always);

    /* set selected preset */
    for (size_t i = 0; i < filament_presets.size(); ++i)
    {
        auto preset = this->filaments.find_preset(filament_presets[i]);
        if (preset == nullptr)
            filament_presets[i] = filaments.get_selected_preset_name();
    }
}


//BBS: add json related logic, load system presets from json
const std::vector<std::string>& PresetBundle::printer_host_address_keys()
{
    return printer_identity_keys();
}

size_t PresetBundle::blank_system_printer_hosts()
{
    size_t blanked = 0;
    for (auto it = this->printers.lbegin(); it != this->printers.end(); ++it) {
        Preset& preset = *it;
        if (!preset.is_system)
            continue;
        for (const std::string& key : printer_host_address_keys())
            if (ConfigOptionString* opt = preset.config.option<ConfigOptionString>(key); opt != nullptr && !opt->value.empty()) {
                opt->value.clear();
                ++blanked;
            }
    }
    return blanked;
}

std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_presets_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    const bool startup_profile = startup_profile_enabled();
    const auto total_start     = std::chrono::steady_clock::now();

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%")%compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    //BBS: change directory by design
    boost::filesystem::path     dir = (boost::filesystem::path(data_dir()) / PRESET_SYSTEM_DIR).make_preferred();
    if (validation_mode)
        dir = (boost::filesystem::path(data_dir())).make_preferred();

    PresetsConfigSubstitutions  substitutions;
    std::string                 errors_cummulative;
    bool                        first = true;
    std::vector<std::string> vendor_names;
    // store all vendor names in vendor_names
    for (auto& dir_entry : boost::filesystem::directory_iterator(dir)) {
        std::string vendor_file = dir_entry.path().string();
        if (!Slic3r::is_json_file(vendor_file))
            continue;

        std::string vendor_name = dir_entry.path().filename().string();

        // Remove the .json suffix.
        vendor_name.erase(vendor_name.size() - 5);
        vendor_names.push_back(vendor_name);
    }
    // Move ORCA_FILAMENT_LIBRARY to the beginning of the list
    for (size_t i = 0; i < vendor_names.size(); ++ i) {
        if (vendor_names[i] == ORCA_FILAMENT_LIBRARY) {
            std::swap(vendor_names[0], vendor_names[i]);
            break;
        }
    }

    // The vendors are loaded in two stages so the parse work can go wide while the
    // observable result stays byte-identical to the old sequential loop.
    //
    // Stage A - the first vendor (always ORCA_FILAMENT_LIBRARY, swapped to the front
    // above) is loaded straight into *this*, sequentially. It is the one vendor that
    // MUST go first: it fills this->m_config_maps / m_filament_id_maps, the shared
    // base every later vendor resolves its "inherits" against.
    //
    // Stage B - every remaining vendor is parsed into its own fresh PresetBundle, which
    // is exactly what the old loop did per iteration ("PresetBundle other"). Those
    // parses never touch each other: a worker writes only into its own bundle, and the
    // only thing it reads from *this* is the already-complete, no-longer-written
    // m_config_maps of stage A. So they can run in parallel.
    //
    // Stage C - the loaded bundles are merged into *this* one at a time, in the original
    // vendor order, by the same merge_presets call the old loop used. Preset ordering,
    // duplicate reporting, substitution order and m_errors accumulation are therefore
    // unchanged; only the parsing overlaps.
    //
    // A per-vendor progress callback still has a natural home: stage C runs on the
    // calling thread, once per vendor, in order - see the commit-time hook below.
    auto load_one_vendor_into = [&](PresetBundle &target, const std::string &vendor_name,
                                    PresetBundle *base) -> std::pair<PresetsConfigSubstitutions, std::string> {
        PresetsConfigSubstitutions vendor_substitutions;
        std::string                vendor_error;
        try {
            append(vendor_substitutions,
                   target.load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem, compatibility_rule, base).first);
        } catch (const std::runtime_error &err) {
            if (validation_mode)
                throw;
            vendor_error = std::string(err.what()) + "\n";
        }
        return std::make_pair(std::move(vendor_substitutions), std::move(vendor_error));
    };

    // Vendors this run actually loads, in the original order.
    std::vector<std::string> loaded_vendors;
    loaded_vendors.reserve(vendor_names.size());
    for (const auto &vendor_name : vendor_names) {
        if (validation_mode && !vendor_to_validate.empty() && vendor_name != vendor_to_validate && vendor_name != ORCA_FILAMENT_LIBRARY)
            continue;
        loaded_vendors.push_back(vendor_name);
    }

    std::vector<long long> vendor_ms(loaded_vendors.size(), 0);

    // Stage A: the base vendor, into *this*.
    if (!loaded_vendors.empty()) {
        const auto vendor_start = std::chrono::steady_clock::now();
        notify_progress();
        auto       result       = load_one_vendor_into(*this, loaded_vendors.front(), nullptr);
        append(substitutions, std::move(result.first));
        errors_cummulative += result.second;
        first = false;
        vendor_ms[0] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - vendor_start).count();
    }

    // Stage B: the remaining vendors, in parallel, each into its own bundle.
    const size_t                               parallel_count = loaded_vendors.empty() ? 0 : loaded_vendors.size() - 1;
    std::vector<std::unique_ptr<PresetBundle>> pending(parallel_count);
    std::vector<PresetsConfigSubstitutions>    pending_substitutions(parallel_count);
    std::vector<std::string>                   pending_errors(parallel_count);
    // A worker may throw in validation_mode; rethrow it on the calling thread, keeping
    // the earliest vendor's exception so validation still fails on the same file.
    std::vector<std::exception_ptr>            pending_exceptions(parallel_count);

    if (parallel_count > 0) {
        auto load_index = [&](size_t i) {
            const auto vendor_start = std::chrono::steady_clock::now();
            pending[i] = std::make_unique<PresetBundle>();
            pending[i]->set_is_validation_mode(validation_mode);
            pending[i]->set_vendor_to_validate(vendor_to_validate);
            try {
                auto result = load_one_vendor_into(*pending[i], loaded_vendors[i + 1], this);
                pending_substitutions[i] = std::move(result.first);
                pending_errors[i]        = std::move(result.second);
            } catch (...) {
                pending_exceptions[i] = std::current_exception();
            }
            vendor_ms[i + 1] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - vendor_start).count();
        };

        // ORCA_PRESET_LOAD_SEQUENTIAL=1 forces the old one-vendor-at-a-time path. It
        // exists so the parallel and sequential loads can be measured from the same
        // binary, and as an escape hatch if a vendor tree ever turns out to misbehave
        // under concurrency in the field. The two paths produce identical results by
        // construction - stage C is the same either way. Tests switch it with
        // set_sequential_load_override().
        const bool force_sequential = PresetBundle::sequential_load();

        if (parallel_count == 1 || force_sequential) {
            for (size_t i = 0; i < parallel_count; ++i)
                load_index(i);
        } else {
            auto run_all = [&] {
                tbb::parallel_for(tbb::blocked_range<size_t>(0, parallel_count, 1),
                                  [&](const tbb::blocked_range<size_t> &range) {
                                      for (size_t i = range.begin(); i != range.end(); ++i)
                                          load_index(i);
                                  });
            };
            if (m_progress_callback) {
                // A GUI is animating a splash from the calling thread. parallel_for would
                // conscript that thread as a worker and freeze the animation for the whole
                // stage, so run the workers from a helper thread and keep pumping the hook
                // here. The workers never call the hook: pending[] bundles have no callback.
                std::atomic<bool> done{false};
                std::thread       runner([&] { run_all(); done.store(true); });
                while (!done.load()) {
                    notify_progress();
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                }
                runner.join();
            } else {
                run_all();
            }
        }
    }

    // Stage C: merge in the original vendor order, on the calling thread.
    for (size_t i = 0; i < parallel_count; ++i) {
        const std::string &vendor_name = loaded_vendors[i + 1];
        notify_progress();
        if (pending_exceptions[i]) {
            // validation_mode only - the sequential loop rethrew here too.
            std::rethrow_exception(pending_exceptions[i]);
        }
        append(substitutions, std::move(pending_substitutions[i]));
        errors_cummulative += pending_errors[i];
        if (!pending[i])
            continue;
        std::vector<std::string> duplicates = this->merge_presets(std::move(*pending[i]));
        pending[i].reset();
        if (!duplicates.empty()) {
            errors_cummulative += "Found duplicated settings in vendor " + vendor_name + "'s json file lists: ";
            for (size_t d = 0; d < duplicates.size(); ++d) {
                if (d > 0)
                    errors_cummulative += ", ";
                errors_cummulative += duplicates[d];
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Found duplicated preset: " + duplicates[d] + " in vendor: " + vendor_name + ": ";
            }
        }
    }

    if (startup_profile) {
        for (size_t i = 0; i < loaded_vendors.size(); ++i)
            startup_profile_log("PresetBundle::load_system_presets_from_json vendor=" + loaded_vendors[i] +
                                " vendor_ms=" + std::to_string(vendor_ms[i]));
    }

    if (first) {
		// No config bundle loaded, reset.
		this->reset(false);
	}

    // Edge, agent test mode (owner D2): no system printer preset of a test copy carries a printer address.
    if (AgentTestMode::enabled()) {
        const size_t blanked = this->blank_system_printer_hosts();
        BOOST_LOG_TRIVIAL(info) << "agent test mode: emptied " << blanked << " printer host values in system printer presets";
    }

    this->update_system_maps();
    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%")%errors_cummulative;
    if (startup_profile) {
        const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - total_start).count();
        startup_profile_log("PresetBundle::load_system_presets_from_json end vendor_count=" + std::to_string(vendor_names.size()) +
                            " total_ms=" + std::to_string(total_ms));
    }
    filaments.log_printer_alias_duplicates();
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_models_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%") % compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    boost::filesystem::path    dir = (boost::filesystem::path(resources_dir()) / "profiles").make_preferred();
    PresetsConfigSubstitutions substitutions;
    std::string                errors_cummulative;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir)) {
        std::string vendor_file = dir_entry.path().string();
        if (Slic3r::is_json_file(vendor_file)) {
            std::string vendor_name = dir_entry.path().filename().string();
            // Remove the .json suffix.
            vendor_name.erase(vendor_name.size() - 5);
            try {
                // Load the config bundle, flatten it.
                append(substitutions, load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadVendorOnly, compatibility_rule).first);
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%") % errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

std::pair<PresetsConfigSubstitutions, std::string> PresetBundle::load_system_filaments_json(ForwardCompatibilitySubstitutionRule compatibility_rule)
{
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, compatibility_rule %1%") % compatibility_rule;
    if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSystemSilent)
        // Loading system presets, don't log substitutions.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::EnableSilent;
    else if (compatibility_rule == ForwardCompatibilitySubstitutionRule::EnableSilentDisableSystem)
        // Loading system presets, throw on unknown option value.
        compatibility_rule = ForwardCompatibilitySubstitutionRule::Disable;

    // Here the vendor specific read only Config Bundles are stored.
    boost::filesystem::path    dir = (boost::filesystem::path(resources_dir()) / "profiles").make_preferred();
    PresetsConfigSubstitutions substitutions;
    std::string                errors_cummulative;
    bool                       first = true;
    for (auto &dir_entry : boost::filesystem::directory_iterator(dir)) {
        std::string vendor_file = dir_entry.path().string();
        if (Slic3r::is_json_file(vendor_file)) {
            std::string vendor_name = dir_entry.path().filename().string();
            // Remove the .json suffix.
            vendor_name.erase(vendor_name.size() - 5);
            try {
                if (first) {
                    // Reset this PresetBundle and load the first vendor config.
                    append(substitutions, this->load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem | PresetBundle::LoadFilamentOnly, compatibility_rule).first);
                    first = false;
                } else {
                    // Load the other vendor configs, merge them with this PresetBundle.
                    // Report duplicate profiles.
                    PresetBundle other;
                    append(substitutions, other.load_vendor_configs_from_json(dir.string(), vendor_name, PresetBundle::LoadSystem | PresetBundle::LoadFilamentOnly, compatibility_rule).first);
                    std::vector<std::string> duplicates = this->merge_presets(std::move(other));
                    if (!duplicates.empty()) {
                        errors_cummulative += "Found duplicated settings in vendor " + vendor_name + "'s json file lists: ";
                        for (size_t i = 0; i < duplicates.size(); ++i) {
                            if (i > 0) errors_cummulative += ", ";
                            errors_cummulative += duplicates[i];
                        }
                    }
                }
            } catch (const std::runtime_error &err) {
                errors_cummulative += err.what();
                errors_cummulative += "\n";
            }
        }
    }

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" finished, errors_cummulative %1%") % errors_cummulative;
    return std::make_pair(std::move(substitutions), errors_cummulative);
}

VendorProfile PresetBundle::get_custom_vendor_models() const
{
    VendorProfile vendor;
    vendor.name = PRESET_CUSTOM_VENDOR;
    vendor.id   = PRESET_CUSTOM_VENDOR;
    for (auto &preset : printers.get_presets()) {
        if (preset.is_system) continue;
        if (printers.get_preset_base(preset) != &preset) continue;
        if (preset.is_default) continue;
        auto model = preset.config.opt_string("printer_model");
        auto variant = preset.config.opt_string("printer_variant");
        auto iter_model = std::find_if(vendor.models.begin(), vendor.models.end(), [model](VendorProfile::PrinterModel &m) {
            return m.name == model;
        });
        if (iter_model == vendor.models.end()) {
            iter_model = vendor.models.emplace(vendor.models.end(), VendorProfile::PrinterModel{});
            iter_model->id       = model;
            iter_model->name     = model;
            iter_model->variants = {VendorProfile::PrinterVariant(variant)};
        } else {
            iter_model->variants.push_back(VendorProfile::PrinterVariant(variant));
        }
    }
    return vendor;
}

// Merge one vendor's presets with the other vendor's presets, report duplicates.
std::vector<std::string> PresetBundle::merge_presets(PresetBundle &&other)
{
    this->vendors.insert(other.vendors.begin(), other.vendors.end());
    std::vector<std::string> duplicate_prints        = this->prints       .merge_presets(std::move(other.prints),        this->vendors);
    std::vector<std::string> duplicate_sla_prints    = this->sla_prints   .merge_presets(std::move(other.sla_prints),    this->vendors);
    std::vector<std::string> duplicate_filaments     = this->filaments    .merge_presets(std::move(other.filaments),     this->vendors);
    std::vector<std::string> duplicate_sla_materials = this->sla_materials.merge_presets(std::move(other.sla_materials), this->vendors);
    std::vector<std::string> duplicate_printers      = this->printers     .merge_presets(std::move(other.printers),      this->vendors);
	append(this->obsolete_presets.prints,        std::move(other.obsolete_presets.prints));
	append(this->obsolete_presets.sla_prints,    std::move(other.obsolete_presets.sla_prints));
	append(this->obsolete_presets.filaments,     std::move(other.obsolete_presets.filaments));
    append(this->obsolete_presets.sla_materials, std::move(other.obsolete_presets.sla_materials));
	append(this->obsolete_presets.printers,      std::move(other.obsolete_presets.printers));
	append(duplicate_prints, std::move(duplicate_sla_prints));
	append(duplicate_prints, std::move(duplicate_filaments));
    append(duplicate_prints, std::move(duplicate_sla_materials));
    append(duplicate_prints, std::move(duplicate_printers));
    m_errors += other.m_errors;
    return duplicate_prints;
}

void PresetBundle::update_system_maps()
{
    this->prints 	   .update_map_system_profile_renamed();
    this->sla_prints   .update_map_system_profile_renamed();
    this->filaments    .update_map_system_profile_renamed();
    this->sla_materials.update_map_system_profile_renamed();
    this->printers     .update_map_system_profile_renamed();

    this->prints       .update_map_alias_to_profile_name();
    this->sla_prints   .update_map_alias_to_profile_name();
    this->filaments    .update_map_alias_to_profile_name();
    this->sla_materials.update_map_alias_to_profile_name();

    this->filaments.update_library_profile_excluded_from();
}

static inline std::string remove_ini_suffix(const std::string &name)
{
    std::string out = name;
    if (boost::iends_with(out, ".ini"))
        out.erase(out.end() - 4, out.end());
    return out;
}

void PresetBundle::install_missing_variants_for_enabled_models(AppConfig &config)
{
    for (const auto &vendor_entry : this->vendors) {
        const VendorProfile &vendor_profile = vendor_entry.second;
        if (!vendor_profile.valid())
            continue;
        for (const auto &model : vendor_profile.models) {
            if (model.variants.size() <= 1)
                continue;
            bool any_enabled = false;
            for (const auto &v : model.variants) {
                if (config.get_variant(vendor_profile.id, model.id, v.name)) {
                    any_enabled = true;
                    break;
                }
            }
            if (!any_enabled)
                continue;
            for (const auto &v : model.variants)
                config.set_variant(vendor_profile.id, model.id, v.name, true);
        }
    }
}

// Set the "enabled" flag for printer vendors, printer models and printer variants
// based on the user configuration.
// If the "vendor" section is missing, enable all models and variants of the particular vendor.
void PresetBundle::load_installed_printers(AppConfig &config)
{
    this->install_missing_variants_for_enabled_models(config);
	this->update_system_maps();
    for (auto &preset : printers)
        preset.set_visible_from_appconfig(config);
}

std::string PresetBundle::get_filament_name_by_alias_for_slot(const std::string &alias, size_t filament_slot,
                                                              bool prefer_printer_specific) const
{
    // filament_preset_fits_slot narrows nothing unless the machine really carries different nozzle sizes,
    // so on every other machine this is the plain alias lookup.
    auto fits = [this, filament_slot](const Preset &preset) {
        return filament_preset_fits_slot(preset, printers, unsigned(filament_slot + 1));
    };
    if (prefer_printer_specific) {
        // The sidebar shows system filaments by alias, so "Panchroma CoPE @System" and "Panchroma CoPE @U1"
        // share one row. On a system printer Orca's excluded_from already makes the generic one incompatible,
        // but a user copy of the printer ("Snapmaker U1 (0.4 nozzle) - Copy") is compatible with both, and the
        // generic one sorts first. Take the printer's own when there is one.
        const std::string name = filaments.get_preset_name_by_alias(alias, [&fits](const Preset &preset) {
            return fits(preset) && !is_generic_library_filament(preset);
        });
        if (const Preset *preset = filaments.find_preset(name, false); preset != nullptr && preset->alias == alias &&
                                                                       !is_generic_library_filament(*preset) && fits(*preset))
            return name;
    }
    return filaments.get_preset_name_by_alias(alias, fits);
}

bool PresetBundle::is_generic_library_filament(const Preset &preset)
{
    if (preset.type != Preset::TYPE_FILAMENT || !preset.is_system || preset.vendor == nullptr ||
        preset.vendor->name != ORCA_FILAMENT_LIBRARY)
        return false;
    const auto *compatible_printers = preset.config.option<ConfigOptionStrings>("compatible_printers");
    return compatible_printers == nullptr || compatible_printers->values.empty();
}

static std::string first_string_value(const Preset &preset, const char *key)
{
    if (const auto *opt = preset.config.option<ConfigOptionStrings>(key); opt != nullptr && !opt->values.empty())
        return opt->values.front();
    return {};
}

bool PresetBundle::generic_filament_matches(const Preset &generic, const Preset &specific)
{
    if (generic.alias.empty() || specific.alias.empty())
        return false;
    if (generic.alias == specific.alias)
        return true;
    // Polymaker renamed its Fiberon line with the fibre percentage ("Fiberon PA6-CF" -> "Fiberon PA6-CF20");
    // the Orca library keeps the old name, the printer vendors ship the new one. A digits-only suffix plus
    // the same vendor and type keeps "PolyLite PLA" apart from "PolyLite PLA Pro".
    if (specific.alias.size() <= generic.alias.size() || !boost::starts_with(specific.alias, generic.alias))
        return false;
    for (size_t i = generic.alias.size(); i < specific.alias.size(); ++i)
        if (!std::isdigit(static_cast<unsigned char>(specific.alias[i])))
            return false;
    const std::string vendor = first_string_value(generic, "filament_vendor");
    const std::string type   = first_string_value(generic, "filament_type");
    return !vendor.empty() && !type.empty() && vendor == first_string_value(specific, "filament_vendor") &&
           type == first_string_value(specific, "filament_type");
}

PresetBundle::FilamentAliasRank PresetBundle::filament_alias_rank(const PresetCollection &filaments, const Preset &candidate,
                                                                 const std::string &alias)
{
    if (alias.empty() || candidate.is_default || candidate.is_external)
        return FilamentAliasRank::None;
    if (candidate.alias == alias) {
        if (is_generic_library_filament(candidate))
            return FilamentAliasRank::Generic;
        return candidate.is_system ? FilamentAliasRank::PrinterSpecific : FilamentAliasRank::UserDerived;
    }
    // User presets carry no alias of their own ("Just system presets have aliases"): take their parent's.
    if (candidate.alias.empty() && !candidate.is_system) {
        const auto *inherits = dynamic_cast<const ConfigOptionString *>(candidate.config.option("inherits"));
        if (inherits != nullptr && !inherits->value.empty()) {
            const Preset *parent = const_cast<PresetCollection &>(filaments).find_preset(inherits->value, false, true);
            if (parent != nullptr && parent->alias == alias)
                return FilamentAliasRank::UserDerived;
        }
    }
    return FilamentAliasRank::None;
}

std::vector<PresetBundle::FilamentGenericFallback> PresetBundle::filament_generic_fallbacks(const std::vector<std::string> &before) const
{
    std::vector<FilamentGenericFallback> out;
    auto &collection = const_cast<PresetCollection &>(filaments);
    for (size_t i = 0; i < std::min(before.size(), filament_presets.size()); ++i) {
        if (before[i] == filament_presets[i])
            continue;
        const Preset *from = collection.find_preset(before[i], false, true);
        const Preset *to   = collection.find_preset(filament_presets[i], false, true);
        if (from != nullptr && to != nullptr && !is_generic_library_filament(*from) && is_generic_library_filament(*to))
            out.push_back({ i, before[i], filament_presets[i] });
    }
    return out;
}

std::set<std::string> PresetBundle::shadowed_generic_filaments(const std::vector<unsigned int> &filament_ids) const
{
    std::set<std::string> out;
    // The printer's own system presets that are listed today (installed and compatible).
    std::vector<const Preset *> specific;
    for (const Preset &preset : filaments)
        if (preset.is_system && preset.is_visible && preset.is_compatible && !is_generic_library_filament(preset))
            specific.push_back(&preset);
    if (specific.empty())
        return out;
    for (const Preset &generic : filaments) {
        if (!generic.is_visible || !generic.is_compatible || !is_generic_library_filament(generic))
            continue;
        std::vector<const Preset *> matches;
        for (const Preset *s : specific)
            if (generic_filament_matches(generic, *s))
                matches.push_back(s);
        if (matches.empty())
            continue;
        bool every_slot = true;
        for (unsigned int id : filament_ids) {
            if (std::none_of(matches.begin(), matches.end(),
                             [this, id](const Preset *s) { return filament_preset_fits_slot(*s, printers, id); })) {
                every_slot = false;
                break;
            }
        }
        if (every_slot)
            out.insert(generic.name);
    }
    return out;
}

const std::string& PresetBundle::get_preset_name_by_alias( const Preset::Type& preset_type, const std::string& alias) const
{
    // there are not aliases for Printers profiles
    if (preset_type == Preset::TYPE_PRINTER || preset_type == Preset::TYPE_INVALID)
        return alias;

    const PresetCollection& presets = preset_type == Preset::TYPE_PRINT     ? prints :
                                      preset_type == Preset::TYPE_SLA_PRINT ? sla_prints :
                                      preset_type == Preset::TYPE_FILAMENT  ? filaments :
                                      sla_materials;

    return presets.get_preset_name_by_alias(alias);
}

//BBS: get filament required hrc by filament type
const int PresetBundle::get_required_hrc_by_filament_type(const std::string& filament_type) const
{
    static std::unordered_map<std::string, int>filament_type_to_hrc;
    if (filament_type_to_hrc.empty()) {
        for (auto iter = filaments.m_presets.begin(); iter != filaments.m_presets.end(); iter++) {
            if (iter->vendor && iter->vendor->id == "BBL") {
                if (iter->config.has("filament_type") && iter->config.has("required_nozzle_HRC")) {
                    auto type = iter->config.opt_string("filament_type", 0);
                    auto hrc = iter->config.opt_int("required_nozzle_HRC", 0);
                    filament_type_to_hrc[type] = hrc;
                }
            }
        }
    }
    auto iter = filament_type_to_hrc.find(filament_type);
    if (iter != filament_type_to_hrc.end())
        return iter->second;
    else
        return 0;
}

//BBS: add project embedded preset logic
void PresetBundle::save_changes_for_preset(const std::string& new_name, Preset::Type type,
                                           const std::vector<std::string>& unselected_options, bool save_to_project,
                                           ProjectPresetPrinters project_printers)
{
    PresetCollection& presets = type == Preset::TYPE_PRINT          ? prints :
                                type == Preset::TYPE_SLA_PRINT      ? sla_prints :
                                type == Preset::TYPE_FILAMENT       ? filaments :
                                type == Preset::TYPE_SLA_MATERIAL   ? sla_materials : printers;

    // if we want to save just some from selected options
    if (!unselected_options.empty()) {
        // revert unselected options to the old values
        presets.get_edited_preset().config.apply_only(presets.get_selected_preset().config, unselected_options);
    }

    // Save the preset into Slic3r::data_dir / presets / section_name / preset_name.ini
    //BBS: add project embedded preset logic
    //presets.save_current_preset(new_name);
    // Edge: "Use for every printer" unticked on a user preset binds it to the selected printer's system base.
    const std::string bind_printer = project_printers == ProjectPresetPrinters::ThisPrinter ? printers.get_selected_preset_base().name : std::string();
    presets.save_current_preset(new_name, false, save_to_project, nullptr, nullptr, project_printers, bind_printer);
    // Mark the print & filament enabled if they are compatible with the currently selected preset.
    // If saving the preset changes compatibility with other presets, keep the now incompatible dependent presets selected, however with a "red flag" icon showing that they are no more compatible.
    update_compatible(PresetSelectCompatibleType::Never);

    if (type == Preset::TYPE_FILAMENT) {
        // synchronize the first filament presets.
        set_filament_preset(0, filaments.get_selected_preset_name());
    }
}

std::vector<std::string> filaments_to_auto_enable(
    const std::vector<FilamentVariantCandidate> &candidates,
    const std::set<std::string>                 &already_enabled_names)
{
    // Which groups (vendor + alias) have at least one member already enabled? Only system
    // members count, matching set_visible_from_appconfig / the guide, which only ever look at
    // system presets here.
    std::unordered_set<std::string> group_has_enabled_member;
    group_has_enabled_member.reserve(candidates.size());
    for (const FilamentVariantCandidate &c : candidates)
        if (c.is_system && already_enabled_names.count(c.name))
            group_has_enabled_member.insert(c.group_key);

    std::vector<std::string> to_enable;
    for (const FilamentVariantCandidate &c : candidates) {
        if (!c.is_system)
            continue;
        if (already_enabled_names.count(c.name))
            continue; // already enabled (or explicitly disabled by the user - either way, leave it)
        if (!c.compatible_with_installed_printer)
            continue;
        if (group_has_enabled_member.count(c.group_key))
            to_enable.push_back(c.name);
    }
    return to_enable;
}

void PresetBundle::load_installed_filaments(AppConfig &config)
{
    //if (! config.has_section(AppConfig::SECTION_FILAMENTS)
    //    || config.get_section(AppConfig::SECTION_FILAMENTS).empty()) {
        // Compatibility with the PrusaSlicer 2.1.1 and older, where the filament profiles were not installable yet.
        // Find all filament profiles, which are compatible with installed printers, and act as if these filament profiles
        // were installed.
        std::unordered_set<const Preset*> compatible_filaments;
        for (const Preset &printer : printers)
            if (printer.is_visible && printer.printer_technology() == ptFFF && printer.vendor && (!printer.vendor->models.empty())) {
                bool add_default_materials = true;
                if (config.has_section(AppConfig::SECTION_FILAMENTS))
                {
                    const std::map<std::string, std::string>& installed_filament = config.get_section(AppConfig::SECTION_FILAMENTS);
                    for (auto filament_iter : installed_filament)
                    {
                        Preset* filament = filaments.find_preset(filament_iter.first, false, true);
                        if (filament && is_compatible_with_printer(PresetWithVendorProfile(*filament, filament->vendor), PresetWithVendorProfile(printer, printer.vendor)))
                        {

                            //already has compatible filament
                            add_default_materials = false;
                            break;
                        }
                    }
                }

                if (!add_default_materials)
                    continue;

                const VendorProfile::PrinterModel *printer_model = PresetUtils::system_printer_model(printer);
                if (!printer_model) {
                    BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": can not find printer_model for printer %1%")%printer.name;
                    continue;
                }
                for (auto default_filament: printer_model->default_materials)
                {
                    Preset* filament = filaments.find_preset(default_filament, false, true);
                    if (filament && filament->is_system)
                        compatible_filaments.insert(filament);
                }
                //const PresetWithVendorProfile printer_with_vendor_profile = printers.get_preset_with_vendor_profile(printer);
                //for (const Preset &filament : filaments)
                //  if (filament.is_system && is_compatible_with_printer(filaments.get_preset_with_vendor_profile(filament), printer_with_vendor_profile))
                //      compatible_filaments.insert(&filament);
            }
        // and mark these filaments as installed, therefore this code will not be executed at the next start of the application.
        for (const auto &filament: compatible_filaments)
            config.set(AppConfig::SECTION_FILAMENTS, filament->name, "true");
    //}

    // Auto-enable newly added printer variants of an already-ticked filament.
    //
    // The filament-selection guide (WebGuideDialog.cpp / resources/web/guide/22,23) groups
    // filament presets by vendor + alias (base name, e.g. "Panchroma CoPE") and shows the group
    // ticked in AppConfig's SECTION_FILAMENTS if ANY of its variant presets is enabled there.
    // When a later vendor bundle update adds new printer-variant presets to an already-ticked
    // group (e.g. 15 "... @BBL H2D" presets added after the user ticked the group for H2C/H2S),
    // those new full preset names are never written to SECTION_FILAMENTS, so
    // set_visible_from_appconfig below hides them even though the guide still shows the group as
    // ticked - the group silently loses coverage of the new printer until the user unticks and
    // re-ticks it. Close that gap here, once, before visibility is computed: for every system
    // filament preset not yet recorded in SECTION_FILAMENTS, enable it if another system preset
    // sharing its (vendor, alias) group is already enabled and it is itself compatible with at
    // least one installed/visible FFF printer. A group the user fully unticked stays untouched,
    // since none of its members are "already enabled" to seed the group.
    {
        const std::map<std::string, std::string> *installed_filaments =
            config.has_section(AppConfig::SECTION_FILAMENTS) ? &config.get_section(AppConfig::SECTION_FILAMENTS) : nullptr;
        std::set<std::string> already_enabled_names;
        if (installed_filaments != nullptr)
            for (const auto &kv : *installed_filaments)
                if (!kv.second.empty())
                    already_enabled_names.insert(kv.first);

        // Installed/visible FFF printers, gathered once, to test compatibility against below.
        std::vector<PresetWithVendorProfile> installed_fff_printers;
        for (const Preset &printer : printers)
            if (printer.is_visible && printer.printer_technology() == ptFFF)
                installed_fff_printers.emplace_back(printer, printer.vendor);

        // Group key: vendor id (so "Generic PLA" from different vendors never collide) plus
        // the alias / base name the guide groups by. alias is derived from an explicit
        // "alias" config key, or from the preset name up to " @" (see
        // load_system_presets_from_json), and falls back to the full name when neither
        // applies - matching Preset::alias exactly.
        auto group_key_of = [](const Preset &filament) {
            return (filament.vendor ? filament.vendor->id : std::string()) + "\x1f" + filament.alias;
        };
        // Groups with an enabled member, so the compatibility check below only runs for the few
        // presets that could actually be enabled - not every system filament against every
        // visible printer (user printer presets alone can number in the dozens).
        std::unordered_set<std::string> seeded_groups;
        for (const Preset &filament : filaments)
            if (filament.is_system && already_enabled_names.count(filament.name))
                seeded_groups.insert(group_key_of(filament));

        std::vector<FilamentVariantCandidate> candidates;
        candidates.reserve(filaments.size());
        for (const Preset &filament : filaments) {
            if (!filament.is_system)
                continue; // never auto-enable or seed a group from a user preset
            FilamentVariantCandidate c;
            c.name = filament.name;
            c.is_system = true;
            c.group_key = group_key_of(filament);
            if (already_enabled_names.count(c.name) || !seeded_groups.count(c.group_key)) {
                candidates.push_back(std::move(c)); // can't be enabled here; skip the compatibility check
                continue;
            }
            const PresetWithVendorProfile filament_wvp(filament, filament.vendor);
            for (const PresetWithVendorProfile &printer_wvp : installed_fff_printers) {
                if (is_compatible_with_printer(filament_wvp, printer_wvp)) {
                    c.compatible_with_installed_printer = true;
                    break;
                }
            }
            candidates.push_back(std::move(c));
        }

        std::vector<std::string> newly_enabled = filaments_to_auto_enable(candidates, already_enabled_names);
        for (const std::string &name : newly_enabled) {
            config.set(AppConfig::SECTION_FILAMENTS, name, "true");
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": auto-enabled filament variant '" << name
                                     << "' (another printer variant of the same filament is already enabled)";
        }
        if (!newly_enabled.empty())
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": auto-enabled " << newly_enabled.size()
                                     << " filament preset(s) that are new printer variants of already-enabled filaments";
    }

    for (auto &preset : filaments)
        preset.set_visible_from_appconfig(config);
}

void PresetBundle::load_installed_prints(const AppConfig &config)
{
    for (Preset &preset : prints)
        preset.set_visible_from_appconfig(config);
}

void PresetBundle::refresh_enabled_presets(AppConfig &config)
{
    this->load_installed_filaments(config);
    this->load_installed_prints(config);
}

void PresetBundle::load_installed_sla_materials(AppConfig &config)
{
    if (! config.has_section(AppConfig::SECTION_MATERIALS)) {
        std::unordered_set<const Preset*> comp_sla_materials;
		// Compatibility with the PrusaSlicer 2.1.1 and older, where the SLA material profiles were not installable yet.
		// Find all SLA material profiles, which are compatible with installed printers, and act as if these SLA material profiles
		// were installed.
        for (const Preset &printer : printers)
            if (printer.is_visible && printer.printer_technology() == ptSLA) {
				const PresetWithVendorProfile printer_with_vendor_profile = printers.get_preset_with_vendor_profile(printer);
				for (const Preset &material : sla_materials)
					if (material.is_system && is_compatible_with_printer(sla_materials.get_preset_with_vendor_profile(material), printer_with_vendor_profile))
						comp_sla_materials.insert(&material);
			}
		// and mark these SLA materials as installed, therefore this code will not be executed at the next start of the application.
		for (const auto &material: comp_sla_materials)
            config.set(AppConfig::SECTION_MATERIALS, material->name, "true");
    }

    for (auto &preset : sla_materials)
        preset.set_visible_from_appconfig(config);
}

// Snapmaker #876: parse a '|'-separated list of doubles (flush_volumes_matrix / flush_volumes_vector)
// stored in an AppConfig printer setting. An empty string (written after a device filament sync,
// Snapmaker issue #616) or a malformed token used to make boost::lexical_cast throw and abort the
// whole preset load at startup. Empty and malformed tokens are skipped; returns true and fills
// `out` only when at least one valid value was parsed, so the existing defaults stay otherwise.
bool PresetBundle::parse_flush_volume_list(const std::string &src, std::vector<double> &out)
{
    out.clear();
    if (src.empty())
        return false;
    std::vector<std::string> tokens;
    boost::algorithm::split(tokens, src, boost::algorithm::is_any_of("|"));
    out.reserve(tokens.size());
    for (const std::string &tok : tokens) {
        if (tok.empty())
            continue;
        try {
            out.push_back(boost::lexical_cast<double>(tok));
        } catch (const boost::bad_lexical_cast &) {
            // Skip a malformed entry rather than aborting the entire load.
        }
    }
    return !out.empty();
}

// H2C flush fix PR 2: a matrix the app config kept for the printer (written by export_selections()) may be a Bambu
// per-nozzle list or a matrix an earlier version scrambled from one. A per-nozzle list becomes one matrix; a damaged
// one is not applied (the project keeps the matrix it has, resized as before), so a new project never inherits it.
bool PresetBundle::normalize_stored_flush_matrix(std::vector<double> &values) const
{
    const ConfigOptionFloats *nozzle_diameter = this->printers.get_selected_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    const size_t              nozzle_nums     = nozzle_diameter != nullptr ? nozzle_diameter->size() : 1;
    if (normalize_loaded_flush_matrix(values, nozzle_nums, this->filament_presets.size()) == FlushMatrixLoad::Damaged) {
        BOOST_LOG_TRIVIAL(warning) << "Stored flush_volumes_matrix of " << this->printers.get_selected_preset_name()
                                   << " has a non-zero diagonal (scrambled); not applied";
        return false;
    }
    return true;
}

void PresetBundle::update_selections(AppConfig &config)
{
    std::string initial_printer_profile_name    = printers.get_selected_preset_name();
    // Orca: load from orca_presets
    std::string initial_print_profile_name        = config.get_printer_setting(initial_printer_profile_name, PRESET_PRINT_NAME);
    std::string initial_filament_profile_name     = config.get_printer_setting(initial_printer_profile_name, PRESET_FILAMENT_NAME);

    // Selects the profiles, which were selected at the last application close.
    prints.select_preset_by_name_strict(initial_print_profile_name);
    filaments.select_preset_by_name_strict(initial_filament_profile_name);

    // Load the names of the other filament profiles selected for a multi-material printer.
    // Load it even if the current printer technology is SLA.
    // The possibly excessive filament names will be later removed with this->update_multi_material_filament_presets()
    // once the FFF technology gets selected.
    this->filament_presets = { filaments.get_selected_preset_name() };
    for (unsigned int i = 1; i < 1000; ++ i) {
        char name[64];
        sprintf(name, "filament_%02u", i);
        auto f_name = config.get_printer_setting(initial_printer_profile_name, name);
        if (f_name.empty())
            break;
        this->filament_presets.emplace_back(remove_ini_suffix(f_name));
    }
    std::vector<FilamentColor> filamentColors = LoadFilamentColors(config, initial_printer_profile_name,
                                                                    filament_presets.size());
    ApplyFilamentColors(project_config, filamentColors);
    EnsureFilamentVolumeTypesAligned(project_config, filament_presets.size());
    std::vector<double> flush_values;
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_matrix") &&
        parse_flush_volume_list(config.get_printer_setting(initial_printer_profile_name, "flush_volumes_matrix"), flush_values) &&
        normalize_stored_flush_matrix(flush_values)) {
        project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = flush_values;
    }
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_vector") &&
        parse_flush_volume_list(config.get_printer_setting(initial_printer_profile_name, "flush_volumes_vector"), flush_values)) {
        project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values = flush_values;
    }
    // Edge: per printer now; the old app-wide value is ignored (see resolve_flush_multiplier).
    apply_printer_flush_multiplier(config);

    // Update visibility of presets based on their compatibility with the active printer.
    // Always try to select a compatible print and filament preset to the current printer preset,
    // as the application may have been closed with an active "external" preset, which does not
    // exist.
    this->update_compatible(PresetSelectCompatibleType::Always);
    this->update_multi_material_filament_presets();
    // Per-nozzle process P1: this printer's remembered per-nozzle processes (none: every nozzle uses the
    // plate's process), checked against the presets now visible and compatible.
    this->restore_nozzle_processes(config, printers.get_selected_preset_name());
    this->note_filament_routing_layout();

    std::string first_visible_filament_name;
    for (auto & fp : filament_presets) {
        if (auto it = filaments.find_preset_internal(fp); it == filaments.end() || !it->is_visible || !it->is_compatible) {
            if (first_visible_filament_name.empty())
                first_visible_filament_name = filaments.first_compatible().name;
            fp = first_visible_filament_name;
        }
    }

}

// Load selections (current print, current filaments, current printer) from config.ini
// This is done on application start up or after updates are applied.
std::string PresetBundle::layer_height_key(double layer_height)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%.2f", layer_height);
    return buf;
}

// Edge: per-printer flush multiplier (CC2 under-flush, 2026-12-03). The multiplier range of the Flushing volumes
// dialog is [0, 3]; anything outside it, or unreadable, falls through to the next source.
double PresetBundle::resolve_flush_multiplier(const std::string &saved_per_printer, const ConfigOption *printer_value)
{
    auto usable = [](double v) { return std::isfinite(v) && v >= 0. && v <= 3.; };
    if (!saved_per_printer.empty()) {
        size_t      pos   = 0;
        const double saved = string_to_double_decimal_point(saved_per_printer, &pos);
        if (pos > 0 && usable(saved))
            return saved;
    }
    if (printer_value != nullptr) {
        const double v = printer_value->getFloat();
        if (usable(v))
            return v;
    }
    return 1.;
}

double PresetBundle::printer_flush_multiplier(const AppConfig &config) const
{
    const Preset &printer = printers.get_selected_preset();
    return resolve_flush_multiplier(config.get_printer_setting(printer.name, FLUSH_MULTIPLIER_PRINTER_SETTING),
                                    printers.get_edited_preset().config.option("printer_flush_multiplier"));
}

void PresetBundle::apply_printer_flush_multiplier(const AppConfig &config)
{
    project_config.option<ConfigOptionFloat>("flush_multiplier", true)->value = printer_flush_multiplier(config);
}

void PresetBundle::store_printer_flush_multiplier(AppConfig &config, double multiplier) const
{
    const std::string   &name          = printers.get_selected_preset().name;
    const double         printer_value = resolve_flush_multiplier(std::string(), printers.get_edited_preset().config.option("printer_flush_multiplier"));
    if (std::abs(multiplier - printer_value) < 1e-6)
        config.erase_printer_setting(name, FLUSH_MULTIPLIER_PRINTER_SETTING);
    else
        config.set_printer_setting(name, FLUSH_MULTIPLIER_PRINTER_SETTING, float_to_string_decimal_point(multiplier));
}

void PresetBundle::load_selections(AppConfig &config, const PresetPreferences& preferred_selection/* = PresetPreferences()*/)
{
    // Per-nozzle process P8: as in load_config_file_config().
    this->end_nozzle_tool_view();
    // Ultra: restore the per-layer-height print profile memory (only when the feature is on).
    preferred_print_profiles_by_height.clear();
    if (config.get("prefer_last_print_profile") == "true" && config.has_section("last_print_profiles"))
        preferred_print_profiles_by_height = config.get_section("last_print_profiles");

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": enter, preferred printer_model_id %1%")%preferred_selection.printer_model_id;
	// Update visibility of presets based on application vendor / model / variant configuration.
	this->load_installed_printers(config);

    // Update visibility of filament and sla material presets
    this->load_installed_filaments(config);
    this->load_installed_sla_materials(config);
    // Process presets the user hid in the Process manager.
    this->load_installed_prints(config);

    auto is_default_printer_selection = [](const std::string &name) {
        return name.empty() || name == "Default Printer";
    };
    auto is_placeholder_print_selection = [](const std::string &name) {
        return name.empty() || name == "Default Setting" || boost::algorithm::iends_with(name, "_common");
    };
    auto is_placeholder_filament_selection = [](const std::string &name) {
        return name.empty() || name == "Default Filament";
    };
    auto unique_visible_printer = [this]() -> const Preset* {
        const Preset *visible_printer = nullptr;
        for (const Preset &preset : printers) {
            if (preset.is_default || !preset.is_visible)
                continue;
            if (visible_printer != nullptr)
                return nullptr;
            visible_printer = &preset;
        }
        return visible_printer;
    };

    // Parse the initial print / filament / printer profile names.
    // std::string initial_sla_print_profile_name    = remove_ini_suffix(config.get("presets", PRESET_SLA_PRINT_NAME));
    // std::string initial_sla_material_profile_name = remove_ini_suffix(config.get("presets", PRESET_SLA_MATERIALS_NAME));
	std::string initial_printer_profile_name      = remove_ini_suffix(config.get("presets", PRESET_PRINTER_NAME));

    // Activate print / filament / printer profiles from either the config,
    // or from the preferred_model_id suggestion passed in by ConfigWizard.
    // If the printer profile enumerated by the config are not visible, select an alternate preset.
    // Do not select alternate profiles for the print / filament profiles as those presets
    // will be selected by the following call of this->update_compatible(PresetSelectCompatibleType::Always).

    const Preset *initial_printer = printers.find_preset(initial_printer_profile_name);
    // If executed due to a Config Wizard update, preferred_printer contains the first newly installed printer, otherwise nullptr.
    const Preset *preferred_printer = printers.find_system_preset_by_model_and_variant(preferred_selection.printer_model_id, preferred_selection.printer_variant);
    const Preset *fallback_printer = preferred_printer == nullptr && is_default_printer_selection(initial_printer_profile_name) ?
        unique_visible_printer() : nullptr;
    const Preset *selected_printer = preferred_printer ? preferred_printer : fallback_printer ? fallback_printer : initial_printer;
    printers.select_preset_by_name(selected_printer ? selected_printer->name : initial_printer_profile_name, true);
    Preset &edited_printer = printers.get_edited_preset();
    if (edited_printer.printer_technology() == ptFFF) {
        const BedType bed_type = PlateBedTypes::remembered_bed_type(config, edited_printer.name, edited_printer.get_default_bed_type(this));
        project_config.set_key_value("curr_bed_type", new ConfigOptionEnum<BedType>(bed_type));
        if (edited_printer.is_default) // nothing is kept for the "Default Printer" placeholder (export_selections)
            config.set("curr_bed_type", std::to_string(static_cast<int>(bed_type)));
        else
            PlateBedTypes::remember_bed_type(config, edited_printer.name, bed_type);
    }
    CNumericLocalesSetter locales_setter;

    // Orca: load from orca_presets
    // const auto os_presets = config.get_machine_settings(initial_printer_profile_name);
    std::string initial_print_profile_name        = config.get_printer_setting(initial_printer_profile_name, PRESET_PRINT_NAME);
    std::string initial_filament_profile_name     = config.get_printer_setting(initial_printer_profile_name, PRESET_FILAMENT_NAME);

    // Normalize placeholder selections to the active printer defaults.
    if (selected_printer)
    {
        const std::string& prefered_print_profile = selected_printer->config.opt_string("default_print_profile");
        if (is_placeholder_print_selection(initial_print_profile_name) && !prefered_print_profile.empty())
            initial_print_profile_name = prefered_print_profile;

        const std::vector<std::string>& prefered_filament_profiles = selected_printer->config.option<ConfigOptionStrings>("default_filament_profile")->values;
        if (is_placeholder_filament_selection(initial_filament_profile_name) && !prefered_filament_profiles.empty())
            initial_filament_profile_name = prefered_filament_profiles[0];

        if (fallback_printer != nullptr) {
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(": recovered active printer selection from %1% to %2%")
                % initial_printer_profile_name % fallback_printer->name;
        }
    }

    // Selects the profile, leaves it to -1 if the initial profile name is empty or if it was not found.
    prints.select_preset_by_name_strict(initial_print_profile_name);
    filaments.select_preset_by_name_strict(initial_filament_profile_name);
	// sla_prints.select_preset_by_name_strict(initial_sla_print_profile_name);
    // sla_materials.select_preset_by_name_strict(initial_sla_material_profile_name);

    // Load the names of the other filament profiles selected for a multi-material printer.
    // Load it even if the current printer technology is SLA.
    // The possibly excessive filament names will be later removed with this->update_multi_material_filament_presets()
    // once the FFF technology gets selected.
    this->filament_presets = { filaments.get_selected_preset_name() };
    for (unsigned int i = 1; i < 1000; ++ i) {
        char name[64];
        sprintf(name, "filament_%02u", i);
        auto f_name = config.get_printer_setting(initial_printer_profile_name, name);
        if (f_name.empty())
            break;
        this->filament_presets.emplace_back(remove_ini_suffix(f_name));
    }
    std::vector<FilamentColor> filamentColors = LoadFilamentColors(config, initial_printer_profile_name,
                                                                    filament_presets.size());
    ApplyFilamentColors(project_config, filamentColors);
    EnsureFilamentVolumeTypesAligned(project_config, filament_presets.size());
    std::vector<double> flush_values;
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_matrix") &&
        parse_flush_volume_list(config.get_printer_setting(initial_printer_profile_name, "flush_volumes_matrix"), flush_values) &&
        normalize_stored_flush_matrix(flush_values)) {
        project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = flush_values;
    }
    if (config.has_printer_setting(initial_printer_profile_name, "flush_volumes_vector") &&
        parse_flush_volume_list(config.get_printer_setting(initial_printer_profile_name, "flush_volumes_vector"), flush_values)) {
        project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values = flush_values;
    }
    // Edge: per printer now; the old app-wide value is ignored (see resolve_flush_multiplier).
    apply_printer_flush_multiplier(config);

    // Update visibility of presets based on their compatibility with the active printer.
    // Always try to select a compatible print and filament preset to the current printer preset,
    // as the application may have been closed with an active "external" preset, which does not
    // exist.
    this->update_compatible(PresetSelectCompatibleType::Always);
    this->update_multi_material_filament_presets();
    // Per-nozzle process P1: this printer's remembered per-nozzle processes (none: every nozzle uses the
    // plate's process), checked against the presets now visible and compatible.
    this->restore_nozzle_processes(config, printers.get_selected_preset_name());
    this->note_filament_routing_layout();

    if (initial_printer != nullptr && (preferred_printer == nullptr || initial_printer == preferred_printer)) {
        // Don't run the following code, as we want to activate default filament / SLA material profiles when installing and selecting a new printer.
        // Only run this code if just a filament / SLA material was installed by Config Wizard for an active Printer.
        auto printer_technology = printers.get_selected_preset().printer_technology();
        if (printer_technology == ptFFF && ! preferred_selection.filament.empty()) {
            std::string preferred_preset_name = get_preset_name_by_alias(Preset::Type::TYPE_FILAMENT, preferred_selection.filament);
            if (auto it = filaments.find_preset_internal(preferred_preset_name);
                it != filaments.end() && (it->name == preferred_preset_name ) && it->is_visible && it->is_compatible) {
                filaments.select_preset_by_name_strict(preferred_preset_name);
                this->filament_presets.front() = filaments.get_selected_preset_name();
            }
        } else if (printer_technology == ptSLA && ! preferred_selection.sla_material.empty()) {
            std::string preferred_preset_name = get_preset_name_by_alias(Preset::Type::TYPE_SLA_MATERIAL, preferred_selection.sla_material);
            if (auto it = sla_materials.find_preset_internal(preferred_preset_name);
                it != sla_materials.end() && it->is_visible && it->is_compatible)
                sla_materials.select_preset_by_name_strict(preferred_preset_name);
        }
    }

    std::string first_visible_filament_name;
    for (auto & fp : filament_presets) {
        if (auto it = filaments.find_preset_internal(fp); it == filaments.end() || !it->is_visible || !it->is_compatible) {
            if (first_visible_filament_name.empty())
                first_visible_filament_name = filaments.first_compatible().name;
            fp = first_visible_filament_name;
        }
    }

    // Parse the initial physical printer name.
    std::string initial_physical_printer_name = remove_ini_suffix(config.get("presets", "physical_printer"));

    // Activate physical printer from the config
    if (!initial_physical_printer_name.empty())
        physical_printers.select_printer(initial_physical_printer_name);

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": finished, preferred printer_model_id %1%")%preferred_selection.printer_model_id;
}

// Export selections (current print, current filaments, current printer) into config.ini
//BBS: change directories by design
void PresetBundle::export_selections(AppConfig &config)
{
    if (m_selection_export_blockers > 0)
        return;
	assert(this->printers.get_edited_preset().printer_technology() != ptFFF || filament_presets.size() >= 1);
	//assert(this->printers.get_edited_preset().printer_technology() != ptFFF || filament_presets.size() > 1 || filaments.get_selected_preset_name() == filament_presets.front());
    config.clear_section("presets");
    auto printer_name = printers.get_selected_preset_name();
    config.set("presets", PRESET_PRINTER_NAME, printer_name);

    // Don't persist settings for the built-in "Default Printer" placeholder —
    // it's only the initial state before a real printer is loaded/selected.
    // Also clean up any stale entry that other code paths (e.g. bed type change)
    // may have created for "Default Printer".
    if (printer_name == "Default Printer") {
        config.clear_printer_settings("Default Printer");
        return;
    }

    // The plate type remembered for this printer stays. The app's own "curr_bed_type" is no source for it: right after
    // a switch that one still is the previous printer's.
    const std::string bed_type = config.get_printer_setting(printer_name, "curr_bed_type");
    config.clear_printer_settings(printer_name);
    config.set_printer_setting(printer_name, PRESET_PRINTER_NAME, printer_name);
    config.set_printer_setting(printer_name, PRESET_PRINT_NAME, this->plate_print_preset_name()); // P8: the plate's, whichever view the Process tab shows
    // Caught by the assert above in debug builds. In release, reading front() of an
    // empty vector wrote garbage into the app config and could throw during the
    // JSON export, so fall back to an empty name.
    std::string first_filament_name;
    if (filament_presets.empty())
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": no filament preset selected, writing an empty filament name";
    else
        first_filament_name = filament_presets.front();
    config.set_printer_setting(printer_name, PRESET_FILAMENT_NAME, first_filament_name);
    if (!bed_type.empty())
        config.set_printer_setting(printer_name, "curr_bed_type", bed_type);
    // Per-nozzle process P1: remembered per printer, like its filaments.
    // Written empty too, so going back to the plate's process on every nozzle is remembered as well.
    if (supports_nozzle_processes(this->nozzle_tool_config())) {
        const auto *nozzle_processes = project_config.option<ConfigOptionStrings>("nozzle_process_presets");
        config.set_printer_setting(printer_name, "nozzle_process_presets",
                                   nozzle_processes != nullptr && has_nozzle_process_presets(project_config) ?
                                       escape_strings_cstyle(nozzle_processes->values) : std::string());
    }
    for (unsigned i = 1; i < filament_presets.size(); ++i) {
        char name[64];
        assert(!filament_presets[i].empty());
        sprintf(name, "filament_%02u", i);
        config.set_printer_setting(printer_name, name, filament_presets[i]);
    }
    CNumericLocalesSetter locales_setter;
    std::vector<std::string> projectColors = project_config.option<ConfigOptionStrings>("filament_colour")->values;
    std::vector<std::string> projectMultiColors;
    std::vector<FilamentColorMode> projectModes;
    if (ConfigOptionStrings *multiColors = project_config.option<ConfigOptionStrings>("filament_multi_colors"))
        projectMultiColors = multiColors->values;
    if (ConfigOptionInts *modes = project_config.option<ConfigOptionInts>("filament_colour_mode"))
    {
        projectModes.reserve(modes->values.size());
        for (const int modeValue : modes->values)
            projectModes.emplace_back(FilamentColorModeFromConfig(modeValue));
    }

    const std::vector<FilamentColor> projectFilamentColors =
        BuildFilamentColors(projectColors, projectMultiColors, projectModes, filament_presets.size());
    std::vector<std::string> filamentColorValues;
    std::vector<std::string> filamentMultiColorValues;
    std::vector<std::string> filamentColourModeStrings;
    filamentColorValues.reserve(projectFilamentColors.size());
    filamentMultiColorValues.reserve(projectFilamentColors.size());
    filamentColourModeStrings.reserve(projectFilamentColors.size());
    for (const FilamentColor& color : projectFilamentColors)
    {
        filamentColorValues.emplace_back(color.PrimaryColor("#26A69A"));
        filamentMultiColorValues.emplace_back(color.ToMultiColorsString());
        filamentColourModeStrings.emplace_back(std::to_string(FilamentColorModeToConfig(color.NormalizedMode())));
    }

    const std::string filamentColors = boost::algorithm::join(filamentColorValues, ",");
    const std::string filamentMultiColors = boost::algorithm::join(filamentMultiColorValues, ",");
    const std::string filamentColourModes = boost::algorithm::join(filamentColourModeStrings, ",");
    config.set_printer_setting(printer_name, "filament_colors", filamentColors);
    config.set_printer_setting(printer_name, "filament_multi_colors", filamentMultiColors);
    config.set_printer_setting(printer_name, "filament_colour_mode", filamentColourModes);
    std::string flush_volumes_matrix = boost::algorithm::join(project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values |
                                                             boost::adaptors::transformed(static_cast<std::string (*)(double)>(std::to_string)),
                                                         "|");
    config.set_printer_setting(printer_name, "flush_volumes_matrix", flush_volumes_matrix);
    std::string flush_volumes_vector = boost::algorithm::join(project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values |
                                                             boost::adaptors::transformed(static_cast<std::string (*)(double)>(std::to_string)),
                                                         "|");
    config.set_printer_setting(printer_name, "flush_volumes_vector", flush_volumes_vector);


    // Edge: the flush multiplier is no longer saved app-wide here. It is per printer: the Flushing volumes
    // dialog stores a change with store_printer_flush_multiplier, and a project file carries its own.
    // BBS
    //config.set("presets", "sla_print",    sla_prints.get_selected_preset_name());
    //config.set("presets", "sla_material", sla_materials.get_selected_preset_name());
    //config.set("presets", "physical_printer", physical_printers.get_selected_full_printer_name());
    //BBS: add config related log
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": printer %1%, print %2%, filaments[0] %3% ")%printers.get_selected_preset_name() % prints.get_selected_preset_name() %(filament_presets.empty() ? std::string("<none>") : filament_presets.front());
}

// BBS
void PresetBundle::update_num_filaments(unsigned int to_del_filament_id)
{
    unsigned old_filament_count = this->filament_presets.size();
    assert(to_del_filament_id < old_filament_count);
    filament_presets.erase(filament_presets.begin() + to_del_filament_id);

    ConfigOptionStrings* filament_color = project_config.option<ConfigOptionStrings>("filament_colour");

    if (filament_color->values.size() > to_del_filament_id) {
        filament_color->values.erase(filament_color->values.begin() + to_del_filament_id);
    } else {
        filament_color->values.resize(to_del_filament_id);
    }

    if (ams_multi_color_filment.size() > to_del_filament_id) {
        ams_multi_color_filment.erase(ams_multi_color_filment.begin() + to_del_filament_id);
    } else {
        ams_multi_color_filment.resize(to_del_filament_id);
    }

    EraseFilamentColorFields(project_config, to_del_filament_id);
    EraseEnumsOptionAt(project_config, "filament_volume_type", to_del_filament_id);
    // Per-nozzle process P2: the deleted filament's nozzle assignment goes with it.
    if (auto *assignment = project_config.option<ConfigOptionInts>("filament_nozzle_assignment");
        assignment != nullptr && assignment->values.size() > to_del_filament_id) {
        assignment->values.erase(assignment->values.begin() + to_del_filament_id);
        assignment->values = filament_nozzle_assignment_stored(std::move(assignment->values));
    }
    if (auto *rack = project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter");
        rack != nullptr && rack->values.size() > to_del_filament_id)
        rack->values.erase(rack->values.begin() + to_del_filament_id);
    // Per-nozzle process P9: and its rack slot pin and side pin.
    for (const char *key : { "filament_rack_nozzle_slot", "filament_side_pin" })
        if (auto *slots = project_config.option<ConfigOptionInts>(key); slots != nullptr && slots->values.size() > to_del_filament_id) {
            slots->values.erase(slots->values.begin() + to_del_filament_id);
            slots->values = store_filament_rack_slot(slots->values, 0, 0, slots->values.empty() ? 0 : slots->values.front());
        }
    EnsureFilamentVolumeTypesAligned(project_config, filament_presets.size());
    update_multi_material_filament_presets(to_del_filament_id, old_filament_count);
}

size_t PresetBundle::num_physical_filaments() const
{
    if (const auto *colors = project_config.option<ConfigOptionStrings>("filament_colour")) {
        if (!colors->values.empty())
            return colors->values.size();
    }
    return filament_presets.size();
}

void PresetBundle::set_num_filaments(unsigned int n, std::vector<std::string> new_colors) {
    const unsigned old_filament_count = unsigned(this->filament_presets.size());
    const size_t   old_slot_count     = this->num_physical_filaments();
    if (n > old_filament_count && old_filament_count != 0)
        filament_presets.resize(n, filament_presets.back());
    else {
        filament_presets.resize(n);
    }
    ConfigOptionStrings* filament_color = project_config.option<ConfigOptionStrings>("filament_colour");
    filament_color->resize(n);
    ams_multi_color_filment.resize(n);
    EnsureFilamentColorFieldsAligned(project_config);
    EnsureFilamentVolumeTypesAligned(project_config, n);
    // Per-nozzle process P2: a removed filament's assignment must not come back with a new filament.
    if (auto *assignment = project_config.option<ConfigOptionInts>("filament_nozzle_assignment"); assignment != nullptr && assignment->values.size() > n)
        assignment->values = filament_nozzle_assignment_stored(std::vector<int>(assignment->values.begin(), assignment->values.begin() + n));
    // Per-nozzle process P4: likewise the rack nozzle size.
    if (auto *rack = project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter"); rack != nullptr && rack->values.size() > n)
        rack->values.resize(n);
    // Per-nozzle process P9: and the rack slot pin.
    if (auto *slots = project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot"); slots != nullptr && slots->values.size() > n)
        slots->values = store_filament_rack_slot(std::vector<int>(slots->values.begin(), slots->values.begin() + n), 0, 0, n > 0 ? slots->values.front() : 0);
    // And the side pin.
    if (auto *sides = project_config.option<ConfigOptionInts>("filament_side_pin"); sides != nullptr && sides->values.size() > n)
        sides->values = set_filament_side_pin(std::vector<int>(sides->values.begin(), sides->values.begin() + n), 0, 0, n > 0 ? sides->values.front() : 0);
    // BBS set new filament color to new_color
    if (old_slot_count < n) {
        if (!new_colors.empty()) {
            ConfigOptionStrings *multi_colors = project_config.option<ConfigOptionStrings>("filament_multi_colors", true);
            for (size_t i = old_slot_count; i < n; i++) {
                filament_color->values[i] = new_colors[i - old_slot_count];
                multi_colors->values[i] = new_colors[i - old_slot_count];
            }
            EnsureFilamentColorFieldsAligned(project_config);
        }
    }
    // Palette may already have been written (batch-match / #866); presets still hold the old
    // physical count and must drive remap. Otherwise colours are the configured slot count.
    const size_t remap_old = (old_slot_count > old_filament_count && old_filament_count != 0)
        ? size_t(old_filament_count)
        : old_slot_count;
    update_multi_material_filament_presets(size_t(-1), remap_old);
}
void PresetBundle::set_num_filaments(unsigned int n, std::string new_color)
{
    const unsigned old_filament_count = unsigned(this->filament_presets.size());
    const size_t   old_slot_count     = this->num_physical_filaments();
    if (n > old_filament_count && old_filament_count != 0)
        filament_presets.resize(n, filament_presets.back());
    else {
        filament_presets.resize(n);
    }

    ConfigOptionStrings* filament_color = project_config.option<ConfigOptionStrings>("filament_colour");
    filament_color->resize(n);
    ams_multi_color_filment.resize(n);
    EnsureFilamentColorFieldsAligned(project_config);
    EnsureFilamentVolumeTypesAligned(project_config, n);
    // Per-nozzle process P2: a removed filament's assignment must not come back with a new filament.
    if (auto *assignment = project_config.option<ConfigOptionInts>("filament_nozzle_assignment"); assignment != nullptr && assignment->values.size() > n)
        assignment->values = filament_nozzle_assignment_stored(std::vector<int>(assignment->values.begin(), assignment->values.begin() + n));
    // Per-nozzle process P4: likewise the rack nozzle size.
    if (auto *rack = project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter"); rack != nullptr && rack->values.size() > n)
        rack->values.resize(n);
    // Per-nozzle process P9: and the rack slot pin.
    if (auto *slots = project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot"); slots != nullptr && slots->values.size() > n)
        slots->values = store_filament_rack_slot(std::vector<int>(slots->values.begin(), slots->values.begin() + n), 0, 0, n > 0 ? slots->values.front() : 0);
    // And the side pin.
    if (auto *sides = project_config.option<ConfigOptionInts>("filament_side_pin"); sides != nullptr && sides->values.size() > n)
        sides->values = set_filament_side_pin(std::vector<int>(sides->values.begin(), sides->values.begin() + n), 0, 0, n > 0 ? sides->values.front() : 0);

    //BBS set new filament color to new_color
    if (old_slot_count < n) {
        if (!new_color.empty()) {
            ConfigOptionStrings *multi_colors = project_config.option<ConfigOptionStrings>("filament_multi_colors", true);
            for (size_t i = old_slot_count; i < n; i++) {
                filament_color->values[i] = new_color;
                multi_colors->values[i] = new_color;
            }
            EnsureFilamentColorFieldsAligned(project_config);
        }
    }

    const size_t remap_old = (old_slot_count > old_filament_count && old_filament_count != 0)
        ? size_t(old_filament_count)
        : old_slot_count;
    update_multi_material_filament_presets(size_t(-1), remap_old);
}

std::string PresetBundle::bambu_filament_id(const std::string &id) const
{
    return filaments.resolve_filament_id(id, [](const Preset &f) { return f.vendor != nullptr && f.vendor->id == "BBL"; });
}

namespace {

// "PLA-CF" and "PLA-S" are PLA: what a material is before its additions. The nylons (PA6, PA12, PAHT ...) are PA.
std::string filament_family(const std::string &type)
{
    const std::string family = boost::to_upper_copy(type.substr(0, type.find_first_of("-+ ")));
    const bool nylon = family == "PAHT" || (family.size() > 2 && boost::starts_with(family, "PA") &&
                                            family.find_first_not_of("0123456789", 2) == std::string::npos);
    return nylon ? "PA" : family;
}

} // namespace

std::string PresetBundle::ams_sync_record() const
{
    std::string record;
    for (const auto &entry : filament_ams_list) {
        if (!record.empty())
            record += ',';
        record += std::to_string(entry.first) + ':' + entry.second.opt_string("filament_id", 0u);
    }
    return record;
}

void PresetBundle::mark_ams_changes(const std::string &last_sync, bool resync)
{
    struct Synced { std::string filament_id; int filament; };
    std::map<int, Synced> synced;
    int                   filaments_synced = 0;

    std::vector<std::string> parts;
    if (!last_sync.empty())
        boost::algorithm::split(parts, last_sync, boost::algorithm::is_any_of(","));
    // Older versions saved the ids alone, one per slot: usable while the AMS has as many slots as then.
    const bool ids_alone = last_sync.find(':') == std::string::npos;
    if (!ids_alone || parts.size() == filament_ams_list.size()) {
        auto slot = filament_ams_list.begin();
        for (const std::string &part : parts) {
            const size_t colon = part.find(':');
            const int    key   = ids_alone ? (slot++)->first : std::atoi(part.c_str());
            std::string  id    = bambu_filament_id(ids_alone ? part : colon == std::string::npos ? std::string() : part.substr(colon + 1));
            // An empty slot got no filament in the project: the slots after it moved up.
            const int    filament = id.empty() ? -1 : filaments_synced++;
            synced[key] = Synced{ std::move(id), filament };
        }
    }
    // Filaments were removed since: nobody knows which, so no slot can be told its own.
    const bool known = int(this->filament_presets.size()) >= filaments_synced;

    for (auto &entry : filament_ams_list) {
        const auto it       = synced.find(entry.first);
        const int  filament = known && it != synced.end() ? it->second.filament : -1;
        const bool changed  = resync || filament < 0 || it->second.filament_id != entry.second.opt_string("filament_id", 0u);
        entry.second.set_key_value("filament_changed", new ConfigOptionBool{ changed });
        if (synced.empty())
            entry.second.erase("filament_synced_as");
        else
            entry.second.set_key_value("filament_synced_as", new ConfigOptionInt{ filament });
    }
}

unsigned int PresetBundle::sync_ams_list(unsigned int &unknowns, std::vector<AmsStandIn> *stand_ins)
{
    std::vector<std::string> filament_presets;
    std::vector<std::string> filament_colors;
    ams_multi_color_filment.clear();
    if (stand_ins != nullptr)
        stand_ins->clear();
    for (auto &entry : filament_ams_list) {
        auto & ams = entry.second;
        auto filament_id = ams.opt_string("filament_id", 0u);
        auto filament_color = ams.opt_string("filament_colour", 0u);
        auto filament_type = ams.opt_string("filament_type", 0u);
        auto filament_changed = !ams.has("filament_changed") || ams.opt_bool("filament_changed");
        std::vector<std::string> filament_multi_color = ams.opt<ConfigOptionStrings>("filament_multi_colors")->values;
        if (filament_id.empty()) continue;

        // The filament this slot is in the project now. By slot, not by its place in the new list: after a slot was
        // emptied, the later ones move up and would get their neighbour's preset. Without a record of the last sync
        // (the first one) the place is all there is.
        const auto   *synced_as    = ams.option<ConfigOptionInt>("filament_synced_as");
        const int     old_filament = synced_as != nullptr ? synced_as->value : int(filament_presets.size());
        const Preset *old_preset   = old_filament >= 0 && old_filament < int(this->filament_presets.size()) ?
                                         filaments.find_preset(this->filament_presets[old_filament], false, true) : nullptr;
        // The preset of another material never stays: the project may have been edited, or be another one.
        const bool    old_fits     = old_preset != nullptr &&
            (filament_type.empty() || filament_family(old_preset->config.opt_string("filament_type", 0u)) == filament_family(filament_type));

        const Preset *preset = nullptr;
        if (!filament_changed && old_fits)
            preset = old_preset;
        if (preset == nullptr) {
            auto iter = std::find_if(filaments.begin(), filaments.end(), [this, &filament_id](auto &f) {
                return f.is_compatible && filaments.get_preset_base(f) == &f && f.filament_id == filament_id; });
            if (iter != filaments.end())
                preset = &*iter;
        }
        if (preset == nullptr) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << boost::format(": filament_id %1% not found or system or compatible") % filament_id;
            // By the preset's own type: "Generic PE" also begins the name of "Generic PETG".
            auto of_type = [this](const std::string &type, const std::string &name_start) -> const Preset * {
                if (type.empty())
                    return nullptr;
                auto iter = std::find_if(filaments.begin(), filaments.end(), [&type, &name_start](auto &f) {
                    return f.is_compatible && f.is_system && boost::algorithm::starts_with(f.name, name_start) &&
                        boost::iequals(f.config.opt_string("filament_type", 0u), type) &&
                        (!name_start.empty() || !f.config.opt_bool("filament_is_support", 0u));
                });
                return iter == filaments.end() ? nullptr : &*iter;
            };
            const std::string family = filament_family(filament_type);
            preset = of_type(filament_type, "Generic " + filament_type);
            if (preset == nullptr)
                preset = of_type(filament_type, "Generic ");
            // Prefer old selection
            if (preset == nullptr && old_fits)
                preset = old_preset;
            if (preset == nullptr)
                preset = of_type(filament_type, "");
            if (preset == nullptr)
                preset = of_type(family, "Generic " + family);
            const bool same_material = preset != nullptr;
            if (preset == nullptr)
                preset = old_preset;
            if (preset == nullptr) {
                auto iter = std::find_if(filaments.begin(), filaments.end(), [](auto &f) { return f.is_compatible && f.is_system; });
                if (iter == filaments.end())
                    continue;
                preset = &*iter;
            }
            ++unknowns;
            if (stand_ins != nullptr)
                stand_ins->push_back({ ams.has("tray_name") ? ams.opt_string("tray_name", 0u) : std::string(), filament_type,
                                       preset->name, same_material });
        }
        filament_presets.push_back(preset->name);
        filament_colors.push_back(filament_color);
        ams_multi_color_filment.push_back(filament_multi_color);
    }
    if (filament_presets.empty())
        return 0;
    this->filament_presets = filament_presets;
    // The slots' colours as they were, so a slot whose colours the sync replaced starts with an equal split.
    std::vector<std::string> old_multi_colors;
    if (const ConfigOptionStrings *multi = project_config.option<ConfigOptionStrings>("filament_multi_colors"))
        old_multi_colors = multi->values;
    ConfigOptionStrings *filament_color = project_config.option<ConfigOptionStrings>("filament_colour");
    filament_color->resize(filament_presets.size());
    filament_color->values = filament_colors;
    EnsureFilamentColorFieldsAligned(project_config);
    reset_colour_split_where_colours_changed(project_config, old_multi_colors);
    EnsureFilamentVolumeTypesAligned(project_config, filament_presets.size());
    update_multi_material_filament_presets();
    return filament_presets.size();
}

std::vector<FilamentVolumeType> PresetBundle::get_filament_volume_types() const
{
    const auto *types = this->project_config.option<ConfigOptionEnumsGeneric>("filament_volume_type");
    if (types == nullptr)
        return { fvtStandard };
    std::vector<FilamentVolumeType> result;
    result.reserve(types->values.size());
    for (int value : types->values)
        result.push_back(FilamentVolumeType(value));
    return result;
}

void PresetBundle::set_filament_volume_types(const std::vector<FilamentVolumeType> &types)
{
    auto *opt = this->project_config.option<ConfigOptionEnumsGeneric>("filament_volume_type", true);
    if (types.empty())
        opt->values = { fvtStandard };
    else
        opt->values.assign(types.begin(), types.end());
}

void PresetBundle::set_calibrate_printer(std::string name)
{
    if (name.empty()) {
        calibrate_filaments.clear();
        return;
    }
    if (!name.empty())
        calibrate_printer = printers.find_preset(name);
    const Preset &                printer_preset = calibrate_printer ? *calibrate_printer : printers.get_edited_preset();
    const PresetWithVendorProfile active_printer = printers.get_preset_with_vendor_profile(printer_preset);
    DynamicPrintConfig            config;
    config.set_key_value("printer_preset", new ConfigOptionString(active_printer.preset.name));
    const ConfigOption *opt = active_printer.preset.config.option("nozzle_diameter");
    if (opt) config.set_key_value("num_extruders", new ConfigOptionInt((int) static_cast<const ConfigOptionFloats *>(opt)->values.size()));
    calibrate_filaments.clear();
    for (size_t i = filaments.num_default_presets(); i < filaments.size(); ++i) {
        const Preset &                preset                          = filaments.m_presets[i];
        const PresetWithVendorProfile this_preset_with_vendor_profile = filaments.get_preset_with_vendor_profile(preset);
        bool                          is_compatible                   = is_compatible_with_printer(this_preset_with_vendor_profile, active_printer, &config);
        if (is_compatible) calibrate_filaments.insert(&preset);
    }
}

std::set<std::string> PresetBundle::get_printer_names_by_printer_type_and_nozzle(const std::string &printer_type, std::string nozzle_diameter_str)
{
    std::set<std::string> printer_names;
    if ("0.0" == nozzle_diameter_str || nozzle_diameter_str.empty()) {
        nozzle_diameter_str = "0.4";
    }
    std::ostringstream    stream;

    for (auto printer_it = this->printers.begin(); printer_it != this->printers.end(); printer_it++) {
        if (!printer_it->is_system) continue;

        ConfigOption *      printer_model_opt = printer_it->config.option("printer_model");
        ConfigOptionString *printer_model_str = dynamic_cast<ConfigOptionString *>(printer_model_opt);
        if (!printer_model_str) continue;

        // use printer_model as printer type
        if (printer_model_str->value != printer_type) continue;

        if (printer_it->name.find(nozzle_diameter_str) != std::string::npos) printer_names.insert(printer_it->name);
    }

    assert(printer_names.size() == 1);

    for (auto& printer_name : printer_names) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << " printer name: " << printer_name;
    }

    return printer_names;
}

bool PresetBundle::check_filament_temp_equation_by_printer_type_and_nozzle_for_mas_tray(
    const std::string &printer_type, std::string& nozzle_diameter_str, std::string &setting_id, std::string &tag_uid, std::string &nozzle_temp_min, std::string &nozzle_temp_max, std::string& preset_setting_id)
{
    bool is_equation = true;

    std::map<std::string, std::vector<Preset const *>> filament_list = filaments.get_filament_presets();
    std::set<std::string> printer_names       = get_printer_names_by_printer_type_and_nozzle(printer_type, nozzle_diameter_str);

    // The caller (MachineObject::check_ams_filament_valid) only asks about filament ids its own
    // snapshot of user presets knew about, but that snapshot is refreshed on the next status push,
    // not when a user preset is deleted, renamed away, removed by logout/cloud sync or quarantined
    // on reload. Dereferencing end() here was undefined behaviour (garbage vector in Release).
    // Nothing to compare against means nothing to reset on the printer: report "unchanged".
    auto filament_it = filament_list.find(setting_id);
    if (filament_it == filament_list.end()) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << " " << __LINE__ << " no filament preset with filament_id: " << setting_id << ", skip temp check";
        return is_equation;
    }

    for (const Preset *preset : filament_it->second) {
        if (tag_uid == "0" || (tag_uid.size() == 16 && tag_uid.substr(12, 2) == "01")) continue;
        if (preset && !preset->is_user()) continue;
        ConfigOption *       printer_opt  = const_cast<Preset *>(preset)->config.option("compatible_printers");
        ConfigOptionStrings *printer_strs = dynamic_cast<ConfigOptionStrings *>(printer_opt);
        bool                 compared = false;
        for (const std::string &printer_str : printer_strs->values) {
            if (printer_names.find(printer_str) != printer_names.end()) {
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "nozzle temp matching: preset name: " << preset->name << " printer name: " << printer_str;
                // Compare only once
                if (!compared) {
                    compared                        = true;
                    bool          min_temp_equation = false, max_temp_equation = false;
                    int           min_nozzle_temp = std::stoi(nozzle_temp_min);
                    int           max_nozzle_temp = std::stoi(nozzle_temp_max);
                    ConfigOption *opt_min         = const_cast<Preset *>(preset)->config.option("nozzle_temperature_range_low");
                    if (opt_min) {
                        ConfigOptionInts *opt_min_ints = dynamic_cast<ConfigOptionInts *>(opt_min);
                        min_nozzle_temp                = opt_min_ints->get_at(0);
                        if (std::to_string(min_nozzle_temp) == nozzle_temp_min)
                            min_temp_equation = true;
                        else {
                            BOOST_LOG_TRIVIAL(info) << "tray min temp: " << nozzle_temp_min << " preset min temp: " << min_nozzle_temp;
                            nozzle_temp_min = std::to_string(min_nozzle_temp);
                        }
                    }
                    ConfigOption *opt_max = const_cast<Preset *>(preset)->config.option("nozzle_temperature_range_high");
                    if (opt_max) {
                        ConfigOptionInts *opt_max_ints = dynamic_cast<ConfigOptionInts *>(opt_max);
                        max_nozzle_temp                = opt_max_ints->get_at(0);
                        if (std::to_string(max_nozzle_temp) == nozzle_temp_max)
                            max_temp_equation = true;
                        else {
                            BOOST_LOG_TRIVIAL(info) << "tray max temp: " << nozzle_temp_max << " preset min temp: " << max_nozzle_temp;
                            nozzle_temp_max = std::to_string(max_nozzle_temp);
                        }
                    }
                    if (min_temp_equation && max_temp_equation) {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "Determine if the temperature has changed: no changed";
                    } else {
                        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << "Determine if the temperature has changed: has changed";
                        preset_setting_id = preset->setting_id;
                        is_equation = false;
                    }
                } else {
                    assert(false);
                }
            }
        }
    }
    return is_equation;
}

Preset *PresetBundle::get_similar_printer_preset(std::string printer_model, std::string printer_variant)
{
    if (printer_model.empty())
        printer_model = printers.get_selected_preset().config.opt_string("printer_model");
    auto printer_variant_old = printers.get_selected_preset().config.opt_string("printer_variant");
    std::map<std::string, Preset*> printer_presets;
    for (auto &preset : printers.m_presets) {
        if (printer_variant.empty() && !preset.is_system)
            continue;
        if (preset.config.opt_string("printer_model") == printer_model)
            printer_presets.insert({preset.name, &preset});
    }
    if (printer_presets.empty())
        return nullptr;
    auto prefer_printer = printers.get_selected_preset().name;
    if (!printer_variant.empty())
        boost::replace_all(prefer_printer, printer_variant_old, printer_variant);
    else if (auto n = prefer_printer.find(printer_variant_old); n != std::string::npos)
        prefer_printer = printer_model + " " + printer_variant_old + prefer_printer.substr(n + printer_variant_old.length());
    if (auto iter = printer_presets.find(prefer_printer); iter != printer_presets.end()) {
        return iter->second;
    }
    if (printer_variant.empty())
        printer_variant = printer_variant_old;
    for (auto& preset : printer_presets) {
        if (preset.second->config.opt_string("printer_variant") == printer_variant)
            return preset.second;
    }
    // Nothing matches: the map is ordered by name, so its first entry is the smallest nozzle ("0.2" for
    // the U1). Fall back to the model's default variant (0.4) before that.
    for (auto& preset : printer_presets) {
        if (preset.second->config.opt_string("printer_variant") == SM_DEFAULT_PRINTER_VARIANT)
            return preset.second;
    }
    return printer_presets.begin()->second;
}

// OrcaSlicer #17659: the variant a printer preset stands for where a nozzle is picked. A user preset that changed its nozzle
// diameter keeps the printer_variant of the preset it is based on ("0.4" on a 0.8 copy of the 0.4 preset): it stands
// for its nozzle. A system preset, a variant naming no diameter and nozzles of several diameters stay as they are.
std::string PresetBundle::printer_preset_variant(const Preset &preset)
{
    const auto *variant_opt = preset.config.option<ConfigOptionString>("printer_variant");
    const auto *nozzles     = preset.config.option<ConfigOptionFloats>("nozzle_diameter");
    if (variant_opt == nullptr)
        return {};
    const std::string &variant = variant_opt->value;
    if (preset.is_system || preset.is_default || nozzles == nullptr || nozzles->values.empty() ||
        std::any_of(nozzles->values.begin(), nozzles->values.end(), [nozzles](double d) { return std::abs(d - nozzles->values.front()) > EPSILON; }))
        return variant;
    // The diameter as the sidebar writes it: "0.4", "0.25", "1.0".
    std::string nozzle = float_to_string_decimal_point(nozzles->values.front(), 2);
    nozzle.erase(nozzle.find_last_not_of('0') + 1);
    if (nozzle.back() == '.')
        nozzle += '0';
    // "0.4", "0.4 High Flow" and "0.4+0.6" name a 0.4 nozzle.
    const std::string named = variant.substr(0, variant.find_first_not_of("0123456789."));
    return named.empty() || named == nozzle ? variant : nozzle;
}

// OrcaSlicer #17659: the preset a pick of the nozzle switches to: in the sidebar's nozzle combo and by the phone
// nozzle API. A user preset (one based on another preset) switches to a user preset when the printer has one of the
// variant, else to a system preset, and a system preset the other way round. The presets a custom printer is made of
// are its system presets here. The variant of a preset is the one it stands for (printer_preset_variant()).
Preset *PresetBundle::get_printer_preset_of_variant(const std::string &printer_variant)
{
    const Preset      &selected      = printers.get_selected_preset();
    const std::string &printer_model = selected.config.opt_string("printer_model");
    const auto         is_user       = [this](const Preset &preset) { return printers.get_preset_base(preset) != &preset; };
    std::map<std::string, Preset*> candidates;
    if (!printer_model.empty() && !printer_variant.empty())
        for (const bool user : {is_user(selected), !is_user(selected)}) {
            for (auto &preset : printers.m_presets)
                if (preset.config.opt_string("printer_model") == printer_model && printer_preset_variant(preset) == printer_variant &&
                    is_user(preset) == user)
                    candidates.insert({preset.name, &preset});
            if (!candidates.empty())
                break;
        }
    // No preset of the variant, as the combo's entry of an edited nozzle diameter no preset has: left to
    // get_similar_printer_preset() as before this lookup, which can end at the model's first preset by name.
    if (candidates.empty())
        return get_similar_printer_preset({}, printer_variant);
    // Of those, the preset named like the selected one with the variant swapped, then the first by name that is
    // based on the preset named like the selected preset's base, then the first by name.
    for (const Preset *from : {&selected, &printers.get_selected_preset_base()}) {
        // Only a system preset has an alias of its own: a user preset saved in this session has none.
        std::string name = from->is_system && !from->alias.empty() ? from->alias : from->name;
        boost::replace_all(name, printer_preset_variant(*from), printer_variant);
        for (auto &preset : candidates) {
            const Preset *named = from == &selected ? preset.second : printers.get_preset_base(*preset.second);
            if (named != nullptr && named->name == name)
                return preset.second;
        }
    }
    return candidates.begin()->second;
}

//BBS: check whether this is the only edited filament
bool PresetBundle::is_the_only_edited_filament(unsigned int filament_index)
{
    int n = this->filament_presets.size();
    if (filament_index >= n)
        return false;

    std::string name = this->filament_presets[filament_index];
    Preset& edited_preset = this->filaments.get_edited_preset();
    if (edited_preset.name != name)
        return false;

    int index = 0;
    while (index < n)
    {
        if (index == filament_index) {
            index ++;
            continue;
        }
        std::string filament_preset = this->filament_presets[index];
        if (edited_preset.name == filament_preset)
            return false;
        else
            index ++;
    }
    return true;
}

DynamicPrintConfig PresetBundle::full_config() const
{
    return (this->printers.get_edited_preset().printer_technology() == ptFFF) ?
        this->full_fff_config() :
        this->full_sla_config();
}

DynamicPrintConfig PresetBundle::full_config_for_filament_map(const std::vector<int> &filament_map) const
{
    if (filament_map.empty() || this->printers.get_edited_preset().printer_technology() != ptFFF)
        return this->full_config();
    return this->full_fff_config(&filament_map);
}

std::vector<int> PresetBundle::hand_set_filament_sides(const std::vector<int> &plate_map) const
{
    const DynamicPrintConfig &printer = this->printers.get_edited_preset().config;
    const auto               *nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter");
    // A project carried over to another printer may still hold side settings; they mean nothing there.
    if (nozzles == nullptr || nozzles->values.size() != 2 || !is_bambu_grouping_machine(printer, 2))
        return {};
    static const std::vector<int> none;
    const auto *pins = this->project_config.option<ConfigOptionInts>("filament_side_pin");
    const auto *map  = this->project_config.option<ConfigOptionInts>("filament_map");
    return filament_map_from_hand_set_sides(pins != nullptr ? pins->values : none, plate_map, map != nullptr ? map->values : none,
                                            this->filament_presets.size());
}

DynamicPrintConfig PresetBundle::full_config_for_hand_set_sides(const std::vector<int> &plate_map) const
{
    const std::vector<int> sides = this->hand_set_filament_sides(plate_map);
    if (sides.empty())
        return this->full_config();
    DynamicPrintConfig out = this->full_config_for_filament_map(sides);
    // Manual, or a plate of one or two filaments would be read by filament number instead of by the map.
    out.set_key_value("filament_map_mode", new ConfigOptionEnum<FilamentMapMode>(fmmManual));
    return out;
}

DynamicPrintConfig PresetBundle::full_config_secure() const
{
    DynamicPrintConfig config = this->full_config();
    //FIXME legacy, the keys should not be there after conversion to a Physical Printer profile.
    erase_printer_identity(config);
    return config;
}

const std::set<std::string> ignore_settings_list ={
    "inherits",
    "print_settings_id", "filament_settings_id", "printer_settings_id"
};

std::string PresetBundle::current_printer_system_name() const
{
    const Preset &printer = this->printers.get_edited_preset();
    if (printer.is_system)
        return printer.name;
    return printer.inherits();
}

void PresetBundle::fill_print_compatible_printers_for_export(DynamicPrintConfig &config) const
{
    auto *list = config.option<ConfigOptionStrings>("print_compatible_printers", true);
    if (!list->values.empty())
        return;
    const std::string name = current_printer_system_name();
    if (!name.empty())
        list->values.push_back(name);
}

// ---- Per-nozzle process P1 -----------------------------------------------------------------------

// The preset a process's printer binding is read from: its own, or for a user preset that names no
// printers, the system preset it inherits.
static const Preset &nozzle_process_binding(const Preset &process, const PresetCollection &prints)
{
    const auto *compatible = process.config.option<ConfigOptionStrings>("compatible_printers");
    if ((compatible == nullptr || compatible->values.empty()) && !process.is_system)
        if (const Preset *parent = prints.get_preset_parent(process))
            return *parent;
    return process;
}

// ---- Per-nozzle process P9: tools are extruders [0, E) and rack slots [E, E + S) ----------------------------------

DynamicPrintConfig PresetBundle::nozzle_tool_config() const
{
    // What the tool list is read from: the printer's sizes, its rack and the project's sizes over them.
    DynamicPrintConfig out;
    const DynamicPrintConfig &printer = this->printers.get_edited_preset().config;
    for (const char *key : { "nozzle_diameter", "extruder_rack_nozzle_diameter", "nozzle_volume_type", "extruder_variant_list",
                             "single_extruder_multi_material", "extruder_max_nozzle_count" })
        if (const ConfigOption *opt = printer.option(key))
            out.set_key_value(key, opt->clone());
    // H3C slot process groups: the per-slot nozzle types of the default rack (the TPU285 slot) and the filaments' slot pins decide
    // which rack slots are tools of their own (split_rack_slots).
    if (const ConfigOption *opt = printer.option("default_nozzle_volume_type"))
        out.set_key_value("default_nozzle_volume_type", opt->clone());
    for (const char *key : { NOZZLE_DIAMETER_OVERRIDE_KEY, "extruder_rack_nozzle_override", "filament_rack_nozzle_slot", "nozzle_volume_type" })
        if (const ConfigOption *opt = this->project_config.option(key))
            out.set_key_value(key, opt->clone());
    return out;
}

std::vector<int> PresetBundle::nozzle_split_rack_slots(size_t extruder) const
{
    return split_rack_slots(this->nozzle_tool_config(), extruder);
}

size_t PresetBundle::nozzle_tool_count() const
{
    const DynamicPrintConfig cfg = this->nozzle_tool_config();
    return this->effective_nozzle_diameters().size() + nozzle_slot_tools(cfg).size();
}

PresetBundle::NozzleToolRef PresetBundle::nozzle_tool_ref(size_t tool) const
{
    NozzleToolRef             ref;
    const std::vector<double> nozzles = this->effective_nozzle_diameters();
    if (tool < nozzles.size()) {
        ref.valid    = true;
        ref.extruder = tool;
        ref.diameter = nozzles[tool];
        ref.id       = nozzle_tool_id(tool);
        return ref;
    }
    const DynamicPrintConfig           cfg   = this->nozzle_tool_config();
    const std::vector<NozzleToolEntry> slots = nozzle_slot_tools(cfg);
    if (tool - nozzles.size() < slots.size()) {
        const NozzleToolEntry &entry = slots[tool - nozzles.size()];
        ref.valid    = true;
        ref.extruder = entry.extruder;
        ref.slot     = entry.slot;
        ref.diameter = entry.diameter;
        ref.id       = nozzle_tool_entry_id(entry);
        ref.rack_slot = entry.rack_slot;
    }
    return ref;
}

int PresetBundle::nozzle_tool_index(const std::string &id) const
{
    const size_t extruders = this->effective_nozzle_diameters().size();
    if (const int e = nozzle_tool_id_extruder(id); e >= 0)
        return size_t(e) < extruders ? e : -1;
    const std::vector<NozzleToolEntry> slots = nozzle_slot_tools(this->nozzle_tool_config());
    for (size_t i = 0; i < slots.size(); ++i)
        if (nozzle_tool_entry_id(slots[i]) == id)
            return int(extruders + i);
    return -1;
}

std::vector<size_t> PresetBundle::nozzle_selector_tools() const
{
    std::vector<size_t>                out;
    const size_t                       extruders = this->effective_nozzle_diameters().size();
    const std::vector<NozzleToolEntry> entries   = nozzle_tool_entries(this->nozzle_tool_config());
    size_t                             next_slot = extruders;
    for (const NozzleToolEntry &entry : entries)
        out.push_back(entry.slot > 0 ? next_slot++ : entry.extruder);
    return out;
}

std::string PresetBundle::nozzle_tool_name(size_t tool) const
{
    const NozzleToolRef ref = this->nozzle_tool_ref(tool);
    if (!ref.valid)
        return std::string();
    const DynamicPrintConfig cfg = this->nozzle_tool_config();
    if (ref.rack_slot > 0)
        return rack_slot_name(cfg, ref.extruder, ref.rack_slot);
    return ref.slot > 0 ? rack_size_name(cfg, ref.extruder, ref.diameter) : Slic3r::nozzle_tool_name(cfg, ref.extruder);
}

std::string PresetBundle::nozzle_tool_selection(size_t tool) const
{
    const NozzleToolRef ref = this->nozzle_tool_ref(tool);
    if (!ref.valid)
        return std::string();
    if (ref.slot > 0) {
        const std::map<std::string, std::string> names = nozzle_slot_process_names(this->project_config);
        const auto                               it    = names.find(ref.id);
        return it != names.end() ? it->second : std::string();
    }
    const std::vector<std::string> selection = this->nozzle_process_selection();
    return ref.extruder < selection.size() ? selection[ref.extruder] : std::string();
}

bool PresetBundle::nozzle_process_fits(const Preset &process, size_t extruder) const
{
    if (process.type != Preset::TYPE_PRINT || process.is_default || !supports_nozzle_processes(this->nozzle_tool_config()))
        return false;
    // Per-nozzle process P7: the size the extruder carries in this project. P9: `extruder` is a tool, a rack slot past the
    // extruders (its own size).
    const std::vector<double> nozzles = this->effective_nozzle_diameters();
    double nozzle = 0.;
    if (extruder < nozzles.size())
        nozzle = nozzles[extruder];
    else if (const NozzleToolRef ref = this->nozzle_tool_ref(extruder); ref.valid)
        nozzle = ref.diameter;
    else
        return false;
    return this->nozzle_process_fits_size(process, nozzle);
}

bool PresetBundle::nozzle_process_fits_size(const Preset &process, double nozzle) const
{
    const DynamicPrintConfig &printer = this->printers.get_edited_preset().config;
    if (process.type != Preset::TYPE_PRINT || process.is_default || !supports_nozzle_processes(this->nozzle_tool_config()))
        return false;

    const Preset &binding  = nozzle_process_binding(process, this->prints);
    const double  diameter = filament_preset_nozzle_diameter(binding, this->printers); // the same rule for any preset
    const bool    claims   = diameter > 0.;
    const bool    same     = claims && std::abs(diameter - nozzle) < EPSILON;

    // Cut for this printer model with this extruder's nozzle size (a U1 0.6 process for the 0.6 head of a
    // U1 0.4+0.6, the H2D 0.6 nozzle processes for an H2D whose right nozzle is 0.6).
    if (same) {
        const std::string model = printer.opt_string("printer_model");
        if (const auto *compatible = binding.config.option<ConfigOptionStrings>("compatible_printers"))
            for (const std::string &printer_name : compatible->values) {
                const Preset *p = this->printers.find_preset(printer_name, false);
                if (p != nullptr && !model.empty() && p->config.opt_string("printer_model") == model)
                    return true;
            }
    }
    // Compatible with the edited printer and not cut for some other nozzle size.
    return process.is_compatible && (!claims || same);
}

std::vector<std::string> PresetBundle::nozzle_process_candidates(size_t extruder) const
{
    std::vector<std::string> out;
    for (const Preset &preset : this->prints.get_presets())
        if (preset.is_visible && nozzle_process_fits(preset, extruder))
            out.push_back(preset.name);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::vector<std::string> PresetBundle::nozzle_process_selection() const
{
    const auto *nozzles = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    std::vector<std::string> out(nozzles != nullptr ? nozzles->values.size() : 0);
    if (const auto *names = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets"))
        for (size_t e = 0; e < std::min(out.size(), names->values.size()); ++e)
            out[e] = names->values[e];
    return out;
}

// The stored form: one entry per extruder, or no entries at all when every nozzle uses the plate's process.
static std::vector<std::string> nozzle_process_stored(std::vector<std::string> names)
{
    if (std::all_of(names.begin(), names.end(), [](const std::string &name) { return name.empty(); }))
        names.clear();
    return names;
}

bool PresetBundle::set_nozzle_process(size_t extruder, const std::string &name)
{
    // P9: a rack slot's choice is kept by its id.
    if (const NozzleToolRef ref = this->nozzle_tool_ref(extruder); ref.valid && ref.slot > 0) {
        std::map<std::string, std::string> names = nozzle_slot_process_names(this->project_config);
        const std::string                  old   = names.count(ref.id) ? names[ref.id] : std::string();
        if (old == name)
            return false;
        if (name.empty())
            names.erase(ref.id);
        else
            names[ref.id] = name;
        this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings(serialize_nozzle_slot_process_names(names)));
        this->set_nozzle_process_edits(extruder, DynamicPrintConfig());
        return true;
    }
    std::vector<std::string> selection = this->nozzle_process_selection();
    if (extruder >= selection.size())
        return false;
    const bool other_profile = selection[extruder] != name;
    selection[extruder] = name;
    selection           = nozzle_process_stored(std::move(selection));
    auto *opt = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets", true);
    if (opt->values == selection)
        return false;
    opt->values = std::move(selection);
    // P8: another profile for the tool: its changes were changes to the old one.
    if (other_profile)
        this->set_nozzle_process_edits(extruder, DynamicPrintConfig());
    return true;
}

bool PresetBundle::prune_nozzle_processes()
{
    auto *opt = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets", true);
    std::vector<std::string> selection = this->nozzle_process_selection();
    // Owner hand test 2026-12-03: on a project whose sizes mix on a one-size printer preset, a tool's choice made for another size
    // is replaced (same layer height, user before system, else the size's default process) rather than dropped.
    const bool                replace = this->plate_process_nozzle() > 0.;
    const std::vector<double> sizes   = replace ? this->effective_nozzle_diameters() : std::vector<double>();
    for (size_t e = 0; e < selection.size(); ++e) {
        if (selection[e].empty())
            continue;
        const Preset *preset = this->prints.find_preset(selection[e], false);
        if (preset != nullptr && !nozzle_process_fits(*preset, e) && replace && e < sizes.size() && sizes[e] > 0.) {
            const auto       *lh       = preset->config.option<ConfigOptionFloat>("layer_height");
            const std::string new_name = choose_process_replacement(this->nozzle_process_replacement_candidates(sizes[e]),
                                                                    lh != nullptr ? lh->value : 0., this->nozzle_size_default_process(sizes[e]));
            if (!new_name.empty() && new_name != selection[e]) {
                BOOST_LOG_TRIVIAL(info) << "per-nozzle process: '" << selection[e] << "' for extruder " << e + 1 << " is not made for its "
                                        << sizes[e] << " mm nozzle, replaced by '" << new_name << "'";
                m_process_replacements.push_back({ int(e), selection[e], new_name, process_nozzle_claim(*preset, this->prints, this->printers), sizes[e] });
                selection[e] = new_name;
                this->set_nozzle_process_edits(e, DynamicPrintConfig()); // its changes were for the old one
                continue;
            }
        }
        if (preset == nullptr || !nozzle_process_fits(*preset, e)) {
            BOOST_LOG_TRIVIAL(info) << "per-nozzle process: dropping '" << selection[e] << "' for extruder " << e + 1
                                    << " (missing, or not cut for this nozzle any more)";
            selection[e].clear();
            this->set_nozzle_process_edits(e, DynamicPrintConfig()); // P8: its changes went with it
        }
    }
    // P9: slot choices for slots the rack no longer has, or that no longer fit the slot's size.
    bool                  slots_changed = false;
    std::set<std::string> dropped_slot_ids;
    {
        std::map<std::string, std::string> names = nozzle_slot_process_names(this->project_config);
        for (auto it = names.begin(); it != names.end();) {
            const int     tool   = this->nozzle_tool_index(it->first);
            const Preset *preset = tool >= 0 ? this->prints.find_preset(it->second, false) : nullptr;
            if (preset == nullptr || !nozzle_process_fits(*preset, size_t(tool))) {
                BOOST_LOG_TRIVIAL(info) << "per-nozzle process P9: dropping '" << it->second << "' for " << it->first
                                        << " (missing, no such rack slot, or not cut for its nozzle)";
                dropped_slot_ids.insert(it->first); // its changes went with it
                it            = names.erase(it);
                slots_changed = true;
            } else
                ++it;
        }
        if (slots_changed)
            this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings(serialize_nozzle_slot_process_names(names)));
    }
    // P8: no changes for tools the printer does not have (P9: nor for rack slots it does not have).
    {
        NozzleProcessEdits edits = this->nozzle_process_edits_map();
        bool               dropped = false;
        for (auto it = edits.begin(); it != edits.end();) {
            const int e = nozzle_tool_id_extruder(it->first);
            const bool slot_id = is_nozzle_rack_tool_id(it->first); // P9 size tools, H3C slot tools
            if ((e >= 0 && size_t(e) >= selection.size()) || (slot_id && this->nozzle_tool_index(it->first) < 0) ||
                dropped_slot_ids.count(it->first) > 0) {
                it      = edits.erase(it);
                dropped = true;
            } else
                ++it;
        }
        if (dropped)
            this->project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(serialize_nozzle_process_edits(edits)));
        slots_changed |= dropped;
    }
    selection = nozzle_process_stored(std::move(selection));
    if (opt->values == selection)
        return slots_changed;
    opt->values = std::move(selection);
    return true;
}

PresetBundle::PresetUsage PresetBundle::preset_usage(Preset::Type type, const std::string &name) const
{
    PresetUsage usage;
    if (name.empty())
        return usage;
    if (type == Preset::TYPE_FILAMENT) {
        for (size_t i = 0; i < this->filament_presets.size(); ++i)
            if (this->filament_presets[i] == name)
                usage.filament_slots.push_back(i);
        usage.selected = this->filaments.get_selected_idx() != size_t(-1) && this->filaments.get_selected_preset_name() == name;
    } else if (type == Preset::TYPE_PRINT) {
        usage.selected = this->prints.get_selected_idx() != size_t(-1) && this->prints.get_selected_preset_name() == name;
        if (const auto *names = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets"))
            for (size_t e = 0; e < names->values.size(); ++e)
                if (names->values[e] == name)
                    usage.nozzles.push_back(e);
        for (const auto &[id, slot_name] : nozzle_slot_process_names(this->project_config))
            if (slot_name == name)
                usage.nozzle_slots.push_back(id);
    }
    return usage;
}

bool PresetBundle::repoint_preset_references(Preset::Type type, const std::string &from, const std::string &to)
{
    if (from.empty() || from == to)
        return false;
    bool changed = false;
    if (type == Preset::TYPE_FILAMENT) {
        if (to.empty())
            return false; // the caller moves the slots to the next visible preset
        for (std::string &slot : this->filament_presets)
            if (slot == from) {
                slot    = to;
                changed = true;
            }
        return changed;
    }
    if (type != Preset::TYPE_PRINT)
        return false;
    if (auto *opt = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets")) {
        std::vector<std::string> names = opt->values;
        for (size_t e = 0; e < names.size(); ++e)
            if (names[e] == from) {
                names[e] = to;
                if (to.empty())
                    this->set_nozzle_process_edits(e, DynamicPrintConfig()); // its changes went with it
                changed = true;
            }
        if (changed)
            opt->values = nozzle_process_stored(std::move(names));
    }
    std::map<std::string, std::string> slots = nozzle_slot_process_names(this->project_config);
    bool slots_changed = false;
    std::set<std::string> cleared;
    for (auto it = slots.begin(); it != slots.end();) {
        if (it->second != from) {
            ++it;
            continue;
        }
        slots_changed = true;
        if (to.empty()) {
            cleared.insert(it->first);
            it = slots.erase(it);
        } else {
            it->second = to;
            ++it;
        }
    }
    if (slots_changed) {
        this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings(serialize_nozzle_slot_process_names(slots)));
        if (!cleared.empty()) {
            NozzleProcessEdits edits = this->nozzle_process_edits_map();
            bool               dropped = false;
            for (const std::string &id : cleared)
                dropped |= edits.erase(id) > 0;
            if (dropped)
                this->project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(serialize_nozzle_process_edits(edits)));
        }
        changed = true;
    }
    return changed;
}

void PresetBundle::note_filament_routing_layout()
{
    m_filament_routing_layout = filament_routing_layout(this->printers.get_edited_preset().config);
}

bool PresetBundle::update_filament_routing_for_printer()
{
    const std::string layout = filament_routing_layout(this->printers.get_edited_preset().config);
    if (layout == m_filament_routing_layout)
        return false;
    const std::string old = m_filament_routing_layout;
    m_filament_routing_layout = layout;
    if (old.empty())
        return false; // nothing known about the project yet (startup)
    const bool changed = reset_filament_routing(this->project_config, this->filament_presets.size());
    BOOST_LOG_TRIVIAL(info) << "filament routing: printer layout " << old << " -> " << layout
                            << (changed ? ", the project's filament map, pins and tool assignment reset" : ", nothing to reset");
    return true;
}

void PresetBundle::update_nozzle_processes_for_printer(AppConfig &config)
{
    const std::string printer_name = this->printers.get_selected_preset_name();
    if (printer_name != m_nozzle_process_printer)
        this->restore_nozzle_processes(config, printer_name);
    else
        this->prune_nozzle_processes();
}

void PresetBundle::restore_nozzle_processes(AppConfig &config, const std::string &printer_name)
{
    m_nozzle_process_printer = printer_name;
    std::vector<std::string> names;
    const std::string stored = config.get_printer_setting(printer_name, "nozzle_process_presets");
    if (!stored.empty())
        unescape_strings_cstyle(stored, names);
    this->project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings(names));
    // P8: another printer's tools carry none of these changes.
    this->project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings());
    // P9: nor its rack slots' processes (project keys only, not remembered per printer).
    this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings());
    this->prune_nozzle_processes();
}

bool PresetBundle::filament_nozzle_assignment_supported() const
{
    return supports_filament_nozzle_assignment(this->printers.get_edited_preset().config);
}

std::vector<size_t> PresetBundle::filament_nozzles_for_hand_set_sides(const std::vector<int> &plate_map) const
{
    const std::vector<int> sides = this->hand_set_filament_sides(plate_map);
    if (sides.empty())
        return this->filament_nozzles();
    std::vector<size_t> out(sides.size(), 0);
    for (size_t f = 0; f < sides.size(); ++f)
        out[f] = size_t(sides[f] - 1);
    return out;
}

std::vector<size_t> PresetBundle::filament_nozzles() const
{
    const DynamicPrintConfig &printer = this->printers.get_edited_preset().config;
    const auto *nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter");
    const auto *fmap    = this->project_config.option<ConfigOptionInts>("filament_map");
    const auto *assign  = this->project_config.option<ConfigOptionInts>("filament_nozzle_assignment");
    static const std::vector<int> none;
    const bool   assignable   = this->filament_nozzle_assignment_supported();
    const size_t count        = this->filament_presets.size();
    const size_t nozzle_count = nozzles != nullptr ? nozzles->values.size() : 0;
    // A Bambu grouping machine (H2D / H2C) with a manual map: filament_map decides also for one or two filaments
    // (filament_map_decides_extruder; the mode is the project's, the variants the printer's).
    const auto  *mode         = this->project_config.option("filament_map_mode");
    const bool   manual       = mode != nullptr && (mode->getInt() == int(fmmManual) || mode->getInt() == int(fmmNozzleManual));
    // The same for an automatic map that is decided before the plate is cut (automatic_map_before_cut()).
    const bool   grouping     = (manual || (mode != nullptr && nozzles_cut_differently(this->effective_nozzle_diameters(), this->project_config))) &&
                                is_bambu_grouping_machine(printer, nozzle_count);
    std::vector<size_t> out(count, 0);
    for (size_t f = 0; f < count; ++f)
        out[f] = physical_extruder_for_filament(nozzle_count, count, fmap != nullptr ? fmap->values : none, unsigned(f + 1),
                                                assignable && assign != nullptr ? assign->values : none, grouping);
    return out;
}

int PresetBundle::filament_assigned_nozzle(size_t filament) const
{
    if (!this->filament_nozzle_assignment_supported())
        return 0;
    const auto *assign  = this->project_config.option<ConfigOptionInts>("filament_nozzle_assignment");
    const auto *nozzles = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    if (assign == nullptr || nozzles == nullptr)
        return 0;
    return assigned_nozzle_for_filament(assign->values, nozzles->values.size(), unsigned(filament + 1)) + 1;
}

bool PresetBundle::set_filament_nozzle(size_t filament, int tool)
{
    if (!this->filament_nozzle_assignment_supported() || filament >= this->filament_presets.size())
        return false;
    auto *assign = this->project_config.option<ConfigOptionInts>("filament_nozzle_assignment", true);
    std::vector<int> values = assign->values;
    if (values.size() <= filament)
        values.resize(filament + 1, 0);
    // The filament's own tool is stored as 0, so a project that puts every filament back reads as unassigned, unless there are
    // more filaments than tools: an unassigned filament then follows filament_map (owner bug 2026-11-08, U1 filament 3 -> T3).
    const auto *nozzles = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    values[filament] = filament_nozzle_assignment_value(filament, tool, this->filament_presets.size(), nozzles != nullptr ? nozzles->values.size() : 0);
    values = filament_nozzle_assignment_stored(std::move(values));
    if (values == assign->values)
        return false;
    assign->values = std::move(values);
    return true;
}

std::string PresetBundle::filament_nozzle_assignment_summary() const
{
    if (!this->filament_nozzle_assignment_supported())
        return std::string();
    const auto *nozzles = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    std::string out;
    for (size_t f = 0; f < this->filament_presets.size(); ++f) {
        const int tool = this->filament_assigned_nozzle(f);
        if (tool <= 0)
            continue;
        if (!out.empty())
            out += ", ";
        out += std::to_string(f + 1) + " > T" + std::to_string(tool);
        if (const std::vector<double> sizes = this->effective_nozzle_diameters(); nozzles != nullptr && has_mixed_nozzle_diameters(sizes) &&
                                                                                  size_t(tool - 1) < sizes.size())
            out += " " + format_diameter_to_str(sizes[size_t(tool - 1)]);
    }
    return out;
}

// ---- Per-nozzle process P7: each tool's nozzle size ---------------------------------------------------------

std::vector<double> PresetBundle::preset_nozzle_diameters() const
{
    if (const auto *nozzles = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter"))
        return nozzles->values;
    return {};
}

// Per-nozzle process P7: the key the app config remembers a printer's nozzle sizes under.
static std::string nozzle_override_model_key(const PresetCollection &printers)
{
    const auto *model = printers.get_edited_preset().config.option<ConfigOptionString>("printer_model");
    if (model != nullptr && !model->value.empty())
        return model->value;
    return printers.get_selected_preset_name();
}

DynamicPrintConfig PresetBundle::printer_config_with_project_sizes() const
{
    DynamicPrintConfig out = this->printers.get_edited_preset().config;
    if (const auto *opt = this->project_config.option<ConfigOptionFloats>(NOZZLE_DIAMETER_OVERRIDE_KEY)) {
        out.set_key_value(NOZZLE_DIAMETER_OVERRIDE_KEY, opt->clone());
        apply_nozzle_diameter_override(out);
    }
    // P9: and the project's rack sizes.
    if (const ConfigOption *opt = this->project_config.option("extruder_rack_nozzle_override"))
        out.set_key_value("extruder_rack_nozzle_override", opt->clone());
    return out;
}

bool PresetBundle::set_rack_nozzle_override(size_t extruder, const std::string &text)
{
    auto                    *opt    = this->project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true);
    std::vector<std::string> values = opt->values;
    const size_t             count  = this->preset_nozzle_diameters().size();
    if (extruder >= count)
        return false;
    values.resize(std::max(values.size(), count));
    std::string trimmed = text;
    boost::algorithm::trim(trimmed);
    values[extruder] = trimmed;
    values.resize(count);
    if (std::all_of(values.begin(), values.end(), [](const std::string &s) { return s.empty(); }))
        values.clear();
    if (values == opt->values)
        return false;
    opt->values = std::move(values);
    // Slots that went away take their choices and changes with them; a slot whose size changed keeps a choice only if it fits.
    this->prune_nozzle_processes();
    return true;
}

bool PresetBundle::set_rack_nozzle_override(const std::vector<std::string> &texts)
{
    auto *opt = this->project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true);
    if (opt->values == texts)
        return false;
    opt->values = texts;
    this->prune_nozzle_processes();
    return true;
}

bool PresetBundle::nozzle_process_choices_set() const
{
    if (m_tool_view.extruder >= 0)
        return true;
    for (const char *key : { "nozzle_process_presets", "nozzle_process_edits", "nozzle_slot_process_presets" })
        if (const auto *opt = this->project_config.option<ConfigOptionStrings>(key))
            if (std::any_of(opt->values.begin(), opt->values.end(), [](const std::string &v) { return !v.empty(); }))
                return true;
    return false;
}

bool PresetBundle::clear_nozzle_processes()
{
    this->end_nozzle_tool_view();
    bool changed = false;
    for (const char *key : { "nozzle_process_presets", "nozzle_process_edits", "nozzle_slot_process_presets" }) {
        auto *opt = this->project_config.option<ConfigOptionStrings>(key, true);
        changed |= !opt->values.empty();
        opt->values.clear();
    }
    return changed;
}

std::string PresetBundle::rack_nozzle_override(size_t extruder) const
{
    if (const auto *opt = this->project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override"))
        if (extruder < opt->values.size())
            return opt->values[extruder];
    return std::string();
}

int PresetBundle::filament_rack_slot_choice(size_t filament) const
{
    return filament_rack_slot_in_effect(this->nozzle_tool_config(), this->project_config, unsigned(filament + 1));
}

double PresetBundle::filament_rack_size_choice(size_t filament) const
{
    return filament_rack_size_in_effect(this->nozzle_tool_config(), this->project_config, unsigned(filament + 1));
}

bool PresetBundle::forget_filament_rack_choice(size_t filament)
{
    bool  changed = this->set_filament_rack_slot(filament, 0);
    auto *sizes   = this->project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true);
    if (filament < sizes->values.size() && sizes->values[filament] > 0.) {
        sizes->values = set_filament_rack_pin(sizes->values, filament, this->filament_presets.size(), 0.);
        changed       = true;
    }
    return changed;
}

bool PresetBundle::set_filament_rack_slot(size_t filament, int slot)
{
    auto *opt = this->project_config.option<ConfigOptionInts>("filament_rack_nozzle_slot", true);
    std::vector<int> values = store_filament_rack_slot(opt->values, filament, this->filament_presets.size(), slot);
    bool changed = values != opt->values;
    opt->values  = std::move(values);
    // The slot decides the size: a size pin (P4/P5 "Rack nozzle size") would only contradict it.
    if (slot > 0)
        if (auto *sizes = this->project_config.option<ConfigOptionFloats>("filament_rack_nozzle_diameter", true); filament < sizes->values.size() &&
                                                                                                              sizes->values[filament] > 0.) {
            sizes->values = set_filament_rack_pin(sizes->values, filament, this->filament_presets.size(), 0.);
            changed       = true;
        }
    return changed;
}

std::vector<double> PresetBundle::effective_nozzle_diameters() const
{
    return nozzle_diameters_with_override(this->preset_nozzle_diameters(), nozzle_diameter_override_values(this->project_config));
}

bool PresetBundle::has_nozzle_diameter_override() const
{
    // Only entries for extruders the printer has count.
    const std::vector<double> preset = this->preset_nozzle_diameters();
    const std::vector<double> stored = nozzle_diameter_override_stored(nozzle_diameter_override_values(this->project_config), preset);
    return std::any_of(stored.begin(), stored.end(), [](double v) { return v > 0.; });
}

bool PresetBundle::set_nozzle_diameter_override(const std::vector<double> &values)
{
    const std::vector<double> stored = nozzle_diameter_override_stored(values, this->preset_nozzle_diameters());
    auto *opt = this->project_config.option<ConfigOptionFloats>(NOZZLE_DIAMETER_OVERRIDE_KEY, true);
    if (opt->values == stored)
        return false;
    opt->values = stored;
    return true;
}

bool PresetBundle::set_tool_nozzle_diameter(size_t tool, double diameter)
{
    return this->set_nozzle_diameter_override(
        Slic3r::set_tool_nozzle_diameter(nozzle_diameter_override_values(this->project_config), this->preset_nozzle_diameters(), tool, diameter));
}

void PresetBundle::remember_nozzle_diameter_override(AppConfig &config) const
{
    // Project strip: a project switch loads another project's nozzles, it does not set this printer's.
    if (ProjectSwapGuard::active())
        return;
    const std::string model = nozzle_override_model_key(this->printers);
    // Owner bug 2026-11-07: a nozzle change handled after the printer was switched but before the Printer tab updated the
    // project for it (a queued sync, strip or variant-follow step) would store the previous printer's sizes under this model.
    // (A bundle no printer update ran on yet - used without the Printer tab - keeps the old behaviour.)
    if (model.empty() || (!m_nozzle_override_model.empty() && model != m_nozzle_override_model))
        return;
    const std::vector<double> stored = nozzle_diameter_override_stored(nozzle_diameter_override_values(this->project_config),
                                                                       this->preset_nozzle_diameters());
    config.set("nozzle_diameter_override", model, serialize_nozzle_diameter_override(stored));
}

bool PresetBundle::update_nozzle_diameter_override_for_printer(AppConfig &config)
{
    // Owner hand test 2026-12-03 (H2D 0.8 + 0.2 on the 0.4 printer preset): the printer's compatibility marks were set before
    // its remembered sizes came back here (startup, a printer switch), so the Plate's process list stayed on the 0.4 processes
    // until some later nozzle change. The list depends on the sizes (plate_process_nozzle): refresh it when they change.
    const std::vector<double> sizes_before = this->effective_nozzle_diameters();
    const bool                restored     = this->update_nozzle_diameter_override_for_printer_sizes(config);
    if (this->effective_nozzle_diameters() != sizes_before && this->prints.get_selected_idx() != size_t(-1) &&
        this->printers.get_selected_idx() != size_t(-1))
        this->update_compatible(PresetSelectCompatibleType::Never);
    return restored;
}

bool PresetBundle::update_nozzle_diameter_override_for_printer_sizes(AppConfig &config)
{
    const std::string model = nozzle_override_model_key(this->printers);
    if (model != m_nozzle_override_model) {
        m_nozzle_override_model = model;
        std::vector<double> values;
        if (!model.empty() && config.has("nozzle_diameter_override", model))
            values = parse_nozzle_diameter_override(config.get("nozzle_diameter_override", model));
        this->project_config.set_key_value(NOZZLE_DIAMETER_OVERRIDE_KEY,
                                           new ConfigOptionFloats(nozzle_diameter_override_stored(values, this->preset_nozzle_diameters())));
        // P9 (owner hand test 2026-11-02): another printer model has its own rack, if any: an H2C project's rack slots must not
        // turn up on a U1.
        this->project_config.set_key_value("extruder_rack_nozzle_override", new ConfigOptionStrings());
        // Owner bugs 2026-11-06: ...but this printer's own rack (and sizes, flow types) as they were last set, startup included.
        return this->restore_nozzle_rack(config);
    }
    // Same model (another nozzle variant, or the printer's settings changed): cut to its extruders. The rack is the same
    // hardware: it stays, and is remembered for the new variant at its next edit.
    this->set_nozzle_diameter_override(nozzle_diameter_override_values(this->project_config));
    return false;
}

NozzleRackMemory PresetBundle::current_nozzle_rack_memory() const
{
    NozzleRackMemory memory;
    memory.diameters      = this->effective_nozzle_diameters();
    const size_t extruders = memory.diameters.size();
    if (const auto *opt = this->project_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type"); opt != nullptr && !opt->values.empty()) {
        memory.volume_types = opt->values;
        memory.volume_types.resize(extruders, int(nvtStandard));
    }
    memory.rack_texts.resize(extruders);
    for (size_t e = 0; e < extruders; ++e)
        memory.rack_texts[e] = this->rack_nozzle_override(e);
    if (std::all_of(memory.rack_texts.begin(), memory.rack_texts.end(), [](const std::string &s) { return s.empty(); }))
        memory.rack_texts.clear();
    return memory;
}

void PresetBundle::remember_nozzle_rack(AppConfig &config) const
{
    // Project strip (design risk 1): the rack of a project switched in is that project's, not a new memory for the printer.
    if (ProjectSwapGuard::active())
        return;
    const std::string model = nozzle_override_model_key(this->printers);
    // Until the model's memory was restored (startup, before the Printer tab loaded) the project holds no choice yet: writing
    // it would put the defaults over what was remembered.
    if (model.empty() || model != m_nozzle_override_model)
        return;
    const Preset &printer = this->printers.get_selected_preset();
    if (printer.is_default || printer.name.empty())
        return;
    const std::string text = serialize_nozzle_rack_memory(this->current_nozzle_rack_memory());
    if (text.empty())
        return;
    config.set("nozzle_rack", printer.name, text);
    config.set("nozzle_rack_model", model, text);
}

NozzleRackLimits PresetBundle::nozzle_rack_limits() const
{
    const Preset    &edited = this->printers.get_edited_preset();
    NozzleRackLimits limits = Slic3r::nozzle_rack_limits(edited.config);
    const auto      *model  = edited.config.option<ConfigOptionString>("printer_model");
    if (model == nullptr || model->value.empty())
        return limits;
    for (const Preset &p : this->printers) {
        if (!p.is_system || p.is_default)
            continue;
        const auto *m = p.config.option<ConfigOptionString>("printer_model");
        if (m != nullptr && m->value == model->value)
            merge_nozzle_rack_limits(limits, p.config);
    }
    return limits;
}

bool PresetBundle::restore_nozzle_rack(const AppConfig &config)
{
    // Project strip: a project switched in brings its own rack (as an opened 3MF does, #914); the memory stays out of it.
    if (ProjectSwapGuard::active())
        return false;
    const Preset     &printer = this->printers.get_selected_preset();
    const std::string model   = nozzle_override_model_key(this->printers);
    const std::string by_name = !printer.name.empty() && config.has("nozzle_rack", printer.name) ? config.get("nozzle_rack", printer.name) : std::string();
    const std::string by_model = !model.empty() && config.has("nozzle_rack_model", model) ? config.get("nozzle_rack_model", model) : std::string();
    const std::vector<std::string> candidates = nozzle_rack_memory_candidates(printer.is_system, by_name, by_model);
    if (candidates.empty())
        return false;
    const NozzleRackLimits limits = this->nozzle_rack_limits();
    NozzleRackMemory       memory;
    bool                   found = false;
    for (const std::string &text : candidates) {
        if (!parse_nozzle_rack_memory(text, memory))
            continue;
        if (const std::string why = validate_nozzle_rack_memory(memory, limits); !why.empty()) {
            BOOST_LOG_TRIVIAL(info) << "nozzle rack: nozzles remembered for " << printer.name << " do not fit it (" << why << ")";
            continue;
        }
        found = true;
        break;
    }
    if (!found) {
        BOOST_LOG_TRIVIAL(info) << "nozzle rack: nothing remembered fits " << printer.name << ", the printer's defaults are used";
        return false;
    }
    this->set_nozzle_diameter_override(memory.diameters);
    if (!memory.volume_types.empty())
        this->project_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type", true)->values = memory.volume_types;
    std::vector<std::string> racks = memory.rack_texts;
    if (std::all_of(racks.begin(), racks.end(), [](const std::string &s) { return s.empty(); }))
        racks.clear();
    this->project_config.option<ConfigOptionStrings>("extruder_rack_nozzle_override", true)->values = racks;
    this->prune_nozzle_processes();
    BOOST_LOG_TRIVIAL(info) << "nozzle rack: restored the nozzles last used on " << printer.name << ": "
                            << nozzle_diameter_summary(this->effective_nozzle_diameters());
    return true;
}

// The system variant of `model` with `extruders` nozzles, all of size `size`; nullptr when it has none.
static const Preset *system_printer_variant_of_size(const PresetCollection &printers, const std::string &model, size_t extruders, double size)
{
    if (model.empty() || extruders == 0 || !(size > 0.))
        return nullptr;
    for (const Preset &p : printers) {
        if (!p.is_system || p.is_default || p.config.opt_string("printer_model") != model)
            continue;
        const auto *nd = p.config.option<ConfigOptionFloats>("nozzle_diameter");
        if (nd == nullptr || nd->values.size() != extruders ||
            !std::all_of(nd->values.begin(), nd->values.end(), [size](double d) { return same_nozzle_diameter(d, size); }))
            continue;
        return &p;
    }
    return nullptr;
}

// One size on every extruder: that size, else 0.
static double uniform_nozzle_size(const std::vector<double> &sizes)
{
    if (sizes.empty() || !(sizes.front() > 0.))
        return 0.;
    for (double d : sizes)
        if (!same_nozzle_diameter(d, sizes.front()))
            return 0.;
    return sizes.front();
}

std::string PresetBundle::printer_variant_for_nozzle_sizes() const
{
    const std::vector<double> sizes  = this->effective_nozzle_diameters();
    const std::vector<double> preset = this->preset_nozzle_diameters();
    const double              size   = uniform_nozzle_size(sizes);
    if (!(size > 0.) || preset.size() != sizes.size())
        return std::string();
    if (std::all_of(preset.begin(), preset.end(), [size](double d) { return same_nozzle_diameter(d, size); }))
        return std::string(); // the variant already has this size
    const Preset &current = this->printers.get_selected_preset();
    const Preset *target  = system_printer_variant_of_size(this->printers, current.config.opt_string("printer_model"), sizes.size(), size);
    return target != nullptr && target->name != current.name ? target->name : std::string();
}

std::string PresetBundle::printer_preset_for_remembered_nozzles(const AppConfig &config, const std::string &target) const
{
    const Preset *preset = this->printers.find_preset(target, false);
    if (preset == nullptr || !preset->is_system)
        return target; // a user preset is its own machine: its variant is what the user picked
    const std::string model = preset->config.opt_string("printer_model");
    const auto       *nd    = preset->config.option<ConfigOptionFloats>("nozzle_diameter");
    if (model.empty() || nd == nullptr || nd->values.empty())
        return target;
    const std::string by_name  = config.has("nozzle_rack", target) ? config.get("nozzle_rack", target) : std::string();
    const std::string by_model = config.has("nozzle_rack_model", model) ? config.get("nozzle_rack_model", model) : std::string();
    for (const std::string &text : nozzle_rack_memory_candidates(true, by_name, by_model)) {
        NozzleRackMemory memory;
        if (!parse_nozzle_rack_memory(text, memory) || memory.diameters.size() != nd->values.size())
            continue;
        const double size = uniform_nozzle_size(memory.diameters);
        if (!(size > 0.))
            return target; // mixed sizes: no variant carries them, the project override does (P7)
        const Preset *variant = system_printer_variant_of_size(this->printers, model, nd->values.size(), size);
        return variant != nullptr ? variant->name : target;
    }
    return target;
}

void PresetBundle::fill_nozzle_processes(DynamicPrintConfig &out) const
{
    // Per-nozzle process P8: every tool's own profile (chosen, auto-picked or the plate's) with its changes. A tool whose
    // effective per-tool values equal the plate's is no source, so a job where every tool follows the plate is untouched.
    out.set_key_value("nozzle_process_missing", new ConfigOptionInts());
    if (!supports_nozzle_processes(this->nozzle_tool_config()))
        return;
    const size_t extruders = this->effective_nozzle_diameters().size();
    const DynamicPrintConfig &plate = this->plate_print_preset().config;
    std::vector<DynamicPrintConfig>         store(extruders);
    std::vector<const DynamicPrintConfig *> sources(extruders, nullptr);
    std::vector<int>                        missing;
    for (size_t e = 0; e < extruders; ++e) {
        if (!this->nozzle_tool_process_config(e, store[e])) {
            missing.push_back(int(e) + 1);
            continue;
        }
        if (!nozzle_process_diff(store[e], plate).empty())
            sources[e] = &store[e];
    }
    if (!missing.empty())
        out.set_key_value("nozzle_process_missing", new ConfigOptionInts(missing));

    // Per-nozzle process P9: rack slots with a process of their own. Each filament on an extruder that shows rack slots prints
    // with its slot's process (filament_rack_slot: its pin, else the first slot of its size).
    out.set_key_value("nozzle_slot_process_missing", new ConfigOptionStrings());
    const std::vector<NozzleToolEntry> slot_tools = nozzle_slot_tools(this->nozzle_tool_config());
    if (slot_tools.empty()) {
        fill_nozzle_process_slots(out, sources);
        return;
    }
    std::vector<DynamicPrintConfig>         slot_store(slot_tools.size());
    std::vector<const DynamicPrintConfig *> slot_sources(slot_tools.size(), nullptr);
    std::vector<std::string>                slot_missing;
    for (size_t i = 0; i < slot_tools.size(); ++i) {
        if (!this->nozzle_tool_process_config(extruders + i, slot_store[i])) {
            slot_missing.push_back(nozzle_tool_entry_id(slot_tools[i]));
            continue;
        }
        if (!nozzle_process_diff(slot_store[i], plate).empty())
            slot_sources[i] = &slot_store[i];
    }
    if (!slot_missing.empty())
        out.set_key_value("nozzle_slot_process_missing", new ConfigOptionStrings(slot_missing));
    std::vector<NozzleToolSource> rack_sources;
    for (size_t i = 0; i < slot_tools.size(); ++i)
        rack_sources.push_back({ nozzle_tool_entry_id(slot_tools[i]), slot_sources[i] });
    fill_nozzle_process_slots(out, sources, nullptr, &rack_sources);
}

// ---- Per-nozzle process P8 ---------------------------------------------------------------------------------------

double PresetBundle::process_nozzle_claim(const Preset &process, const PresetCollection &prints, const PresetCollection &printers)
{
    return filament_preset_nozzle_diameter(nozzle_process_binding(process, prints), printers);
}

std::string PresetBundle::auto_nozzle_process_in(const PresetCollection &prints, const PresetCollection &printers, const std::string &printer_model,
                                                 double diameter, double plate_layer_height, const std::string &plate_name)
{
    std::vector<NozzleProcessCandidate> candidates;
    for (const Preset &preset : prints.get_presets()) {
        if (!preset.is_system || preset.is_default || preset.type != Preset::TYPE_PRINT)
            continue;
        const double claim = filament_preset_nozzle_diameter(preset, printers);
        if (!(claim > 0.) || std::abs(claim - diameter) > EPSILON)
            continue;
        bool model = false;
        if (const auto *compatible = preset.config.option<ConfigOptionStrings>("compatible_printers"))
            for (const std::string &printer_name : compatible->values)
                if (const Preset *p = printers.find_preset(printer_name, false); p != nullptr && !printer_model.empty() &&
                                                                                  p->config.opt_string("printer_model") == printer_model) {
                    model = true;
                    break;
                }
        if (!model)
            continue;
        const auto *lh = preset.config.option<ConfigOptionFloat>("layer_height");
        candidates.push_back({ preset.name, lh != nullptr ? lh->value : 0., true });
    }
    return pick_nozzle_process(std::move(candidates), plate_layer_height, plate_name);
}

std::string PresetBundle::auto_nozzle_process(size_t extruder, bool *missing) const
{
    if (missing != nullptr)
        *missing = false;
    const DynamicPrintConfig &printer = this->printers.get_edited_preset().config;
    if (!supports_nozzle_processes(this->nozzle_tool_config()))
        return std::string();
    // P9: `extruder` is a tool (an extruder or a rack slot with its own size).
    const NozzleToolRef ref = this->nozzle_tool_ref(extruder);
    if (!ref.valid)
        return std::string();
    const Preset &plate = this->plate_print_preset();
    // The plate's process fits a tool whose size it is made for, or any tool when it is made for no particular size.
    const double claim = process_nozzle_claim(plate, this->prints, this->printers);
    if (!(claim > 0.) || std::abs(claim - ref.diameter) < EPSILON)
        return std::string();
    const auto       *lh   = plate.config.option<ConfigOptionFloat>("layer_height");
    const std::string name = auto_nozzle_process_in(this->prints, this->printers, printer.opt_string("printer_model"), ref.diameter,
                                                    lh != nullptr ? lh->value : 0.,
                                                    // a user process names its kind through the system one it inherits
                                                    !plate.is_system && !plate.inherits().empty() ? plate.inherits() : plate.name);
    if (name.empty() && missing != nullptr)
        *missing = true;
    return name;
}

NozzleProcessEdits PresetBundle::nozzle_process_edits_map() const { return nozzle_process_edits(this->project_config); }

void PresetBundle::set_nozzle_process_edits(size_t extruder, const DynamicPrintConfig &diff)
{
    NozzleProcessEdits edits = this->nozzle_process_edits_map();
    // P9: a rack slot's changes are kept under its own id ("T2.3").
    const NozzleToolRef ref = this->nozzle_tool_ref(extruder);
    const std::string   id  = ref.valid ? ref.id : nozzle_tool_id(extruder);
    if (diff.empty())
        edits.erase(id);
    else
        edits[id] = diff;
    std::vector<std::string> stored = serialize_nozzle_process_edits(edits);
    const auto *opt = this->project_config.option<ConfigOptionStrings>("nozzle_process_edits");
    if (opt == nullptr || opt->values != stored)
        this->project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings(std::move(stored)));
}

PresetBundle::NozzleToolProcess PresetBundle::nozzle_tool_process_info(size_t extruder) const
{
    NozzleToolProcess info;
    const NozzleProcessEdits edits = this->nozzle_process_edits_map();
    const NozzleToolRef      ref   = this->nozzle_tool_ref(extruder); // P9: an extruder or a rack slot
    info.edited = edits.count(ref.valid ? ref.id : nozzle_tool_id(extruder)) > 0;
    if (m_tool_view.extruder == int(extruder)) {
        // The shown tool: what is selected and edited now.
        info.name   = this->prints.get_selected_preset_name();
        info.kind   = m_tool_view.follows_plate ? NozzleToolProcessKind::FollowsPlate :
                      m_tool_view.auto_picked   ? NozzleToolProcessKind::AutoPicked :
                                                  NozzleToolProcessKind::Chosen;
        // A tool that follows the plate is changed when it differs from the plate's process as edited; any other one when
        // it differs from its saved profile.
        info.edited = m_tool_view.follows_plate ? !nozzle_process_diff(this->prints.get_edited_preset().config, m_tool_view.plate.config).empty() :
                                                  this->prints.current_is_dirty();
        return info;
    }
    if (const std::string chosen = this->nozzle_tool_selection(extruder); !chosen.empty()) {
        const Preset *preset = this->prints.find_preset(chosen, false);
        if (preset != nullptr && nozzle_process_fits(*preset, extruder)) {
            info.kind = NozzleToolProcessKind::Chosen;
            info.name = chosen;
            return info;
        }
    }
    bool              missing = false;
    const std::string picked  = this->auto_nozzle_process(extruder, &missing);
    info.name = picked.empty() ? this->plate_print_preset_name() : picked;
    info.kind = missing ? NozzleToolProcessKind::Missing : picked.empty() ? NozzleToolProcessKind::FollowsPlate : NozzleToolProcessKind::AutoPicked;
    return info;
}

bool PresetBundle::nozzle_tool_process_config(size_t extruder, DynamicPrintConfig &out) const
{
    const DynamicPrintConfig &plate = this->plate_print_preset().config;
    const NozzleToolProcess info = this->nozzle_tool_process_info(extruder);
    if (m_tool_view.extruder == int(extruder)) {
        out = nozzle_tool_process(plate, this->prints.get_edited_preset().config, nullptr);
        // The view shows the plate's layer height; the tool's chosen process (the selected one) keeps its own.
        if (info.kind == NozzleToolProcessKind::Chosen && !m_tool_view.follows_plate)
            set_nozzle_tool_layer_height(out, this->prints.get_selected_preset().config);
        return true;
    }
    if (info.kind == NozzleToolProcessKind::Missing) {
        out = plate;
        return false;
    }
    const NozzleProcessEdits edits = this->nozzle_process_edits_map();
    const NozzleToolRef      ref   = this->nozzle_tool_ref(extruder);
    const auto               it    = edits.find(ref.valid ? ref.id : nozzle_tool_id(extruder));
    const DynamicPrintConfig *own  = it != edits.end() ? &it->second : nullptr;
    const Preset *preset = info.kind == NozzleToolProcessKind::FollowsPlate ? nullptr : this->prints.find_preset(info.name, false);
    out = nozzle_tool_process(plate, preset != nullptr ? preset->config : plate, own);
    // H3C fix: a chosen process's layer height sizes its nozzle's slabs on a mixed-diameter plate (an automatic pick's does not).
    if (info.kind == NozzleToolProcessKind::Chosen && preset != nullptr)
        set_nozzle_tool_layer_height(out, preset->config);
    return true;
}

std::string PresetBundle::plate_print_preset_name() const
{
    return m_tool_view.extruder >= 0 ? m_tool_view.plate.name : this->prints.get_selected_preset_name();
}

void PresetBundle::apply_plate_keys_to_tool_view()
{
    if (m_tool_view.extruder < 0)
        return;
    DynamicPrintConfig &edited = this->prints.get_edited_preset().config;
    for (const std::string &key : m_tool_view.plate.config.keys())
        if (is_plate_process_option(key))
            if (const ConfigOption *opt = m_tool_view.plate.config.option(key); opt != nullptr) {
                const ConfigOption *own = edited.option(key);
                if (own == nullptr || !(*own == *opt))
                    edited.set_key_value(key, opt->clone());
            }
}

double PresetBundle::plate_process_nozzle() const
{
    // Only where this project's sizes differ from the printer preset's: a printer preset cut for mixed sizes (U1 0.4+0.6) has
    // processes of its own. Owner bug 2026-12-14: also one size other than the preset's on every nozzle (an H2D 0.4 preset set to
    // two 0.8 nozzles whose variant did not follow: a project switched in, the sidebar's Diameter, a user or changed printer
    // preset): the Plate listed the 0.4 processes, so "Use one process" printed both 0.8 nozzles with a 0.4 process.
    if (!supports_nozzle_processes(this->nozzle_tool_config()))
        return 0.;
    return project_plate_nozzle_size(this->preset_nozzle_diameters(), this->effective_nozzle_diameters());
}

std::vector<NozzleProcessCandidate> PresetBundle::nozzle_process_replacement_candidates(double nozzle) const
{
    std::vector<NozzleProcessCandidate> out;
    for (const Preset &preset : this->prints.get_presets()) {
        if (preset.is_default || !preset.is_visible || preset.type != Preset::TYPE_PRINT || !this->nozzle_process_fits_size(preset, nozzle))
            continue;
        const auto *lh = preset.config.option<ConfigOptionFloat>("layer_height");
        out.push_back({ preset.name, lh != nullptr ? lh->value : 0., preset.is_system });
    }
    return out;
}

std::string PresetBundle::nozzle_size_default_process(double nozzle) const
{
    const Preset &printer = this->printers.get_edited_preset();
    const auto   *nd      = printer.config.option<ConfigOptionFloats>("nozzle_diameter");
    const Preset *variant = system_printer_variant_of_size(this->printers, printer.config.opt_string("printer_model"),
                                                           nd != nullptr ? nd->values.size() : 0, nozzle);
    if (variant == nullptr)
        return std::string();
    const auto *name = variant->config.option<ConfigOptionString>("default_print_profile");
    return name != nullptr ? name->value : std::string();
}

bool PresetBundle::replace_incompatible_plate_process()
{
    if (m_tool_view.extruder >= 0 || this->prints.get_selected_idx() == size_t(-1))
        return false;
    // Only where this project's sizes made the mix (an H2D 0.4 preset carrying a 0.8 and a 0.2): other printers keep today's handling.
    const double nozzle = this->plate_process_nozzle();
    if (!(nozzle > 0.))
        return false;
    const Preset &selected = this->prints.get_selected_preset();
    if (selected.is_default)
        return false;
    // Made for the finest nozzle, or for no particular size: it stays.
    const double made_for = process_nozzle_claim(selected, this->prints, this->printers);
    if (!(made_for > 0.) || std::abs(made_for - nozzle) < EPSILON || this->nozzle_process_fits_size(selected, nozzle))
        return false;
    // The layer height the project had (its edited value, else the preset's).
    const auto       *lh       = this->prints.get_edited_preset().config.option<ConfigOptionFloat>("layer_height");
    const std::string old_name = selected.name;
    const std::string new_name = choose_process_replacement(this->nozzle_process_replacement_candidates(nozzle), lh != nullptr ? lh->value : 0.,
                                                            this->nozzle_size_default_process(nozzle));
    if (new_name.empty() || new_name == old_name || !this->prints.select_preset_by_name(new_name, true))
        return false;
    BOOST_LOG_TRIVIAL(info) << "mixed nozzle plate: Plate process '" << old_name << "' was made for a " << made_for << " mm nozzle, replaced by '"
                            << new_name << "' for the " << nozzle << " mm nozzle (the project's changes to it dropped)";
    m_process_replacements.push_back({ -1, old_name, new_name, made_for, nozzle });
    this->update_compatible(PresetSelectCompatibleType::Never);
    return true;
}

std::vector<PresetBundle::ProcessReplacement> PresetBundle::take_process_replacements()
{
    std::vector<ProcessReplacement> out;
    out.swap(m_process_replacements);
    return out;
}

void PresetBundle::apply_tool_view_compatibility()
{
    if (m_tool_view.extruder < 0) {
        // Owner report 2026-12-01 (H2D 0.8 + 0.2 on the 0.4 printer preset): the Plate's process list offered the 0.4 processes.
        // With several nozzle sizes the Plate's layer height is the finest nozzle's base layer and each bigger nozzle takes its
        // own process (auto-picked or chosen on its chip), so the Plate lists what fits the finest nozzle. The selected
        // process stays listed; nothing is reselected here.
        const double nozzle = this->plate_process_nozzle();
        if (!(nozzle > 0.))
            return;
        const Preset     &selected = this->prints.get_selected_preset();
        std::vector<char> fits;
        for (const Preset &preset : this->prints.get_presets())
            fits.push_back(preset.is_default ? (preset.is_compatible ? 1 : 0) :
                           &preset == &selected ? (preset.is_compatible || nozzle_process_fits_size(preset, nozzle) ? 1 : 0) :
                                                  (nozzle_process_fits_size(preset, nozzle) ? 1 : 0));
        size_t i = 0;
        for (const Preset &preset : this->prints.get_presets())
            const_cast<Preset &>(preset).is_compatible = fits[i++] != 0;
        this->prints.get_edited_preset().is_compatible = selected.is_compatible;
        return;
    }
    // P9: by the shown tool's size (an extruder's or a rack slot's), worked out once.
    const NozzleToolRef ref = this->nozzle_tool_ref(size_t(m_tool_view.extruder));
    std::vector<char> fits;
    for (const Preset &preset : this->prints.get_presets())
        fits.push_back(preset.is_default ? (preset.is_compatible ? 1 : 0) : (ref.valid && nozzle_process_fits_size(preset, ref.diameter) ? 1 : 0));
    size_t i = 0;
    for (const Preset &preset : this->prints.get_presets())
        const_cast<Preset &>(preset).is_compatible = fits[i++] != 0;
}

void PresetBundle::store_tool_view_edits()
{
    if (m_tool_view.extruder < 0)
        return;
    const size_t e = size_t(m_tool_view.extruder);
    // A tool that follows the plate edits the plate's process as the plate has it; any other tool its own profile.
    const DynamicPrintConfig &base = m_tool_view.follows_plate ? m_tool_view.plate.config : this->prints.get_selected_preset().config;
    this->set_nozzle_process_edits(e, nozzle_process_diff(this->prints.get_edited_preset().config, base));
}

bool PresetBundle::begin_nozzle_tool_view(size_t extruder)
{
    if (m_tool_view.extruder == int(extruder))
        return true;
    this->end_nozzle_tool_view();
    // P9: any tool, the rack slots past the extruders included.
    if (!supports_nozzle_processes(this->nozzle_tool_config()) || extruder >= this->nozzle_tool_count() ||
        this->prints.get_selected_idx() == size_t(-1))
        return false;
    const NozzleToolProcess info = this->nozzle_tool_process_info(extruder);
    const Preset *tool_preset = info.kind == NozzleToolProcessKind::Chosen || info.kind == NozzleToolProcessKind::AutoPicked ?
                                    this->prints.find_preset(info.name, false) : nullptr;
    const bool follows = tool_preset == nullptr;
    const NozzleProcessEdits edits = this->nozzle_process_edits_map();
    const NozzleToolRef      ref   = this->nozzle_tool_ref(extruder);
    const auto it = edits.find(ref.id);

    m_tool_view.plate         = this->prints.get_edited_preset();
    m_tool_view.plate_idx     = this->prints.get_selected_idx();
    m_tool_view.extruder      = int(extruder);
    m_tool_view.follows_plate = follows;
    m_tool_view.auto_picked   = info.kind == NozzleToolProcessKind::AutoPicked;
    this->prints.get_selected_preset().is_dirty = false;
    if (!follows)
        this->prints.select_preset_by_name(tool_preset->name, true);
    // A tool that follows the plate starts from the plate's process as edited; its own changes go on top.
    DynamicPrintConfig &edited = this->prints.get_edited_preset().config;
    if (follows)
        edited = m_tool_view.plate.config;
    if (it != edits.end())
        for (const std::string &key : it->second.keys())
            edited.set_key_value(key, it->second.option(key)->clone());
    m_tool_view.tool_preset = this->prints.get_selected_preset_name();
    // The preset list offers the processes that fit the tool's nozzle (its size, this printer model), not the plate's.
    this->apply_tool_view_compatibility();
    this->apply_plate_keys_to_tool_view();
    const std::vector<std::string> plate_keys = plate_process_option_keys();
    this->prints.set_dirty_ignore(std::set<std::string>(plate_keys.begin(), plate_keys.end()));
    this->prints.update_dirty();
    BOOST_LOG_TRIVIAL(info) << "per-nozzle process P8: showing " << ref.id << " with '" << m_tool_view.tool_preset << "'"
                            << (follows ? " (follows the plate)" : "") << ", plate '" << m_tool_view.plate.name << "' kept aside";
    return true;
}

void PresetBundle::end_nozzle_tool_view()
{
    if (m_tool_view.extruder < 0)
        return;
    this->store_tool_view_edits();
    const int e = m_tool_view.extruder;
    this->prints.get_selected_preset().is_dirty = false;
    this->prints.set_dirty_ignore({});
    // By name: saving the tool's profile may have inserted a preset before the plate's.
    if (!this->prints.select_preset_by_name(m_tool_view.plate.name, true) && m_tool_view.plate_idx < this->prints.size())
        this->prints.select_preset(m_tool_view.plate_idx);
    this->prints.get_edited_preset().config = m_tool_view.plate.config;
    m_tool_view = NozzleToolView();
    // The process list offers what fits the printer again (no selection changes).
    this->update_compatible(PresetSelectCompatibleType::Never);
    this->prints.update_dirty();
    BOOST_LOG_TRIVIAL(info) << "per-nozzle process P8: back to the plate from T" << e + 1 << ", plate '" << this->prints.get_edited_preset().name << "'";
}

void PresetBundle::nozzle_tool_view_plate_key_changed(const std::string &key)
{
    if (m_tool_view.extruder < 0 || !is_plate_process_option(key))
        return;
    if (const ConfigOption *opt = this->prints.get_edited_preset().config.option(key))
        m_tool_view.plate.config.set_key_value(key, opt->clone());
}

void PresetBundle::nozzle_tool_view_sync()
{
    if (m_tool_view.extruder < 0)
        return;
    const size_t      e        = size_t(m_tool_view.extruder);
    const std::string selected = this->prints.get_selected_preset_name();
    if (selected != m_tool_view.tool_preset) {
        // Another profile for the tool (picked in the combo, or the shown one saved under a new name).
        m_tool_view.follows_plate = false;
        m_tool_view.auto_picked   = false;
        m_tool_view.tool_preset   = selected;
        const NozzleToolRef ref = this->nozzle_tool_ref(e);
        if (ref.valid && ref.slot > 0) {
            // P9: a rack slot's choice, by its id (its changes are stored right below, against the new profile).
            std::map<std::string, std::string> names = nozzle_slot_process_names(this->project_config);
            names[ref.id] = selected;
            this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings(serialize_nozzle_slot_process_names(names)));
        } else {
            std::vector<std::string> selection = this->nozzle_process_selection();
            if (e < selection.size()) {
                selection[e] = selected;
                auto *opt    = this->project_config.option<ConfigOptionStrings>("nozzle_process_presets", true);
                opt->values  = nozzle_process_stored(std::move(selection));
            }
        }
        BOOST_LOG_TRIVIAL(info) << "per-nozzle process P8: " << (ref.valid ? ref.id : nozzle_tool_id(e)) << " now uses '" << selected << "'";
    }
    this->apply_plate_keys_to_tool_view();
    this->store_tool_view_edits();
    this->prints.update_dirty();
}

void PresetBundle::nozzle_tool_view_before_save()
{
    if (m_tool_view.extruder < 0)
        return;
    // The saved profile keeps its own plate-wide values (the layer height it was made with...), not the Plate's.
    DynamicPrintConfig       &edited = this->prints.get_edited_preset().config;
    const DynamicPrintConfig &own    = m_tool_view.follows_plate ? m_tool_view.plate.config : this->prints.get_selected_preset().config;
    for (const std::string &key : own.keys())
        if (is_plate_process_option(key))
            edited.set_key_value(key, own.option(key)->clone());
}

void PresetBundle::nozzle_tool_view_after_save() { this->nozzle_tool_view_sync(); }

DynamicPrintConfig PresetBundle::full_fff_config(const std::vector<int> *filament_map) const
{
    DynamicPrintConfig out;
    out.apply(FullPrintConfig::defaults());
    // Per-nozzle process P8: the plate's process, also while the Process tab shows a tool's profile.
    const Preset &plate_preset = this->plate_print_preset();
    out.apply(plate_preset.config);
    // Add the default filament preset to have the "filament_preset_id" defined.
	out.apply(this->filaments.default_preset().config);
	out.apply(this->printers.get_edited_preset().config);
    out.apply(this->project_config);

    // BBS
    // Before the presets load, filament_presets is empty; that bundle has one filament, the edited preset.
    size_t  num_filaments = std::max<size_t>(this->filament_presets.size(), 1);
    auto* extruder_diameter = dynamic_cast<const ConfigOptionFloats*>(out.option("nozzle_diameter"));
    // Collect the "compatible_printers_condition" and "inherits" values over all presets (print, filaments, printers) into a single vector.
    std::vector<std::string> compatible_printers_condition;
    std::vector<std::string> compatible_prints_condition;
    std::vector<std::string> inherits;
    std::vector<std::string> filament_ids;
    std::vector<std::string> print_compatible_printers;
    //BBS: add logic for settings check between different system presets
    std::vector<std::string> different_settings;
    std::string different_print_settings, different_printer_settings;
    compatible_printers_condition.emplace_back(plate_preset.compatible_printers_condition());

    const ConfigOptionStrings* compatible_printers =  plate_preset.config.option<ConfigOptionStrings>("compatible_printers");
    if (compatible_printers)
        print_compatible_printers = compatible_printers->values;
    //BBS: add logic for settings check between different system presets
    std::string print_inherits = plate_preset.inherits();
    inherits                     .emplace_back(print_inherits);
    const Preset* print_parent_preset =  this->prints.get_preset_parent(plate_preset);
    // A system process has no "inherits", so get_preset_parent() finds no parent for it and an
    // edited system process was saved with no "different_settings_to_system" entry. On open,
    // load_external_preset() then put every changed value back to the system preset's (hand
    // test 2026-11-15, PR #1021). Before Per-nozzle process P8 this was get_selected_preset_parent(),
    // which is the system preset itself for a system selection (and the default preset for a user
    // preset of its own); keep that reference. While a tool's profile is shown, the selected preset
    // is the tool's, so the plate's own stored preset is the reference.
    if (print_parent_preset == nullptr && plate_preset.inherits().empty()) {
        if (m_tool_view.extruder < 0) {
            print_parent_preset = this->prints.get_selected_preset_parent();
        } else if (const Preset *stored = this->prints.find_preset(plate_preset.name, false); stored != nullptr && stored->is_system) {
            print_parent_preset = stored;
        }
    }
    if (print_parent_preset) {
        std::vector<std::string> dirty_options = this->prints.dirty_options_without_option_list(&plate_preset, print_parent_preset, ignore_settings_list, false);
        if (!dirty_options.empty()) {
            different_print_settings = Slic3r::escape_strings_cstyle(dirty_options);
        }
    }
    different_settings.emplace_back(different_print_settings);

    if (num_filaments <= 1) {
        out.apply(this->filaments.get_edited_preset().config);

        // Snapmaker: align the flow-variant segment of every filament vector option.
        {
            const DynamicPrintConfig &filament_cfg = this->filaments.get_edited_preset().config;
            const auto *flow_support = filament_cfg.option<ConfigOptionStrings>("filament_flow_support");
            int flow_step_size = 1;
            if (flow_support != nullptr && !flow_support->values.empty())
                flow_step_size = int(flow_support->values.size());

            for (const std::string &key : filament_flow_variant_options()) {
                ConfigOption *opt_dst = out.option(key, false);
                if (opt_dst == nullptr || opt_dst->is_scalar())
                    continue;

                auto *opt_vec_dst = static_cast<ConfigOptionVectorBase*>(opt_dst);
                if (opt_vec_dst->size() != size_t(flow_step_size))
                    opt_vec_dst->resize(size_t(flow_step_size));
            }
            if (ConfigOption *flow_support_dst = out.option("filament_flow_support", false);
                flow_support_dst != nullptr && !flow_support_dst->is_scalar()) {
                auto *flow_support_vec = static_cast<ConfigOptionVectorBase*>(flow_support_dst);
                if (flow_support_vec->size() != size_t(flow_step_size))
                    flow_support_vec->resize(size_t(flow_step_size));
            }
            out.option<ConfigOptionInts>("filament_flow_step_size", true)->values = { flow_step_size };
        }

        compatible_printers_condition.emplace_back(this->filaments.get_edited_preset().compatible_printers_condition());
        compatible_prints_condition  .emplace_back(this->filaments.get_edited_preset().compatible_prints_condition());
        //BBS: add logic for settings check between different system presets
        //std::string filament_inherits = this->filaments.get_edited_preset().inherits();
        std::string current_preset_name = this->filament_presets.empty() ? this->filaments.get_edited_preset().name : this->filament_presets[0];
        const Preset* preset = this->filaments.find_preset(current_preset_name, true);
        std::string filament_inherits = preset->inherits();
        inherits                     .emplace_back(filament_inherits);
        filament_ids.emplace_back(this->filaments.get_edited_preset().filament_id);

        std::string different_filament_settings;
        const Preset* filament_parent_preset =  this->filaments.get_selected_preset_parent();
        if (filament_parent_preset) {
            std::vector<std::string> dirty_options = this->filaments.dirty_options_without_option_list(&(this->filaments.get_edited_preset()), filament_parent_preset, ignore_settings_list, false);
            if (!dirty_options.empty()) {
                different_filament_settings = Slic3r::escape_strings_cstyle(dirty_options);
            }
        }

        different_settings.emplace_back(different_filament_settings);
    } else {
        // Retrieve filament presets and build a single config object for them.
        // First collect the filament configurations based on the user selection of this->filament_presets.
        // Here this->filaments.find_preset() and this->filaments.first_visible() return the edited copy of the preset if active.
        std::vector<const DynamicPrintConfig*> filament_configs;
        std::vector<const Preset*> filament_presets;
        for (const std::string& filament_preset_name : this->filament_presets) {
            const Preset* preset = this->filaments.find_preset(filament_preset_name, true);
            filament_presets.emplace_back(preset);
            filament_configs.emplace_back(&(preset->config));
        }
        while (filament_configs.size() < num_filaments) {
            const Preset* preset = &this->filaments.first_visible();
            filament_presets.emplace_back(preset);
            filament_configs.emplace_back(&(preset->config));
        }
        for (int index = 0; index < num_filaments; index++) {
            const DynamicPrintConfig *cfg = filament_configs[index];
            const Preset *preset = filament_presets[index];
            // The compatible_prints/printers_condition() returns a reference to configuration key, which may not yet exist.
            DynamicPrintConfig &cfg_rw = *const_cast<DynamicPrintConfig*>(cfg);
            compatible_printers_condition.emplace_back(Preset::compatible_printers_condition(cfg_rw));
            compatible_prints_condition  .emplace_back(Preset::compatible_prints_condition(cfg_rw));

            //BBS: add logic for settings check between different system presets
            std::string filament_inherits = Preset::inherits(cfg_rw);
            inherits                     .emplace_back(filament_inherits);
            filament_ids.emplace_back(preset->filament_id);
            std::string different_filament_settings;

            const Preset* filament_parent_preset = nullptr;
            if (preset->is_system || preset->is_default) {
                bool is_selected = this->filaments.get_selected_preset_name() == preset->name;
                if (is_selected) {
                    //use the real preset
                    filament_parent_preset = const_cast<PresetBundle*>(this)->filaments.find_preset(preset->name, false, true);
                }
                else {
                    filament_parent_preset = preset;
                }
            }
            else if (!filament_inherits.empty())
                filament_parent_preset =  const_cast<PresetBundle*>(this)->filaments.find_preset2(filament_inherits, false);

            if (filament_parent_preset) {
                std::vector<std::string> dirty_options = cfg_rw.diff(filament_parent_preset->config);
                if (!dirty_options.empty()) {
                    auto iter = dirty_options.begin();
                    while (iter != dirty_options.end()) {
                        if (ignore_settings_list.find(*iter) != ignore_settings_list.end()) {
                            iter = dirty_options.erase(iter);
                        }
                        else {
                            ++iter;
                        }
                    }
                    different_filament_settings = Slic3r::escape_strings_cstyle(dirty_options);
                }
            }

            different_settings.emplace_back(different_filament_settings);
        }

        // Snapmaker: flow variant: "filament_flow_step_size" init
        std::vector<int> flow_step_sizes(num_filaments, 1);
        for (size_t i = 0; i < num_filaments; ++i) {
            const auto *flow_support = filament_configs[i]->option<ConfigOptionStrings>("filament_flow_support");
            if (flow_support != nullptr && !flow_support->values.empty())
                flow_step_sizes[i] = int(flow_support->values.size());
        }

        size_t flow_total_size = 0;
        for (int step_size : flow_step_sizes)
            flow_total_size += size_t(step_size);

        // loop through options and apply them to the resulting config.
        for (const t_config_option_key &key : this->filaments.default_preset().config.keys()) {
			if (key == "compatible_prints" || key == "compatible_printers")
				continue;
            // Get a destination option.
            ConfigOption *opt_dst = out.option(key, false);
            if (opt_dst->is_scalar()) {
                // Get an option, do not create if it does not exist.
                const ConfigOption *opt_src = filament_configs.front()->option(key);
                if (opt_src != nullptr)
                    opt_dst->set(opt_src);
            } else if (is_filament_flow_variant_option(key) || key == "filament_flow_support") {
                ConfigOptionVectorBase* opt_vec_dst = static_cast<ConfigOptionVectorBase*>(opt_dst);
                opt_vec_dst->resize(flow_total_size);
                size_t segment_start = 0;
                for (size_t i = 0; i < num_filaments; ++i) {
                    const ConfigOption *opt_src = filament_configs[i]->option(key);
                    if (opt_src != nullptr && !opt_src->is_scalar())
                        compose_filament_flow_variant_segment(*opt_vec_dst, *static_cast<const ConfigOptionVectorBase *>(opt_src),
                                                              segment_start, size_t(flow_step_sizes[i]));
                    segment_start += size_t(flow_step_sizes[i]);
                }
            } else {
                ConfigOptionVectorBase* opt_vec_dst = static_cast<ConfigOptionVectorBase*>(opt_dst);
                opt_vec_dst->resize(num_filaments);
                for (size_t i = 0; i < num_filaments; ++i) {
                    const ConfigOption *opt_src = filament_configs[i]->option(key);
                    if (opt_src != nullptr && !opt_src->is_scalar() && static_cast<const ConfigOptionVectorBase*>(opt_src)->size() > 0)
                        opt_vec_dst->set_at(opt_src, i, 0);
                }
            }
        }
        out.option<ConfigOptionInts>("filament_flow_step_size", true)->values = flow_step_sizes;
    }

    //BBS: add logic for settings check between different system presets
    std::string printer_inherits = this->printers.get_edited_preset().inherits();
    // Don't store the "compatible_printers_condition" for the printer profile, there is none.
    inherits                     .emplace_back(printer_inherits);
    const Preset* printer_parent_preset =  this->printers.get_selected_preset_parent();
    if (printer_parent_preset) {
        std::vector<std::string> dirty_options = this->printers.dirty_options_without_option_list(&(this->printers.get_edited_preset()), printer_parent_preset, ignore_settings_list, false);
        if (!dirty_options.empty()) {
            different_printer_settings = Slic3r::escape_strings_cstyle(dirty_options);
        }
    }
    different_settings.emplace_back(different_printer_settings);

    // These value types clash between the print and filament profiles. They should be renamed.
    out.erase("compatible_prints");
    out.erase("compatible_prints_condition");
    out.erase("compatible_printers");
    out.erase("compatible_printers_condition");
    out.erase("inherits");
    //BBS: add logic for settings check between different system presets
    out.erase("different_settings_to_system");

    static const char* keys[] = {"support_filament", "support_interface_filament", "wipe_tower_filament"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++ i) {
        std::string key = std::string(keys[i]);
        auto *opt = dynamic_cast<ConfigOptionInt*>(out.option(key, false));
        assert(opt != nullptr);
        opt->value = boost::algorithm::clamp<int>(opt->value, 0, int(num_filaments));
    }

    // EdgeSlicer surface filaments: 0 = follow the outer wall; a filament that is gone falls back to 0 too.
    // Orca #17655: the brim filament goes back to Default (0) the same way.
    for (const char *key : {"top_surface_filament", "bottom_surface_filament", "ironing_filament", "brim_filament_id"})
        if (auto *opt = dynamic_cast<ConfigOptionInt*>(out.option(key, false)); opt != nullptr && (opt->value < 0 || opt->value > int(num_filaments)))
            opt->value = 0;

    // Mixed filaments in "Filament for Features" (phase 1): the walls and the outer wall may name a mixed row (ids
    // after the physical filaments); the slicer resolves it to a physical filament per layer. A row that is gone
    // falls back as a missing filament does (walls: filament 1; outer wall: 0, follow the walls).
    const int num_wall_filaments = int(this->mixed_filaments.total_filaments(num_filaments));
    if (auto *opt = dynamic_cast<ConfigOptionInt*>(out.option("outer_wall_filament", false)); opt != nullptr && (opt->value < 0 || opt->value > num_wall_filaments))
        opt->value = 0;
    static const char* keys_1based[] = {"wall_filament", "sparse_infill_filament", "solid_infill_filament"};
    for (size_t i = 0; i < sizeof(keys_1based) / sizeof(keys_1based[0]); ++ i) {
        std::string key = std::string(keys_1based[i]);
        auto *opt = dynamic_cast<ConfigOptionInt*>(out.option(key, false));
        assert(opt != nullptr);
        const int bound = i == 0 ? num_wall_filaments : int(num_filaments);
        if(opt->value < 1 || opt->value > bound)
            opt->value = 1;
    }
    out.option<ConfigOptionString >("print_settings_id",    true)->value  = this->plate_print_preset_name();
    out.option<ConfigOptionStrings>("filament_settings_id", true)->values = this->filament_presets;
    out.option<ConfigOptionString >("printer_settings_id",  true)->value  = this->printers.get_selected_preset_name();
    out.option<ConfigOptionStrings>("filament_ids", true)->values = filament_ids;
    // Serialize the collected "compatible_printers_condition" and "inherits" fields.
    // There will be 1 + num_exturders fields for "inherits" and 2 + num_extruders for "compatible_printers_condition" stored.
    // The vector will not be stored if all fields are empty strings.
    auto add_if_some_non_empty = [&out](std::vector<std::string> &&values, const std::string &key) {
        bool nonempty = false;
        for (const std::string &v : values)
            if (! v.empty()) {
                nonempty = true;
                break;
            }
        if (nonempty)
            out.set_key_value(key, new ConfigOptionStrings(std::move(values)));
    };
    add_if_some_non_empty(std::move(compatible_printers_condition), "compatible_machine_expression_group");
    add_if_some_non_empty(std::move(compatible_prints_condition),   "compatible_process_expression_group");
    add_if_some_non_empty(std::move(inherits),                      "inherits_group");
    //BBS: add logic for settings check between different system presets
    add_if_some_non_empty(std::move(different_settings),            "different_settings_to_system");
    add_if_some_non_empty(std::move(print_compatible_printers),     "print_compatible_printers");
    // The vendor profile versions behind the presets, so that a later open can tell nothing changed under them.
    if (std::vector<std::string> versions = this->project_vendor_versions(); !versions.empty())
        out.set_key_value("profile_vendor_versions", new ConfigOptionStrings(std::move(versions)));

	out.option<ConfigOptionEnumGeneric>("printer_technology", true)->value = ptFFF;
    // Per-nozzle process P2: the filament -> nozzle assignment only applies to a toolchanger (Bambu's grouping
    // machines route filaments with filament_map); a project carried over to another printer drops it.
    if (!supports_filament_nozzle_assignment(out))
        out.set_key_value("filament_nozzle_assignment", new ConfigOptionInts());
    // Chip-scope fix: a plate's own filament map, so each filament's per-nozzle values below are those of the nozzle the plate
    // prints it on (the caller applies the plate's config afterwards, which sets the same map).
    if (filament_map != nullptr && !filament_map->empty())
        out.set_key_value("filament_map", new ConfigOptionInts(*filament_map));
    // Per-nozzle process P1: each extruder's chosen process into its slots of the process keys. Nothing
    // changes unless a nozzle has a process of its own.
    this->fill_nozzle_processes(out);
    return out;
}

DynamicPrintConfig PresetBundle::full_sla_config() const
{
    DynamicPrintConfig out;
    out.apply(SLAFullPrintConfig::defaults());
    out.apply(this->sla_prints.get_edited_preset().config);
    out.apply(this->sla_materials.get_edited_preset().config);
    out.apply(this->printers.get_edited_preset().config);
    // There are no project configuration values as of now, the project_config is reserved for FFF printers.
//    out.apply(this->project_config);

    // Collect the "compatible_printers_condition" and "inherits" values over all presets (sla_prints, sla_materials, printers) into a single vector.
    std::vector<std::string> compatible_printers_condition;
	std::vector<std::string> compatible_prints_condition;
    std::vector<std::string> inherits;
    compatible_printers_condition.emplace_back(this->sla_prints.get_edited_preset().compatible_printers_condition());
	inherits					 .emplace_back(this->sla_prints.get_edited_preset().inherits());
    compatible_printers_condition.emplace_back(this->sla_materials.get_edited_preset().compatible_printers_condition());
	compatible_prints_condition  .emplace_back(this->sla_materials.get_edited_preset().compatible_prints_condition());
    inherits                     .emplace_back(this->sla_materials.get_edited_preset().inherits());
    inherits                     .emplace_back(this->printers.get_edited_preset().inherits());

    // These two value types clash between the print and filament profiles. They should be renamed.
    out.erase("compatible_printers");
    out.erase("compatible_printers_condition");
    out.erase("inherits");

    out.option<ConfigOptionString >("sla_print_settings_id",    true)->value  = this->sla_prints.get_selected_preset_name();
    out.option<ConfigOptionString >("sla_material_settings_id", true)->value  = this->sla_materials.get_selected_preset_name();
    out.option<ConfigOptionString >("printer_settings_id",      true)->value  = this->printers.get_selected_preset_name();

    // Serialize the collected "compatible_printers_condition" and "inherits" fields.
    // There will be 1 + num_exturders fields for "inherits" and 2 + num_extruders for "compatible_printers_condition" stored.
    // The vector will not be stored if all fields are empty strings.
    auto add_if_some_non_empty = [&out](std::vector<std::string> &&values, const std::string &key) {
        bool nonempty = false;
        for (const std::string &v : values)
            if (! v.empty()) {
                nonempty = true;
                break;
            }
        if (nonempty)
            out.set_key_value(key, new ConfigOptionStrings(std::move(values)));
    };
    add_if_some_non_empty(std::move(compatible_printers_condition), "compatible_machine_expression_group");
    add_if_some_non_empty(std::move(compatible_prints_condition),   "compatible_process_expression_group");
    add_if_some_non_empty(std::move(inherits),                      "inherits_group");

	out.option<ConfigOptionEnumGeneric>("printer_technology", true)->value = ptSLA;
	return out;
}

// Load an external config file containing the print, filament and printer presets.
// Instead of a config file, a G-code may be loaded containing the full set of parameters.
// In the future the configuration will likely be read from an AMF file as well.
// If the file is loaded successfully, its print / filament / printer profiles will be activated.
ConfigSubstitutions PresetBundle::load_config_file(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule)
{
	if (is_gcode_file(path)) {
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" enter, gcodefile %1%, compatibility_rule %2%")%path %compatibility_rule;
        ConfigSubstitutions config_substitutions;
        DynamicPrintConfig  config = config_from_gcode(path, compatibility_rule, config_substitutions);
		load_config_file_config(path, true, std::move(config));
		return config_substitutions;
	}

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(" can not load config file %1% not from gcode")%path ;
    throw Slic3r::RuntimeError(std::string("Unknown configuration file: ") + path);
    
    return ConfigSubstitutions{};
}

DynamicPrintConfig PresetBundle::config_from_gcode(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule,
                                                   ConfigSubstitutions &substitutions) const
{
    DynamicPrintConfig config;
    config.apply(FullPrintConfig::defaults());
    // The config block leaves a few project settings out (filament_colour_type, flush_multiplier_fast);
    // those keep this bundle's values rather than falling back to the defaults.
    config.apply(this->project_config);
    const DynamicPrintConfig base = config;
    substitutions = config.load_from_gcode_file(path, compatibility_rule);
    // Edge: the file's settings are not ones the user wrote. Strip post_process scripts, print-host
    // addresses and the like (UntrustedSettingsGuard) before anything adopts them. Every way of
    // opening a G-code's settings goes through here, so none can skip the check.
    if (untrusted_config_filter)
        untrusted_config_filter(path, config);
    // An empty list of choices sets nothing: G-code written by a tool rather than from presets leaves per-extruder
    // lists such as nozzle_volume_type empty, and the settings tabs expect a choice per extruder. An empty text
    // list, such as filament_multi_colour, is a value of its own and stays.
    for (const std::string &key : config.keys())
        if (const ConfigOption *opt = config.option(key); opt->type() == coEnums && static_cast<const ConfigOptionVectorBase *>(opt)->size() == 0)
            if (const ConfigOption *below = base.option(key); below != nullptr && static_cast<const ConfigOptionVectorBase *>(below)->size() > 0)
                config.set_key_value(key, below->clone());
    Preset::normalize(config);
    // Edge: unlike upstream Orca, the block holds the plain flush_volumes_matrix and the multiplier the
    // slice used (GCode.cpp and the wipe tower apply flush_multiplier when they use the matrix, and
    // flush_multiplier is a single float here, not a list), so both are kept as the file has them.
    return config;
}

std::optional<PresetBundle::Selection> PresetBundle::selection() const
{
    auto capture = [](const PresetCollection &presets, Selection::Collection &out) {
        if (std::any_of(presets.m_presets.begin(), presets.m_presets.end(), [](const Preset &preset) { return preset.is_project_embedded; }))
            return false;
        out.selected = presets.get_selected_preset_name();
        out.edited   = presets.get_edited_preset().config;
        out.saved    = presets.m_saved_preset.config;
        out.visible.reserve(presets.m_presets.size());
        for (const Preset &preset : presets.m_presets)
            out.visible.push_back(preset.is_visible);
        return true;
    };
    Selection selection;
    if (!capture(this->prints, selection.prints) || !capture(this->filaments, selection.filaments) || !capture(this->printers, selection.printers))
        return std::nullopt;
    selection.filament_presets = this->filament_presets;
    selection.project_config   = this->project_config;
    selection.mixed_filaments  = this->mixed_filaments;
    return selection;
}

void PresetBundle::restore_selection(const Selection &selection)
{
    auto restore = [](PresetCollection &presets, const Selection::Collection &saved) {
        presets.reset_project_embedded_presets();
        // Before selecting: select_preset_by_name() passes over a hidden preset.
        assert(presets.m_presets.size() == saved.visible.size());
        for (size_t i = 0; i < std::min(presets.m_presets.size(), saved.visible.size()); ++i)
            presets.m_presets[i].is_visible = saved.visible[i];
        presets.select_preset_by_name(saved.selected, true);
        presets.m_saved_preset.config      = saved.saved;
        presets.get_edited_preset().config = saved.edited;
        presets.update_dirty();
    };
    restore(this->printers, selection.printers);
    restore(this->prints, selection.prints);
    restore(this->filaments, selection.filaments);
    this->update_compatible(PresetSelectCompatibleType::Never);
    this->update_multi_material_filament_presets();
    // Last, as update_multi_material_filament_presets() resizes filament_presets and the flush data in project_config.
    this->filament_presets = selection.filament_presets;
    this->project_config   = selection.project_config;
    this->mixed_filaments  = selection.mixed_filaments;
}

// ---- Project strip P4: each open project's presets, kept aside while another project is shown ----------------------------

PresetBundle::ProjectPresetState PresetBundle::capture_project_presets(bool with_full_config) const
{
    auto embedded_presets_of = [](const PresetCollection &presets) {
        std::vector<const Preset *> out;
        for (const Preset &preset : presets.m_presets)
            if (preset.is_project_embedded)
                out.push_back(&preset);
        return out;
    };
    ProjectPresetState state;
    auto capture = [](const PresetCollection &presets, ProjectPresetState::Collection &out) {
        out.selected = presets.get_selected_preset_name();
        out.edited   = presets.get_edited_preset().config;
        out.saved    = presets.m_saved_preset.config;
        out.preset   = presets.get_selected_preset().config;
    };
    capture(this->printers, state.printers);
    capture(this->prints, state.prints);
    capture(this->filaments, state.filaments);
    state.printer_own_values = m_print_carry_own_values;
    state.filament_presets = this->filament_presets;
    state.project_config   = this->project_config;
    state.mixed_filaments  = this->mixed_filaments;
    if (with_full_config)
        state.full = this->full_config();
    for (const PresetCollection *presets : { static_cast<const PresetCollection *>(&this->prints), static_cast<const PresetCollection *>(&this->filaments),
                                             static_cast<const PresetCollection *>(&this->printers) })
        for (const Preset *preset : embedded_presets_of(*presets)) {
            state.embedded.push_back(*preset);
            state.embedded.back().loading_substitutions = nullptr;
        }
    state.valid = true;
    return state;
}

bool PresetBundle::project_presets_current(const ProjectPresetState &state) const
{
    auto embedded_presets_of = [](const PresetCollection &presets) {
        std::vector<const Preset *> out;
        for (const Preset &preset : presets.m_presets)
            if (preset.is_project_embedded)
                out.push_back(&preset);
        return out;
    };
    if (!state.valid)
        return true;
    auto same = [](const PresetCollection &presets, const ProjectPresetState::Collection &s) {
        return presets.get_selected_preset_name() == s.selected && presets.get_edited_preset().config.equals(s.edited) &&
               presets.m_saved_preset.config.equals(s.saved) && presets.get_selected_preset().config.equals(s.preset);
    };
    if (!same(this->printers, state.printers) || !same(this->prints, state.prints) || !same(this->filaments, state.filaments))
        return false;
    if (this->filament_presets != state.filament_presets || !this->project_config.equals(state.project_config))
        return false;
    if (!std::equal(m_print_carry_own_values.begin(), m_print_carry_own_values.end(), state.printer_own_values.begin(), state.printer_own_values.end(),
                    [](const auto &a, const auto &b) { return a.first == b.first && a.second.equals(b.second); }))
        return false;
    std::vector<const Preset *> loaded;
    for (const PresetCollection *presets : { static_cast<const PresetCollection *>(&this->prints), static_cast<const PresetCollection *>(&this->filaments),
                                             static_cast<const PresetCollection *>(&this->printers) }) {
        const auto e = embedded_presets_of(*presets);
        loaded.insert(loaded.end(), e.begin(), e.end());
    }
    if (loaded.size() != state.embedded.size())
        return false;
    for (size_t i = 0; i < loaded.size(); ++i)
        if (loaded[i]->name != state.embedded[i].name || !loaded[i]->config.equals(state.embedded[i].config))
            return false;
    return true;
}

void PresetBundle::restore_project_presets(const ProjectPresetState &state, std::vector<std::string> *missing)
{
    auto embedded_presets_of = [](const PresetCollection &presets) {
        std::vector<const Preset *> out;
        for (const Preset &preset : presets.m_presets)
            if (preset.is_project_embedded)
                out.push_back(&preset);
        return out;
    };
    if (!state.valid)
        return;
    // The project's own presets: the ones loaded are the shown project's.
    bool same_embedded = true;
    {
        std::vector<const Preset *> loaded;
        for (const PresetCollection *presets : { static_cast<const PresetCollection *>(&this->prints), static_cast<const PresetCollection *>(&this->filaments),
                                                 static_cast<const PresetCollection *>(&this->printers) }) {
            const auto e = embedded_presets_of(*presets);
            loaded.insert(loaded.end(), e.begin(), e.end());
        }
        same_embedded = loaded.size() == state.embedded.size();
        for (size_t i = 0; same_embedded && i < loaded.size(); ++i)
            same_embedded = loaded[i]->name == state.embedded[i].name && loaded[i]->config.equals(state.embedded[i].config);
    }
    if (!same_embedded) {
        this->reset_project_embedded_presets();
        if (!state.embedded.empty()) {
            // load_project_embedded_presets() rebuilds each preset's config in place: hand it copies.
            std::vector<Preset>   copies = state.embedded;
            std::vector<Preset *> ptrs;
            for (Preset &preset : copies) {
                preset.loading_substitutions = nullptr;
                ptrs.push_back(&preset);
            }
            try {
                this->load_project_embedded_presets(ptrs, ForwardCompatibilitySubstitutionRule::EnableSilent);
            } catch (const std::exception &e) {
                BOOST_LOG_TRIVIAL(warning) << "project strip: the project's own presets did not all come back: " << e.what();
            }
        }
    }
    auto restore = [missing](PresetCollection &presets, const ProjectPresetState::Collection &s) {
        // A preset the project uses may be hidden (another printer's, not installed): it is shown again, as opening the
        // project's 3MF does.
        const std::string name = Preset::remove_suffix_modified(s.selected);
        if (Preset *preset = presets.find_preset(name, false, true); preset != nullptr && preset->name == name)
            preset->is_visible = true;
        presets.select_preset_by_name(name, true);
        const Preset &selected = presets.get_selected_preset();
        if (selected.name != name) {
            BOOST_LOG_TRIVIAL(warning) << "project strip: the project's preset \"" << name << "\" is gone, its values go on \"" << selected.name << "\"";
            if (missing != nullptr)
                missing->push_back(name);
        } else if (selected.config.equals(s.preset)) {
            // Unchanged since: the exact baseline, so the project's dirty state is what it was.
            presets.m_saved_preset.config = s.saved;
        }
        presets.get_edited_preset().config = s.edited;
        presets.update_dirty();
    };
    restore(this->printers, state.printers);
    restore(this->prints, state.prints);
    restore(this->filaments, state.filaments);
    this->update_compatible(PresetSelectCompatibleType::Never);
    this->update_multi_material_filament_presets();
    m_print_carry_own_values = state.printer_own_values;
    // Last, as update_multi_material_filament_presets() resizes filament_presets and the flush data in project_config.
    this->filament_presets = state.filament_presets;
    this->project_config   = state.project_config;
    this->mixed_filaments  = state.mixed_filaments;
}

// Load a config file from a boost property_tree. This is a private method called from load_config_file.
// is_external == false on if called from ConfigWizard
void PresetBundle::load_config_file_config(const std::string &name_or_path, bool is_external, DynamicPrintConfig &&config, Semver file_version, bool selected, bool is_custom_defined,
                                           const t_config_option_keys *file_keys)
{
    // Per-nozzle process P8: a project or config file replaces the plate's process; a tool's profile shown in the Process tab
    // is put back first.
    this->end_nozzle_tool_view();
    PrinterTechnology printer_technology = Preset::printer_technology(config);

    // Project values the system presets put back (ExternalPresetResetPolicy). The keys the file holds: a key it
    // lacks follows the system preset as before and is not reported. The project's settings are kept aside for
    // "Keep project values" until it is known whether anything was put back.
    const bool keep_project_values = m_keep_project_values;
    m_keep_project_values = false;
    m_project_value_resets.clear();
    m_last_project_load.reset();
    m_flush_matrix_needs_recalc = false;
    std::unique_ptr<LastProjectLoad> this_load;
    if (is_external) {
        // Another project's settings: what the previous one set on its printers is not theirs.
        m_print_carry_own_values.clear();
        this_load = std::make_unique<LastProjectLoad>();
        this_load->name_or_path = name_or_path;
        this_load->config       = config;
        this_load->file_version = file_version;
        const t_config_option_keys held = file_keys != nullptr ? *file_keys : config.keys();
        this_load->held_keys.insert(held.begin(), held.end());
    }
    // The vendor profiles the project was saved against that are still the installed version: their presets keep
    // the project's values (nothing for them to catch up on).
    std::set<std::string> current_vendors;
    if (const auto *versions = config.option<ConfigOptionStrings>("profile_vendor_versions"); versions != nullptr) {
        for (const std::string &entry : versions->values) {
            const size_t eq = entry.rfind('=');
            if (eq == std::string::npos || eq == 0)
                continue;
            const auto vendor = this->vendors.find(entry.substr(0, eq));
            if (vendor != this->vendors.end() && vendor->second.config_version.to_string() == entry.substr(eq + 1))
                current_vendors.insert(vendor->first);
        }
    }
    config.erase("profile_vendor_versions");
    // Values full_fff_config() composes into a project rather than takes from the presets: the project-wide options (the
    // filament colours...) and, when tools print with processes of their own (process_extruder_values), the per-nozzle
    // process slots. On open they follow the presets as before, kept profiles or not, and are not reported.
    std::set<std::string> follow_parent_keys(s_project_options.begin(), s_project_options.end());
    if (const auto *split = config.option<ConfigOptionBool>("process_extruder_values"); split != nullptr && split->value) {
        for (const std::string &key : print_config_def.keys())
            if (is_per_nozzle_process_option(key) || boost::algorithm::starts_with(key, "nozzle_") ||
                boost::algorithm::starts_with(key, "print_extruder_") || key == "process_extruder_values")
                follow_parent_keys.insert(key);
    }
    std::vector<std::string>  reset_keys;
    ExternalPresetResetPolicy reset_policy;
    reset_policy.follow_parent_keys = &follow_parent_keys;
    reset_policy.current_vendors = &current_vendors;
    reset_policy.keep_all        = keep_project_values;
    reset_policy.held_keys       = this_load ? &this_load->held_keys : nullptr;
    reset_policy.reset_keys      = &reset_keys;
    auto note_resets = [this, &reset_keys](Preset::Type type, int filament_slot, const Preset *loaded) {
        if (!reset_keys.empty() && loaded != nullptr) {
            std::sort(reset_keys.begin(), reset_keys.end());
            reset_keys.erase(std::unique(reset_keys.begin(), reset_keys.end()), reset_keys.end());
            BOOST_LOG_TRIVIAL(warning) << "load_config_file_config: " << reset_keys.size() << " project value(s) of " << loaded->name
                                       << " put back to the system preset's: " << boost::algorithm::join(reset_keys, ", ");
            m_project_value_resets.push_back({ type, filament_slot, loaded->name, std::move(reset_keys) });
        }
        reset_keys.clear();
    };

    auto clear_compatible_printers = [](DynamicPrintConfig& config){
        ConfigOption *opt_compatible = config.optptr("compatible_printers");
        if (opt_compatible != nullptr) {
            assert(opt_compatible->type() == coStrings);
            if (opt_compatible->type() == coStrings)
                static_cast<ConfigOptionStrings*>(opt_compatible)->values.clear();
        }
    };
    clear_compatible_printers(config);

#if 0
    size_t num_extruders = (printer_technology == ptFFF) ?
        std::min(config.option<ConfigOptionFloats>("nozzle_diameter"  )->values.size(),
                 config.option<ConfigOptionFloats>("filament_diameter")->values.size()) :
		// 1 SLA material
        1;
#else
    // BBS: use filament_colour insteadof filament_settings_id, filament_settings_id sometimes is not generated
    size_t num_filaments = config.option<ConfigOptionStrings>("filament_colour")->size();
#endif

    // Snapmaker: flow variant. Newer 3MF files store flow-aware filament options as concatenated
    // per-filament segments. Keep the segment table before splitting the full config back into presets.
    std::vector<int> filament_flow_step_sizes(num_filaments, 1);
    bool has_filament_flow_segments = false;
    if (const auto *stored_step_sizes = config.option<ConfigOptionInts>("filament_flow_step_size");
        stored_step_sizes != nullptr && stored_step_sizes->values.size() == num_filaments) {
        has_filament_flow_segments = true;
        for (size_t i = 0; i < num_filaments; ++i)
            filament_flow_step_sizes[i] = std::max(1, stored_step_sizes->values[i]);
    }

    std::vector<size_t> filament_flow_segment_starts(num_filaments, 0);
    for (size_t i = 1; i < num_filaments; ++i)
        filament_flow_segment_starts[i] = filament_flow_segment_starts[i - 1] + size_t(filament_flow_step_sizes[i - 1]);

    // filament_flow_step_size describes the composed config only.
    config.erase("filament_flow_step_size");

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": , name_or_path %1%, is_external %2%, num_filaments %3%") % name_or_path % is_external % num_filaments;
    // Make a copy of the "compatible_machine_expression_group" and "inherits_group" vectors, which
    // accumulate values over all presets (print, filaments, printers).
    // These values will be distributed into their particular presets when loading.
    std::vector<std::string> compatible_printers_condition_values   = std::move(config.option<ConfigOptionStrings>("compatible_machine_expression_group", true)->values);
    std::vector<std::string> compatible_prints_condition_values     = std::move(config.option<ConfigOptionStrings>("compatible_process_expression_group",   true)->values);
    std::vector<std::string> inherits_values                        = std::move(config.option<ConfigOptionStrings>("inherits_group", true)->values);
    std::vector<std::string> filament_ids                           = std::move(config.option<ConfigOptionStrings>("filament_ids", true)->values);
    std::vector<std::string> print_compatible_printers              = std::move(config.option<ConfigOptionStrings>("print_compatible_printers", true)->values);
    //BBS: add different settings check logic
    bool has_different_settings_to_system                           = config.option("different_settings_to_system")?true:false;
    std::vector<std::string> different_values                       = std::move(config.option<ConfigOptionStrings>("different_settings_to_system", true)->values);
    std::string &compatible_printers_condition  = Preset::compatible_printers_condition(config);
    std::string &compatible_prints_condition    = Preset::compatible_prints_condition(config);
    std::string &inherits                       = Preset::inherits(config);
    compatible_printers_condition_values.resize(num_filaments + 2, std::string());
    compatible_prints_condition_values.resize(num_filaments, std::string());
    inherits_values.resize(num_filaments + 2, std::string());
    different_values.resize(num_filaments + 2, std::string());
    filament_ids.resize(num_filaments, std::string());
    // The "default_filament_profile" will be later extracted into the printer profile.
	switch (printer_technology) {
	case ptFFF:
		config.option<ConfigOptionString>("default_print_profile", true);
        config.option<ConfigOptionStrings>("default_filament_profile", true);
		break;
	case ptSLA:
		config.option<ConfigOptionString>("default_sla_print_profile", true);
		config.option<ConfigOptionString>("default_sla_material_profile", true);
		break;
    default: break;
	}

    // 1) Create a name from the file name.
    // Keep the suffix (.ini, .gcode, .amf, .3mf etc) to differentiate it from the normal profiles.
    std::string name = is_external ? boost::filesystem::path(name_or_path).filename().string() : name_or_path;

    // 2) If the loading succeeded, split and load the config into print / filament / printer settings.
    // First load the print and printer presets.

	auto load_preset =
		[&config, &inherits, &inherits_values,
         &compatible_printers_condition, &compatible_printers_condition_values,
         &compatible_prints_condition, &compatible_prints_condition_values,
         is_external, &name, &name_or_path, file_version, selected, is_custom_defined, &reset_policy, &note_resets]
		(PresetCollection &presets, size_t idx, const std::string &key, const std::set<std::string> &different_keys, std::string filament_id) {
		// Split the "compatible_printers_condition" and "inherits" values one by one from a single vector to the print & printer profiles.
		inherits = inherits_values[idx];
		compatible_printers_condition = compatible_printers_condition_values[idx];
        if (idx > 0 && idx - 1 < compatible_prints_condition_values.size())
            compatible_prints_condition = compatible_prints_condition_values[idx - 1];
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": , name %1%, is_external %2%, inherits %3%")%name %is_external %inherits;
		if (is_external) {
			const Preset *loaded = presets.load_external_preset(name_or_path, name, config.opt_string(key, true), config, different_keys,
			                                                    PresetCollection::LoadAndSelect::Always, file_version, filament_id, &reset_policy).first;
			note_resets(presets.type(), -1, loaded);
		} else
            presets.load_preset(presets.path_from_name(name, inherits.empty()), name, config, selected, file_version, is_custom_defined).save(nullptr);
	};

    switch (Preset::printer_technology(config)) {
    case ptFFF:
    {
        //BBS: add different settings logic
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load print preset from print_settings_id");
        std::vector<std::string> print_different_keys_vector;
        std::string print_different_settings = different_values[0];
        Slic3r::unescape_strings_cstyle(print_different_settings, print_different_keys_vector);
        std::set<std::string> print_different_keys_set(print_different_keys_vector.begin(), print_different_keys_vector.end());
        //if (!has_different_settings_to_system) {
        //    print_different_keys_set.clear();
        //}
        //else
            print_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());
        // Orca: a Bambu Studio project's pattern may imply global fill, which it cannot list.
        if (print_different_keys_set.count("top_surface_pattern") > 0)
            print_different_keys_set.insert("top_surface_global_fill");
        if (print_different_keys_set.count("bottom_surface_pattern") > 0)
            print_different_keys_set.insert("bottom_surface_global_fill");
        // Edge: the purge mode (prime_volume_mode) is a process setting here but a project setting in Bambu Studio and in
        // projects saved by an older EdgeSlicer, so their process list of changed settings never names it. Keep the
        // file's value instead of the system process's.
        if (config.has("prime_volume_mode"))
            print_different_keys_set.insert("prime_volume_mode");
        // Shared tool pass S3 (review (b)): the key's default went from off to on. A project saved before that with the
        // key off held the then default, so its list never names the key; keep the file's value, or the project would
        // open with grouping on. A file without the key gets the default here, which is the system value anyway.
        if (config.has("mixed_layering_shared_pass"))
            print_different_keys_set.insert("mixed_layering_shared_pass");
        // An export fills the list with the printer's system name when the preset has none (Bambu
        // Connect needs the key). That is not a restriction the user set, so do not apply it.
        // Unless the installed process of that name is bound to exactly that printer itself (a user
        // process saved for one printer): then the list is its own binding. Dropping it left the
        // project's process with no binding at all, which reads as "fits every printer", so the
        // process stayed selected after "Keep my printer" switched the project to another printer
        // (owner report 2026-12-08: a U1 process kept on the H3C).
        if (print_compatible_printers.size() == 1) {
            const std::string printer_system = !inherits_values[num_filaments + 1].empty() ?
                inherits_values[num_filaments + 1] : config.opt_string("printer_settings_id");
            const Preset *installed   = this->prints.find_preset(config.opt_string("print_settings_id", true), false, true);
            const auto   *own         = installed != nullptr ? installed->config.option<ConfigOptionStrings>("compatible_printers") : nullptr;
            const bool    own_binding = own != nullptr && own->values == print_compatible_printers;
            if (print_compatible_printers.front() == printer_system && !own_binding)
                print_compatible_printers.clear();
        }
        if (!print_compatible_printers.empty()) {
            ConfigOptionStrings* compatible_printers = config.option<ConfigOptionStrings>("compatible_printers", true);
            compatible_printers->values = print_compatible_printers;
        }

        load_preset(this->prints, 0, "print_settings_id", print_different_keys_set, std::string());

        //clear compatible printers
        clear_compatible_printers(config);

        std::vector<std::string> printer_different_keys_vector;
        std::string printer_different_settings = different_values[num_filaments + 1];
        Slic3r::unescape_strings_cstyle(printer_different_settings, printer_different_keys_vector);
        std::set<std::string> printer_different_keys_set(printer_different_keys_vector.begin(), printer_different_keys_vector.end());
        //if (!has_different_settings_to_system) {
        //    printer_different_keys_set.clear();
        //}
        //else
            printer_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load printer preset from printer_settings_id");
        load_preset(this->printers, num_filaments + 1, "printer_settings_id", printer_different_keys_set, std::string());

        // Ultra: the printer this project was saved for. clear_compatible_printers() above wiped
        // "compatible_printers" out of the project's cummulative config, and the scatter loop below
        // skips that key as well (it is a list of printer names, not a per-filament vector), so a
        // filament preset split out of a project can end up with no printer binding at all. An empty
        // binding reads as "fits every printer" in is_compatible_with_printer(), which left a
        // project's filament slots selected after switching to a machine they were never made for.
        // Where nothing else states the binding, fall back to the project's own printer -- the same
        // rule Orca applies when saving a filament preset with an empty compatible_printers.
        const std::string project_printer_name = this->printers.get_edited_preset().name;
        auto bind_to_project_printer = [&project_printer_name](DynamicPrintConfig &cfg, const std::string &condition) {
            if (project_printer_name.empty() || !condition.empty())
                return;
            ConfigOptionStrings *compatible = cfg.option<ConfigOptionStrings>("compatible_printers", true);
            if (compatible->values.empty())
                compatible->values.push_back(project_printer_name);
        };

        // 3) Now load the filaments. If there are multiple filament presets, split them and load them.
        auto old_filament_profile_names = config.option<ConfigOptionStrings>("filament_settings_id", true);
        old_filament_profile_names->values.resize(num_filaments, std::string());

        if (num_filaments <= 1) {
            // Split the "compatible_printers_condition" and "inherits" values from the cummulative vectors to separate filament presets.
            inherits                      = inherits_values[1];
            compatible_printers_condition = compatible_printers_condition_values[1];
			compatible_prints_condition   = compatible_prints_condition_values.front();
			Preset                *loaded = nullptr;

            //BBS: add different settings logic
            std::vector<std::string> filament_different_keys_vector;
            std::string filament_different_settings = different_values[1];
            Slic3r::unescape_strings_cstyle(filament_different_settings, filament_different_keys_vector);
            std::set<std::string> filament_different_keys_set(filament_different_keys_vector.begin(), filament_different_keys_vector.end());
            //if (!has_different_settings_to_system) {
            //    filament_different_keys_set.clear();
            //}
            //else
                filament_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());

            std::string filament_id = filament_ids[0];
            bind_to_project_printer(config, compatible_printers_condition);
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load single filament preset from filament_settings_id");
            if (is_external) {
                loaded = this->filaments.load_external_preset(name_or_path, name, old_filament_profile_names->values.front(), config, filament_different_keys_set, PresetCollection::LoadAndSelect::Always, file_version, filament_id, &reset_policy).first;
                note_resets(Preset::TYPE_FILAMENT, 0, loaded);
            } else {
                // called from Config Wizard.
				loaded= &this->filaments.load_preset(this->filaments.path_from_name(name, inherits.empty()), name, config, true, file_version, is_custom_defined);
				loaded->save(nullptr);
			}
            this->filament_presets.clear();
			this->filament_presets.emplace_back(loaded->name);
        } else {
            assert(is_external);
            // Split the filament presets, load each of them separately.
            std::vector<DynamicPrintConfig> configs(num_filaments, this->filaments.default_preset().config);
            // loop through options and scatter them into configs.
            for (const t_config_option_key &key : this->filaments.default_preset().config.keys()) {
                const ConfigOption *other_opt = config.option(key);
                if (other_opt == nullptr)
                    continue;
                if (other_opt->is_scalar()) {
                    for (size_t i = 0; i < configs.size(); ++ i)
                        configs[i].option(key, false)->set(other_opt);
                }
                else if (key != "compatible_printers" && key != "compatible_prints") {
                    const bool uses_flow_variant_segment = has_filament_flow_segments &&
                        (is_filament_flow_variant_option(key) || key == "filament_flow_support") &&
                        static_cast<const ConfigOptionVectorBase*>(other_opt)->size() ==
                            filament_flow_segment_starts.back() + size_t(filament_flow_step_sizes.back());
                    for (size_t i = 0; i < configs.size(); ++i) {
                        auto *dst = static_cast<ConfigOptionVectorBase*>(configs[i].option(key, false));
                        if (uses_flow_variant_segment) {
                            const size_t step_size = size_t(filament_flow_step_sizes[i]);
                            dst->resize(step_size);
                            for (size_t variant_idx = 0; variant_idx < step_size; ++variant_idx)
                                dst->set_at(other_opt, variant_idx, filament_flow_segment_starts[i] + variant_idx);
                        } else {
                            dst->set_at(other_opt, 0, i);
                        }
                    }
                }
            }
            // Load the configs into this->filaments and make them active.
            this->filament_presets = std::vector<std::string>(configs.size());
            // To avoid incorrect selection of the first filament preset (means a value of Preset->m_idx_selected)
            // in a case when next added preset take a place of previosly selected preset,
            // we should add presets from last to first
            bool any_modified = false;
            // The values each slot was loaded with: the edited copy's when it was pointed at that, else the loaded
            // preset's own (a later edit of a preset of that name would otherwise change the slot).
            std::vector<std::optional<DynamicPrintConfig>> slot_values(configs.size());
            //BBS: add config related logs
            BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": load multiple filament preset from filament_settings_id");
            for (int i = (int)configs.size()-1; i >= 0; i--) {
                DynamicPrintConfig &cfg = configs[i];
                // Split the "compatible_printers_condition" and "inherits" from the cummulative vectors to separate filament presets.
                cfg.opt_string("compatible_printers_condition", true) = compatible_printers_condition_values[i + 1];
                cfg.opt_string("compatible_prints_condition",   true) = compatible_prints_condition_values[i];
                cfg.opt_string("inherits", true)                      = inherits_values[i + 1];
                bind_to_project_printer(cfg, compatible_printers_condition_values[i + 1]);

                //BBS: add different settings logic
                std::vector<std::string> filament_different_keys_vector;
                std::string filament_different_settings = different_values[i+1];
                Slic3r::unescape_strings_cstyle(filament_different_settings, filament_different_keys_vector);
                std::set<std::string> filament_different_keys_set(filament_different_keys_vector.begin(), filament_different_keys_vector.end());
                //if (!has_different_settings_to_system) {
                //    filament_different_keys_set.clear();
                //}
                //else
                    filament_different_keys_set.insert(ignore_settings_list.begin(), ignore_settings_list.end());

                std::string filament_id = filament_ids[i];

                bool pointed_at_edited = false;
                reset_policy.pointed_at_edited = &pointed_at_edited;
                // Load all filament presets, but only select the first one in the preset dialog.
                auto [loaded, modified] = this->filaments.load_external_preset(name_or_path, name,
                    (i < int(old_filament_profile_names->values.size())) ? old_filament_profile_names->values[i] : "",
                    std::move(cfg),
                    filament_different_keys_set,
                    i == 0 ?
                        PresetCollection::LoadAndSelect::Always :
                    any_modified ?
                        PresetCollection::LoadAndSelect::Never :
                        PresetCollection::LoadAndSelect::OnlyIfModified,
                    file_version,
                    filament_id,
                    &reset_policy);
                reset_policy.pointed_at_edited = nullptr;
                note_resets(Preset::TYPE_FILAMENT, i, loaded);
                any_modified |= modified;
                this->filament_presets[i] = loaded->name;
                if (i > 0)
                    slot_values[i] = pointed_at_edited ? this->filaments.get_edited_preset().config : loaded->config;
            }
            // Slots are loaded last to first, so slot 1 edits a preset after later slots of the same name were pointed
            // at it (h2d_ooze_abc arm_E: slot 1 pre-cools at 220 on a preset that slots 2 and 3 use at 0). Such a
            // slot would show and slice with slot 1's values; give it a preset of the project's own.
            for (size_t i = 1; i < this->filament_presets.size(); ++i) {
                const Preset &edited = this->filaments.get_edited_preset();
                if (!slot_values[i] || !edited.is_dirty || this->filament_presets[i] != edited.name)
                    continue;
                t_config_option_keys diff = edited.config.diff(*slot_values[i]);
                diff.erase(std::remove_if(diff.begin(), diff.end(), [](const std::string &key) { return is_unreported_project_reset_key(key); }), diff.end());
                if (diff.empty())
                    continue;
                ExternalPresetResetPolicy copy_policy;
                copy_policy.force_copy = true;
                const std::string edited_name = edited.name;
                const Preset *copy = this->filaments.load_external_preset(name_or_path, name, edited_name, *slot_values[i], std::set<std::string>(),
                                                                          PresetCollection::LoadAndSelect::Never, file_version, filament_ids[i], &copy_policy).first;
                if (copy != nullptr) {
                    BOOST_LOG_TRIVIAL(info) << "load_config_file_config: filament " << i + 1 << " differs from the edited " << edited_name
                                            << " in " << diff.size() << " key(s), loaded as " << copy->name;
                    this->filament_presets[i] = copy->name;
                }
            }
        }

        // 4) Load the project config values (the per extruder wipe matrix etc).
        // A file without the visual-only multi-colour keys (an older project, a Bambu 3MF) loads their
        // defaults, not what the previous project had: apply_only() keeps a key the file lacks.
        for (const std::string &key : visual_only_option_keys())
            if (!config.has(key))
                this->project_config.erase(key);
        // Per-nozzle process P1: a project saved before per-nozzle processes (or a Bambu 3MF) uses the plate's
        // process on every nozzle, not whatever the previous project chose.
        if (!config.has("nozzle_process_presets"))
            this->project_config.set_key_value("nozzle_process_presets", new ConfigOptionStrings());
        // Per-nozzle process P8: and no tool carries changes of its own.
        if (!config.has("nozzle_process_edits"))
            this->project_config.set_key_value("nozzle_process_edits", new ConfigOptionStrings());
        // Per-nozzle process P2: likewise every filament prints on its own nozzle in an older project.
        if (!config.has("filament_nozzle_assignment"))
            this->project_config.set_key_value("filament_nozzle_assignment", new ConfigOptionInts());
        // Per-nozzle process P7: likewise every extruder has the printer preset's nozzle size.
        if (!config.has(NOZZLE_DIAMETER_OVERRIDE_KEY))
            this->project_config.set_key_value(NOZZLE_DIAMETER_OVERRIDE_KEY, new ConfigOptionFloats{ 0. });
        // Per-nozzle process P9: and no rack slot pins, slot processes or rack sizes of the project.
        if (!config.has("filament_rack_nozzle_slot"))
            this->project_config.set_key_value("filament_rack_nozzle_slot", new ConfigOptionInts{ 0 });
        if (!config.has("filament_side_pin"))
            this->project_config.set_key_value("filament_side_pin", new ConfigOptionInts{ 0 });
        if (!config.has("nozzle_slot_process_presets"))
            this->project_config.set_key_value("nozzle_slot_process_presets", new ConfigOptionStrings());
        if (!config.has("extruder_rack_nozzle_override"))
            this->project_config.set_key_value("extruder_rack_nozzle_override", new ConfigOptionStrings());
        this->project_config.apply_only(config, s_project_options);
        // H2C flush fix PR 2: a Bambu per-nozzle flush list becomes the one matrix the GUI edits (before the resize in
        // update_multi_material_filament_presets() below would read it as one square and scramble it); a damaged one
        // (non-zero diagonal, as that scramble left in saved projects) is recalculated by the GUI from the colours.
        if (is_external) {
            ConfigOptionFloats       *matrix          = this->project_config.option<ConfigOptionFloats>("flush_volumes_matrix");
            const ConfigOptionFloats *nozzle_diameter = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
            if (matrix != nullptr) {
                const FlushMatrixLoad res = normalize_loaded_flush_matrix(matrix->values, nozzle_diameter != nullptr ? nozzle_diameter->size() : 1,
                                                                          num_filaments);
                m_flush_matrix_needs_recalc = res == FlushMatrixLoad::Damaged;
                if (res != FlushMatrixLoad::Clean)
                    BOOST_LOG_TRIVIAL(info) << "Project flush_volumes_matrix "
                                            << (res == FlushMatrixLoad::Damaged ? "damaged (non-zero diagonal), to be recalculated" : "per nozzle, made one matrix");
            }
        }
        m_nozzle_process_printer = this->printers.get_selected_preset_name();
        m_nozzle_override_model  = nozzle_override_model_key(this->printers);
        this->note_filament_routing_layout(); // the project's filament map belongs to its own printer
        EnsureFilamentColorFieldsAligned(this->project_config);
        EnsureFilamentVolumeTypesAligned(this->project_config, this->filament_presets.size());
        // Older projects can carry mixed_filament_definitions that no longer match the
        // physical colour slots (short, missing, or a stale tail from a larger slot count).
        // Clamp now so a later add-filament grow cannot resurrect orphan mixed rows.
        normalize_mixed_filament_definitions(this->project_config,
                                             &this->prints.get_edited_preset().config,
                                             num_filaments);

        break;
    }
    case ptSLA:
    {
        /*std::set<std::string> different_keys_set;
        load_preset(this->sla_prints, 0, "sla_print_settings_id", different_keys_set);
        load_preset(this->sla_materials, 1, "sla_material_settings_id", different_keys_set);
        load_preset(this->printers, 2, "printer_settings_id", different_keys_set);*/
        break;
    }
    default:
        break;
    }

	this->update_compatible(PresetSelectCompatibleType::Never);
    this->update_multi_material_filament_presets();

    //BBS
    //const std::string &physical_printer = config.option<ConfigOptionString>("physical_printer_settings_id", true)->value;
    const std::string physical_printer;
    if (this->printers.get_edited_preset().is_external || physical_printer.empty()) {
        this->physical_printers.unselect_printer();
    } else {
        // Activate the physical printer profile if possible.
        PhysicalPrinter *pp = this->physical_printers.find_printer(physical_printer, true);
        if (pp != nullptr && std::find(pp->preset_names.begin(), pp->preset_names.end(), this->printers.get_edited_preset().name) != pp->preset_names.end())
            this->physical_printers.select_printer(pp->name, this->printers.get_edited_preset().name);
        else
            this->physical_printers.unselect_printer();
    }
    // Filaments were loaded last slot first: list the resets process, filaments in slot order, printer.
    std::stable_sort(m_project_value_resets.begin(), m_project_value_resets.end(), [](const ProjectValueReset &a, const ProjectValueReset &b) {
        auto rank = [](const ProjectValueReset &r) { return r.type == Preset::TYPE_PRINT ? -2 : r.type == Preset::TYPE_PRINTER ? 1000000 : r.filament_slot; };
        return rank(a) < rank(b);
    });
    if (!m_project_value_resets.empty() && !keep_project_values && this_load) {
        this_load->printer         = this->printers.get_selected_preset_name();
        this_load->project_printer = this_load->printer;
        m_last_project_load = std::move(this_load);
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(": finished");
}

bool PresetBundle::can_keep_project_values() const
{
    if (!m_last_project_load)
        return false;
    const std::string &current = this->printers.get_selected_preset_name();
    return current == m_last_project_load->printer || current == m_last_project_load->project_printer;
}

bool PresetBundle::keep_project_values()
{
    if (!this->can_keep_project_values())
        return false;
    std::unique_ptr<LastProjectLoad> last = std::move(m_last_project_load);
    const t_config_option_keys held(last->held_keys.begin(), last->held_keys.end());
    m_keep_project_values = true;
    this->load_config_file_config(last->name_or_path, true, std::move(last->config), last->file_version, false, false, &held);
    m_keep_project_values = false;
    return true;
}

std::vector<std::string> PresetBundle::project_vendor_versions() const
{
    std::set<std::string> out;
    auto add = [&out](const PresetCollection &presets, const Preset *preset) {
        if (preset == nullptr)
            return;
        const VendorProfile *vendor = presets.get_preset_with_vendor_profile(*preset).vendor;
        if (vendor != nullptr && !vendor->id.empty())
            out.insert(vendor->id + "=" + vendor->config_version.to_string());
    };
    add(this->prints, &this->plate_print_preset());
    add(this->printers, &this->printers.get_edited_preset());
    for (const std::string &name : this->filament_presets)
        add(this->filaments, this->filaments.find_preset(name, false));
    return std::vector<std::string>(out.begin(), out.end());
}

//BBS: Load a config bundle file from json
std::pair<PresetsConfigSubstitutions, size_t> PresetBundle::load_vendor_configs_from_json(
    const std::string &path, const std::string &vendor_name, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule, const PresetBundle* base_bundle)
{
    const bool startup_profile = startup_profile_enabled();
    const auto total_start     = std::chrono::steady_clock::now();

    // The bundled vendor presets keep the shipped meaning of Bambu Studio's prime_tower_skip_points:
    // see SystemPresetTowerKeysScope.
    SystemPresetTowerKeysScope tower_keys_scope;

    // Keys the profiles carry but presets deliberately do not hold are counted, not logged per file;
    // the totals are written once when the outermost bulk load (load_presets) or this call ends.
    Preset::ForeignKeyReportScope foreign_key_scope;

    // Enable substitutions for user config bundle, throw an exception when loading a system profile.
    ConfigSubstitutionContext  substitution_context { compatibility_rule };
    PresetsConfigSubstitutions substitutions;

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << boost::format(" enter, path %1%, compatibility_rule %2%")%path.c_str()%compatibility_rule;
    if (flags.has(LoadConfigBundleAttribute::ResetUserProfile) || flags.has(LoadConfigBundleAttribute::LoadSystem))
        // Reset this bundle, delete user profile files if SaveImported.
        this->reset(flags.has(LoadConfigBundleAttribute::SaveImported));

    // 1) load the vroot json and construct the vendor profile
    VendorProfile vendor_profile(vendor_name);
    std::string root_file = path + "/" + vendor_name + ".json";
    std::vector<std::pair<std::string, std::string>> machine_model_subfiles;
    std::vector<std::pair<std::string, std::string>> process_subfiles;
    std::vector<std::pair<std::string, std::string>> filament_subfiles;
    std::vector<std::pair<std::string, std::string>> machine_subfiles;
    auto get_name_and_subpath = [this](json::iterator& it, std::vector<std::pair<std::string, std::string>>& subfile_map) {
        if (it.value().is_array()) {
            for (auto iter1 = it.value().begin(); iter1 != it.value().end(); iter1++) {
                if (iter1.value().is_object()) {
                    std::string name, subpath;
                    for (auto iter2 = iter1.value().begin(); iter2 != iter1.value().end(); iter2++) {
                        if (iter2.value().is_string()) {
                            if (boost::iequals(iter2.key(), BBL_JSON_KEY_NAME)) {
                                name = iter2.value();
                            } else if (boost::iequals(iter2.key(), BBL_JSON_KEY_SUB_PATH)) {
                                subpath = iter2.value();
                            }
                        }
                        else {
                            ++m_errors;
                            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": invalid value type for " << iter2.key();
                        }
                    }
                    if (!name.empty() && !subpath.empty())
                        subfile_map.push_back(std::make_pair(name, subpath));
                } else {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid type for " << iter1.key();
                }
            }
        } else {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": invalid type for " << it.key();
        }
    };
    auto append_json_subfiles = [](const fs::path& vendor_dir,
                                   const fs::path& section_dir,
                                   std::vector<std::pair<std::string, std::string>>& subfile_map,
                                   bool recursive) {
        if (!fs::exists(section_dir))
            return;

        std::vector<fs::path> files;
        if (recursive) {
            for (const auto& entry : fs::recursive_directory_iterator(section_dir)) {
                if (fs::is_regular_file(entry.path()) && Slic3r::is_json_file(entry.path().filename().string()))
                    files.push_back(entry.path());
            }
        } else {
            for (const auto& entry : fs::directory_iterator(section_dir)) {
                if (fs::is_regular_file(entry.path()) && Slic3r::is_json_file(entry.path().filename().string()))
                    files.push_back(entry.path());
            }
        }

        auto priority = [](const fs::path& file) {
            const std::string stem = file.stem().string();
            if (stem == "fdm_filament_common")
                return 0;
            if (boost::algorithm::iends_with(stem, "@base"))
                return 1;
            if (boost::algorithm::iends_with(stem, "_common"))
                return 2;
            return 3;
        };
        std::sort(files.begin(), files.end(), [&](const fs::path& lhs, const fs::path& rhs) {
            const int lhs_priority = priority(lhs);
            const int rhs_priority = priority(rhs);
            if (lhs_priority != rhs_priority)
                return lhs_priority < rhs_priority;
            return lhs.generic_string() < rhs.generic_string();
        });
        for (const fs::path& file : files)
            subfile_map.emplace_back(file.stem().string(), file.lexically_relative(vendor_dir).generic_string());
    };
    try {
        boost::nowide::ifstream ifs(root_file);
        json j;
        ifs >> j;
        //parse the json elements
        for (auto it = j.begin(); it != j.end(); it++) {
            if (boost::iequals(it.key(), BBL_JSON_KEY_VERSION)) {
                //get version
                std::string version_str = it.value();
                auto config_version = Semver::parse(version_str);
                if (! config_version) {
                    throw ConfigurationError((boost::format("vendor %1%'s config version: %2% invalid\nSuggest cleaning the directory %3% firstly")
                        % vendor_name % version_str % path).str());
                } else {
                    vendor_profile.config_version = std::move(*config_version);
                }
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_URL)) {
                //get url
                vendor_profile.config_update_url = it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_DESCRIPTION)) {
                //get description
                BOOST_LOG_TRIVIAL(info) << __FUNCTION__<< ": parse "<<root_file<<", got description:  " << it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_NAME)) {
                //get name
                vendor_profile.name = it.value();
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_MACHINE_MODEL_LIST)) {
                //get machine model list
                get_name_and_subpath(it, machine_model_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_PROCESS_LIST)) {
                //get process list
                get_name_and_subpath(it, process_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_FILAMENT_LIST)) {
                //get filament list
                get_name_and_subpath(it, filament_subfiles);
            }
            else if (boost::iequals(it.key(), BBL_JSON_KEY_MACHINE_LIST)) {
                //get machine list
                get_name_and_subpath(it, machine_subfiles);
            }
        }
    }
    catch(nlohmann::detail::parse_error &err) {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<<root_file<<" got a nlohmann::detail::parse_error, reason = " << err.what();
        throw ConfigurationError((boost::format("Failed loading configuration file %1%: %2%\nSuggest cleaning the directory %3% firstly")
                %root_file %err.what() % path).str());
        //goto __error_process;
    }

    if (vendor_name == ORCA_FILAMENT_LIBRARY && filament_subfiles.empty() && validation_mode) {
        // The profile validator must not paper over an empty manifest: the manifest's filament_list
        // is what defines load order (parents before children), and other Orca-derived loaders
        // (upstream OrcaSlicer) have no disk-scan fallback. Fail validation instead of scanning.
        ++m_errors;
        BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << root_file << "\": " << ORCA_FILAMENT_LIBRARY
                                 << " has an empty filament_list; list every filament profile in the manifest "
                                    "(topologically sorted, parents first).";
    } else if (vendor_name == ORCA_FILAMENT_LIBRARY && filament_subfiles.empty()) {
        const fs::path vendor_dir   = fs::path(path) / vendor_name;
        const fs::path filament_dir = vendor_dir / "filament";

        // OrcaFilamentLibrary keeps its profiles on disk but ships an empty manifest. Load the shared
        // base presets first, then the top-level generic presets, then the vendor-specific subfolders.
        append_json_subfiles(vendor_dir, filament_dir / "base", filament_subfiles, true);
        append_json_subfiles(vendor_dir, filament_dir, filament_subfiles, false);
        if (fs::exists(filament_dir)) {
            std::vector<fs::path> vendor_dirs;
            for (const auto& entry : fs::directory_iterator(filament_dir)) {
                if (fs::is_directory(entry.path()) && entry.path().filename() != "base")
                    vendor_dirs.push_back(entry.path());
            }
            std::sort(vendor_dirs.begin(), vendor_dirs.end());
            for (const fs::path& dir_entry : vendor_dirs)
                append_json_subfiles(vendor_dir, dir_entry, filament_subfiles, true);
        }

        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": discovered " << filament_subfiles.size()
                                << " OrcaFilamentLibrary filament profiles from disk";
    }

    if (startup_profile) {
        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                            " machine_models=" + std::to_string(machine_model_subfiles.size()) +
                            " process=" + std::to_string(process_subfiles.size()) +
                            " filaments=" + std::to_string(filament_subfiles.size()) +
                            " machines=" + std::to_string(machine_subfiles.size()));
    }

    if (flags.has(LoadConfigBundleAttribute::LoadFilamentOnly)) {
        machine_model_subfiles.clear();
        machine_subfiles.clear();
        process_subfiles.clear();
    }

    //2) paste the machine model
    for (auto& machine_model : machine_model_subfiles)
    {
        // One tick per preset file. This is the finest granularity the loader offers and the
        // only thing that keeps a splash animation moving through this phase (no event loop runs
        // here); the callback itself decides how often it actually repaints.
        notify_progress();
        std::string subfile = path + "/" + vendor_name + "/" + machine_model.second;
        VendorProfile::PrinterModel model;
        model.id = machine_model.first;
        try {
            boost::nowide::ifstream ifs(subfile);
            json j;
            ifs >> j;
            //parse the json elements
            for (auto it = j.begin(); it != j.end(); it++) {
                if (boost::iequals(it.key(), BBL_JSON_KEY_VERSION)) {
                    //get version
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_URL)) {
                    //get url
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_NAME)) {
                    //get name
                    model.name = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_MODEL_ID)) {
                    //get model_id
                    model.model_id = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_NOZZLE_DIAMETER)) {
                    //get nozzle diameter
                    std::string nozzle_diameters = it.value();
                    std::vector<std::string> variants;
                    if (Slic3r::unescape_strings_cstyle(nozzle_diameters, variants)) {
                        for (const std::string &variant_name : variants) {
                            if (model.variant(variant_name) == nullptr)
                                model.variants.emplace_back(VendorProfile::PrinterVariant(variant_name));
                        }
                    } else {
                        ++m_errors;
                        BOOST_LOG_TRIVIAL(error)<< __FUNCTION__ << boost::format(": invalid nozzle_diameters %1% for Vendor %1%") % nozzle_diameters % vendor_name;
                    }
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_PRINTER_TECH)) {
                    //get printer tech
                    if (boost::algorithm::starts_with(it.value(), "SL"))
                        model.technology = ptSLA;
                    else
                        model.technology = ptFFF;
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_FAMILY)) {
                    //get family
                    model.family = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BED_MODEL)) {
                    //get bed model
                    model.bed_model = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BED_TEXTURE)) {
                    //get bed texture
                    model.bed_texture = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_DEFAULT_BED_TYPE)) {
                    //get the default bed type
                    if (it.value().is_string())
                        model.default_bed_type = it.value().get<std::string>();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_HOTEND_MODEL)) {
                    model.hotend_model = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BOTTOM_TEXTURE_END_NAME)) {
                    model.bottom_texture_end_name = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_BOTTOM_TEXTURE_RECT)) {
                    model.bottom_texture_rect = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_MIDDLE_TEXTURE_RECT)) {
                    model.middle_texture_rect = it.value();
                }
                else if (boost::iequals(it.key(), BBL_JSON_KEY_DEFAULT_MATERIALS)) {
                    //get machine list
                    std::string default_materials_field = it.value();
                    if (Slic3r::unescape_strings_cstyle(default_materials_field, model.default_materials)) {
                    	Slic3r::sort_remove_duplicates(model.default_materials);
                        if (! model.default_materials.empty() && model.default_materials.front().empty())
                            // An empty material was inserted into the list of default materials. Remove it.
                            model.default_materials.erase(model.default_materials.begin());
                    } else {
                        ++m_errors;
                        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(": invalid default_materials %1% for Vendor %1%") % default_materials_field % vendor_name;
                    }
                }
            }
        }
        catch(nlohmann::detail::parse_error &err) {
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<< subfile <<" got a nlohmann::detail::parse_error, reason = " << err.what();
            throw ConfigurationError((boost::format("Failed loading configuration file %1%: %2%\nSuggest cleaning the directory %3% firstly")
                %subfile %err.what() % path).str());
        }

        if (! model.id.empty() && ! model.variants.empty())
            vendor_profile.models.push_back(std::move(model));
    }

    //insert the vendor profile
    this->vendors.emplace(vendor_name, vendor_profile);
    const VendorProfile* current_vendor_profile = &this->vendors[vendor_name];

    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", loaded vendor profile, name %1%, id %2%, version %3%")%vendor_profile.name%vendor_profile.id%vendor_profile.config_version.to_string();

    if (flags.has(LoadConfigBundleAttribute::LoadVendorOnly))
        return std::make_pair(PresetsConfigSubstitutions{}, 0);

    // 3) paste the process/filament/print configs
    PresetCollection         *presets = nullptr;
    size_t                   presets_loaded = 0;

    // Startup profiling buckets: where the per-preset time actually goes.
    //   json_ns      - reading + nlohmann parse + set_deserialize of every key (ConfigBase::load_from_json)
    //   inherit_ns   - resolving "inherits", copying the parent config and applying the delta
    //   validate_ns  - Preset::normalize + remove_invalid_keys + printer model/variant checks
    //   store_ns     - load_preset into the collection and the config_maps copy kept for children
    long long prof_json_ns = 0, prof_inherit_ns = 0, prof_validate_ns = 0, prof_store_ns = 0;
    const bool prof_on = startup_profile;

    auto parse_subfile = [this, path, vendor_name, presets_loaded, current_vendor_profile, base_bundle,
                          prof_on, &prof_json_ns, &prof_inherit_ns, &prof_validate_ns, &prof_store_ns](
        ConfigSubstitutionContext& substitution_context,
        PresetsConfigSubstitutions& substitutions,
        LoadConfigBundleAttributes& flags,
        std::pair<std::string, std::string>& subfile_iter,
        std::map<std::string, DynamicPrintConfig>& config_maps,
        std::map<std::string, std::string>& filament_id_maps,
        PresetCollection* presets_collection,
        size_t& count, bool is_from_lib = false,
        // Pre-parsed document for this subfile, when the section was parsed ahead in
        // parallel. Null means "parse it here", which is what the non-bundle callers do.
        json* predoc = nullptr) -> std::string {

        std::string subfile = path + "/" + vendor_name + "/" + subfile_iter.second;
        // Load the print, filament or printer preset.
        std::string               preset_name;
        DynamicPrintConfig        config;
        std::string 			  alias_name, inherits, description, instantiation, setting_id, filament_id;
        std::vector<std::string>  renamed_from;
        const DynamicPrintConfig* default_config = nullptr;
        std::string               reason;
        try {
            std::map<std::string, std::string> key_values;
            substitution_context.substitutions.clear();

            //parse the json elements
            DynamicPrintConfig config_src;
            std::string _renamed_from_str;
            const auto prof_t0 = prof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (predoc != nullptr)
                // Parsed already, on a worker thread - only the deserialization is left.
                config_src.load_from_json_document(subfile, *predoc, substitution_context, false, key_values, reason);
            else
                config_src.load_from_json(subfile, substitution_context, false, key_values, reason);
            if (prof_on)
                prof_json_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prof_t0).count();
            if (!reason.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": load config file "<<subfile<<" Failed!";
                return reason;
            }
            preset_name = key_values[BBL_JSON_KEY_NAME];
            description     = key_values[BBL_JSON_KEY_DESCRIPTION];
            if(key_values.find(BBL_JSON_KEY_INSTANTIATION) == key_values.end())
            {
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": Missing instantiation attribute for " << preset_name;
                ++m_errors;
            }
            instantiation   = key_values[BBL_JSON_KEY_INSTANTIATION];
            if(instantiation != "false" && instantiation != "true"){
                BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": Missing instantiation attribute for " << preset_name;
                ++m_errors;
            }
            auto setting_it = key_values.find(BBL_JSON_KEY_SETTING_ID);
            if (setting_it != key_values.end())
                setting_id = setting_it->second;
            auto filament_it = key_values.find(BBL_JSON_KEY_FILAMENT_ID);
            if (filament_it != key_values.end())
                filament_id = filament_it->second;
            //check whether it inherits other preset or not
            auto it1 = key_values.find(BBL_JSON_KEY_INHERITS);
            if (it1 != key_values.end()) {
                inherits = it1->second;
                auto it2 = config_maps.find(inherits);
                default_config = nullptr;
                if (it2 != config_maps.end())
                    default_config = &(it2->second);
                if(default_config == nullptr && base_bundle != nullptr) {
                    auto base_it2 = base_bundle->m_config_maps.find(inherits);
                    if (base_it2 != base_bundle->m_config_maps.end())
                        default_config = &(base_it2->second);
                }
                if (default_config != nullptr) {
                    if (filament_id.empty() && (presets_collection->type() == Preset::TYPE_FILAMENT)) {
                        auto filament_id_map_iter = filament_id_maps.find(inherits);
                        if (filament_id_map_iter != filament_id_maps.end()) {
                            filament_id = filament_id_map_iter->second;
                        }
                        if (filament_id.empty() && base_bundle != nullptr) {
                            auto filament_id_map_iter = base_bundle->m_filament_id_maps.find(inherits);
                            if (filament_id_map_iter != base_bundle->m_filament_id_maps.end()) {
                                filament_id = filament_id_map_iter->second;
                            }
                        }
                    }
                }
                else {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": can not find inherits " << inherits << " for " << preset_name;
                    // throw ConfigurationError(format("can not find inherits %1% for %2%", inherits, preset_name));
                    reason = "Can not find inherits: " + inherits;
                    return reason;
                }
            }
            else {
                if (presets_collection->type() == Preset::TYPE_PRINTER)
                    default_config = &presets_collection->default_preset_for(config_src).config;
                else
                    default_config = &presets_collection->default_preset().config;
            }
            if (filament_id.empty() &&
                presets_collection->type() == Preset::TYPE_FILAMENT &&
                flags.has(LoadConfigBundleAttribute::LoadSystem) &&
                !setting_id.empty())
            {
                // Some system bundles only provide setting_id for filaments. Treat it as a stable fallback
                // instead of aborting the entire vendor import and losing all dependent presets.
                // Only after the inheritance above: setting_id names one preset for one printer, filament_id the
                // material, which is what a Bambu AMS reports and expects ("Bambu PLA Basic @BBL X1C" is GFSA00,
                // its material GFA00 comes from "Bambu PLA Basic @base").
                filament_id = setting_id;
            }
            const auto prof_t1 = prof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            config = *default_config;
            config.apply(config_src);
            if (prof_on)
                prof_inherit_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prof_t1).count();
            if (instantiation == "false" && "Template" != vendor_name) {
                config_maps.emplace(preset_name, std::move(config));
                if ((presets_collection->type() == Preset::TYPE_FILAMENT) && (!filament_id.empty()))
                    filament_id_maps.emplace(preset_name, filament_id);
                return reason;
            }
            if (config.has("alias"))
                alias_name = (dynamic_cast<const ConfigOptionString *>(config.option("alias")))->value;

            if (key_values.find(ORCA_JSON_KEY_RENAMED_FROM) != key_values.end()) {
                if (!unescape_strings_cstyle(key_values[ORCA_JSON_KEY_RENAMED_FROM], renamed_from)) {
                    BOOST_LOG_TRIVIAL(error) << "Error in a Config \"" << path << "\": The preset \"" << preset_name
                                             << "\" contains invalid \"renamed_from\" key, which is being ignored.";
                }
            }
            const auto prof_t2 = prof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            Preset::normalize(config);
            if (prof_on)
                prof_validate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prof_t2).count();
        }
        catch(nlohmann::detail::parse_error &err) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": parse "<< subfile <<" got a nlohmann::detail::parse_error, reason = " << err.what();
            reason = std::string("json parse error") + err.what();
            return reason;
        }

        // Report configuration fields, which are misplaced into a wrong group.
        const auto prof_t3 = prof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::string incorrect_keys = Preset::remove_invalid_keys(config, *default_config);
        if (prof_on)
            prof_validate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prof_t3).count();
        if (!incorrect_keys.empty()) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << ": The config " << subfile << " contains incorrect keys: " << incorrect_keys
                                     << ", which were removed";
        }

        if (presets_collection->type() == Preset::TYPE_PRINTER) {
            // Filter out printer presets, which are not mentioned in the vendor profile.
            // These presets are considered not installed.
            auto printer_model   = config.opt_string("printer_model");
            if (printer_model.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines no printer model, it will be ignored.";
                reason = std::string("can not find printer_model");
                return reason;
            }
            auto printer_variant = config.opt_string("printer_variant");
            if (printer_variant.empty()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines no printer variant, it will be ignored.";
                reason = std::string("can not find printer_variant");
                return reason;
            }
            auto it_model = std::find_if(current_vendor_profile->models.cbegin(), current_vendor_profile->models.cend(),
                [&](const VendorProfile::PrinterModel &m) { return m.id == printer_model; }
            );
            if (it_model == current_vendor_profile->models.end()) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines invalid printer model \"" << printer_model << "\", it will be ignored.";
                reason = std::string("can not find printer model in vendor profile");
                return reason;
            }
            auto it_variant = it_model->variant(printer_variant);
            if (it_variant == nullptr) {
                ++m_errors;
                BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                    preset_name << "\" defines invalid printer variant \"" << printer_variant << "\", it will be ignored.";
                reason = std::string("can not find printer_variant in vendor profile");
                return reason;
            }
            // An instantiation printer profile's nozzle_diameter must match the numeric (diameter)
            // prefix of its printer_variant: "0.4" -> {0.4}, "0.8HF" -> {0.8} (a trailing
            // non-numeric suffix such as "HF"/"HS" distinguishes a hardware sub-variant and is
            // ignored here), and for multi-nozzle printers "0.4+0.6" -> {0.4, 0.6}.
            // A variant may legitimately repeat across presets of the same model (speed modes,
            // IDEX copy/mirror, control boards), so only the diameter is validated.
            // Validation-only so the app keeps loading existing profiles unchanged.
            // Ported from OrcaSlicer 10a1b17381 (#14084).
            if (validation_mode && instantiation == "true") {
                const auto *nd = config.option<ConfigOptionFloats>("nozzle_diameter");
                std::set<double> nozzles, variant_nozzles;
                if (nd != nullptr)
                    nozzles.insert(nd->values.begin(), nd->values.end());
                std::vector<std::string> variant_tokens;
                boost::algorithm::split(variant_tokens, printer_variant, boost::algorithm::is_any_of("+"));
                bool variant_ok = true; // printer_variant is already guaranteed non-empty above
                for (const std::string &tok : variant_tokens) {
                    size_t consumed = 0;
                    double d = string_to_double_decimal_point(tok, &consumed);
                    // Require a leading numeric diameter; a trailing suffix (e.g. "HF") is allowed.
                    if (consumed == 0) { variant_ok = false; break; }
                    variant_nozzles.insert(d);
                }
                if (!variant_ok || variant_nozzles != nozzles) {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                        preset_name << "\" has printer_variant \"" << printer_variant <<
                        "\" that does not match its nozzle_diameter \"" << (nd ? nd->serialize() : std::string()) << "\". "
                        "printer_variant must begin with the nozzle diameter, optionally followed by a non-numeric suffix "
                        "(e.g. \"0.4\", \"0.8HF\"); for multi-nozzle printers, join the per-nozzle diameters with \"+\" in "
                        "nozzle order (e.g. \"0.4+0.6\").";
                }
            }
        }
        const Preset *preset_existing = presets_collection->find_preset(preset_name, false);
        if (preset_existing != nullptr) {
            ++m_errors;
            BOOST_LOG_TRIVIAL(error) << "Error in a Vendor Config Bundle \"" << path << "\": The printer preset \"" <<
                preset_name << "\" has already been loaded from another Config Bundle.";
            reason = std::string("duplicated defines");
            return reason;
        }

        auto file_path = (boost::filesystem::path(data_dir())  /PRESET_SYSTEM_DIR/ vendor_name / subfile_iter.second).make_preferred();
        if(validation_mode)
            file_path = (boost::filesystem::path(data_dir()) / vendor_name / subfile_iter.second).make_preferred();

        // Load the preset into the list of presets, save it to disk.
        Preset &loaded = presets_collection->load_preset(file_path.string(), preset_name, std::move(config), false);
        if (flags.has(LoadConfigBundleAttribute::LoadSystem)) {
            loaded.is_system = true;
            loaded.vendor = current_vendor_profile;
            loaded.version = current_vendor_profile->config_version;
            loaded.description = description;
            loaded.setting_id = setting_id;
            loaded.filament_id = filament_id;
            loaded.m_from_orca_filament_lib = is_from_lib;
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " " << __LINE__ << loaded.name << " load filament_id: " << filament_id;
            if (presets_collection->type() == Preset::TYPE_FILAMENT) {
                if (filament_id.empty() && "Template" != vendor_name) {
                    ++m_errors;
                    BOOST_LOG_TRIVIAL(error) << __FUNCTION__<< ": can not find filament_id for " << preset_name;
                    //throw ConfigurationError(format("can not find inherits %1% for %2%", inherits, preset_name));
                    reason = "Can not find filament_id for " + preset_name;
                    return reason;
                }
                else {
                    filament_id_maps.emplace(preset_name, filament_id);
                }
            }
        }

        // Derive the profile logical name aka alias from the preset name if the alias was not stated explicitely.
        if (alias_name.empty()) {
            size_t end_pos = preset_name.find_first_of("@");
            if (end_pos != std::string::npos) {
                alias_name = preset_name.substr(0, end_pos);
                if (renamed_from.empty())
                    // Add the preset name with the '@' character removed into the "renamed_from" list.
                    renamed_from.emplace_back(alias_name + preset_name.substr(end_pos + 1));
                boost::trim_right(alias_name);
            }
        }
        if (alias_name.empty())
            loaded.alias = preset_name;
        else {
            loaded.alias = std::move(alias_name);
            filaments.set_printer_hold_alias(loaded.alias, loaded);
        }
        loaded.renamed_from = std::move(renamed_from);
        if (! substitution_context.empty())
            substitutions.push_back({
                preset_name, presets_collection->type(), PresetConfigSubstitutions::Source::ConfigBundle,
                std::string(), std::move(substitution_context.substitutions) });
        const auto prof_t4 = prof_on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        config_maps.emplace(preset_name, loaded.config);
        if (prof_on)
            prof_store_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prof_t4).count();
        ++count;
        //BBS: add config related logs
        BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", got preset %1%, from %2%")%loaded.name %subfile;
        return reason;
    };

    std::map<std::string, DynamicPrintConfig> configs;
    std::map<std::string, std::string> filament_id_maps;

    // Reading and json-parsing the preset files is ~98% of a vendor's load cost (the
    // per-vendor "breakdown json_ms=" mark shows it), and unlike the rest of the loop it
    // depends on nothing but the file on disk. So each section is parsed up front, all
    // files at once, into a vector indexed by the section's own order; the loop that
    // follows then walks that vector in exactly the original order and does the
    // inheritance / validation / store work sequentially, as before.
    //
    // This is what lets a single big vendor go wide: BBL is 2474 filament files and was
    // the critical path of the whole preset load even with the vendors parallelised
    // against each other.
    //
    // Memory: only the parsed documents are held, never the raw file text - the ifstream
    // is closed inside parse_json_document - and each document is released as soon as
    // its preset has been built. A section's worth of parsed BBL filaments is a few tens
    // of MB, transient.
    const bool force_sequential_parse = PresetBundle::sequential_load();
    const bool preset_cache_enabled   = PresetBundle::parse_cache_enabled();

    // ---- per-vendor CBOR cache -------------------------------------------------
    //
    // The JSON tree on disk stays the single source of truth; this is only a parse
    // accelerator. The cache holds the post-include-resolution documents for one
    // vendor's three sections, in file order, next to the relative path each came from,
    // so the sequential inheritance/validate/store loop runs over cached documents
    // exactly as it runs over freshly parsed ones.
    //
    // Validity key: a hash over (relative path, size, last-write time) of every json file
    // under the vendor directory, plus the app version and a cache format version. The
    // timestamp is read through std::filesystem, whose file_time_type is 100 ns on
    // Windows - boost::filesystem's last_write_time is whole seconds and would miss a
    // same-size preset rewritten inside one second, which is what a profile update looks
    // like. Any file added, removed or changed moves the key and the cache is rebuilt; a
    // version bump invalidates every cache wholesale. Stat only, so the check costs a few
    // milliseconds and does not re-read the tree. Writes are atomic (temp file + rename),
    // any read or decode failure deletes the cache and falls back to parsing, so a
    // corrupt or truncated cache can never wedge startup.
    static const int  PRESET_CACHE_FORMAT_VERSION = 1;
    const std::string vendor_dir_path             = path + "/" + vendor_name;
    const boost::filesystem::path cache_file =
        boost::filesystem::path(data_dir()) / "cache" / "presets" / (vendor_name + ".cbor");

    // 64-bit FNV-1a over a byte range. A change detector, not a security primitive.
    auto fnv1a = [](const unsigned char *data, size_t len, std::uint64_t h = 1469598103934665603ull) {
        for (size_t i = 0; i < len; ++i) { h ^= data[i]; h *= 1099511628211ull; }
        return h;
    };

    auto compute_cache_key = [&]() -> std::string {
        // Key over (relative path, size, last-write time) - stat only, no file contents.
        //
        // The timestamp comes from std::filesystem, NOT boost::filesystem. That matters:
        // boost's last_write_time returns a time_t, i.e. whole seconds, and a preset
        // rewritten in place to the same length inside one second is then completely
        // invisible to the key - which is exactly the shape of edit a profile update
        // makes. std::filesystem::file_time_type on Windows is a FILETIME, 100 ns
        // resolution, so two writes a millisecond apart already differ.
        //
        // An earlier revision hashed every file's contents to dodge that. It was correct
        // but it read the whole preset tree on every launch, which cost more than it
        // saved on a cache hit. Stat data is a few ms for the same tree.
        namespace sfs = std::filesystem;
        std::vector<sfs::path> files;
        std::error_code        ec;
        if (!sfs::exists(vendor_dir_path, ec))
            return std::string();
        for (sfs::recursive_directory_iterator it(vendor_dir_path, ec), end; it != end && !ec; it.increment(ec)) {
            if (ec) break;
            const sfs::path &p = it->path();
            std::error_code  fec;
            if (!sfs::is_regular_file(p, fec) || fec) continue;
            if (!Slic3r::is_json_file(p.string())) continue;
            files.push_back(p);
        }
        if (files.empty())
            return std::string();
        std::sort(files.begin(), files.end());

        std::vector<std::string> entries(files.size());
        std::atomic<bool>        failed{false};
        tbb::parallel_for(tbb::blocked_range<size_t>(0, files.size()),
                          [&](const tbb::blocked_range<size_t> &range) {
                              for (size_t i = range.begin(); i != range.end(); ++i) {
                                  std::error_code fec;
                                  const auto sz = sfs::file_size(files[i], fec);
                                  if (fec) { failed = true; return; }
                                  const auto mt = sfs::last_write_time(files[i], fec);
                                  if (fec) { failed = true; return; }
                                  std::ostringstream es;
                                  es << files[i].lexically_relative(vendor_dir_path).generic_string() << '|'
                                     << static_cast<unsigned long long>(sz) << '|'
                                     << static_cast<long long>(mt.time_since_epoch().count());
                                  entries[i] = es.str();
                              }
                          });
        if (failed)
            return std::string(); // could not stat something: do not trust a cache for this vendor
        std::string blob = std::string(Snapmaker_VERSION) + "|v" + std::to_string(PRESET_CACHE_FORMAT_VERSION) + "|";
        for (const std::string &e : entries) { blob += e; blob += ';'; }
        const std::uint64_t h = fnv1a(reinterpret_cast<const unsigned char *>(blob.data()), blob.size());
        std::ostringstream os; os << std::hex << h << '-' << entries.size();
        return os.str();
    };

    const auto        key_start = std::chrono::steady_clock::now();
    const std::string cache_key = preset_cache_enabled ? compute_cache_key() : std::string();
    const auto        key_ms    = std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now() - key_start).count();
    long long cbor_decode_ms = 0;
    json              cache_root;                   // the loaded cache, when valid
    bool              cache_hit = false;            // read a usable cache for this vendor
    json              cache_out = json::object();   // sections collected for writing back

    if (preset_cache_enabled && !cache_key.empty()) {
        try {
            boost::system::error_code ec;
            if (boost::filesystem::exists(cache_file, ec) && !ec) {
                boost::nowide::ifstream   ifs(cache_file.string(), std::ios::binary);
                std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
                ifs.close();
                if (!bytes.empty()) {
                    const auto decode_start = std::chrono::steady_clock::now();
                    cache_root = json::from_cbor(bytes);
                    cbor_decode_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::steady_clock::now() - decode_start).count();
                    if (cache_root.is_object() && cache_root.value("key", std::string()) == cache_key)
                        cache_hit = true;
                }
            }
        } catch (const std::exception &err) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": preset cache for " << vendor_name
                                       << " could not be read (" << err.what() << "), rebuilding";
            cache_hit = false;
        }
        if (!cache_hit) {
            boost::system::error_code ec;
            boost::filesystem::remove(cache_file, ec); // stale or unreadable: drop it
            cache_root = json();
        }
    }

    std::vector<json>        section_docs;
    std::vector<std::string> section_parse_errors;

    // Pre-parse (or restore from cache) one section's documents, in file order.
    auto preparse_section = [&](const std::string &section_name,
                                const std::vector<std::pair<std::string, std::string>> &subfiles) {
        section_docs.clear();
        section_parse_errors.clear();
        if (subfiles.empty() || force_sequential_parse)
            return;

        // Cache hit: the stored section must line up with the file list we just built,
        // in length and in the relative path of every entry. Anything else and we parse
        // instead - the key should already have caught it; this is belt and braces.
        if (cache_hit) {
            auto sec = cache_root.find(section_name);
            if (sec != cache_root.end() && sec->is_array() && sec->size() == subfiles.size()) {
                bool aligned = true;
                for (size_t i = 0; i < subfiles.size() && aligned; ++i) {
                    const auto &entry = (*sec)[i];
                    aligned = entry.is_object() && entry.value("path", std::string()) == subfiles[i].second;
                }
                if (aligned) {
                    section_docs.resize(subfiles.size());
                    section_parse_errors.resize(subfiles.size());
                    for (size_t i = 0; i < subfiles.size(); ++i)
                        section_docs[i] = (*sec)[i].at("doc");
                    if (startup_profile)
                        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                                            " section=" + section_name + " cache=hit docs=" + std::to_string(subfiles.size()));
                    return;
                }
            }
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": preset cache for " << vendor_name << "/" << section_name
                                       << " did not line up with the file list, parsing instead";
        }

        section_docs.resize(subfiles.size());
        section_parse_errors.resize(subfiles.size());
        tbb::parallel_for(tbb::blocked_range<size_t>(0, subfiles.size()),
                          [&](const tbb::blocked_range<size_t> &range) {
                              // One C locale per worker chunk so parse_json_document's
                              // inner setter skips setlocale (MSVC _Lockit(_LOCK_LOCALE)).
                              CNumericLocalesSetter locales_setter;
                              for (size_t i = range.begin(); i != range.end(); ++i) {
                                  const std::string file = vendor_dir_path + "/" + subfiles[i].second;
                                  std::string       err;
                                  if (ConfigBase::parse_json_document(file, section_docs[i], err) != 0)
                                      section_parse_errors[i] = err;
                              }
                          });

        // Collect this section for the cache, but only if every file parsed: a section
        // holding a broken file is never cached, so its error is re-reported every run.
        if (preset_cache_enabled && !cache_key.empty()) {
            bool all_ok = true;
            for (const std::string &e : section_parse_errors)
                if (!e.empty()) { all_ok = false; break; }
            if (all_ok) {
                json arr = json::array();
                for (size_t i = 0; i < subfiles.size(); ++i)
                    arr.push_back(json{{"path", subfiles[i].second}, {"doc", section_docs[i]}});
                cache_out[section_name] = std::move(arr);
            } else {
                cache_out[section_name] = nullptr; // marks the cache as incomplete
            }
        }
    };
    // Hand the sequential loop the pre-parsed doc for index i, or null when the section
    // was not pre-parsed (escape hatch) or that file failed to parse - in which case the
    // loop re-parses it and reports the error exactly as it always did.
    auto doc_for = [&](size_t i) -> json * {
        if (i >= section_docs.size() || !section_parse_errors[i].empty())
            return nullptr;
        return &section_docs[i];
    };
    // Release one parsed document once its preset has been built, so a section's peak
    // memory is the parsed section, not the parsed section plus everything already
    // consumed from it.
    auto release_doc = [&](size_t i) {
        if (i < section_docs.size())
            section_docs[i] = json();
    };

    // One C locale on this thread for sequential deserialize (and any sequential
    // fallback parse). Inner per-file setters in load_from_json_document skip.
    CNumericLocalesSetter vendor_locales_setter;

    //3.1) paste the process
    presets = &this->prints;
    configs.clear();
    filament_id_maps.clear();
    auto process_start = std::chrono::steady_clock::now();
    preparse_section("process", process_subfiles);
    for (size_t idx = 0; idx < process_subfiles.size(); ++idx)
    {
        notify_progress();
        auto& subfile = process_subfiles[idx];
        std::string reason = parse_subfile(substitution_context, substitutions, flags, subfile, configs, filament_id_maps, presets, presets_loaded, false, doc_for(idx));
        release_doc(idx);
        if (!reason.empty()) {
            ++m_errors;
            //parse error
            std::string subfile_path = path + "/" + vendor_name + "/" + subfile.second;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", got error when parse process setting from %1%") % subfile_path;
            throw ConfigurationError((boost::format("Failed loading configuration file %1%\nSuggest cleaning the directory %2% firstly") % subfile_path % path).str());
        }
    }
    if (startup_profile) {
        const auto process_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - process_start).count();
        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                            " section=process section_ms=" + std::to_string(process_ms));
    }

    //3.2) paste the filaments
    presets = &this->filaments;
    configs.clear();
    filament_id_maps.clear();
    const auto is_orca_lib = vendor_name == ORCA_FILAMENT_LIBRARY;
    auto filament_start = std::chrono::steady_clock::now();
    preparse_section("filament", filament_subfiles);
    for (size_t idx = 0; idx < filament_subfiles.size(); ++idx)
    {
        notify_progress();
        auto& subfile = filament_subfiles[idx];
        std::string reason = parse_subfile(substitution_context, substitutions, flags, subfile, configs, filament_id_maps, presets,
                                           presets_loaded, is_orca_lib, doc_for(idx));
        release_doc(idx);
        if (!reason.empty()) {
            ++m_errors;
            //parse error
            std::string subfile_path = path + "/" + vendor_name + "/" + subfile.second;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", got error when parse filament setting from %1%") % subfile_path;
            throw ConfigurationError((boost::format("Failed loading configuration file %1%\nSuggest cleaning the directory %2% firstly") % subfile_path % path).str());
        }
    }
    if (startup_profile) {
        const auto filament_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - filament_start).count();
        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                            " section=filament section_ms=" + std::to_string(filament_ms));
    }
    if (is_orca_lib) {
        m_config_maps      = configs;
        m_filament_id_maps = filament_id_maps;
    }

    //3.3) paste the printers
    presets = &this->printers;
    configs.clear();
    filament_id_maps.clear();
    auto machine_start = std::chrono::steady_clock::now();
    preparse_section("machine", machine_subfiles);
    for (size_t idx = 0; idx < machine_subfiles.size(); ++idx)
    {
        notify_progress();
        auto& subfile = machine_subfiles[idx];
        std::string reason = parse_subfile(substitution_context, substitutions, flags, subfile, configs, filament_id_maps, presets, presets_loaded, false, doc_for(idx));
        release_doc(idx);
        if (!reason.empty()) {
            ++m_errors;
            //parse error
            std::string subfile_path = path + "/" + vendor_name + "/" + subfile.second;
            BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << boost::format(", got error when parse printer setting from %1%") % subfile_path;
            throw ConfigurationError((boost::format("Failed loading configuration file %1%\nSuggest cleaning the directory %2% firstly") % subfile_path % path).str());
        }
    }
    if (startup_profile) {
        const auto machine_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - machine_start).count();
        const auto total_ms   = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - total_start).count();
        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                            " section=machine section_ms=" + std::to_string(machine_ms) +
                            " presets_loaded=" + std::to_string(presets_loaded) +
                            " total_ms=" + std::to_string(total_ms));
        startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                            " cache_key_ms=" + std::to_string(key_ms) +
                            " cbor_decode_ms=" + std::to_string(cbor_decode_ms) +
                            " cache_hit=" + (cache_hit ? "1" : "0") +
                            " breakdown json_ms=" + std::to_string(prof_json_ns / 1000000) +
                            " inherit_ms=" + std::to_string(prof_inherit_ns / 1000000) +
                            " validate_ms=" + std::to_string(prof_validate_ns / 1000000) +
                            " store_ms=" + std::to_string(prof_store_ns / 1000000));
    }

    // Write the parse cache back, if this run actually parsed and every section came out
    // whole. Written atomically - temp file then rename - so a crash or a concurrent
    // instance can never leave a half-written cache behind for the next start to read.
    // A failure here is logged and otherwise ignored: the cache is an accelerator, and
    // startup must not depend on being able to write it.
    if (preset_cache_enabled && !cache_key.empty() && !cache_hit && !force_sequential_parse) {
        bool complete = !cache_out.empty();
        for (auto it = cache_out.begin(); complete && it != cache_out.end(); ++it)
            if (it->is_null())
                complete = false;
        if (complete) {
            try {
                namespace bfs = boost::filesystem;
                bfs::create_directories(cache_file.parent_path());
                json root      = json::object();
                root["key"]     = cache_key;
                root["vendor"]  = vendor_name;
                root["version"] = PRESET_CACHE_FORMAT_VERSION;
                for (auto it = cache_out.begin(); it != cache_out.end(); ++it)
                    root[it.key()] = std::move(it.value());

                const std::vector<std::uint8_t> bytes = json::to_cbor(root);
                const std::string payload(reinterpret_cast<const char *>(bytes.data()), bytes.size());
                std::string err;
                if (!write_file_atomically(cache_file.string(), payload, &err, true))
                    throw std::runtime_error(err.empty() ? "write failed" : err);
                if (startup_profile)
                    startup_profile_log("PresetBundle::load_vendor_configs_from_json vendor=" + vendor_name +
                                        " cache=written bytes=" + std::to_string(bytes.size()));
            } catch (const std::exception &err) {
                BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": could not write the preset cache for "
                                           << vendor_name << ": " << err.what();
                // Atomic write leaves a previous cache in place; do not delete it on failure.
            }
        }
    }

    //BBS: add config related logs
    BOOST_LOG_TRIVIAL(debug) << __FUNCTION__ << boost::format(", finished, presets_loaded %1%")%presets_loaded;
    return std::make_pair(std::move(substitutions), presets_loaded);
}

void PresetBundle::update_multi_material_filament_presets(size_t to_delete_filament_id, size_t old_num_filaments_arg)
{
    if (printers.get_edited_preset().printer_technology() != ptFFF)
        return;

    // BBS
#if 0
    // Verify and select the filament presets.
    auto   *nozzle_diameter = static_cast<const ConfigOptionFloats*>(printers.get_edited_preset().config.option("nozzle_diameter"));
    size_t  num_extruders   = nozzle_diameter->values.size();
    // Verify validity of the current filament presets.
    for (size_t i = 0; i < std::min(this->filament_presets.size(), num_extruders); ++ i)
        this->filament_presets[i] = this->filaments.find_preset(this->filament_presets[i], true)->name;
    // Append the rest of filament presets.
    this->filament_presets.resize(num_extruders, this->filament_presets.empty() ? this->filaments.first_visible().name : this->filament_presets.back());
#else
    size_t num_filaments = this->filament_presets.size();
#endif
    const bool deleting_filament = (to_delete_filament_id != size_t(-1));
    const size_t old_num_filaments = (old_num_filaments_arg != size_t(-1))
        ? old_num_filaments_arg
        : (deleting_filament ? (num_filaments + 1) : num_filaments);
    const std::vector<MixedFilament> old_mixed = this->mixed_filaments.mixed_filaments();
    m_last_filament_id_remap.clear();

    // Now verify if flush_volumes_matrix has proper size (it is used to deduce number of extruders in wipe tower generator):
    std::vector<double> old_matrix = this->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values;
    // H2C flush fix PR 2: a per-nozzle list that reached here some other way is made one matrix first, never read as
    // one floor(sqrt) square (which put its values on the wrong pairs). Loads normalize before this already.
    {
        const ConfigOptionFloats *nozzle_diameter = this->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
        if (flush_matrix_layout(old_matrix.size(), nozzle_diameter != nullptr ? nozzle_diameter->size() : 1).per_nozzle()) {
            normalize_loaded_flush_matrix(old_matrix, nozzle_diameter->size(), old_num_filaments);
            this->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = old_matrix;
        }
    }
    size_t old_number_of_filaments = size_t(sqrt(old_matrix.size())+EPSILON);
    if (num_filaments != old_number_of_filaments) {
        // First verify if purging volumes presets for each extruder matches number of extruders
        std::vector<double>& filaments = this->project_config.option<ConfigOptionFloats>("flush_volumes_vector")->values;
        // A deleted filament takes its own pair of volumes and its own row and column of the matrix
        // along, not the last ones.
        const size_t deleted = (deleting_filament && old_number_of_filaments == num_filaments + 1 && to_delete_filament_id < old_number_of_filaments) ?
            to_delete_filament_id : size_t(-1);
        if (deleted != size_t(-1) && filaments.size() == 2 * old_number_of_filaments)
            filaments.erase(filaments.begin() + 2 * deleted, filaments.begin() + 2 * deleted + 2);
        while (filaments.size() < 2* num_filaments) {
            filaments.push_back(filaments.size()>1 ? filaments[0] : 140.);  // copy the values from the first extruder
            filaments.push_back(filaments.size()>1 ? filaments[1] : 140.);
        }
        while (filaments.size() > 2* num_filaments) {
            filaments.pop_back();
            filaments.pop_back();
        }

        std::vector<double> new_matrix;
        for (unsigned int i=0;i< num_filaments;++i)
            for (unsigned int j=0;j< num_filaments;++j) {
                const size_t old_i = i >= deleted ? i + 1 : i;
                const size_t old_j = j >= deleted ? j + 1 : j;
                // append the value for this pair from the old matrix (if it's there):
                if (old_i < old_number_of_filaments && old_j < old_number_of_filaments)
                    new_matrix.push_back(old_matrix[old_i * old_number_of_filaments + old_j]);
                else
                    new_matrix.push_back( i == j ? 0. : filaments[2 * i] + filaments[2 * j + 1]); // so it matches new extruder volumes
            }
		this->project_config.option<ConfigOptionFloats>("flush_volumes_matrix")->values = new_matrix;
    }

    std::string post_delete_mixed_defs;
    if (deleting_filament) {
        this->mixed_filaments.remove_physical_filament(unsigned(to_delete_filament_id + 1));
        post_delete_mixed_defs = this->mixed_filaments.serialize_custom_entries();
    }

    // Keep project colours aligned to physical filaments, then regenerate mixed
    // (virtual) entries from the physical set only.
    {
        ConfigOptionStrings *color_opt = this->project_config.option<ConfigOptionStrings>("filament_colour");
        if (color_opt) {
            DynamicPrintConfig &print_cfg = this->prints.get_edited_preset().config;
            auto get_mixed_bool = [this, &print_cfg](const std::string &key, bool fallback) {
                if (const ConfigOptionBool *opt = this->project_config.option<ConfigOptionBool>(key))
                    return opt->value;
                if (const ConfigOptionInt *opt = this->project_config.option<ConfigOptionInt>(key))
                    return opt->value != 0;
                if (const ConfigOptionBool *opt = print_cfg.option<ConfigOptionBool>(key))
                    return opt->value;
                if (const ConfigOptionInt *opt = print_cfg.option<ConfigOptionInt>(key))
                    return opt->value != 0;
                return fallback;
            };
            auto get_mixed_mode = [this, &print_cfg](bool fallback) {
                if (const ConfigOptionBool *opt = this->project_config.option<ConfigOptionBool>("mixed_filament_gradient_mode"))
                    return opt->value;
                if (const ConfigOptionInt *opt = this->project_config.option<ConfigOptionInt>("mixed_filament_gradient_mode"))
                    return opt->value != 0;
                if (const ConfigOptionBool *opt = print_cfg.option<ConfigOptionBool>("mixed_filament_gradient_mode"))
                    return opt->value;
                if (const ConfigOptionInt *opt = print_cfg.option<ConfigOptionInt>("mixed_filament_gradient_mode"))
                    return opt->value != 0;
                return fallback;
            };
            auto get_mixed_float = [this, &print_cfg](const std::string &key, float fallback) {
                if (this->project_config.has(key))
                    return float(this->project_config.opt_float(key));
                if (print_cfg.has(key))
                    return float(print_cfg.opt_float(key));
                return fallback;
            };
            auto get_mixed_string = [this, &print_cfg](const std::string &key) {
                std::string project_value;
                if (this->project_config.has(key))
                    project_value = this->project_config.opt_string(key);
                if (!project_value.empty())
                    return project_value;
                if (print_cfg.has(key)) {
                    const std::string print_value = print_cfg.opt_string(key);
                    if (!print_value.empty())
                        return print_value;
                }
                return project_value;
            };
            auto set_mixed_string = [this, &print_cfg](const std::string &key, const std::string &value) {
                if (ConfigOptionString *opt = print_cfg.option<ConfigOptionString>(key))
                    opt->value = value;
                else
                    print_cfg.set_key_value(key, new ConfigOptionString(value));
                if (ConfigOptionString *opt = this->project_config.option<ConfigOptionString>(key))
                    opt->value = value;
                else
                    this->project_config.set_key_value(key, new ConfigOptionString(value));
            };

            color_opt->values.resize(num_filaments, "#26A69A");
            // filament_colour was just resized to the physical count; multi_colors / colour_mode
            // must follow. Swatches read those two fields first, so a leftover tail (filament
            // remove, or a same-count geometry-only 3MF) would otherwise keep stale colors.
            EnsureFilamentColorFieldsAligned(this->project_config);
            this->mixed_filaments.auto_generate(color_opt->values);

            int   gradient_mode = get_mixed_mode(false) ? 1 : 0;
            float lower_bound = get_mixed_float("mixed_filament_height_lower_bound", 0.04f);
            float upper_bound = get_mixed_float("mixed_filament_height_upper_bound", 0.16f);
            bool advanced_dithering = get_mixed_bool("mixed_filament_advanced_dithering", false);
            gradient_mode = std::clamp(gradient_mode, 0, 1);
            lower_bound = std::max(0.01f, lower_bound);
            upper_bound = std::max(lower_bound, upper_bound);

            // Grow must clamp mixed defs to the *old* physical count first: a stale tail
            // that named the not-yet-added slot would otherwise be accepted as a custom row.
            // Shrink/same clamp to the current count so orphan IDs are dropped.
            if (!deleting_filament) {
                const size_t mixed_defs_limit = (num_filaments > old_num_filaments)
                    ? old_num_filaments
                    : num_filaments;
                normalize_mixed_filament_definitions(this->project_config, &print_cfg, mixed_defs_limit);
            }

            this->mixed_filaments.clear_custom_entries();
            this->mixed_filaments.load_custom_entries(
                deleting_filament ? post_delete_mixed_defs : get_mixed_string("mixed_filament_definitions"),
                color_opt->values);
            this->mixed_filaments.apply_gradient_settings(gradient_mode, lower_bound, upper_bound, advanced_dithering);

            const std::string serialized = this->mixed_filaments.serialize_custom_entries();
            set_mixed_string("mixed_filament_definitions", serialized);
        }
    }

    // Build old->new filament ID remap for painted facet data normalization.
    // This is needed for both deletion and addition of physical filaments so
    // painted mixed states keep pointing at the same virtual mixed entries.
    if (old_num_filaments != num_filaments || deleting_filament || old_mixed != this->mixed_filaments.mixed_filaments())
        build_filament_id_remap(old_mixed, old_num_filaments, num_filaments, deleting_filament,
                                deleting_filament ? unsigned(to_delete_filament_id + 1) : 0u);
}

void PresetBundle::update_mixed_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                                  size_t old_num_filaments,
                                                  size_t new_num_filaments,
                                                  size_t deleted_mixed_idx,
                                                  const std::vector<unsigned int> &kept_physical_ids)
{
    build_filament_id_remap(old_mixed, old_num_filaments, new_num_filaments, false, 0u, deleted_mixed_idx, kept_physical_ids);
}

// Checks manual_pattern and gradient dependency.
// When norm is non-empty, the pair check is skipped (pattern tokens already
// cover dependency detection via physical_filament_from_token).
// When norm is empty, the caller checks pair first, then calls this as supplement.
static bool mixed_filament_depends_on_physical(const MixedFilament& mf, unsigned int physical_1based)
{
    // ---- 1. manual_pattern ----
    const std::string norm = MixedFilamentManager::normalize_manual_pattern(mf.manual_pattern);
    if (!norm.empty()) {
        const auto groups = MixedFilamentManager::split_pattern_groups(norm);
        for (const std::string& group : groups) {
            const auto tokens = MixedFilamentManager::split_pattern_group_to_tokens(group, 0);
            for (const std::string& token : tokens) {
                if (MixedFilamentManager::physical_filament_from_token(token, mf, MixedFilamentManager::kMaxPhysicalFilaments) == physical_1based)
                    return true;
            }
        }
    }

    // ---- 2. gradient components ----
    // Only check when there is no manual_pattern; a pattern already resolves
    // every token, so gradient IDs would be a false positive at worst.
    if (norm.empty()) {
        for (unsigned int comp_id : MixedFilamentManager::decode_gradient_component_ids(mf.gradient_component_ids, 0)) {
            if (comp_id == physical_1based)
                return true;
        }
    }

    return false;
}

void PresetBundle::build_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                           size_t old_num_filaments,
                                           size_t new_num_filaments,
                                           bool deleting_filament,
                                           unsigned int deleted_1based,
                                           size_t deleted_mixed_idx,
                                           const std::vector<unsigned int> &kept_physical_ids)
{
    size_t old_enabled_mixed = 0;
    for (const auto &mf : old_mixed)
        if (mf.enabled)
            ++old_enabled_mixed;

    const size_t old_total_filaments = old_num_filaments + old_enabled_mixed;
    m_last_filament_id_remap.assign(old_total_filaments + 1, 0);

    // kept-aware physical remap (batch path only). When the caller supplies the
    // actual set of surviving physical ids, map each old physical id by its
    // position in the kept set (sorted ascending: the i-th survivor -> new id
    // i+1; ids not in the kept set -> 0/NONE). This replaces the batch path's
    // tail-truncation assumption (survivors == {1..new_num}), which only holds
    // when the palette is head-rewritten (recommended mode). For non-contiguous
    // selections like manual-mode [2,6,8,10] the tail-truncation maps survivors
    // to NONE and deleted head ids to identity — the "partial colour loss" bug.
    // Default empty kept_physical_ids preserves the original behaviour for all
    // existing callers (recommended confirm + the 4 mixed-only callers that pass
    // old_num == new_num and never hit this branch).
    std::vector<unsigned int> kept_sorted;
    if (!deleting_filament && !kept_physical_ids.empty()) {
        kept_sorted = kept_physical_ids;
        std::sort(kept_sorted.begin(), kept_sorted.end());
        kept_sorted.erase(std::unique(kept_sorted.begin(), kept_sorted.end()), kept_sorted.end());
    }

    for (unsigned int old_id = 1; old_id <= unsigned(old_num_filaments); ++old_id) {
        unsigned int mapped = 0;
        if (deleting_filament && old_id == deleted_1based) {
            mapped = 0;
        } else if (deleting_filament && old_id > deleted_1based) {
            mapped = old_id - 1;
        } else if (!kept_sorted.empty()) {
            // kept-aware: find old_id's position in the surviving set.
            auto it = std::lower_bound(kept_sorted.begin(), kept_sorted.end(), old_id);
            if (it != kept_sorted.end() && *it == old_id)
                mapped = static_cast<unsigned int>(it - kept_sorted.begin() + 1);
            else
                mapped = 0; // not kept -> removed (painting already migrated by apply)
        } else if (old_id <= unsigned(new_num_filaments)) {
            mapped = old_id;
        }
        m_last_filament_id_remap[old_id] = mapped;
    }

    auto canonical_pair = [](unsigned int a, unsigned int b) {
        return std::make_pair(std::min(a, b), std::max(a, b));
    };

    std::unordered_map<uint64_t, unsigned int> new_stable_id_to_virtual_id;
    std::map<std::pair<unsigned int, unsigned int>, std::vector<unsigned int>> new_pair_to_ids;
    unsigned int next_virtual_id = unsigned(new_num_filaments + 1);
    for (const auto &mf : this->mixed_filaments.mixed_filaments()) {
        if (!mf.enabled)
            continue;
        if (mf.stable_id != 0)
            new_stable_id_to_virtual_id.emplace(mf.stable_id, next_virtual_id);
        new_pair_to_ids[canonical_pair(mf.component_a, mf.component_b)].push_back(next_virtual_id++);
    }

    std::map<std::pair<unsigned int, unsigned int>, size_t> used_per_pair;
    size_t stable_id_hits = 0;
    size_t fallback_pair_hits = 0;
    size_t missing_hits = 0;
    size_t deleted_mixed_skips = 0;
    unsigned int old_virtual_id = unsigned(old_num_filaments + 1);
    for (size_t midx = 0; midx < old_mixed.size(); ++midx) {
        const auto &mf = old_mixed[midx];
        if (!mf.enabled)
            continue;

        // When a mixed filament is explicitly deleted, leave its old virtual ID
        // mapped to 0 (NONE) so paint on the deleted filament is removed, rather
        // than being reassigned to a surviving mixed via pair-based fallback.
        if (midx == deleted_mixed_idx) {
            ++old_virtual_id;
            ++deleted_mixed_skips;
            continue;
        }

        const std::string norm = MixedFilamentManager::normalize_manual_pattern(mf.manual_pattern);
        unsigned int a = mf.component_a;
        unsigned int b = mf.component_b;
        if (norm.empty() && (a == deleted_1based || b == deleted_1based)) {
            m_last_filament_id_remap[old_virtual_id] = 0;
            ++missing_hits;
        } else if (deleting_filament && mixed_filament_depends_on_physical(mf, deleted_1based)) {
            // The mixed filament was removed by remove_physical_filament because
            // its manual_pattern or gradient references the deleted physical,
            // even though component_a/component_b do not.
            m_last_filament_id_remap[old_virtual_id] = 0;
            ++missing_hits;
        } else {
            bool mapped_by_stable_id = false;
            if (mf.stable_id != 0) {
                auto it_stable = new_stable_id_to_virtual_id.find(mf.stable_id);
                if (it_stable != new_stable_id_to_virtual_id.end()) {
                    m_last_filament_id_remap[old_virtual_id] = it_stable->second;
                    mapped_by_stable_id = true;
                    ++stable_id_hits;
                }
            }
            if (!mapped_by_stable_id) {
                if (deleting_filament && norm.empty()) {
                    if (a > deleted_1based)
                        --a;
                    if (b > deleted_1based)
                        --b;
                }
                const auto key = canonical_pair(a, b);
                auto it = new_pair_to_ids.find(key);
                if (it == new_pair_to_ids.end()) {
                    m_last_filament_id_remap[old_virtual_id] = 0;
                    ++missing_hits;
                } else {
                    size_t &used = used_per_pair[key];
                    if (used >= it->second.size()) {
                        m_last_filament_id_remap[old_virtual_id] = 0;
                        ++missing_hits;
                    } else {
                        m_last_filament_id_remap[old_virtual_id] = it->second[used++];
                        ++fallback_pair_hits;
                    }
                }
            }
        }
        ++old_virtual_id;
    }

    auto summarize_uint_vector = [](const std::vector<unsigned int> &values, size_t max_items = 24) {
        std::string out = "[";
        const size_t n = std::min(values.size(), max_items);
        for (size_t i = 0; i < n; ++i) {
            if (i > 0)
                out += ",";
            out += std::to_string(values[i]);
        }
        if (values.size() > n)
            out += ",...";
        out += "]";
        return out;
    };

    BOOST_LOG_TRIVIAL(warning) << "MF_REMAP preset_bundle"
                            << " old_physical=" << old_num_filaments
                            << " new_physical=" << new_num_filaments
                            << " deleting=" << (deleting_filament ? 1 : 0)
                            << " deleted_id=" << deleted_1based
                            << " deleted_mixed_skips=" << deleted_mixed_skips
                            << " old_mixed_enabled=" << old_enabled_mixed
                            << " new_mixed_enabled=" << this->mixed_filaments.enabled_count()
                            << " stable_id_hits=" << stable_id_hits
                            << " fallback_pair_hits=" << fallback_pair_hits
                            << " missing_hits=" << missing_hits
                            << " remap_size=" << m_last_filament_id_remap.size()
                            << " remap=" << summarize_uint_vector(m_last_filament_id_remap);
}

// ---------------------------------------------------------------------------------------------
// Ultra: carrying process settings across a printer switch (see PrintSettingsCarry in the header
// and docs/superpowers/specs/2026-09-26-print-settings-transfer-design.md).
// ---------------------------------------------------------------------------------------------

// Process keys that stay with the matched profile on EVERY printer switch, same nozzle size or not.
// They describe the machine, its firmware or the preset itself rather than how the user wants the
// part printed, so carrying them from another printer is wrong or harmful. Keys that start with
// "wipe_tower_" or "prime_tower_" are matched by prefix in print_carry_is_printer_coupled().
static const std::set<std::string> s_print_carry_printer_coupled_keys {
    // Preset identity / compatibility: which printers and prints the profile belongs to.
    "inherits", "compatible_printers", "compatible_printers_condition", "compatible_prints", "compatible_prints_condition",
    // The profile's own description text.
    "notes",
    // Layout of the multi-valued process options for this machine: dual-nozzle extruder variants
    // (H2C and H2D Pro both have 5 entries, in a different order) and the declared flow modes.
    // The per-flow-mode values themselves are carried, matched up by mode name.
    "print_extruder_id", "print_extruder_variant", "process_flow_support",
    // Idle-tool temperature handling of toolchangers / multi-extruder machines, tuned per machine
    // (Bambu profiles carry a -5 standby delta, the Snapmaker U1 toolchanger ooze prevention with -150).
    "ooze_prevention", "standby_temperature_delta", "preheat_time", "preheat_steps", "delta_temperature",
    // Dimensional compensation calibrated for one machine (first-layer squish, XY accuracy).
    "elefant_foot_compensation", "elefant_foot_compensation_layers", "elefant_foot_layers_density", "xy_contour_compensation", "xy_hole_compensation",
    // Prime tower and purging: depends on the filament-change hardware (single nozzle + AMS,
    // toolchanger, dual nozzle). All wipe_tower_* and prime_tower_* keys are covered by prefix.
    "enable_prime_tower", "prime_volume", "prime_volume_mode", "preload_all_filaments", "enable_tower_interface_features",
    "local_z_wipe_tower_purge_lines", "wiping_volumes_extruders", "single_extruder_multi_material_priming",
    "flush_into_infill", "flush_into_objects", "flush_into_support", "flush_light_wall_protection", "flush_light_wall_depth", "flush_light_wall_brightness",
    // Tool-change ordering strategy of toolchangers.
    "toolchange_ordering", "toolchange_cyclic_order", "toolchange_cyclic_first_layer",
    // Firmware / G-code output features.
    "timelapse_type",                        // camera timelapse moves differ per machine
    "exclude_object", "exclude_object_tolerance", "gcode_label_objects", // object labelling for the firmware's exclude-object
    "enable_arc_fitting",                    // G2/G3 support
    "gcode_add_line_number", "gcode_comments",
    "filename_format", "post_process",       // output naming and machine-specific scripts
    // Motion settings whose meaning depends on the firmware (Marlin jerk / junction deviation,
    // Klipper square-corner velocity and accel_to_decel). Accelerations and speeds DO carry.
    "default_jerk", "outer_wall_jerk", "inner_wall_jerk", "infill_jerk", "top_surface_jerk", "initial_layer_jerk", "travel_jerk",
    "first_layer_travel_jerk", "default_junction_deviation", "accel_to_decel_enable", "accel_to_decel_factor",
    // Internal switch set by the flow-rate calibration, not a user setting.
    "calib_flowrate_topinfill_special_order",
};

// Process keys that scale with the nozzle diameter. On a nozzle-size change they keep the matched
// profile's values (the profile for the new nozzle knows its line widths and layer heights); every
// key ending in "line_width" is covered by suffix. Speeds, walls, infill, supports etc. still carry:
// the filament's max volumetric speed caps the flow on a smaller nozzle.
static const std::set<std::string> s_print_carry_nozzle_geometry_keys {
    "layer_height", "initial_layer_print_height",
    // Z gaps tuned to the layer height.
    "support_top_z_distance", "support_bottom_z_distance", "raft_contact_distance",
    "infill_combination_max_layer_height", "zaa_min_z",
    // Absolute distances tuned to the extrusion width (mm values, or % of the nozzle).
    "ironing_spacing", "support_ironing_spacing", "seam_gap", "wipe_inward_distance",
    "tree_support_tip_diameter",
};

bool print_carry_is_printer_coupled(const std::string &key)
{
    return s_print_carry_printer_coupled_keys.count(key) > 0 ||
           boost::starts_with(key, "wipe_tower_") || boost::starts_with(key, "prime_tower_");
}

// Options whose 0 means "off" and that no shipped profile turns on. Switched on, they follow the user to every
// printer; switched off, they leave a printer's own preset alone (it may have them on).
static bool print_carry_is_opt_in(const std::string &key) { return key == "overhang_ramp_acceleration"; }

static bool print_carry_opt_in_is_on(const ConfigOption &opt)
{
    const auto *values = dynamic_cast<const ConfigOptionFloatsOrPercents *>(&opt);
    return values != nullptr && std::any_of(values->values.begin(), values->values.end(), [](const FloatOrPercent &v) { return v.value > 0.; });
}

bool print_carry_is_motion_key(const std::string &key)
{
    static const std::set<std::string> travel { "travel_speed", "travel_speed_z", "initial_layer_travel_speed", "travel_jerk",
                                                "first_layer_travel_jerk" };
    // "Acceleration near overhangs" is off in every shipped profile: a choice of the user, not a value of the machine.
    return (boost::ends_with(key, "_acceleration") && !print_carry_is_opt_in(key)) || travel.count(key) > 0;
}

bool print_carry_returns_with_printer(const std::string &key)
{
    static const std::set<std::string> not_returned { "inherits", "compatible_printers", "compatible_printers_condition", "compatible_prints",
                                                      "compatible_prints_condition", "print_extruder_id", "print_extruder_variant",
                                                      "process_flow_support", "calib_flowrate_topinfill_special_order" };
    return print_carry_is_printer_coupled(key) && not_returned.count(key) == 0;
}

bool print_carry_is_nozzle_geometry(const std::string &key)
{
    return s_print_carry_nozzle_geometry_keys.count(key) > 0 || boost::ends_with(key, "line_width");
}

bool print_carry_same_nozzle_size(const std::vector<double> &old_nozzles, const std::vector<double> &new_nozzles)
{
    if (old_nozzles.empty() || new_nozzles.empty())
        return false;
    const double reference = old_nozzles.front();
    for (const std::vector<double> *nozzles : { &old_nozzles, &new_nozzles })
        for (double diameter : *nozzles)
            if (std::abs(diameter - reference) > 1e-6)
                return false;
    return true;
}

// Labels of the entries of a per-variant vector option, "<extruder id>|<variant name>", or an empty
// list when the option's length does not follow any variant layout of the config. Two layouts exist:
// Bambu's per-extruder-variant layout (print_extruder_id / print_extruder_variant, e.g. H2S: three
// variants of extruder 1, H2D: seven entries over two extruders) and the per-flow-mode layout of the
// process_flow_variant_options() (process_flow_support, e.g. U1: standard + high_flow). Flow modes are
// named like the Bambu variant they correspond to, so the two layouts can be matched up.
//
// User presets break the layout routinely: a preset stores only the values it overrides, often as a
// single value ("top_surface_speed": ["150"]) or with its own print_extruder_variant list, on top of
// a parent with a different number of variants, so one loaded config mixes vector lengths (the
// owner's "0.24mm H2S - HexBase": two variants declared, some speeds 1 value, inherited ones 3).
// Such a per-flow-mode option still has its standard value first (process_flow_support: "the first
// value belongs to the standard mode"; every Bambu variant list starts with extruder 1 Standard), so
// entry 0 is labelled standard and the others "?|<index>", which never match anything (fallback).
static std::vector<std::string> print_carry_variant_labels(const DynamicPrintConfig &config, const std::string &key, size_t size, bool &fallback)
{
    fallback = false;
    std::vector<std::string> labels;
    const auto *variants = dynamic_cast<const ConfigOptionStrings *>(config.option("print_extruder_variant"));
    const auto *ids      = dynamic_cast<const ConfigOptionInts *>(config.option("print_extruder_id"));
    if (variants != nullptr && variants->values.size() == size && (size > 1 || !is_process_flow_variant_option(key))) {
        for (size_t i = 0; i < size; ++i) {
            const int id = ids != nullptr && i < ids->values.size() ? ids->values[i] : 1;
            labels.emplace_back(std::to_string(id) + "|" + variants->values[i]);
        }
        return labels;
    }
    if (is_process_flow_variant_option(key)) {
        std::vector<std::string> modes;
        if (const auto *opt = dynamic_cast<const ConfigOptionStrings *>(config.option(flow_support_key(ConfigFlowDomain::Process))))
            modes = opt->values;
        if (modes.empty())
            modes.emplace_back(FLOW_MODE_STANDARD);
        if (modes.size() == size) {
            for (const std::string &mode : modes)
                labels.emplace_back(std::string("1|") + (mode == FLOW_MODE_HIGH_FLOW ? std::string("Direct Drive High Flow") :
                                                         mode == FLOW_MODE_STANDARD  ? std::string("Direct Drive Standard") : mode));
            return labels;
        }
        if (size > 0) {
            fallback = true;
            labels.emplace_back("1|Direct Drive Standard");
            for (size_t i = 1; i < size; ++i)
                labels.emplace_back("?|" + std::to_string(i));
        }
    }
    return labels;
}

static std::string print_carry_variant_name(const std::string &label)
{
    const size_t bar = label.find('|');
    return bar == std::string::npos ? label : label.substr(bar + 1);
}

// Settings-page consistency rules (mirrors ConfigManipulation::update_print_fff_config() and
// toggle_print_fff_options(), which rewrite - or ask about - these combinations whenever the process
// page updates). A carry must never create one of them: the page would rewrite the value right away
// (a modification the user did not make and may not be able to revert) or pop a dialog on a printer
// switch. When a rule is broken after the carry but holds in the matched profile, the listed keys are
// put back to the matched profile's value, in order, until the rule holds again.
struct PrintCarryConflict
{
    const char                                                                   *name;
    std::vector<const char *>                                                     restore;
    std::function<bool(const DynamicPrintConfig &, const DynamicPrintConfig *)>   broken;
};

static bool print_carry_bool(const DynamicPrintConfig &c, const char *key)
{
    const ConfigOption *opt = c.option(key);
    return opt != nullptr && opt->getBool();
}
static int print_carry_int(const DynamicPrintConfig &c, const char *key)
{
    const ConfigOption *opt = c.option(key);
    return opt != nullptr ? opt->getInt() : 0;
}
static double print_carry_float(const DynamicPrintConfig &c, const char *key)
{
    const ConfigOption *opt = c.option(key);
    if (opt == nullptr)
        return 0.;
    if (const auto *vec = dynamic_cast<const ConfigOptionFloats *>(opt))
        return vec->values.empty() ? 0. : vec->values.front();
    if (const auto *fp = dynamic_cast<const ConfigOptionFloatOrPercent *>(opt))
        return fp->value;
    if (const auto *pc = dynamic_cast<const ConfigOptionPercent *>(opt))
        return pc->value;
    return opt->getFloat();
}

static bool print_carry_multiline_pattern(InfillPattern p)
{
    return p == ipGyroid || p == ipGrid || p == ipRectilinear || p == ipTpmsD || p == ipTpmsFK || p == ipCrossHatch ||
           p == ipHoneycomb || p == ipLateralLattice || p == ipLateralHoneycomb || p == ipCubic || p == ipStars ||
           p == ipAlignedRectilinear || p == ipLightning || p == ip3DHoneycomb || p == ipAdaptiveCubic || p == ipSupportCubic;
}

static const std::vector<PrintCarryConflict> &print_carry_conflicts()
{
    static const std::vector<PrintCarryConflict> rules {
        { "support style not valid for the support type", { "support_style", "support_type" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              if (!c.has("support_style") || !c.has("support_type") || !print_carry_bool(c, "enable_support"))
                  return false;
              const int  style = print_carry_int(c, "support_style");
              const bool tree  = is_tree(SupportType(print_carry_int(c, "support_type")));
              return tree ? !(style == smsDefault || style == smsTreeSlim || style == smsTreeStrong || style == smsTreeHybrid || style == smsTreeOrganic)
                          : !(style == smsDefault || style == smsGrid || style == smsSnug);
          } },
        { "spiral vase prerequisites", { "spiral_mode", "stabilizer_supports", "support_fins" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              if (!print_carry_bool(c, "spiral_mode"))
                  return false;
              return !(print_carry_int(c, "wall_loops") == 1 && print_carry_int(c, "top_shell_layers") == 0 && print_carry_float(c, "sparse_infill_density") == 0 &&
                       !print_carry_bool(c, "enable_support") && print_carry_int(c, "enforce_support_layers") == 0 && !print_carry_bool(c, "detect_thin_wall") &&
                       !print_carry_bool(c, "overhang_reverse") && print_carry_int(c, "stabilizer_supports") == int(smOff) &&
                       print_carry_int(c, "support_fins") == int(sfmOff) &&
                       print_carry_int(c, "wall_direction") == int(WallDirection::Auto) &&
                       print_carry_int(c, "timelapse_type") == int(TimelapseType::tlTraditional));
          } },
        { "alternate extra wall with vertical shell thickness All", { "alternate_extra_wall", "ensure_vertical_shell_thickness" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              return print_carry_bool(c, "alternate_extra_wall") && print_carry_int(c, "ensure_vertical_shell_thickness") == int(evstAll);
          } },
        { "scarf seam start height not below the layer height", { "seam_slope_start_height", "seam_slope_type" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              if (!c.has("seam_slope_type") || !c.has("seam_slope_start_height") || !c.has("layer_height") ||
                  print_carry_int(c, "seam_slope_type") == int(SeamScarfType::None))
                  return false;
              return c.get_abs_value("seam_slope_start_height") >= c.opt_float("layer_height");
          } },
        { "infill lock depth above skin depth", { "infill_lock_depth", "skin_infill_depth" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              return c.has("infill_lock_depth") && c.has("skin_infill_depth") &&
                     print_carry_float(c, "infill_lock_depth") > print_carry_float(c, "skin_infill_depth");
          } },
        { "offset layers prerequisites", { "offset_layers" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              if (!print_carry_bool(c, "offset_layers"))
                  return false;
              const ConfigOption *top = c.option("top_surface_line_width");
              const ConfigOption *outer = c.option("outer_wall_line_width");
              return std::abs(print_carry_float(c, "initial_layer_print_height") - print_carry_float(c, "layer_height")) > EPSILON ||
                     (top != nullptr && outer != nullptr && !(*top == *outer)) || print_carry_bool(c, "spiral_mode");
          } },
        { "fuzzy skin mode needs the Arachne wall generator", { "fuzzy_skin_mode", "wall_generator" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              return c.has("fuzzy_skin_mode") && c.has("wall_generator") &&
                     print_carry_int(c, "fuzzy_skin_mode") != int(FuzzySkinMode::Displacement) &&
                     print_carry_int(c, "wall_generator") != int(PerimeterGeneratorType::Arachne);
          } },
        { "layer height above the printer's maximum", { "layer_height" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *printer) {
              if (printer == nullptr || !c.has("layer_height"))
                  return false;
              const double max_lh = print_carry_float(*printer, "max_layer_height");
              return max_lh > 0.2 && c.opt_float("layer_height") > max_lh + EPSILON;
          } },
        { "multiline infill with a pattern that has no multiline", { "fill_multiline", "sparse_infill_pattern" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              if (!c.has("fill_multiline") || !c.has("sparse_infill_pattern") || print_carry_int(c, "fill_multiline") == 1)
                  return false;
              return !print_carry_multiline_pattern(InfillPattern(print_carry_int(c, "sparse_infill_pattern")));
          } },
        { "reverse internal overhangs only needs a 0% threshold", { "overhang_reverse_threshold", "overhang_reverse_internal_only" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              const auto *t = dynamic_cast<const ConfigOptionFloatOrPercent *>(c.option("overhang_reverse_threshold"));
              return print_carry_bool(c, "overhang_reverse_internal_only") && t != nullptr && !(t->value == 0 && t->percent);
          } },
        { "extrusion rate smoothing turns arc fitting off", { "max_volumetric_extrusion_rate_slope" },
          [](const DynamicPrintConfig &c, const DynamicPrintConfig *) {
              const auto *slope = dynamic_cast<const ConfigOptionFloats *>(c.option("max_volumetric_extrusion_rate_slope"));
              if (slope == nullptr || !print_carry_bool(c, "enable_arc_fitting"))
                  return false;
              return std::any_of(slope->values.begin(), slope->values.end(), [](double v) { return v > 0; });
          } },
    };
    return rules;
}

std::vector<std::string> carry_print_settings(DynamicPrintConfig &dst, const DynamicPrintConfig &src, bool same_nozzle_size,
                                              const DynamicPrintConfig *printer, std::map<std::string, std::string> *kept,
                                              bool same_printer_model)
{
    const DynamicPrintConfig matched = dst;
    std::vector<std::string> changed;
    auto keep = [kept](const std::string &key, const std::string &why) {
        if (kept != nullptr)
            (*kept)[key] = why;
    };
    for (const std::string &key : src.keys()) {
        const ConfigOption *src_opt = src.option(key);
        ConfigOption       *dst_opt = dst.option(key);
        if (src_opt == nullptr || (dst_opt != nullptr && *dst_opt == *src_opt))
            continue;
        if (print_carry_is_printer_coupled(key)) {
            keep(key, "printer-coupled (denylist)");
            continue;
        }
        if (!same_printer_model && print_carry_is_motion_key(key)) {
            keep(key, "printer-coupled (acceleration / travel, printer model changed)");
            continue;
        }
        if (!same_nozzle_size && print_carry_is_nozzle_geometry(key)) {
            keep(key, "nozzle geometry, nozzle size changed");
            continue;
        }
        const bool opt_in = print_carry_is_opt_in(key);
        if (opt_in && !print_carry_opt_in_is_on(*src_opt)) {
            keep(key, "off on the previous printer (opt-in setting)");
            continue;
        }
        if (dst_opt == nullptr) {
            keep(key, "not in the matched profile");
            continue;
        }
        if (src_opt->type() != dst_opt->type()) {
            keep(key, "option type differs");
            continue;
        }
        const auto *src_vec = dynamic_cast<const ConfigOptionVectorBase *>(src_opt);
        auto       *dst_vec = dynamic_cast<ConfigOptionVectorBase *>(dst_opt);
        if (src_vec != nullptr && dst_vec != nullptr) {
            bool src_fallback = false, dst_fallback = false;
            const std::vector<std::string> src_labels = print_carry_variant_labels(src, key, src_vec->size(), src_fallback);
            const std::vector<std::string> dst_labels = print_carry_variant_labels(dst, key, dst_vec->size(), dst_fallback);
            if (src_labels.empty() || dst_labels.empty() || src_labels == dst_labels ||
                ((src_fallback || dst_fallback) && src_vec->size() == dst_vec->size())) {
                if (src_vec->size() != dst_vec->size()) {
                    // Extruder-count-dependent value without a known variant layout: keep the matched profile's.
                    keep(key, "vector length differs (" + std::to_string(src_vec->size()) + " vs " + std::to_string(dst_vec->size()) +
                                  ") and no variant layout");
                    continue;
                }
                dst_opt->set(src_opt);
                changed.emplace_back(key);
                continue;
            }
            // Per-variant values: entry by entry, same extruder + variant first, then the same variant
            // on any extruder. Entries without a counterpart keep the matched profile's value.
            std::unique_ptr<ConfigOption> before(dst_opt->clone());
            std::string unmatched;
            for (size_t j = 0; j < dst_labels.size(); ++j) {
                auto it = dst_labels[j][0] == '?' ? src_labels.end() : std::find(src_labels.begin(), src_labels.end(), dst_labels[j]);
                if (it == src_labels.end() && dst_labels[j][0] != '?') {
                    const std::string name = print_carry_variant_name(dst_labels[j]);
                    it = std::find_if(src_labels.begin(), src_labels.end(),
                                      [&name](const std::string &l) { return print_carry_variant_name(l) == name; });
                }
                if (it != src_labels.end())
                    dst_vec->set_at(src_opt, j, size_t(it - src_labels.begin()));
                else if (opt_in)
                    dst_vec->set_at(src_opt, j, 0); // a flow type the previous printer lacks: on as well, not back to 0
                else
                    unmatched += (unmatched.empty() ? "" : ", ") +
                                 (dst_labels[j][0] == '?' ? "entry " + std::to_string(j) + " (layout unknown)" : dst_labels[j]);
            }
            if (!(*dst_opt == *before))
                changed.emplace_back(key);
            if (!unmatched.empty())
                keep(key, "variant entries without a counterpart on the previous printer kept: " + unmatched);
            continue;
        }
        dst_opt->set(src_opt);
        changed.emplace_back(key);
    }

    // Never leave a combination the settings page would rewrite or ask about.
    for (int pass = 0; pass < 3; ++pass) {
        bool restored = false;
        for (const PrintCarryConflict &rule : print_carry_conflicts()) {
            if (!rule.broken(dst, printer) || rule.broken(matched, printer))
                continue;
            for (const char *key : rule.restore) {
                auto it = std::find(changed.begin(), changed.end(), key);
                if (it == changed.end() || matched.option(key) == nullptr)
                    continue;
                dst.set_key_value(key, matched.option(key)->clone());
                changed.erase(it);
                keep(key, std::string("conflict: ") + rule.name);
                restored = true;
                if (!rule.broken(dst, printer))
                    break;
            }
        }
        if (!restored)
            break;
    }
    return changed;
}

static std::vector<double> print_carry_nozzles(const Preset &printer)
{
    if (const auto *opt = dynamic_cast<const ConfigOptionFloats *>(printer.config.option("nozzle_diameter")))
        return opt->values;
    return {};
}

std::string PresetBundle::print_carry_printer_key(const Preset &printer) const
{
    const auto       *model_opt = printer.config.option<ConfigOptionString>("printer_model");
    const std::string model     = model_opt != nullptr ? model_opt->value : std::string();
    bool              generic   = model.empty();
    if (const auto custom = this->vendors.find(PRESET_CUSTOM_VENDOR); !generic && custom != this->vendors.end())
        generic = std::any_of(custom->second.models.begin(), custom->second.models.end(),
                              [&model](const VendorProfile::PrinterModel &m) { return m.id == model || m.name == model; });
    std::string key = generic ? "preset " + printer.name : "model " + model;
    for (const double diameter : print_carry_nozzles(printer))
        key += (boost::format(" %.3f") % diameter).str();
    return key;
}

// The values of src that differ in dst, onto dst. A list of another length belongs to another layout and is left alone.
static std::vector<std::string> put_back_printer_own_values(DynamicPrintConfig &dst, const DynamicPrintConfig &src)
{
    std::vector<std::string> changed;
    for (const std::string &key : src.keys()) {
        const ConfigOption *src_opt = src.option(key);
        ConfigOption       *dst_opt = dst.option(key);
        if (dst_opt == nullptr || dst_opt->type() != src_opt->type() || *dst_opt == *src_opt)
            continue;
        const auto *src_vec = dynamic_cast<const ConfigOptionVectorBase *>(src_opt);
        const auto *dst_vec = dynamic_cast<const ConfigOptionVectorBase *>(dst_opt);
        if (src_vec != nullptr && dst_vec != nullptr && src_vec->size() != dst_vec->size())
            continue;
        dst_opt->set(src_opt);
        changed.emplace_back(key);
    }
    return changed;
}

PrintSettingsCarry PresetBundle::capture_print_settings_carry() const
{
    PrintSettingsCarry carry;
    const Preset &printer = this->printers.get_edited_preset();
    if (printer.printer_technology() != ptFFF || this->prints.get_selected_idx() == size_t(-1))
        return carry;
    carry.from_preset  = this->prints.get_edited_preset().name;
    carry.from_printer = printer.name;
    if (const auto *model = printer.config.option<ConfigOptionString>("printer_model"))
        carry.from_printer_model = model->value;
    // Still on the preset a previous carry was applied onto: the values came from further back.
    carry.origin_preset = !m_print_carry_origin.empty() && m_print_carry_applied_onto == carry.from_preset ? m_print_carry_origin :
                                                                                                             carry.from_preset;
    carry.config           = this->prints.get_edited_preset().config;
    carry.nozzle_diameters = print_carry_nozzles(printer);
    carry.from_printer_key = this->print_carry_printer_key(printer);
    for (const std::string &key : this->prints.current_dirty_options())
        if (const ConfigOption *opt = carry.config.option(key); opt != nullptr && print_carry_returns_with_printer(key))
            carry.own_values.set_key_value(key, opt->clone());
    // Values the previous carry could not apply here because of a settings conflict travel on, as long
    // as the user has not changed the value that was kept in their place.
    if (m_print_carry_applied_onto == carry.from_preset)
        for (const std::string &key : m_print_carry_deferred.keys()) {
            const ConfigOption *placed = m_print_carry_deferred_placed.option(key);
            const ConfigOption *now    = carry.config.option(key);
            if (placed != nullptr && now != nullptr && *placed == *now)
                carry.config.set_key_value(key, m_print_carry_deferred.option(key)->clone());
        }
    return carry;
}

bool PresetBundle::select_print_carry_target(const PrintSettingsCarry &carry)
{
    if (carry.from_preset.empty() || this->printers.get_edited_preset().printer_technology() != ptFFF)
        return false;
    std::vector<std::string> candidates { carry.origin_preset };
    if (auto it = m_print_carry_last_by_printer.find(this->printers.get_edited_preset().name); it != m_print_carry_last_by_printer.end())
        candidates.emplace_back(it->second);
    for (const std::string &name : candidates) {
        const Preset *preset = name.empty() ? nullptr : this->prints.find_preset(name, false);
        if (preset == nullptr || !preset->is_compatible || !preset->is_visible || preset->is_default)
            continue;
        if (this->prints.get_selected_idx() != size_t(-1) && this->prints.get_selected_preset_name() == name)
            return false;
        if (!this->prints.select_preset_by_name(name, true))
            continue;
        // The print preset changed: refresh the filament compatibility flags against it.
        this->update_compatible(PresetSelectCompatibleType::Never);
        BOOST_LOG_TRIVIAL(info) << "Print settings carry: selected \"" << name << "\" ("
                                << (name == carry.origin_preset ? "origin of the carried values" : "last used on this printer") << ")";
        return true;
    }
    return false;
}

std::vector<std::string> PresetBundle::apply_print_settings_carry(const PrintSettingsCarry &carry, std::map<std::string, std::string> *kept)
{
    const Preset &printer = this->printers.get_edited_preset();
    if (carry.from_preset.empty() || printer.printer_technology() != ptFFF || this->prints.get_selected_idx() == size_t(-1))
        return {};
    if (!carry.from_printer.empty())
        m_print_carry_last_by_printer[carry.from_printer] = carry.from_preset;
    const bool same_nozzle_size = print_carry_same_nozzle_size(carry.nozzle_diameters, print_carry_nozzles(printer));
    const auto *model_opt        = printer.config.option<ConfigOptionString>("printer_model");
    const bool  same_model       = carry.from_printer_model.empty() || (model_opt != nullptr && model_opt->value == carry.from_printer_model);
    std::map<std::string, std::string>  kept_local;
    std::map<std::string, std::string> &why     = kept != nullptr ? *kept : kept_local;
    // The printer left keeps the values changed on it; the one selected gets back its own. First, so that the carried
    // settings are checked for conflicts against them.
    if (!carry.from_printer_key.empty()) {
        if (carry.own_values.empty())
            m_print_carry_own_values.erase(carry.from_printer_key);
        else
            m_print_carry_own_values[carry.from_printer_key] = carry.own_values;
    }
    const std::string printer_key = this->print_carry_printer_key(printer);
    // A process preset that fits both printers stays selected with its changes; these ones do not go along.
    if (printer_key != carry.from_printer_key)
        this->prints.get_edited_preset().config.apply_only(this->prints.get_selected_preset().config, carry.own_values.keys(), true);
    std::vector<std::string> put_back;
    if (const auto own = m_print_carry_own_values.find(printer_key); own != m_print_carry_own_values.end())
        put_back = put_back_printer_own_values(this->prints.get_edited_preset().config, own->second);
    std::vector<std::string>            changed = carry_print_settings(this->prints.get_edited_preset().config, carry.config, same_nozzle_size,
                                                                       &printer.config, &why, same_model);
    for (const std::string &key : put_back)
        why.erase(key);
    changed.insert(changed.end(), put_back.begin(), put_back.end());
    this->prints.update_dirty();
    m_print_carry_origin       = carry.origin_preset;
    m_print_carry_applied_onto = this->prints.get_edited_preset().name;
    m_print_carry_deferred.clear();
    m_print_carry_deferred_placed.clear();
    for (const auto &[key, reason] : why)
        if (boost::starts_with(reason, "conflict:") && carry.config.option(key) != nullptr &&
            this->prints.get_edited_preset().config.option(key) != nullptr) {
            m_print_carry_deferred.set_key_value(key, carry.config.option(key)->clone());
            m_print_carry_deferred_placed.set_key_value(key, this->prints.get_edited_preset().config.option(key)->clone());
        }
    BOOST_LOG_TRIVIAL(info) << "Print settings carry: " << changed.size() << " setting(s) from \"" << carry.from_preset << "\" (origin \""
                            << carry.origin_preset << "\") onto \"" << this->prints.get_edited_preset().name << "\""
                            << (same_nozzle_size ? "" : " (nozzle size changed, geometry kept)") << ", " << put_back.size()
                            << " of them this printer's own: " << boost::algorithm::join(put_back, ", ");
    for (const auto &[key, reason] : why)
        BOOST_LOG_TRIVIAL(info) << "Print settings carry: kept the matched value of " << key << ": " << reason;
    return changed;
}

void PresetBundle::update_compatible(PresetSelectCompatibleType select_other_print_if_incompatible, PresetSelectCompatibleType select_other_filament_if_incompatible)
{
    // Per-nozzle process P8: while the Process tab shows a tool's profile (often cut for another nozzle size than the
    // printer preset's), it stays selected; a printer switch ends the view before it gets here.
    if (m_tool_view.extruder >= 0)
        select_other_print_if_incompatible = PresetSelectCompatibleType::Never;
    // Owner report 2026-12-01: likewise the finest nozzle's process on the Plate of a mixed-size project (H2D 0.4 preset carrying a
    // 0.8 and a 0.2): the printer preset is cut for another size, but the Plate lists and keeps it (apply_tool_view_compatibility).
    else if (const double finest = this->plate_process_nozzle();
             finest > 0. && this->prints.get_selected_idx() != size_t(-1) && nozzle_process_fits_size(this->prints.get_selected_preset(), finest))
        select_other_print_if_incompatible = PresetSelectCompatibleType::Never;
    // ... and its process list keeps offering what fits the tool, whichever way this returns.
    struct ToolViewCompatibility
    {
        PresetBundle *bundle;
        ~ToolViewCompatibility() { bundle->apply_tool_view_compatibility(); }
    } tool_view_compatibility{ this };
    const Preset					&printer_preset					    = this->printers.get_edited_preset();
	const PresetWithVendorProfile    printer_preset_with_vendor_profile = this->printers.get_preset_with_vendor_profile(printer_preset);

    class PreferedProfileMatch
    {
    public:
        PreferedProfileMatch(const std::string &prefered_alias, const std::string &prefered_name) :
            m_prefered_alias(prefered_alias), m_prefered_name(prefered_name) {}

        int operator()(const Preset &preset) const
        {
            return
                preset.is_default || preset.is_external ?
                    // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
                    0 :
                    ! m_prefered_alias.empty() && m_prefered_alias == preset.alias ?
                        // Matching an alias, always take this preset with priority.
                        std::numeric_limits<int>::max() :
                        // Otherwise take the prefered profile, or the first compatible.
                        preset.name == m_prefered_name;
        }

    private:
        const std::string  m_prefered_alias;
        const std::string &m_prefered_name;
    };

    // Matching by the layer height in addition.
    class PreferedPrintProfileMatch : public PreferedProfileMatch
    {
    public:
        PreferedPrintProfileMatch(const Preset *preset, const std::string &prefered_name,
                                  const std::map<std::string, std::string> &remembered_by_height) :
            PreferedProfileMatch(preset ? preset->alias : std::string(), prefered_name), m_prefered_layer_height(preset ? preset->config.opt_float("layer_height") : 0)
        {
            // Ultra: the profile the user last used at this layer height (see preferred_print_profiles_by_height).
            if (m_prefered_layer_height > 0.) {
                auto it = remembered_by_height.find(PresetBundle::layer_height_key(m_prefered_layer_height));
                if (it != remembered_by_height.end())
                    m_remembered_name = it->second;
            }
        }

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            int match_quality = PreferedProfileMatch::operator()(preset);
            if (match_quality < std::numeric_limits<int>::max()) {
                // The remembered profile for this layer height outranks any generic
                // layer-height match, but not an exact alias match.
                if (!m_remembered_name.empty() && preset.name == m_remembered_name)
                    return std::numeric_limits<int>::max() - 1;
                match_quality += 1;
                if (m_prefered_layer_height > 0. && std::abs(preset.config.opt_float("layer_height") - m_prefered_layer_height) < 0.0005)
                    match_quality *= 10;
            }
            return match_quality;
        }

    private:
        const double m_prefered_layer_height;
        std::string  m_remembered_name;
    };

    // Owner report 2026-12-09 (H3C -> U1 with Panchroma PLA landing on "@System"): an alias match no longer
    // takes the first preset of that alias by name. The printer's own system preset wins outright; a user
    // preset of the same filament comes next and the generic library "@System" last (filament_alias_rank).
    // first_compatible_idx() stops only at max(), so the lower two keep looking for a better one.
    auto alias_match_quality = [this](const Preset &preset, const std::string &alias) -> int {
        switch (PresetBundle::filament_alias_rank(this->filaments, preset, alias)) {
        case FilamentAliasRank::PrinterSpecific: return std::numeric_limits<int>::max();
        case FilamentAliasRank::UserDerived:     return std::numeric_limits<int>::max() - 2;
        case FilamentAliasRank::Generic:         return std::numeric_limits<int>::max() - 3;
        default:                                 return 0;
        }
    };
    using AliasMatchQuality = decltype(alias_match_quality);

    // Matching by the layer height in addition.
    class PreferedFilamentProfileMatch : public PreferedProfileMatch
    {
    public:
        PreferedFilamentProfileMatch(const Preset *preset, const std::string &prefered_name, const AliasMatchQuality &alias_quality) :
            PreferedProfileMatch(std::string(), prefered_name),
            m_prefered_alias(preset ? preset->alias : std::string()),
            m_prefered_filament_type(preset ? preset->config.opt_string("filament_type", 0) : std::string()),
            m_alias_quality(alias_quality) {}

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            if (const int alias_quality = m_alias_quality(preset, m_prefered_alias); alias_quality > 0)
                return alias_quality;
            int match_quality = PreferedProfileMatch::operator()(preset);
            if (match_quality < std::numeric_limits<int>::max()) {
                match_quality += 1;
                if (! m_prefered_filament_type.empty() && m_prefered_filament_type == preset.config.opt_string("filament_type", 0))
                    match_quality *= 10;
            }
            return match_quality;
        }

    private:
        const std::string        m_prefered_alias;
        const std::string        m_prefered_filament_type;
        const AliasMatchQuality &m_alias_quality;
    };

    // Matching by the layer height in addition.
    class PreferedFilamentsProfileMatch
    {
    public:
        PreferedFilamentsProfileMatch(const Preset *preset, const std::vector<std::string> &prefered_names, const AliasMatchQuality &alias_quality) :
            m_prefered_alias(preset ? preset->alias : std::string()),
            m_prefered_filament_type(preset ? preset->config.opt_string("filament_type", 0) : std::string("PLA")), // BBS: default choose PLA
            m_prefered_names(prefered_names),
            m_alias_quality(alias_quality)
            {}

        int operator()(const Preset &preset) const
        {
            // Don't match any properties of the "-- default --" profile or the external profiles when switching printer profile.
            if (preset.is_default || preset.is_external)
                return 0;
            // Matching an alias takes this preset with priority (the printer's own first, see alias_match_quality).
            if (const int alias_quality = m_alias_quality(preset, m_prefered_alias); alias_quality > 0)
                return alias_quality;
            int match_quality = (std::find(m_prefered_names.begin(), m_prefered_names.end(), preset.name) != m_prefered_names.end()) + 1;
            if (! m_prefered_filament_type.empty() && m_prefered_filament_type == preset.config.opt_string("filament_type", 0))
                match_quality *= 10;
            return match_quality;
        }

    private:
        const std::string               m_prefered_alias;
        const std::string               m_prefered_filament_type;
        const std::vector<std::string> &m_prefered_names;
        const AliasMatchQuality        &m_alias_quality;
    };

    BOOST_LOG_TRIVIAL(info) << boost::format("update_compatibility for all presets enter");
	switch (printer_preset.printer_technology()) {
    case ptFFF:
    {
		assert(printer_preset.config.has("default_print_profile"));
		assert(printer_preset.config.has("default_filament_profile"));
        const std::vector<std::string> &prefered_filament_profiles = printer_preset.config.option<ConfigOptionStrings>("default_filament_profile")->values;
        this->prints.update_compatible(printer_preset_with_vendor_profile, nullptr, select_other_print_if_incompatible,
            PreferedPrintProfileMatch(this->prints.get_selected_idx() == size_t(-1) ? nullptr : &this->prints.get_edited_preset(), printer_preset.config.opt_string("default_print_profile"),
                                      this->preferred_print_profiles_by_height));
        const PresetWithVendorProfile   print_preset_with_vendor_profile = this->prints.get_edited_preset_with_vendor_profile();
        // Remember whether the filament profiles were compatible before updating the filament compatibility.
        std::vector<char> 				filament_preset_was_compatible(this->filament_presets.size(), false);
        for (size_t idx = 0; idx < this->filament_presets.size(); ++ idx) {
            Preset *preset = this->filaments.find_preset(this->filament_presets[idx], false);
            filament_preset_was_compatible[idx] = preset != nullptr && preset->is_compatible;
        }
        // Ultra: a project-inside filament preset has no alias of its own, so an alias match would
        // never fire for it and a printer switch would drop the slot onto the new printer's generic
        // default filament. Match on the system profile it inherits from instead, so "Bambu PLA Matte"
        // saved in a P1S project lands on "Bambu PLA Matte" for the H2C rather than on plain PLA Basic.
        auto filament_match_source = [this](Preset *preset) -> Preset * {
            if (preset != nullptr && preset->alias.empty()) {
                // Read "inherits" without creating the key, so a lookup cannot dirty the preset.
                const auto *opt = dynamic_cast<const ConfigOptionString *>(preset->config.option("inherits"));
                if (opt != nullptr && !opt->value.empty()) {
                    Preset *parent = this->filaments.find_preset(opt->value, false, true);
                    if (parent != nullptr)
                        return parent;
                }
            }
            return preset;
        };

        // First select a first compatible profile for the preset editor.
        this->filaments.update_compatible(printer_preset_with_vendor_profile, &print_preset_with_vendor_profile, select_other_filament_if_incompatible,
            PreferedFilamentsProfileMatch(this->filaments.get_selected_idx() == size_t(-1) ? nullptr : filament_match_source(&this->filaments.get_edited_preset()), prefered_filament_profiles, alias_match_quality));
        if (select_other_filament_if_incompatible != PresetSelectCompatibleType::Never) {
            // Verify validity of the current filament presets.
            const std::string prefered_filament_profile = prefered_filament_profiles.empty() ? std::string() : prefered_filament_profiles.front();
            if (this->filament_presets.size() == 1) {
                // The compatible profile should have been already selected for the preset editor. Just use it.
            	if (select_other_filament_if_incompatible == PresetSelectCompatibleType::Always || filament_preset_was_compatible.front())
                	this->filament_presets.front() = this->filaments.get_edited_preset().name;
            } else {
                for (size_t idx = 0; idx < this->filament_presets.size(); ++ idx) {
                    std::string &filament_name = this->filament_presets[idx];
                    Preset      *preset = this->filaments.find_preset(filament_name, false);
                    if (preset == nullptr || (! preset->is_compatible && (select_other_filament_if_incompatible == PresetSelectCompatibleType::Always || filament_preset_was_compatible[idx])))
                        // Pick a compatible profile. If there are prefered_filament_profiles, use them.
                        filament_name = this->filaments.first_compatible(
                            PreferedFilamentProfileMatch(filament_match_source(preset),
                                (idx < prefered_filament_profiles.size()) ? prefered_filament_profiles[idx] : prefered_filament_profile, alias_match_quality)).name;
                }
            }
        }
		break;
    }
    case ptSLA:
    {
		assert(printer_preset.config.has("default_sla_print_profile"));
		assert(printer_preset.config.has("default_sla_material_profile"));
		this->sla_prints.update_compatible(printer_preset_with_vendor_profile, nullptr, select_other_print_if_incompatible,
            PreferedPrintProfileMatch(this->sla_prints.get_selected_idx() == size_t(-1) ? nullptr : &this->sla_prints.get_edited_preset(), printer_preset.config.opt_string("default_sla_print_profile"),
                                      this->preferred_print_profiles_by_height));
        const PresetWithVendorProfile sla_print_preset_with_vendor_profile = this->sla_prints.get_edited_preset_with_vendor_profile();
		this->sla_materials.update_compatible(printer_preset_with_vendor_profile, &sla_print_preset_with_vendor_profile, select_other_filament_if_incompatible,
            PreferedProfileMatch(this->sla_materials.get_selected_idx() == size_t(-1) ? std::string() : this->sla_materials.get_edited_preset().alias, printer_preset.config.opt_string("default_sla_material_profile")));
		break;
	}
    default: break;
    }

    BOOST_LOG_TRIVIAL(info) << boost::format("update_compatibility for all presets exit");
}


std::vector<std::string> PresetBundle::export_current_configs(const std::string &                     path,
                                                              std::function<int(std::string const &)> override_confirm,
                                                              bool                                    include_modify,
                                                              bool                                    export_system_settings)
{
    const Preset &print_preset    = include_modify ? prints.get_edited_preset() : prints.get_selected_preset();
    const Preset &printer_preset  = include_modify ? printers.get_edited_preset() : printers.get_selected_preset();
    std::set<Preset const *> presets { &print_preset, &printer_preset };
    for (auto &f : filament_presets) {
        auto filament_preset = filaments.find_preset(f, include_modify);
        if (filament_preset) presets.insert(filament_preset);
    }

    int overwrite = 0;
    std::vector<std::string> result;
    for (auto preset : presets) {
        if ((preset->is_system  && !export_system_settings) || preset->is_default)
            continue;
        std::string file = path + "/" + preset->name + ".json";
        if (overwrite == 0) overwrite = 1;
        if (boost::filesystem::exists(file) && overwrite < 2) {
            overwrite = override_confirm(preset->name);
            if (overwrite == 0 || overwrite == 2)
                continue;
        }
        if (preset->config.save_to_json(file, preset->name, "", preset->version.to_string()))
            result.push_back(file);
    }
    return result;
}

// Set the filament preset name. As the name could come from the UI selection box,
// an optional "(modified)" suffix will be removed from the filament name.
void PresetBundle::set_filament_preset(size_t idx, const std::string &name)
{
    if (idx >= filament_presets.size()) {
        BOOST_LOG_TRIVIAL(warning) << boost::format("Warning: set_filament_preset out of range %1% - %2%") % idx % filament_presets.size();
        return;
    }
    filament_presets[idx] = Preset::remove_suffix_modified(name);
}

void PresetBundle::set_default_suppressed(bool default_suppressed)
{
    prints.set_default_suppressed(default_suppressed);
    filaments.set_default_suppressed(default_suppressed);
    sla_prints.set_default_suppressed(default_suppressed);
    sla_materials.set_default_suppressed(default_suppressed);
    printers.set_default_suppressed(default_suppressed);
}

bool PresetBundle::has_errors() const
{
    if (m_errors != 0 || printers.m_errors != 0 || filaments.m_errors != 0 || prints.m_errors != 0)
        return true;

    bool has_errors = false;
    // Orca: check if all filament presets have compatible_printers setting
    for (auto& preset : filaments) {
        if (!preset.is_system)
            continue;
        // It's per design that the Orca Filament Library can have the empty compatible_printers.
        if(preset.vendor->name == PresetBundle::ORCA_FILAMENT_LIBRARY)
            continue;
        auto* compatible_printers = dynamic_cast<const ConfigOptionStrings*>(preset.config.option("compatible_printers"));
        if (compatible_printers == nullptr || compatible_printers->values.empty()) {
            has_errors = true;
            BOOST_LOG_TRIVIAL(error) << "Filament preset \"" << preset.file << "\" is missing compatible_printers setting";
        }
    }

    return has_errors;
}

} // namespace Slic3r
