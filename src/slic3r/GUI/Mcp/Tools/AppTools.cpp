// The commands of the app itself: app_state, app_wait and app_log, what an agent reads before and after acting,
// job_cancel and app_quit.
// Edge, the MCP port: the first four from OrcaSlicer's Tools/AppTools.cpp (#17819); app_quit is ours. app_state
// reports what EdgeSlicer has behind it; the fields upstream fills from parts not ported (the recorder, Python, the
// camera state, print host uploads) are left out, and `agent_test_mode` is ours.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/JobRegistry.hpp"
#include "slic3r/GUI/Mcp/McpEndpoint.hpp"
#include "slic3r/GUI/Mcp/McpLogTail.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/GCodeViewer.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/MeshUtils.hpp"
#include "slic3r/GUI/Showcase/ShowcaseView.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/ProjectStrip.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"

#include <algorithm>

#include <wx/gdicmn.h>
#include <wx/string.h>
#include <wx/timer.h>

#include <boost/nowide/fstream.hpp>

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

const char* platform_name()
{
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#else
    return "linux";
#endif
}

std::string utf8(const wxString& text) { return std::string(text.ToUTF8().data()); }

constexpr double MB = 1024. * 1024.;
double to_mb(size_t bytes) { return double(bytes) / MB; }

// What one canvas's scene holds: its GLVolumes (one per object volume and instance), their triangles, the geometry
// still waiting in CPU memory for its first draw, what was sent to the GPU, and the raycasters (AABB trees) used
// for picking. UI thread.
json canvas_memory(GLCanvas3D* canvas)
{
    if (canvas == nullptr)
        return nullptr;
    size_t volumes = 0, triangles = 0, cpu = 0, gpu = 0, raycasters = 0, raycaster_bytes = 0, colour_models = 0;
    for (const GLVolume* v : canvas->get_volumes().volumes) {
        if (v == nullptr)
            continue;
        ++volumes;
        triangles += v->model.indices_count() / 3;
        cpu += v->model.cpu_memory_used();
        gpu += v->model.gpu_memory_used();
        for (const GLModel& m : v->mmuseg_models) {
            cpu += m.cpu_memory_used();
            gpu += m.gpu_memory_used();
            ++colour_models;
        }
        if (v->mesh_raycaster) {
            ++raycasters;
            raycaster_bytes += v->mesh_raycaster->memory_size();
        }
    }
    json out{{"volumes", volumes},
             {"triangles", triangles},
             {"geometry_cpu_mb", to_mb(cpu)},
             {"geometry_gpu_mb", to_mb(gpu)},
             {"raycasters", raycasters},
             {"raycasters_mb", to_mb(raycaster_bytes)},
             {"colour_models", colour_models}};
    const libvgcode::Viewer& viewer = canvas->get_gcode_viewer().get_libvgcode_viewer();
    if (const size_t vertices = viewer.get_vertices_count(); vertices > 0)
        out["gcode_preview"] = {{"vertices", vertices},
                                {"cpu_mb", to_mb(viewer.get_used_cpu_memory())},
                                {"gpu_mb", to_mb(viewer.get_used_gpu_memory())}};
    return out;
}

