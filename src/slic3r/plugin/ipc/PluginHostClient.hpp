#pragma once

#include <slic3r/plugin/PythonPluginInterface.hpp>
#include <slic3r/plugin/PluginManager.hpp>

#include "PluginIpcProtocol.hpp"
#include "PluginSandbox.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {
struct SlicingPipelineContext;
class DynamicPrintConfig;
} // namespace Slic3r

namespace Slic3r::plugin_ipc {

class PluginHostClient
{
public:
    static PluginHostClient& instance();

    PluginHostClient(const PluginHostClient&)            = delete;
    PluginHostClient& operator=(const PluginHostClient&) = delete;

    // True when script / post-process should run in edge-plugin-host: always, outside tests (H4).
    static bool should_use_host();
    // Why plugins cannot run now (the helper is missing, or not signed although the app is),
    // empty when they can. Plugin code then does not run at all; there is no in-process
    // fallback (H4).
    static std::string   host_unavailable_reason();
    // !host_unavailable_reason().empty(). The Home card shows the reason.
    static bool          host_fallback_active();
    static void          set_force_in_process_for_testing(bool force);
    static void          set_execute_timeout_for_testing(int timeout_ms);
    static void          set_allow_env_overrides_for_testing(bool allow);
    static void          reset_spawn_count_for_testing();
    // Tests: treat this plugin as having a window open (no GUI in tests); "" clears it.
    static void          set_windowed_plugin_for_testing(const std::string& plugin_key);
    // Runs at the start of every worker job; a test throws from it to check containment (H2).
    static void          set_job_hook_for_testing(std::function<void()> hook);
    // D3 tests: rewrites every message read from the helper before validation (a hostile helper).
    static void          set_reply_filter_for_testing(std::function<void(nlohmann::json&)> filter);
    static std::uint64_t spawn_count();
    // Times a parked helper got its OS grants back (a Windows grant session switch), since start.
    static std::uint64_t regrant_count();
    // Lifecycle events for other plugins wait this long after a page click, run or load (default 1500).
    static void          set_event_defer_ms_for_testing(int ms);

    // Snapshot of print config for a post-process execute. Omits the same banned keys
    // append_full_config skips (print_host credentials, visual-only, ...).
    static nlohmann::json config_snapshot(const DynamicPrintConfig* config);
    static int            execute_timeout_ms(bool post_process, const std::string& gcode_path);

    // Starts a Script capability on a worker that talks to the child. Same completion
    // contract as ScriptAsyncRuntime::start.
    bool start_script(const std::string&                           plugin_key,
                      const std::string&                           capability_name,
                      std::function<void(const ScriptCompletion&)> on_done);

    ExecutionResult execute_post_process(const std::string&            plugin_key,
                                         const std::string&            capability_name,
                                         const SlicingPipelineContext& ctx,
                                         std::string&                  error);

    // Step.posSlice for a hosted slicing-pipeline plugin (proxied layer geometry, see
    // host/PluginHostLayers.hpp). Blocks the calling (slicing) thread; `canceled` is polled while
    // it waits and cancels the run. The plugin's edits come back in geometry_out, unchecked: the
    // caller validates them (plugin_layers::apply_result).
    ExecutionResult execute_layer_geometry(const std::string&           plugin_key,
                                           const std::string&           capability_name,
                                           nlohmann::json               geometry,
                                           const DynamicPrintConfig*    config,
                                           const std::function<bool()>& canceled,
                                           nlohmann::json&              geometry_out,
                                           std::string&                 error);

    // D3: imports plugin_key in edge-plugin-host (sandboxed) and returns the capabilities it
    // registered, strictly validated. Blocks the caller (never the UI thread: PluginManager calls
    // it from its load worker), bounded by the execute timeout. No plugin code runs in this
    // process. A malformed, hostile or dead helper fails the load and is reset; it never throws.
    bool load_in_helper(const std::string& plugin_key, std::vector<HostedCapabilityInfo>& capabilities, std::string& error);

    // Lifecycle events for a hosted plugin. Fire-and-forget: returns at once on any thread (it
    // only takes a short lock to queue the plain-data snapshot) and never throws. Per plugin at
    // most k_max_event_queue events wait; when full the OLDEST is dropped, with one log line per
    // overflow. The worker sends each plugin's queue as one batch, in order. At send time it
    // drops the batch for a plugin that is no longer loaded or has no enabled listener, and each
    // event naming a local path the plugin's grants do not cover (secret stores never pass, Full
    // access included). A dead, hung (k_event_timeout_ms) or misbehaving helper is reset and that
    // batch is lost; nothing waits for it. Never prompts: when the helper would need the "Run
    // anyway" prompt the batch is dropped.
    void post_lifecycle_event(const std::string& plugin_key, const LifecycleEventSnapshot& snapshot);
    // Names of the plugin's enabled, hosted capabilities that override on_lifecycle_event; empty
    // when the plugin is not loaded.
    static std::vector<std::string> lifecycle_listeners(const std::string& plugin_key);
    // Permission filter for one event (call with plugin_key's audit context set). False when a
    // path field names a denied/secret path, or a path the plugin's grants do not cover.
    static bool lifecycle_event_visible_to(const std::string& plugin_key, const LifecycleEventSnapshot& snapshot);

