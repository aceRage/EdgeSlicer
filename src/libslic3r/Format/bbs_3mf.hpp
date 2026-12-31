#ifndef BBS_3MF_hpp_
#define BBS_3MF_hpp_

#include "../GCode/ThumbnailData.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/MultiNozzleUtils.hpp"
#include <functional>
#include <optional>

namespace Slic3r {
class Model;
class ModelObject;
struct ConfigSubstitutionContext;
class DynamicPrintConfig;
class Preset;
struct FilamentInfo;
struct ThumbnailData;


#define PLATE_THUMBNAIL_SMALL_WIDTH     128
#define PLATE_THUMBNAIL_SMALL_HEIGHT    128

#define GCODE_FILE_FORMAT               "Metadata/plate_%1%.gcode"
#define THUMBNAIL_FILE_FORMAT           "Metadata/plate_%1%.png"
#define NO_LIGHT_THUMBNAIL_FILE_FORMAT  "Metadata/plate_no_light_%1%.png"
#define TOP_FILE_FORMAT                 "Metadata/top_%1%.png"
#define PICK_FILE_FORMAT                "Metadata/pick_%1%.png"
//#define PATTERN_FILE_FORMAT             "Metadata/plate_%1%_pattern_layer_0.png"
#define PATTERN_CONFIG_FILE_FORMAT      "Metadata/plate_%1%.json"
#define EMBEDDED_PRINT_FILE_FORMAT      "Metadata/process_settings_%1%.config"
#define EMBEDDED_FILAMENT_FILE_FORMAT      "Metadata/filament_settings_%1%.config"
#define EMBEDDED_PRINTER_FILE_FORMAT      "Metadata/machine_settings_%1%.config"

#define BBL_DESIGNER_MODEL_TITLE_TAG     "Title"
#define BBL_DESIGNER_PROFILE_ID_TAG      "DesignProfileId"
#define BBL_DESIGNER_PROFILE_TITLE_TAG   "ProfileTitle"
#define BBL_DESIGNER_MODEL_ID_TAG        "DesignModelId"


//BBS: define assistant struct to store temporary variable during exporting 3mf
class PackingTemporaryData
{
public:
    std::string _3mf_thumbnail;
    std::string _3mf_printer_thumbnail_middle;
    std::string _3mf_printer_thumbnail_small;

    PackingTemporaryData() {}
};


//BBS: define plate data list related structures
struct PlateData
{
    PlateData(int plate_id, std::set<std::pair<int, int>> &obj_to_inst_list, bool lock_state) : plate_index(plate_id), locked(lock_state)
    {
        objects_and_instances.clear();
        for (std::set<std::pair<int, int>>::iterator it = obj_to_inst_list.begin(); it != obj_to_inst_list.end(); ++it)
            objects_and_instances.emplace_back(it->first, it->second);
    }
    PlateData() : plate_index(-1), locked(false)
    {
        objects_and_instances.clear();
    }
    ~PlateData()
    {
        objects_and_instances.clear();
    }

    void parse_filament_info(GCodeProcessorResult *result);

    int plate_index;
    std::vector<std::pair<int, int>> objects_and_instances;
    std::map<int, std::pair<int, int>> obj_inst_map;
    std::string     printer_model_id;
    std::string     nozzle_diameters;
    // Ultra (H2C 3MF schema): serialized per-extruder nozzle_volume_type, as read back from
    // slice_info.config (BambuStudio PlateData::nozzle_volume_types).
    std::string     nozzle_volume_types;
    std::string     gcode_file;
    std::string     gcode_file_md5;
    std::string     thumbnail_file;
    std::string     no_light_thumbnail_file;
    ThumbnailData   plate_thumbnail;
    std::string     top_file;
    std::string     pick_file;
    //ThumbnailData   pattern_thumbnail;
    //std::string     pattern_file;
    std::string     pattern_bbox_file;
    std::string     gcode_prediction;
    std::string     gcode_weight;
    std::string     first_layer_time;
    std::string     plate_name;
    std::vector<FilamentInfo> slice_filaments_info;
    std::vector<size_t> skipped_objects;
    DynamicPrintConfig config;
    bool            is_support_used {false};
    bool            is_sliced_valid = false;
    bool            toolpath_outside {false};
    bool            is_label_object_enabled {false};
    bool            support_material_on_wipe_tower {false};
    // AdaptiveLayerMerge step 5: Print::uses_multiple_nozzle_diameters() of the sliced plate. With a single-extruder
    // rack it is Bambu Studio's multi_nozzle_diameter_mode for the plate (Format/BambuMultiDiameter.hpp).
    bool            uses_multiple_nozzle_diameters {false};
    int             timelapse_warning_code = 0; // 1<<0 sprial vase, 1<<1 by object

