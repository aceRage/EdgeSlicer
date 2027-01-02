#include "PluginHostClient.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "PluginHostChild.hpp"
#include "PluginHostProcess.hpp"
#include "PluginHostRpc.hpp"
#include "PluginIpcChannel.hpp"
#include "PluginIpcProtocol.hpp"
#include "PluginSandbox.hpp"
#include "PluginLocalhostRelay.hpp"

#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/Utils.hpp>
#include <slic3r/GUI/GUI.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/I18N.hpp>
#include <slic3r/GUI/format.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginNetworkHosts.hpp>
#include <slic3r/plugin/PluginPrivatePackages.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginPages.hpp>
#include <slic3r/plugin/OrcaApiVersion.hpp>
#include <slic3r/plugin/pluginTypes/slicingPipeline/SlicingPipelinePluginCapability.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <set>
#include <unordered_set>
#include <wx/app.h>
#include <wx/thread.h>

namespace Slic3r::plugin_ipc {
namespace {

std::atomic<bool>          g_force_in_process{false};
std::atomic<int>           g_execute_timeout_ms{k_default_timeout_ms};
std::atomic<int>           g_event_timeout_ms{k_event_timeout_ms};
std::atomic<std::uint64_t> g_spawn_count{0};
std::atomic<std::uint64_t> g_regrant_count{0};
// Lifecycle events for other plugins wait this long after the last job someone is waiting on (a page
// click, a run, a load) for plugin P, so a burst of clicks on P's page is not cut up by grant
// switches to listening plugins (owner hand test 2026-12-04: each switch 7-12 s, two or three per
// click). The events are then sent in one batch per plugin.
std::atomic<int>           g_event_defer_ms{1500};
// After deferred events ran for other plugins, P's page tab helper gets its grants back while
// nothing else is queued, if P was used this recently, so the next click finds it live.
constexpr long long        k_rewarm_window_ms = 60000;
std::atomic<std::uint64_t> g_next_generation{1};
// Helpers without open windows: at most this many at once. The Windows AppContainer setup keeps a
// single grant session per EdgeSlicer process (PluginSandboxWin.cpp, g_win): only one helper's
// folder grants are live at a time (Impl::granted), and the helper being used gets its grants
// back when it is selected (select_slot_locked).
constexpr std::size_t      k_max_helpers = 1;
// Helpers whose plugin has a window or panel open are parked instead of stopped when another
// plugin needs a helper (a slice with a pipeline plugin used to close the Dock Panel Demo panel,
// owner hand test 2026-12-01). At most this many; past that the least recently used one stops.
constexpr std::size_t      k_max_parked_helpers = 3;
// A helper start or grant switch at least this slow is logged as a warning.
constexpr long long        k_slow_helper_step_ms = 250;
std::atomic<bool>          g_logged_fallback{false};
std::function<void()>      g_job_hook_for_testing;
std::mutex                 g_windowed_for_testing_mutex;
std::string                g_windowed_for_testing;
std::mutex                 g_job_hook_mutex;
// Test seam (D3): rewrites every message read from the helper before it is validated, to play a
// hostile or broken helper against the real parent code.
std::function<void(nlohmann::json&)> g_reply_filter_for_testing;
std::mutex                           g_reply_filter_mutex;

void log_host_fallback_once(const char* reason)
{
    bool expected = false;
    if (!g_logged_fallback.compare_exchange_strong(expected, true, std::memory_order_relaxed))
        return;
    BOOST_LOG_TRIVIAL(warning) << "Plugin host fallback: " << reason << "; scripts and post-process run in-process";
}

void deliver_completion(std::function<void(const ScriptCompletion&)> on_done, const ScriptCompletion& completion)
{
    if (!on_done)
        return;
    if (wxTheApp == nullptr || wxIsMainThread())
        on_done(completion);
    else
        GUI::wxGetApp().CallAfter([on_done, completion]() { on_done(completion); });
}

void attach_plugin_identity(nlohmann::json& msg, const std::string& plugin_key)
{
    msg["plugin_key"] = plugin_key;
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor))
        return;
    msg["entry_path"]        = descriptor.entry_path;
    msg["plugin_root"]       = descriptor.plugin_root;
    msg["entry_package"]     = descriptor.entry_package;
    msg["name"]              = descriptor.name;
    msg["version"]           = descriptor.version;
    msg["installed_version"] = descriptor.installed_version;
    msg["required_orca_api"] = descriptor.required_orca_api;
    msg["author"]            = descriptor.author;
    msg["description"]       = descriptor.description;
    // H5: the helper cannot read trust.json; send the tree hash this side verified instead.
    const plugin_trust::TrustState trust = plugin_trust::evaluate(descriptor);
    if (trust.allowed())
        msg["verified_sha256"] = trust.sha256;
}

using HostedLoadOutcome = std::pair<std::vector<HostedCapabilityInfo>, std::string>;

struct Job
{
    // Events: send the plugin's queued lifecycle events (Impl::event_queues) as one batch.
    // UiEvents: send the plugin's queued window events (Impl::ui_queues) to the helper that made the windows.
    // LayerGeometry: Step.posSlice of a hosted slicing-pipeline plugin (answered like a post-process).
    enum class Kind { Script, PostProcess, Unload, Load, Events, UiEvents, LayerGeometry };
    Kind                                                                   kind{Kind::Script};
    std::string                                                            plugin_key;
    std::string                                                            capability_name;
    std::string                                                            write_root;
    std::string                                                            gcode_path;
    nlohmann::json                                                         msg;
    int                                                                    timeout_ms{k_default_timeout_ms};
    std::uint64_t                                                          request_id{0};
    std::function<void(const ScriptCompletion&)>                           on_done;
    std::shared_ptr<std::promise<std::pair<ExecutionResult, std::string>>> post_promise;
    std::shared_ptr<std::promise<HostedLoadOutcome>>                       load_promise;
    std::shared_ptr<nlohmann::json>                                        geometry_out;
    // Set once the caller has been told the outcome, so an error path never reports twice.
    bool                                                                   finished{false};
    // For the per-job timing line: how long it waited behind other jobs.
    std::chrono::steady_clock::time_point                                  queued_at{std::chrono::steady_clock::now()};
};

} // namespace

nlohmann::json PluginHostClient::config_snapshot(const DynamicPrintConfig* config)
{
    nlohmann::json out = nlohmann::json::object();
    if (config == nullptr)
        return out;
    for (const std::string& key : config->keys()) {
        if (is_gcode_full_config_banned(key))
            continue;
        try {
            out[key] = config->opt_serialize(key);
        } catch (...) {}
    }
    return out;
}

int PluginHostClient::execute_timeout_ms(bool post_process, const std::string& gcode_path)
{
    const int configured = g_execute_timeout_ms.load(std::memory_order_acquire);
    if (!post_process || configured != k_default_timeout_ms || gcode_path.empty())
        return configured;
    boost::system::error_code ec;
    const auto                sz = boost::filesystem::file_size(gcode_path, ec);
    if (ec)
        return configured;
    const std::uint64_t mb    = (sz + 1024ull * 1024ull - 1ull) / (1024ull * 1024ull);
    const std::uint64_t extra = mb * 2000ull;
    const std::uint64_t total = static_cast<std::uint64_t>(configured) + extra;
    return static_cast<int>(std::min<std::uint64_t>(total, k_max_timeout_ms));
}

namespace {
std::mutex                              g_status_listener_mutex;
std::function<void(const std::string&)> g_status_listener;

void notify_sandbox_status(const std::string& plugin_key)
{
    std::function<void(const std::string&)> listener;
    {
        std::lock_guard<std::mutex> lock(g_status_listener_mutex);
        listener = g_status_listener;
    }
    if (!listener)
        return;
    try {
        listener(plugin_key);
    } catch (...) {
        // Display only: never let it reach the worker.
    }
}
} // namespace

struct PluginHostClient::Impl
{
    // state_mutex: queue, active, loaded, worker, cancel flags. Never held across pump.
    // io_mutex: spawn, channel, reset. Held from writing a request through the matching reply.
    std::mutex                       state_mutex;
    std::mutex                       io_mutex;
    std::condition_variable          cv;
    std::deque<std::shared_ptr<Job>> queue;
    std::thread                      worker;
    // Helpers by plugin (2026-11-29, for the UI bridge). Each helper belongs to one plugin. At
    // most k_max_helpers run without open windows (one today, see there; least recently used
    // goes first); helpers with windows are parked (up to k_max_parked_helpers) and get their
    // grants back when selected; lifecycle events never start a helper while a plugin has
    // windows open (select_slot_locked). Under io_mutex. `cur` is the helper of the job being run
    // (idle_slot between jobs).
    struct Slot
    {
        SpawnedHost                     host;
        std::string                     data_dir;
        std::string                     resources_dir;
        std::unordered_set<std::string> loaded;
        SandboxSpec                     sandbox_spec;
        std::uint64_t                   generation{0}; // 0 = no helper; a new number per spawn
        std::string                     plugin_key;
        std::chrono::steady_clock::time_point last_used{};
        // What EdgeSlicer saw of this helper's token at its start (observe_host_confinement).
        HostConfinement                 confinement{HostConfinement::Unknown};
        // Folders the user allowed that Windows could not open to this helper's sandbox.
        std::vector<std::string>        left_out;
    };
    // Per plugin, the live helper's sandbox as EdgeSlicer confirmed it (helper_sandbox_status), under
    // status_mutex (never io_mutex, which a request holds for its whole run).
    mutable std::mutex                                              status_mutex;
    std::unordered_map<std::string, PluginHostClient::HelperSandboxStatus> sandbox_status;

    // Running helpers from their spawn on (the handshake included), so that a preference or "Use the
    // sandbox again" stops them at once: a request, a slice of another plugin or a loop in the plugin
    // does not delay it. Under status_mutex.
    struct HelperStop
    {
        std::uint64_t  generation{0};
        HostStopHandle handle;
        bool           unconfined{false};
        std::string    sha256;         // unconfined: the files the choice was found for
        bool           stopped{false}; // by one of the calls above
    };
    std::unordered_map<std::string, HelperStop> helper_stops;
    // Private folders of unconfined helpers, by generation, until the process has ended. Under status_mutex.
    std::unordered_map<std::uint64_t, std::string> private_folders;
    std::atomic<bool>                              turned_off{false};

    void register_helper_stop_locked(const Slot& slot)
    {
        if (slot.plugin_key.empty())
            return;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            HelperStop&                 entry = helper_stops[slot.plugin_key];
            release_host_stop_handle(entry.handle);
            entry.generation = slot.generation;
            entry.handle     = host_stop_handle(slot.host);
            entry.unconfined = slot.sandbox_spec.unconfined;
            entry.sha256     = slot.sandbox_spec.unconfined_sha256;
            entry.stopped    = false;
            if (entry.unconfined && !slot.sandbox_spec.private_packages.empty())
                private_folders[slot.generation] = boost::filesystem::path(slot.sandbox_spec.private_packages).parent_path().string();
        }
        if (slot.sandbox_spec.unconfined)
            ensure_watch();
    }

    // Kills the helpers `pick` chooses and queues their clean-up. Any thread; waits for nothing.
    std::vector<std::string> stop_helpers(const std::function<bool(const std::string&, const HelperStop&)>& pick)
    {
        std::vector<std::string>    keys;
        std::lock_guard<std::mutex> lock(status_mutex);
        for (auto& [key, entry] : helper_stops) {
            if (!pick(key, entry))
                continue;
            entry.stopped = true;
            stop_host_tree(entry.handle);
            // The badge must not outlive the process.
            const auto st = sandbox_status.find(key);
            if (st != sandbox_status.end() && st->second.generation == entry.generation)
                sandbox_status.erase(st);
            keys.push_back(key);
        }
        return keys;
    }

    // While a helper without the sandbox runs: does its choice still count? Another EdgeSlicer on the same
    // data folder can turn it off, and the plugin's files can change.
    std::thread             watch_thread;
    std::mutex              watch_mutex;
    std::condition_variable watch_cv;
    bool                    watch_stop{false};

    void ensure_watch()
    {
        std::lock_guard<std::mutex> lock(watch_mutex);
        if (watch_thread.joinable() || watch_stop)
            return;
        watch_thread = std::thread([this] {
            constexpr int k_files_every = 15;
            for (int tick = 1;; ++tick) {
                {
                    std::unique_lock<std::mutex> wait(watch_mutex);
                    if (watch_cv.wait_for(wait, std::chrono::seconds(1), [this] { return watch_stop; }))
                        return;
                }
                bool any = false, stale = false;
                {
                    std::vector<std::pair<std::string, std::string>> running;
                    {
                        std::lock_guard<std::mutex> lock(status_mutex);
                        for (const auto& [key, entry] : helper_stops)
                            if (entry.unconfined && !entry.stopped)
                                running.emplace_back(key, entry.sha256);
                    }
                    any                = !running.empty();
                    const bool allowed = !any || unconfined_mode_allowed();
                    for (const auto& [key, sha256] : running)
                        stale = stale || !allowed || !plugin_trust::is_unconfined(key, sha256);
                }
                if (stale || (any && tick % k_files_every == 0))
                    PluginHostClient::instance().stop_stale_unconfined_helpers();
            }
        });
    }
    void end_watch()
    {
        {
            std::lock_guard<std::mutex> lock(watch_mutex);
            watch_stop = true;
        }
        watch_cv.notify_all();
        if (watch_thread.joinable())
            watch_thread.join();
        std::lock_guard<std::mutex> lock(watch_mutex);
        watch_thread = std::thread();
        watch_stop   = false;
    }
    std::string sandbox_choice_changed_error() const
    {
        return turned_off.load(std::memory_order_acquire) ?
                   _u8L("Python plugins are turned off in Preferences.") :
                   _u8L("The plugin was stopped because its sandbox setting changed. Run it again.");
    }
    // The helper in this slot was stopped by the user's change of the sandbox setting.
    bool stopped_by_sandbox_choice(const Slot& slot) const
    {
        std::lock_guard<std::mutex> lock(status_mutex);
        const auto                  it = helper_stops.find(slot.plugin_key);
        return it != helper_stops.end() && it->second.generation == slot.generation && it->second.stopped;
    }

    void publish_status_locked(const Slot& slot, const SandboxReport& report)
    {
        if (slot.plugin_key.empty())
            return;
        PluginHostClient::HelperSandboxStatus st;
        st.running         = slot.host.valid();
        st.unconfined_spec = slot.sandbox_spec.unconfined;
        st.confinement     = slot.confinement;
        st.report          = report;
        st.generation      = slot.generation;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            sandbox_status[slot.plugin_key] = st;
        }
        if (st.confinement != HostConfinement::Confined || plugin_trust::has_unconfined_entry(slot.plugin_key))
            notify_sandbox_status(slot.plugin_key);
    }
    void clear_status_locked(const Slot& slot)
    {
        if (slot.plugin_key.empty())
            return;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(status_mutex);
            const auto it = sandbox_status.find(slot.plugin_key);
            if (it != sandbox_status.end() && it->second.generation == slot.generation) {
                changed = it->second.confinement != HostConfinement::Confined;
                sandbox_status.erase(it);
            }
            const auto stop = helper_stops.find(slot.plugin_key);
            if (stop != helper_stops.end() && stop->second.generation == slot.generation) {
                release_host_stop_handle(stop->second.handle);
                helper_stops.erase(stop);
            }
        }
        if (changed)
            notify_sandbox_status(slot.plugin_key);
    }
    std::unordered_map<std::string, std::unique_ptr<Slot>> slots;
    Slot                                                   idle_slot;
    Slot*                                                  cur{&idle_slot};
    // The helper whose OS folder grants are live (Windows keeps one grant session per process);
    // nullptr when none. A live helper other than this one is parked.
    Slot*                                                  granted{nullptr};
    std::unordered_set<std::string>  active;
    std::atomic<bool>                stopping{false};
    std::atomic<bool>                cancel_requested{false};
    std::atomic<std::int64_t>        live_pid{0};
