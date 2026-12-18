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

#include <string>
#include <vector>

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

// ---- per-plate project keys -------------------------------------------------------------------

// The project keys that hold one value per plate and project_set_settings writes: the prime tower's position
// (wipe_tower_x, wipe_tower_y), in mm from the plate's origin.
const std::vector<std::string>& plate_position_keys();
bool                            is_plate_position_key(const std::string& key);

// Project-config keys (PresetBundle::project_config) that project_get_settings / project_set_settings reach
// besides the per-plate tower: flush matrix / multiplier and filament map* (mcp gaps PR-09).
const std::vector<std::string>& project_config_keys();
bool                            is_project_config_key(const std::string& key);
// Either a plate-position key or a project-config key.
bool                            is_project_setting_key(const std::string& key);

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

}}} // namespace Slic3r::GUI::Mcp
