// The project: new, open, import, save.
// Edge, the MCP port (OrcaSlicer #17819): project_new, project_open, project_import and project_save,
// under upstream's names. Upstream's versions sit on its Operations layer (ProjectOps) and take any absolute path
// for reading and writing. These call Plater's own functions and follow EdgeSlicer's file rules (McpFileRules.hpp):
//
//  - A caller's path is only read. project_open copies the file to <datadir>/mcp/in/ and opens the copy, so the
//    project's own file, the one File > Save, the unsaved-changes dialog's Save and a quit would write, lies in the
//    scratch data folder, never where the caller's file is. A copy is removed when project_new or project_open
//    puts another project in its place and when the app exits, unless the app saved into it (McpInbox.hpp).
//  - project_save takes a name and writes <datadir>/mcp/out/<name>.3mf. No command takes a place to write to.
//  - A path on another machine, a device path and an address are refused before the file system is asked, and
//    again on the path the file system resolves the given one to.
//
// Dialogs: nothing here answers a dialog. What would ask about unsaved changes is refused up front (`discard`).
// A dialog the load itself opens (settings the file carries, units, a part too small) holds the call up: the reply
// is `blocked_by_dialog` naming it, and the call goes on once dialog_answer ends it.
//
// Edge (mcp gaps PR-03): undo / redo call Plater::undo / redo (Edge UndoRedo::SnapshotType: Action /
// GizmoAction / ProjectSeparator modify the project; Selection-only steps are skipped as the UI does).
// Preset-scoped settings_set and preset_select do not take undo snapshots (same as Prusa set_config /
// select_preset); object/part/height_range settings_set and project_import do.
//
// Edge (mcp gaps PR-10): project_list / project_select / project_close drive the project strip tiles
// (switch and close without asking); project_new {slot:"new"} opens another Untitled tile.
//
// Not ported: project_export and every other export, project_info.

#include "slic3r/GUI/Mcp/McpFileRules.hpp"
#include "slic3r/GUI/Mcp/McpInbox.hpp"
#include "slic3r/GUI/Mcp/McpLocalFile.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/ProjectStrip.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <nlohmann/json.hpp>

#include <wx/string.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;
namespace fs = boost::filesystem;

