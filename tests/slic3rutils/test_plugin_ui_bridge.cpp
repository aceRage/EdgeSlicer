// UI bridge (2026-11-29): a plugin in edge-plugin-host reaches orca.host.ui and host.plater through
// host calls that EdgeSlicer checks and performs. These cases run without a GUI (no wxApp), so they
// check the routing, the refusals and the per-plugin helpers; the windows themselves are the
// owner's hand test. Only fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/LifecycleEvents.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginPages.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include <boost/filesystem.hpp>

#include <boost/log/trivial.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <vector>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-ui-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// Each Run reports where orca.host.ui got to: the error text of every call it tried.
// Capability names are unique across plugins: each fixture names its own.
std::string ui_plugin_source(const std::string& name, const std::string& cap = "Probe")
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import os, orca

def attempt(fn):
    try:
        fn()
        return "ok"
    except Exception as e:
        return str(e)

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return ")PY" + cap + R"PY("
    def execute(self):
        parts = [
            "window=" + attempt(lambda: orca.host.ui.create_window("<p>x</p>", title="t", on_message=lambda m: None)),
            "dock=" + attempt(lambda: orca.host.ui.create_dock_panel("<p>x</p>", dock="right")),
            "badDock=" + attempt(lambda: orca.host.ui.create_dock_panel("<p>x</p>", dock="sideways")),
            "plater=" + attempt(lambda: orca.host.plater().is_project_dirty()),
            "pid=%d" % os.getpid(),
        ]
        return orca.ExecutionResult.success("|".join(parts))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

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

ScriptCompletion run_probe(PluginManager& manager, const std::string& plugin_key, const std::string& cap = "Probe")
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
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(90), [&] { return done; }));
    return completion;
}

std::string field(const std::string& message, const std::string& key)
{
    const std::string tag = key + "=";
    const auto        at  = message.find(tag);
    if (at == std::string::npos)
        return std::string();
    const auto end = message.find('|', at);
    return message.substr(at + tag.size(), end == std::string::npos ? std::string::npos : end - at - tag.size());
}

} // namespace

TEST_CASE("UI bridge: only the bridge methods are routed, and queued while a plugin loads", "[PluginUiBridge]")
{
    for (const char* m : {"host.ui.message", "host.ui.create_window", "host.ui.create_dock_panel", "host.ui.post", "host.ui.close",
                          "host.ui.show", "host.ui.hide", "host.ui.is_open", "host.ui.progress", "host.ui.notify", "host.plater.state"})
        CHECK(PluginHostUi::is_bridge_method(m));
    for (const char* m : {"host.ui", "host.ui.exec", "host.plater.export_3mf_copy", "host.preset_bundle", "", "host.ui.message "})
        CHECK_FALSE(PluginHostUi::is_bridge_method(m));

    plugin_ipc::HostCall call;
    call.plugin_key = "Anything";
    call.method     = "host.ui.create_window";
    call.args       = json{{"html", "<p/>"}};
    call.during_load = true;
    // During a load a window is queued until the load ends (test_plugin_runtime_fixes.cpp).
    CHECK(PluginHostUi::handle_bridge_call(call).ok);
    CHECK(PluginHostUi::finish_hosted_load("Anything", false, false).empty());

    call.method = "host.ui.exec";
    call.during_load = false;
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);

    // No GUI in the test process: a clean refusal, never a throw.
    call.method = "host.ui.create_window";
    const plugin_ipc::HostResult r = PluginHostUi::handle_bridge_call(call);
    CHECK_FALSE(r.ok);
    CHECK_FALSE(r.error.empty());
    CHECK(PluginHostUi::hosted_window_count("Anything") == 0);
}

TEST_CASE("UI bridge: a window event for a helper that is gone is dropped without a GUI or a helper", "[PluginUiBridge]")
{
    PluginHostClient::UiEvent e;
    e.generation = 987654;
    e.window     = 42;
    e.kind       = plugin_ipc::k_ui_kind_message;
    e.data       = json{{"command", "refresh"}};
    for (int i = 0; i < 300; ++i) // more than the queue holds
        PluginHostClient::instance().post_ui_event("UiBridge_Nobody", e);
    e.kind = plugin_ipc::k_ui_kind_close;
    PluginHostClient::instance().post_ui_event("UiBridge_Nobody", e);
    PluginHostClient::instance().post_ui_event("", e); // ignored
    SUCCEED();
}