#ifdef _WIN32
    std::atomic<void*> live_process{nullptr};
#endif
    std::string                cancel_plugin_key;
    std::string                running_plugin_key;
    std::uint64_t              cancel_request_id{0};
    std::uint64_t              running_request_id{0};
    std::atomic<std::uint64_t> next_id{1};
    SandboxReport              sandbox_report;

    // UI events for a hosted plugin's windows (page messages, submit, close, notification
    // clicks), under state_mutex. Delivered only to the helper that created the window
    // (`generation`); never to a later one, which has no Python object for it.
    struct PendingUi
    {
        std::deque<PluginHostClient::UiEvent> events;
        bool                                  drain_queued{false};
    };
    std::unordered_map<std::string, PendingUi> ui_queues;

    // The plugin of the last job someone was waiting on (Script, Load, UiEvents) and when it
    // started or ended, under state_mutex. Events for other plugins wait g_event_defer_ms after it.
    std::string                           interactive_plugin_key;
    std::chrono::steady_clock::time_point interactive_at{};
    // Set when events for another plugin ran after interactive_plugin_key's last job: its helper
    // lost its grants and gets them back when the worker is idle (rewarm_interactive_helper).
    bool                                  rewarm_pending{false};

    static bool job_is_interactive(const Job& job)
    {
        return job.kind == Job::Kind::Script || job.kind == Job::Kind::Load || job.kind == Job::Kind::UiEvents;
    }

    // The next job to run: the first in the queue, except that an Events batch for a plugin other
    // than the one in interactive use waits out g_event_defer_ms. `wait_ms` is how long until a
    // waiting batch may go. Shutdown takes everything in order.
    std::deque<std::shared_ptr<Job>>::iterator pick_job_locked(long long& wait_ms)
    {
        wait_ms = 0;
        if (stopping.load(std::memory_order_acquire) || queue.empty())
            return queue.begin();
        const int defer_ms = g_event_defer_ms.load(std::memory_order_acquire);
        long long remaining = 0;
        if (defer_ms > 0 && !interactive_plugin_key.empty()) {
            const long long since =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - interactive_at).count();
            remaining = since < defer_ms ? defer_ms - since : 0;
        }
        for (auto it = queue.begin(); it != queue.end(); ++it) {
            const Job& job = **it;
            if (remaining > 0 && job.kind == Job::Kind::Events && job.plugin_key != interactive_plugin_key)
                continue;
            return it;
        }
        wait_ms = remaining;
        return queue.end();
    }

    void mark_interactive_locked(const std::string& plugin_key)
    {
        interactive_plugin_key = plugin_key;
        interactive_at         = std::chrono::steady_clock::now();
        rewarm_pending         = false;
    }

    // Idle only: gives the page tab helper of the plugin in interactive use its grants back after
    // events for other plugins took them, so the next click does not wait for the switch.
    void rewarm_interactive_helper()
    {
        std::string key;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (!rewarm_pending || !queue.empty() || stopping.load(std::memory_order_acquire))
                return;
            rewarm_pending = false;
            const long long since =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - interactive_at).count();
            if (since > k_rewarm_window_ms)
                return;
            key = interactive_plugin_key;
        }
        std::unique_lock<std::mutex> io(io_mutex, std::try_to_lock);
        if (!io.owns_lock())
            return;
        const auto it = slots.find(key);
        if (it == slots.end() || !slot_is_tab_held(key, *it->second) || granted == it->second.get())
            return;
        BOOST_LOG_TRIVIAL(info) << "plugin helper for " << key << ": grants back while idle (page tab in use)";
        select_slot_locked(key, /*background=*/false, /*evict=*/false);
    }

    // The helper for plugin_key becomes `cur` (created empty when there is none). Evicts the
    // least recently used helper without open windows when k_max_helpers would be exceeded.
    // Background work (lifecycle events) never evicts a helper whose plugin has windows open:
    // it returns false instead and the batch is dropped, so a listening plugin cannot close
    // another plugin's panel. Work the person asked for (a run, a slice, a load) always gets
    // its helper.
    // A helper whose plugin has a window or panel open is parked (kept alive, grants handed
    // on) rather than stopped, so a slice with a pipeline plugin no longer closes another
    // plugin's panel (owner hand test 2026-12-01).
    bool slot_has_windows(const std::string& key, const Slot& slot) const
    {
        if (!slot.host.valid())
            return false;
        {
            std::lock_guard<std::mutex> lock(g_windowed_for_testing_mutex);
            if (!g_windowed_for_testing.empty() && g_windowed_for_testing == key)
                return true;
        }
        return PluginHostUi::hosted_window_count(key) > 0;
    }
    // Parked rather than stopped when another plugin needs the helper: a window or panel open,
    // or a notification action not clicked yet (its on_click lives only in this helper). Only
    // real windows make background work (lifecycle events) give way, as before.
    // A plugin page tab that has been shown parks it too (its Python side, threads included, stays
    // alive), but like a notification it never makes background work give way: page tabs stay
    // open for the whole session.
    bool slot_is_parkable(const std::string& key, const Slot& slot) const
    {
        return slot_has_windows(key, slot) ||
               (slot.host.valid() && (PluginHostUi::hosted_pending_click_count(key) > 0 || plugin_pages::view_count(key) > 0));
    }

    // Kept warm (owner decision 2026-12-03): a running helper whose plugin has a page tab open is
    // never stopped to make room for another plugin, lifecycle-event-only plugins included, so
    // each click on the page does not start a new helper and import the plugin again (about 3-4 s
    // under the AppContainer). One per open tab, on top of the parked cap; a hidden tab (Home >
    // tab gear) is still open. When the tab closes (page disabled, plugin unloaded) the helper is
    // an ordinary parked or plain helper again.
    bool slot_is_tab_held(const std::string& key, const Slot& slot) const
    {
        return slot.host.valid() && plugin_pages::view_count(key) > 0;
    }

    // make_sandbox_spec reads the plugin's grants and narrows them around the secret stores; it
    // runs for every job, so its time is logged (owner 2026-12-03: preset writes felt slow).
    static SandboxSpec timed_sandbox_spec(const std::string& plugin_key, const std::string& write_root)
    {
        const auto        start = std::chrono::steady_clock::now();
        SandboxSpec       spec  = make_sandbox_spec(plugin_key, write_root);
        const long long   ms    = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
        if (ms >= k_slow_helper_step_ms)
            BOOST_LOG_TRIVIAL(warning) << "plugin " << plugin_key << ": sandbox spec took " << ms << " ms";
        else
            BOOST_LOG_TRIVIAL(debug) << "plugin " << plugin_key << ": sandbox spec took " << ms << " ms";
        return spec;
    }

    bool select_slot_locked(const std::string& plugin_key, bool background = false, bool evict = true)
    {
        auto it = slots.find(plugin_key);
        if (it == slots.end() && background && slots.size() >= k_max_helpers) {
            for (const auto& [key, slot] : slots)
                if (slot_has_windows(key, *slot))
                    return false;
        }
        // The other helpers, least recently used first: those without windows go while the
        // target plus them would exceed k_max_helpers, those with windows (parked) only past
        // k_max_parked_helpers.
        const bool target_windowed = it != slots.end() && slot_is_parkable(it->first, *it->second);
        for (int pass = 0; evict && pass < 2; ++pass) {
            for (;;) {
                const bool  target_held = it != slots.end() && slot_is_tab_held(it->first, *it->second);
                std::size_t plain = target_windowed ? 0 : 1, windowed = target_windowed && !target_held ? 1 : 0;
                for (const auto& [key, slot] : slots) {
                    if (key == plugin_key || slot_is_tab_held(key, *slot))
                        continue;
                    if (slot_is_parkable(key, *slot))
                        ++windowed;
                    else
                        ++plain;
                }
                if (pass == 0 ? plain <= k_max_helpers : windowed <= k_max_parked_helpers)
                    break;
                auto victim = slots.end();
                for (auto s = slots.begin(); s != slots.end(); ++s) {
                    if (s->first == plugin_key || slot_is_tab_held(s->first, *s->second) ||
                        slot_is_parkable(s->first, *s->second) != (pass == 1))
                        continue;
                    if (victim == slots.end() || s->second->last_used < victim->second->last_used)
                        victim = s;
                }
                if (victim == slots.end())
                    break;
                cur = victim->second.get();
                reset_child_locked();
                slots.erase(victim);
            }
        }
        it = slots.find(plugin_key);
        if (it == slots.end()) {
            auto slot        = std::make_unique<Slot>();
            slot->plugin_key = plugin_key;
            it               = slots.emplace(plugin_key, std::move(slot)).first;
        }
        cur            = it->second.get();
        cur->last_used = std::chrono::steady_clock::now();
        // A parked helper (still running, its grants handed to another helper since) gets its
        // folder grants back before it does anything.
        // An unconfined helper holds no grants and needs none.
        if (cur->host.valid() && granted != cur && !cur->sandbox_spec.unconfined) {
            granted = nullptr;
            std::string why;
            const auto  regrant_start = std::chrono::steady_clock::now();
            g_regrant_count.fetch_add(1, std::memory_order_relaxed);
            const bool  regranted     = regrant_host_sandbox(cur->host, cur->sandbox_spec, why);
            const long long regrant_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - regrant_start).count();
            if (regrant_ms >= k_slow_helper_step_ms)
                BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << plugin_key << ": sandbox grants back in " << regrant_ms << " ms (helper switch)";
            else
                BOOST_LOG_TRIVIAL(info) << "plugin helper for " << plugin_key << ": sandbox grants back in " << regrant_ms << " ms (helper switch)";
            if (regranted) {
                granted = cur;
            } else {
                BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << plugin_key << " could not get its sandbox grants back (" << why
                                           << "); it is restarted";
                reset_child_locked();
            }
        }
        live_pid.store(cur->host.valid() ? cur->host.pid : 0, std::memory_order_release);
#ifdef _WIN32
        live_process.store(cur->host.valid() ? cur->host.process : nullptr, std::memory_order_release);
