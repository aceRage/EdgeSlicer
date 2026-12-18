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
    "Workflow: `app_wait {for:\"ready\"}` once after start, then `app_state` (ready? which presets, plates, dialogs?) "
    "before and after acting, and `app_log` when something looks wrong.\n"
    "- `widget_list` reads what is on screen as text (windows, fields, lists, menus) and `window_list` the open "
    "windows; both only read. `widget_click {ref}` clicks a menu item, button, toggle or tab inside the app and "
    "`widget_set {ref, value}` gives a field, checkbox or combo box a value as an edit by hand does.\n"
    "- `window_screenshot {target}` returns a picture (main, canvas, dialog or a window's ref) made from the app's "
    "own windows, never from the screen; the app saves no file.\n"
    "- `app_state.dialogs` lists the open modal dialogs with their buttons; `widget_list {target:\"dialog\"}` reads "
    "the innermost one and `dialog_answer {button}` presses one of its buttons, inside the app. While a dialog is "
    "open, commands that change the app are refused. A file or folder picker never opens here: it is cancelled as "
    "it opens.\n"
    "- The project: `project_new`, `project_open {path}`, `project_import {path}`, `project_save {name}`; `undo` / "
    "`redo` walk the project undo stack (not preset-scoped settings_set or preset_select). A path is only read, and "
    "only a local file (no network path, no address); a save goes to <datadir>/mcp/out/ under the name given. "
    "`object_list` / `object_select` and `plate_list` / `plate_select` read and pick; `add_shape`, `add_volume`, "
    "`transform_objects`, `set_instance_count` and `delete_objects` edit the scene (each one undo step); "
    "`add_height_range` / `move_height_range` / `delete_height_ranges` manage object height bands (options via "
    "`settings_set` target height_range); `paint_facets` / `clear_painting` / `get_painting` paint by rule, not "
    "by brush (painting refuses under a bounded paint depth, clearing does not); `plate_arrange` packs one plate; "
    "`plate_slice` slices and waits (warnings as text, also in plate_list); `get_gcode_layers` reads per-layer "
    "times, tool changes and material slots; `export_gcode {name}` writes the plate's .gcode or .gcode.3mf to "
    "<datadir>/mcp/out/ only; `job_cancel` stops a running slice; `view_set` shows Prepare or Preview, turns and "
    "zooms the camera, picks the Preview's layers and colour-by view type, and switches Simple/Advanced user_mode; "
    "`project_get_settings` / `project_set_settings` read and "
    "change a plate's prime tower and project flush / filament-map keys. Nothing sends or prints.\n"
    "- Presets: `vendor_list` lists system vendors and which models are enabled; `preset_add_system {vendor, model?, "
    "nozzle?}` enables system printer models in this scratch datadir so they appear in `preset_list` / "
    "`preset_select` without a restart. `preset_list {type}` and `preset_select {type, name}`; `settings_get` / "
    "`settings_set {values}` read and edit the selected printer, process or filament preset (unsaved edits, never "
    "saved as a preset), or with `target` an object's, part's or height range's own settings. "
    "`settings_list_pages` / `settings_page_select` show the sidebar's Global / Objects switch and settings pages. "
    "Keys that say where a printer is, run a program or name a file are refused; the app's preferences cannot be "
    "reached.\n"
    "- A command that would ask about unsaved changes refuses instead (`discard`). When the app itself asks "
    "something mid-command the reply is `blocked_by_dialog`: answer with `dialog_answer`, then wait for the job.\n"
    "- `skip_objects_sample {printer_type, state}` opens the Device tab's Skip objects window on a sample plate, "
    "for reading and pictures without a printer; nothing is sent. It opens right after the reply.\n"
    "- `app_quit` ends the copy cleanly; it refuses rather than open a dialog.\n"
    "- A call that takes long returns `{status:\"running\", job}`. It keeps running: never retry it; "
    "`app_wait {for:\"job\", job}` waits for its result.\n"
    "- Paths are absolute.";

} // namespace

ServerInfo server_info()
{
    ServerInfo info;
    info.version      = Snapmaker_VERSION; // Edge: the app version (2.4.x); SLIC3R_VERSION is the inherited base version
    info.instructions = kInstructions;
    return info;
}

}}} // namespace Slic3r::GUI::Mcp