// One open project: its meshes (each counted once, however many volumes share it), the G-code results its plates
// keep, and each canvas's scene. UI thread.
json project_memory(Plater* plater)
{
    std::set<const TriangleMesh*> meshes;
    size_t mesh_bytes = 0, mesh_triangles = 0;
    for (const ModelObject* object : plater->model().objects)
        for (const ModelVolume* volume : object->volumes)
            if (const TriangleMesh* mesh = &volume->mesh(); meshes.insert(mesh).second) {
                mesh_bytes += mesh->its.vertices.capacity() * sizeof(stl_vertex) +
                              mesh->its.indices.capacity() * sizeof(stl_triangle_vertex_indices);
                mesh_triangles += mesh->its.indices.size();
            }
    json plates = json::array();
    PartPlateList& list = plater->get_partplate_list();
    for (int i = 0; i < list.get_plate_count(); ++i) {
        PartPlate* plate = list.get_plate(i);
        const GCodeProcessorResult* result = plate != nullptr ? plate->get_slice_result() : nullptr;
        if (result != nullptr && !result->moves.empty())
            plates.push_back({{"plate", i},
                              {"moves", result->moves.size()},
                              {"moves_mb", to_mb(result->moves.capacity() * sizeof(GCodeProcessorResult::MoveVertex))}});
    }
    json canvases{{"prepare", canvas_memory(plater->get_view3D_canvas3D())},
                  {"preview", canvas_memory(plater->get_preview_canvas3D())},
                  {"assemble", canvas_memory(plater->get_assmeble_canvas3D())}};
    if (ShowcaseView* showcase = plater->get_showcase_view(); showcase != nullptr)
        canvases["showcase"] = canvas_memory(showcase->get_canvas3d());
    return {{"name", utf8(plater->get_project_name())},
            {"active", plater == wxGetApp().plater()},
            {"meshes", meshes.size()},
            {"mesh_triangles", mesh_triangles},
            {"meshes_mb", to_mb(mesh_bytes)},
            {"sliced_plates", std::move(plates)},
            {"canvases", std::move(canvases)}};
}

// Where the memory is: the process (Windows: private bytes and the process heap's live bytes) and each open project.
// Counts what the app holds itself; the graphics driver's own copies and the allocators' caches show only in the
// process totals. UI thread.
json memory_state()
{
    json out{{"private_mb", to_mb(current_process_private_bytes())}, {"heap_live_mb", to_mb(current_process_heap_live_bytes())}};
    json projects = json::array();
    if (MainFrame* frame = wxGetApp().mainframe; frame != nullptr) {
        for (Plater* plater : frame->project_platers())
            if (plater != nullptr)
                projects.push_back(project_memory(plater));
    }
    if (projects.empty())
        if (Plater* plater = wxGetApp().plater(); plater != nullptr)
            projects.push_back(project_memory(plater));
    out["projects"] = std::move(projects);
    return out;
}

const char* level_name(NotificationManager::NotificationLevel level)
{
    using Level = NotificationManager::NotificationLevel;
    switch (level) {
    case Level::ErrorNotificationLevel:          return "error";
    case Level::SeriousWarningNotificationLevel: return "serious_warning";
    case Level::WarningNotificationLevel:        return "warning";
    case Level::ProgressBarNotificationLevel:    return "progress";
    case Level::HintNotificationLevel:           return "hint";
    default:                                     return "info";
    }
}

constexpr size_t kMaxNotifications = 40;

// The notifications over the 3D view, from the top down: `notifications`, and `notifications_left_out` past the cap.
// Read as they are drawn; nothing is closed, refreshed or timed anew by it. UI thread.
json notifications_json(Plater& plater)
{
    json                       out  = json::array();
    size_t                     left = 0;
    const NotificationManager* manager = plater.get_notification_manager();
    if (manager == nullptr)
        return {{"notifications", std::move(out)}};
    const ObjectLookup lookup = object_lookup(plater);
    PartPlateList&     plates = plater.get_partplate_list();
    for (const NotificationManager::ShownNotification& shown : manager->shown_notifications()) {
        if (out.size() >= kMaxNotifications) {
            ++left;
            continue;
        }
        bool       cut  = false;
        const auto text = reply_text(shown.text, kMaxProblemText, &cut);
        json       one{{"type", NotificationManager::type_name(shown.type)}, {"level", level_name(shown.level)}};
        if (shown.withheld)
            one["text_withheld"] = true;
        else
            one["text"] = text;
        if (cut)
            one["cut"] = true;
        if (shown.gray)
            one["gray"] = true;
        if (shown.collapsed)
            one["collapsed"] = true;
        if (!shown.plate_key.empty())
            for (int i = 0; i < plates.get_plate_count(); ++i)
                if (plates.get_plate(i)->plate_key() == shown.plate_key)
                    one["plate"] = i;
        one.update(target_json(shown.target, lookup));
        json buttons = json::array();
        for (const NotificationManager::ShownButton& button : shown.buttons) {
            json b{{"ref", "n" + std::to_string(shown.serial) + "." + button.id}, {"label", reply_text(button.label, 200)}};
            if (!button.refused.empty())
                b["refused"] = button.refused;
            buttons.push_back(std::move(b));
        }
        one["buttons"] = std::move(buttons);
        if (shown.tip && Slic3r::AgentTestMode::enabled())
            one["tip"] = tip_json(shown.tip->text, shown.tip->page, shown.tip->pages, shown.tip->collapsed);
        out.push_back(std::move(one));
    }
    json reply{{"notifications", std::move(out)}};
    if (left > 0)
        reply["notifications_left_out"] = left;
    return reply;
}

