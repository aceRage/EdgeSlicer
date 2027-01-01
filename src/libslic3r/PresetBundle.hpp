#ifndef slic3r_PresetBundle_hpp_
#define slic3r_PresetBundle_hpp_

#include "Preset.hpp"
#include "AppConfig.hpp"
#include "FilamentColorLibrary.hpp"
#include "enum_bitmask.hpp"
#include "MixedFilament.hpp"
#include "NozzleProcess.hpp"
#include "NozzleRackMemory.hpp"
#include "PresetGcodeSync.hpp"

#include <memory>
#include <functional>
#include <optional>
#include <unordered_map>
#include <array>
#include <vector>
#include <set>
#include <boost/filesystem/path.hpp>

#define DEFAULT_USER_FOLDER_NAME "default"
#define BUNDLE_STRUCTURE_JSON_NAME "bundle_structure.json"

#define VALIDATE_PRESETS_SUCCESS                0
#define VALIDATE_PRESETS_PRINTER_NOT_FOUND      1
#define VALIDATE_PRESETS_FILAMENTS_NOT_FOUND    2
#define VALIDATE_PRESETS_MODIFIED_GCODES        3


// define an enum class of vendor type
enum class VendorType {
    Unknown = 0,
    Klipper,
    Marlin,
    Marlin_BBL
};

struct ConnectMachineInfo
{
    std::string filament_info {""};
    std::string filament_type {""};
    // Orca #13265: the vendor the printer reports, for the closest-colour preset match.
    std::string filament_vendor {""};
    std::string nozzle_info {""};
    std::string nozzle_volume_type {""};
    std::string color_info{""};
    std::vector<std::string> multiColors;
    Slic3r::FilamentColorMode colorMode { Slic3r::FilamentColorMode::Segment };
    int index {0};
};

namespace Slic3r {

// Ultra: carrying process (print) settings across a printer switch.
// See docs/superpowers/specs/2026-09-26-print-settings-transfer-design.md.
//
// On a printer switch the process preset is re-matched to the new printer; the previous process
// settings are then applied on top of the matched profile as ordinary modifications, so each one
// shows the orange revert arrow and "discard all" returns to the matched profile exactly.
//   - printer-coupled keys (print_carry_is_printer_coupled) always keep the matched profile's value;
//   - when the nozzle size changes, nozzle-scaled geometry keys (print_carry_is_nozzle_geometry)
//     keep the matched profile's value as well;
//   - per-variant vectors (Bambu per-extruder-variant layout from print_extruder_id/_variant, or the
//     per-flow-mode layout from process_flow_support) are matched entry by entry: same extruder and
//     variant first, then the same variant on any extruder ("standard" = "Direct Drive Standard").
//     Entries without a counterpart (e.g. High Flow when the old printer had only a standard nozzle)
//     keep the matched profile's value; other vectors whose length differs keep the matched value;
//   - a carried value that would leave the process in a state the settings page immediately rewrites
//     (support style not valid for the support type, spiral vase prerequisites, ...) is dropped in
//     favour of the matched profile's value (see s_print_carry_conflicts in PresetBundle.cpp).
//
// Round trip: the carry remembers where its values originally came from (origin_preset) and which
// process preset was used on each printer, so A -> B -> A lands on A's original preset again.
//
// Each printer keeps its own printer-coupled values: the ones the user or the project changed on a printer (prime tower,
// flushing, exclude objects ...) go to no other printer, but are put back, as unsaved changes again, when the same printer
// (or another preset of the same printer, see print_carry_printer_key()) is selected again. They belong to the open project.
struct PrintSettingsCarry
{
    std::string         from_preset;      // print preset name before the switch; empty = nothing to carry
    std::string         from_printer;     // printer preset name before the switch
    std::string         from_printer_model; // its printer_model ("Bambu Lab H2C"); empty = unknown (treated as the same model)
    std::string         origin_preset;    // preset the carried values originally came from (A in A -> B -> C)
    DynamicPrintConfig  config;           // the edited (possibly modified) print config before the switch
    std::vector<double> nozzle_diameters; // nozzle_diameter of the (edited) printer before the switch
    std::string         from_printer_key; // print_carry_printer_key() of the (edited) printer before the switch
    DynamicPrintConfig  own_values;       // the printer-coupled values changed on that printer, which stay with it
};

// Key belongs to the machine / firmware / preset identity rather than to how the part is printed.
bool print_carry_is_printer_coupled(const std::string &key);
// A printer-coupled value that is put back when its printer is selected again: every printer-coupled key but the ones that
// say which printers the preset belongs to, the layout of its per-nozzle values and the calibration's internal switch.
bool print_carry_returns_with_printer(const std::string &key);
// Key scales with the nozzle diameter (line widths, layer heights, Z gaps).
bool print_carry_is_nozzle_geometry(const std::string &key);
// Owner decision 2026-11-05 (#854): accelerations and travel speed / jerk belong to the printer model. Every key ending
// in "_acceleration" (per-variant arrays and initial_layer_travel_acceleration included), travel_speed, travel_speed_z,
// initial_layer_travel_speed, travel_jerk and first_layer_travel_jerk keep the matched profile's value when the printer
// model changes; within one model (another nozzle size) they still carry.
bool print_carry_is_motion_key(const std::string &key);
// Every nozzle of both printers has the same diameter (within 1e-6). Empty lists never match.
bool print_carry_same_nozzle_size(const std::vector<double> &old_nozzles, const std::vector<double> &new_nozzles);
// Apply src onto dst following the rules above. Returns the keys whose value in dst changed.
// printer (optional) is the new printer's config, for printer limits (max_layer_height).
// kept (optional) receives, for every key whose carried value differs but was NOT (fully) applied,
// the reason why the matched profile's value was kept.
std::vector<std::string> carry_print_settings(DynamicPrintConfig &dst, const DynamicPrintConfig &src, bool same_nozzle_size,
                                              const DynamicPrintConfig *printer = nullptr,
                                              std::map<std::string, std::string> *kept = nullptr,
                                              bool same_printer_model = true);

// Auto-enable newly added printer variants of a filament the user already ticked on (see the
// comment above PresetBundle::load_installed_filaments's use of this). Pulled out as a small pure
// function so the decision can be unit tested without touching the GUI, AppConfig, or the on-disk
// preset bundle.
struct FilamentVariantCandidate
{
    // Full preset name, e.g. "Panchroma CoPE @BBL H2D".
    std::string name;
    // Grouping key the filament-selection guide (WebGuideDialog / resources/web/guide/22,23)
    // uses to decide whether the whole group is shown as ticked: vendor id + the preset's alias
    // (or its name up to " @" when no explicit alias was set - see PresetBundle::load_system_presets_from_json).
    // Vendor id is included so same-named aliases from different vendors (e.g. two "Generic PLA")
    // never collide.
    std::string group_key;
    // Only system presets are considered; user presets are never auto-enabled and never used to
    // decide a group is "enabled".
    bool        is_system = false;
    // True if this preset is compatible with at least one currently installed/visible FFF printer preset.
    bool        compatible_with_installed_printer = false;
};

// Returns the full names, from `candidates`, that should be newly added to AppConfig's
// SECTION_FILAMENTS: for every system preset not already in `already_enabled_names`, enable it if
// another system preset sharing its group_key is already enabled AND the preset itself is
// compatible with at least one installed printer. A group the user fully unticked (no member
// enabled) stays untouched. Order of the result is unspecified.
std::vector<std::string> filaments_to_auto_enable(
    const std::vector<FilamentVariantCandidate> &candidates,
    const std::set<std::string>                 &already_enabled_names);

// Bundle of Print + Filament + Printer presets.
class PresetBundle
{
public:
    PresetBundle();
    PresetBundle(const PresetBundle &rhs);
    PresetBundle& operator=(const PresetBundle &rhs);

    // Remove all the presets but the "-- default --".
    // Optionally remove all the files referenced by the presets from the user profile directory.
    void            reset(bool delete_files);

    void            setup_directories();
    void            copy_files(const std::string& from);

    struct PresetPreferences {
        std::string printer_model_id;// name of a preferred printer model
        std::string printer_variant; // name of a preferred printer variant
        std::string filament;        // name of a preferred filament preset
        std::string sla_material;    // name of a preferred sla_material preset
    };

    // Progress hook for the long, blocking preset load. Preset loading is one uninterrupted
    // stretch of work (seconds, on a full profile set) with no event loop in sight, so the GUI
    // hands us a callback here and the loaders call it often enough that the caller can keep a
    // splash animation moving. Optional: null by default, and every call site checks before
    // invoking, so the non-GUI users of PresetBundle (tests, CLI, the profile validator) are
    // unaffected. Called once per preset file / per vendor JSON, on the loading thread; the
    // callback must be cheap and must not touch the bundle.
    using ProgressCallback = std::function<void()>;
    void set_progress_callback(ProgressCallback cb);
    void notify_progress() const { if (m_progress_callback) m_progress_callback(); }