#endif
        return true;
    }

    void reset_all_slots_locked()
    {
        for (auto& [key, slot] : slots) {
            cur = slot.get();
            reset_child_locked();
        }
        slots.clear();
        cur = &idle_slot;
        reset_child_locked();
    }

    // Lifecycle events, under state_mutex. One bounded FIFO per plugin; at most one Events job per
    // plugin waits in `queue` (drain_queued). events_outstanding counts Events jobs queued or
    // running, for wait_lifecycle_events_idle_for_testing.
    struct PendingEvents
    {
        std::deque<LifecycleEventSnapshot> events;
        bool                               drain_queued{false};
        bool                               overflow_logged{false};
        std::uint64_t                      dropped{0};
    };
    std::unordered_map<std::string, PendingEvents> event_queues;
    std::size_t                                    events_outstanding{0};
    std::condition_variable                        events_idle_cv;

    void event_job_done()
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        if (events_outstanding > 0)
            --events_outstanding;
        if (events_outstanding == 0)
            events_idle_cv.notify_all();
    }

    bool is_cancelled_locked(std::uint64_t request_id) const
    {
        return cancel_requested.load(std::memory_order_acquire) && request_id != 0 && cancel_request_id == request_id;
    }

    void consume_cancel_locked(std::uint64_t request_id)
    {
        if (request_id != 0 && cancel_request_id == request_id) {
            cancel_requested.store(false, std::memory_order_release);
            cancel_plugin_key.clear();
            cancel_request_id = 0;
        }
    }

    void ensure_worker_locked()
    {
        if (worker.joinable())
            return;
        worker = std::thread([this] { worker_loop(); });
    }

    void kill_live()
    {
#ifdef _WIN32
        void* h = live_process.load(std::memory_order_acquire);
        if (h)
            kill_host_handle(h);
#else
        const std::int64_t pid = live_pid.load(std::memory_order_acquire);
        if (pid > 0)
            kill_host_pid(pid);
#endif
    }

    void fail_job(Job& job, const std::string& error, bool cancelled)
    {
        if (job.kind == Job::Kind::Unload || job.kind == Job::Kind::Events || job.kind == Job::Kind::UiEvents || job.finished)
            return;
        job.finished = true;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            active.erase(job.plugin_key);
            if (running_request_id == job.request_id) {
                running_plugin_key.clear();
                running_request_id = 0;
            }
            if (cancelled)
                consume_cancel_locked(job.request_id);
        }
        if (job.kind == Job::Kind::Script) {
            ScriptCompletion completion;
            completion.error     = error;
            completion.cancelled = cancelled;
            deliver_completion(job.on_done, completion);
        } else if (job.kind == Job::Kind::Load) {
            if (job.load_promise)
                job.load_promise->set_value({{}, error.empty() ? std::string("plugin host load failed") : error});
        } else if (job.post_promise) {
            job.post_promise->set_value({ExecutionResult::failure(PluginResult::FatalError, error), error});
        }
    }

    // H2: every message from the helper goes through the schema check. A violation is reported
    // like a transport failure, and every caller then kills and resets the helper.
    bool read_child(nlohmann::json& msg, int timeout_ms, std::string& error)
    {
        if (!cur->host.channel.read_json(msg, timeout_ms, error))
            return false;
        {
            std::function<void(nlohmann::json&)> filter;
            {
                std::lock_guard<std::mutex> lock(g_reply_filter_mutex);
                filter = g_reply_filter_for_testing;
            }
            if (filter)
                filter(msg);
        }
        std::string why;
        if (!validate_child_message(msg, why)) {
            error = "plugin host protocol violation: " + why;
            BOOST_LOG_TRIVIAL(error) << error;
            return false;
        }
        return true;
    }

    bool prompt_unsandboxed(std::unique_lock<std::mutex>& io,
                            const std::string&            plugin_key,
                            const std::string&            reason,
                            std::string&                  error,
                            bool                          allow_prompt = true)
    {
        if (!allow_prompt) {
            // Background work (lifecycle events) never shows the dialog; it runs only on a choice
            // the user already made for these files.
            if (unsandboxed_run_already_allowed(plugin_key))
                return true;
            error = "the OS sandbox is unavailable and the plugin was not allowed to run without it";
            return false;
        }
        io.unlock();
        bool       applied = false;
        const bool ok      = allow_unsandboxed_run(plugin_key, reason, applied, error);
        io.lock();
        if (stopping.load(std::memory_order_acquire)) {
            error = "plugin host is shutting down";
            return false;
        }
        return ok;
    }

    bool ensure_started_locked(std::unique_lock<std::mutex>& io, const SandboxSpec& requested_spec, std::string& error, bool allow_prompt = true)
    {
        if (stopping.load(std::memory_order_acquire)) {
            error = "plugin host is shutting down";
            return false;
        }
        if (turned_off.load(std::memory_order_acquire)) {
            error = sandbox_choice_changed_error();
            return false;
        }
        // Local network (owner 2026-12-01): a plugin whose network grants name a local-network
        // host is asked about once per version, at its first use, before its helper starts.
        // Background work never asks; without a stored Allow the helper gets no LAN capability.
        SandboxSpec spec = requested_spec;
        if (!spec.allow_lan && spec.lan_wanted && allow_prompt && !spec.plugin_key.empty() &&
            plugin_trust::lan_access(spec.plugin_key, spec.plugin_version) == plugin_trust::LanAccess::Unknown) {
            io.unlock();
            std::string lan_error;
            const bool  lan_allowed = request_lan_access(spec.plugin_key, spec.plugin_version, lan_error);
            io.lock();
            if (!lan_error.empty())
                BOOST_LOG_TRIVIAL(info) << "plugin " << spec.plugin_key << ": " << lan_error;
            if (stopping.load(std::memory_order_acquire)) {
                error = "plugin host is shutting down";
                return false;
            }
            spec.allow_lan = lan_allowed;
        }
        // Localhost (owner 2026-12-01, option 2): the same question for services on this computer,
        // which the helper reaches only through EdgeSlicer's relay.
        if (!spec.allow_localhost && spec.localhost_wanted && allow_prompt && !spec.plugin_key.empty() &&
            plugin_trust::localhost_access(spec.plugin_key, spec.plugin_version) == plugin_trust::LanAccess::Unknown) {
            io.unlock();
            std::string localhost_error;
            const bool  localhost_allowed = request_localhost_access(spec.plugin_key, spec.plugin_version, localhost_error);
            io.lock();
            if (!localhost_error.empty())
                BOOST_LOG_TRIVIAL(info) << "plugin " << spec.plugin_key << ": " << localhost_error;
            if (stopping.load(std::memory_order_acquire)) {
                error = "plugin host is shutting down";
                return false;
            }
            spec.allow_localhost = localhost_allowed;
            if (localhost_allowed)
                spec.relay_hosts = relay_this_computer_addresses();
        }
        const std::string current_data = Slic3r::data_dir();
        const std::string current_res  = Slic3r::resources_dir();
        if (cur->host.valid() && (current_data != cur->data_dir || current_res != cur->resources_dir || !sandbox_specs_equal(cur->sandbox_spec, spec)))
            reset_child_locked();
        if (cur->host.valid())
            return true;

        // H4: fail closed. A missing or unsigned helper stops the run here with a clear message
        // (before any "Run anyway" prompt: that override is for a missing OS sandbox only).
        {
            std::string why;
            if (!helper_runnable(why)) {
                error = why;
                BOOST_LOG_TRIVIAL(error) << error;
                return false;
            }
        }

#ifndef __APPLE__
        // macOS: the parent is never in the helper's App Sandbox, so probe_os_sandbox() is
        // always false there and would prompt every user before spawn. Handshake is the
        // source of truth (child reports kind=app-sandbox via sandbox_check).
        // Unconfined: the user already chose to run this plugin without the sandbox, so the
        // "sandbox unavailable" question does not apply (design 2.1).
        if (!spec.unconfined && !os_sandbox_available() && !sandbox_env_disable_requested()) {
            if (!prompt_unsandboxed(io, spec.plugin_key, probe_os_sandbox().reason, error, allow_prompt))
                return false;
        }
#endif

        // A sandboxed spawn replaces whichever helper's grants were live (that helper, if still
        // running, is parked from now on). An unconfined spawn opens no grant session, so the live
        // one (another plugin's parked helper) stays as it is.
        if (!spec.unconfined)
            granted = nullptr;
        if (spec.unconfined && !plugin_private::ensure_folder(spec.plugin_key, spec.unconfined_sha256, error))
            return false;
        const auto spawn_start = std::chrono::steady_clock::now();
        if (!spawn_host(cur->host, spec, error)) {
            error = "The plugin helper (edge-plugin-host) could not start, so the plugin did not run: " + error;
            return false;
        }
        if (!spec.unconfined)
            granted = cur;
        {
            const long long spawn_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - spawn_start).count();
            if (spawn_ms >= k_slow_helper_step_ms)
                BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << spec.plugin_key << " started in " << spawn_ms << " ms";
            else
                BOOST_LOG_TRIVIAL(info) << "plugin helper for " << spec.plugin_key << " started in " << spawn_ms << " ms";
        }
        // A new helper is a new session of the plugin: a No given to the last one is asked again.
        plugin_net::PromptGate::instance().forget(spec.plugin_key);
        plugin_files::forget(spec.plugin_key);
        const std::vector<std::string> left_before = std::move(cur->left_out);
        cur->left_out = spec.unconfined ? std::vector<std::string>() : sandbox_ungranted_folders();
        if (!cur->left_out.empty() && cur->left_out != left_before)
            plugin_files::report_left_out(spec.plugin_key, cur->left_out);
        g_spawn_count.fetch_add(1, std::memory_order_relaxed);
        cur->generation = g_next_generation.fetch_add(1, std::memory_order_relaxed);
        live_pid.store(cur->host.pid, std::memory_order_release);
#ifdef _WIN32
        live_process.store(cur->host.process, std::memory_order_release);
