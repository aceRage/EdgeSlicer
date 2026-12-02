// Plugin runtime fixes (owner hand test on plugon2, 2026-12-01):
//  1. A window opened from on_load (Spoolman Filaments' settings window) is queued and shown once
//     the load has finished, instead of failing the load.
//  2. Calls a plugin's own threads make (3D Model Search posts its results from a worker thread)
//     reach EdgeSlicer while no job runs, and a permission the helper needs (threading) is asked
//     by EdgeSlicer instead of being denied silently in the helper.
//  3. A plugin can always write its own storage folder, also files an earlier helper session or
//     EdgeSlicer left there (Windows: Low-IL helper, no-write-up on Medium files).
// Only fixture plugins written here run. The HTTPS fixture needs the network and is hidden ([.]).

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-rtfix-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// The person says Yes to every permission question (threading, network).
struct ApproveAll
{
    ApproveAll()
    {
        PluginAuditManager::set_permission_prompt_for_testing([](const std::string&, const std::vector<std::string>&) { return true; });
    }
    ~ApproveAll() { PluginAuditManager::set_permission_prompt_for_testing(nullptr); }
};

fs::path write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
    return plugin_dir;
}

bool load_and_wait(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(150), error);
}

ScriptCompletion run_script(PluginManager& manager, const std::string& plugin_key, const std::string& cap)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, cap, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
    return completion;
}

std::string read_file(const fs::path& path)
{
    std::ifstream in(path.string(), std::ios::binary);
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool wait_for_text(const fs::path& path, const std::string& text, std::chrono::seconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (read_file(path).find(text) != std::string::npos)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return read_file(path).find(text) != std::string::npos;
}

// Spoolman Filaments' pattern: on_load opens a settings window (with a message handler that
// uses the handle) and keeps going.
const char* const WINDOW_ON_LOAD_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "RtFix Window On Load"
# type = "script"
# ///
import os, orca

def _note(line):
    with open(os.path.join(orca.host.plugin.storage(), "load.log"), "a", encoding="utf-8") as f:
        f.write(line + "\n")

class Settings(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RtFix Settings"
    def on_load(self):
        window = None
        def on_message(data):
            window.post({"echo": data})
        try:
            window = orca.host.ui.create_window(html="<p>settings</p>", title="Settings", width=400, height=300,
                                                on_message=on_message)
            window.post({"hello": 1})
            _note("window=ok open=%s" % window.is_open())
        except Exception as e:
            _note("window=" + str(e))
    def execute(self):
        return orca.ExecutionResult.success("ran")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Settings)
)PY";

// Writes its storage from every context: on_load, a lifecycle event, a script run (into a file
// EdgeSlicer created before the helper started), and a thread it starts itself that also calls
// EdgeSlicer after the run has finished.
const char* const STORAGE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "RtFix Storage"
# type = "script"
# ///
import os, threading, time, orca

def _append(name, line):
    path = os.path.join(orca.host.plugin.storage(), name)
    with open(path, "a", encoding="utf-8", newline="") as f:
        f.write(line + "\n")

def _later():
    time.sleep(0.5)
    try:
        folder = orca.host.plugin.storage()
        _append("thread.log", "thread=ok folder=%s" % bool(folder))
    except Exception as e:
        try:
            _append("thread.log", "thread=" + str(e))
        except Exception:
            pass

class Writer(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RtFix Write"
    def on_load(self):
        _append("ctx.log", "load")
    def on_lifecycle_event(self, event, ctx):
        _append("ctx.log", "event " + ctx.name)
    def execute(self):
        parts = []
        try:
            _append("ctx.log", "script")
            _append("seed.txt", "script pid=%d" % os.getpid())
            parts.append("write=ok")
        except Exception as e:
            parts.append("write=" + str(e))
        try:
            threading.Thread(target=_later, daemon=True).start()
            parts.append("thread=started")
        except Exception as e:
            parts.append("thread=" + str(e))
        return orca.ExecutionResult.success("|".join(parts))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Writer)
)PY";

const char* const OTHER_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "RtFix Other"
# type = "script"
# ///
import orca

class Other(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RtFix Other Run"
    def execute(self):
        return orca.ExecutionResult.success("other")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Other)
)PY";