TEST_CASE("UI bridge: a hosted plugin's UI calls reach EdgeSlicer's bridge", "[PluginUiBridge][PluginIpc][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-ui-bridge");
    write_plugin(data_dir_guard, "UiBridge_A", ui_plugin_source("UiBridge A"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "UiBridge_A", error));

    const ScriptCompletion probe = run_probe(manager, "UiBridge_A");
    INFO(probe.error);
    INFO(probe.result.message);
    REQUIRE(probe.error.empty());
    // The helper has no wx application of its own: the calls went to EdgeSlicer, which has no
    // window to show them in during a test (its refusal text, not the helper's).
    CHECK(field(probe.result.message, "window").find("no window") != std::string::npos);
    CHECK(field(probe.result.message, "dock").find("no window") != std::string::npos);
    // A bad argument never leaves the helper.
    CHECK(field(probe.result.message, "badDock").find("dock must be") != std::string::npos);
    CHECK(field(probe.result.message, "plater").find("no window") != std::string::npos);
    manager.unload_plugin("UiBridge_A");
}

TEST_CASE("UI bridge: one helper at a time, owned by one plugin", "[PluginUiBridge][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-ui-slots");
    write_plugin(data_dir_guard, "UiBridge_A", ui_plugin_source("UiBridge A"));
    write_plugin(data_dir_guard, "UiBridge_B", ui_plugin_source("UiBridge B", "ProbeB"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "UiBridge_A", error));
    REQUIRE(load_and_wait(manager, "UiBridge_B", error));

    // One live helper (the Windows sandbox keeps one grant session per process): running B
    // replaces A's helper, and A gets a fresh one (and a fresh import) on its next run.
    PluginHostClient::reset_spawn_count_for_testing();
    const std::string a1 = field(run_probe(manager, "UiBridge_A").result.message, "pid");
    const std::string b1 = field(run_probe(manager, "UiBridge_B", "ProbeB").result.message, "pid");
    const std::string a2 = field(run_probe(manager, "UiBridge_A").result.message, "pid");
    const std::string a3 = field(run_probe(manager, "UiBridge_A").result.message, "pid");
    REQUIRE_FALSE(a1.empty());
    REQUIRE_FALSE(b1.empty());
    CHECK(a1 != b1);
    CHECK(a2 != a1);
    CHECK(a3 == a2); // the same plugin again: the same helper
    // (Storage writes after a switch: test_plugin_layer_api.cpp, the owner's flow.)
    for (const std::string& who : {std::string("UiBridge_A"), std::string("UiBridge_B")}) {
        const ScriptCompletion done = run_probe(manager, who, who == "UiBridge_A" ? "Probe" : "ProbeB");
        CHECK(done.error.empty());
    }
    CHECK(PluginHostClient::spawn_count() == 4); // A, B, A again, B again
    CHECK(PluginHostClient::instance().child_pid_for_testing() > 0);

    // Unloading a plugin stops its helper.
    manager.unload_plugin("UiBridge_A");
    REQUIRE(load_and_wait(manager, "UiBridge_A", error));
    CHECK(field(run_probe(manager, "UiBridge_A").result.message, "pid") != a3);
    manager.unload_plugin("UiBridge_A");
    manager.unload_plugin("UiBridge_B");
}