    // How the system-preset load runs. By default these follow the environment, read once:
    // ORCA_PRESET_LOAD_SEQUENTIAL=1 loads one vendor and one file at a time (and writes no parse
    // cache), ORCA_PRESET_CACHE=0 turns the per-vendor CBOR parse cache off. The overrides exist so
    // a test or benchmark can compare the modes inside one process; std::nullopt goes back to the
    // environment. Set them between loads, never while one is running.
    static void set_sequential_load_override(std::optional<bool> sequential);
    static void set_parse_cache_override(std::optional<bool> enabled);
    static bool sequential_load();
    static bool parse_cache_enabled();

    // Load ini files of all types (print, filament, printer) from Slic3r::data_dir() / presets.
    // Load selections (current print, current filaments, current printer) from config.ini
    // select preferred presets, if any exist
    PresetsConfigSubstitutions load_presets(AppConfig &config, ForwardCompatibilitySubstitutionRule rule,
                                            const PresetPreferences& preferred_selection = PresetPreferences());

    // Load selections (current print, current filaments, current printer) from config.ini
    // This is done just once on application start up.
    //BBS: change it to public
    void     load_selections(AppConfig &config, const PresetPreferences& preferred_selection = PresetPreferences());

    // BBS Load user presets
    PresetsConfigSubstitutions load_user_presets(std::string user, ForwardCompatibilitySubstitutionRule rule);
    // Printer G-code sync (PresetGcodeSync.hpp): the shipped-text history load_user_presets() uses
    // (nullptr: GcodeSync::History::app()), whether clean merges are applied at load (preference
    // "gcode_sync_auto_apply", read by load_presets()), and what the last load changed in memory.
    const GcodeSync::History*         gcode_history               = nullptr;
    bool                              gcode_sync_auto_apply_clean = false;
    // The app config's "gcode_sync" section ("<printer>|<key>" -> "keep:<hash>" ...), read by load_presets().
    std::map<std::string, std::string> gcode_sync_marks;
    std::vector<GcodeSync::LoadEvent> gcode_sync_events; // printers' and (PR 3, LoadEvent::filament) filaments'
    std::vector<GcodeSync::LoadEvent> filament_gcode_sync_events; // the filaments' alone, until the printers are loaded
    PresetsConfigSubstitutions load_user_presets(AppConfig &config, std::map<std::string, std::map<std::string, std::string>>& my_presets, ForwardCompatibilitySubstitutionRule rule);
    // What import_presets() left out besides the presets the user chose not to overwrite.
    struct PresetImportReport
    {
        std::vector<std::string> bad_version;    // files whose "version" cannot be read
        std::vector<std::string> missing_parent; // presets whose "inherits" names a preset not found
    };
    PresetsConfigSubstitutions import_presets(std::vector<std::string> &files, std::function<int(std::string const &)> override_confirm, ForwardCompatibilitySubstitutionRule rule,
                                              PresetImportReport *report = nullptr);
    enum class PresetImportSkip { None, BadVersion, MissingParent };
    bool                       import_json_presets(PresetsConfigSubstitutions &            substitutions,
                                                   std::string &                           file,
                                                   std::function<int(std::string const &)> override_confirm,
                                                   ForwardCompatibilitySubstitutionRule    rule,
                                                   int &                                   overwrite,
                                                   std::vector<std::string> &              result,
                                                   PresetImportSkip *skipped = nullptr);
    void save_user_presets(AppConfig& config, std::vector<std::string>& need_to_delete_list);
    void remove_users_preset(AppConfig &config, std::map<std::string, std::map<std::string, std::string>> * my_presets = nullptr);
    void update_user_presets_directory(const std::string preset_folder);
    void remove_user_presets_directory(const std::string preset_folder);
    void update_system_preset_setting_ids(std::map<std::string, std::map<std::string, std::string>>& system_presets);

    //BBS: add API to get previous machine
    int validate_presets(const std::string &file_name, DynamicPrintConfig& config, std::set<std::string>& different_gcodes);

    //BBS: add function to generate differed preset for save
    //the pointer should be freed by the caller
    Preset* get_preset_differed_for_save(Preset& preset);
    int get_differed_values_to_update(Preset& preset, std::map<std::string, std::string>& key_values);

    //BBS: get vendor's current version
    Semver get_vendor_profile_version(std::string vendor_name);

    // Orca: get vendor type
    VendorType get_current_vendor_type();
    // Vendor related handy functions
    bool is_bbl_vendor() { return get_current_vendor_type() == VendorType::Marlin_BBL; }
    // Whether using bbl network for print upload
    bool use_bbl_network();
    // Whether using bbl's device tab
    bool use_bbl_device_tab();

    // Ultra: last print profile the user worked with, keyed by layer_height_key();
    // consulted by update_compatible() when the active print preset turns incompatible.
    std::map<std::string, std::string> preferred_print_profiles_by_height;
    static std::string layer_height_key(double layer_height);

    // Ultra: snapshot of the current process settings and printer nozzles, taken by the GUI right
    // before it switches printers (Tab::select_preset). Not used by project load, CLI or startup.
    PrintSettingsCarry capture_print_settings_carry() const;
    // Before applying: if the preset the carried values came from (carry.origin_preset), or else
    // the process preset last used on the new printer, is compatible with the new printer, select
    // it instead of the auto-matched (or remembered) one. Returns true when the selection changed.
    bool select_print_carry_target(const PrintSettingsCarry &carry);
    // Apply a snapshot onto the edited print preset once the new printer and its process preset are
    // selected. Returns the keys that changed (now dirty / revertable); see carry_print_settings().
    // The printer's own values (PrintSettingsCarry::own_values) from when it was last left are among them.
    std::vector<std::string> apply_print_settings_carry(const PrintSettingsCarry &carry,
                                                        std::map<std::string, std::string> *kept = nullptr);
    // What makes two printer presets the same printer for its own values: the printer model and the diameter of every
    // nozzle, so a user's copy of a printer counts as that printer. The generic printers ("Generic Klipper Printer") stand
    // for any machine, so there, and without a model, it is the preset name.
    std::string print_carry_printer_key(const Preset &printer) const;

private:
    // Printer-coupled process values changed on a printer of the open project, by print_carry_printer_key().
    std::map<std::string, DynamicPrintConfig> m_print_carry_own_values;
    // Round-trip memory of the settings carry (this session only, see select_print_carry_target()).
    std::map<std::string, std::string> m_print_carry_last_by_printer; // printer preset -> process preset used on it
    std::string                        m_print_carry_origin;          // origin of the values currently carried ...
    std::string                        m_print_carry_applied_onto;    // ... onto this process preset
    // Carried values the last carry had to drop for a settings conflict on this printer (and the
    // matched values it kept instead). The next switch offers them again, so a round trip returns them.
    DynamicPrintConfig                 m_print_carry_deferred;
    DynamicPrintConfig                 m_print_carry_deferred_placed;
public:

    bool backup_user_folder() const;
    // Writes the user preset folder into a zip archive at zip_path, its entries under "user/".
    bool backup_user_folder_to_zip(const std::string &zip_path) const;

    // User filament presets made against an older release that no longer show on printers their parent
    // listed then (resources/info/legacy_compatible_printers.json). (OrcaSlicer #16367.)
    std::vector<LegacyUserFilamentPreset> legacy_user_filament_presets();
    // Backs up the user preset folder into a zip in data_dir(), then writes each preset's printers into its file
    // under one hold of the user presets lock. Nothing is written when the backup failed (backup empty) or the
    // lock could not be taken (locked false); otherwise failed names the presets whose files could not be written.
    struct LegacyUserFilamentPresetMigration {
        bool                     locked{false};
        std::string              backup;
        std::vector<std::string> failed;
    };
    LegacyUserFilamentPresetMigration migrate_legacy_user_filament_presets(const std::vector<LegacyUserFilamentPreset> &legacy_presets);

    //BBS: project embedded preset logic
    PresetsConfigSubstitutions load_project_embedded_presets(std::vector<Preset*> project_presets, ForwardCompatibilitySubstitutionRule substitution_rule);
    std::vector<Preset*> get_current_project_embedded_presets();
    void reset_project_embedded_presets();

    // What importing a file's settings replaces, so that an import which fails part-way, or whose
    // file is then rejected, can be undone without copying every preset.
    struct Selection
    {
        struct Collection
        {
            std::string        selected;
            DynamicPrintConfig edited;
            // The baseline saved_is_dirty() compares against, which feeds the project dirty state.
            DynamicPrintConfig saved;
            // By index: an import only inserts project-embedded presets, which a restore drops first.
            std::vector<bool>  visible;
        };
        Collection               prints, filaments, printers;
        std::vector<std::string> filament_presets;
        DynamicPrintConfig       project_config;
        // Edge: mixed (virtual) filaments live on MixedFilamentManager, not a filament_is_mixed array.
        MixedFilamentManager     mixed_filaments;
    };
    // Nothing while project-embedded presets exist: a restore drops them, which would lose a loaded project's presets.
    std::optional<Selection> selection() const;
    void                     restore_selection(const Selection &selection);