// HTTPS GET to a well-known endpoint (no page here: the test has no GUI; the owner's copy with a
// page is tests/data/plugins/edge_https_probe.py).
const char* const HTTPS_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "RtFix HTTPS"
# type = "script"
# ///
import ssl, urllib.request, orca

class Fetch(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RtFix Fetch"
    def execute(self):
        try:
            req = urllib.request.Request("https://www.google.com/generate_204", headers={"User-Agent": "EdgeSlicer-plugin-test"})
            with urllib.request.urlopen(req, timeout=20, context=ssl.create_default_context()) as r:
                return orca.ExecutionResult.success("status=%d bytes=%d" % (r.status, len(r.read())))
        except Exception as e:
            return orca.ExecutionResult.success("error=%s: %s" % (type(e).__name__, e))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Fetch)
)PY";

} // namespace

TEST_CASE("Runtime fixes: UI asked for during a load is queued, then shown or dropped by the load's end", "[PluginRuntimeFixes]")
{
    const std::string key = "RtFix_Queue";

    plugin_ipc::HostCall call;
    call.plugin_key        = key;
    call.method            = "host.ui.create_window";
    call.args              = json{{"html", "<p/>"}, {"title", "t"}};
    call.during_load       = true;
    call.helper_generation = 77;
    const auto before      = PluginHostUi::deferred_load_counts_for_testing(key);

    // No GUI in the test process: during a load the window is still accepted (queued).
    const plugin_ipc::HostResult opened = PluginHostUi::handle_bridge_call(call);
    REQUIRE(opened.ok);
    const int id = opened.value.value("id", 0);
    REQUIRE(id > 0);
    CHECK(PluginHostUi::hosted_window_count(key) == 1);

    // A post to it during the load is queued too (FIFO after the window).
    call.method = "host.ui.post";
    call.args   = json{{"id", id}, {"data", json{{"x", 1}}}};
    CHECK(PluginHostUi::handle_bridge_call(call).ok);
    // Progress dialogs and the plater state are not available while loading.
    call.method = "host.plater.state";
    call.args   = json::object();
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);

    auto counts = PluginHostUi::deferred_load_counts_for_testing(key);
    CHECK(counts.queued == before.queued + 2);

    // The plugin's load proper: the queue runs (nothing to show it in here).
    CHECK(PluginHostUi::finish_hosted_load(key, true, true).empty());
    counts = PluginHostUi::deferred_load_counts_for_testing(key);
    CHECK(counts.flushed == before.flushed + 2);
    CHECK(PluginHostUi::hosted_window_count(key) == 0);

    // A re-import (a new helper after a reset): on_load's window is not shown again; its id is
    // released and handed back so the helper can be told it closed.
    call.method = "host.ui.create_window";
    call.args   = json{{"html", "<p/>"}};
    const plugin_ipc::HostResult again = PluginHostUi::handle_bridge_call(call);
    REQUIRE(again.ok);
    const std::vector<int> released = PluginHostUi::finish_hosted_load(key, true, false);
    REQUIRE(released.size() == 1);
    CHECK(released.front() == again.value.value("id", 0));
    CHECK(PluginHostUi::hosted_window_count(key) == 0);

    // A failed load drops the queue.
    REQUIRE(PluginHostUi::handle_bridge_call(call).ok);
    CHECK(PluginHostUi::finish_hosted_load(key, false, false).empty());
    counts = PluginHostUi::deferred_load_counts_for_testing(key);
    CHECK(counts.dropped == before.dropped + 2);
    CHECK(PluginHostUi::hosted_window_count(key) == 0);

    // Outside a load, without a GUI: the clean refusal as before.
    call.during_load = false;
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);
}

