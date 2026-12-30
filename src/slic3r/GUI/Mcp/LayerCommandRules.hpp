#pragma once

#include "libslic3r/CustomGCode.hpp"

#include <optional>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port (mcp gaps PR-16): what layer_command may do at a layer, which is what the Preview's layer slider
// offers there: its right-click menu ("Add Pause", "Add Custom G-code", "Add Custom Template", "Change Filament", and the
// edit menu of an item that is there) and the small x beside an item, which removes any. Not in OrcaSlicer (#17819).
// The slider says what its menu looks like now (IMSlider::layer_menu()); these are the refusals, kept apart from it so
// they are tested without the app. The change itself is the slider's own (IMSlider::apply_layer_command()).

// The slider's menu at one layer.
struct LayerMenu
{
    bool enabled             = false; // false for G-code opened on its own: the slider has no menu then
    bool by_object           = false; // several copies printed object by object: every "Add" item is grey
    bool has_template        = false; // the printer has a template_custom_gcode; without one the item is not there
    bool can_change_filament = false; // grey when the plate prints with several filaments, or object by object
    int  filaments           = 0;     // "Change Filament" is there with two or more
    std::optional<CustomGCode::Type> item; // what the layer holds
};

struct LayerCommand
{
    enum class Action { Add, Change, Remove };
    Action            action   = Action::Add;
    CustomGCode::Type type     = CustomGCode::Unknown; // Unknown: not given (Change and Remove take the item's own)
    int               filament = 0;                    // 1-based, for ToolChange; 0: not given
    std::string       gcode;                           // for Custom
};

struct LayerCommandRefusal
{
    std::string code; // "" when the slider offers it
    std::string message;
    explicit operator bool() const { return !code.empty(); }
};

// The most G-code layer_command puts at a layer, in bytes. The slider's own "Custom G-code" box has no limit, and a project
// may hold more: this only bounds what a call can add.
inline constexpr std::size_t kLayerGcodeMax = 65536;

// Codes: invalid_argument, menu_disabled, by_object, no_template, one_filament, several_filaments, no_such_filament,
// already_there, nothing_there, wrong_type, unsupported.
LayerCommandRefusal check_layer_command(const LayerCommand& command, const LayerMenu& menu);

// The names the command uses: pause, custom_gcode, template, filament_change, color_change; "unknown" otherwise.
const char*       layer_command_name(CustomGCode::Type type);
CustomGCode::Type layer_command_type(const std::string& name); // Unknown for a name that is none

}}} // namespace Slic3r::GUI::Mcp
