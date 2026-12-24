// What the server says of itself in initialize and server/discover (server_info()): its name, version and the
// instructions text, which lives here.

#include "McpProtocol.hpp"

// Edge: our version macros live in common_func.hpp, which libslic3r.h includes; there is no libslic3r_version.h.
#include "libslic3r/libslic3r.h"

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

// Server instructions shown to the model; clients truncate them at 4096 characters. They hold what every command
// relies on and no one command's description can say once for all: what a command's own description says stays there.
// Edge: the text covers the commands EdgeSlicer registers (edge_commands()) and nothing else. Each phase of the port
// that adds commands adds their lines from upstream's text (OrcaSlicer #17819). tests/automation/test_edge_mcp.cpp
// checks that it names no command the port has left out.
const char* kInstructions =
    "EdgeSlicer, a 3D-printing slicer. This is a test copy in agent test mode: it runs on a scratch data folder and "
    "reaches nothing but this computer. Sends to printers, printer control, cloud sign-in, LAN discovery, downloads, "
    "update checks and opening a browser or another program are refused, whatever asks for them.\n"
    "Workflow: `app_wait {for:\"ready\"}` once, then `app_state` before and after acting; `app_log` when something "
    "looks wrong.\n"
    "- `widget_list` reads what is on screen as text (windows, fields, lists, menus), `window_list` the open "
    "windows; both only read. Inside the app, `widget_click {ref}` clicks a menu item, button, toggle, tab or label, "
    "`widget_set {ref, value}` sets a field, checkbox or combo as an edit by hand does, and `window_set` maximizes, "
    "restores, moves or sizes a window.\n"
    "- `window_screenshot {target}` pictures main, canvas, dialog or a window's ref from the app's own windows, never "
    "the screen; no file is saved.\n"
    "- `app_state.dialogs` lists open modal dialogs and their buttons; `widget_list {target:\"dialog\"}` reads the "
    "innermost and `dialog_answer {button}` presses a button, inside the app. While a dialog is open, commands that "
    "change the app are refused. A file or folder picker is cancelled as it opens.\n"
    "- The project: `project_new` (slot new: another strip tile), `project_open {path}`, `project_import {path}`, "
    "`project_save {name}`, `project_list` / `project_select` / `project_close` (strip tiles); `undo` / `redo` walk "
    "the project undo stack (not preset-scoped settings_set or preset_select). A path is only read, and only an "
    "absolute local file (no network path, no address); a save goes to <datadir>/mcp/out/ under the name given. "
    "An .obj/.gltf/.fbx import may open a colour dialog.\n"
    "- `object_list` / `object_select` and `plate_list` (with print_history) / `plate_select` "
    "read and pick; `object_menu` / `object_menu_click` a row's right-click menu; "
    "`add_shape`, `add_volume`, `transform_objects`, `set_instance_count`, `delete_objects` edit the scene (one undo "
    "step each); `add_height_range` / `move_height_range` / `delete_height_ranges` manage height bands; "
    "`get_layer_height_profile` / `set_layer_height_profile` (Adaptive/Smooth/Reset or raw pairs); `paint_facets` / "
    "`clear_painting` / `get_painting` paint by rule, not by brush (painting refuses under a bounded paint depth, "
    "clearing does not); `plate_arrange` packs a plate; `plate_slice` slices and waits (warnings as text, also in "
    "plate_list); `get_gcode_layers` reads per-layer times, tool changes and material slots; `export_gcode {name}` "
    "writes .gcode or .gcode.3mf to <datadir>/mcp/out/ only; `job_cancel` stops a slice.\n"
    "- `view_set` shows Prepare or Preview, turns and zooms the camera, picks the Preview's layers and "
    "view_type, and sets user_mode (simple/advanced/develop). `project_get_settings` / `project_set_settings` read and move a "
    "plate's prime tower and set flush volumes and filament map. Nothing sends or prints (Send to Bambu Connect "
    "is a stub: a file in <datadir>/mcp/out/, a stub history entry, no launch).\n"
    "- Presets: `vendor_list` / `preset_add_system` list and enable system printer models in this scratch datadir "
    "(no restart); `preset_list`, `preset_select`; `settings_get` / `settings_set {values}` "
    "edit the selected printer, process or filament preset as unsaved edits (never saved), or with `target` an "
    "object's, part's or height range's own settings; `settings_list_pages` / `settings_page_select` pick the "
    "sidebar's Global / Objects view and page. Keys that say where a printer is, run a program or name a file are "
    "refused, by widget_set too; settings_* never reach the app's preferences.\n"
    "- A command that would ask about unsaved changes refuses instead (`discard`). If the app asks something "
    "mid-command the reply is `blocked_by_dialog`: `dialog_answer`, then wait for the job.\n"
    "- `skip_objects_sample` opens the Device tab's Skip objects window on a sample plate (no "
    "printer; nothing is sent), right after the reply.\n"
    "- `app_quit` ends the copy cleanly; it refuses rather than open a dialog.\n"
    "- A long call returns `{status:\"running\", job}` and keeps running: never retry it; "
    "`app_wait {for:\"job\", job}` waits for it.";

} // namespace

ServerInfo server_info()
{
    ServerInfo info;
    info.version      = Snapmaker_VERSION; // Edge: the app version (2.4.x); SLIC3R_VERSION is the inherited base version
    info.instructions = kInstructions;
    return info;
}

}}} // namespace Slic3r::GUI::Mcp