TEST_CASE("UI bridge: a plugin page waits for the web view backend, then loads once", "[PluginUiBridge]")
{
    // Owner hand test 2026-11-30: the Dock Panel Demo panel stayed blank white because the page was
    // set before WebView2 existed (wxWebViewEdge drops that SetPage).
    PluginPageGate gate;
    CHECK_FALSE(gate.should_issue(false));
    CHECK(gate.should_issue(true));
    gate.mark_issued();
    CHECK_FALSE(gate.should_issue(true)); // once only

    // Before the page: only the initial blank document.
    PluginPageGate early;
    CHECK(early.allow_hosted_navigation("about:blank"));
    CHECK_FALSE(early.allow_hosted_navigation("data:text/html;base64,PGgxPg=="));
    CHECK_FALSE(early.allow_hosted_navigation("https://example.com/"));

    // The initial about:blank may finish after the page was issued; it must not lock the page out.
    CHECK(gate.allow_hosted_navigation("about:blank"));
    CHECK(gate.allow_hosted_navigation("data:text/html;charset=utf-8;base64,PGgxPg=="));
    // After the page: nowhere else, not even a second data: page.
    CHECK_FALSE(gate.allow_hosted_navigation("data:text/html;base64,PHNjcmlwdD4="));
    CHECK_FALSE(gate.allow_hosted_navigation("https://example.com/"));
    CHECK_FALSE(gate.allow_hosted_navigation("file:///C:/Windows/win.ini"));
    CHECK(gate.allow_hosted_navigation("about:blank"));
}

TEST_CASE("UI bridge: a reload for a changed image rule allows its page navigation once", "[PluginUiBridge]")
{
    PluginPageGate gate;
    gate.begin_reload(); // nothing issued yet: no effect
    CHECK_FALSE(gate.allow_hosted_navigation("data:text/html;base64,PGgxPg=="));

    gate.mark_issued();
    CHECK(gate.allow_hosted_navigation("data:text/html;base64,PGgxPg=="));
    CHECK_FALSE(gate.allow_hosted_navigation("data:text/html;base64,PGgyPg=="));
    gate.begin_reload();
    CHECK(gate.allow_hosted_navigation("data:text/html;base64,PGgyPg=="));
    CHECK_FALSE(gate.allow_hosted_navigation("data:text/html;base64,PGgzPg=="));
    CHECK_FALSE(gate.allow_hosted_navigation("https://example.com/"));
}

namespace {
// Counts its runs in module state and tries one write to its own storage folder.
std::string parked_plugin_source(const std::string& name, const std::string& cap)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import os, time, orca

RUNS = 0

def try_write():
    try:
        with open(os.path.join(orca.host.plugin.storage(), "parked.txt"), "a", encoding="utf-8") as f:
            f.write("x")
        return "ok"
    except Exception as e:
        return type(e).__name__

def _why(e):
    # Exception type and a short message, without the field separator.
    text = (type(e).__name__ + ":" + str(e)).replace("|", "/")
    return text[:160]

def _timed(fn):
    start = time.monotonic()
    try:
        out = fn()
    except BaseException as e:
        out = "raised " + _why(e)
    return out, int((time.monotonic() - start) * 1000)

def try_shared():
    # The shared runtime trees (python here): readable, never writable (owner 2026-12-04, proposal C).
    # The helper's os module is frozen (no os.__file__, job 2774); json is a package in the
    # standard library folder of the bundled python.
    def lib_dir():
        import json
        return os.path.dirname(os.path.dirname(json.__file__))
    def read():
        try:
            os.listdir(lib_dir())
            return "ok"
        except BaseException as e:
            return _why(e)
    def write():
        try:
            base = lib_dir()
        except BaseException as e:
            return "nobase " + _why(e)
        probe = os.path.join(base, "edge_shared_write_probe_%d.tmp" % os.getpid())
        try:
            with open(probe, "w", encoding="utf-8") as f:
                f.write("x")
        except BaseException as e:
            return _why(e)
        try:
            os.remove(probe)
        except BaseException:
            pass
        return "ok"
    return _timed(read), _timed(write)

def try_peer():
    # Another plugin's storage file, when the test names one in peer.txt: never readable.
    def peer():
        note = os.path.join(orca.host.plugin.storage(), "peer.txt")
        try:
            with open(note, encoding="utf-8") as f:
                target = f.read().strip()
        except BaseException:
            return "none"
        try:
            with open(target, encoding="utf-8") as f:
                f.read()
            return "ok"
        except BaseException as e:
            return _why(e)
    return _timed(peer)

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return ")PY" + cap + R"PY("
    def execute(self):
        global RUNS
        RUNS += 1
        pid = os.getpid()
        (sread, sread_ms), (swrite, swrite_ms) = try_shared()
        peer, peer_ms = try_peer()
        return orca.ExecutionResult.success("pid=%d|runs=%d|write=%s|sread=%s|swrite=%s|peer=%s|ms=%d/%d/%d" %
                                            (pid, RUNS, try_write(), sread, swrite, peer, sread_ms, swrite_ms, peer_ms))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

struct ScopedWindowedPlugin
{
    explicit ScopedWindowedPlugin(const std::string& key) { PluginHostClient::set_windowed_plugin_for_testing(key); }
    ~ScopedWindowedPlugin() { PluginHostClient::set_windowed_plugin_for_testing(std::string()); }
};
} // namespace