    // Project strip P4 (one live Plater per open project): the presets are app-global, so each project's choice is kept
    // aside while another project is shown and put back when it is shown again. Unlike Selection it keeps the project's
    // embedded presets (and puts them back), and its edits ride with it: they come back as that project's unsaved changes.
    struct ProjectPresetState
    {
        struct Collection
        {
            std::string        selected;
            DynamicPrintConfig edited; // what the tab shows, edits included
            DynamicPrintConfig saved;  // the baseline the project dirty state compares against
            DynamicPrintConfig preset; // the selected preset as it was saved when captured
        };
        bool                     valid{ false };
        Collection               prints, filaments, printers;
        std::vector<std::string> filament_presets;
        DynamicPrintConfig       project_config;
        MixedFilamentManager     mixed_filaments;
        std::vector<Preset>      embedded; // the project's own presets (3MF embedded), full copies
        // What the project slices with (full_config()) when captured: after a switch, a key that differs from this is
        // what made its slice invalid (diagnostics).
        DynamicPrintConfig       full;
        // The values the project set on the printers it is not on now (PrintSettingsCarry::own_values).
        std::map<std::string, DynamicPrintConfig> printer_own_values;
    };
    // with_full_config: also what the project slices with (ProjectPresetState::full), for the switch's diagnostics. It
    // needs a complete bundle (printer, filament for every slot).
    ProjectPresetState capture_project_presets(bool with_full_config = false) const;
    // True when the bundle holds exactly that state already (the switch then skips the preset refresh).
    bool               project_presets_current(const ProjectPresetState &state) const;
    // Puts a captured state back. A preset that was deleted meanwhile cannot be selected again: its edited values are put
    // on what is selected instead and the name is returned in `missing`. A preset that was saved meanwhile is the new
    // saved one, the project's values show as its unsaved changes where they differ.
    void               restore_project_presets(const ProjectPresetState &state, std::vector<std::string> *missing = nullptr);

    // Edge: any project-embedded preset loaded (print, filament or printer)?
    bool has_project_embedded_presets() const;
    // Ultra: the project presets in use (printer, process, filament slots) that `printer_name`
    // cannot use, i.e. that switching to that printer would deselect and hide. Filament presets
    // the loader made up for a slot that matched no preset ("<name>(<file>.3mf)") do not count.
    std::vector<std::string> project_presets_lost_on_printer(const std::string &printer_name) const;

    //BBS: find printer model
    std::string get_texture_for_printer_model(std::string model_name);
    std::string get_stl_model_for_printer_model(std::string model_name);
    std::string get_hotend_model_for_printer_model(std::string model_name);

    // Export selections (current print, current filaments, current printer) into config.ini
    void            export_selections(AppConfig &config);

    // While one lives, export_selections() writes nothing, so a selection only shown for a while (the
    // settings of a G-code being previewed) is not remembered as the user's. It also covers the
    // exports the GUI makes on its own while refreshing.
    class SelectionExportBlocker
    {
    public:
        explicit SelectionExportBlocker(PresetBundle &bundle) : m_bundle(bundle) { ++m_bundle.m_selection_export_blockers; }
        ~SelectionExportBlocker() { --m_bundle.m_selection_export_blockers; }
        SelectionExportBlocker(const SelectionExportBlocker &) = delete;
        SelectionExportBlocker &operator=(const SelectionExportBlocker &) = delete;

    private:
        PresetBundle &m_bundle;
    };

    // BBS
    void            set_num_filaments(unsigned int n, std::string new_col = "");
    void            set_num_filaments(unsigned int n, std::vector<std::string> new_colors);
    void            update_num_filaments(unsigned int to_del_filament_id);
    // Physical slot count. filament_colour is the source of truth; mixed_filament_definitions
    // and a topped-up filament_presets list must not invent extra slots (Orca #15728 adapt).
    size_t          num_physical_filaments() const;
    // A slot of the last sync_ams_list() whose own filament has no preset here: what it got in its place.
    struct AmsStandIn {
        std::string slot;                 // "A3", "HT-A"
        std::string filament_type;        // as the AMS reports it, may be empty
        std::string preset;
        bool        same_material = true; // false: nothing of the slot's material was found
    };
    // Which slots of filament_ams_list changed since the last sync, and which filament of the project each one was
    // then. `last_sync` is what ams_sync_record() gave after that sync. `resync`: every slot counts as changed.
    // Call before sync_ams_list().
    void         mark_ams_changes(const std::string &last_sync, bool resync);
    // The slots of filament_ams_list as saved after a sync: "slot key:filament id", comma separated.
    std::string  ams_sync_record() const;
    unsigned int sync_ams_list(unsigned int & unknowns, std::vector<AmsStandIn> *stand_ins = nullptr);
    // The filament a Bambu printer means by an id it reports (an AMS slot's tray_info_idx, a flow dynamics record).
    // EdgeSlicer 2.x sent a preset's setting_id (GFSA00) where the filament's own id (GFA00) belongs, so slots and
    // records set with those versions still carry one. Any other id comes back as it is.
    std::string bambu_filament_id(const std::string &id) const;
    //BBS: check whether this is the only edited filament
    bool is_the_only_edited_filament(unsigned int filament_index);

    std::vector<FilamentVolumeType> get_filament_volume_types() const;
    void                            set_filament_volume_types(const std::vector<FilamentVolumeType> &types);

    // Orca: update selected filament and print
    void           update_selections(AppConfig &config);

    // Edge: the flush multiplier is per printer. The app config's per-printer "flush_multiplier" (written by the
    // Flushing volumes dialog) wins; otherwise the printer preset's printer_flush_multiplier; otherwise 1.0.
    // The old app-wide "flush_multiplier" ([app] section, Orca default 0.3) is not read any more.
    static constexpr const char *FLUSH_MULTIPLIER_PRINTER_SETTING = "flush_multiplier";
    static double resolve_flush_multiplier(const std::string &saved_per_printer, const ConfigOption *printer_value);
    // The selected printer's multiplier, as above.
    double         printer_flush_multiplier(const AppConfig &config) const;
    // Sets project_config's flush_multiplier to printer_flush_multiplier(config).
    void           apply_printer_flush_multiplier(const AppConfig &config);
    // Keeps a multiplier the user chose for the selected printer; a value equal to the printer preset's drops the
    // saved change, so a later vendor update of printer_flush_multiplier still reaches this printer.
    void           store_printer_flush_multiplier(AppConfig &config, double multiplier) const;
    void set_calibrate_printer(std::string name);

    void set_is_validation_mode(bool mode) { validation_mode = mode; }
    void set_vendor_to_validate(std::string vendor) { vendor_to_validate = vendor; }

    std::set<std::string> get_printer_names_by_printer_type_and_nozzle(const std::string &printer_type, std::string nozzle_diameter_str);
    bool                  check_filament_temp_equation_by_printer_type_and_nozzle_for_mas_tray(const std::string &printer_type,
                                                                                               std::string &      nozzle_diameter_str,
                                                                                               std::string &      setting_id,
                                                                                               std::string &      tag_uid,
                                                                                               std::string &      nozzle_temp_min,
                                                                                               std::string &      nozzle_temp_max,
                                                                                               std::string &      preset_setting_id);

    Preset *                    get_similar_printer_preset(std::string printer_model, std::string printer_variant);
    // OrcaSlicer #17659: the variant a printer preset stands for where a nozzle is picked: its printer_variant, or its nozzle
    // diameter when it is a user preset that changed the nozzle and kept the variant of the preset it is based on.
    static std::string          printer_preset_variant(const Preset &preset);
    // OrcaSlicer #17659: the preset of the selected printer's variant `printer_variant` a pick of the nozzle switches to.
    Preset *                    get_printer_preset_of_variant(const std::string &printer_variant);

    PresetCollection            prints;
    PresetCollection            sla_prints;
    PresetCollection            filaments;
    PresetCollection            sla_materials;
	PresetCollection& 			materials(PrinterTechnology pt)       { return pt == ptFFF ? this->filaments : this->sla_materials; }
	const PresetCollection& 	materials(PrinterTechnology pt) const { return pt == ptFFF ? this->filaments : this->sla_materials; }
    PrinterPresetCollection     printers;
    PhysicalPrinterCollection   physical_printers;
    // Filament preset names for a multi-extruder or multi-material print.
    // extruders.size() should be the same as printers.get_edited_preset().config.nozzle_diameter.size()
    std::vector<std::string>    filament_presets;
    // BBS: ams
    std::map<int, DynamicPrintConfig> filament_ams_list;
    std::vector<std::vector<std::string>> ams_multi_color_filment;

    // Mixed (virtual) filaments for layer-based colour mixing.
    MixedFilamentManager        mixed_filaments;