#endif
        cur->data_dir      = current_data;
        cur->resources_dir = current_res;
        cur->sandbox_spec  = spec;
        // First reachable for the calls that stop helpers, then what they act on is read once more: a
        // switch while this helper was starting is caught by one or the other, before any plugin code is
        // sent to it.
        register_helper_stop_locked(*cur);
        if (turned_off.load(std::memory_order_acquire) || (spec.unconfined && !unconfined_effective(spec.plugin_key))) {
            error = sandbox_choice_changed_error();
            reset_child_locked();
            return false;
        }

        SandboxSpec told = spec;
        told.user_folders.insert(told.user_folders.end(), cur->left_out.begin(), cur->left_out.end());
        nlohmann::json hello = {
            {"type", k_type_hello},           {"protocol_version", k_protocol_version}, {"data_dir", cur->data_dir},
            {"resources_dir", cur->resources_dir}, {"sandbox", sandbox_spec_to_json(told)},
        };
        if (!cur->host.channel.write_json(hello, k_handshake_timeout_ms, error)) {
            enrich_host_error(cur->host, error);
            reset_child_locked();
            return false;
        }
        nlohmann::json reply;
        if (!read_child(reply, k_handshake_timeout_ms, error)) {
            enrich_host_error(cur->host, error);
            reset_child_locked();
            return false;
        }
        if (reply["type"].get<std::string>() != k_type_hello_ok) {
            error = "plugin host handshake failed";
            reset_child_locked();
            return false;
        }
        const int remote = static_cast<int>(reply["protocol_version"].get<std::int64_t>());
        if (!handshake_versions_compatible(remote, error)) {
            reset_child_locked();
            return false;
        }
        sandbox_report = sandbox_report_from_json(reply.contains("sandbox") ? reply["sandbox"] : nlohmann::json::object());
        if (sandbox_report.degraded)
            BOOST_LOG_TRIVIAL(warning) << "plugin host OS sandbox is degraded: " << sandbox_report.detail;
        // M8: do not take the child's word for it.
        {
            std::string unconfirmed;
            if (!verify_child_sandbox(cur->host, sandbox_report, unconfirmed)) {
                BOOST_LOG_TRIVIAL(error) << "plugin host sandbox not confirmed by EdgeSlicer: " << unconfirmed;
                sandbox_report.applied = false;
                sandbox_report.kind    = k_sandbox_kind_none;
                sandbox_report.detail  = unconfirmed;
            }
        }
        // EdgeSlicer's own look at the helper's token (the badge and the [AUDIT] line use this,
        // never the helper's report).
        cur->confinement = observe_host_confinement(cur->host);
        if (spec.unconfined) {
            // The user's choice. The mode comes from this side's spec only: a helper that reports
            // "none" on its own for a sandboxed spec is a sandbox failure (below), not a choice.
            BOOST_LOG_TRIVIAL(warning) << "[AUDIT] plugin=" << spec.plugin_key << " version=" << spec.plugin_version
                                       << " helper pid=" << cur->host.pid << " started WITHOUT the sandbox (user's choice); token "
                                       << host_confinement_name(cur->confinement);
            publish_status_locked(*cur, sandbox_report);
            return true;
        }
        // M2: Landlock below ABI 3 leaves truncate() unhandled: not a shipping sandbox.
        const bool weak_landlock = sandbox_report.kind == k_sandbox_kind_landlock_seccomp && sandbox_report.landlock_abi < 3;
        const bool shipping = sandbox_report.applied && sandbox_kind_is_shipping(sandbox_report.kind) && !weak_landlock;
        if (!shipping && !sandbox_env_disable_requested()) {
            const std::string reason = sandbox_report.detail.empty() ? std::string("plugin host reported no shipping OS sandbox") :
                                                                       sandbox_report.detail;
            if (!prompt_unsandboxed(io, spec.plugin_key, reason, error, allow_prompt)) {
                reset_child_locked();
                return false;
            }
        }
        publish_status_locked(*cur, sandbox_report);
        return true;
    }

    void reset_child_locked()
    {
        // Drop the published pid/handle before reap so a recycled pid (or a
        // reused HANDLE) cannot be killed by a concurrent cancel.
        live_pid.store(0, std::memory_order_release);
#ifdef _WIN32
        live_process.store(nullptr, std::memory_order_release);
#endif
        clear_status_locked(*cur);
        const bool was_unconfined = cur->host.valid() && cur->sandbox_spec.unconfined;
        if (cur->host.valid()) {
            const std::int64_t ended_pid = cur->host.pid;
            kill_host(cur->host);
            // A parked helper's grants were already handed on, and an unconfined helper never held
            // any: leave the live session alone.
            if (granted == cur && !cur->sandbox_spec.unconfined)
                close_host(cur->host);
            else
                close_host_keep_grants(cur->host);
            remove_helper_leftovers(cur->sandbox_spec, ended_pid);
            plugin_files::remove_project_copies(cur->sandbox_spec.plugin_key);
        }
        if (granted == cur)
            granted = nullptr;
        if (was_unconfined) {
            // Its process has ended: a packages folder nothing uses any more can go.
            {
                std::lock_guard<std::mutex> lock(status_mutex);
                private_folders.erase(cur->generation);
            }
            plugin_private::sweep();
        }
        cur->confinement = HostConfinement::Unknown;
        cur->loaded.clear();
        // The windows this helper opened have no Python object any more: close them (on the UI
        // thread; their on_close cannot run). Their queued UI events are dropped at send time.
        if (cur->generation != 0 && !cur->plugin_key.empty()) {
            const std::size_t open = PluginHostUi::hosted_window_count(cur->plugin_key);
            if (open > 0)
                BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << cur->plugin_key << " stopped; its " << open
                                           << " window(s) close with it";
            PluginHostUi::close_hosted_windows(cur->plugin_key, cur->generation);
            // The plugin's page tabs stay; their pages start over with the next helper.
            plugin_pages::notify_helper_stopped(cur->plugin_key);
        }
        cur->generation = 0;
    }

    // Imports plugin_key in the helper (once per helper process). With `capabilities`, the import
    // is always asked for again (the helper answers from its already-loaded copy) and the
    // capability list the helper returns is parsed strictly into it (D3). The helper may relay
    // the plugin's load-time permission request and audit checks while EdgeSlicer waits.
    bool load_plugin_locked(const std::string& plugin_key, std::string& error, std::vector<HostedCapabilityInfo>* capabilities = nullptr)
    {
        if (capabilities == nullptr && cur->loaded.count(plugin_key))
            return true;
        // Leftovers the tree hash skips (__pycache__, an old extract folder) must not be imported. The
        // sandboxed helper cannot delete them: its plugin folder is read-only.
        {
            PluginDescriptor descriptor;
            std::string      left;
            if (PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) && !descriptor.plugin_root.empty() &&
                !discard_stale_plugin_import_artifacts(boost::filesystem::path(descriptor.plugin_root), left)) {
                error = GUI::format(_u8L("Files left over from an earlier run of the plugin could not be deleted: %1%"), left);
                return false;
            }
        }
        nlohmann::json msg = {
            {"type", k_type_load},
            {"id", next_id.fetch_add(1, std::memory_order_relaxed)},
        };
        attach_plugin_identity(msg, plugin_key);
        const std::uint64_t id         = msg["id"].get<std::uint64_t>();
        const int           timeout_ms = g_execute_timeout_ms.load();
        const auto          load_start = std::chrono::steady_clock::now();
        if (!cur->host.channel.write_json(msg, timeout_ms, error)) {
            reset_child_locked();
            return false;
        }
        nlohmann::json reply;
        const bool     loaded = pump_until_result(plugin_key, std::string(), id, timeout_ms, reply, error, k_type_load_ok, /*during_load=*/true);
        {
            const long long load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - load_start).count();
            if (load_ms >= k_slow_helper_step_ms)
                BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << plugin_key << ": plugin imported in " << load_ms << " ms";
            else
                BOOST_LOG_TRIVIAL(info) << "plugin helper for " << plugin_key << ": plugin imported in " << load_ms << " ms";
        }
        if (!loaded) {
            if (error.empty())
                error = "plugin host load failed";
            PluginHostUi::finish_hosted_load(plugin_key, false, false);
            reset_child_locked();
            return false;
        }
        if (capabilities != nullptr) {
            std::string why;
            if (!parse_hosted_capabilities(reply, *capabilities, why)) {
                error = "plugin host protocol violation: " + why;
                BOOST_LOG_TRIVIAL(error) << error;
                capabilities->clear();
                PluginHostUi::finish_hosted_load(plugin_key, false, false);
                reset_child_locked();
                return false;
            }
        }
        cur->loaded.insert(plugin_key);
        // What on_load asked to show (a settings window, a notification) appears now. Only for the
        // plugin's load proper (Job::Kind::Load): a re-import on a new helper (after a reset or an
        // eviction, before a run or an event batch) does not show it again; those windows are
        // reported closed to the plugin.
        const bool             first_load = capabilities != nullptr;
        const std::vector<int> released   = PluginHostUi::finish_hosted_load(plugin_key, true, first_load);
        for (const int window : released) {
            PluginHostClient::UiEvent e;
            e.generation = cur->generation;
            e.window     = window;
            e.kind       = k_ui_kind_close;
            PluginHostClient::instance().post_ui_event(plugin_key, std::move(e));
        }
        return true;
    }

    // False while a slicing step (post-process, layer geometry) runs: the UI thread may be
    // waiting for it, so a permission question must not block on the UI thread (see
    // PluginAuditManager.cpp, request_permission). Worker thread only.
    bool job_may_block_on_ui{true};

    // Answers one host_call or audit_check from the helper of `slot` (hosting plugin_key), as that
    // plugin. The helper's own claim of identity is only accepted when it names the same plugin.
    nlohmann::json answer_helper_request(Slot&                 slot,
                                         const std::string&    plugin_key,
                                         const std::string&    capability,
                                         const nlohmann::json& msg,
                                         bool                  during_load,
                                         std::function<bool()> cancelled    = {},
                                         int                   remaining_ms = -1)
    {
        const std::string    type = msg.value("type", std::string());
        const std::uint64_t  id   = msg.value("id", static_cast<std::uint64_t>(0));
        if (type == k_type_host_call) {
            HostCall          call;
            const std::string claimed = msg.value("plugin_key", std::string());
            call.plugin_key           = claimed.empty() ? plugin_key : claimed;
            call.capability           = msg.value("capability", capability);
            call.method               = msg.value("method", std::string());
            call.args                 = msg.value("args", nlohmann::json::object());
            call.during_load          = during_load;
            call.helper_generation    = slot.generation;
            call.cancelled            = std::move(cancelled);
            call.remaining_ms         = remaining_ms;
            call.may_block_on_ui      = job_may_block_on_ui;
            // From this side's spec of the helper, never from its message.
            call.unconfined           = slot.sandbox_spec.unconfined;
#ifdef _WIN32
            call.helper_process       = slot.host.process;
#endif
            call.left_out             = slot.left_out;
            const HostResult hr       = handle_host_call(call);
            nlohmann::json   reply    = {{"type", k_type_host_result}, {"id", id}, {"ok", hr.ok}};
            if (hr.ok) {
                reply["value"] = hr.value;
            } else {
                reply["error"] = hr.error;
                BOOST_LOG_TRIVIAL(warning) << "plugin " << plugin_key << ": host call " << call.method << " refused: " << hr.error;
            }
            return reply;
        }
        // audit_check
        std::vector<std::string> targets;
        if (msg.contains("targets") && msg["targets"].is_array()) {
            for (const auto& t : msg["targets"])
                if (t.is_string())
                    targets.push_back(t.get<std::string>());
        }
        const std::string event_name = msg.value("event", std::string());
        bool              allowed    = true;
        std::string       reason;
        if (PluginAuditManager::instance().current_plugin() != plugin_key) {
            allowed = false;
            reason  = "audit_check plugin_key does not match the active Edge audit context";
        } else if (slot.sandbox_spec.unconfined) {
            // Unconfined (the user's choice, D3 a): no question and no grant; only the secret-store
            // deny-list answers no (best effort). The helper normally decides this itself.
            const boost::filesystem::path own = boost::filesystem::path(slot.sandbox_spec.private_packages).parent_path();
            for (const std::string& target : targets) {
                const boost::filesystem::path path(target);
                if (PluginAuditManager::instance().is_denied_path(path) && (own.empty() || !is_inside_allowed_root(path, own))) {
                    allowed = false;
                    reason  = "denied path";
                    break;
                }
            }
        } else if (msg.value("decide", false)) {
            const int category = msg.value("category", 0);
            // Where the event goes, for the "all public HTTPS" grant. Malformed fields leave it empty
            // (not covered), and EdgeSlicer still resolves and judges the host itself.
            plugin_net::HttpsDestination destination;
            const auto                   dest = msg.find("destination");
            if (dest != msg.end() && dest->is_object()) {
                const auto host  = dest->find("host");
                const auto port  = dest->find("port");
                const auto https = dest->find("https");
                if (host != dest->end() && host->is_string() && host->get_ref<const std::string&>().size() <= 255 &&
                    port != dest->end() && port->is_number_integer() && https != dest->end() && https->is_boolean()) {
                    destination.host  = host->get<std::string>();
                    destination.port  = port->get<int>();
                    destination.https = https->get<bool>();
                }
            }
            const AuditDecision d = PluginAuditManager::instance().decide_hosted_event(event_name, category, targets, job_may_block_on_ui,
                                                                                      destination);
            allowed = d.allowed;
            reason  = d.reason;
            // The OS sandbox of a running helper is fixed at its start. On Windows every helper
            // starts with internet access (sandbox_internet_at_start), so a grant works at once;
            // elsewhere a network grant made now reaches it only on its next start
            // (ensure_started_locked sees the changed spec).
            const bool network = category == static_cast<int>(AuditEventCategory::Http) ||
                                 category == static_cast<int>(AuditEventCategory::Socket);
            if (allowed && network && !slot.sandbox_spec.allow_network && !sandbox_env_disable_requested()) {
                allowed = false;
                reason  = "network access is now allowed for this plugin; it takes effect when the plugin starts again "
                          "(close its window and run it again)";
            }
        } else {
            const bool is_write = msg.value("is_write", false);
            if (targets.empty()) {
                allowed = false;
                reason  = "audit_check missing targets";
            } else {
                for (const std::string& target : targets) {
                    const AuditDecision d = PluginAuditManager::instance().check_hosted_path_access(boost::filesystem::path(target), is_write);
                    if (!d.allowed) {
                        allowed = false;
                        reason  = d.reason;
                        break;
                    }
                }
            }
        }
        if (!allowed)
            BOOST_LOG_TRIVIAL(warning) << "plugin " << plugin_key << ": " << event_name << " denied: " << reason;
        return {{"type", k_type_audit_result}, {"id", id}, {"ok", allowed}, {"reason", reason}};
    }

    // Between jobs nobody read the helpers: a call a plugin's own thread made then (3D Model
    // Search posting its results, a write it needed checked) waited until the next job, where it
    // could be taken for the job's reply. The worker now answers such calls from every running
    // helper while it is idle. Only host_call and audit_check are expected here; anything else
    // breaks the protocol and resets that helper. Worker thread only.
    void service_idle_helpers()
    {
        std::unique_lock<std::mutex> io(io_mutex, std::try_to_lock);
        if (!io.owns_lock())
            return;
        Slot* const saved = cur;
        std::vector<std::string> broken;
        for (auto& [key, slot] : slots) {
            if (!slot->host.valid())
                continue;
            for (int n = 0; n < 16 && slot->host.valid() && slot->host.channel.has_pending_data(); ++n) {
                cur = slot.get();
                nlohmann::json msg;
                std::string    error;
                if (!read_child(msg, k_reply_write_timeout_ms * 25, error)) {
                    BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << key << ": unreadable message between jobs (" << error
                                               << "); it is restarted";
                    broken.push_back(key);
                    break;
                }
                const std::string type = msg.value("type", std::string());
                if (type != k_type_host_call && type != k_type_audit_check) {
                    BOOST_LOG_TRIVIAL(warning) << "plugin helper for " << key << ": unexpected " << type
                                               << " between jobs; it is restarted";
                    broken.push_back(key);
                    break;
                }
                ScopedPluginAuditContext audit(key, msg.value("capability", std::string()));
                try {
                    PluginAuditManager::instance().add_scoped_allowed_root(
                        boost::filesystem::path(PluginManager::instance().get_storage_dir(key)));
                } catch (...) {}
                nlohmann::json reply;
                try {
                    reply = answer_helper_request(*slot, key, std::string(), msg, /*during_load=*/false);
                } catch (const std::exception& ex) {
                    reply = type == k_type_host_call ?
                                nlohmann::json{{"type", k_type_host_result}, {"id", msg.value("id", static_cast<std::uint64_t>(0))},
                                               {"ok", false}, {"error", ex.what()}} :
                                nlohmann::json{{"type", k_type_audit_result}, {"id", msg.value("id", static_cast<std::uint64_t>(0))},
                                               {"ok", false}, {"reason", ex.what()}};
                }
                if (!slot->host.channel.write_json(reply, k_reply_write_timeout_ms * 25, error)) {
                    broken.push_back(key);
                    break;
                }
            }
        }
        for (const std::string& key : broken) {
            const auto it = slots.find(key);
            if (it == slots.end())
                continue;
            cur = it->second.get();
            reset_child_locked();
        }
        cur = saved;
    }

    bool any_live_helper()
    {
        std::unique_lock<std::mutex> io(io_mutex, std::try_to_lock);
        if (!io.owns_lock())
            return true;
        for (const auto& [key, slot] : slots)
            if (slot->host.valid())
                return true;
        return false;
    }

    bool pump_until_result(const std::string& plugin_key,
                           const std::string& capability,
                           std::uint64_t      expected_id,
                           int                timeout_ms,
                           nlohmann::json&    result,
                           std::string&       error,
                           const char*        ok_type           = k_type_result,
                           bool               during_load       = false,
                           bool*              child_error_reply = nullptr)
    {
        if (child_error_reply != nullptr)
            *child_error_reply = false;
        auto deadline = timeout_ms < 0 ? (std::chrono::steady_clock::time_point::max)() :
                                         std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                if (is_cancelled_locked(expected_id)) {
                    error = "cancelled";
                    return false;
                }
            }
            int wait_ms = -1;
            if (timeout_ms >= 0) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
                if (left.count() <= 0) {
                    error = "plugin host timed out";
                    return false;
                }
                wait_ms = static_cast<int>(std::min<std::int64_t>(left.count(), k_pump_poll_ms));
            } else {
                wait_ms = k_pump_poll_ms;
            }
            nlohmann::json msg;
            if (!read_child(msg, wait_ms, error)) {
                if (error.rfind("plugin host protocol violation", 0) == 0)
                    return false;
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    if (is_cancelled_locked(expected_id)) {
                        error = "cancelled";
                        return false;
                    }
                }
                const bool wait_expired = error == "truncated IPC message" || error == "IPC write timed out" ||
                                          error.find("timed out") != std::string::npos;
                if (wait_expired && timeout_ms >= 0 && std::chrono::steady_clock::now() < deadline) {
                    error.clear();
                    continue;
                }
                if (timeout_ms >= 0) {
                    const bool deadline_hit = std::chrono::steady_clock::now() >= deadline;
                    if (deadline_hit || wait_expired)
                        error = "plugin host timed out";
                }
                return false;
            }
            const std::string type = msg["type"].get<std::string>();
            if (type == k_type_host_call || type == k_type_audit_check) {
                // A host call or a permission question can wait on the person (a message box, a
                // modal window, a permission prompt): that time is not the plugin's, so the
                // deadline moves by it. A localhost relay request is the plugin's own time and
                // does not move it.
                const std::string method      = msg.value("method", std::string());
                const bool        plugin_time = type == k_type_host_call &&
                                         (method == k_method_localhost_http || method == k_method_localhost_stage);
                int remaining_ms = -1;
                if (timeout_ms >= 0)
                    remaining_ms = int(std::max<std::int64_t>(
                        0, std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count()));
                const auto cancelled = [this, expected_id]() {
                    if (stopping.load(std::memory_order_acquire))
                        return true;
                    std::lock_guard<std::mutex> lock(state_mutex);
                    return is_cancelled_locked(expected_id);
                };
                const auto           call_started = std::chrono::steady_clock::now();
                const nlohmann::json reply = answer_helper_request(*cur, plugin_key, capability, msg, during_load, cancelled, remaining_ms);
                if (timeout_ms >= 0 && !plugin_time)
                    deadline += std::chrono::steady_clock::now() - call_started;
                if (!cur->host.channel.write_json(reply, k_reply_write_timeout_ms, error))
                    return false;
                continue;
            }
            if (type == ok_type || type == k_type_error) {
                const auto got = msg.value("id", static_cast<std::uint64_t>(0));
                if (expected_id != 0 && got != expected_id) {
                    error = "plugin host request id mismatch";
                    return false;
                }
                if (type == ok_type) {
                    result = std::move(msg);
                    return true;
                }
                // A well-formed error reply to this very request: the channel is still in step.
                if (child_error_reply != nullptr && got == expected_id)
                    *child_error_reply = true;
                error = msg.value("message", std::string("plugin host error"));
                return false;
            }
            error = "unexpected plugin host message: " + type;
            return false;
        }
    }

    void run_unload(Job& job)
    {
        std::unique_lock<std::mutex> io(io_mutex);
        // Only the plugin's own helper: an unload never starts (or evicts) one.
        const auto existing = slots.find(job.plugin_key);
        if (existing == slots.end())
            return;
        select_slot_locked(job.plugin_key, /*background=*/false, /*evict=*/false);
        cur->loaded.erase(job.plugin_key);
        struct DropSlot
        {
            Impl&       impl;
            std::string key;
            ~DropSlot()
            {
                // The helper held this plugin only: free it.
                const auto it = impl.slots.find(key);
                if (it == impl.slots.end())
                    return;
                impl.cur = it->second.get();
                impl.reset_child_locked();
                impl.slots.erase(it);
                impl.cur = &impl.idle_slot;
            }
        } drop{*this, job.plugin_key};
        if (!cur->host.valid())
            return;
        std::string    error;
        nlohmann::json msg = {
            {"type", k_type_unload},
            {"id", next_id.fetch_add(1, std::memory_order_relaxed)},
            {"plugin_key", job.plugin_key},
        };
        const std::uint64_t id = msg["id"].get<std::uint64_t>();
        if (!cur->host.channel.write_json(msg, 5000, error)) {
            reset_child_locked();
            return;
        }
        nlohmann::json reply;
        if (!read_child(reply, 5000, error)) {
            reset_child_locked();
            return;
        }
        const auto got = reply.value("id", static_cast<std::uint64_t>(0));
        if (got != id)
            reset_child_locked();
    }

    // Sends plugin_key's queued lifecycle events as one batch, in the order they were fired.
    // Never prompts. Anything but the matching lifecycle_event_ok (or a well-formed error reply
    // to this batch) resets the helper, so the channel never goes out of step. The batch is then
    // lost: events are fire-and-forget, and nothing in EdgeSlicer waits for them.
    void run_events(Job& job)
    {
        std::deque<LifecycleEventSnapshot> batch;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            const auto                  it = event_queues.find(job.plugin_key);
            if (it == event_queues.end())
                return;
            batch.swap(it->second.events);
            it->second.drain_queued    = false;
            it->second.overflow_logged = false;
        }
        if (batch.empty() || stopping.load(std::memory_order_acquire))
            return;

        // Only a plugin that is still loaded, through its enabled listeners.
        const std::vector<std::string> listeners = PluginHostClient::lifecycle_listeners(job.plugin_key);
        if (listeners.empty())
            return;

        ScopedPluginAuditContext audit(job.plugin_key, std::string());
        nlohmann::json           events   = nlohmann::json::array();
        std::size_t              filtered = 0;
        for (const LifecycleEventSnapshot& event : batch) {
            if (PluginHostClient::lifecycle_event_visible_to(job.plugin_key, event))
                events.push_back(lifecycle_event_to_json(event));
            else
                ++filtered;
        }
        if (filtered > 0)
            BOOST_LOG_TRIVIAL(info) << "plugin " << job.plugin_key << ": " << filtered
                                    << " lifecycle event(s) not sent: they name a path its permissions do not cover";
        if (events.empty())
            return;

        // The plugin's own storage folder (host.plugin.storage()), as for a script run.
        try {
            PluginAuditManager::instance().add_scoped_allowed_root(
                boost::filesystem::path(PluginManager::instance().get_storage_dir(job.plugin_key)));
        } catch (...) {}

        std::unique_lock<std::mutex> io(io_mutex);
        if (!select_slot_locked(job.plugin_key, /*background=*/true)) {
            BOOST_LOG_TRIVIAL(info) << "plugin " << job.plugin_key << ": " << events.size()
                                    << " lifecycle event(s) not delivered: another plugin's window is open in the plugin helper";
            return;
        }
        const SandboxSpec            spec       = timed_sandbox_spec(job.plugin_key, std::string());
        const int                    timeout_ms = g_event_timeout_ms.load(std::memory_order_acquire);
        std::string                  error;
        for (int attempt = 0; attempt < 2; ++attempt) {
            error.clear();
            if (!ensure_started_locked(io, spec, error, /*allow_prompt=*/false))
                break;
            // A failed import or write means the helper never saw this batch: one more try on a
            // fresh helper (load_plugin_locked and the reset below both drop the old one).
            if (!load_plugin_locked(job.plugin_key, error))
                continue;
            nlohmann::json msg = {
                {"type", k_type_event},
                {"id", next_id.fetch_add(1, std::memory_order_relaxed)},
                {"capabilities", listeners},
                {"events", events},
            };
            attach_plugin_identity(msg, job.plugin_key);
            const std::uint64_t id = msg["id"].get<std::uint64_t>();
            if (!cur->host.channel.write_json(msg, timeout_ms, error)) {
                reset_child_locked();
                continue;
            }
            // From here at most once: the helper may already have run some handlers.
            nlohmann::json reply;
            bool           child_error = false;
            if (pump_until_result(job.plugin_key, std::string(), id, timeout_ms, reply, error, k_type_event_ok, false, &child_error)) {
                const auto failed = reply.value("failed", static_cast<std::uint64_t>(0));
                if (failed > 0)
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": " << failed << " on_lifecycle_event call(s) raised"
                                               << (reply.contains("first_error") ? ": " + reply.value("first_error", std::string()) :
                                                                                   std::string());
                return;
            }
            if (!child_error) {
                enrich_host_error(cur->host, error);
                reset_child_locked();
            }
            break;
        }
        BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": " << events.size()
                                   << " lifecycle event(s) not delivered: " << error;
    }

    // Sends plugin_key's queued window events to the helper that opened those windows, in order.
    // Never starts a helper for them: a window whose helper is gone (reset, evicted, crashed) has
    // no Python object left, so its events are dropped and the window is closed. Page tab messages
    // (k_ui_kind_page) are the exception: any helper of the plugin takes them, started if needed. A bad reply or a
    // hung callback (k_event_timeout_ms, the time a callback spends waiting on the person in a
    // host call not counted) resets that plugin's helper.
    void run_ui_events(Job& job)
    {
        std::deque<PluginHostClient::UiEvent> batch;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            const auto                  it = ui_queues.find(job.plugin_key);
            if (it == ui_queues.end())
                return;
            batch.swap(it->second.events);
            it->second.drain_queued = false;
        }
        if (batch.empty() || stopping.load(std::memory_order_acquire))
            return;

        ScopedPluginAuditContext     audit(job.plugin_key, std::string());
        std::unique_lock<std::mutex> io(io_mutex);
        const auto                   existing   = slots.find(job.plugin_key);
        const std::uint64_t          generation = existing == slots.end() || !existing->second->host.valid() ? 0 : existing->second->generation;
        nlohmann::json               events     = nlohmann::json::array();
        nlohmann::json               page_events = nlohmann::json::array();
        std::set<std::uint64_t>      stale;
        std::size_t                  stale_clicks = 0;
        for (const PluginHostClient::UiEvent& e : batch) {
            // Page tab messages belong to no helper generation (plugin_pages::send_message).
            if (e.kind == k_ui_kind_page) {
                page_events.push_back({{"window", 0}, {"kind", e.kind}, {"data", e.data}});
                continue;
            }
            if (e.kind == k_ui_kind_click)
                PluginHostUi::clear_pending_click(e.window); // delivered now or never
            if (generation != 0 && e.generation == generation)
                events.push_back({{"window", e.window}, {"kind", e.kind}, {"data", e.data}});
            else {
                stale.insert(e.generation);
                if (e.kind == k_ui_kind_click)
                    ++stale_clicks;
            }
        }
        for (const std::uint64_t g : stale)
            PluginHostUi::close_hosted_windows(job.plugin_key, g);
        if (!stale.empty())
            BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": " << (batch.size() - events.size() - page_events.size())
                                       << " window event(s) dropped (" << stale_clicks
                                       << " notification click(s)): the plugin helper that opened them has stopped";
        // Only for a page that is still shown (the plugin loaded, the page enabled).
        if (!page_events.empty() && !plugin_pages::plugin_has_live_page(job.plugin_key)) {
            BOOST_LOG_TRIVIAL(info) << "plugin " << job.plugin_key << ": " << page_events.size()
                                    << " page message(s) dropped: the plugin or its page is no longer loaded";
            page_events = nlohmann::json::array();
        }
        if (events.empty() && page_events.empty())
            return;
        // A window event goes to a running helper without a new spec. One that runs without the
        // sandbox must still have the user's choice for the plugin's current files.
        if (existing != slots.end() && existing->second->host.valid() && existing->second->sandbox_spec.unconfined &&
            !unconfined_effective(job.plugin_key)) {
            BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << job.plugin_key
                                    << " helper without the sandbox stopped (the choice no longer matches its files)";
            cur = existing->second.get();
            reset_child_locked();
            events = nlohmann::json::array();
            if (page_events.empty())
                return;
        }
        select_slot_locked(job.plugin_key);
        try {
            PluginAuditManager::instance().add_scoped_allowed_root(
                boost::filesystem::path(PluginManager::instance().get_storage_dir(job.plugin_key)));
        } catch (...) {}

        const int   timeout_ms = g_event_timeout_ms.load(std::memory_order_acquire);
        std::string error;
        // Window events go to the helper that opened the windows, once. Page messages may start a
        // helper, and get one more try on a fresh helper when the one found was already dead (as a
        // lifecycle batch does).
        for (int attempt = 0; attempt < (page_events.empty() ? 1 : 2); ++attempt) {
            error.clear();
            nlohmann::json batch_events = attempt == 0 ? events : nlohmann::json::array();
            if (!page_events.empty()) {
                // A page tab outlives its plugin's helper: start one (and import the plugin) when
                // there is none. The person is using the plugin (its tab was opened), so its first
                // use may ask the local network / this computer questions, as a script run does.
                const SandboxSpec spec = timed_sandbox_spec(job.plugin_key, std::string());
                if (!ensure_started_locked(io, spec, error) || !load_plugin_locked(job.plugin_key, error)) {
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": " << page_events.size()
                                               << " page message(s) not delivered: " << error;
                    return;
                }
                // Window events were for the helper that was live before; a new one has no windows.
                if (cur->generation != generation)
                    batch_events = nlohmann::json::array();
                for (const nlohmann::json& pe : page_events)
                    batch_events.push_back(pe);
            }
            if (batch_events.empty())
                return;
            nlohmann::json msg = {
                {"type", k_type_ui_event},
                {"id", next_id.fetch_add(1, std::memory_order_relaxed)},
                {"plugin_key", job.plugin_key},
                {"events", std::move(batch_events)},
            };
            const std::uint64_t id = msg["id"].get<std::uint64_t>();
            if (!cur->host.channel.write_json(msg, timeout_ms, error)) {
                // The helper never saw this batch.
                reset_child_locked();
                continue;
            }
            // From here at most once: the helper may already have run some callbacks.
            nlohmann::json reply;
            bool           child_error = false;
            if (pump_until_result(job.plugin_key, std::string(), id, timeout_ms, reply, error, k_type_ui_event_ok, false, &child_error)) {
                const auto failed = reply.value("failed", static_cast<std::uint64_t>(0));
                if (failed > 0)
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": " << failed << " window callback(s) raised"
                                               << (reply.contains("first_error") ? ": " + reply.value("first_error", std::string()) :
                                                                                   std::string());
                return;
            }
            if (!child_error) {
                enrich_host_error(cur->host, error);
                reset_child_locked();
            }
            break;
        }
        BOOST_LOG_TRIVIAL(warning) << "plugin " << job.plugin_key << ": window events not delivered: " << error;
    }

    void run_job(Job& job)
    {
        if (job.kind == Job::Kind::Unload) {
            run_unload(job);
            return;
        }
        if (job.kind == Job::Kind::Events) {
            run_events(job);
            return;
        }
        if (job.kind == Job::Kind::UiEvents) {
            run_ui_events(job);
            return;
        }
        std::string error;
        bool        cancelled_before_io = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            running_plugin_key  = job.plugin_key;
            running_request_id  = job.request_id;
            cancelled_before_io = is_cancelled_locked(job.request_id);
        }
        if (cancelled_before_io) {
            fail_job(job, "cancelled", true);
            return;
        }
        // The helper's host calls and audit checks (during the import too) are answered for this
        // plugin only: set its audit context before anything is sent.
        ScopedPluginAuditContext     audit(job.plugin_key, job.capability_name);
        // The plugin's own storage folder (host.plugin.storage()) is writable in every context:
        // its import (on_load), a run, a slicing step, as for lifecycle and window events. The
        // data_dir global root covered it only while data_dir was the one the hook started with.
        try {
            PluginAuditManager::instance().add_scoped_allowed_root(
                boost::filesystem::path(PluginManager::instance().get_storage_dir(job.plugin_key)));
        } catch (...) {}
        std::unique_lock<std::mutex> io(io_mutex);
        select_slot_locked(job.plugin_key);
        const SandboxSpec            spec = timed_sandbox_spec(job.plugin_key, job.write_root);
        if (job.kind == Job::Kind::Load) {
            std::vector<HostedCapabilityInfo> capabilities;
            if (!ensure_started_locked(io, spec, error) || !load_plugin_locked(job.plugin_key, error, &capabilities)) {
                io.unlock();
                fail_job(job, error, false);
                return;
            }
            io.unlock();
            {
                std::lock_guard<std::mutex> lock(state_mutex);
                active.erase(job.plugin_key);
                if (running_request_id == job.request_id) {
                    running_plugin_key.clear();
                    running_request_id = 0;
                }
            }
            job.finished = true;
            if (job.load_promise)
                job.load_promise->set_value({std::move(capabilities), std::string()});
            return;
        }
        if (!ensure_started_locked(io, spec, error) || !load_plugin_locked(job.plugin_key, error)) {
            io.unlock();
            fail_job(job, error, false);
            return;
        }
        bool cancelled_after_load = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            cancelled_after_load = is_cancelled_locked(job.request_id);
        }
        if (cancelled_after_load) {
            io.unlock();
            fail_job(job, "cancelled", true);
            return;
        }

        if (job.kind == Job::Kind::Script)
            plugin_files::begin_run(job.plugin_key);

        // Post-process G-code goes by file: a copy in the plugin's storage folder (plugin_data,
        // already the helper's read-write grant), never inside the IPC message. Grant that
        // folder to the parent audit (the RPC check runs here) and pin writes there so a write
        // outside plugin_data names ctx.gcode_path.
        struct WritePin
        {
            bool armed = false;
            ~WritePin()
            {
                if (armed)
                    PluginAuditManager::instance().clear_write_pin();
            }
        } write_pin;
        // The staged copy is removed on every way out of this job (result, timeout, cancel,
        // helper reset).
        struct StagedGcode
        {
            boost::filesystem::path path;
            ~StagedGcode()
            {
                if (path.empty())
                    return;
                boost::system::error_code ec;
                boost::filesystem::remove(path, ec);
            }
        } staged;
        if (job.kind == Job::Kind::PostProcess) {
            boost::filesystem::path storage;
            try {
                storage = boost::filesystem::path(PluginManager::instance().get_storage_dir(job.plugin_key));
                PluginAuditManager::instance().add_scoped_allowed_root(storage);
                PluginAuditManager::instance().pin_writes_to(storage,
                                                             "write outside plugin_data; hosted post-process G-code is ctx.gcode_path");
                write_pin.armed = true;
            } catch (...) {}
            const std::string staging_name = job.msg.value(k_field_gcode_file, std::string());
            if (!job.gcode_path.empty()) {
                std::string stage_error;
                if (storage.empty() || !is_gcode_staging_name(staging_name)) {
                    stage_error = "no plugin storage folder to stage the G-code in";
                } else {
                    boost::system::error_code ec;
                    boost::filesystem::create_directories(storage, ec);
                    // A copy left by an earlier run (a helper that still held it open) goes now.
                    for (boost::filesystem::directory_iterator it(storage, ec), end; !ec && it != end; it.increment(ec)) {
                        const std::string name = it->path().filename().string();
                        if (is_gcode_staging_name(name) || name == "post_process.gcode") {
                            boost::system::error_code rm_ec;
                            boost::filesystem::remove(it->path(), rm_ec);
                        }
                    }
                    ec.clear();
                    staged.path = storage / staging_name;
                    if (!stream_copy_regular_file(job.gcode_path, staged.path.string(), stage_error))
                        stage_error = "failed to stage G-code for the plugin host: " + stage_error;
                }
                if (!stage_error.empty()) {
                    io.unlock();
                    fail_job(job, stage_error, false);
                    return;
                }
            }
        }

        if (!cur->host.channel.write_json(job.msg, job.timeout_ms, error)) {
            reset_child_locked();
            io.unlock();
            fail_job(job, error, false);
            return;
        }

        nlohmann::json reply;
        const bool     ok        = pump_until_result(job.plugin_key, job.capability_name, job.request_id, job.timeout_ms, reply, error);
        bool           cancelled = false;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            cancelled = is_cancelled_locked(job.request_id);
        }
        if (!ok) {
            if (stopped_by_sandbox_choice(*cur))
                error = sandbox_choice_changed_error();
            else if (host_exceeded_job_memory_limit(cur->host))
                error = "plugin host exceeded the " +
                        std::to_string(host_job_memory_limit_bytes(cur->sandbox_spec.unconfined) / (1024ull * 1024ull * 1024ull)) +
                        " GiB job memory limit";
            else
                enrich_host_error(cur->host, error);
            reset_child_locked();
            if (cancelled &&
                (error == "closed pipe" || error.find("timed out") != std::string::npos || error.find("cancelled") != std::string::npos))
                error = "cancelled";
            io.unlock();
            fail_job(job, error, cancelled);
            return;
        }

        {
            std::lock_guard<std::mutex> lock(state_mutex);
            active.erase(job.plugin_key);
            if (running_request_id == job.request_id) {
                running_plugin_key.clear();
                running_request_id = 0;
            }
            if (is_cancelled_locked(job.request_id))
                consume_cancel_locked(job.request_id);
        }
        if (job.kind == Job::Kind::Script) {
            ScriptCompletion completion;
            completion.result.status  = static_cast<PluginResult>(reply.value("status", 0));
            job.finished              = true;
            completion.result.message = reply.value("message", std::string());
            completion.result.data    = reply.value("data", std::string());
            completion.cancelled      = reply.value("cancelled", false) || cancelled;
            io.unlock();
            deliver_completion(job.on_done, completion);
        } else {
            ExecutionResult result;
            result.status  = static_cast<PluginResult>(reply.value("status", 0));
            result.message = reply.value("message", std::string());
            result.data    = reply.value("data", std::string());
            // The helper answers gcode_file = true once the plugin ran on the staged copy. The
            // path is EdgeSlicer's own (never read from the reply); a copy that is gone or was
            // swapped for a link fails the run instead of truncating or leaking another file.
            if (!job.gcode_path.empty() && !staged.path.empty() && reply.value(k_field_gcode_file, false)) {
                std::string copy_error;
                if (!stream_copy_regular_file(staged.path.string(), job.gcode_path, copy_error)) {
                    io.unlock();
                    fail_job(job, "failed to write post-process G-code: " + copy_error, false);
                    return;
                }
#ifdef _WIN32
                // Parent write of hosted G-code that left plugin_data. A copy/move of a
                // helper-created file would keep a Low mandatory label; strip it (copy-replace
                // when WRITE_OWNER is missing).
                win_clear_low_integrity_label(job.gcode_path);
#endif
            }
            if (job.kind == Job::Kind::LayerGeometry && job.geometry_out && reply.contains("geometry"))
                *job.geometry_out = std::move(reply["geometry"]);
            io.unlock();
            job.finished = true;
            if (job.post_promise)
                job.post_promise->set_value({result, std::string()});
        }
    }

    void worker_loop()
    {
        for (;;) {
            std::shared_ptr<Job> job;
            bool                 interactive = false;
            {
                std::unique_lock<std::mutex> lock(state_mutex);
                long long                    wait_ms  = 0;
                auto                         pickable = [&] {
                    return stopping.load(std::memory_order_acquire) || pick_job_locked(wait_ms) != queue.end();
                };
                bool ready = pickable();
                if (!ready) {
                    const long long wait = wait_ms > 0 ? std::min<long long>(wait_ms, k_idle_service_ms) : k_idle_service_ms;
                    ready                = cv.wait_for(lock, std::chrono::milliseconds(std::max<long long>(wait, 1)), pickable);
                }
                if (stopping.load(std::memory_order_acquire) && queue.empty())
                    break;
                const auto it = ready ? pick_job_locked(wait_ms) : queue.end();
                if (it == queue.end()) {
                    lock.unlock();
                    if (any_live_helper()) {
                        try {
                            service_idle_helpers();
                            rewarm_interactive_helper();
                        } catch (const std::exception& ex) {
                            BOOST_LOG_TRIVIAL(error) << "plugin helper call between jobs failed: " << ex.what();
                        } catch (...) {}
                    }
                    continue;
                }
                job = std::move(*it);
                queue.erase(it);
                interactive = job && job_is_interactive(*job);
                if (interactive)
                    mark_interactive_locked(job->plugin_key);
                else if (job && job->kind == Job::Kind::Events && !interactive_plugin_key.empty() &&
                         job->plugin_key != interactive_plugin_key)
                    rewarm_pending = true;
                // An event batch is never a cancel target (cancel() binds to a script or
                // post-process request id).
                if (job && job->kind != Job::Kind::Unload && job->kind != Job::Kind::Events && job->kind != Job::Kind::UiEvents) {
                    running_plugin_key = job->plugin_key;
                    running_request_id = job->request_id;
                }
                if (stopping.load(std::memory_order_acquire)) {
                    lock.unlock();
                    fail_job(*job, "plugin host is shutting down", false);
                    if (job->kind == Job::Kind::Events)
                        event_job_done();
                    continue;
                }
            }
            const auto start = std::chrono::steady_clock::now();
            run_job_contained(*job);
            if (interactive) {
                const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
                const long long waited = std::chrono::duration_cast<std::chrono::milliseconds>(start - job->queued_at).count();
                if (ms + waited >= k_slow_helper_step_ms)
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << job->plugin_key << ": " << job_kind_name(*job) << " waited " << waited
                                               << " ms in the queue, ran " << ms << " ms";
                std::lock_guard<std::mutex> lock(state_mutex);
                if (interactive_plugin_key == job->plugin_key)
                    interactive_at = std::chrono::steady_clock::now();
            }
            if (job->kind == Job::Kind::Events)
                event_job_done();
        }
    }

    static const char* job_kind_name(const Job& job)
    {
        switch (job.kind) {
        case Job::Kind::Script: return "script";
        case Job::Kind::Load: return "load";
        case Job::Kind::UiEvents: return "page/window event";
        case Job::Kind::Events: return "lifecycle event";
        case Job::Kind::PostProcess: return "post-process";
        case Job::Kind::LayerGeometry: return "layer geometry";
        case Job::Kind::Unload: return "unload";
        }
        return "job";
    }

    // H2: nothing that comes back from the helper may end the app. Any exception from a job
    // (a malformed reply that slipped past the schema check, a host RPC that threw, an
    // allocation failure) kills and resets the helper and fails this run with the reason.
    void run_job_contained(Job& job)
    {
        std::string failure;
        try {
            {
                std::function<void()> hook;
                {
                    std::lock_guard<std::mutex> lock(g_job_hook_mutex);
                    hook = g_job_hook_for_testing;
                }
                if (hook)
                    hook();
            }
            job_may_block_on_ui = job.kind != Job::Kind::PostProcess && job.kind != Job::Kind::LayerGeometry;
            run_job(job);
            job_may_block_on_ui = true;
            return;
        } catch (const std::exception& ex) {
            failure = ex.what();
        } catch (...) {
            failure = "unknown error";
        }
        BOOST_LOG_TRIVIAL(error) << "plugin host job for " << job.plugin_key << " failed: " << failure;
        try {
            std::unique_lock<std::mutex> io(io_mutex, std::try_to_lock);
            if (!io.owns_lock())
                kill_live();
            else
                reset_child_locked();
        } catch (...) {}
        try {
            fail_job(job, "plugin host error: " + failure, false);
        } catch (...) {}
        if (job.kind == Job::Kind::UiEvents) {
            std::lock_guard<std::mutex> lock(state_mutex);
            const auto                  it = ui_queues.find(job.plugin_key);
            if (it != ui_queues.end())
                it->second.drain_queued = false;
        }
        if (job.kind == Job::Kind::Events) {
            // The next post queues a fresh drain for whatever is still waiting.
            std::lock_guard<std::mutex> lock(state_mutex);
            const auto                  it = event_queues.find(job.plugin_key);
            if (it != event_queues.end())
                it->second.drain_queued = false;
        }
    }
};

