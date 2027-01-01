#pragma once

// The commands EdgeSlicer's MCP server offers, and the helpers its tool files share.
//
// Edge, the MCP port: the part of OrcaSlicer's McpTools.hpp (#17819) that app_state, app_wait and
// app_log need, under upstream's names. Upstream builds one process-wide catalog (NativeCommands::instance()) that
// also feeds its Speed Dial; EdgeSlicer has neither, so edge_commands() builds the catalog here.

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/ProblemText.hpp"
#include "libslic3r/Point.hpp"

#include <nlohmann/json.hpp>

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI {
class Plater;
}} // namespace Slic3r::GUI

namespace Slic3r { struct GCodeProcessorResult; class ModelObject; }

namespace Slic3r { namespace GUI { namespace Mcp {

// The catalog of the commands this build registers, sealed. Built on first use; any thread afterwards.
const CommandCatalog& edge_commands();

// ---- tool families (Tools/*.cpp) --------------------------------------------------------------
void register_app_tools(CommandCatalog& catalog);  // The app: app_state, app_wait, app_log, app_quit
void register_gui_tools(CommandCatalog& catalog);  // The GUI: widget_list, dialog_answer, widget_click, widget_set
// The menus and pickers a test copy holds: menu_list, menu_choose.
void register_held_tools(CommandCatalog& catalog);
struct PickerInfo;
// dialog_answer for the open file or folder picker (HeldTools.cpp): checks the path and hands it over.
ToolResult answer_held_picker(ToolContext& ctx, const nlohmann::json& args, const PickerInfo& info);
void register_view_tools(CommandCatalog& catalog); // The view: window_list, window_screenshot, view_set
// Edge: the project, its objects and its plates.
void register_project_tools(CommandCatalog& catalog); // Project: project_new, project_open, project_import, project_save, undo, redo
void register_object_tools(CommandCatalog& catalog);  // Objects: object_list, object_select, object_menu, object_menu_click
// The names of the icons beside an object list row's name, from the key its bitmap was composed under
// (ObjectDataViewModel::UpdateBitmapForNode): "warning", "cut", "filament_overrides" (the spool badge), and any
// other badge by its icon name. Empty for an empty key (the row shows no name icon). For tests.
std::vector<std::string> name_icons_from_key(std::string key, const std::string& warning_icon_name, bool has_lock, bool is_volume);
void register_scene_tools(CommandCatalog& catalog);   // Scene (Y2): add_shape, add_volume, transform_objects, set_instance_count, delete_objects
// Where add_volume puts a volume without a position: the centre of the object's parts, in object coordinates.
Vec3d object_parts_centre(const ModelObject& object);
void register_height_range_tools(CommandCatalog& catalog); // Height ranges (Y4) + VLH profile (PR-14)
void register_plate_tools(CommandCatalog& catalog);   // Plates: plate_list, plate_select, plate_slice, get_gcode_layers, plate_arrange
// Edge: what the Preview shows (PreviewTools.cpp): layer_command, get_gcode_text, get_layer_shape.
void register_preview_tools(CommandCatalog& catalog);
void register_export_tools(CommandCatalog& catalog);  // Export (Y6): export_gcode → mcp/out only
void register_painting_tools(CommandCatalog& catalog); // Painting (Y1): paint_facets, clear_painting, get_painting, apply_inset
// The paint-depth rule of paint_facets / clear_painting (PaintingTools.cpp): why the call is refused, or "" when it
// may go on. Under a bounded paint_depth_mode, painting an object that carries multi-material paint, or starting
// multi-material paint, is refused; clearing never is (owner D3, 2026-12-18). For tests.
std::string paint_depth_refusal(bool depth_bounded, bool object_mm_painted, bool multi_material_kind, bool clearing);
void register_preset_tools(CommandCatalog& catalog);  // Presets: vendor_list, preset_add_system, preset_list, preset_select, settings_get, settings_set
// Edge, settings reach (2026-12-12): settings_list_pages, settings_page_select, settings_groups,
// settings_group_fold, project_get_settings, project_set_settings.
void register_reach_tools(CommandCatalog& catalog);
// Edge: windows that only open next to a live printer, opened on sample data: skip_objects_sample.
void register_sample_tools(CommandCatalog& catalog);
// Edge: the pretend Bambu printer of a test copy (PretendPrinterTools.cpp): pretend_printer_load, _report, _state, _remove.
void register_pretend_printer_tools(CommandCatalog& catalog);
// Edge: the private phone hub of a test copy (PrivateHubTools.cpp): private_hub_state, _printers, _request.
void register_private_hub_tools(CommandCatalog& catalog);
// Edge: the app's own web pages (WebTools.cpp): web_list, web_read, web_click, web_set, web_scroll, web_wait.
void register_web_tools(CommandCatalog& catalog);
// Edge: the pointer and keys in the 3D view (CanvasTools.cpp): canvas_state, canvas_click, canvas_drag, canvas_key, and
// canvas_field_set, unlisted, for widget_set.
void register_canvas_tools(CommandCatalog& catalog);
// What view_set {gizmo} and the canvas commands call a tool of the 3D view, by its GLGizmosManager::EType: "move",
// "supports", "color"; "none" for Undefined and, the other way, Undefined for a name that is none.
std::string canvas_tool_name(int type);
int         canvas_tool_type(const std::string& name);

// ---- schema helpers (Tools/ToolsCommon.cpp) ---------------------------------------------------

using Property = std::pair<const char*, nlohmann::json>;

// {"type":"object","properties":{...},"required":[...],"additionalProperties":false}
nlohmann::json object_schema(std::initializer_list<Property> properties, std::vector<std::string> required = {});
nlohmann::json prop(const char* type, const std::string& description);
nlohmann::json enum_prop(std::vector<std::string> values, const std::string& description);

// Pure observation: listed, inline, read-only, inspect guard, not journaled.
NativeCommand inspect_tool(std::string name, std::string title, std::string description, nlohmann::json schema, CommandFn handler);
// A command that changes the app or the project: listed, a job (so a call that a dialog holds up answers
// blocked_by_dialog and goes on once dialog_answer ends the dialog), mutate guard (refused behind a modal dialog and
// inside another call), not journaled. `group` is the heading tool_list puts it under. A command that works on the
// project is refused with gcode_viewer while a sliced file is on screen (viewing_sliced_file(), gcode_viewer_rule()), in
// agent test mode: elsewhere project_open does not open one.
NativeCommand change_tool(std::string name, std::string title, std::string group, std::string description, nlohmann::json schema,
                          CommandFn handler);
// The Plater on screen, fetched anew in every UI closure: opening a project in the project strip can put another
// Plater there. Fails with not_ready before the main window is up. UI thread.
Plater& ui_plater();
// Whether a command that changes something runs while a .gcode file opened on its own is on screen. There is no project
// then: the app hides the 3D editor, greys its buttons and answers a dropped model with "Cannot add models when in
// preview mode!", and the commands that call Plater directly must not go around that. Unlisted is refused, and a test
// asks for every command to be listed.
enum class GcodeViewerRule { Runs, Refused, Unlisted };
GcodeViewerRule gcode_viewer_rule(const std::string& command);
// Whether what is on screen is a sliced file: a .gcode file opened on its own, or a .gcode.3mf that holds plates' G-code
// and no models. The app keeps its own save, add and slice controls off for both. UI thread.
bool viewing_sliced_file(Plater& plater);
// Fails with gcode_viewer while viewing_sliced_file(). UI thread.
void refuse_in_gcode_viewer();
// The G-code a plate has to show: its valid slice result, or the file open in the G-code viewer. nullptr when it has
// none. UI thread.
const GCodeProcessorResult* plate_gcode(Plater& plater, int plate);
// The pauses, custom G-code and filament changes of a plate's layers, as plate_list and layer_command give them
// (PreviewTools.cpp). UI thread.
nlohmann::json layer_commands_json(Plater& plater, int plate);
// Finds an object (and one of its instances) by ObjectID::id, as object_list counts them. For the call it is made in only.
// UI thread.
ObjectLookup object_lookup(Plater& plater);
// The selected printer, process and filament presets and which have unsaved edits, as preset_select replies them
// (`selection`), with `external`: the types whose selected preset came from a project file rather than the data
// folder's presets. UI thread.
nlohmann::json preset_selection_json();
// What the main window's 3D view shows, as app_state's `view` and view_set's reply give it: tab, user_mode, camera
// (type, zoom, forward) and on the Preview view_type plus the shown layers [first, last, count] with z. UI thread.
nlohmann::json view_state();
// ToolFailure with {"code": code} as its data.
[[noreturn]] void fail(const std::string& code, const std::string& message);

// Typed argument access with defaults; schema validation has already checked the types. arg_int() refuses a
// number that is no int. arg_string() gives the fallback for a missing or non-string member.
std::string arg_string(const nlohmann::json& args, const char* key, const std::string& fallback = {});
bool        arg_bool(const nlohmann::json& args, const char* key, bool fallback);
int         arg_int(const nlohmann::json& args, const char* key, int fallback);
double      arg_double(const nlohmann::json& args, const char* key, double fallback);

}}} // namespace Slic3r::GUI::Mcp