    // Snapmaker
    std::map<int, std::pair<std::string, std::string>> machine_filaments;
    std::vector<ConnectMachineInfo>                    m_connect_machine_info_list;

    // Calibrate
    Preset const * calibrate_printer = nullptr;
    std::set<Preset const *> calibrate_filaments;

    // The project configuration values are kept separated from the print/filament/printer preset,
    // they are being serialized / deserialized from / to the .amf, .3mf, .config, .gcode,
    // and they are being used by slicing core.
    DynamicPrintConfig          project_config;

    // There will be an entry for each system profile loaded,
    // and the system profiles will point to the VendorProfile instances owned by PresetBundle::vendors.
    VendorMap                   vendors;

    // Orca: for OrcaFilamentLibrary
    std::map<std::string, DynamicPrintConfig> m_config_maps;
    std::map<std::string, std::string> m_filament_id_maps;

        struct ObsoletePresets
    {
        std::vector<std::string> prints;
        std::vector<std::string> sla_prints;
        std::vector<std::string> filaments;
        std::vector<std::string> sla_materials;
        std::vector<std::string> printers;
    };
    ObsoletePresets             obsolete_presets;

    bool                        has_defauls_only() const
        { return prints.has_defaults_only() && filaments.has_defaults_only() && printers.has_defaults_only(); }

    DynamicPrintConfig          full_config() const;
    // Chip-scope fix (owner hand test 2026-11-04): full_config() with the per-nozzle values filled for a plate's own filament
    // map (a manual grouping, the dual-nozzle confirm, the L / R pins) instead of the project's global one, which is the last
    // sliced map and can be stale. The slicing config of a plate with such a map (BackgroundSlicingProcess::apply). An empty
    // map or an SLA printer: full_config().
    DynamicPrintConfig          full_config_for_filament_map(const std::vector<int> &filament_map) const;
    // The sides a plate's filaments were set to by hand (filament_map_from_hand_set_sides(): the filaments' own Left / Right
    // settings, then `plate_map`, the plate's manual map), on Bambu's two-extruder machines. Empty on any other printer and
    // when nothing was set by hand.
    std::vector<int>            hand_set_filament_sides(const std::vector<int> &plate_map) const;
    // full_config() with those sides as its manual filament map: what the menus and notes ask which nozzle a filament prints on.
    // The project's own map is the last sliced one and may still have the filament on the other side.
    DynamicPrintConfig          full_config_for_hand_set_sides(const std::vector<int> &plate_map) const;
    // full_config() with the some "useless" config removed.
    DynamicPrintConfig          full_config_secure() const;

    // Load user configuration and store it into the user profiles.
    // This method is called by the configuration wizard.
    void                        load_config_from_wizard(const std::string &name, DynamicPrintConfig config, Semver file_version, bool is_custom_defined = false)
        { this->load_config_file_config(name, false, std::move(config), file_version, true, is_custom_defined); }

    // Load configuration that comes from a model file containing configuration, such as 3MF et al.
    // This method is called by the Plater.
    // `file_keys`: the keys the file itself holds, when `config` was filled up with defaults first (Plater::load_files).
    void                        load_config_model(const std::string &name, DynamicPrintConfig config, Semver file_version = Semver(),
                                                  const t_config_option_keys *file_keys = nullptr)
        { this->load_config_file_config(name, true, std::move(config), file_version, false, false, file_keys); }

    // Project values the last load_config_model() put back to the system preset's (see
    // ExternalPresetResetPolicy): one entry per preset that lost some, empty when nothing was lost.
    struct ProjectValueReset
    {
        Preset::Type             type = Preset::TYPE_INVALID;
        int                      filament_slot = -1; // 0-based slot for a filament, -1 otherwise
        std::string              preset_name;        // the preset the project opened on
        std::vector<std::string> keys;
    };
    const std::vector<ProjectValueReset> &project_value_resets() const { return m_project_value_resets; }
    // "Keep project values": open the last project's settings again, keeping every value it holds (the presets come up
    // modified). It reloads the project's settings as they were opened, so it is refused (false) once the printer has
    // changed since, and when there is nothing to keep.
    bool                        can_keep_project_values() const;
    // The printer the project opened on (Keep selects it again), empty when there is nothing to keep.
    std::string                 project_values_printer() const { return m_last_project_load ? m_last_project_load->project_printer : std::string(); }
    bool                        keep_project_values();
    // The app itself moved the project to another printer right after opening it ("keep printer on open"): Keep may
    // still bring the project's printer and values back.
    void                        project_values_follow_printer_switch()
        { if (m_last_project_load) m_last_project_load->printer = this->printers.get_selected_preset_name(); }
    // The project is saved or replaced: nothing to keep any more.
    void                        forget_project_value_resets() { m_project_value_resets.clear(); m_last_project_load.reset(); }
    // H2C flush fix PR 2: the last load_config_model() found a damaged flush_volumes_matrix (normalize_loaded_flush_matrix):
    // the GUI recalculates it from the filament colours and says so, then clears this.
    bool                        flush_matrix_needs_recalc() const { return m_flush_matrix_needs_recalc; }
    void                        clear_flush_matrix_needs_recalc() { m_flush_matrix_needs_recalc = false; }
    // The vendor profile versions the current presets are based on, "<vendor id>=<version>", written into a
    // project as "profile_vendor_versions": on open, presets of a vendor whose installed version still matches keep
    // the project's values.
    std::vector<std::string>    project_vendor_versions() const;

    // Load an external config file containing the print, filament and printer presets.
    // Instead of a config file, a G-code may be loaded containing the full set of parameters.
    // In the future the configuration will likely be read from an AMF file as well.
    // If the file is loaded successfully, its print / filament / printer profiles will be activated.
    ConfigSubstitutions         load_config_file(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule);

    // The settings an OrcaSlicer / EdgeSlicer G-code was sliced with, from its config block, ready for load_config_model().
    // Throws when the file carries no such block (another slicer, or the block was left out).
    // Runs untrusted_config_filter on the result, as load_config_file() does for a G-code.
    DynamicPrintConfig          config_from_gcode(const std::string &path, ForwardCompatibilitySubstitutionRule compatibility_rule,
                                                  ConfigSubstitutions &substitutions) const;

    // Ultra: called with every config read from a file the user imports - preset JSON files and
    // bundles (import_presets) and the config block of a G-code file (load_config_file) - before it
    // becomes a preset. source names the file. The GUI uses it to strip post-processing scripts and
    // similar settings the user did not write themselves (see UntrustedInput.hpp); project 3MFs go
    // through the same check in Plater. Empty = no filter (CLI, tests).
    std::function<void(const std::string &source, DynamicPrintConfig &config)> untrusted_config_filter;

    // Load a config bundle file, into presets and store the loaded presets into separate files
    // of the local configuration directory.
    // Load settings into the provided settings instance.
    // Activate the presets stored in the config bundle.
    // Returns the number of presets loaded successfully.
    enum LoadConfigBundleAttribute {
        // Save the profiles, which have been loaded.
        SaveImported,
        // Delete all old config profiles before loading.
        ResetUserProfile,
        // Load a system config bundle.
        LoadSystem,
        LoadVendorOnly,
        LoadFilamentOnly,
    };
    using LoadConfigBundleAttributes = enum_bitmask<LoadConfigBundleAttribute>;
    // Load the config bundle based on the flags.
    // Don't do any config substitutions when loading a system profile, perform and report substitutions otherwise.
    /*std::pair<PresetsConfigSubstitutions, size_t> load_configbundle(
        const std::string &path, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule);*/
    //Orca: load config bundle from json, pass the base bundle to support cross vendor inheritance
    std::pair<PresetsConfigSubstitutions, size_t> load_vendor_configs_from_json(
        const std::string &path, const std::string &vendor_name, LoadConfigBundleAttributes flags, ForwardCompatibilitySubstitutionRule compatibility_rule, const PresetBundle* base_bundle = nullptr);

    // Edge, agent test mode (owner D2, 2026-12-18): the printer preset keys that hold an address, a URL, a credential,
    // a file on this computer or what names one printer: print_host, print_host_webui, printhost_apikey,
    // printhost_user, printhost_password, printhost_cafile, printhost_port, flashforge_serial_number
    // (printer_identity_keys(), PrintConfig.hpp). Kept: host_type,
    // printhost_authorization_type, printhost_ssl_ignore_revoke, bbl_use_printhost (a kind, a switch: no destination).
    static const std::vector<std::string>& printer_host_address_keys();
    // Empties those keys in every loaded system printer preset (their configs are resolved, so a value a preset got
    // from its parent goes too). load_system_presets_from_json calls it when agent test mode is on, before user
    // presets load: a user preset inheriting a system printer then inherits the blanks, and keeps only a host it sets
    // itself. The files under <datadir>/system and the app's resources are not touched; every load does it again.
    // Returns how many values it emptied.
    size_t blank_system_printer_hosts();