// The app as an agent sees it. UI thread.
json app_state(AutomationRuntime& runtime)
{
    GUI_App&           app      = wxGetApp();
    const McpEndpoint* endpoint = app.mcp_endpoint();
    json state{{"version", Snapmaker_VERSION},
               {"platform", platform_name()},
               {"ready", runtime.ready()},
               {"dialogs", runtime.modals().snapshot()},
               {"mcp", endpoint != nullptr ? endpoint->describe() : json{{"serving", false}}},
               {"agent_test_mode", {{"on", AgentTestMode::enabled()}, {"refused", AgentTestMode::refused_count()}}},
               {"jobs", runtime.jobs().list()}};
    if (runtime.starting())
        state["starting"] = true;
    // The Bambu network plug-in as the app found it; agent test mode never loads it.
    state["network_plugin"] = {{"loaded", app.getAgent() != nullptr}};
    // The folder Help > Show Configuration Folder opens: the presets, the app configuration and the logs.
    state["config_folder"] = data_dir();
    MainFrame* frame  = app.mainframe;
    Plater*    plater = app.plater();
    if (frame == nullptr || plater == nullptr)
        return state;

    const wxSize size = frame->GetSize();
    state["window"]   = {{"title", utf8(frame->GetTitle())},
                         {"size", {size.x, size.y}},
                         {"maximized", frame->IsMaximized()},
                         {"minimized", frame->IsIconized()},
                         {"shown", frame->IsShown()}};
    if (Notebook* tabs = frame->m_tabpanel; tabs != nullptr && tabs->GetSelection() != wxNOT_FOUND)
        state["tab"] = {{"index", tabs->GetSelection()}, {"title", utf8(tabs->GetPageText(size_t(tabs->GetSelection())))}};
    state["project"] = {{"name", utf8(plater->get_project_name())},
                        {"path", utf8(plater->get_project_filename(".3mf"))},
                        {"dirty", plater->is_project_dirty()}};

    if (PresetBundle* bundle = app.preset_bundle; bundle != nullptr) {
        json filaments = json::array();
        for (const std::string& name : bundle->filament_presets)
            filaments.push_back(name);
        // Edge: mixed (virtual) filaments count against the project's 64 too; `filament_total` is what the
        // filament list shows (physical + enabled mixed), as the Texture-to-Multicolor dialog adds both.
        const size_t mixed = bundle->mixed_filaments.enabled_count();
        state["presets"] = {{"printer", bundle->printers.get_selected_preset_name()},
                            {"process", bundle->prints.get_selected_preset_name()},
                            {"filaments", std::move(filaments)},
                            {"mixed_filaments", mixed},
                            {"filament_total", bundle->mixed_filaments.total_filaments(bundle->filament_presets.size())}};
    }

    PartPlateList& plates = plater->get_partplate_list();
    state["plates"]       = {{"count", plates.get_plate_count()}, {"current", plates.get_curr_plate_index()}};
    state["objects"]      = plater->model().objects.size();
    state["slicing"]      = plater->is_background_process_slicing();
    state["view"]         = view_state();
    state["memory"]       = memory_state();
    state.update(notifications_json(*plater));
    return state;
}

// Whether `condition` holds now. UI thread.
bool condition_holds(AutomationRuntime& runtime, const std::string& condition, const std::set<std::string>& own_jobs)
{
    if (condition == "ready")
        return runtime.ready();
    if (condition == "dialog")
        return runtime.modals().any_open();
    if (condition == "no_dialog")
        return !runtime.modals().any_open();
    if (condition == "idle") {
        if (runtime.modals().any_open() || runtime.jobs().any_running_except(own_jobs))
            return false;
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr)
            return true;
        return !plater->is_background_process_slicing() && plater->get_ui_job_worker().is_idle();
    }
    throw ToolFailure("Unknown condition " + condition);
}

} // namespace