    // Ultra (H2C 3MF schema): the multi-nozzle payload BambuStudio carries on PlateData.
    // filament_maps is 1-based filament -> extruder; nozzle_group_result is the filament ->
    // logical-nozzle grouping this plate was sliced with (fork: taken from Print, which owns it,
    // instead of GCodeProcessorResult); nozzles_info is the <nozzle> list read back on import.
    std::vector<int>          filament_maps;   // 1 base
    // Hexadecimal number, the 0th digit corresponds to extruder 1, and so on.
    // 0 means can be printed on this extruder, 1 means cannot.
    std::vector<int>          limit_filament_maps;
    // EdgeSlicer: DualNozzleSync::Confirmation JSON of the plate (empty = none).
    std::string               dual_nozzle_confirm;
    // EdgeSlicer: the plate's print history (PlateHistory::History::serialize() JSON; empty = none).
    std::string               print_history;
    std::vector<unsigned int> filament_change_sequence;
    std::vector<unsigned int> nozzle_change_sequence;
    std::vector<int>          optimal_assignment;
    std::optional<MultiNozzleUtils::LayeredNozzleGroupResult> nozzle_group_result;
    std::vector<MultiNozzleUtils::NozzleInfo> nozzles_info;

    std::vector<GCodeProcessorResult::SliceWarning> warnings;

    std::string get_gcode_prediction_str() {
        return gcode_prediction;
    }

    std::string get_gcode_weight_str() {
        return gcode_weight;
    }
    bool locked;
};

// BBS: encrypt
enum class SaveStrategy
{
    Default = 0,
    FullPathSources     = 1,
    Zip64               = 1 << 1,
    ProductionExt       = 1 << 2,
    SecureContentExt    = 1 << 3,
    WithGcode           = 1 << 4,
    Silence             = 1 << 5,
    SkipStatic          = 1 << 6,
    SkipModel           = 1 << 7,
    WithSliceInfo       = 1 << 8,
    SkipAuxiliary       = 1 << 9,
    UseLoadedId         = 1 << 10,
    ShareMesh           = 1 << 11,
    // A copy written next to the project ("Copy project to..."): nothing of the open project adopts the new file (its name,
    // its backup folder's origin.txt). Unlike Silence it still asks the SVG privacy question, as a Save does.
    AsCopy              = 1 << 13,
    // The file stays on this computer and comes back as the same session (crash backup, project strip): it keeps the
    // printer_identity_keys() of a printer preset saved inside the project. Every other 3MF leaves them out.
    KeepPrinterIdentity = 1 << 14,

    SplitModel = 0x1000 | ProductionExt,
    Encrypted  = SecureContentExt | SplitModel,
    Backup = 0x10000 | WithGcode | Silence | SkipStatic | SplitModel | KeepPrinterIdentity,
};

inline SaveStrategy operator | (SaveStrategy lhs, SaveStrategy rhs)
{
    using T = std::underlying_type_t <SaveStrategy>;
    return static_cast<SaveStrategy>(static_cast<T>(lhs) | static_cast<T>(rhs));
}

inline bool operator & (SaveStrategy & lhs, SaveStrategy rhs)
{
    using T = std::underlying_type_t <SaveStrategy>;
    return ((static_cast<T>(lhs) & static_cast<T>(rhs))) == static_cast<T>(rhs);
}

enum {
    brim_points_format_version = 0
};

enum class LoadStrategy
{
    Default = 0,
    AddDefaultInstances = 1,
    CheckVersion = 2,
    LoadModel = 4,
    LoadConfig = 8,
    LoadAuxiliary = 16,
    Silence = 32,
    ImperialUnits = 64,
    // With LoadModel and without LoadConfig: keep the per-object / per-part settings the file
    // carries (the plain "geometry only" import drops them) while still never touching the
    // presets or the plates of the current project. Read by Plater::load_files; "Add Custom
    // Models" uses it for the 3MFs of the library.
    KeepObjectSettings = 128,
    // Auto-Drop (D8): an object that stores no auto_drop flag and floats above the bed loads with Auto-Drop
    // off. Plater::load_files passes it for a project opened while "Auto-Drop imported models" is off, which
    // used to keep such objects floating.
    AutoDropKeepFloating = 256,