    // Export a config bundle file containing all the presets and the names of the active presets.
    //void                        export_configbundle(const std::string &path, bool export_system_settings = false, bool export_physical_printers = false);
    //BBS: add a function to export current configbundle as default
    //void export_current_configbundle(const std::string &path);
    //BBS: add a function to export system presets for cloud-slicer
    //void export_system_configs(const std::string &path);
    std::vector<std::string> export_current_configs(const std::string &path, std::function<int(std::string const &)> override_confirm,
        bool include_modify, bool export_system_settings = false);

    // Enable / disable the "- default -" preset.
    void                        set_default_suppressed(bool default_suppressed);

    // Set the filament preset name. As the name could come from the UI selection box,
    // an optional "(modified)" suffix will be removed from the filament name.
    void                        set_filament_preset(size_t idx, const std::string &name);

    // Read out the number of extruders from an active printer preset,
    // update size and content of filament_presets.
    void                        update_multi_material_filament_presets(size_t to_delete_filament_id = size_t(-1),
                                                                       size_t old_num_filaments = size_t(-1));
    // Rebuild old->new virtual filament mapping after mixed-row enable/delete
    // changes when the physical filament count itself did not change.
    void                        update_mixed_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                                               size_t old_num_filaments,
                                                               size_t new_num_filaments,
                                                               size_t deleted_mixed_idx = size_t(-1),
                                                               const std::vector<unsigned int> &kept_physical_ids = {});
    // Mapping generated during the latest filament count change.
    // Index is old 1-based filament ID, value is new 1-based filament ID (0 = removed).
    const std::vector<unsigned int>& last_filament_id_remap() const { return m_last_filament_id_remap; }
    
    // Build custom remap for mixed filament merge operations
    // This is used when merging a mixed filament into another filament (physical or mixed)
    void build_merge_filament_remap(size_t from_id, size_t to_id, size_t total_filaments)
    {
        m_last_filament_id_remap.assign(total_filaments + 1, 0);
        for (size_t i = 0; i <= total_filaments; ++i) {
            if (i == from_id + 1) {
                // When from_id < to_id, the target also shifts down by 1 after
                // source removal, so its new 1-based ID is `to_id` (not to_id+1).
                if (from_id < to_id)
                    m_last_filament_id_remap[i] = (unsigned int)(to_id);
                else
                    m_last_filament_id_remap[i] = (unsigned int)(to_id + 1);
            } else if (i > from_id + 1) {
                m_last_filament_id_remap[i] = (unsigned int)(i - 1);  // Shift down IDs after deleted one
            } else {
                m_last_filament_id_remap[i] = (unsigned int)i;  // Keep unchanged
            }
        }
    }
    
    // Build custom remap for physical to mixed filament merge operations
    // This accounts for virtual ID changes when a physical filament is deleted
    // AND accounts for mixed filaments that depend on the physical filament being deleted
    // num_physical: number of physical filaments before deletion
    void build_merge_filament_remap(size_t from_id, size_t to_id, size_t total_filaments, size_t num_physical)
    {
        m_last_filament_id_remap.assign(total_filaments + 1, 0);
        
        // First, identify which mixed filaments will be deleted (those that depend on from_id)
        std::set<size_t> deleted_mixed_indices;
        unsigned int from_1based = (unsigned int)(from_id + 1);

        std::vector<size_t> dependent = mixed_filaments.mixed_filaments_using_physical(from_1based);
        size_t visible = 0;
        const auto& mfs_ref = mixed_filaments.mixed_filaments();
        for (size_t k = 0; k < mfs_ref.size(); ++k) {
            if (!mfs_ref[k].enabled || mfs_ref[k].deleted) continue;
            if (std::find(dependent.begin(), dependent.end(), k) != dependent.end())
                deleted_mixed_indices.insert(num_physical + visible);
            ++visible;
        }
        
        for (size_t i = 0; i <= total_filaments; ++i) {
            if (i == from_id + 1) {
                // Source physical filament maps to target mixed filament
                // The target's new virtual ID after deletion: new_num_physical + adjusted_mixed_idx
                size_t target_old_virtual_id = to_id;  // 0-based
                size_t target_old_mixed_idx = target_old_virtual_id - num_physical;
                size_t new_num_physical = num_physical - 1;
                // Subtract deleted mixed filaments that appear before the target
                size_t deleted_before_target = 0;
                for (size_t vid : deleted_mixed_indices)
                    if (vid < target_old_virtual_id) ++deleted_before_target;
                size_t target_new_virtual_id = new_num_physical + target_old_mixed_idx - deleted_before_target;
                m_last_filament_id_remap[i] = (unsigned int)(target_new_virtual_id + 1);  // Convert to 1-based
            } else if (i > from_id + 1 && i <= num_physical) {
                // Subsequent physical filaments shift down by 1
                m_last_filament_id_remap[i] = (unsigned int)(i - 1);
            } else if (i > num_physical) {
                // Mixed filament indices will change (because num_physical decreases)
                size_t old_virtual_id = i - 1;
                size_t old_mixed_idx = old_virtual_id - num_physical;
                
                // Check if this mixed filament will be deleted
                if (deleted_mixed_indices.find(old_virtual_id) != deleted_mixed_indices.end()) {
                    // This mixed filament will be deleted, map to 0 (invalid)
                    m_last_filament_id_remap[i] = 0;
                } else {
                    // This mixed filament will be kept, calculate its new virtual ID.
                    // Subtract deleted mixed filaments that appear before this one.
                    size_t new_num_physical = num_physical - 1;
                    size_t deleted_before = 0;
                    for (size_t vid : deleted_mixed_indices)
                        if (vid < old_virtual_id) ++deleted_before;
                    size_t new_virtual_id = new_num_physical + old_mixed_idx - deleted_before;
                    m_last_filament_id_remap[i] = (unsigned int)(new_virtual_id + 1);  // Convert to 1-based
                }
            } else {
                // Physical filaments before source remain unchanged
                m_last_filament_id_remap[i] = (unsigned int)i;
            }
        }
    }
    
    // Set custom remap table directly
    void set_filament_id_remap(const std::vector<unsigned int>& remap)
    {
        m_last_filament_id_remap = remap;
    }
    
    std::vector<unsigned int> consume_last_filament_id_remap()
    {
        std::vector<unsigned int> out = std::move(m_last_filament_id_remap);
        m_last_filament_id_remap.clear();
        return out;
    }

    // Update the is_compatible flag of all print and filament presets depending on whether they are marked
    // as compatible with the currently selected printer (and print in case of filament presets).
    // Also updates the is_visible flag of each preset.
    // If select_other_if_incompatible is true, then the print or filament preset is switched to some compatible
    // preset if the current print or filament preset is not compatible.
    void                        update_compatible(PresetSelectCompatibleType select_other_print_if_incompatible, PresetSelectCompatibleType select_other_filament_if_incompatible);
    void                        update_compatible(PresetSelectCompatibleType select_other_if_incompatible) { this->update_compatible(select_other_if_incompatible, select_other_if_incompatible); }

    // Set the is_visible flag for printer vendors, printer models and printer variants
    // based on the user configuration.
    // If the "vendor" section is missing, enable all models and variants of the particular vendor.
    // Also merges newly shipped nozzle variants into app config when the model was already enabled (no wizard needed).
    void                        load_installed_printers(AppConfig &config);

    // If the user already enabled a printer model (any nozzle variant in app config), enable every variant
    // currently defined in the vendor profile. Called from load_installed_printers; exposed for rare direct use.
    void                        install_missing_variants_for_enabled_models(AppConfig &config);

    // Set the is_visible flag of the system process presets from the app config: hidden when listed in
    // AppConfig::SECTION_HIDDEN_PROCESSES (the Process manager's "Enabled" column), shown otherwise.
    void                        load_installed_prints(const AppConfig &config);
    // The preset managers apply an "Enabled" change at once: the filament and process visibility is read
    // again from the app config ([filaments], the hidden process presets) without reloading anything from
    // disk, so unsaved edits stay. Selections are not changed.
    void                        refresh_enabled_presets(AppConfig &config);

    const std::string&          get_preset_name_by_alias(const Preset::Type& preset_type, const std::string& alias) const;

    const int                   get_required_hrc_by_filament_type(const std::string& filament_type) const;
    // Save current preset of a provided type under a new name. If the name is different from the old one,
    // Unselected option would be reverted to the beginning values
    //BBS: add project embedded preset logic
    void                        save_changes_for_preset(const std::string& new_name, Preset::Type type, const std::vector<std::string>& unselected_options, bool save_to_project = false,
                                                        ProjectPresetPrinters project_printers = ProjectPresetPrinters::Keep);

    std::pair<PresetsConfigSubstitutions, std::string> load_system_models_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    std::pair<PresetsConfigSubstitutions, std::string> load_system_filaments_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    VendorProfile                                      get_custom_vendor_models() const;