TEST_CASE("Runtime fixes: a helper message carries the first callback error; the validator takes the new fields",
          "[PluginRuntimeFixes][protocol]")
{
    std::string error;
    CHECK(plugin_ipc::validate_child_message(json{{"type", plugin_ipc::k_type_ui_event_ok}, {"id", 3}, {"delivered", 1}, {"failed", 1},
                                                  {"first_error", "message: boom"}},
                                             error));
    CHECK_FALSE(plugin_ipc::validate_child_message(json{{"type", plugin_ipc::k_type_event_ok}, {"id", 3}, {"first_error", 5}}, error));
    CHECK(plugin_ipc::validate_child_message(json{{"type", plugin_ipc::k_type_audit_check},
                                                  {"id", 4},
                                                  {"event", "_thread.start_new_thread"},
                                                  {"decide", true},
                                                  {"category", 9},
                                                  {"targets", json::array()}},
                                             error));
    CHECK_FALSE(plugin_ipc::validate_child_message(
        json{{"type", plugin_ipc::k_type_audit_check}, {"id", 4}, {"decide", "yes"}, {"targets", json::array()}}, error));
    CHECK_FALSE(plugin_ipc::validate_child_message(
        json{{"type", plugin_ipc::k_type_audit_check}, {"id", 4}, {"category", -1}, {"targets", json::array()}}, error));
    // Unknown categories are refused by the decision itself.
    CHECK_FALSE(PluginAuditManager::instance().decide_hosted_event("x", 0, {}, false).allowed);
    CHECK_FALSE(PluginAuditManager::instance().decide_hosted_event("x", 99, {}, false).allowed);
}

TEST_CASE("Runtime fixes: own storage folder entries are flagged for the Windows Low label", "[PluginRuntimeFixes][sandbox]")
{
    ScopedDataDir data_dir_guard("plugin-rtfix-spec");
    plugin_ipc::SandboxSpec spec;
    spec.extra_paths.push_back({"C:/x/plugin_data/k", true, true, false, true});
    std::string          error;
    plugin_ipc::SandboxSpec back;
    REQUIRE(plugin_ipc::sandbox_spec_from_json(plugin_ipc::sandbox_spec_to_json(spec), back, error));
    REQUIRE(back.extra_paths.size() == 1);
    CHECK(back.extra_paths.front().own_storage);
    plugin_ipc::SandboxSpec other = back;
    other.extra_paths.front().own_storage = false;
    CHECK_FALSE(plugin_ipc::sandbox_specs_equal(back, other));
}

TEST_CASE("Runtime fixes: a hosted plugin opens a window from on_load and still loads", "[PluginRuntimeFixes][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-rtfix-window");
    const std::string key   = "RtFix_WindowOnLoad";
    const std::string other = "RtFix_Other";
    write_plugin(data_dir_guard, key, WINDOW_ON_LOAD_SOURCE);
    write_plugin(data_dir_guard, other, OTHER_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    const auto before = PluginHostUi::deferred_load_counts_for_testing(key);

    std::string error;
    REQUIRE(load_and_wait(manager, key, error)); // before: "windows cannot be opened while the plugin is being loaded"
    const fs::path log = fs::path(manager.get_storage_dir(key)) / "load.log";
    INFO(read_file(log));
    CHECK(read_file(log).find("window=ok open=True") != std::string::npos);
    auto counts = PluginHostUi::deferred_load_counts_for_testing(key);
    CHECK(counts.flushed >= before.flushed + 2); // the window and its post

    // Another plugin takes the helper; this one's next run re-imports it on a new helper. Its
    // on_load window is not shown again (dropped, reported closed to the plugin).
    REQUIRE(load_and_wait(manager, other, error));
    CHECK(run_script(manager, other, "RtFix Other Run").error.empty());
    const ScriptCompletion again = run_script(manager, key, "RtFix Settings");
    INFO(again.error);
    CHECK(again.error.empty());
    counts = PluginHostUi::deferred_load_counts_for_testing(key);
    CHECK(counts.dropped >= before.dropped + 2);

    manager.unload_plugin(key);
    manager.unload_plugin(other);
}