    Restore = 0x10000 | LoadModel | LoadConfig | LoadAuxiliary | Silence,
};

inline LoadStrategy operator | (LoadStrategy lhs, LoadStrategy rhs)
{
    using T = std::underlying_type_t <LoadStrategy>;
    return static_cast<LoadStrategy>(static_cast<T>(lhs) | static_cast<T>(rhs));
}

inline bool operator & (LoadStrategy & lhs, LoadStrategy rhs)
{
    using T = std::underlying_type_t <LoadStrategy>;
    return (static_cast<T>(lhs) & static_cast<T>(rhs)) == static_cast<T>(rhs);
}

const int EXPORT_STAGE_OPEN_3MF         = 0;
const int EXPORT_STAGE_CONTENT_TYPES    = 1;
const int EXPORT_STAGE_ADD_THUMBNAILS   = 2;
const int EXPORT_STAGE_ADD_RELATIONS    = 3;
const int EXPORT_STAGE_ADD_MODELS       = 4;
const int EXPORT_STAGE_ADD_LAYER_RANGE  = 5;
const int EXPORT_STAGE_ADD_SUPPORT      = 6;
const int EXPORT_STAGE_ADD_CUSTOM_GCODE = 7;
const int EXPORT_STAGE_ADD_PRINT_CONFIG = 8;
const int EXPORT_STAGE_ADD_PROJECT_CONFIG = 9;
const int EXPORT_STAGE_ADD_CONFIG_FILE  = 10;
const int EXPORT_STAGE_ADD_SLICE_INFO   = 11;
const int EXPORT_STAGE_ADD_GCODE        = 12;
const int EXPORT_STAGE_ADD_AUXILIARIES  = 13;
const int EXPORT_STAGE_FINISH           = 14;

const int IMPORT_STAGE_RESTORE          = 0;
const int IMPORT_STAGE_OPEN             = 1;
const int IMPORT_STAGE_READ_FILES       = 2;
const int IMPORT_STAGE_EXTRACT          = 3;
const int IMPORT_STAGE_LOADING_OBJECTS  = 4;
const int IMPORT_STAGE_LOADING_PLATES   = 5;
const int IMPORT_STAGE_FINISH           = 6;
const int IMPORT_STAGE_ADD_INSTANCE     = 7;
const int IMPORT_STAGE_UPDATE_GCODE     = 8;
const int IMPORT_STAGE_CHECK_MODE_GCODE = 9;
const int UPDATE_GCODE_RESULT           = 10;
const int IMPORT_LOAD_CONFIG            = 11;
const int IMPORT_LOAD_MODEL_OBJECTS     = 12;
const int IMPORT_STAGE_MAX              = 13;

//BBS export 3mf progress
typedef std::function<void(int export_stage, int current, int total, bool& cancel)> Export3mfProgressFn;
typedef std::function<void(int import_stage, int current, int total, bool& cancel)> Import3mfProgressFn;

// slice_info.config's per-plate <metadata key="nozzle_diameters">, one value per extruder as Bambu Studio writes it ("0.4,0.4").
// Each extruder gets the size this plate prints with on it: its own size (the project's, P7 nozzle_diameter_override, carried in
// plate.nozzle_diameters) when the plate uses that nozzle or does not use the extruder at all, else the first nozzle of the
// extruder the plate prints with (nozzle_change_sequence order, else the lowest nozzle id). An H2C rack: two cubes on the right's
// 0.6 then 0.8 -> "0.4,0.6".
// `config`, when given, supplies the sizes if the plate carries none (effective_nozzle_diameters) and the extruder count.
// Before (owner report 2026-11-05) the exporter wrote the printer preset's nozzle_diameter, so Bambu Connect showed
// "0.4 | 0.4" for a plate printed with 0.8 and 0.6 rack nozzles.
std::string slice_info_nozzle_diameters(const PlateData &plate, const DynamicPrintConfig *config);

// Model-level <metadata> text (Title, Description, Designer, Profile* ...) carries two entity
// levels, as Bambu Studio and MakerWorld write it; EdgeSlicer 2.4.0.0 .. 2.4.9.8 wrote one (no
// "edgeslicer_metadata_escape" marker). After the XML (outer) level is decoded, the inner level is
// removed with bbs_3mf_metadata_inner_unescape unless bbs_3mf_metadata_single_level says the file
// has only one. `application` is the file's raw Application metadata value.
bool        bbs_3mf_metadata_single_level(const std::string &application, bool has_escape_marker);
std::string bbs_3mf_metadata_inner_unescape(const std::string &text);

typedef std::vector<PlateData*> PlateDataPtrs;

typedef std::map<int, PlateData*> PlateDataMaps;

namespace BambuExport { struct Report; }

struct StoreParams
{
    std::string path;
    Model* model = nullptr;
    PlateDataPtrs plate_data_list;
    int export_plate_idx = -1;
    std::vector<Preset*> project_presets;
    DynamicPrintConfig* config;
    std::vector<ThumbnailData*> thumbnail_data;
    std::vector<ThumbnailData*> no_light_thumbnail_data;
    std::vector<ThumbnailData*> top_thumbnail_data;
    std::vector<ThumbnailData*> pick_thumbnail_data;
    std::vector<ThumbnailData*> calibration_thumbnail_data;
    SaveStrategy strategy = SaveStrategy::Zip64;
    Export3mfProgressFn proFn = nullptr;
    std::vector<PlateBBoxData*> id_bboxes;
    BBLProject* project = nullptr;
    BBLProfile* profile = nullptr;
    // "Export Bambu 3MF": tag the file as a Bambu Studio project and write every config (project
    // settings, embedded presets, per-object / per-part / per-layer-range settings) in Bambu
    // Studio's vocabulary (Format/BambuExport.hpp). What had to change is added to bambu_report.
    bool bambu_compat = false;
    BambuExport::Report* bambu_report = nullptr;
    // A sliced-plate file (.gcode.3mf, the config 3MF of a cloud send) made while the preference
    // "Include filament prices in exported G-code" is off: filament_cost is left out of
    // project_settings.config and of the embedded filament presets, and time_cost from it and the
    // embedded printer presets (CostOverrides::strip_prices()).
    // Project saves never set it.
    bool strip_filament_prices = false;
    // Tower-only flush on the H2S (tests/design_tower_only_flush.md, PR 3): config carries the flush volumes as zeros for
    // the printer; these are the real ones (tower_flush_zeroed_keys()), written beside them under
    // tower_flush_real_value_key() so that opening the file here gets them back (take_tower_flush_real_values()).
    const DynamicPrintConfig* tower_flush_real_values = nullptr;
    // Output: the exporter's error text when store_bbs_3mf() returns false.
    std::string error;