    // SM_FEATURE: add Snapmaker machine as default
    static const char *SM_BUNDLE;
    static const char* SM_DEFAULT_PRINTER_MODEL;
    static const char* SM_DEFAULT_PRINTER_VARIANT;
    // The variant to activate when a printer model is newly enabled with several nozzle variants
    // (Setup Wizard, Add Printer). The variants arrive as a sorted set, so the first one is the
    // smallest nozzle ("0.2"); that is never what a user wants by default, and on a four-head U1 it
    // meant a 0.2 machine on a printer that ships with 0.4 nozzles. Prefers SM_DEFAULT_PRINTER_VARIANT
    // ("0.4") when the model has it, otherwise the first variant. Empty when there are none.
    static std::string          default_printer_variant(const std::set<std::string> &variants);
    // The filament preset an alias stands for in filament slot `filament_slot` (0-based). On a machine with
    // different nozzle sizes per head only presets cut for that head's nozzle qualify; otherwise (and when
    // none qualifies) it is the plain alias lookup.
    // `prefer_printer_specific`: when one alias stands for both a generic library filament and the printer's
    // own system preset (a user copy of a system printer is compatible with both), take the printer's own.
    std::string                 get_filament_name_by_alias_for_slot(const std::string &alias, size_t filament_slot,
                                                                    bool prefer_printer_specific = true) const;

    // EdgeSlicer: generic filament dedupe for the filament lists (sidebar per-slot combos, Apply All).
    // A generic filament is a system preset of the OrcaFilamentLibrary vendor with no compatible_printers
    // (shown as "<name> @System"). It is shadowed when the active printer has its own system preset of the
    // same filament that is visible (installed) and compatible, matched by generic_filament_matches().
    static bool                 is_generic_library_filament(const Preset &preset);
    // Same alias, or same filament_vendor + filament_type with the printer preset's alias being the generic
    // alias plus a digits-only suffix (Polymaker's fibre percentage: "Fiberon PA12-CF" -> "Fiberon PA12-CF10").
    static bool                 generic_filament_matches(const Preset &generic, const Preset &specific);
    // Names of the visible, compatible generic filaments shadowed in every listed filament slot (1-based ids;
    // a slot counts only a printer preset cut for its nozzle). Empty `filament_ids` = no slot narrowing.
    // Callers keep their selected preset whether it is in the set or not.
    std::set<std::string>       shadowed_generic_filaments(const std::vector<unsigned int> &filament_ids = {}) const;
    // Owner report 2026-12-09: which preset carries a filament (by `alias`) over a printer switch. On a user
    // copy of a system printer the library "<name> @System" and the printer's own "<name> @U1" are both
    // compatible and share the alias; the first by name used to win. Ranks, best first:
    //   FilamentAliasRank::PrinterSpecific  a system preset of that alias that is not a generic library filament,
    //   FilamentAliasRank::UserDerived      a user (or custom) preset of that alias, or one whose parent has it,
    //   FilamentAliasRank::Generic          the generic library "@System" preset,
    //   FilamentAliasRank::None             another filament.
    enum class FilamentAliasRank { None = 0, Generic = 1, UserDerived = 2, PrinterSpecific = 3 };
    static FilamentAliasRank    filament_alias_rank(const PresetCollection &filaments, const Preset &candidate, const std::string &alias);
    // Slots of `before` (the filament presets ahead of a printer switch) that the switch moved from a
    // non-generic preset onto a generic library filament: { slot (0-based), old name, new name }.
    struct FilamentGenericFallback { size_t slot; std::string from; std::string to; };
    std::vector<FilamentGenericFallback> filament_generic_fallbacks(const std::vector<std::string> &before) const;
    // The variant to activate when a model that already had `previous` variants enabled is saved with
    // `enabled`: empty when nothing was added, otherwise default_printer_variant(enabled) (the first
    // newly added variant would be the smallest nozzle, "0.2", when only 0.4 was enabled before).
    static std::string          variant_to_activate(const std::set<std::string> &previous, const std::set<std::string> &enabled);
    // Snapmaker #876: tolerant parser for the '|'-separated flush volume lists kept in AppConfig printer settings.
    static bool                 parse_flush_volume_list(const std::string &src, std::vector<double> &out);
    static const char* SM_DEFAULT_FILAMENT;
    static const char *ORCA_FILAMENT_LIBRARY;


    static std::array<Preset::Type, 3>  types_list(PrinterTechnology pt) {
        if (pt == ptFFF)
            return  { Preset::TYPE_PRINTER, Preset::TYPE_PRINT, Preset::TYPE_FILAMENT };
        return      { Preset::TYPE_PRINTER, Preset::TYPE_SLA_PRINT, Preset::TYPE_SLA_MATERIAL };
    }

    // Orca: for validation only
    bool has_errors() const;

    // The system preset name of the current printer (its own name when it is a system preset, else the
    // system preset it inherits), e.g. "Bambu Lab H2C 0.4 nozzle". Empty for a printer without a parent.
    std::string                 current_printer_system_name() const;
    // Sliced / Bambu-compatible 3MF export: if the config's print_compatible_printers is empty, set it to
    // the current printer's system name. A non-empty list is kept.
    void                        fill_print_compatible_printers_for_export(DynamicPrintConfig &config) const;

    // ---- Per-nozzle process P1 (tests/design_per_nozzle_process.md) ----
    // The selection lives in project_config "nozzle_process_presets", one name per physical extruder
    // ("" = the plate's process). It is remembered per printer in the app config, saved in 3MF projects,
    // and full_config() copies each chosen process's speeds / accelerations / jerk into that extruder's
    // slots of the process keys (fill_nozzle_process_slots).
    //
    // Whether `process` may be chosen for extruder `extruder` of the edited printer: a process cut for a
    // printer of the same printer_model whose nozzle (printer_variant) is that extruder's diameter, or a
    // process compatible with the edited printer that claims no other nozzle size.
    bool                        nozzle_process_fits(const Preset &process, size_t extruder) const;
    // The same rule for a nozzle of size `nozzle`.
    bool                        nozzle_process_fits_size(const Preset &process, double nozzle) const;

    // ---- Per-nozzle process P9: H2C rack slots as tools (NozzleProcess.hpp "P9") ----
    // Every per-tool call below (`extruder` / `tool` arguments) takes a TOOL index: 0 .. E-1 are the extruders, E .. E+S-1
    // the rack slots (nozzle_slot_tools() order) of extruders whose rack lists two or more nozzles. Without a rack a tool is
    // an extruder, as in P8.
    struct NozzleToolRef
    {
        bool        valid{ false };
        size_t      extruder{ 0 };
        int         slot{ 0 };      // 1-based rack slot, 0 = the extruder itself
        double      diameter{ 0. };
        std::string id;             // "T2", "T2:0.6" or (H3C) "T1.9"
        int         rack_slot{ 0 }; // H3C: the 1-based rack slot of a slot tool ("T1.9"), 0 = a size group or the extruder
    };
    NozzleToolRef               nozzle_tool_ref(size_t tool) const;
    // H3C slot process groups: the rack slots of `extruder` that are tools of their own (split_rack_slots, ToolSlots.hpp).
    std::vector<int>            nozzle_split_rack_slots(size_t extruder) const;
    size_t                      nozzle_tool_count() const;
    // The tool of an id ("T2", "T2.3"), -1 when the printer has no such tool.
    int                         nozzle_tool_index(const std::string &id) const;
    // The Process tab's selector entries (after Plate) as tools: per extruder its rack slots, or the extruder itself.
    std::vector<size_t>         nozzle_selector_tools() const;
    // "Left (T1)", "Right slot 3".
    std::string                 nozzle_tool_name(size_t tool) const;
    // The process chosen for a tool ("" = none).
    std::string                 nozzle_tool_selection(size_t tool) const;
    // "Use one process" (the Process tab's way back): every per-nozzle and per-slot choice and change of the project is dropped
    // (the tool view ends first). True when something was set.
    bool                        clear_nozzle_processes();
    // Whether any per-nozzle / per-size choice or change is set in the project (or a tool is shown).
    bool                        nozzle_process_choices_set() const;
    // The project's rack sizes (extruder_rack_nozzle_override): extruder `extruder`'s text, "" = the printer preset's rack.
    std::string                 rack_nozzle_override(size_t extruder) const;
    // Set one extruder's text, or all of them; prunes the slot choices that went away. True when it changed.
    bool                        set_rack_nozzle_override(size_t extruder, const std::string &text);
    bool                        set_rack_nozzle_override(const std::vector<std::string> &texts);
    // The rack slot 0-based `filament` prints on (1-based, 0 = none, always on a printer without a nozzle rack: the project then
    // only remembers the slot), and pinning it (clears its rack size pin).
    int                         filament_rack_slot_choice(size_t filament) const;
    bool                        set_filament_rack_slot(size_t filament, int slot);
    // The rack nozzle size 0-based `filament` is pinned to by size (0 = none, always on a printer without a nozzle rack), and
    // dropping both its slot and its size. True when something was set.
    double                      filament_rack_size_choice(size_t filament) const;
    bool                        forget_filament_rack_choice(size_t filament);