PluginHostClient& PluginHostClient::instance()
{
    static PluginHostClient inst;
    return inst;
}

PluginHostClient::Impl& PluginHostClient::impl()
{
    if (!m_impl)
        m_impl = std::make_shared<Impl>();
    return *m_impl;
}

PluginHostClient::~PluginHostClient()
{
    try {
        shutdown();
    } catch (...) {}
}

void PluginHostClient::set_force_in_process_for_testing(bool force) { g_force_in_process.store(force, std::memory_order_release); }

void PluginHostClient::set_execute_timeout_for_testing(int timeout_ms)
{
    g_execute_timeout_ms.store(timeout_ms > 0 ? timeout_ms : k_default_timeout_ms, std::memory_order_release);
}

void PluginHostClient::set_allow_env_overrides_for_testing(bool allow) { set_allow_helper_env_overrides_for_testing(allow); }

void PluginHostClient::reset_spawn_count_for_testing() { g_spawn_count.store(0, std::memory_order_release); }

void PluginHostClient::set_windowed_plugin_for_testing(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_windowed_for_testing_mutex);
    g_windowed_for_testing = plugin_key;
}

void PluginHostClient::set_job_hook_for_testing(std::function<void()> hook)
{
    std::lock_guard<std::mutex> lock(g_job_hook_mutex);
    g_job_hook_for_testing = std::move(hook);
}