TEST_CASE("UI bridge: a helper with a window open is parked, not stopped, when another plugin runs",
          "[PluginUiBridge][PluginIpc][Python][spawn][sandbox_e2e]")
{
    // Owner hand test 2026-12-01: slicing with a pipeline plugin closed the Dock Panel Demo panel,
    // because the slice's plugin took the only helper and the panel's helper was stopped.
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-ui-parked");
    write_plugin(data_dir_guard, "UiParked_A", parked_plugin_source("UiParked A", "ParkProbeA"));
    write_plugin(data_dir_guard, "UiParked_B", parked_plugin_source("UiParked B", "ParkProbeB"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "UiParked_A", error));
    REQUIRE(load_and_wait(manager, "UiParked_B", error));

    PluginHostClient::reset_spawn_count_for_testing();
    {
        ScopedWindowedPlugin windowed("UiParked_A");
        // The whole outcome: a failed run carries its reason in ScriptCompletion::error, not the message.
        auto outcome = [&](const char* tag, const std::string& key, const std::string& cap) {
            const ScriptCompletion c = run_probe(manager, key, cap);
            BOOST_LOG_TRIVIAL(warning) << "sandbox_e2e probe " << tag << ": status=" << static_cast<int>(c.result.status)
                                       << " cancelled=" << c.cancelled << " error=[" << c.error << "] message=[" << c.result.message << "]";
            return c.result.message;
        };
        const std::string a1 = outcome("a1", "UiParked_A", "ParkProbeA");
        const std::string b1 = outcome("b1", "UiParked_B", "ParkProbeB");
        const std::string a2 = run_probe(manager, "UiParked_A", "ParkProbeA").result.message;
        const std::string b2 = run_probe(manager, "UiParked_B", "ParkProbeB").result.message;
        INFO("a1: " << a1);
        INFO("b1: " << b1);
        CHECK(field(a1, "swrite").rfind("ok", 0) != 0);
        CHECK(field(b1, "swrite").rfind("ok", 0) != 0);
        REQUIRE_FALSE(field(a1, "pid").empty());
        CHECK(field(a1, "pid") != field(b1, "pid"));
        // A kept its helper and its Python state across B's run...
        CHECK(field(a2, "pid") == field(a1, "pid"));
        CHECK(field(a1, "runs") == "1");
        CHECK(field(a2, "runs") == "2");
        // ...and got its folder grants back: a storage write behaves as before B ran.
        CHECK(field(a2, "write") == field(a1, "write"));
        CHECK(field(b2, "pid") == field(b1, "pid"));
        CHECK(field(b2, "write") == field(b1, "write"));
        CHECK(PluginHostClient::spawn_count() == 2);
    }
    // Without the window, the next switch stops A's helper again (one plain helper at a time).
    const std::string b3 = run_probe(manager, "UiParked_B", "ParkProbeB").result.message;
    const std::string a3 = run_probe(manager, "UiParked_A", "ParkProbeA").result.message;
    CHECK(field(a3, "runs") == "1");
    CHECK(field(b3, "runs") == "3");
    manager.unload_plugin("UiParked_A");
    manager.unload_plugin("UiParked_B");
}