    // The visible process presets that fit extruder `extruder`, sorted by name.
    std::vector<std::string>    nozzle_process_candidates(size_t extruder) const;
    // The selection, one entry per physical extruder of the edited printer.
    std::vector<std::string>    nozzle_process_selection() const;
    // Choose `name` ("" = the plate's process) for extruder `extruder`. Returns true when it changed.
    bool                        set_nozzle_process(size_t extruder, const std::string &name);
    // Drop names that no longer exist or no longer fit their extruder (printer switched, nozzle changed).
    // Returns true when something was dropped.
    bool                        prune_nozzle_processes();

    // ---- Preset manager: what a rename / delete of a preset touches in the project ----
    struct PresetUsage
    {
        std::vector<size_t>      filament_slots; // filaments: 0-based slots of filament_presets that name it
        bool                     selected{ false }; // the selected preset of its collection (filament tab / the plate's process)
        std::vector<size_t>      nozzles;        // processes: 0-based extruders whose per-nozzle process it is
        std::vector<std::string> nozzle_slots;   // processes: rack slot ids (nozzle_slot_process_presets) that name it
        bool                     in_use() const { return !filament_slots.empty() || selected || !nozzles.empty() || !nozzle_slots.empty(); }
    };
    PresetUsage                 preset_usage(Preset::Type type, const std::string &name) const;
    // Every project reference to `from` names `to` instead: filaments: the filament slots; processes: the
    // per-nozzle choices (nozzle_process_presets, nozzle_slot_process_presets). An empty `to` clears the
    // per-nozzle choices (that tool falls back to the plate's process, its edits go) and leaves filament
    // slots to the caller (they move to the next visible preset). Returns true when anything changed.
    bool                        repoint_preset_references(Preset::Type type, const std::string &from, const std::string &to);
    // After a printer switch or a printer settings change: a different printer brings its own remembered
    // selection (none: the plate's process everywhere); the same printer keeps its selection, pruned.
    void                        update_nozzle_processes_for_printer(AppConfig &config);
    // After a printer switch or a printer settings change (owner bug 2026-11-08): a printer of another filament routing layout
    // (filament_routing_layout: H3C -> H2C -> U1) starts from a fresh project's filament map, pins and tool assignment, not
    // the old printer's. Returns true when the project's routing was reset (the caller resets the plates' maps too).
    bool                        update_filament_routing_for_printer();
    // A project was loaded or the presets were restored: its routing belongs to the selected printer.
    void                        note_filament_routing_layout();

    // ---- Per-nozzle process P2: filament -> nozzle assignment (project_config "filament_nozzle_assignment") ----
    // Whether the edited printer takes an assignment (a toolchanger that is not a Bambu grouping machine).
    bool                        filament_nozzle_assignment_supported() const;
    // The 0-based nozzle each filament prints on (its own index when unassigned, physical_extruder_for_filament).
    std::vector<size_t>         filament_nozzles() const;
    // The same with the sides set by hand (hand_set_filament_sides()) on a plate whose manual map is `plate_map`.
    std::vector<size_t>         filament_nozzles_for_hand_set_sides(const std::vector<int> &plate_map) const;
    // The 1-based tool filament `filament` (0-based) is assigned to, 0 = its own nozzle.
    int                         filament_assigned_nozzle(size_t filament) const;
    // Put 0-based filament `filament` on 1-based tool `tool` (0 = its own). Returns true when it changed.
    bool                        set_filament_nozzle(size_t filament, int tool);
    // "Nozzles: 3 > T4 0.6, ..." for the filaments not on their own nozzle; empty when none.
    std::string                 filament_nozzle_assignment_summary() const;

    // ---- Per-nozzle process P7: each tool's nozzle size (project_config "nozzle_diameter_override", NozzleOverride.hpp) ----
    // The printer preset stays; the size each extruder carries in this project is a project key, saved in 3MF projects
    // and remembered per printer model in the app config (section "nozzle_diameter_override", key printer_model).
    //
    // The size each extruder of the edited printer prints with: the preset's nozzle_diameter with the override applied.
    std::vector<double>         effective_nozzle_diameters() const;
    // The printer preset's own sizes (no override).
    std::vector<double>         preset_nozzle_diameters() const;
    // The edited printer's config with this project's nozzle sizes applied (nozzle_diameter and the layer-height limits,
    // apply_nozzle_diameter_override) and nozzle_diameter_override set: what the Tabs list nozzle sizes and widths from.
    DynamicPrintConfig          printer_config_with_project_sizes() const;
    // Owner report 2026-12-01: the nozzle size the Plate's process list is cut for when this project's sizes mix nozzle sizes on a
    // printer preset of one size (H2D 0.4 preset carrying a 0.8 and a 0.2): the finest one. Owner bug 2026-12-14: also their one
    // size when every nozzle carries a size other than the preset's (H2D 0.4 preset with two 0.8). 0 = the printer preset's list.
    // The rule: project_plate_nozzle_size (NozzleOverride.hpp).
    double                      plate_process_nozzle() const;
    // Owner hand test 2026-12-03: a process replaced because it was made for another nozzle size (extruder -1 = the Plate).
    struct ProcessReplacement
    {
        int         extruder{ -1 };
        std::string old_name;
        std::string new_name;
        double      made_for{ 0. }; // the size the old one was made for (0 = unknown)
        double      nozzle{ 0. };   // the size it applies to
    };
    // On a project whose sizes mix on a one-size printer preset (plate_process_nozzle() > 0): a Plate process not made for the
    // finest nozzle is replaced by the one choose_process_replacement() picks (same layer height, user before system, else the
    // nozzle's default process). The project's changes to the old one are dropped. Not while a tool's profile is shown.
    // Returns true when it replaced it (recorded for take_process_replacements()).
    bool                        replace_incompatible_plate_process();
    // The processes that fit `nozzle` on this printer model, as replacement candidates.
    std::vector<NozzleProcessCandidate> nozzle_process_replacement_candidates(double nozzle) const;
    // The default process of this printer model's system variant for `nozzle` ("" when it has none).
    std::string                 nozzle_size_default_process(double nozzle) const;
    // The replacements made since the last call (the GUI shows one notification each).
    std::vector<ProcessReplacement> take_process_replacements();
    // Whether this project overrides any extruder's size.
    bool                        has_nozzle_diameter_override() const;
    // Set 0-based extruder `tool` to `diameter` (0 = the preset's size). Returns true when the override changed.
    bool                        set_tool_nozzle_diameter(size_t tool, double diameter);
    // Replace the whole override (stored form, NozzleOverride.hpp). Returns true when it changed.
    bool                        set_nozzle_diameter_override(const std::vector<double> &values);
    // Remember the current override as the default of the edited printer's model. Not while another model's nozzles are
    // in the project (update_nozzle_diameter_override_for_printer has not run for this one): they are the previous printer's.
    void                        remember_nozzle_diameter_override(AppConfig &config) const;
    // After a printer switch: another printer model brings its own remembered sizes (none: the preset's); the same
    // model keeps the project's sizes, cut to its extruder count. Another model (startup included) also gets its remembered
    // nozzles back (restore_nozzle_rack). Returns true when a remembered rack was put back. When the project's sizes change,
    // the compatibility marks are refreshed (no reselection), so the Plate's process list follows the finest nozzle.
    bool                        update_nozzle_diameter_override_for_printer(AppConfig &config);
private:
    bool                        update_nozzle_diameter_override_for_printer_sizes(AppConfig &config);
public:

    // ---- The project's nozzles remembered per printer (NozzleRackMemory.hpp, owner bugs 2026-11-06) ----
    // The nozzles of this project now: each extruder's size, flow type and rack.
    NozzleRackMemory            current_nozzle_rack_memory() const;
    // Remember them for the selected printer preset (app config section "nozzle_rack", key = preset name) and its model
    // (section "nozzle_rack_model", key = printer_model). Not before the model's memory was restored (startup).
    void                        remember_nozzle_rack(AppConfig &config) const;
    // Put the remembered nozzles of the selected printer back into the project when they still fit the printer model
    // (nozzle_rack_limits). The entries are tried in nozzle_rack_memory_candidates() order: on a system variant the model's
    // last rack comes first. Returns true when they were applied.
    bool                        restore_nozzle_rack(const AppConfig &config);
    // The system variant of the selected printer's model whose nozzle_diameter is the size every extruder carries now, when
    // that is another variant than the selected one (#911: the extruder's own nozzle is the Plate's nozzle). Empty when the
    // sizes are mixed, the selected variant already has that size, or no variant of the model has it.
    std::string                 printer_variant_for_nozzle_sizes() const;
    // Owner bug 2026-11-07 (H2S 0.8 -> H3C showed every rack slot 0.8): a switch to another printer model keeps the previous
    // printer's nozzle variant (get_similar_printer_preset). When printer preset `target` has remembered nozzles of one size
    // on every extruder, the system variant of its model with that size; otherwise `target`.
    std::string                 printer_preset_for_remembered_nozzles(const AppConfig &config, const std::string &target) const;
    // What the selected printer's model takes: every system variant of its printer_model with the same extruder count, and
    // the selected preset itself (extruder_variant_list, default_nozzle_volume_type, sizes, rack capacity).
    NozzleRackLimits            nozzle_rack_limits() const;

