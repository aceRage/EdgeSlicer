// The place The app: app_state, app_wait and app_log, what an agent reads before and after acting.
// Edge, phase 2 of the MCP port: these three from OrcaSlicer's Tools/AppTools.cpp (#17819). app_state reports what
// EdgeSlicer has behind it today; the fields upstream fills from parts not ported yet (the UI inspector, the
// recorder, Python, the camera and view state, notifications, print host uploads) are left out, and `agent_test_mode`
// is ours.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/JobRegistry.hpp"
#include "slic3r/GUI/Mcp/McpEndpoint.hpp"
#include "slic3r/GUI/Mcp/McpLogTail.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Notebook.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/ProjectStrip.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"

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
        state["presets"] = {{"printer", bundle->printers.get_selected_preset_name()},
                            {"process", bundle->prints.get_selected_preset_name()},
                            {"filaments", std::move(filaments)}};
    }

    PartPlateList& plates = plater->get_partplate_list();
    state["plates"]       = {{"count", plates.get_plate_count()}, {"current", plates.get_curr_plate_index()}};
    state["objects"]      = plater->model().objects.size();
    state["slicing"]      = plater->is_background_process_slicing();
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
    if (runtime.modals().any_open() || any_modal_dialog_showing())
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
    auto* timer = new wxTimer();
    timer->Bind(wxEVT_TIMER, [timer](wxTimerEvent&) {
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
        "platform, whether it is ready, the main window (title, size, maximized, minimized, shown), the MCP endpoint (mcp), "
        "`agent_test_mode` (on, and `refused`: how many operations it has refused since start: sends, printer control, "
        "requests to other hosts, discovery, program launches), `network_plugin` (loaded: never in agent test mode) and "
        "`config_folder` (presets, app configuration and logs). The project: current tab (index and title), name, path "
        "and unsaved changes, selected printer/process/filament presets, plates (count, current), object count and "
        "whether it is slicing. What is going on: open modal dialogs, outermost first, each with its id, title, class "
        "and whether it is shown; and running jobs.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime] { return app_state(runtime); }));
        }));

    NativeCommand wait = inspect_tool(
        "app_wait", L("Wait for a condition"),
        "Block until a condition holds or `timeout_s` passes (max 50). `for: \"ready\"` (startup finished), \"idle\" (no dialog, "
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
