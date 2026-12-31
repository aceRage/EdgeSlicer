#include "AutomationRuntime.hpp"

#include "AutomationRuntimePtr.hpp"
#include "JobRegistry.hpp"
#include "McpCore.hpp"
#include "McpInbox.hpp"
#include "McpPaths.hpp"
#include "ModalTracker.hpp"
#include "UiInspector.hpp"
#include "UiInvoker.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/Jobs/Worker.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"
#include "libslic3r/Utils.hpp"
#ifdef __APPLE__
#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/GUI/Mcp/MacAgentApp.hpp"
#endif

#include <boost/log/trivial.hpp>

#include <wx/app.h>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/thread.h>
#include <wx/timer.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

// Edge: closures go through the main-thread gate RemoteAccess keeps for phone requests. A closure posted while the
// main window is closing or being rebuilt is dropped there; its caller then gives up after the queue timeout, or at
// once when the guards already say closing or suspended.
class GateDispatcher final : public UiDispatcher
{
public:
    void post(std::function<void()> fn) override
    {
        if (wxTheApp == nullptr)
            return;
        RemoteAccess::post_to_main(std::move(fn));
#ifdef __WXMSW__
        // CallAfter wakes only wx's own loop. In a native modal loop, a menu's or a system dialog's, wx runs queued
        // events from a message hook when the loop takes a message off the thread's queue, so give it one rather
        // than wait for an unrelated message.
        wxWakeUpMainThread();
#elif defined(__APPLE__)
        // A system message box's modal loop runs none of wx's events: in agent test mode, run them from the main
        // queue, which that loop serves (Mcp/MacAgentApp.mm).
        if (AgentTestMode::enabled())
            mac_agent_run_pending_in_alert();
#endif
    }
};

// Whether the Prepare canvas has loaded OpenGL: its functions, shaders and the ImGui font.
bool canvas_gl_ready()
{
    Plater*     plater = wxGetApp().plater();
    GLCanvas3D* canvas = plater != nullptr ? plater->canvas3D() : nullptr;
    return canvas == nullptr || canvas->is_initialized();
}

// The Plater's UI job worker, as McpCore watches it for jobs that calls start.
WorkerHooks ui_job_worker_hooks()
{
    WorkerHooks hooks;
    hooks.busy = [] {
        Plater* plater = wxGetApp().plater();
        return plater != nullptr && !plater->get_ui_job_worker().is_idle();
    };
    hooks.cancel = [] {
        if (Plater* plater = wxGetApp().plater())
            plater->get_ui_job_worker().cancel();
    };
    return hooks;
}

} // namespace

void AutomationRuntimeDeleter::operator()(AutomationRuntime* runtime) const
{
    runtime->stop();
    if (runtime->drain(std::chrono::seconds(10)))
        delete runtime;
    else
        BOOST_LOG_TRIVIAL(error) << "Automation runtime: a call did not return; leaving it in place";
}

AutomationRuntime::AutomationRuntime(const CommandCatalog& catalog) : m_catalog(catalog) {}

// Reached only through AutomationRuntimeDeleter, after drain() saw every thread leave: the app is exiting, and the
// copies project_open made under <datadir>/mcp/in go with it (McpInbox.hpp).
AutomationRuntime::~AutomationRuntime() { inbox_copies().remove(path_from_utf8(Slic3r::data_dir())); }

GuardState AutomationRuntime::guards_on_ui() const
{
    GuardState g;
    g.suspended = m_suspended;
    g.starting  = m_starting;
    // The gate is closed for a quit and for a rebuild; a rebuild is `suspended`.
    g.closing   = m_stopping || wxTheApp == nullptr || wxGetApp().is_closing() || (!m_suspended && RemoteAccess::gui_closing());
    if (m_modals) {
        wxDialog* const top = m_modals->top();
        g.modal             = m_modals->any_open(); // a held menu too
        g.top_dialog        = m_modals->top_serial();
        // Edge: the refusal and the blocked_by_dialog reply name the open dialogs. This runs on the UI
        // thread, where the tracker may be read, so the description is taken here.
        if (g.modal) {
            g.dialogs = m_modals->snapshot();
            m_modals->publish(); // a dialog's buttons are not there yet when it is entered
        }
        // EndModal() hides a wx dialog at once. A dialog the system draws is never "shown" as wx sees it (it has no
        // wx window), so for one of those this says nothing: it is open for as long as it is on the stack.
        g.top_closing = m_modals->in_dialog() && !top->IsShown() && !is_native_dialog(top);
    }
    return g;
}