    // ---- Per-nozzle process P8: a whole process profile per tool (NozzleProcess.hpp "P8") ----
    // Every tool of a printer that takes per-nozzle processes has a process profile: the one chosen for it
    // (nozzle_process_presets), else the plate's process when that is made for the tool's size, else the system process
    // of that size picked automatically. Its unsaved changes are project_config "nozzle_process_edits".
    //
    // How the tool's profile is chosen, for the Process tab's selector and the slicing config.
    enum class NozzleToolProcessKind { FollowsPlate, Chosen, AutoPicked, Missing };
    struct NozzleToolProcess
    {
        NozzleToolProcessKind kind{ NozzleToolProcessKind::FollowsPlate };
        std::string           name; // the profile's preset name (the plate's for FollowsPlate / Missing)
        bool                  edited{ false }; // the tool carries unsaved changes
    };
    NozzleToolProcess           nozzle_tool_process_info(size_t extruder) const;
    // The tool's effective process config (its profile, its changes, the plate-wide keys from the Plate). False for a tool
    // with Missing (out = the plate's).
    bool                        nozzle_tool_process_config(size_t extruder, DynamicPrintConfig &out) const;
    // The system process picked for a tool whose size the plate's process is not made for; "" when the plate's process fits
    // the tool or no process of that size exists (`missing` tells which).
    std::string                 auto_nozzle_process(size_t extruder, bool *missing = nullptr) const;
    // The same rule on any preset collections (the CLI's vendor bundle): the system process of `prints` cut for a
    // `printer_model` printer with a `diameter` nozzle, nearest the plate's layer height.
    static std::string          auto_nozzle_process_in(const PresetCollection &prints, const PresetCollection &printers, const std::string &printer_model,
                                                       double diameter, double plate_layer_height, const std::string &plate_name);
    // The nozzle size a process is made for (its printers' printer_variant), 0 when none or several.
    static double               process_nozzle_claim(const Preset &process, const PresetCollection &prints, const PresetCollection &printers);
    // The tools' unsaved changes.
    NozzleProcessEdits          nozzle_process_edits_map() const;
    void                        set_nozzle_process_edits(size_t extruder, const DynamicPrintConfig &diff);

    // The Process tab's tool view. While a tool is shown, `prints` has the tool's profile selected and edited (with the Plate's
    // plate-wide values, which the dirty comparison ignores); the plate's own edited preset is kept aside and is what
    // full_config(), export_selections() and the plate-preset readers below use.
    // -1 = the Plate is shown.
    int                         nozzle_tool_view() const { return m_tool_view.extruder; }
    bool                        begin_nozzle_tool_view(size_t extruder);
    void                        end_nozzle_tool_view();
    // The plate's process preset (edited), whichever view the Process tab shows.
    const Preset &              plate_print_preset() const { return m_tool_view.extruder >= 0 ? m_tool_view.plate : this->prints.get_edited_preset(); }
    std::string                 plate_print_preset_name() const;
    // The tool view: a plate-wide key was edited; it is the Plate's value (shared by every tool).
    void                        nozzle_tool_view_plate_key_changed(const std::string &key);
    // The tool view: after another preset was selected for the tool, or the shown one was saved: the tool now uses it, its
    // changes are the edited preset's; the plate-wide keys show the Plate's values again.
    void                        nozzle_tool_view_sync();
    // The tool view, around saving the tool's profile: the plate-wide keys take the profile's own values for the saved file,
    // then the Plate's again.
    void                        nozzle_tool_view_before_save();
    void                        nozzle_tool_view_after_save();

private:
    struct NozzleToolView
    {
        int         extruder{ -1 };
        Preset      plate;            // the plate's edited preset, kept aside
        size_t      plate_idx{ size_t(-1) };
        std::string tool_preset;      // the preset selected for the tool when the view began (or last synced)
        bool        follows_plate{ false };
        bool        auto_picked{ false };
    };
    NozzleToolView              m_tool_view;
    std::vector<ProcessReplacement> m_process_replacements;
    // What the last project load put back (project_value_resets()), and the project's settings as they came in, kept
    // only while there is something for keep_project_values() to restore.
    std::vector<ProjectValueReset> m_project_value_resets;
    bool                           m_flush_matrix_needs_recalc{ false };
    // Normalize a flush_volumes_matrix read from the selected printer's app config entry (Snapmaker #876) before it is
    // used; false when it is damaged and must not be applied.
    bool                           normalize_stored_flush_matrix(std::vector<double> &values) const;
    struct LastProjectLoad
    {
        std::string        name_or_path;
        DynamicPrintConfig config;
        Semver             file_version;
        std::set<std::string> held_keys;
        std::string        printer;         // the printer Keep may start from: the project's, or the one the app switched to
        std::string        project_printer; // the printer the project opened on
    };
    std::unique_ptr<LastProjectLoad> m_last_project_load;
    bool                        m_keep_project_values{ false };
    void                        apply_plate_keys_to_tool_view();
    // While a tool is shown, the process list offers what fits the tool's nozzle (its size, this printer model).
    void                        apply_tool_view_compatibility();
    void                        store_tool_view_edits();

    void                        restore_nozzle_processes(AppConfig &config, const std::string &printer_name);
    // The printer the per-nozzle selection was last restored for or loaded with (a project).
    std::string                 m_nozzle_process_printer;
    // The printer model the nozzle size override was last restored for or loaded with (a project).
    std::string                 m_nozzle_override_model;
    // The filament routing layout the project's filament map and pins were made for (filament_routing_layout).
    std::string                 m_filament_routing_layout;
    void                        fill_nozzle_processes(DynamicPrintConfig &out) const;
    // P9: the printer keys the tool list is read from, with the project's sizes (nozzle and rack) over them.
    DynamicPrintConfig          nozzle_tool_config() const;

    //std::pair<PresetsConfigSubstitutions, std::string> load_system_presets(ForwardCompatibilitySubstitutionRule compatibility_rule);
    //BBS: add json related logic
    std::pair<PresetsConfigSubstitutions, std::string> load_system_presets_from_json(ForwardCompatibilitySubstitutionRule compatibility_rule);
    // Merge one vendor's presets with the other vendor's presets, report duplicates.
    std::vector<std::string>    merge_presets(PresetBundle &&other);
    void                        build_filament_id_remap(const std::vector<MixedFilament> &old_mixed,
                                                        size_t old_num_filaments,
                                                        size_t new_num_filaments,
                                                        bool deleting_filament,
                                                        unsigned int deleted_1based,
                                                        size_t deleted_mixed_idx = size_t(-1),
                                                        const std::vector<unsigned int> &kept_physical_ids = {});
    // Update renamed_from and alias maps of system profiles.
    void 						update_system_maps();

    // Set the is_visible flag for filaments and sla materials,
    // apply defaults based on enabled printers when no filaments/materials are installed.
    void                        load_installed_filaments(AppConfig &config);
    void                        load_installed_sla_materials(AppConfig &config);

    // Load print, filament & printer presets from a config. If it is an external config, then the name is extracted from the external path.
    // and the external config is just referenced, not stored into user profile directory.
    // If it is not an external config, then the config will be stored into the user profile directory.
    void                        load_config_file_config(const std::string &name_or_path, bool is_external, DynamicPrintConfig &&config, Semver file_version = Semver(), bool selected = false, bool is_custom_defined = false,
                                                        const t_config_option_keys *file_keys = nullptr);
    /*ConfigSubstitutions         load_config_file_config_bundle(
        const std::string &path, const boost::property_tree::ptree &tree, ForwardCompatibilitySubstitutionRule compatibility_rule);*/

    // `filament_map`: see full_config_for_filament_map().
    DynamicPrintConfig          full_fff_config(const std::vector<int> *filament_map = nullptr) const;
    DynamicPrintConfig          full_sla_config() const;

    // Orca: used for validation only
    bool validation_mode = false;
    std::string vendor_to_validate = ""; 
    int m_errors = 0;
    // The live SelectionExportBlockers.
    int m_selection_export_blockers = 0;
    std::vector<unsigned int> m_last_filament_id_remap;

    // Optional progress hook; see set_progress_callback(). Null unless a GUI set one.
    ProgressCallback m_progress_callback;

};

ENABLE_ENUM_BITMASK_OPERATORS(PresetBundle::LoadConfigBundleAttribute)

} // namespace Slic3r

#endif /* slic3r_PresetBundle_hpp_ */