namespace {
struct ScopedPageView
{
    int token = 0;
    explicit ScopedPageView(const std::string& plugin_key)
    {
        PluginCapabilityId id;
        id.type       = PluginCapabilityType::Pages;
        id.name       = "Tab";
        id.plugin_key = plugin_key;
        token         = plugin_pages::register_view(id, plugin_pages::PageViewCallbacks{});
    }
    void close()
    {
        if (token != 0)
            plugin_pages::unregister_view(token);
        token = 0;
    }
    ~ScopedPageView() { close(); }
};

long long timed_ms(const std::function<void()>& fn)
{
    const auto start = std::chrono::steady_clock::now();
    fn();
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

TEST_CASE("UI bridge: a plugin with an open page tab keeps its helper warm; a closed tab makes it evictable again",
          "[PluginUiBridge][PluginIpc][Python][spawn][slow]")
{
    // Owner decision 2026-12-03 (preset writes felt slow): a plugin whose page tab is open is never
    // stopped for another plugin (four tabs here, one more than the parked cap), lifecycle-only
    // plugins included, so a click on its page does not start and import it again.
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-ui-tabwarm");
    const std::vector<std::string> tabs = {"UiTab_1", "UiTab_2", "UiTab_3", "UiTab_4"};
    for (const std::string& key : tabs)
        write_plugin(data_dir_guard, key, parked_plugin_source(key, key + "Probe"));
    write_plugin(data_dir_guard, "UiTab_Other", parked_plugin_source("UiTab Other", "OtherProbe"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    for (const std::string& key : tabs)
        REQUIRE(load_and_wait(manager, key, error));
    REQUIRE(load_and_wait(manager, "UiTab_Other", error));
    const std::string& first = tabs.front();

    // Before (no tab open): another plugin's run stops the first one's helper; its next call starts
    // and imports it again.
    run_probe(manager, first, first + "Probe");
    run_probe(manager, "UiTab_Other", "OtherProbe");
    std::string     cold_msg;
    const long long cold_ms = timed_ms([&] { cold_msg = run_probe(manager, first, first + "Probe").result.message; });
    CHECK(field(cold_msg, "runs") == "1");

    // After: with their tabs open, every tab plugin keeps its helper and Python state across the
    // others' runs.
    std::vector<std::unique_ptr<ScopedPageView>> views;
    std::map<std::string, std::string>           pid, write;
    for (const std::string& key : tabs) {
        views.push_back(std::make_unique<ScopedPageView>(key));
        const std::string msg = run_probe(manager, key, key + "Probe").result.message;
        pid[key]              = field(msg, "pid");
        write[key]            = field(msg, "write");
    }
    PluginHostClient::reset_spawn_count_for_testing();
    run_probe(manager, "UiTab_Other", "OtherProbe");
    std::string     warm_msg;
    const long long warm_ms = timed_ms([&] { warm_msg = run_probe(manager, first, first + "Probe").result.message; });
    CHECK(field(warm_msg, "pid") == pid[first]);
    CHECK(field(warm_msg, "write") == write[first]); // its folder grants came back
    for (const std::string& key : tabs) {
        run_probe(manager, "UiTab_Other", "OtherProbe");
        const std::string msg = run_probe(manager, key, key + "Probe").result.message;
        CHECK(field(msg, "pid") == pid[key]);
    }
    CHECK(PluginHostClient::spawn_count() <= 1); // at most the other plugin's own helper
    run_probe(manager, first, first + "Probe");
    const long long   same_ms = timed_ms([&] { run_probe(manager, first, first + "Probe"); });
    BOOST_LOG_TRIVIAL(warning) << "tab helper timing: call after eviction " << cold_ms << " ms, after another plugin ran (tab open) "
                               << warm_ms << " ms, repeat call " << same_ms << " ms";
    CHECK(warm_ms < cold_ms);

    // Closed tabs: back to normal eviction (one plain helper at a time).
    for (auto& view : views)
        view->close();
    run_probe(manager, "UiTab_Other", "OtherProbe");
    const std::string after_close = run_probe(manager, first, first + "Probe").result.message;
    CHECK(field(after_close, "pid") != pid[first]);
    CHECK(field(after_close, "runs") == "1");

    for (const std::string& key : tabs)
        manager.unload_plugin(key);
    manager.unload_plugin("UiTab_Other");
}

namespace {
// A plugin with a Script capability `cap` whose lifecycle listener appends each event's ctx.name
// to events.log in its storage folder (spoolman_filaments and edge_event_logger in the owner's run).
std::string listener_plugin_source(const std::string& name, const std::string& cap)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = ")PY" + name + R"PY("
# type = "script"
# ///
import os, orca

class Listen(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return ")PY" + cap + R"PY("
    def execute(self):
        return orca.ExecutionResult.success("pid=%d" % os.getpid())
    def on_lifecycle_event(self, event, ctx):
        with open(os.path.join(orca.host.plugin.storage(), "events.log"), "a", encoding="utf-8") as f:
            f.write(ctx.name + "\n")

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Listen)
)PY";
}

bool events_log_has(PluginManager& manager, const std::string& plugin_key, const std::string& name)
{
    std::ifstream in((boost::filesystem::path(manager.get_storage_dir(plugin_key)) / "events.log").string());
    std::string   line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line == name)
            return true;
    }
    return false;
}

std::uint64_t helper_switches() { return PluginHostClient::regrant_count() + PluginHostClient::spawn_count(); }

struct EventDeferReset
{
    ~EventDeferReset() { PluginHostClient::set_event_defer_ms_for_testing(1500); }
};
} // namespace