std::uint64_t PluginHostClient::spawn_count() { return g_spawn_count.load(std::memory_order_acquire); }

std::uint64_t PluginHostClient::regrant_count() { return g_regrant_count.load(std::memory_order_acquire); }

void PluginHostClient::set_event_defer_ms_for_testing(int ms) { g_event_defer_ms.store(ms < 0 ? 0 : ms, std::memory_order_release); }

bool PluginHostClient::should_use_host()
{
    // The helper itself runs the plugin code it was sent.
    if (in_child_process())
        return false;
    // Tests only: set_force_in_process_for_testing, or EDGE_PLUGIN_HOST_IN_PROCESS once a test
    // enabled helper env overrides. Release code never sets either.
    if (g_force_in_process.load(std::memory_order_acquire))
        return false;
    if (helper_env_overrides_allowed()) {
        if (const char* env = boost::nowide::getenv("EDGE_PLUGIN_HOST_IN_PROCESS")) {
            if (env[0] != '\0' && env[0] != '0') {
                log_host_fallback_once("EDGE_PLUGIN_HOST_IN_PROCESS is set (test override)");
                return false;
            }
        }
    }
    // H4: always the helper. A missing, unsigned or unstartable helper fails the run (fail
    // closed, see host_unavailable_reason()); plugin code never falls back to running inside
    // EdgeSlicer.
    return true;
}