bool AutomationRuntime::start(std::string& err)
{
    if (m_stopping) {
        err = "The automation runtime has stopped for exit";
        return false;
    }
    if (m_core == nullptr) {
        m_dispatcher = std::make_unique<GateDispatcher>();
        m_modals     = std::make_unique<ModalTracker>();
        m_inspector  = std::make_unique<UiInspector>(*m_modals, [this] { return m_generation.load(); });
        // The reader for other threads gives the tracker's published snapshot: what there is to report while a dialog
        // the system draws holds the UI thread.
        m_invoker    = std::make_unique<UiInvoker>(*m_dispatcher, [this] { return guards_on_ui(); }, [this] { return m_generation.load(); },
                                                   [this] { return m_modals ? m_modals->published() : nlohmann::json::array(); });
        m_core       = std::make_unique<McpCore>(m_catalog, *m_invoker, m_jobs, nullptr, CoreTiming{}, ui_job_worker_hooks());
        // A command reaches the runtime through its call's context (ToolContext::runtime()).
        m_core->set_runtime(this);
        BOOST_LOG_TRIVIAL(info) << "Automation runtime started";
    }
    // Canvas ImGui items are recorded only while the MCP runtime is up, so widget_list can name them.
    if (wxGetApp().imgui() != nullptr)
        wxGetApp().imgui()->set_item_recording(true);
    return true;
}

void AutomationRuntime::stop()
{
    if (m_core == nullptr || m_stopping.exchange(true))
        return;
    BOOST_LOG_TRIVIAL(info) << "Automation runtime stopping";
    if (wxGetApp().imgui() != nullptr)
        wxGetApp().imgui()->set_item_recording(false);
    if (m_ready_timer)
        m_ready_timer->Stop();
    // What opened a held menu or picker goes on as if it was dismissed.
    m_modals->release_holds(true);
    // Wake everything that waits, so running calls return.
    m_invoker->shutdown();
    m_jobs.wake_all();
    m_core->shutdown();
    close_client_scope();
}

bool AutomationRuntime::drain(std::chrono::milliseconds timeout)
{
    if (m_core == nullptr)
        return true;
    return m_core->drain(timeout);
}

void AutomationRuntime::suspend()
{
    m_suspended = true;
    ++m_generation;
}

void AutomationRuntime::resume()
{
    ++m_generation;
    m_suspended = false;
}

void AutomationRuntime::mark_ready()
{
    m_starting = false;
    if (m_ready || m_ready_timer)
        return;
    // Starting on Home, the Prepare canvas loads OpenGL at idle after post_init(). When the hidden canvas can't get
    // a GL context, the first draw of Prepare loads it instead, so ready stops waiting after 10 s.
    if (canvas_gl_ready()) {
        set_ready();
        return;
    }
    const auto since = std::chrono::steady_clock::now();
    m_ready_timer    = std::make_unique<wxTimer>();
    m_ready_timer->Bind(wxEVT_TIMER, [this, since](wxTimerEvent&) {
        if (m_stopping || (!canvas_gl_ready() && std::chrono::steady_clock::now() - since < std::chrono::seconds(10)))
            return;
        m_ready_timer->Stop();
        if (!canvas_gl_ready())
            BOOST_LOG_TRIVIAL(warning) << "Automation runtime ready before the 3D view loaded OpenGL";
        set_ready();
    });
    m_ready_timer->Start(100);
}

void AutomationRuntime::set_ready()
{
    m_ready = true;
    BOOST_LOG_TRIVIAL(info) << "Automation runtime ready";
}

void AutomationRuntime::post_ui(std::function<void()> fn)
{
    if (m_dispatcher)
        m_dispatcher->post(std::move(fn));
}

}}} // namespace Slic3r::GUI::Mcp