    std::size_t              pending_lifecycle_events(const std::string& plugin_key) const;
    std::vector<std::string> pending_lifecycle_event_names_for_testing(const std::string& plugin_key) const;
    std::uint64_t            lifecycle_events_dropped(const std::string& plugin_key) const;
    // Waits until no lifecycle batch is queued or being sent. False on timeout.
    bool                     wait_lifecycle_events_idle_for_testing(std::chrono::milliseconds timeout);
    static void              set_event_timeout_for_testing(int timeout_ms);

    // UI bridge (protocol 3): an event from one of a hosted plugin's windows, for the helper that
    // opened it (`generation`, HostCall::helper_generation of the call that made the window).
    // kind: k_ui_kind_message / _submit / _close / _click. Fire-and-forget like lifecycle events:
    // returns at once on any thread, never throws. At most k_max_ui_event_queue wait per plugin
    // (the oldest page message goes first). Never starts a helper for a window: events for a
    // helper that is gone are dropped and its windows closed. k_ui_kind_page (a plugin page tab's
    // message, generation 0) goes to whichever helper the plugin has, started if needed.
    struct UiEvent
    {
        std::uint64_t  generation{0};
        int            window{0};
        std::string    kind;
        nlohmann::json data;
    };
    void post_ui_event(const std::string& plugin_key, UiEvent event);

    // Cancels the in-flight request for plugin_key. Bound to that request id so a
    // later job with the same key is not cancelled.
    void cancel(const std::string& plugin_key);
    void unload(const std::string& plugin_key);
    // Stops the plugin's helper (live or parked) after any request it is running, so the next use
    // starts a new one with the current grants. Used when a grant is taken back (local network).
    void drop_helper(const std::string& plugin_key);
    bool has_active_run(const std::string& plugin_key) const;

    // SIGKILL / TerminateProcess the child. The next execute respawns.
    bool          kill_child_for_testing();
    std::int64_t  child_pid_for_testing() const;
    SandboxReport last_sandbox_report() const;

    // The plugin's live helper as EdgeSlicer confirmed it at its start (unsandboxed mode, UM-1).
    // `confinement` is EdgeSlicer's own look at the helper's token (observe_host_confinement), not
    // the helper's report; `report` is kept for the log only. Not running: default values.
    struct HelperSandboxStatus
    {
        bool            running{false};
        bool            unconfined_spec{false}; // started for the user's "Run without the sandbox"
        HostConfinement confinement{HostConfinement::Unknown};
        SandboxReport   report;
        std::uint64_t   generation{0};
    };
    HelperSandboxStatus helper_sandbox_status(const std::string& plugin_key) const;
    // The "No sandbox" badge (UM-2): the plugin's helper is running and EdgeSlicer saw no sandbox on
    // it. Driven by the token check, so a stored choice alone, or a helper's own claim, never sets it.
    bool                helper_runs_without_sandbox(const std::string& plugin_key) const;
    // Called (any thread, no lock held) when a helper that EdgeSlicer did not see confined starts or
    // stops, and when a plugin with a stored no-sandbox choice starts a confined one: the badges and
    // the "runs in the sandbox again" notice follow it. One listener; empty removes it.
    static void         set_sandbox_status_listener(std::function<void(const std::string& plugin_key)> listener);

    // Global key turned off (all), or a choice taken back (one plugin): the unconfined helper and the
    // programs it started are killed at once, whatever the worker is doing; the next use starts it with
    // the current spec (sandboxed). Change the key or the choice first. Any thread; never waits for a
    // running request.
    void                stop_unconfined_helpers(const std::string& plugin_key = {});
    // The same for running unconfined helpers whose choice no longer counts: the plugin's files changed,
    // or another EdgeSlicer on this data folder turned the mode or the choice off. A watch calls it while
    // such a helper runs (trust.json every second, the plugin's files every 15 seconds).
    void                stop_stale_unconfined_helpers();
    // Every running helper of a plugin that is not approved to run any more ("allow unsigned" turned off).
    void                stop_untrusted_helpers();
    // "Enable Python plugins" turned off: every helper is killed and none starts until it is turned on
    // again. The rest of the runtime ends with EdgeSlicer, as before.
    void                set_turned_off(bool off);
    // Private packages folders of helpers without the sandbox that have not ended yet
    // (plugin_private::sweep leaves them alone).
    std::vector<std::string> private_folders_in_use() const;

    void shutdown();

private:
    PluginHostClient() = default;
    ~PluginHostClient();

    struct Impl;
    std::shared_ptr<Impl> m_impl;
    Impl&                 impl();
};

} // namespace Slic3r::plugin_ipc