std::string PluginHostClient::host_unavailable_reason()
{
    if (in_child_process())
        return {};
    std::string reason;
    if (!helper_runnable(reason))
        return reason;
    return {};
}

bool PluginHostClient::host_fallback_active() { return !host_unavailable_reason().empty(); }

bool PluginHostClient::start_script(const std::string&                           plugin_key,
                                    const std::string&                           capability_name,
                                    std::function<void(const ScriptCompletion&)> on_done)
{
    Impl& i              = impl();
    auto  job            = std::make_shared<Job>();
    job->kind            = Job::Kind::Script;
    job->plugin_key      = plugin_key;
    job->capability_name = capability_name;
    job->timeout_ms      = execute_timeout_ms(false, {});
    job->on_done         = std::move(on_done);
    job->request_id      = i.next_id.fetch_add(1, std::memory_order_relaxed);
    job->msg             = {
        {"type", k_type_execute},        {"id", job->request_id}, {"kind", k_kind_script}, {"capability_name", capability_name},
        {"timeout_ms", job->timeout_ms},
    };
    attach_plugin_identity(job->msg, plugin_key);
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire))
            return false;
        i.active.insert(plugin_key);
        i.queue.push_back(job);
        i.ensure_worker_locked();
        i.cv.notify_one();
    }
    return true;
}

ExecutionResult PluginHostClient::execute_post_process(const std::string&            plugin_key,
                                                       const std::string&            capability_name,
                                                       const SlicingPipelineContext& ctx,
                                                       std::string&                  error)
{
    Impl& i              = impl();
    auto  job            = std::make_shared<Job>();
    job->kind            = Job::Kind::PostProcess;
    job->plugin_key      = plugin_key;
    job->capability_name = capability_name;
    job->timeout_ms      = execute_timeout_ms(true, ctx.gcode_path);
    job->gcode_path      = ctx.gcode_path;
    job->post_promise    = std::make_shared<std::promise<std::pair<ExecutionResult, std::string>>>();
    job->request_id      = i.next_id.fetch_add(1, std::memory_order_relaxed);
    job->msg             = {
        {"type", k_type_execute},           {"id", job->request_id},
        {"kind", k_kind_post_process},      {"capability_name", capability_name},
        {"timeout_ms", job->timeout_ms},    {"host", ctx.host},
        {"output_name", ctx.output_name},   {"config", config_snapshot(ctx.full_config)},
        {"orca_version", ctx.orca_version},
    };
    if (!ctx.gcode_path.empty()) {
        // The G-code goes by file (k_field_gcode_file): run_job copies it into the plugin's
        // storage folder once the helper is up. Any size; no IPC payload limit applies.
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(ctx.gcode_path, ec) || ec) {
            error = "failed to read G-code for plugin host: the file is missing";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        job->msg[k_field_gcode_file] = make_gcode_staging_name(job->request_id);
    }
    attach_plugin_identity(job->msg, plugin_key);
    auto future = job->post_promise->get_future();
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire)) {
            error = "plugin host is shutting down";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        i.active.insert(plugin_key);
        i.queue.push_back(job);
        i.ensure_worker_locked();
        i.cv.notify_one();
    }
    try {
        auto [result, err] = future.get();
        error              = err;
        return result;
    } catch (const std::exception& ex) {
        error = ex.what();
        return ExecutionResult::failure(PluginResult::FatalError, error);
    }
}

ExecutionResult PluginHostClient::execute_layer_geometry(const std::string&           plugin_key,
                                                         const std::string&           capability_name,
                                                         nlohmann::json               geometry,
                                                         const DynamicPrintConfig*    config,
                                                         const std::function<bool()>& canceled,
                                                         nlohmann::json&              geometry_out,
                                                         std::string&                 error)
{
    Impl& i              = impl();
    auto  job            = std::make_shared<Job>();
    job->kind            = Job::Kind::LayerGeometry;
    job->plugin_key      = plugin_key;
    job->capability_name = capability_name;
    job->timeout_ms      = execute_timeout_ms(false, {});
    job->post_promise    = std::make_shared<std::promise<std::pair<ExecutionResult, std::string>>>();
    job->geometry_out    = std::make_shared<nlohmann::json>();
    job->request_id      = i.next_id.fetch_add(1, std::memory_order_relaxed);
    job->msg             = {
        {"type", k_type_execute},          {"id", job->request_id},           {"kind", k_kind_layer_geometry},
        {"capability_name", capability_name}, {"timeout_ms", job->timeout_ms}, {"config", config_snapshot(config)},
        {"orca_version", k_orca_api_version}, {"geometry", std::move(geometry)},
    };
    attach_plugin_identity(job->msg, plugin_key);
    auto future = job->post_promise->get_future();
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire)) {
            error = "plugin host is shutting down";
            return ExecutionResult::failure(PluginResult::FatalError, error);
        }
        i.active.insert(plugin_key);
        i.queue.push_back(job);
        i.ensure_worker_locked();
        i.cv.notify_one();
    }
    // Stop slicing stops the plugin: the helper is killed (cancel), the job answers "cancelled".
    bool cancel_sent = false;
    while (future.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (!cancel_sent && canceled && canceled()) {
            cancel(plugin_key);
            cancel_sent = true;
        }
    }
    try {
        auto [result, err] = future.get();
        error              = err;
        geometry_out       = std::move(*job->geometry_out);
        return result;
    } catch (const std::exception& ex) {
        error = ex.what();
        return ExecutionResult::failure(PluginResult::FatalError, error);
    }
}

bool PluginHostClient::load_in_helper(const std::string& plugin_key, std::vector<HostedCapabilityInfo>& capabilities, std::string& error)
{
    capabilities.clear();
    error.clear();
    if (plugin_key.empty()) {
        error = "plugin_key missing";
        return false;
    }
    Impl& i         = impl();
    auto  job       = std::make_shared<Job>();
    job->kind       = Job::Kind::Load;
    job->plugin_key = plugin_key;
    job->timeout_ms = execute_timeout_ms(false, {});
    job->request_id = i.next_id.fetch_add(1, std::memory_order_relaxed);
    job->load_promise = std::make_shared<std::promise<HostedLoadOutcome>>();
    auto future       = job->load_promise->get_future();
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire)) {
            error = "plugin host is shutting down";
            return false;
        }
        i.queue.push_back(job);
        i.ensure_worker_locked();
        i.cv.notify_one();
    }
    try {
        HostedLoadOutcome outcome = future.get();
        if (!outcome.second.empty()) {
            error = std::move(outcome.second);
            return false;
        }
        capabilities = std::move(outcome.first);
        if (capabilities.empty()) {
            error = "the plugin registered no capabilities";
            return false;
        }
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

void PluginHostClient::post_ui_event(const std::string& plugin_key, UiEvent event)
{
    try {
        if (plugin_key.empty())
            return;
        Impl&                       i = impl();
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire))
            return;
        Impl::PendingUi& pending = i.ui_queues[plugin_key];
        // A page that floods messages loses the oldest ones; a close or submit is never dropped
        // for a message.
        while (pending.events.size() >= k_max_ui_event_queue) {
            auto victim = std::find_if(pending.events.begin(), pending.events.end(),
                                       [](const UiEvent& e) { return e.kind == k_ui_kind_message || e.kind == k_ui_kind_page; });
            if (victim == pending.events.end())
                victim = pending.events.begin();
            pending.events.erase(victim);
        }
        pending.events.push_back(std::move(event));
        if (pending.drain_queued)
            return;
        auto job        = std::make_shared<Job>();
        job->kind       = Job::Kind::UiEvents;
        job->plugin_key = plugin_key;
        job->request_id = 0; // never a cancel target
        pending.drain_queued = true;
        i.queue.push_back(std::move(job));
        i.ensure_worker_locked();
        i.cv.notify_one();
    } catch (...) {
        // A window event must never reach the UI thread as an exception.
    }
}

void PluginHostClient::post_lifecycle_event(const std::string& plugin_key, const LifecycleEventSnapshot& snapshot)
{
    try {
        if (plugin_key.empty())
            return;
        Impl&                       i = impl();
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (i.stopping.load(std::memory_order_acquire))
            return;
        Impl::PendingEvents& pending = i.event_queues[plugin_key];
        // Drop policy: the oldest waiting event goes, so a listener sees the latest state. One
        // log line per overflow; the next batch sent re-arms it.
        while (pending.events.size() >= k_max_event_queue) {
            pending.events.pop_front();
            ++pending.dropped;
            if (!pending.overflow_logged) {
                pending.overflow_logged = true;
                BOOST_LOG_TRIVIAL(warning) << "plugin " << plugin_key << ": lifecycle event queue full (" << k_max_event_queue
                                           << "), dropping the oldest events until the helper catches up";
            }
        }
        pending.events.push_back(snapshot);
        if (pending.drain_queued)
            return;
        auto job        = std::make_shared<Job>();
        job->kind       = Job::Kind::Events;
        job->plugin_key = plugin_key;
        job->request_id = 0; // never a cancel target
        pending.drain_queued = true;
        ++i.events_outstanding;
        i.queue.push_back(std::move(job));
        i.ensure_worker_locked();
        i.cv.notify_one();
    } catch (...) {
        // Never let an event reach the caller as an exception (allocation failure, thread start).
    }
}

std::vector<std::string> PluginHostClient::lifecycle_listeners(const std::string& plugin_key)
{
    std::vector<std::string> names;
    PluginManager&           manager = PluginManager::instance();
    if (plugin_key.empty() || !manager.is_plugin_loaded(plugin_key))
        return names;
    for (const auto& cap : manager.get_plugin_capabilities(plugin_key, PluginCapabilityType::Unknown, /*only_enabled=*/true)) {
        if (!cap || !cap->is_enabled())
            continue;
        const plugin_import::HostedCapability* hosted = plugin_import::as_hosted(cap.get());
        if (hosted != nullptr && hosted->hosted_info().lifecycle_events)
            names.push_back(cap->name());
    }
    return names;
}