TEST_CASE("UI bridge: lifecycle events a page click causes wait until the clicks stop, then the tab helper gets its grants back",
          "[PluginUiBridge][PluginIpc][Python][spawn][slow][sandbox_e2e]")
{
    // Owner hand test 2026-12-04 (#1335): each preset write on the Preset Write Demo page fired
    // PresetSelected, so the next click queued behind a grant switch to spoolman_filaments, a helper
    // start for edge_event_logger and a switch back: two or three Windows grant sessions per click.
    // This plays that path: a page tab plugin, a listener and a lifecycle-only logger, one event per click.
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-ui-clickburst");
    write_plugin(data_dir_guard, "UiClick_Tab", parked_plugin_source("UiClick Tab", "ClickTabProbe"));
    write_plugin(data_dir_guard, "UiClick_Listen", listener_plugin_source("UiClick Listen", "ClickListenProbe"));
    write_plugin(data_dir_guard, "UiClick_Log", listener_plugin_source("UiClick Log", "ClickLogProbe"));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "UiClick_Tab", error));
    REQUIRE(load_and_wait(manager, "UiClick_Listen", error));
    REQUIRE(load_and_wait(manager, "UiClick_Log", error));
    PluginHostClient& client = PluginHostClient::instance();
    REQUIRE(client.wait_lifecycle_events_idle_for_testing(std::chrono::seconds(90)));

    // The tab plugin is pointed at a file in the listener's storage: it must never read it.
    {
        const boost::filesystem::path secret = boost::filesystem::path(manager.get_storage_dir("UiClick_Listen")) / "secret.txt";
        boost::filesystem::create_directories(secret.parent_path());
        std::ofstream secret_out(secret.string());
        secret_out << "listener only";
        secret_out.close();
        boost::filesystem::create_directories(manager.get_storage_dir("UiClick_Tab"));
        std::ofstream peer_out((boost::filesystem::path(manager.get_storage_dir("UiClick_Tab")) / "peer.txt").string());
        peer_out << secret.string();
    }
    ScopedPageView  view("UiClick_Tab");
    EventDeferReset defer_reset;
    auto click = [&](const std::string& name) {
        const ScriptCompletion c = run_probe(manager, "UiClick_Tab", "ClickTabProbe");
        if (!c.error.empty())
            BOOST_LOG_TRIVIAL(warning) << "sandbox_e2e probe click error=[" << c.error << "]";
        const std::string msg = c.result.message;
        LifecycleEventContext ctx;
        ctx.name = name;
        fire_lifecycle_event(LifecycleEvent::PresetSelected, ctx);
        return msg;
    };
    constexpr int k_clicks = 4;

    // Before: events go out as soon as they are posted, so every click after the first waits for
    // the listeners' helpers and then for its own grants to come back.
    PluginHostClient::set_event_defer_ms_for_testing(0);
    click("warm");
    REQUIRE(client.wait_lifecycle_events_idle_for_testing(std::chrono::seconds(90)));
    std::uint64_t before_switches = helper_switches();
    long long     before_ms       = 0;
    for (int i = 0; i < k_clicks; ++i)
        before_ms += timed_ms([&] { click("before-" + std::to_string(i)); });
    REQUIRE(client.wait_lifecycle_events_idle_for_testing(std::chrono::seconds(90)));
    before_switches = helper_switches() - before_switches;
    CHECK(before_switches >= std::uint64_t(2 * (k_clicks - 1)));

    // After: the events wait while the page is being clicked; no click pays a switch.
    PluginHostClient::set_event_defer_ms_for_testing(1500);
    click("settle"); // the tab plugin's grants back after the events above
    std::string   first_pid, first_write;
    std::uint64_t after_switches = helper_switches();
    long long     after_ms       = 0;
    for (int i = 0; i < k_clicks; ++i) {
        std::string msg;
        after_ms += timed_ms([&] { msg = click("after-" + std::to_string(i)); });
        INFO("click: " << msg);
        BOOST_LOG_TRIVIAL(warning) << "sandbox_e2e probe click " << i << ": " << msg;
        if (first_pid.empty()) {
            first_pid   = field(msg, "pid");
            first_write = field(msg, "write");
        }
        CHECK(field(msg, "pid") == first_pid);
        CHECK(field(msg, "sread") == "ok");
        CHECK(field(msg, "swrite").rfind("ok", 0) != 0);
        CHECK(field(msg, "peer").rfind("ok", 0) != 0);
        CHECK(field(msg, "peer") != "none");
    }
    CHECK(helper_switches() - after_switches == 0);
    CHECK(client.pending_lifecycle_events("UiClick_Listen") > 0);

    // Counted from here: the grants may be back before the checks below are done.
    const std::uint64_t after_events = PluginHostClient::regrant_count();
    // The events still all arrive, in one batch per plugin once the clicks stop...
    REQUIRE(client.wait_lifecycle_events_idle_for_testing(std::chrono::seconds(90)));
    for (int i = 0; i < k_clicks; ++i) {
        CHECK(events_log_has(manager, "UiClick_Listen", "after-" + std::to_string(i)));
        CHECK(events_log_has(manager, "UiClick_Log", "after-" + std::to_string(i)));
    }
    // ...and the tab helper then gets its grants back while idle, so the next click does not wait.
    const auto          deadline     = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (PluginHostClient::regrant_count() == after_events && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(PluginHostClient::regrant_count() > after_events);
    const std::uint64_t before_next = helper_switches();
    std::string         next_msg;
    const long long     next_ms = timed_ms([&] { next_msg = run_probe(manager, "UiClick_Tab", "ClickTabProbe").result.message; });
    CHECK(helper_switches() == before_next);
    CHECK(field(next_msg, "pid") == first_pid);
    CHECK(field(next_msg, "write") == first_write); // its folder grants are back

    BOOST_LOG_TRIVIAL(warning) << "click burst timing: " << k_clicks << " clicks with an event each, before " << before_ms << " ms ("
                               << before_switches << " helper switches), after " << after_ms << " ms (0 switches); click after the events ran "
                               << next_ms << " ms";
    view.close();
    manager.unload_plugin("UiClick_Tab");
    manager.unload_plugin("UiClick_Listen");
    manager.unload_plugin("UiClick_Log");
}