namespace {

// On the UI thread. Checks the rule app_quit states, then closes the main window from a timer, so the reply is on
// its way before the endpoint shuts.
json app_quit(AutomationRuntime& runtime, bool discard)
{
    MainFrame* frame = wxGetApp().mainframe;
    if (frame == nullptr)
        throw ToolFailure("The main window is not up yet");
    // A held menu or file picker is no obstacle: it is dismissed below, once the rest lets the app go.
    if (runtime.modals().any_real_dialog() || (runtime.modals().holds() == 0 && any_modal_dialog_showing()))
        throw ToolFailure("A modal dialog is open; close it before quitting", {{"code", "dialog_open"}, {"dialogs", runtime.modals().snapshot()}});
    Plater* plater = wxGetApp().plater();
    if (plater != nullptr && plater->get_view3D_canvas3D() != nullptr &&
        plater->get_view3D_canvas3D()->get_gizmos_manager().is_in_editing_mode(false))
        throw ToolFailure("A gizmo is mid-edit; finish or cancel it before quitting", {{"code", "gizmo_editing"}});
    const ProjectStrip* strip = frame->project_strip();
    if (strip != nullptr && strip->switching())
        throw ToolFailure("A project switch is running; try again when it is done", {{"code", "project_switching"}});
    // The other open projects of the window may hold changes too; the close would ask about them in one dialog.
    const bool dirty = (plater != nullptr && plater->is_project_dirty()) || (strip != nullptr && strip->project_count() > 1);
    if (dirty && !discard)
        throw ToolFailure("The window has unsaved changes or more than one open project; pass discard: true to drop them",
                          {{"code", "unsaved_changes"}});
    runtime.modals().release_holds();
    auto* timer = new wxTimer();
    timer->Bind(wxEVT_TIMER, [timer, &runtime, tries = 0](wxTimerEvent&) mutable {
        // What opened the menu or picker has to return before its window goes; it may open another one first.
        if (runtime.modals().holds() > 0 && ++tries < 40) {
            runtime.modals().release_holds();
            timer->StartOnce(250);
            return;
        }
        wxGetApp().CallAfter([timer] { delete timer; });
        // A close that may not be vetoed asks nothing (MainFrame's close handler): every prompt it could show is
        // ruled out above, or was waived by `discard`. A dialog that opened since stops it: closing the main
        // window under a modal loop would crash.
        if (MainFrame* main = wxGetApp().mainframe; main != nullptr && !wxGetApp().is_closing() && !any_modal_dialog_showing())
            main->Close(true);
    });
    timer->StartOnce(250);
    return {{"quitting", true}, {"discarded_changes", dirty}};
}

} // namespace

