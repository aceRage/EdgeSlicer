#pragma once

#include "AutomationRuntimePtr.hpp"
#include "JobRegistry.hpp"
#include "McpCore.hpp"
#include "UiInvoker.hpp"

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

class wxTimer;

namespace Slic3r { namespace GUI { namespace Mcp {

class ModalTracker;
class UiInspector;

// What runs commands for the MCP endpoint: the dispatch core, the UI invoker, the jobs and the modal-dialog
// tracker. Created by GUI_App in agent test mode only (--mcp); started, suspended and stopped on the UI thread.
//
// Edge, the MCP port: OrcaSlicer's AutomationRuntime (#17819) under its names, with the UI inspector. Not
// ported: the recorder, the activity log, the session journal, auto-answer rules, run and plugin scopes, followed
// calls and leases. Differences that stay:
// - closures reach the UI thread through RemoteAccess::post_to_main(), so they stop at the same shutdown and
//   language-rebuild gate as phone requests (MainThreadGate), and `closing` reads that gate;
// - the catalog is the one the caller passes (edge_commands()), not a process-wide one.
//
// Held in an AutomationRuntimePtr, whose deleter is the only way to destroy one.
class AutomationRuntime
{
public:
    explicit AutomationRuntime(const CommandCatalog& catalog);
    AutomationRuntime(const AutomationRuntime&)            = delete;
    AutomationRuntime& operator=(const AutomationRuntime&) = delete;

    // Starts the core, the UI invoker and the modal tracker, once; a later call returns at once. False only once
    // it has stopped for exit.
    bool start(std::string& err);
    // Stops everything; idempotent, and final: start() refuses afterwards. Wakes every waiting call and refuses new
    // ones, but frees nothing: a call may still be on the UI thread's stack inside a nested event loop, and job
    // and request threads may still be returning.
    void stop();
    // After stop(): waits until no call or job thread is inside the core. False when one is still running after
    // `timeout`; the runtime must then be kept alive (leaked) rather than destroyed under it.
    bool drain(std::chrono::milliseconds timeout);

    // The endpoint opened or closed. Any thread.
    void open_client_scope() { m_client_scope_open = true; }
    void close_client_scope() { m_client_scope_open = false; }
    bool client_scope_open() const { return m_client_scope_open; }

    // Main frame recreation (language change): UI calls fail with "retry" until resume().
    void suspend();
    void resume();
    bool suspended() const { return m_suspended; }

    // Edge (mcp gaps 20): the endpoint serves already while post_init() opens the files of the command line, because a
    // question that load asks holds post_init() up until it is answered. Until mark_ready() only what reads the app or
    // answers a dialog runs (runs_while_starting()).
    void set_starting() { m_starting = true; }
    bool starting() const { return m_starting; }
    // The main frame finished starting up (end of GUI_App::post_init). Ready follows once the Prepare canvas has
    // loaded OpenGL, at once when it already has, and after 10 s whatever the canvas says.
    void mark_ready();
    bool ready() const { return m_ready && !m_suspended; }

    // Monotonic counter bumped by suspend() and resume().
    uint64_t ui_generation() const { return m_generation; }

    const CommandCatalog& catalog() const { return m_catalog; }
    JobRegistry&          jobs() { return m_jobs; }
    UiInvoker&            ui() { return *m_invoker; }
    McpCore&              core() { return *m_core; }
    ModalTracker&         modals() { return *m_modals; }
    // UI thread only.
    UiInspector&          inspector() { return *m_inspector; }

    bool stopping() const { return m_stopping; }
    // Queues `fn` on the UI thread; it is dropped once the main window is closing. Any thread.
    void post_ui(std::function<void()> fn);

private:
    friend struct AutomationRuntimeDeleter;
    ~AutomationRuntime();

    void       set_ready();
    GuardState guards_on_ui() const;

    const CommandCatalog&         m_catalog;
    std::unique_ptr<UiDispatcher> m_dispatcher;
    JobRegistry                   m_jobs;
    // Before the invoker, so it outlives the invoker's callbacks, which read it.
    std::unique_ptr<ModalTracker> m_modals;
    std::unique_ptr<UiInspector>  m_inspector; // after the tracker it reads
    std::unique_ptr<UiInvoker>    m_invoker;
    std::unique_ptr<McpCore>      m_core;

    std::atomic<bool>     m_client_scope_open{false};
    std::atomic<bool>     m_ready{false};
    std::atomic<bool>     m_starting{false};
    // Polls for the Prepare canvas's OpenGL between mark_ready() and ready. UI thread.
    std::unique_ptr<wxTimer> m_ready_timer;
    std::atomic<bool>     m_suspended{false};
    std::atomic<bool>     m_stopping{false};
    std::atomic<uint64_t> m_generation{1};
};

}}} // namespace Slic3r::GUI::Mcp
