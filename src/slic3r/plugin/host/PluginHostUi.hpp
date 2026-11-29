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
    static plugin_ipc::HostResult handle_bridge_call(const plugin_ipc::HostCall& call);
    // Closes (without on_close) the windows, panels and progress dialogs of plugin_key that the
    // helper `generation` or an earlier one opened. Any thread.
    static void        close_hosted_windows(const std::string& plugin_key, std::uint64_t generation);
    static std::size_t hosted_window_count(const std::string& plugin_key);

    // Helper side: runs the plugin's callbacks for a ui_event batch, in order, as that plugin.
    // Returns {delivered, failed}.
    static std::pair<std::uint64_t, std::uint64_t> deliver_hosted_events(const std::string& plugin_key, const nlohmann::json& events);
};

} // namespace Slic3r