void register_app_tools(CommandCatalog& catalog)
{
    catalog.add(inspect_tool(
        "app_state", L("Get app state"),
        "Snapshot of EdgeSlicer. Call it first and whenever you are unsure what the app is doing. The app: version, "
        "platform, whether it is ready (`starting`: it still opens the file it was started with; a dialog listed then is what it "
        "waits for), the main window (title, size, maximized, minimized, shown), the MCP endpoint (mcp), "
        "`agent_test_mode` (on, and `refused`: how many operations it has refused since start: sends, printer control, "
        "requests to other hosts, discovery, program launches), `network_plugin` (loaded: never in agent test mode) and "
        "`config_folder` (presets, app configuration and logs). The project: current tab (index and title), name, path "
        "and unsaved changes, selected printer/process/filament presets (with `mixed_filaments` and `filament_total`, physical plus mixed), plates (count, current), object count, "
        "whether it is slicing, and `view`: the tab, the camera (type, zoom, forward direction) and on the Preview the "
        "shown layers [first, last, count] with z [bottom, top] in mm. What is going on: open modal dialogs, outermost first, each with its id, title, class "
        "and whether it is shown; and running jobs. `notifications`: the messages over the 3D view (Prepare and Preview), from the top down: "
        "type, level (error, serious_warning, warning, info, hint, progress), text (up to 1000 bytes, cut: true when longer; "
        "text_withheld for an upload, a download or a printer's access code), gray (about a state that has changed since), collapsed "
        "(the app draws two lines and \"More\"), plate (index, for a check's or slice's message), objects, setting and nozzle as in "
        "plate_list's problems, and buttons: ref, label, and `refused` with the reason when an agent may not press it. widget_click "
        "takes such a ref. The slicing card (while slicing, complete, cancelled) also has `tip` in agent test mode: the daily tip's text "
        "(headline, line break, tip), page and pages, or collapsed: true when it is folded away; none in streamer mode. "
        "At most 40 (notifications_left_out). `memory`: the process's private bytes and heap live bytes (MB, Windows; "
        "0 elsewhere) and per open project its meshes (count, triangles, MB), the plates holding G-code moves, and per "
        "canvas (prepare, preview, assemble, showcase) the GLVolumes, triangles, geometry still in CPU memory and on the "
        "GPU, raycasters (count, MB) and the G-code preview's vertices and CPU/GPU MB.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime] { return app_state(runtime); }));
        }));

    NativeCommand wait = inspect_tool(
        "app_wait", L("Wait for a condition"),
        "Block until a condition holds or `timeout_s` passes (max 50). `for: \"ready\"` (startup finished; when it never is, "
        "app_state may list a dialog the file it was started with opened), \"idle\" (no dialog, "
        "no running job, nothing slicing or arranging), \"dialog\" / \"no_dialog\", or \"job\" with a job id an earlier call "
        "returned, whose result is then the reply. On timeout the reply is `{satisfied: false}`, or for a job "
        "`{status: \"running\", job, note}`: call it again.",
        object_schema({{"for", enum_prop({"ready", "idle", "dialog", "no_dialog", "job"}, "What to wait for; default job when job "
                                                                                          "is given, else idle.")},
                       {"job", prop("string", "Job id, for \"job\".")},
                       {"timeout_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 50}, {"description", "Default 30."}}}}),
        [](const json& args, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            const std::string what    = arg_string(args, "for", args.contains("job") ? "job" : "idle");
            const auto        timeout = std::chrono::milliseconds(int(arg_double(args, "timeout_s", 30) * 1000));
            const auto        start   = std::chrono::steady_clock::now();
            if (what == "job") {
                const std::string job = arg_string(args, "job");
                if (job.empty())
                    throw ToolFailure("job is required for \"job\"");
                if (auto r = runtime.jobs().wait(job, timeout, [&ctx] { return ctx.cancelled(); }))
                    return *r;
                return ToolResult::ok({{"status", "running"}, {"job", job}, {"note", "Still running; wait again."}});
            }
            const std::set<std::string> own = ctx.lineage();
            for (;;) {
                const bool holds = ctx.run_ui([&] { return json(condition_holds(runtime, what, own)); }).get<bool>();
                const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
                if (holds)
                    return ToolResult::ok({{"satisfied", true}, {"waited_ms", waited.count()}});
                if (waited >= timeout || ctx.cancelled())
                    return ToolResult::ok({{"satisfied", false}, {"waited_ms", waited.count()}});
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        });
    catalog.add(wait);

    // Upstream's job_cancel: the only way to stop a slice an MCP
    // call started. The stop is also noted on the job (JobRegistry::request_stop), which is what ends the call that
    // waits for the slice when the app reports no end of the run.
    NativeCommand cancel = change_tool(
        "job_cancel", L("Cancel a job"), "The app",
        "Stop the running operation: a slice, as the slicing progress's cancel button does. Its job then reports "
        "cancelled. With `job`, only that job is stopped, and the call is refused when that job is not the running "
        "operation. Allowed while an operation holds the project and while a dialog is open. Reply: `was_running`, "
        "and `job` when a job was stopped.",
        object_schema({{"job", prop("string", "The operation's job to cancel, for example j12.")}}),
        [](const json& args, ToolContext& ctx) {
            AutomationRuntime&             runtime = ctx.runtime();
            const std::vector<std::string> ops     = runtime.jobs().running_operations();
            const std::string              wanted  = args.is_object() && args.contains("job") ? arg_string(args, "job") : std::string();
            if (!ctx.caller_plugin().empty() && wanted.empty())
                throw ToolFailure("A plugin cancels only the jobs of its own calls: give the job");
            if (!wanted.empty()) {
                require_own_job(ctx, runtime.jobs(), wanted, "cancels");
                // No command of this build is stoppable without being an operation (upstream's recording_encode is).
                if (std::find(ops.begin(), ops.end(), wanted) == ops.end())
                    throw ToolFailure("Job " + wanted + " is not a running operation", {{"code", "not_running"}, {"running", ops}});
            }
            json out = ctx.run_ui([&]() -> json {
                // Only a job an MCP call started: a person's (Text typing) is theirs to stop.
                for (const std::string& op : ops)
                    if ((wanted.empty() || op == wanted) && runtime.core().cancel_worker(op))
                        return {{"was_running", true}, {"job", op}};
                Plater& plater = ui_plater();
                // A slice operation still waiting to request its slice counts: the cancel keeps it from starting.
                const bool running = plater.is_slicing_any() || !ops.empty();
                plater.cancel_slicing();
                return json{{"was_running", running}};
            });
            for (const std::string& op : ops)
                if (wanted.empty() || op == wanted) {
                    runtime.jobs().request_stop(op);
                    if (!out.contains("job"))
                        out["job"] = op;
                }
            return ToolResult::ok(out);
        });
    cancel.allowed_during_operation = true;
    // Recovery: it must get through a dialog the operation opened and another call's nested loop.
    cancel.guard       = GuardClass::Recover;
    cancel.inline_call = true;
    catalog.add(cancel);

    // Edge's own: upstream closes the app through its File menu's command. A test copy needs a way to end that
    // does not depend on the platform's window messages, and that leaves nothing behind (mcp/server.json).
    NativeCommand quit = inspect_tool(
        "app_quit", L("Quit the app"),
        "Ends this test copy the way closing its main window does: the endpoint closes, mcp/server.json is removed and "
        "the process exits with code 0. The reply comes first; the window closes about a quarter of a second later. "
        "It never opens a dialog and saves nothing. It refuses, with a `code`, when a modal dialog is open "
        "(dialog_open; the reply lists them), a gizmo is mid-edit (gizmo_editing), a project switch is running "
        "(project_switching), or the window has unsaved changes or more than one open project (unsaved_changes) "
        "unless `discard` is true, which drops them. If a dialog opens in that quarter second the app keeps running.",
        object_schema({{"discard", prop("boolean", "Drop unsaved project changes instead of refusing; default false")}}),
        [](const json& args, ToolContext& ctx) {
            const bool         discard = arg_bool(args, "discard", false);
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime, discard] { return app_quit(runtime, discard); }));
        });
    quit.read_only  = false;
    quit.idempotent = false;
    catalog.add(quit);

    catalog.add(inspect_tool(
        "app_log", L("Read the log"),
        "The last lines of EdgeSlicer's current log file, optionally only those at or above a level. An entry's level is "
        "the one its first line starts with (`[error]`); the lines of its message after the first come with it, and the "
        "reply holds whole entries. A refusal by agent test mode is a warning that starts \"Refused in agent test mode\".",
        object_schema({{"lines", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2000},
                                  {"description", "The most lines, of the newest whole entries; an entry longer than that gives its "
                                                  "first lines. Default 50."}}},
                       {"level", enum_prop({"trace", "debug", "info", "warning", "error", "fatal"}, "Minimum level.")}}),
        [](const json& args, ToolContext&) {
            const std::string file = get_log_file_name();
            if (file.empty())
                throw ToolFailure("No log file is open");
            flush_logs();
            boost::nowide::ifstream in(file.c_str(), std::ios::in | std::ios::binary);
            const std::vector<std::string> tail = log_tail(in, arg_string(args, "level", "trace"),
                                                           std::size_t(arg_int(args, "lines", 50)));
            return ToolResult::ok({{"file", file}, {"lines", json(tail)}});
        }));
}

}}} // namespace Slic3r::GUI::Mcp