TEST_CASE("Runtime fixes: a hosted plugin writes its own storage from every context, across helper sessions",
          "[PluginRuntimeFixes][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport      helper_import;
    ApproveAll        approve; // the threading question EdgeSlicer now asks for the helper
    ScopedDataDir     data_dir_guard("plugin-rtfix-storage");
    const std::string key   = "RtFix_Storage";
    const std::string other = "RtFix_Other";
    write_plugin(data_dir_guard, key, STORAGE_SOURCE);
    write_plugin(data_dir_guard, other, OTHER_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    // A file EdgeSlicer (this process, Medium integrity) put in the storage folder before any
    // helper ran: the Low-IL helper could read it but not write it (events.log, 2026-12-01).
    const fs::path storage = fs::path(manager.get_storage_dir(key));
    fs::create_directories(storage);
    {
        std::ofstream seed((storage / "seed.txt").string(), std::ios::binary);
        seed << "seed\n";
    }

    std::string error;
    REQUIRE(load_and_wait(manager, key, error));
    REQUIRE(load_and_wait(manager, other, error));
    CHECK(read_file(storage / "ctx.log").find("load") != std::string::npos);

    const ScriptCompletion first = run_script(manager, key, "RtFix Write");
    INFO(first.error);
    INFO(first.result.message);
    REQUIRE(first.error.empty());
    CHECK(first.result.message.find("write=ok") != std::string::npos);
    CHECK(first.result.message.find("thread=started") != std::string::npos);

    // The plugin's own thread calls EdgeSlicer after the run has ended (no job running).
    CHECK(wait_for_text(storage / "thread.log", "thread=ok folder=True", std::chrono::seconds(30)));

    // Another plugin's run replaces the helper (its grants are revoked); back on a new helper the
    // files the first session wrote are still writable.
    CHECK(run_script(manager, other, "RtFix Other Run").error.empty());
    const ScriptCompletion second = run_script(manager, key, "RtFix Write");
    INFO(second.result.message);
    REQUIRE(second.error.empty());
    CHECK(second.result.message.find("write=ok") != std::string::npos);
    std::size_t script_lines = 0;
    const std::string seed   = read_file(storage / "seed.txt");
    for (std::size_t at = seed.find("script pid="); at != std::string::npos; at = seed.find("script pid=", at + 1))
        ++script_lines;
    CHECK(script_lines == 2);

    // A lifecycle event, again after a helper switch.
    CHECK(run_script(manager, other, "RtFix Other Run").error.empty());
    plugin_ipc::LifecycleEventSnapshot snapshot;
    snapshot.event = LifecycleEvent::ObjectTransformed;
    snapshot.name  = "moved";
    PluginHostClient::instance().post_lifecycle_event(key, snapshot);
    CHECK(PluginHostClient::instance().wait_lifecycle_events_idle_for_testing(std::chrono::seconds(60)));
    CHECK(wait_for_text(storage / "ctx.log", "event moved", std::chrono::seconds(10)));

    manager.unload_plugin(key);
    manager.unload_plugin(other);
}

// Needs the internet: hidden from the default run. Run it by name:
//   slic3rutils_tests "Runtime fixes: a hosted plugin reaches an HTTPS site once network access is allowed"
TEST_CASE("Runtime fixes: a hosted plugin reaches an HTTPS site once network access is allowed",
          "[.][network][PluginRuntimeFixes][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport      helper_import;
    ApproveAll        approve;
    ScopedDataDir     data_dir_guard("plugin-rtfix-https");
    const std::string key = "RtFix_Https";
    write_plugin(data_dir_guard, key, HTTPS_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, key, error));

    // First run: EdgeSlicer asks (approved here) and saves the grant. Windows: every helper starts
    // with internet access, so the Allow works in this same run (owner 2026-12-02). Elsewhere the
    // OS sandbox gets network on the next start, and the plugin is told to start again.
    const ScriptCompletion first = run_script(manager, key, "RtFix Fetch");
    INFO(first.result.message);
    REQUIRE(first.error.empty());
#ifdef _WIN32
    CHECK(first.result.message.find("status=204") != std::string::npos);
#else
    const bool asked = first.result.message.find("starts again") != std::string::npos;
    CHECK((asked || first.result.message.find("status=204") != std::string::npos));
#endif

    // Next run: a new helper with the network capability (and DNS, TLS through the bundled Python).
    const ScriptCompletion second = run_script(manager, key, "RtFix Fetch");
    INFO(second.result.message);
    REQUIRE(second.error.empty());
    CHECK(second.result.message.find("status=204") != std::string::npos);
    manager.unload_plugin(key);
}