namespace {

void refuse_file(const FileRefusal& refusal)
{
    if (refusal)
        fail(refusal.code, refusal.message);
}

// The caller's path as an existing local file, every link on the way judged before it is followed
// (resolve_local_file), so a link, a mapped drive or a mounted share that leads to another machine is refused. Any
// thread.
fs::path local_file_to_read(const std::string& given, FileUse use)
{
    LocalFile file = resolve_local_file(given, use, system_remote_probe());
    refuse_file(file.refusal);
    return std::move(file.path);
}

fs::path mcp_dir(const char* name) { return path_from_utf8(Slic3r::data_dir()) / "mcp" / name; }

// Whether `dir` is, once links are followed, the folder <datadir>/mcp/<name> and nothing else.
bool is_own_mcp_dir(const fs::path& dir, const char* name)
{
    boost::system::error_code ec;
    const fs::path real = fs::canonical(dir, ec);
    if (ec)
        return false;
    const fs::path base = fs::canonical(path_from_utf8(Slic3r::data_dir()), ec);
    if (ec)
        return false;
    return path_compare_key(real) == path_compare_key(base / "mcp" / name);
}

std::string project_file(Plater& plater) { return std::string(plater.get_project_filename(".3mf").ToUTF8().data()); }

void refuse_while_busy(Plater& plater)
{
    if (plater.is_background_process_slicing())
        fail("slicing", "A slice is running: wait for it (app_wait) first");
}

// What new and open would otherwise ask a person about.
void refuse_unsaved(Plater& plater, bool discard, const char* what)
{
    if (discard)
        return;
    const bool project = plater.is_project_dirty() && !plater.model().objects.empty();
    const bool presets = wxGetApp().has_current_preset_changes();
    if (project || presets)
        throw ToolFailure(std::string("The ") + (project ? "project" : "presets") + " have unsaved changes, which " + what +
                              " would drop. Save first (project_save), or pass discard: true.",
                          {{"code", "unsaved_changes"}, {"project", project}, {"presets", presets}});
}

json project_json(Plater& plater)
{
    return {{"project", project_file(plater)},
            {"dirty", plater.is_project_dirty()},
            {"objects", plater.model().objects.size()},
            {"plates", plater.get_partplate_list().get_plate_count()}};
}

ProjectStrip& ui_project_strip()
{
    MainFrame* frame = wxGetApp().mainframe;
    if (frame == nullptr)
        fail("not_ready", "The main window is not up yet");
    ProjectStrip* strip = frame->project_strip();
    if (strip == nullptr)
        fail("not_ready", "The project strip is not up yet");
    return *strip;
}

json project_tile_json(const ProjectStrip::ProjectTile& tile)
{
    return {{"id", tile.id},
            {"name", tile.name},
            {"path", tile.path},
            {"active", tile.active},
            {"dirty", tile.dirty},
            {"empty", tile.empty},
            {"slicing", tile.slicing},
            {"plates_with_objects", tile.plates_with_objects},
            {"plates_sliced", tile.plates_sliced}};
}

json project_list_json(ProjectStrip& strip)
{
    json list = json::array();
    int  active = -1;
    for (const ProjectStrip::ProjectTile& tile : strip.project_tiles()) {
        if (tile.active)
            active = tile.id;
        list.push_back(project_tile_json(tile));
    }
    const std::size_t count = list.size();
    return {{"projects", std::move(list)}, {"active", active}, {"count", count}};
}

// Brings the 3D view up: Plater::load_gcode() would otherwise put the file off to a later event, past the command.
void wait_for_canvas(ToolContext& ctx)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    for (;;) {
        const bool up = ctx.run_ui([]() -> json {
            GLCanvas3D* canvas = ui_plater().get_current_canvas3D();
            if (canvas != nullptr && canvas->is_initialized())
                return true;
            MainFrame* frame = wxGetApp().mainframe;
            if (frame == nullptr)
                return false;
            frame->select_tab(MainFrame::tp3DEditor);
            if (canvas = ui_plater().get_current_canvas3D(); canvas != nullptr && !GLCanvas3D::is_frame_in_progress())
                canvas->render();
            return canvas != nullptr && canvas->is_initialized();
        }).get<bool>();
        if (up)
            return;
        if (ctx.cancelled())
            fail("cancelled", "The call was stopped (job_cancel, or the app is closing)");
        if (std::chrono::steady_clock::now() >= until)
            fail("not_ready", "The 3D view is not up yet: try again");
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// After a .gcode.3mf file was opened: {view, slicing?} once the Preview has the layers. The app reads the G-code in the
// background, as a slice that starts a moment after the load. A plate without G-code never gets any layers: that is taken
// for one after 3 s without a slice. `slicing` is true when it still runs after 30 s, or when the call was stopped.
json wait_for_plate_gcode(ToolContext& ctx)
{
    const auto start = std::chrono::steady_clock::now();
    for (;;) {
        json       now    = ctx.run_ui([]() -> json { return {{"view", view_state()}, {"slicing", ui_plater().is_background_process_slicing()}}; });
        const bool busy   = now["slicing"].get<bool>();
        const auto waited = std::chrono::steady_clock::now() - start;
        if (!busy && (now["view"].contains("layers") || waited >= std::chrono::seconds(3))) {
            now.erase("slicing");
            return now;
        }
        if (ctx.cancelled() || waited >= std::chrono::seconds(30))
            return now;
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }
}

// project_open's second half for a .gcode file: `copy` in the G-code viewer. UI thread.
json open_gcode(const fs::path& copy, const fs::path& source)
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "A .gcode file is opened in agent test mode only");
    const bool shown = ui_plater().load_gcode_unprompted(wxString::FromUTF8(path_to_utf8(copy).c_str()));
    Plater&    now   = ui_plater();
    if (!shown)
        fail("load_failed", "The file holds no G-code the viewer can show. The project that was open is closed: project_new or project_open");
    // The copies of what this one replaced.
    inbox_copies().remove(path_from_utf8(Slic3r::data_dir()), copy);
    json out                   = project_json(now);
    out["source"]              = path_to_utf8(source);
    out["gcode_viewer"]        = true;
    out["file_settings"]       = now.gcode_settings_loaded();
    out["selection"]           = preset_selection_json();
    out["view"]                = view_state();
    return out;
}

} // namespace

