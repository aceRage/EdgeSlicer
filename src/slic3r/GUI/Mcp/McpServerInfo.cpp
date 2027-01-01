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
    "EdgeSlicer, a 3D-printing slicer. A test copy in agent test mode: it runs on a scratch data folder and "
    "reaches only this computer. Sends to printers, printer control, cloud sign-in, LAN discovery, downloads, "
    "update checks and opening browsers or programs are refused.\n"
    "`app_wait {for:\"ready\"}` once, then `app_state` before and after acting; `app_log` if something "
    "looks wrong.\n"
    "- `widget_list` reads the screen as text (windows, fields, lists, menus), `window_list` the open "
    "windows. `widget_click {ref}` clicks a menu item, button, toggle, tab or label (`button` right: menu; wheel: scroll), "
    "`widget_set {ref, value}` sets a field, checkbox or combo, `widget_key` presses a key, `window_set` sizes a window.\n"
    "- The app's own web pages (Home, setup wizard, Stream): `web_list`, `web_read`, `web_click {ref}`, "
    "`web_set {ref, value}`, `web_scroll`, `web_wait`. Other sites, sign-in pages and secrets are refused.\n"
    "- `window_screenshot {target}` pictures main, canvas, dialog or a window's ref.\n"
    "- `app_state.dialogs` lists open dialogs and buttons; `widget_list {target:\"dialog\"}` reads the "
    "innermost, `dialog_answer {button}` presses one. While one is open, changes "
    "are refused. A file or folder picker waits for `dialog_answer {path}` or `{button:\"cancel\"}`, a "
    "popup menu for `menu_choose` (`menu_list` reads it).\n"
    "- The project: `project_new` (slot new: another strip tile), `project_open {path}` (.3mf, .gcode), `project_import {path}`, "
    "`project_save {name}`, `project_list` / `project_select` / `project_close`; `undo` / `redo` walk "
    "the undo stack (not preset edits). A path, a picker's too, is only "
    "read, and only an absolute local file; a save goes to <datadir>/mcp/out/ under the name given.\n"
    "- `object_list` / `object_select` and `plate_list` / `plate_select` "
    "read and pick; `object_menu` / `object_menu_click`: a row's menu; "
    "`add_shape`, `add_volume`, `transform_objects`, `set_instance_count`, `delete_objects` edit the scene; "
    "`add_height_range` / `move_height_range` / `delete_height_ranges` manage height bands; "
    "`get_layer_height_profile` / `set_layer_height_profile`; `paint_facets` / "
    "`clear_painting` / `get_painting` paint by rule; "
    "`plate_add` / `plate_delete`; `plate_arrange` packs a plate; `plate_slice` slices and waits; "
    "`layer_command` sets a pause, G-code or filament change at a layer; "
    "`get_gcode_layers` / `get_gcode_text` read the G-code; `export_gcode {name}` "
    "writes it to <datadir>/mcp/out/; `job_cancel` stops a slice.\n"
    "- `view_set` shows Prepare or Preview, sets the camera, the Preview's layers, "
    "view_type, user_mode and settings_view. `project_get_settings` / `project_set_settings` read and move a "
    "plate's prime tower and set its type, flush volumes and filament map. Send to Bambu Connect "
    "only writes a file to <datadir>/mcp/out/.\n"
    "- The 3D view: `canvas_state` reads the tool, handles and what is under a place; `canvas_click`, "
    "`canvas_drag` and `canvas_key` use mouse and keys there; `view_set {gizmo}` opens a tool.\n"
    "- Presets: `vendor_list` / `preset_add_system` list and enable system printer models; "
    "`preset_list`, `preset_select`; `settings_get` / `settings_set {values}` "
    "edit the selected printer, process or filament preset, never saved, or with `target` an "
    "object's, part's or height range's own settings; `settings_list_pages` / `settings_page_select` pick the "
    "sidebar's Global / Objects view and page, `settings_groups` / `settings_group_fold` its "
    "groups. Keys that say where a printer is, run a program or name a file are "
    "refused, by widget_set too; settings_* never reach the app's preferences.\n"
    "- A command that would ask about unsaved changes refuses instead (`discard`). If the app asks something "
    "mid-command the reply is `blocked_by_dialog`: `dialog_answer`, then wait for the job.\n"
    "- `skip_objects_sample` opens Skip objects on a sample plate. "
    "`pretend_printer_load` puts a pretend Bambu printer there (`pretend_printer_report`, `pretend_printer_state`, "
    "`pretend_printer_remove`). Nothing is sent.\n"
    "- `app_quit` ends the copy.\n"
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