    StoreParams() {}
};

// The project_settings.config key that keeps the real value of a zeroed tower_flush_zeroed_keys() key.
std::string tower_flush_real_value_key(const std::string &key);
// Adds real's tower_flush_zeroed_keys() values to a project_settings.config text under tower_flush_real_value_key().
std::string add_tower_flush_real_values(const std::string &json_text, const DynamicPrintConfig &real);
// Removes those keys from json_text and puts their values into real under the plain key names; false (and json_text
// untouched) when the text has none.
bool take_tower_flush_real_values(std::string &json_text, DynamicPrintConfig &real);


//BBS: add plate data list related logic
// add restore logic
// Load the content of a 3mf file into the given model and preset bundle.
extern bool load_bbs_3mf(const char* path, DynamicPrintConfig* config, ConfigSubstitutionContext* config_substitutions, Model* model, PlateDataPtrs* plate_data_list, std::vector<Preset*>* project_presets,
        bool* is_bbl_3mf, Semver* file_version, Import3mfProgressFn proFn = nullptr, LoadStrategy strategy = LoadStrategy::Default, BBLProject *project = nullptr, int plate_id = 0, bool *is_bambu_studio = nullptr);

extern std::string bbs_3mf_get_thumbnail(const char * path);

extern bool load_gcode_3mf_from_stream(std::istream & data, DynamicPrintConfig* config, Model* model, PlateDataPtrs* plate_data_list,
       Semver* file_version);


//BBS: add plate data list related logic
// add backup logic
// Save the given model and the config data contained in the given Print into a 3mf file.
// The model could be modified during the export process if meshes are not repaired or have no shared vertices
/*
extern bool store_bbs_3mf(const char* path,
                          Model* model,
                          PlateDataPtrs& plate_data_list,
                          std::vector<Preset*>& project_presets,
                          const DynamicPrintConfig* config,
                          bool fullpath_sources,
                          const std::vector<ThumbnailData*>& thumbnail_data,
                          bool zip64 = true,
                          bool skip_static = false,
                          Export3mfProgressFn proFn = nullptr,
                          bool silence = true);
*/

extern bool store_bbs_3mf(StoreParams& store_params);

extern void release_PlateData_list(PlateDataPtrs& plate_data_list);

// backup & restore project

extern void save_object_mesh(ModelObject& object);

extern void delete_object_mesh(ModelObject& object);

extern void backup_soon();

extern void remove_backup(Model& model, bool removeAll);

extern void set_backup_interval(long interval);

extern void set_backup_callback(std::function<void(int)> callback);

extern void run_backup_ui_tasks();

extern bool has_restore_data(std::string & path, std::string & origin);

extern void put_other_changes();

extern void clear_other_changes(bool backup);

extern bool has_other_changes(bool backup);

class SaveObjectGaurd {
public:
    SaveObjectGaurd(ModelObject& object);
    ~SaveObjectGaurd();
};

} // namespace Slic3r

#endif /* BBS_3MF_hpp_ */
