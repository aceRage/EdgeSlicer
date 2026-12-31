#pragma once

// Edge, the MCP "settings reach" (2026-12-12): the rules of the commands that reach past the selected presets,
// kept free of wx so tests/automation checks them without a window:
//
//   settings_get / settings_set with `target` object, part or height_range: which keys such a target takes
//   (override_target_takes), as its row in Prepare's object list offers them;
//   project_get_settings / project_set_settings: the per-plate prime tower position keys and the
//   project-config flush / filament-map keys (mcp gaps PR-09);
//   settings_page_select: a page of the settings strip by its name;
//   view_set: the Preview's shown layers from `layer`, `layer_range`, `layer_z` or `layer_z_range`
//   (and, in ViewTools, the Preview colour-by view_type and Simple/Advanced user_mode).
//
// OrcaSlicer #17819 has these commands (settings_get target, project_set_settings, settings_list_pages, view_set
// layer and camera); this is EdgeSlicer's own cut of them.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r { struct SlicingParameters; }

namespace Slic3r { namespace GUI { namespace Mcp {

// ---- object, part and height range settings ---------------------------------------------------

enum class OverrideTarget { Global, Object, Part, HeightRange };

// "global", "object", "part", "height_range". False for another word.
bool        parse_override_target(const std::string& word, OverrideTarget& out);
const char* override_target_name(OverrideTarget target);

// Whether an object, a part (or modifier) or a height range takes `key` as a setting of its own, as Prepare offers it
// (SettingsFactory::get_options and TabPrintLayer): an object the object and region settings, a part the region
// settings and the part-level support keys, a height range layer_height and the region settings; each also
// `extruder`, its filament. False for Global.
bool override_target_takes(OverrideTarget target, const std::string& key);

// A key the target keeps whatever is asked: a height range's layer_height (the range is defined by it).
bool override_key_required(OverrideTarget target, const std::string& key);

// ---- settings with one value per extruder or flow type ----------------------------------------

// Edge (mcp gaps 21): whether `key` is a list that holds one value per extruder, flow type or mode. Its field changes
// the value on view and never how many there are. False for a single value and for a list of any length (a list of
// presets, the corners of the bed, a G-code). In McpReachKeys.cpp, as it reads the print config.
bool is_per_slot_setting(const std::string& key);
// Why `given` values may not take the place of the `held` ones of such a setting (now `held_text`), or "": a shorter
// list would drop the values of an extruder or flow type, which no field of the app does.
std::string short_list_refusal(const std::string& key, std::size_t held, std::size_t given, const std::string& held_text);

// ---- per-plate project keys -------------------------------------------------------------------

// The project keys that hold one value per plate and project_set_settings writes: the prime tower's position
// (wipe_tower_x, wipe_tower_y), in mm from the plate's origin.
const std::vector<std::string>& plate_position_keys();
bool                            is_plate_position_key(const std::string& key);

// Project-config keys (PresetBundle::project_config) that project_get_settings / project_set_settings reach
// besides the per-plate tower: flush matrix / multiplier and filament map* (mcp gaps PR-09).
const std::vector<std::string>& project_config_keys();
bool                            is_project_config_key(const std::string& key);
// The plate type (curr_bed_type), which the sidebar sets for the project and Plate Settings for one plate (mcp gaps 19).
// Not among project_config_keys(): it is never written into the project config, the app's own controls change it.
bool                            is_bed_type_key(const std::string& key);
// A filament slot's own colour (filament_colour, with filament_multi_colors and filament_colour_mode behind it), which the
// slot's colour swatch in the sidebar sets. Not among project_config_keys() either: the swatch's own code writes it.
bool                            is_filament_colour_key(const std::string& key);
// A plate-position key, a project-config key, the plate type or a filament slot's colour.
bool                            is_project_setting_key(const std::string& key);

// Review fix 2026-12-18: what project_set_settings checks in a parsed project-config value before anything is
// applied, for a project of `filaments` filaments on a printer of `extruders` extruders (nozzle_diameter's size).
// `values` are the option's numbers in order (a float list, an int list, or the one float of flush_multiplier);
// filament_map_mode is an enum and is checked by its parse alone. "" when the value may be written, else why not.
//   flush_volumes_matrix  filaments x filaments values, or one such block per extruder (Bambu's layout); each finite,
//                         0..kMaxFlushVolume mm3; the diagonal (a filament to itself) at most kFlushDiagonalEpsilon.
//   flush_multiplier      one finite value in 0..kMaxFlushMultiplier.
//   filament_map          1..kMaxFilamentMapEntry entries (one per filament; the app itself keeps shorter maps and
//                         fills the rest), each an extruder 1..extruders.
//   filament_map_2, filament_volume_map, filament_nozzle_map
//                         as many entries, each a whole number 0..kMaxFilamentMapEntry (length, sign and a sanity
//                         bound only: their exact ranges depend on the printer's nozzle groups).
constexpr double kMaxFlushVolume       = 20000.; // FlushVolCalc.hpp g_max_flush_volume (a test keeps them equal)
constexpr double kMaxFlushMultiplier   = 3.;     // the Flushing volumes dialog's range is 0..3
constexpr double kFlushDiagonalEpsilon = 0.5;    // PrintConfig.hpp FLUSH_MATRIX_DIAGONAL_EPSILON (a test keeps them equal)
constexpr int    kMaxFilamentMapEntry  = 64;

// window_set's bounds (review fix 2026-12-18): outside them a value is refused with invalid_argument, by the schema
// and again in the handler. The size cap matches the largest picture window_screenshot takes; within the bounds a
// window larger than the display is fitted to it by the system, as before.
constexpr int kWindowMinSize = 320;
constexpr int kWindowMaxSize = 16384;
constexpr int kWindowMinPos  = -32768;
constexpr int kWindowMaxPos  = 32767;
std::string check_project_config_value(const std::string& key, const std::vector<double>& values, std::size_t filaments,
                                       std::size_t extruders);

// project_set_settings with `plate`: the plate's own filament map and map mode (PartPlate, filament_map and
// filament_map_mode of a 3MF's plate). The app gives a plate two modes: Manual, with a map of its own, and Auto For
// Flush, without one.
const std::vector<std::string>& plate_map_keys();
bool                            is_plate_map_key(const std::string& key);

struct PlateMapRequest
{
    bool             ok = false;
    std::string      key; // the refused value's key
    std::string      why; // of a refusal
    std::vector<int> map; // the plate's own map after the change; empty: grouped automatically
};
// `mode` is filament_map_mode's name ("" when not given), `map` the wanted map (null when not given), `own` the map
// the plate has now (empty for none). A map alone means Manual; Manual alone keeps the map the plate has. Refused: a
// mode a plate does not take, Manual without any map, a map with an automatic mode, a map that is not one extruder
// 1..extruders for each of the project's filaments, and a printer with one extruder.
PlateMapRequest resolve_plate_map(const std::string& mode, const std::vector<double>* map, const std::vector<int>& own,
                                  std::size_t filaments, std::size_t extruders);

// The plate types project_set_settings takes, by the names a project file has ("Textured PEI Plate"). In McpReachKeys.cpp.
struct BedTypeRequest
{
    std::string code; // of a refusal: "one_bed_type" or "invalid_value"; empty when it may be set
    std::string why;
    int         type = 0; // the BedType; 0 (btDefault): the plate has none of its own and takes the project's
};
// `wanted` is the name, case, spaces, '_' and '-' ignored; nullopt or "Default Plate" stands for the project's, which only
// a plate can take. `offered` are the types (BedType) the app offers there now; none: the printer has one plate type.
BedTypeRequest resolve_bed_type(const std::optional<std::string>& wanted, bool for_plate, const std::vector<int>& offered);
// The name of a BedType in a project file; "" for a number that is none.
std::string bed_type_key_name(int type);

// project_set_settings {values: {filament_colour: {slot, colours, gradient}}}: `slot` from 0, `colours` one "#RRGGBB" or a
// list of them in strand order, `gradient` for colours that follow each other along the strand instead of lying side by
// side. As many colours as the colour dialog lets a person pick. In McpReachKeys.cpp.
struct FilamentColourRequest
{
    std::string              why; // of a refusal; empty when the value may be used
    int                      slot = -1;
    std::vector<std::string> colours; // "#RRGGBB", upper case
    bool                     gradient = false;
};
FilamentColourRequest parse_filament_colour(const nlohmann::json& value);

// ---- settings pages ---------------------------------------------------------------------------

struct PageName
{
    std::string title; // the page's own (untranslated) title: "Quality", "Support", "Others"
    std::string label; // what its strip shows (translated)
};

// The index in `pages` of the page `wanted` names: its title or label, case, spaces, '_' and '-' ignored. -1 when none
// does.
int match_settings_page(const std::vector<PageName>& pages, const std::string& wanted);

// ---- Preview layers ---------------------------------------------------------------------------

// Layers by the Preview slider's index (0 = first layer).
struct LayerSpan
{
    int first = 0;
    int last  = 0;
};

struct LayerPick
{
    bool        ok = false;
    LayerSpan   span;
    std::string code;    // invalid_argument, out_of_range, not_sliced
    std::string message;
};

// Whether `args` asks for layers: one of layer, layer_range, layer_z, layer_z_range.
bool has_layer_request(const nlohmann::json& args);

// The layers `args` asks for, given the slider's layer heights `zs` (top of each layer, ascending) and the span shown
// now. 1-based as the slider shows them:
//   layer n            show up to layer n, keeping the bottom (lowered to n when it was above);
//   layer_range [a, b] show layers a to b ([n, n] is one layer);
//   layer_z z          show up to the first layer whose top reaches z (mm), keeping the bottom;
//   layer_z_range [zl, zh] from the first layer whose top reaches zl to the first whose top reaches zh.
// Only one of them per call.
LayerPick resolve_layer_request(const nlohmann::json& args, const std::vector<double>& zs, LayerSpan current);

// ---- variable layer height profile (set_layer_height_profile, review fix 2026-12-18) -----------

// A profile is the flat list ModelObject::layer_height_profile keeps: z0, h0, z1, h1, ... (mm above the object's
// bottom, not counting a raft). What the slicer takes (PrintObject::update_layer_height_profile, generate_object_layers):
//   - an even length, at least two pairs; at most kMaxLayerProfilePairs pairs (the editor's densest profile, one pair
//     per 0.1 mm, stays far below it);
//   - every number finite;
//   - the first z at 0 and the last z at the object's top, both within kLayerProfileZTolerance (the slicer silently
//     drops a profile whose last z is off by more and slices the process layer height instead);
//   - z never going down. Equal neighbours are allowed: Adaptive writes the first layer's top twice (once ending the
//     first layer, once starting the next), and a profile made from height ranges steps at a range's edge the same way;
//   - every height within [min_height, max_height] (kLayerProfileHeightTolerance either side): the slicer does not
//     clamp, and a height of 0 never reaches the top.
constexpr std::size_t kMaxLayerProfilePairs        = 20000;
constexpr double      kLayerProfileZTolerance      = 1e-3; // PrintObject::update_layer_height_profile's own tolerance
constexpr double      kLayerProfileHeightTolerance = 1e-4;

struct LayerProfileLimits
{
    double object_height = 0.; // SlicingParameters::object_print_z_uncompensated_height()
    double min_height    = 0.;
    double max_height    = 0.;
};

// The limits a profile for an object sliced with `params` must keep: the top from the parameters, and the heights the
// parameters' min/max layer height allow, widened to the first layer height and to each of `extra_heights` (the
// layer_height of the object's height ranges): Adaptive and a profile made from height ranges copy those in as they
// are, so a profile the app made itself always passes.
LayerProfileLimits layer_profile_limits(const Slic3r::SlicingParameters& params, const std::vector<double>& extra_heights);

struct LayerProfileCheck
{
    std::string rule;    // "" when the profile may be set; else pair_count, finite, first_z, ascending, last_z, height
    std::string message; // names the rule and the limits
    bool        ok() const { return rule.empty(); }
};

// Checks a non-empty profile against `limits` (an empty one clears the profile and needs no check).
LayerProfileCheck check_layer_height_profile(const std::vector<double>& profile, const LayerProfileLimits& limits);

}}} // namespace Slic3r::GUI::Mcp