bool PluginHostClient::lifecycle_event_visible_to(const std::string& plugin_key, const LifecycleEventSnapshot& snapshot)
{
    const std::vector<std::string> paths = lifecycle_snapshot_paths(snapshot);
    if (paths.empty())
        return true;
    if (plugin_key.empty())
        return false;
    // The audit checks below answer for the plugin in the current audit context.
    ScopedPluginAuditContext scope(plugin_key, std::string());
    bool              full_access = false;
    PluginInstallState state;
    if (PluginManager::instance().get_install_state(plugin_key, state))
        full_access = state.permissions.full_access;
    // Without the sandbox (the user's choice) the plugin can read these paths itself.
    if (!full_access)
        full_access = unconfined_effective(plugin_key);
    PluginAuditManager& audit = PluginAuditManager::instance();
    for (const std::string& raw : paths) {
        std::string text = raw;
        if (text.size() >= 5 && (text.compare(0, 5, "file:") == 0 || text.compare(0, 5, "FILE:") == 0)) {
            text.erase(0, 5);
            // file:///C:/x -> C:/x, file:///home/x -> /home/x
            if (text.size() >= 2 && text.compare(0, 2, "//") == 0)
                text.erase(0, 2);
            if (text.size() >= 3 && text[0] == '/' && Slic3r::is_ascii_alpha(static_cast<unsigned char>(text[1])) && text[2] == ':')
                text.erase(0, 1);
        }
        boost::filesystem::path path;
        try {
            path = boost::filesystem::path(text);
        } catch (...) {
            return false;
        }
        // Secret stores (hub tokens, access codes, sign-in data, app config) never, whatever the grants.
        if (audit.is_denied_path(path))
            return false;
        if (full_access)
            continue;
        if (!audit.check_hosted_path_access(path, /*is_write=*/false).allowed)
            return false;
    }
    return true;
}

std::size_t PluginHostClient::pending_lifecycle_events(const std::string& plugin_key) const
{
    if (!m_impl)
        return 0;
    std::lock_guard<std::mutex> lock(m_impl->state_mutex);
    const auto                  it = m_impl->event_queues.find(plugin_key);
    return it == m_impl->event_queues.end() ? 0 : it->second.events.size();
}

std::vector<std::string> PluginHostClient::pending_lifecycle_event_names_for_testing(const std::string& plugin_key) const
{
    std::vector<std::string> names;
    if (!m_impl)
        return names;
    std::lock_guard<std::mutex> lock(m_impl->state_mutex);
    const auto                  it = m_impl->event_queues.find(plugin_key);
    if (it != m_impl->event_queues.end())
        for (const LifecycleEventSnapshot& e : it->second.events)
            names.push_back(e.name);
    return names;
}

std::uint64_t PluginHostClient::lifecycle_events_dropped(const std::string& plugin_key) const
{
    if (!m_impl)
        return 0;
    std::lock_guard<std::mutex> lock(m_impl->state_mutex);
    const auto                  it = m_impl->event_queues.find(plugin_key);
    return it == m_impl->event_queues.end() ? 0 : it->second.dropped;
}

bool PluginHostClient::wait_lifecycle_events_idle_for_testing(std::chrono::milliseconds timeout)
{
    Impl&                        i = impl();
    std::unique_lock<std::mutex> lock(i.state_mutex);
    return i.events_idle_cv.wait_for(lock, timeout, [&i] { return i.events_outstanding == 0; });
}

void PluginHostClient::set_event_timeout_for_testing(int timeout_ms)
{
    g_event_timeout_ms.store(timeout_ms > 0 ? timeout_ms : k_event_timeout_ms, std::memory_order_release);
}

void PluginHostClient::set_reply_filter_for_testing(std::function<void(nlohmann::json&)> filter)
{
    std::lock_guard<std::mutex> lock(g_reply_filter_mutex);
    g_reply_filter_for_testing = std::move(filter);
}

void PluginHostClient::unload(const std::string& plugin_key)
{
    Impl& i         = impl();
    auto  job       = std::make_shared<Job>();
    job->kind       = Job::Kind::Unload;
    job->plugin_key = plugin_key;
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        // Events still waiting for an unloaded plugin are never sent.
        i.event_queues.erase(plugin_key);
        if (plugin_key.empty() || i.active.count(plugin_key))
            return;
        if (i.stopping.load(std::memory_order_acquire))
            return;
        i.queue.push_back(job);
        i.ensure_worker_locked();
        i.cv.notify_one();
    }
}

void PluginHostClient::drop_helper(const std::string& plugin_key)
{
    if (plugin_key.empty())
        return;
    Impl& i         = impl();
    auto  job       = std::make_shared<Job>();
    job->kind       = Job::Kind::Unload;
    job->plugin_key = plugin_key;
    std::lock_guard<std::mutex> lock(i.state_mutex);
    if (i.stopping.load(std::memory_order_acquire))
        return;
    // Unlike unload(), also while a run is active: the queue runs this after it, and the plugin's
    // next request imports it again in a fresh helper.
    i.queue.push_back(job);
    i.ensure_worker_locked();
    i.cv.notify_one();
}

void PluginHostClient::cancel(const std::string& plugin_key)
{
    Impl&         i          = impl();
    std::uint64_t request_id = 0;
    {
        std::lock_guard<std::mutex> lock(i.state_mutex);
        if (!i.active.count(plugin_key))
            return;
        if (i.running_plugin_key == plugin_key)
            request_id = i.running_request_id;
        if (request_id == 0) {
            for (const auto& job : i.queue) {
                if (job && job->plugin_key == plugin_key && job->request_id != 0) {
                    request_id = job->request_id;
                    break;
                }
            }
        }
        if (request_id == 0)
            return;
        i.cancel_requested.store(true, std::memory_order_release);
        i.cancel_plugin_key = plugin_key;
        i.cancel_request_id = request_id;
    }
    // Do not write a cancel frame: during a pump try_lock always fails, and an idle
    // id-less cancel reply would poison the next job as an id mismatch. Kill by pid
    // (or the stored process handle on Windows) after the grace period. Bind the
    // kill to this request id so a stale cancel cannot hit the next job that reuses
    // the same plugin_key (ASan made that race visible).
    std::thread([plugin_key, request_id, impl = m_impl]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(k_cancel_grace_ms));
        if (!impl)
            return;
        // Hold state_mutex across kill so run_job cannot start a new request_id
        // on the same helper between the check and SIGKILL.
        std::lock_guard<std::mutex> lock(impl->state_mutex);
        if (!impl->cancel_requested.load(std::memory_order_acquire))
            return;
        if (impl->cancel_request_id != request_id)
            return;
        if (impl->running_request_id != request_id)
            return;
        if (impl->running_plugin_key != plugin_key)
            return;
        impl->kill_live();
    }).detach();
}

bool PluginHostClient::has_active_run(const std::string& plugin_key) const
{
    if (!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->state_mutex);
    return m_impl->active.count(plugin_key) != 0;
}

bool PluginHostClient::kill_child_for_testing()
{
    Impl& i = impl();
#ifdef _WIN32
    if (i.live_process.load(std::memory_order_acquire) == nullptr)
        return false;
#else
    if (i.live_pid.load(std::memory_order_acquire) <= 0)
        return false;
#endif
    i.kill_live();
#ifdef _WIN32
    // TerminateProcess returns before the helper has gone: a test that sends the next message at
    // once (now that the sandbox spec is cached) must find it dead, not half-alive.
    wait_host_handle_exit(i.live_process.load(std::memory_order_acquire), 5000);
#endif
    return true;
}

std::int64_t PluginHostClient::child_pid_for_testing() const
{
    if (!m_impl)
        return 0;
    return m_impl->live_pid.load(std::memory_order_acquire);
}

SandboxReport PluginHostClient::last_sandbox_report() const
{
    if (!m_impl)
        return {};
    std::lock_guard<std::mutex> io(m_impl->io_mutex);
    return m_impl->sandbox_report;
}

PluginHostClient::HelperSandboxStatus PluginHostClient::helper_sandbox_status(const std::string& plugin_key) const
{
    if (!m_impl)
        return {};
    std::lock_guard<std::mutex> lock(m_impl->status_mutex);
    const auto                  it = m_impl->sandbox_status.find(plugin_key);
    return it == m_impl->sandbox_status.end() ? HelperSandboxStatus{} : it->second;
}

bool PluginHostClient::helper_runs_without_sandbox(const std::string& plugin_key) const
{
    const HelperSandboxStatus st = helper_sandbox_status(plugin_key);
    return st.running && st.confinement == HostConfinement::Unconfined;
}

void PluginHostClient::set_sandbox_status_listener(std::function<void(const std::string&)> listener)
{
    std::lock_guard<std::mutex> lock(g_status_listener_mutex);
    g_status_listener = std::move(listener);
}

void PluginHostClient::stop_unconfined_helpers(const std::string& plugin_key)
{
    if (!m_impl)
        return;
    // Killed on the caller's thread: the worker may be inside a long request of this or another plugin.
    // It finds the pipe closed and clears up; drop_helper covers a parked one.
    const std::vector<std::string> keys = m_impl->stop_helpers([&plugin_key](const std::string& key, const Impl::HelperStop& entry) {
        return entry.unconfined && (plugin_key.empty() || key == plugin_key);
    });
    for (const std::string& key : keys) {
        BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << key << " helper without the sandbox stopped (the setting or the plugin's files changed)";
        drop_helper(key);
        notify_sandbox_status(key);
    }
}

void PluginHostClient::stop_stale_unconfined_helpers()
{
    if (!m_impl)
        return;
    std::vector<std::string> keys;
    {
        std::lock_guard<std::mutex> lock(m_impl->status_mutex);
        for (const auto& [key, entry] : m_impl->helper_stops)
            if (entry.unconfined && !entry.stopped)
                keys.push_back(key);
    }
    for (const std::string& key : keys)
        if (!unconfined_effective(key))
            stop_unconfined_helpers(key);
}

void PluginHostClient::stop_untrusted_helpers()
{
    if (!m_impl)
        return;
    std::vector<std::string> running;
    {
        std::lock_guard<std::mutex> lock(m_impl->status_mutex);
        for (const auto& [key, entry] : m_impl->helper_stops)
            running.push_back(key);
    }
    std::set<std::string> refused;
    for (const std::string& key : running) {
        PluginDescriptor descriptor;
        if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor) || !plugin_trust::evaluate(descriptor).allowed())
            refused.insert(key);
    }
    for (const std::string& key :
         m_impl->stop_helpers([&refused](const std::string& k, const Impl::HelperStop&) { return refused.count(k) != 0; })) {
        BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << key << " helper stopped (the plugin is not approved to run any more)";
        drop_helper(key);
        notify_sandbox_status(key);
    }
}

void PluginHostClient::set_turned_off(bool off)
{
    Impl& i = impl();
    i.turned_off.store(off, std::memory_order_release);
    if (!off)
        return;
    for (const std::string& key : i.stop_helpers([](const std::string&, const Impl::HelperStop&) { return true; })) {
        BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << key << " helper stopped (Python plugins were turned off)";
        drop_helper(key);
        notify_sandbox_status(key);
    }
}

std::vector<std::string> PluginHostClient::private_folders_in_use() const
{
    std::vector<std::string> out;
    if (!m_impl)
        return out;
    std::lock_guard<std::mutex> lock(m_impl->status_mutex);
    for (const auto& [generation, path] : m_impl->private_folders)
        out.push_back(path);
    return out;
}

void PluginHostClient::shutdown()
{
    if (!m_impl)
        return;
    m_impl->stopping.store(true, std::memory_order_release);
    abort_sandbox_unavailable_prompt();
    m_impl->cv.notify_all();
    // Never wait on io_mutex here: the worker holds it for the whole pump. Kill by
    // pid (or the stored process handle on Windows) so a hung execute unblocks,
    // then join, then close leftovers.
    m_impl->kill_live();
    if (m_impl->worker.joinable())
        m_impl->worker.join();
    m_impl->end_watch(); // after the worker, which starts it
    std::deque<std::shared_ptr<Job>> leftover;
    {
        std::lock_guard<std::mutex> lock(m_impl->state_mutex);
        leftover.swap(m_impl->queue);
        m_impl->event_queues.clear();
        m_impl->ui_queues.clear();
        m_impl->active.clear();
        m_impl->running_plugin_key.clear();
        m_impl->running_request_id = 0;
        m_impl->cancel_requested.store(false, std::memory_order_release);
        m_impl->cancel_plugin_key.clear();
        m_impl->cancel_request_id = 0;
    }
    {
        std::lock_guard<std::mutex> io(m_impl->io_mutex);
        for (auto& [key, slot] : m_impl->slots) {
            if (!slot->host.valid())
                continue;
            std::string    error;
            nlohmann::json msg = {{"type", k_type_shutdown}};
            (void) slot->host.channel.write_json(msg, 200, error);
        }
        m_impl->reset_all_slots_locked();
    }
    for (auto& job : leftover) {
        m_impl->fail_job(*job, "plugin host is shutting down", false);
        if (job->kind == Job::Kind::Events)
            m_impl->event_job_done();
    }
    m_impl->stopping.store(false, std::memory_order_release);
    clear_sandbox_unavailable_prompt_abort();
}

} // namespace Slic3r::plugin_ipc