void register_project_tools(CommandCatalog& catalog)
{
    NativeCommand fresh = change_tool(
        "project_new", L("New project"), "Project",
        "Start an empty project. With `slot` \"replace\" (default) it empties the project on screen. With `slot` "
        "\"new\" it always opens another Untitled tile in the project strip (even when the active tile is already "
        "blank Untitled — unlike the strip's + button, which reuses that blank), keeping the previous project open "
        "with its unsaved changes. Replace is refused with code unsaved_changes while the project or the presets have "
        "unsaved changes, unless `discard` is true: the command never asks, and never saves. New is refused with "
        "too_many_projects when as many projects are open as Preferences > Project allows (close one with "
        "project_close; nothing is closed for you), and with busy (`reason`) when the active project cannot be left. "
        "New is also refused with project_switching while a strip switch is running. The printer, process and filament "
        "selection stays on replace; a new strip slot starts as File > New does.",
        object_schema({{"discard", prop("boolean", "Drop unsaved changes of the project and the presets; default false.")},
                       {"slot", enum_prop({"replace", "new"}, "replace (default): empty the current project; new: another strip tile.")}}),
        [](const json& args, ToolContext& ctx) {
            const bool        discard = arg_bool(args, "discard", false);
            const std::string slot    = arg_string(args, "slot", "replace");
            return ToolResult::ok(ctx.run_ui([discard, slot] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                if (slot == "new") {
                    // The active project stays open as it is (unsaved edits included), as with the strip's "+": no
                    // unsaved-changes refusal here.
                    ProjectStrip& strip = ui_project_strip();
                    if (strip.switching())
                        fail("project_switching", "A project switch is running; try again when it is done");
                    // Review fix 2026-12-18: at the cap the strip would ask which project to close (make_room, a
                    // dialog that closes a project the agent did not choose). Refuse instead; nothing is closed.
                    if (strip.at_open_cap())
                        throw ToolFailure("As many projects are open as Preferences > Project allows: close one with "
                                          "project_close first",
                                          {{"code", "too_many_projects"}, {"count", strip.project_count()}});
                    if (const wxString why = plater.project_swap_blocker(); !why.empty())
                        throw ToolFailure("The active project cannot be left now: " + std::string(why.ToUTF8().data()),
                                          {{"code", "busy"}, {"reason", std::string(why.ToUTF8().data())}});
                    const size_t before = strip.project_count();
                    // force_new_slot: UI "+" reuses a blank Untitled; agents asked for another tile.
                    strip.new_project(/*force_new_slot=*/true);
                    if (strip.project_count() <= before)
                        fail("busy", "Could not open another project tile");
                    return project_list_json(ui_project_strip());
                }
                refuse_unsaved(plater, discard, "a new project");
                plater.new_project(true);
                // The copies project_open made are of projects no longer on screen.
                inbox_copies().remove(path_from_utf8(Slic3r::data_dir()));
                return project_json(ui_plater());
            }));
        });
    catalog.add(fresh);

    NativeCommand open = change_tool(
        "project_open", L("Open project"), "Project",
        "Open a .3mf project in place of the one on screen. `path` is a full path to a local file, which is only "
        "read: the app copies it to <datadir>/mcp/in/ and opens the copy, so a later save never writes where your "
        "file is (`project` in the reply is the copy, `source` your file). Refused: a path on another machine "
        "(\\\\server\\share, a mapped network drive, a link that leads to one), an address (nothing is downloaded), "
        "a relative path. Refused with unsaved_changes while the project or the presets have "
        "unsaved changes, unless `discard` is true. If the file makes the app ask something (settings it carries, a "
        "printer it was made for), the reply is blocked_by_dialog: answer with dialog_answer, then app_wait the job. "
        "The copy is removed when project_new or project_open replaces the project and when the app exits, unless "
        "the app saved into it: use project_save for a file to keep.\n"
        "Presets: with `presets` \"project\" (default) the project opens on the printer, process and filaments it was "
        "made with, as a person gets when Preferences' \"keep my printer when opening a project\" is off; \"preferences\" "
        "follows the data folder's Preferences (on by default, which switches back to the printer selected before). The "
        "reply's `selection` says what is selected afterwards, with `external`: the types whose preset came from the "
        "file because the data folder has no such preset (its vendor is not installed, for example).\n"
        "A .gcode file (such as export_gcode writes) opens in the G-code viewer, in agent test mode only, by the same path rules and as a copy "
        "too: the reply has `gcode_viewer` true, `view` (the Preview's layers) and `file_settings`, whether the file's own settings are "
        "selected as presets. The project on screen is closed for it, and also when the file turns out to hold no G-code (load_failed, once "
        "the app's message is closed: dialog_answer {button: \"close\"}). view_set, "
        "get_gcode_layers, get_gcode_text and plate_list read it; what works on a project is refused with gcode_viewer "
        "until project_new or project_open. It cannot be sent. `presets` does not apply.\n"
        "A .gcode.3mf file (a sliced project, such as export_gcode writes) opens as File > Open Project opens it, in agent test "
        "mode only: its printer and presets are selected (`presets` applies), its plates show their G-code, and the reply has `gcode_viewer` true "
        "and `view`, once the G-code is read (`slicing` true: it still is, app_wait {for: \"idle\"}). The same commands read it and the same are refused. One that also holds its models opens as a project "
        "(`gcode_viewer` false).",
        object_schema({{"path", prop("string", "Full path of a local .3mf project file, or of a .gcode or .gcode.3mf file.")},
                       {"discard", prop("boolean", "Drop unsaved changes of the project and the presets; default false.")},
                       {"presets", enum_prop({"project", "preferences"}, "Whose printer the project opens on; default project.")}},
                      {"path"}),
        [](const json& args, ToolContext& ctx) {
            const std::string given   = arg_string(args, "path");
            const bool        discard = arg_bool(args, "discard", false);
            const bool        own     = arg_string(args, "presets", "project") == "project";
            const FileUse     use     = project_open_use(given, AgentTestMode::enabled());
            const fs::path    source  = local_file_to_read(given, use);
            // Refused before anything is copied.
            ctx.run_ui([discard] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                refuse_unsaved(plater, discard, "opening a project");
                return json();
            });
            std::string    why;
            const fs::path copy = copy_into_inbox(path_from_utf8(Slic3r::data_dir()), source, why);
            if (copy.empty())
                fail("copy_failed", "Could not copy the file into the data folder: " + why);
            inbox_copies().add(copy);
            if (use == FileUse::ViewGcode)
                wait_for_canvas(ctx);
            json opened = ctx.run_ui([discard, copy, source, own, use] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                refuse_unsaved(plater, discard, "opening a project");
                if (use == FileUse::ViewGcode)
                    return open_gcode(copy, source);
                // Edge, settings reach: a person who answers "the project's presets" has keep_printer_on_open off. The
                // preference is put back as it was once the load is done (the load switches printers inside it).
                AppConfig*        config   = wxGetApp().app_config;
                const std::string kept     = config != nullptr ? config->get("keep_printer_on_open") : std::string();
                const bool        flip     = own && config != nullptr && kept != "false";
                if (flip)
                    config->set("keep_printer_on_open", "false");
                ScopeGuard restore([config, kept, flip] {
                    if (flip)
                        config->set("keep_printer_on_open", kept);
                });
                const bool loaded = plater.load_project_unprompted(wxString::FromUTF8(path_to_utf8(copy).c_str()));
                restore.reset();
                if (flip)
                    config->set("keep_printer_on_open", kept);
                Plater&    now    = ui_plater();
                boost::system::error_code ig;
                const fs::path            current = path_from_utf8(project_file(now));
                if (!loaded || current.empty() || !fs::equivalent(current, copy, ig) || ig)
                    fail("load_failed", "The project did not load");
                // The copies of the projects this one replaced.
                inbox_copies().remove(path_from_utf8(Slic3r::data_dir()), copy);
                json out         = project_json(now);
                out["source"]    = path_to_utf8(source);
                out["presets"]   = own ? "project" : "preferences";
                out["selection"] = preset_selection_json();
                if (use == FileUse::ViewSliced)
                    out["gcode_viewer"] = viewing_sliced_file(now);
                return out;
            });
            if (use == FileUse::ViewSliced)
                opened.update(wait_for_plate_gcode(ctx));
            return ToolResult::ok(std::move(opened));
        });
    catalog.add(open);

    NativeCommand import = change_tool(
        "project_import", L("Import model"), "Project",
        "Add a model file's objects to the project on screen: .stl, .step / .stp, .amf, .obj, .gltf / .glb, .fbx (when "
        "the build has the texture import), or a .3mf read for its geometry only (its settings, plates and presets are "
        "not taken). `path` is a full path to a local file, which is only read, in place. The files an .obj, .gltf or "
        ".fbx names (.mtl, images, .bin buffers, textures) are read only from that file's own folder. Refused: a path "
        "on another machine, an address, a sliced file, archives. The reply lists the objects added, by their index in "
        "object_list. If the file makes the app ask something (units, a part too small, several parts, the colour "
        "dialog of an .obj / .gltf, the Texture-to-Multicolor dialog of an .fbx), the reply is blocked_by_dialog: "
        "answer it (widget_list {target:\"dialog\"}, widget_click, dialog_answer), then app_wait the job.",
        object_schema({{"path", prop("string", "Full path of a local model file.")}}, {"path"}),
        [](const json& args, ToolContext& ctx) {
            const std::string given  = arg_string(args, "path");
            const fs::path    source = local_file_to_read(given, FileUse::ImportModel);
            return ToolResult::ok(ctx.run_ui([source] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                const size_t                before = plater.model().objects.size();
                const std::vector<fs::path> files{source};
                std::vector<size_t>         added;
                {
                    // As File > Import does: one undo step, which is also what marks the project as changed.
                    Plater::TakeSnapshot snapshot(&plater, "Import Objects: " + path_to_utf8(source.filename()));
                    added = plater.load_files(files, LoadStrategy::LoadModel);
                }
                Plater&                     now   = ui_plater();
                if (added.empty() && now.model().objects.size() <= before)
                    fail("import_failed", "Nothing was imported from that file");
                json objects = json::array();
                for (size_t i = before; i < now.model().objects.size(); ++i)
                    objects.push_back({{"index", i}, {"name", now.model().objects[i]->name}});
                json out     = project_json(now);
                out["added"] = std::move(objects);
                out["source"] = path_to_utf8(source);
                if (MainFrame* frame = wxGetApp().mainframe)
                    frame->select_tab(MainFrame::tp3DEditor);
                return out;
            }));
        });
    catalog.add(import);

    NativeCommand save = change_tool(
        "project_save", L("Save project"), "Project",
        "Save the project as <datadir>/mcp/out/<name>.3mf, which becomes the project's own file. `name` is a file name "
        "(letters, digits, space, '-', '_', '.'), never a path: no command writes to a place the caller picks, and a "
        "file opened from elsewhere is never written over. An existing file of that name is replaced only with "
        "`overwrite` true. Refused for an empty project. The reply's `project` is the full path, which project_open "
        "takes. With `copy` true it writes the same file the File menu's \"Copy project to...\" writes: the project keeps "
        "its own file, name and state, and the reply's `project` stays the project's own file.",
        object_schema({{"name", prop("string", "File name, with or without .3mf.")},
                       {"overwrite", prop("boolean", "Replace an existing file of that name; default false.")},
                       {"copy", prop("boolean", "Write a copy and leave the open project as it is; default false.")}},
                      {"name"}),
        [](const json& args, ToolContext& ctx) {
            std::string file_name;
            refuse_file(check_save_name(arg_string(args, "name"), file_name));
            const bool     overwrite = arg_bool(args, "overwrite", false);
            const bool     as_copy   = arg_bool(args, "copy", false);
            const fs::path dir       = mcp_dir("out");
            boost::system::error_code ec;
            fs::create_directories(dir, ec);
            if (!is_own_mcp_dir(dir, "out"))
                fail("save_failed", "The data folder's mcp/out is not a plain folder of the data folder");
            const fs::path target = dir / path_from_utf8(file_name);
            return ToolResult::ok(ctx.run_ui([target, overwrite, as_copy] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                if (plater.model().objects.empty())
                    fail("empty_project", "The project is empty: there is nothing to save");
                boost::system::error_code ig;
                const fs::path            current = path_from_utf8(project_file(plater));
                const bool                same    = !current.empty() && fs::exists(current, ig) && fs::equivalent(current, target, ig);
                if (fs::exists(target, ig) && !same && !overwrite)
                    fail("exists", "A project of that name is there already: pass overwrite: true, or another name");
                if (as_copy) {
                    if (fs::exists(target, ig) && !overwrite)
                        fail("exists", "A file of that name is there already: pass overwrite: true, or another name");
                    if (!plater.copy_project_to(target))
                        fail("save_failed", "The copy was not saved");
                    json out     = project_json(plater);
                    out["copy"]  = path_to_utf8(target);
                    out["bytes"] = fs::exists(target, ig) ? json(std::uintmax_t(fs::file_size(target, ig))) : json(nullptr);
                    return out;
                }
                const wxString old_name = plater.get_project_filename(".3mf");
                const bool     old_zip  = plater.opened_from_zip();
                plater.set_project_filename(wxString::FromUTF8(path_to_utf8(target).c_str()));
                plater.set_opened_from_zip(false);
                if (plater.save_project(false) != wxID_YES) {
                    plater.set_project_filename(old_name);
                    plater.set_opened_from_zip(old_zip);
                    fail("save_failed", "The project was not saved");
                }
                json out     = project_json(plater);
                out["bytes"] = fs::exists(target, ig) ? json(std::uintmax_t(fs::file_size(target, ig))) : json(nullptr);
                return out;
            }));
        });
    catalog.add(save);

    NativeCommand list_strip = inspect_tool(
        "project_list", L("List open projects"),
        "The project strip's open projects in strip order: each `id` (stable while the tile is open), `name`, `path` "
        "(empty for Untitled), `active`, `dirty`, `empty`, `slicing`, `plates_with_objects`, `plates_sliced`. Also "
        "`active` (the active tile's id) and `count`. It only reads; switch with project_select, close with "
        "project_close, open another tile with project_new {slot:\"new\"}.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] { return project_list_json(ui_project_strip()); }));
        });
    list_strip.group = "Project";
    catalog.add(list_strip);

    NativeCommand select_strip = change_tool(
        "project_select", L("Switch project"), "Project",
        "Make a project strip tile the active one, as a click on it does. `id` is from project_list. Refused with "
        "no_such_project, project_switching (a switch is already running), or busy (a job or open tool holds the "
        "current project: the reply's `reason` says why). No dialog.",
        object_schema({{"id", {{"type", "integer"}, {"minimum", 0}, {"description", "Project id from project_list."}}}}, {"id"}),
        [](const json& args, ToolContext& ctx) {
            const int id = arg_int(args, "id", -1);
            return ToolResult::ok(ctx.run_ui([id] {
                ProjectStrip& strip = ui_project_strip();
                if (strip.switching())
                    fail("project_switching", "A project switch is running; try again when it is done");
                bool found = false;
                for (const ProjectStrip::ProjectTile& tile : strip.project_tiles())
                    if (tile.id == id) {
                        found = true;
                        break;
                    }
                if (!found)
                    fail("no_such_project", "No open project with id " + std::to_string(id));
                if (strip.active_project_id() != id) {
                    Plater& plater = ui_plater();
                    const wxString why = plater.project_swap_blocker();
                    if (!why.empty())
                        throw ToolFailure("The active project cannot be left now: " + std::string(why.ToUTF8().data()),
                                          {{"code", "busy"}, {"reason", std::string(why.ToUTF8().data())}});
                    if (!strip.select_project(id))
                        fail("busy", "Could not switch to that project");
                }
                return project_list_json(ui_project_strip());
            }));
        });
    catalog.add(select_strip);

    NativeCommand close_strip = change_tool(
        "project_close", L("Close project"), "Project",
        "Close a project strip tile. `id` is from project_list. Never asks: when the project is dirty or slicing, "
        "pass `discard: true` to drop changes / stop the slice and close; otherwise refused with unsaved_changes or "
        "slicing. Closing the last project leaves one empty Untitled tile (as the strip does). Refused with "
        "no_such_project, project_switching, or busy.",
        object_schema({{"id", {{"type", "integer"}, {"minimum", 0}, {"description", "Project id from project_list."}}},
                       {"discard", prop("boolean", "Drop unsaved changes and stop a running slice; default false.")}},
                      {"id"}),
        [](const json& args, ToolContext& ctx) {
            const int  id      = arg_int(args, "id", -1);
            const bool discard = arg_bool(args, "discard", false);
            return ToolResult::ok(ctx.run_ui([id, discard] {
                ProjectStrip& strip = ui_project_strip();
                if (strip.switching())
                    fail("project_switching", "A project switch is running; try again when it is done");
                ProjectStrip::ProjectTile target;
                bool found = false;
                for (const ProjectStrip::ProjectTile& tile : strip.project_tiles())
                    if (tile.id == id) {
                        target = tile;
                        found  = true;
                        break;
                    }
                if (!found)
                    fail("no_such_project", "No open project with id " + std::to_string(id));
                if (target.dirty && !discard)
                    fail("unsaved_changes", "That project has unsaved changes: pass discard: true to close without saving");
                if (target.slicing && !discard)
                    fail("slicing", "That project is slicing: pass discard: true to stop it and close");
                if (target.active) {
                    const wxString why = ui_plater().project_swap_blocker();
                    if (!why.empty())
                        throw ToolFailure("The active project cannot be closed now: " + std::string(why.ToUTF8().data()),
                                          {{"code", "busy"}, {"reason", std::string(why.ToUTF8().data())}});
                }
                // The checks above cover what close_project_no_ask refuses; a false here is a change in between.
                if (!strip.close_project_no_ask(id, discard))
                    fail("busy", "Could not close that project now (its state changed); call project_list and try again");
                return project_list_json(ui_project_strip());
            }));
        });
    catalog.add(close_strip);

    NativeCommand undo_cmd = change_tool(
        "undo", L("Undo"), "Project",
        "Reverts the last project-modifying undo step of the current project (the same stack the Undo button "
        "uses; Edge SnapshotType Action / GizmoAction / ProjectSeparator). Selection-only steps are skipped, as "
        "in the app. Does not revert preset-scoped settings_set edits or preset_select: those stay as unsaved "
        "preset edits. Object, part and height_range settings_set and project_import each take one undo step and "
        "are reverted; preset_add_system is not. Refused with nothing_to_undo when nothing was undone (empty stack, "
        "only selection steps left), and with slicing while a slice or UI job is running. Works from any tab and "
        "does not switch to Prepare.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater& plater = ui_plater();
                if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
                    fail("slicing", "A slice or job is running: wait for it (app_wait) first");
                // Stack check (not Plater::can_undo): that also requires the Prepare 3D tab.
                if (!plater.undo_redo_stack_main().has_undo_snapshot())
                    fail("nothing_to_undo", "There is nothing to undo");
                // Review fix: Plater::undo returns without a word when no project-changing step is left (only
                // selection steps), when a job blocks it, or when the view does not allow that step. The stack's
                // active snapshot moves only when something was undone.
                const size_t before = plater.undo_redo_stack_main().active_snapshot_time();
                plater.undo();
                if (plater.undo_redo_stack_main().active_snapshot_time() == before)
                    fail("nothing_to_undo", "Nothing was undone: no project-changing step is left (selection steps do not count), "
                                            "or the app did not allow it in the current view");
                // The snapshot undo went back to carries the name of the step it reverted.
                const std::string snapshot = plater.undo_redo_stack_main().active_snapshot().name;
                return json{{"snapshot", snapshot},
                            {"can_undo", plater.undo_redo_stack_main().has_undo_snapshot()},
                            {"can_redo", plater.undo_redo_stack_main().has_redo_snapshot()},
                            {"objects", plater.model().objects.size()},
                            {"dirty", plater.is_project_dirty()}};
            }));
        });
    catalog.add(undo_cmd);

    NativeCommand redo_cmd = change_tool(
        "redo", L("Redo"), "Project",
        "Re-applies the project change that the last undo reverted (the same stack the Redo button uses). "
        "Selection-only steps are skipped, as in the app. Refused with nothing_to_redo when nothing was re-applied, "
        "and with slicing while a slice or UI job is running.",
        object_schema({}),
        [](const json&, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([] {
                Plater& plater = ui_plater();
                if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
                    fail("slicing", "A slice or job is running: wait for it (app_wait) first");
                if (!plater.undo_redo_stack_main().has_redo_snapshot())
                    fail("nothing_to_redo", "There is nothing to redo");
                std::string snapshot;
                const char* redo_name = nullptr;
                if (plater.undo_redo_string_getter(false, 0, &redo_name) && redo_name != nullptr)
                    snapshot = redo_name;
                const size_t before = plater.undo_redo_stack_main().active_snapshot_time();
                plater.redo();
                if (plater.undo_redo_stack_main().active_snapshot_time() == before)
                    fail("nothing_to_redo", "Nothing was redone: no project-changing step is left to re-apply, or the app did not "
                                            "allow it in the current view");
                return json{{"snapshot", snapshot},
                            {"can_undo", plater.undo_redo_stack_main().has_undo_snapshot()},
                            {"can_redo", plater.undo_redo_stack_main().has_redo_snapshot()},
                            {"objects", plater.model().objects.size()},
                            {"dirty", plater.is_project_dirty()}};
            }));
        });
    catalog.add(redo_cmd);
}

}}} // namespace Slic3r::GUI::Mcp