#ifdef _WIN32
namespace {
// Packaging re-check (docs/plugins/packaging.md): the same denials as the probes above, but through
// raw CreateFileW calls (ctypes), so EdgeSlicer's Python audit layer is not the one answering: what
// is checked here is the AppContainer itself. The test passes each target path in targets.txt.
std::string os_probe_plugin_source()
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "OS Probe"
# type = "script"
# ///
import os, sys, ctypes, orca
from ctypes import wintypes

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                            wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.GetModuleFileNameW.argtypes = [wintypes.HMODULE, wintypes.LPWSTR, wintypes.DWORD]
INVALID = ctypes.c_void_p(-1).value

def raw(path, write):
    if write:   # GENERIC_WRITE|DELETE, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE
        h = k32.CreateFileW(path, 0x40000000 | 0x00010000, 0, None, 2, 0x04000000, None)
    else:       # GENERIC_READ, OPEN_EXISTING
        h = k32.CreateFileW(path, 0x80000000, 1, None, 3, 0x80, None)
    if h is None or h == INVALID:
        return "err%d" % ctypes.get_last_error()
    k32.CloseHandle(h)
    return "ok"

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "OsProbe"
    def execute(self):
        buf = ctypes.create_unicode_buffer(1024)
        k32.GetModuleFileNameW(None, buf, 1024)
        out = ["exe=" + buf.value, "prefix=" + sys.prefix]
        with open(os.path.join(orca.host.plugin.storage(), "targets.txt"), encoding="utf-8") as f:
            for line in f.read().splitlines():
                name, mode, path = line.split("\t")
                out.append("%s=%s" % (name, raw(path, mode == "w")))
        return orca.ExecutionResult.success("|".join(s.replace("|", "/") for s in out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}
} // namespace

TEST_CASE("Packaging: the AppContainer itself denies install-tree writes, peer storage and the data folder",
          "[PluginUiBridge][PluginIpc][Python][spawn][sandbox_e2e][packaging]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-os-probe");
    write_plugin(data_dir_guard, "OsProbe_A", os_probe_plugin_source());
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "OsProbe_A", error));

    const fs::path helper_dir  = plugin_ipc::helper_path().parent_path();
    const fs::path python_home = PythonInterpreter::bundled_python_home();
    const fs::path own         = manager.get_storage_dir("OsProbe_A");
    const fs::path peer_dir    = data_dir_guard.plugins_dir() / "plugin_data" / "OsProbe_Peer";
    fs::create_directories(peer_dir);
    fs::create_directories(own);
    std::ofstream((peer_dir / "peer_secret.txt").string()) << "peer";
    std::ofstream((data_dir_guard.dir / "secret_probe.txt").string()) << "secret";
    {
        std::ofstream targets((own / "targets.txt").string(), std::ios::binary);
        auto add = [&](const char* name, const char* mode, const fs::path& p) { targets << name << '\t' << mode << '\t' << p.string() << '\n'; };
        add("own_write", "w", own / "own_probe.tmp");
        add("py_read", "r", python_home / "Lib" / "json" / "__init__.py");
        add("py_write", "w", python_home / "Lib" / "edge_os_probe.tmp");
        add("dll_write", "w", python_home / "DLLs" / "edge_os_probe.tmp");
        add("root_write", "w", helper_dir / "edge_os_probe.tmp");
        add("peer_read", "r", peer_dir / "peer_secret.txt");
        add("data_read", "r", data_dir_guard.dir / "secret_probe.txt");
    }
    const ScriptCompletion c = run_probe(manager, "OsProbe_A", "OsProbe");
    BOOST_LOG_TRIVIAL(warning) << "packaging os probe: helper_dir=" << helper_dir.string() << " python_home=" << python_home.string()
                               << " error=[" << c.error << "] message=[" << c.result.message << "]";
    const std::string m = c.result.message;
    INFO("message: " << m << " error: " << c.error);
    REQUIRE_FALSE(field(m, "exe").empty());
    CHECK(field(m, "own_write") == "ok");
    CHECK(field(m, "py_read") == "ok");
    CHECK(field(m, "py_write") == "err5");   // ERROR_ACCESS_DENIED from the OS
    CHECK(field(m, "dll_write") == "err5");
    CHECK(field(m, "root_write") == "err5");
    CHECK(field(m, "peer_read") == "err5");
    CHECK(field(m, "data_read") == "err5");
    manager.unload_plugin("OsProbe_A");
}
#endif
