#pragma once

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>

#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

namespace Slic3r {

// When a plugin page goes into its web view, and where a hosted page may navigate. wx-free so it
// can be tested.
//
// WebView2 is created asynchronously and wxWebViewEdge drops a SetPage() made before its backend
// exists, so a window that set its page in the constructor stayed blank white (owner hand test
// 2026-11-30, the "Dock Panel Demo" panel). The page is issued once the backend is ready.
//
// A hosted page may load nothing but about:blank and its own page (the one data: navigation
// SetPage starts, or about:blank where the runtime reports it so); every later navigation is
// refused.
struct PluginPageGate
{
    bool page_issued{false};
    bool page_started{false};

    bool should_issue(bool backend_ready) const { return !page_issued && backend_ready; }
    void mark_issued() { page_issued = true; }

    bool allow_hosted_navigation(const std::string& url)
    {
        if (url.empty() || url == "about:blank")
            return true;
        if (page_issued && !page_started && url.rfind("data:", 0) == 0) {
            page_started = true;
            return true;
        }
        return false;
    }
};

// Binds the `orca.host.ui` submodule: native message boxes, progress dialogs,
// HTML windows, and plater notifications. All calls run on the main/UI thread
// (marshaled from the plugin worker thread) and the host owns every window.
//
// create_dock_panel opens the panel as a tool window kept above the main window at the requested
// edge (EdgeSlicer has no dock area for plugin panes).
//
// UI bridge (2026-11-29): in edge-plugin-host every call becomes a host_call that EdgeSlicer
// checks and performs (handle_bridge_call); the plugin's callbacks stay in the helper and get
// the page's events back as ui_event batches (deliver_hosted_events).
class PluginHostUi
{
public:
    static void RegisterBindings(pybind11::module_& host);

    static void run_on_ui_thread(std::function<void()> fn);

    // Lifecycle hook: close and tear down every UI window owned by a plugin. PluginManager
    // invokes this after plugin teardown and also for bulk unload during application shutdown.
    static void close_windows_for_plugin(const std::string& plugin_key);

    // EdgeSlicer side of the bridge. The host.ui.* / host.plater.state methods a hosted plugin may
    // call; each argument is checked (types, lengths, enums, the window belongs to the caller).
    // Never throws.
    static bool                   is_bridge_method(const std::string& method);
    // `path` when the hosted plugin may see it (its grants cover it and it is no secret store),
    // else "". Used for the project path and for the paths in model / preset snapshots.
    static std::string            path_visible_to_plugin(const std::string& plugin_key, const std::string& path);
    static plugin_ipc::HostResult handle_bridge_call(const plugin_ipc::HostCall& call);
    // Closes (without on_close) the windows, panels and progress dialogs of plugin_key that the
    // helper `generation` or an earlier one opened. Any thread.
    static void        close_hosted_windows(const std::string& plugin_key, std::uint64_t generation);
    static std::size_t hosted_window_count(const std::string& plugin_key);
    // Notifications with an action (hyper_text + on_click) a hosted plugin pushed whose click has
    // not happened yet and that are younger than k_pending_click_park (OrcaBricks "Show bricks",
    // owner hand test 2026-12-01). Their helper is parked like one with a window open, so the
    // click still finds the Python callback after another plugin (an event listener) ran.
    static std::size_t hosted_pending_click_count(const std::string& plugin_key);
    // The click of notification `id` reached its helper (or was dropped): it no longer parks it.
    static void        clear_pending_click(int id);
    // The theme a plugin's config page gets ({"theme": "light"|"dark", "css": ":root{--orca-*}"}),
    // the same variables as a plugin window. UI thread.
    static nlohmann::json config_page_theme();

    // Test seam: with a sink set, host.ui.notify hands the notification (and the click action,
    // empty without one) to it instead of the plater, also without a GUI. Empty = off.
    using NotificationSink = std::function<void(int level, const std::string& text, const std::string& hypertext,
                                                std::function<void()> click)>;
    static void set_notification_sink_for_testing(NotificationSink sink);

    // Helper side: runs the plugin's callbacks for a ui_event batch, in order, as that plugin.
    // Returns {delivered, failed}.
    static std::pair<std::uint64_t, std::uint64_t> deliver_hosted_events(const std::string& plugin_key, const nlohmann::json& events);
};

} // namespace Slic3r
