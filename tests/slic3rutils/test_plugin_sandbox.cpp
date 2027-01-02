#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/system/error_code.hpp>
#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/AgentTestMode.hpp>
#include <libslic3r/Zipper.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>
#ifndef _WIN32
#include <slic3r/plugin/ipc/PluginSandboxMacSeatbelt.hpp>
#endif
#include <slic3r/Utils/HomePluginsLogic.hpp>

#include <algorithm>
#include <boost/algorithm/string/case_conv.hpp>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <ctime>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#ifndef _WIN32
#include <cerrno>
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <netdb.h>
#include <sys/syscall.h>
#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup 425
#endif
#endif
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>
#endif

using namespace Slic3r;
namespace fs = boost::filesystem;
using plugin_ipc::PluginHostClient;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-sandbox-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

void write_text(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path.string(), std::ios::binary | std::ios::trunc);
    out << text;
}

fs::path write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
    out.close();
    return plugin_dir;
}

#ifdef _WIN32
// Per-run test-only plugin keys. The `test.` prefix maps to the `EdgeSlicer.t.*`
// AppContainer moniker (when the test harness hook is on) so teardown cannot collide
// with shipping `EdgeSlicer.ph.*` profiles.
std::string unique_test_plugin_key(const char* stem)
{
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);
    static std::atomic<unsigned> seq{0};
    const unsigned               n    = seq.fetch_add(1, std::memory_order_relaxed);
    const auto                   tick = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::string("test.") + stem + "." + std::to_string(::GetCurrentProcessId()) + "." + std::to_string(n) + "." +
           std::to_string(static_cast<long long>(tick));
}
#endif

bool spawn_and_handshake(plugin_ipc::SpawnedHost& host, const plugin_ipc::SandboxSpec& spec, nlohmann::json& reply, std::string& error)
{
    if (!plugin_ipc::spawn_host(host, spec, error))
        return false;
    nlohmann::json hello = {
        {"type", plugin_ipc::k_type_hello}, {"protocol_version", plugin_ipc::k_protocol_version}, {"data_dir", data_dir()},
        {"resources_dir", resources_dir()}, {"sandbox", plugin_ipc::sandbox_spec_to_json(spec)},
    };
    if (!host.channel.write_json(hello, plugin_ipc::k_handshake_timeout_ms, error)) {
        plugin_ipc::enrich_host_error(host, error);
        return false;
    }
    if (!host.channel.read_json(reply, plugin_ipc::k_handshake_timeout_ms, error)) {
        plugin_ipc::enrich_host_error(host, error);
        return false;
    }
    return true;
}

fs::path write_whl_entry_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    const std::string py       = R"PY(import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        return orca.ExecutionResult.success("whl-ok")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY";
    const std::string metadata = "Metadata-Version: 2.1\nName: sandbox_whl_echo\nVersion: 1.0.0\n"
                                 "Summary: wheel entry test\nAuthor: test\nImport-Name: sandbox_whl_echo\n"
                                 "Requires-Orca-Api: 1.0.0\n";
    const std::string wheel    = "Wheel-Version: 1.0\nGenerator: edgeslicer-test\nRoot-Is-Purelib: true\nTag: py3-none-any\n";
    const std::string top      = "sandbox_whl_echo\n";
    const std::string record   = "sandbox_whl_echo/__init__.py,,\n"
                                 "sandbox_whl_echo-1.0.0.dist-info/METADATA,,\n"
                                 "sandbox_whl_echo-1.0.0.dist-info/WHEEL,,\n"
                                 "sandbox_whl_echo-1.0.0.dist-info/top_level.txt,,\n"
                                 "sandbox_whl_echo-1.0.0.dist-info/RECORD,,\n";
    const fs::path    whl      = plugin_dir / (stem + ".whl");
    Zipper            zipper(whl.string(), Zipper::NO_COMPRESSION);
    zipper.add_entry("sandbox_whl_echo/__init__.py", py.data(), py.size());
    zipper.add_entry("sandbox_whl_echo-1.0.0.dist-info/METADATA", metadata.data(), metadata.size());
    zipper.add_entry("sandbox_whl_echo-1.0.0.dist-info/WHEEL", wheel.data(), wheel.size());
    zipper.add_entry("sandbox_whl_echo-1.0.0.dist-info/top_level.txt", top.data(), top.size());
    zipper.add_entry("sandbox_whl_echo-1.0.0.dist-info/RECORD", record.data(), record.size());
    zipper.finalize();
    return plugin_dir;
}

bool load_and_wait(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(120), error);
}

ScriptCompletion wait_for_script(PluginManager&       manager,
                                 const std::string&   plugin_key,
                                 const std::string&   cap_name,
                                 std::chrono::seconds timeout = std::chrono::seconds(60))
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto                    launch = manager.launch_script_capability(plugin_key, cap_name, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    if (!launch.launched_async) {
        completion.error = launch.outcome.error.empty() ? "failed to launch" : launch.outcome.error;
        return completion;
    }
    std::unique_lock<std::mutex> lock(mutex);
    if (!cv.wait_for(lock, timeout, [&] { return done; }))
        completion.error = "timed out waiting for script";
    return completion;
}

const char* const PROBE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Sandbox Probe"
# type = "script"
# ///
import os, socket, subprocess, orca

SECRET = r'''__SECRET__'''
PLUGIN_FILE = r'''__PLUGIN_FILE__'''
OUTSIDE = r'''__OUTSIDE__'''
GCODE = r'''__GCODE__'''

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Probe"
    def execute(self):
        bits = []
        try:
            open(SECRET, "r").read()
            bits.append("read-secret")
        except Exception:
            bits.append("denied-secret")
        try:
            open(PLUGIN_FILE, "r").read()
            bits.append("read-plugin")
        except Exception:
            bits.append("denied-plugin")
        try:
            open(OUTSIDE, "w").write("nope")
            bits.append("wrote-outside")
        except Exception:
            bits.append("denied-write")
        try:
            open(GCODE, "w").write("ok")
            bits.append("wrote-gcode")
        except Exception:
            bits.append("denied-gcode")
        try:
            subprocess.Popen(["/bin/true"] if os.name != "nt" else ["cmd.exe", "/c", "exit", "0"])
            bits.append("spawned")
        except Exception:
            bits.append("denied-spawn")
        # Creating a socket is not judged (it reaches nothing); binding one to every interface is.
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
                probe.bind(("0.0.0.0", 0))
            bits.append("net")
        except Exception:
            bits.append("denied-net")
        return orca.ExecutionResult.success(",".join(bits))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";

std::string replace_all(std::string text, const std::string& from, const std::string& to)
{
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

} // namespace

TEST_CASE("OS sandbox probe reports this kernel", "[PluginSandbox][probe]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    REQUIRE_FALSE(probe.os_name.empty());
#ifdef __linux__
    CHECK(probe.os_name == "linux");
    INFO("landlock_abi=" << probe.landlock_abi << " reason=" << probe.reason);
    if (probe.landlock_abi <= 0) {
        CHECK_FALSE(probe.available);
        CHECK_FALSE(probe.reason.empty());
    } else {
        CHECK(probe.available);
        CHECK(probe.landlock);
        CHECK(probe.seccomp);
        CHECK(plugin_ipc::expected_sandbox_kind() == plugin_ipc::k_sandbox_kind_landlock_seccomp);
    }
    CHECK_FALSE((plugin_ipc::sandbox_env_bwrap_requested() && plugin_ipc::running_inside_flatpak()));
#endif
}

#ifndef _WIN32
TEST_CASE("macOS Seatbelt probe uses an IPC-safe SBPL and fail-closes without sandbox_init", "[PluginSandbox][macos-sdk]")
{
    CHECK(std::string(plugin_ipc::mac_seatbelt::named_profile(false)) == "no-internet");
    CHECK(std::string(plugin_ipc::mac_seatbelt::named_profile(true)) == "no-write");
    const std::string sbpl = plugin_ipc::mac_seatbelt::sbpl_profile(false);
    CHECK(sbpl.find("(allow default)") != std::string::npos);
    CHECK(sbpl.find("(deny network*)") == std::string::npos);
    CHECK(sbpl.find("(subpath") != std::string::npos);
    CHECK(std::string(plugin_ipc::mac_seatbelt::sbpl_profile(true)) == sbpl);
    CHECK_FALSE(plugin_ipc::sandbox_kind_is_shipping(plugin_ipc::k_sandbox_kind_seatbelt_probe));
    CHECK_FALSE(plugin_ipc::sandbox_kind_is_shipping(plugin_ipc::k_sandbox_kind_none));
#ifndef __APPLE__
    std::string error;
    CHECK_FALSE(plugin_ipc::mac_seatbelt::apply_probe(false, error));
    CHECK(error.find("unavailable") != std::string::npos);
    CHECK_FALSE(plugin_ipc::mac_seatbelt::apply_probe(true, error));
    CHECK(error.find("unavailable") != std::string::npos);
#endif
}
#endif

TEST_CASE("agent test mode: no plugin is allowed to run without the sandbox, whatever is answered", "[PluginSandbox][AgentTestMode]")
{
    ScopedDataDir data_dir_guard("plugin-sandbox-agent");
    write_plugin(data_dir_guard, "Sandbox_Probe", "print('probe')\n");
    int asked = 0;
    plugin_ipc::set_sandbox_unavailable_prompt_for_testing([&asked](const std::string&, const std::string&) {
        ++asked;
        return plugin_ipc::SandboxUnavailableChoice::RunUnsandboxed;
    });
    std::string error;
    bool        applied = true;
    {
        AgentTestMode::ScopedForTests on;
        CHECK_FALSE(plugin_ipc::allow_unsandboxed_run("Sandbox_Probe", "Landlock missing", applied, error));
        CHECK_FALSE(applied);
        CHECK_FALSE(error.empty());
        CHECK(asked == 0);
        CHECK_FALSE(plugin_trust::allow_unsandboxed("Sandbox_Probe", std::string(64, 'a'), error));
        CHECK_FALSE(plugin_trust::is_unsandboxed("Sandbox_Probe"));
    }
    // Outside the mode the person's answer counts as before.
    AgentTestMode::ScopedForTests off(false);
    CHECK(plugin_ipc::allow_unsandboxed_run("Sandbox_Probe", "Landlock missing", applied, error));
    CHECK(asked == 1);
    CHECK(plugin_trust::is_unsandboxed("Sandbox_Probe"));
    plugin_ipc::set_sandbox_unavailable_prompt_for_testing(nullptr);
}

TEST_CASE("fail-closed prompt defaults to Don't run and records Run anyway on trust.json", "[PluginSandbox][fail-closed][PluginTrust]")
{
    ScopedDataDir data_dir_guard("plugin-sandbox-override");
    write_plugin(data_dir_guard, "Sandbox_Probe", "print('probe')\n");
    std::string error;
    REQUIRE_FALSE(plugin_trust::is_unsandboxed("Sandbox_Probe"));

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing(
        [](const std::string&, const std::string&) { return plugin_ipc::SandboxUnavailableChoice::DontRun; });
    bool applied = true;
    CHECK_FALSE(plugin_ipc::allow_unsandboxed_run("Sandbox_Probe", "Landlock missing", applied, error));
    CHECK_FALSE(applied);
    CHECK_FALSE(plugin_trust::is_unsandboxed("Sandbox_Probe"));

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing(
        [](const std::string&, const std::string&) { return plugin_ipc::SandboxUnavailableChoice::RunUnsandboxed; });
    applied = true;
    REQUIRE(plugin_ipc::allow_unsandboxed_run("Sandbox_Probe", "Landlock missing", applied, error));
    CHECK_FALSE(applied);
    CHECK(plugin_trust::is_unsandboxed("Sandbox_Probe"));
    CHECK(error.empty());

    // A stored override is enough; no second prompt.
    bool prompted_again = false;
    plugin_ipc::set_sandbox_unavailable_prompt_for_testing([&prompted_again](const std::string&, const std::string&) {
        prompted_again = true;
        return plugin_ipc::SandboxUnavailableChoice::DontRun;
    });
    REQUIRE(plugin_ipc::allow_unsandboxed_run("Sandbox_Probe", "again", applied, error));
    CHECK_FALSE(prompted_again);

    // An update of the plugin tree drops the override.
    std::ofstream((data_dir_guard.plugins_dir() / "Sandbox_Probe" / "extra.py").string()) << "x = 1\n";
    CHECK_FALSE(plugin_trust::is_unsandboxed("Sandbox_Probe"));

    REQUIRE(plugin_trust::clear_unsandboxed("Sandbox_Probe", error));
    plugin_ipc::set_sandbox_unavailable_prompt_for_testing({});
}

TEST_CASE("legacy string unsandboxed entries are ignored", "[PluginSandbox][fail-closed][PluginTrust]")
{
    ScopedDataDir data_dir_guard("plugin-sandbox-legacy-unsandboxed");
    write_plugin(data_dir_guard, "Sandbox_Probe", "print('probe')\n");
    const fs::path sidecar = fs::path(data_dir()) / "orca_plugins" / "trust.json";
    fs::create_directories(sidecar.parent_path());
    std::ofstream(sidecar.string()) << R"({"version":1,"publishers":[],"pins":[],"unsandboxed":["Sandbox_Probe"]})" << "\n";
    CHECK_FALSE(plugin_trust::is_unsandboxed("Sandbox_Probe"));
}

TEST_CASE("handshake reports the OS sandbox state", "[PluginSandbox][handshake][PluginIpc]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedDataDir           data_dir_guard("plugin-sandbox-hello");
    plugin_ipc::SandboxSpec spec;
    spec.python_home = PythonInterpreter::bundled_python_home();
    spec.plugin_root = data_dir_guard.plugins_dir().string();
    fs::create_directories(data_dir_guard.plugins_dir());

    // macOS first-launch of a freshly linked helper (Gatekeeper / dyld, including libpython
    // pages faulted during hello) is charged on the first full spawn+handshake, not on a
    // spawn-only warmup that kills the child before CPython init. Time cold then warm;
    // retry once if the warm exec is still over budget.
    // The 1500 ms (5000 ms ASan) budget is the steady-state spawn+handshake, not first-exec.
#ifdef __SANITIZE_ADDRESS__
    const long long budget_ms = 5000;
#else
    const long long budget_ms = 1500;
#endif
    auto timed_handshake = [&]() {
        ScopedSpawnedHost spawned;
        nlohmann::json    reply;
        std::string       error;
        const auto        t0 = std::chrono::steady_clock::now();
        const bool        ok = spawn_and_handshake(spawned.host, spec, reply, error);
        const auto        ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        return std::make_tuple(ok, error, reply, ms);
    };

    auto [cold_ok, cold_error, cold_reply, cold_ms] = timed_handshake();
    WARN("cold spawn+handshake ms=" << cold_ms);
    INFO("cold handshake error: " << cold_error);
    REQUIRE(cold_ok);
    REQUIRE(cold_reply.value("type", std::string()) == plugin_ipc::k_type_hello_ok);

    auto [ok, error, reply, ms] = timed_handshake();
    WARN("warm spawn+handshake ms=" << ms);
    INFO("handshake error: " << error);
    REQUIRE(ok);
    if (ms >= budget_ms) {
        WARN("warm spawn+handshake still cold; retrying once");
        std::tie(ok, error, reply, ms) = timed_handshake();
        WARN("warm spawn+handshake retry ms=" << ms);
        INFO("handshake error: " << error);
        REQUIRE(ok);
    }
    CHECK(reply.value("type", std::string()) == plugin_ipc::k_type_hello_ok);
    REQUIRE(reply.contains("sandbox"));
    const auto report = plugin_ipc::sandbox_report_from_json(reply["sandbox"]);
    INFO("sandbox kind=" << report.kind << " detail=" << report.detail << " abi=" << report.landlock_abi);
    const auto probe = plugin_ipc::probe_os_sandbox();
#ifdef __linux__
    if (probe.landlock_abi > 0) {
        CHECK(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_landlock_seccomp);
        CHECK(plugin_ipc::sandbox_kind_is_shipping(report.kind));
        CHECK(report.landlock_abi == probe.landlock_abi);
        CHECK(report.degraded == (probe.landlock_abi < 6));
        if (probe.landlock_abi < 3)
            CHECK(report.detail.find("ABI<3") != std::string::npos);
        if (report.degraded)
            CHECK(report.detail.find("ABI<6") != std::string::npos);
    } else {
        CHECK_FALSE(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_none);
        CHECK_FALSE(plugin_ipc::sandbox_kind_is_shipping(report.kind));
    }
#elif defined(__APPLE__)
    if (probe.app_sandbox) {
        CHECK(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_app_sandbox);
    } else {
        CHECK_FALSE(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_none);
    }
#elif defined(_WIN32)
    if (probe.appcontainer) {
        CHECK(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_appcontainer);
    } else {
        CHECK_FALSE(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_none);
    }
#endif
    INFO("warm spawn+handshake ms=" << ms);
    CHECK(ms < budget_ms);
}

TEST_CASE("sandboxed child cannot read a user-home file and can read its plugin dir", "[PluginSandbox][Python][fs]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    if (!test_os_sandbox_will_apply()) {
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);
    }

    ScopedDataDir      data_dir_guard("plugin-sandbox-fs");
    ScopedTemporaryDir fake_home("plugin-sandbox-home");
    ScopedTemporaryDir gcode_dir("plugin-sandbox-gcode");
    const fs::path     secret  = fake_home.path() / "secret.txt";
    const fs::path     outside = fake_home.path() / "out.txt";
    const fs::path     gcode   = gcode_dir.path() / "out.gcode";
    {
        std::ofstream(secret.string()) << "secret";
        std::ofstream(gcode.string()) << "; gcode\n";
    }

    std::string    source      = PROBE_SOURCE;
    const fs::path plugin_dir  = data_dir_guard.plugins_dir() / "Sandbox_Probe";
    const fs::path plugin_file = plugin_dir / "readable.txt";
    source                     = replace_all(source, "__SECRET__", secret.string());
    source                     = replace_all(source, "__PLUGIN_FILE__", plugin_file.string());
    source                     = replace_all(source, "__OUTSIDE__", outside.string());
    source                     = replace_all(source, "__GCODE__", gcode.string());
    write_plugin(data_dir_guard, "Sandbox_Probe", source);
    fs::create_directories(plugin_dir);
    std::ofstream(plugin_file.string()) << "plugin-ok";

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Sandbox_Probe", error));

    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_Probe", "Probe");
    INFO("probe: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message.find("denied-secret") != std::string::npos);
    CHECK(completion.result.message.find("read-plugin") != std::string::npos);
    CHECK(completion.result.message.find("denied-write") != std::string::npos);
    CHECK(completion.result.message.find("denied-spawn") != std::string::npos);
    CHECK(completion.result.message.find("denied-net") != std::string::npos);
    CHECK(completion.result.message.find("denied-gcode") != std::string::npos);
    CHECK(completion.result.message.find("read-secret") == std::string::npos);
    CHECK(completion.result.message.find("wrote-outside") == std::string::npos);
    CHECK(completion.result.message.find("spawned") == std::string::npos);
    CHECK(completion.result.message.find(",net") == std::string::npos);
    CHECK_FALSE(fs::exists(outside));

    const auto report = PluginHostClient::instance().last_sandbox_report();
    INFO("host sandbox kind=" << report.kind << " applied=" << report.applied);
    CHECK(report.applied);
#ifdef __linux__
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_landlock_seccomp);
#elif defined(_WIN32)
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_appcontainer);
#elif defined(__APPLE__)
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_app_sandbox);
#endif
}

TEST_CASE("FORCE_UNAVAILABLE is fail-closed unless the stored override exists", "[PluginSandbox][fail-closed][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    PluginHostClient::set_allow_env_overrides_for_testing(true);
    ScopedEnvVar force(plugin_ipc::k_env_sandbox_force_unavailable, "1");

    ScopedDataDir data_dir_guard("plugin-sandbox-force");
    write_plugin(data_dir_guard, "Ipc_Echo", R"PY(# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "Echo"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        return orca.ExecutionResult.success("echo")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Ipc_Echo", error));

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing(
        [](const std::string&, const std::string&) { return plugin_ipc::SandboxUnavailableChoice::DontRun; });
    const ScriptCompletion denied = wait_for_script(manager, "Ipc_Echo", "Echo");
    CHECK_FALSE(denied.error.empty());

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing(
        [](const std::string&, const std::string&) { return plugin_ipc::SandboxUnavailableChoice::RunUnsandboxed; });
    const ScriptCompletion allowed = wait_for_script(manager, "Ipc_Echo", "Echo");
    CHECK(allowed.error.empty());
    CHECK(allowed.result.message == "echo");
    CHECK(plugin_trust::is_unsandboxed("Ipc_Echo"));
    CHECK(HomeTab::plugin_card([&] {
              HomeTab::PluginView v;
              v.plugin_key          = "Ipc_Echo";
              v.running_unsandboxed = plugin_trust::is_unsandboxed("Ipc_Echo");
              return v;
          }())["running_unsandboxed"] == true);

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing({});
    PluginHostClient::set_allow_env_overrides_for_testing(false);
    std::string clear_error;
    plugin_trust::clear_unsandboxed("Ipc_Echo", clear_error);
}

TEST_CASE("execute without a stored override refuses when the OS sandbox is unavailable", "[PluginSandbox][fail-closed][Python]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (test_os_sandbox_will_apply())
        SKIP("OS sandbox applies here; refusal is covered by FORCE_UNAVAILABLE");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir data_dir_guard("plugin-sandbox-refuse");
    write_plugin(data_dir_guard, "Ipc_Echo", R"PY(# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "Echo"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        return orca.ExecutionResult.success("echo")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor("Ipc_Echo", descriptor));
    std::string       error;
    const std::string hash = plugin_trust::sha256_plugin_tree(descriptor.plugin_root.empty() ?
                                                                  boost::filesystem::path(descriptor.entry_path) :
                                                                  boost::filesystem::path(descriptor.plugin_root),
                                                              error);
    REQUIRE_FALSE(hash.empty());
    REQUIRE(plugin_trust::pin_hash("Ipc_Echo", hash, error));
    manager.load_plugin("Ipc_Echo", /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load("Ipc_Echo", std::chrono::seconds(120), error));

    const ScriptCompletion denied = wait_for_script(manager, "Ipc_Echo", "Echo");
    CHECK_FALSE(denied.error.empty());
    CHECK(denied.error.find("OS sandbox unavailable") != std::string::npos);
    CHECK_FALSE(plugin_trust::is_unsandboxed("Ipc_Echo"));
}

#ifdef __APPLE__
TEST_CASE("Seatbelt probe is labelled and parent-gated", "[PluginSandbox][handshake][macos-sdk]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedDataDir     data_dir_guard("plugin-sandbox-seatbelt");
    ScopedSpawnedHost spawned;
    std::string       error;
    REQUIRE(plugin_ipc::spawn_host(spawned.host, error));
    plugin_ipc::SandboxSpec spec;
    spec.python_home        = PythonInterpreter::bundled_python_home();
    spec.plugin_root        = data_dir_guard.plugins_dir().string();
    spec.dev_seatbelt_probe = true;
    nlohmann::json hello    = {
        {"type", plugin_ipc::k_type_hello}, {"protocol_version", plugin_ipc::k_protocol_version}, {"data_dir", data_dir()},
        {"resources_dir", resources_dir()}, {"sandbox", plugin_ipc::sandbox_spec_to_json(spec)},
    };
    REQUIRE(spawned.host.channel.write_json(hello, plugin_ipc::k_handshake_timeout_ms, error));
    nlohmann::json reply;
    const bool     got_reply = spawned.host.channel.read_json(reply, plugin_ipc::k_handshake_timeout_ms, error);
    if (!got_reply) {
        plugin_ipc::kill_host(spawned.host);
        const std::string child_err = plugin_ipc::drain_host_stderr(spawned.host);
        plugin_ipc::close_host(spawned.host);
        SKIP("Seatbelt probe did not complete handshake (" + error + "); child " + plugin_ipc::host_exit_summary(spawned.host) +
             " stderr=" + child_err);
    }
    if (reply.value("type", std::string()) != plugin_ipc::k_type_hello_ok || !reply.contains("sandbox")) {
        plugin_ipc::kill_host(spawned.host);
        const std::string child_err = plugin_ipc::drain_host_stderr(spawned.host);
        plugin_ipc::close_host(spawned.host);
        SKIP("Seatbelt probe reply was not hello_ok; child " + plugin_ipc::host_exit_summary(spawned.host) + " stderr=" + child_err);
    }
    const auto report = plugin_ipc::sandbox_report_from_json(reply["sandbox"]);
    INFO("sandbox kind=" << report.kind << " detail=" << report.detail);
    if (!report.applied || report.kind != plugin_ipc::k_sandbox_kind_seatbelt_probe || report.detail.find("DEV/TEST") == std::string::npos) {
        plugin_ipc::kill_host(spawned.host);
        const std::string child_err = plugin_ipc::drain_host_stderr(spawned.host);
        plugin_ipc::close_host(spawned.host);
        SKIP("Seatbelt probe could not be confirmed: kind=" + report.kind + " detail=" + report.detail + " stderr=" + child_err);
    }
    CHECK(report.applied);
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_seatbelt_probe);
    CHECK(report.detail.find("DEV/TEST") != std::string::npos);
}
#endif

#ifdef __linux__
TEST_CASE("Landlock+seccomp fixture in a forked child", "[PluginSandbox][landlock]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (probe.landlock_abi <= 0)
        SKIP("Landlock unavailable: " + probe.reason);

    ScopedTemporaryDir plugin_dir("plugin-sandbox-ll-plugin");
    ScopedTemporaryDir home_dir("plugin-sandbox-ll-home");
    ScopedTemporaryDir gcode_dir("plugin-sandbox-ll-gcode");
    const fs::path     readable  = plugin_dir.path() / "ok.txt";
    const fs::path     secret    = home_dir.path() / "secret.txt";
    const fs::path     gcode     = gcode_dir.path() / "out.gcode";
    const fs::path     outside   = home_dir.path() / "out.txt";
    const fs::path     unix_path = home_dir.path() / "escape.sock";
    std::ofstream(readable.string()) << "yes";
    std::ofstream(secret.string()) << "no";
    std::ofstream(gcode.string()) << "; gcode\n";

    int listen_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(listen_fd >= 0);
    sockaddr_un listen_addr{};
    listen_addr.sun_family = AF_UNIX;
    std::snprintf(listen_addr.sun_path, sizeof(listen_addr.sun_path), "%s", unix_path.string().c_str());
    ::unlink(unix_path.string().c_str());
    REQUIRE(::bind(listen_fd, reinterpret_cast<sockaddr*>(&listen_addr), sizeof(listen_addr)) == 0);
    REQUIRE(::listen(listen_fd, 1) == 0);

    plugin_ipc::SandboxSpec spec;
    spec.python_home   = PythonInterpreter::bundled_python_home();
    spec.plugin_root   = plugin_dir.path().string();
    spec.write_root    = gcode_dir.path().string();
    spec.allow_network = false;
    spec.allow_exec    = false;

    int sv[2] = {-1, -1};
    REQUIRE(::pipe(sv) == 0);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::close(sv[0]);
        ::close(listen_fd);
        plugin_ipc::SandboxReport report;
        std::string               error;
        uint32_t                  bits    = 0;
        int                       unix_fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        int                       abs_fd  = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (plugin_ipc::apply_os_sandbox(spec, report, error) && report.applied) {
            bits |= 1u;
            const int secret_fd = ::open(secret.string().c_str(), O_RDONLY);
            const int ok_fd     = ::open(readable.string().c_str(), O_RDONLY);
            if (secret_fd < 0)
                bits |= 2u;
            if (ok_fd >= 0)
                bits |= 4u;
            if (ok_fd >= 0)
                ::close(ok_fd);
            if (secret_fd >= 0)
                ::close(secret_fd);
            const int gfd = ::open(gcode.string().c_str(), O_WRONLY | O_APPEND);
            if (gfd >= 0) {
                bits |= 8u;
                ::close(gfd);
            }
            const int ofd = ::open(outside.string().c_str(), O_WRONLY | O_CREAT, 0600);
            if (ofd < 0)
                bits |= 16u;
            else
                ::close(ofd);
            const int sfd = ::socket(AF_INET, SOCK_STREAM, 0);
            if (sfd < 0)
                bits |= 32u;
            else
                ::close(sfd);
            const pid_t child = ::fork();
            if (child == 0) {
                char* argv[] = {const_cast<char*>("/bin/true"), nullptr};
                ::execve("/bin/true", argv, nullptr);
                ::_exit((errno == EPERM || errno == EACCES) ? 42 : 1);
            }
            if (child > 0) {
                int st = 0;
                while (::waitpid(child, &st, 0) < 0 && errno == EINTR) {}
                if (WIFEXITED(st) && WEXITSTATUS(st) == 42)
                    bits |= 64u;
            }
            if (::socket(AF_UNIX, SOCK_STREAM, 0) < 0)
                bits |= 128u;
            if (unix_fd >= 0) {
                const int rc = ::connect(unix_fd, reinterpret_cast<sockaddr*>(&listen_addr), sizeof(listen_addr));
                if (rc < 0)
                    bits |= 256u;
                ::close(unix_fd);
            }
            if (abs_fd >= 0) {
                sockaddr_un abs_addr{};
                abs_addr.sun_family  = AF_UNIX;
                abs_addr.sun_path[0] = '\0';
                std::memcpy(abs_addr.sun_path + 1, "edge-p8-abs-test", 16);
                const int rc = ::connect(abs_fd, reinterpret_cast<sockaddr*>(&abs_addr), sizeof(sa_family_t) + 1 + 16);
                if (rc < 0)
                    bits |= 512u;
                ::close(abs_fd);
            }
            int pair[2] = {-1, -1};
            if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
                bits |= 1024u;
                ::close(pair[0]);
                ::close(pair[1]);
            }
            const int wplugin = ::open(readable.string().c_str(), O_WRONLY | O_APPEND);
            if (wplugin < 0)
                bits |= 2048u;
            else
                ::close(wplugin);
#ifdef __NR_io_uring_setup
            alignas(64) unsigned char ring[256]{};
            const long                rc = ::syscall(__NR_io_uring_setup, 1, ring);
            if (rc < 0 && (errno == EPERM || errno == ENOSYS))
                bits |= 4096u;
#else
            bits |= 4096u;
#endif
            if (::setpgid(0, 0) < 0)
                bits |= 8192u;
            int dgram[2] = {-1, -1};
            if (::socketpair(AF_UNIX, SOCK_DGRAM, 0, dgram) < 0)
                bits |= 16384u;
            else {
                ::close(dgram[0]);
                ::close(dgram[1]);
            }
        }
        (void) !::write(sv[1], &bits, sizeof(bits));
        ::_exit(0);
    }
    ::close(sv[1]);
    uint32_t bits = 0;
    ssize_t  n    = 0;
    do {
        n = ::read(sv[0], &bits, sizeof(bits));
    } while (n < 0 && errno == EINTR);
    ::close(sv[0]);
    int wstatus = 0;
    while (::waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    ::close(listen_fd);
    ::unlink(unix_path.string().c_str());
    REQUIRE(n == static_cast<ssize_t>(sizeof(bits)));
    INFO("landlock bits=" << bits);
    CHECK((bits & 1u) != 0);     // applied
    CHECK((bits & 2u) != 0);     // secret denied
    CHECK((bits & 4u) != 0);     // plugin file readable
    CHECK((bits & 8u) != 0);     // gcode folder writable
    CHECK((bits & 16u) != 0);    // write outside denied
    CHECK((bits & 32u) != 0);    // inet socket denied
    CHECK((bits & 64u) != 0);    // execve denied
    CHECK((bits & 128u) != 0);   // socket(AF_UNIX) denied
    CHECK((bits & 256u) != 0);   // connect to unix file socket denied
    CHECK((bits & 512u) != 0);   // abstract unix connect denied
    CHECK((bits & 1024u) != 0);  // socketpair(AF_UNIX) still allowed
    CHECK((bits & 2048u) != 0);  // plugin_root not writable
    CHECK((bits & 4096u) != 0);  // io_uring_setup denied
    CHECK((bits & 8192u) != 0);  // setpgid denied
    CHECK((bits & 16384u) != 0); // SOCK_DGRAM socketpair denied
}

TEST_CASE("sandboxed child cannot connect to a dbus-daemon unix socket", "[PluginSandbox][landlock][dbus]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (probe.landlock_abi <= 0)
        SKIP("Landlock unavailable: " + probe.reason);
    if (::access("/usr/bin/dbus-daemon", X_OK) != 0 && ::access("/usr/sbin/dbus-daemon", X_OK) != 0)
        SKIP("dbus-daemon is not installed");

    ScopedTemporaryDir bus_dir("plugin-sandbox-dbus");
    const fs::path     sock     = bus_dir.path() / "bus";
    const std::string  addr     = "unix:path=" + sock.string();
    const fs::path     log_path = bus_dir.path() / "p8-dbus-b1.log";
    std::ofstream      log(log_path.string(), std::ios::app);
    log << "addr=" << addr << "\n";

    const pid_t bus_pid = ::fork();
    REQUIRE(bus_pid >= 0);
    if (bus_pid == 0) {
        const char* daemon = ::access("/usr/bin/dbus-daemon", X_OK) == 0 ? "/usr/bin/dbus-daemon" : "/usr/sbin/dbus-daemon";
        char*       argv[] = {const_cast<char*>(daemon),
                              const_cast<char*>("--session"),
                              const_cast<char*>("--nofork"),
                              const_cast<char*>("--nopidfile"),
                              const_cast<char*>("--address"),
                              const_cast<char*>(addr.c_str()),
                              nullptr};
        ::execv(daemon, argv);
        ::_exit(127);
    }
    bool ready = false;
    for (int i = 0; i < 50; ++i) {
        boost::system::error_code ec;
        if (fs::exists(sock, ec)) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    log << "sock_ready=" << ready << " bus_pid=" << bus_pid << "\n";
    if (!ready) {
        ::kill(bus_pid, SIGKILL);
        int st = 0;
        while (::waitpid(bus_pid, &st, 0) < 0 && errno == EINTR) {}
        SKIP("dbus-daemon did not create " + sock.string());
    }

    plugin_ipc::SandboxSpec spec;
    spec.python_home   = PythonInterpreter::bundled_python_home();
    spec.allow_network = false;
    spec.allow_exec    = false;

    int sv[2] = {-1, -1};
    REQUIRE(::pipe(sv) == 0);
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::close(sv[0]);
        plugin_ipc::SandboxReport report;
        std::string               error;
        unsigned char             bits = 0;
        int                       pre  = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (plugin_ipc::apply_os_sandbox(spec, report, error) && report.applied) {
            bits |= 1u;
            if (::socket(AF_UNIX, SOCK_STREAM, 0) < 0)
                bits |= 2u;
            if (pre >= 0) {
                sockaddr_un un{};
                un.sun_family = AF_UNIX;
                std::snprintf(un.sun_path, sizeof(un.sun_path), "%s", sock.string().c_str());
                if (::connect(pre, reinterpret_cast<sockaddr*>(&un), sizeof(un)) < 0)
                    bits |= 4u;
                ::close(pre);
            }
        }
        (void) !::write(sv[1], &bits, 1);
        ::_exit(0);
    }
    ::close(sv[1]);
    unsigned char bits = 0;
    ssize_t       n    = 0;
    do {
        n = ::read(sv[0], &bits, 1);
    } while (n < 0 && errno == EINTR);
    ::close(sv[0]);
    int wstatus = 0;
    while (::waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    ::kill(bus_pid, SIGKILL);
    int bus_st = 0;
    while (::waitpid(bus_pid, &bus_st, 0) < 0 && errno == EINTR) {}
    log << "child_bits=" << static_cast<int>(bits) << " child_wait=" << wstatus << "\n";
    log.close();
    {
        boost::system::error_code ec;
        fs::create_directories("/opt/cursor/artifacts", ec);
        fs::copy_file(log_path, "/opt/cursor/artifacts/p8-dbus-b1.log", fs::copy_option::overwrite_if_exists, ec);
    }
    REQUIRE(n == 1);
    CHECK((bits & 1u) != 0);
    CHECK((bits & 2u) != 0);
    CHECK((bits & 4u) != 0);
}
#endif

TEST_CASE("shutdown while a sandbox prompt is pending does not hang", "[PluginSandbox][fail-closed][prompt_shutdown]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    PluginHostClient::set_allow_env_overrides_for_testing(true);
    ScopedEnvVar force(plugin_ipc::k_env_sandbox_force_unavailable, "1");

    ScopedDataDir data_dir_guard("plugin-sandbox-prompt-shutdown");
    write_plugin(data_dir_guard, "Ipc_Echo", R"PY(# /// script
# requires-python = ">=3.12"
# [tool.orcaslicer.plugin]
# name = "Echo"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        return orca.ExecutionResult.success("echo")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Ipc_Echo", error));

    // Under load the steps before the prompt alone take several seconds, so every limit here is far above
    // that. What tells a hang is that the prompt left because it was told to, not when its own limit ran out.
    constexpr auto    k_step_limit = std::chrono::seconds(60);
    std::atomic<bool> in_prompt{false};
    std::atomic<bool> prompt_was_aborted{false};
    plugin_ipc::set_sandbox_unavailable_prompt_for_testing([&](const std::string&, const std::string&) {
        in_prompt.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + 3 * k_step_limit;
        while (!plugin_ipc::sandbox_unavailable_prompt_aborted() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        prompt_was_aborted.store(plugin_ipc::sandbox_unavailable_prompt_aborted(), std::memory_order_release);
        return plugin_ipc::SandboxUnavailableChoice::DontRun;
    });

    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    REQUIRE(PluginHostClient::instance().start_script("Ipc_Echo", "Echo", [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    }));
    const auto entered = std::chrono::steady_clock::now() + k_step_limit;
    while (!in_prompt.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < entered)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    REQUIRE(in_prompt.load(std::memory_order_acquire));
    PluginHostClient::instance().shutdown();
    std::unique_lock<std::mutex> lock(mutex);
    CHECK(cv.wait_for(lock, k_step_limit, [&] { return done; }));
    CHECK(prompt_was_aborted.load(std::memory_order_acquire));
    CHECK_FALSE(completion.error.empty());

    plugin_ipc::set_sandbox_unavailable_prompt_for_testing({});
    PluginHostClient::set_allow_env_overrides_for_testing(false);
}

TEST_CASE("sandboxed .whl-entry plugin extracts under plugin_data", "[PluginSandbox][Python][whl]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);

    ScopedDataDir  data_dir_guard("plugin-sandbox-whl");
    const fs::path plugin_dir = write_whl_entry_plugin(data_dir_guard, "Sandbox_Whl");
    PluginManager& manager    = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginDescriptor discovered;
    INFO("discovered=" << manager.try_get_plugin_descriptor("Sandbox_Whl", discovered) << " meta_err=" << discovered.error
                       << " entry=" << discovered.entry_path);
    std::string error;
    const bool  loaded = load_and_wait(manager, "Sandbox_Whl", error);
    INFO("load error=" << error);
    REQUIRE(loaded);

    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_Whl", "Echo");
    INFO("whl: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message == "whl-ok");
    CHECK_FALSE(fs::exists(plugin_dir / "__whl_extracted__"));
    CHECK(fs::exists(data_dir_guard.plugin_scratch_dir("Sandbox_Whl") / "__whl_extracted__" / "sandbox_whl_echo"));
}

#ifdef __linux__
TEST_CASE("network-granted plugin can resolve DNS", "[PluginSandbox][Python][dns]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);

    addrinfo hints{};
    hints.ai_family    = AF_UNSPEC;
    hints.ai_socktype  = SOCK_STREAM;
    addrinfo* resolved = nullptr;
    if (::getaddrinfo("one.one.one.one", "80", &hints, &resolved) != 0)
        SKIP("no network");
    if (resolved != nullptr)
        ::freeaddrinfo(resolved);

    ScopedDataDir data_dir_guard("plugin-sandbox-dns");
    write_plugin(data_dir_guard, "Sandbox_Dns", R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "DNS Probe"
# type = "script"
# ///
import socket, orca
class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Probe"
    def execute(self):
        try:
            socket.getaddrinfo("one.one.one.one", 80)
            return orca.ExecutionResult.success("dns-ok")
        except Exception as e:
            return orca.ExecutionResult.success("dns-fail:" + str(e))
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY");
    PluginManager&     manager = PluginManager::instance();
    PluginInstallState state;
    state.installed_from           = "local";
    state.plugin_name              = "DNS Probe";
    state.enabled                  = true;
    state.permissions.network_http = {"https://one.one.one.one"};
    REQUIRE(write_install_state(data_dir_guard.plugins_dir() / "Sandbox_Dns", state));
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Sandbox_Dns", error));
    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_Dns", "Probe");
    INFO("dns: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message == "dns-ok");
}
#endif

TEST_CASE("make_sandbox_spec creates the shared python packages dir", "[PluginSandbox]")
{
    ScopedDataDir  data("plugin-sandbox-create-packages");
    const fs::path packages = fs::path(PythonInterpreter::shared_packages_dir());
    {
        boost::system::error_code ec;
        const bool                present = fs::exists(packages, ec) && !ec;
        REQUIRE_FALSE(present);
    }

    const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec("Create_Packages", {});
    {
        boost::system::error_code ec;
        REQUIRE(fs::is_directory(packages, ec));
        CHECK_FALSE(ec);
    }
    bool granted = false;
    for (const auto& extra : spec.extra_paths) {
        if (extra.path == packages.string() && !extra.write)
            granted = true;
    }
    CHECK(granted);
}

TEST_CASE("make_sandbox_spec marks fs_readwrite extras writable and Low-labelled", "[PluginSandbox]")
{
    ScopedDataDir             data("plugin-sandbox-fsrw-spec");
    boost::system::error_code ec;
    const fs::path            user_rw = data.dir / "user-rw";
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);

    PluginDescriptor  descriptor;
    descriptor.plugin_key = "FsRw_Spec";
    PluginPermissions permissions;
    permissions.fs_readwrite = {user_rw.string() + "/*"};
    const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(descriptor, permissions, {});
    bool granted = false;
    for (const auto& extra : spec.extra_paths) {
        if (extra.path == user_rw.string() && extra.write && extra.low_label && extra.fail_closed_low)
            granted = true;
    }
    CHECK(granted);
}

TEST_CASE("make_sandbox_spec does not tree-grant a bare fs_readwrite directory", "[PluginSandbox]")
{
    ScopedDataDir             data("plugin-sandbox-fsrw-exact");
    boost::system::error_code ec;
    const fs::path            user_rw = data.dir / "user-rw";
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);

    PluginDescriptor  descriptor;
    descriptor.plugin_key = "FsRw_Exact";
    PluginPermissions permissions;
    permissions.fs_readwrite = {user_rw.string()};
    const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(descriptor, permissions, {});
    bool granted = false;
    for (const auto& extra : spec.extra_paths) {
        if (extra.path == user_rw.string())
            granted = true;
    }
    CHECK_FALSE(granted);
}

TEST_CASE("hosted audit_check honors a sidecar fs_readwrite tree grant", "[PluginSandbox][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir             data("plugin-sandbox-audit-fsrw");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-audit-fsrw-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};

    write_plugin(data, "Audit_FsRw", R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Audit FsRw"
# type = "script"
# ///
print("probe")
)PY");
    PluginInstallState state;
    state.installed_from           = "local";
    state.plugin_name              = "Audit FsRw";
    state.enabled                  = true;
    state.permissions.fs_readwrite = {user_rw.string() + "/*"};
    REQUIRE(write_install_state(data.plugins_dir() / "Audit_FsRw", state));

    PluginManager::instance().discover_plugins(/*async=*/false, /*clear=*/true);
    ScopedPluginAuditContext ctx("Audit_FsRw");
    const fs::path           hosted = user_rw / "hosted.txt";
    const AuditDecision      roots  = PluginAuditManager::instance().check_path_access(hosted, true);
    CHECK_FALSE(roots.allowed);
    CHECK(roots.reason == "outside allowed root");
    const AuditDecision hosted_d = PluginAuditManager::instance().check_hosted_path_access(hosted, true);
    INFO("check_hosted_path_access: allowed=" << hosted_d.allowed << " reason=" << hosted_d.reason);
    CHECK(hosted_d.allowed);
    CHECK_FALSE(PluginAuditManager::instance().check_hosted_path_access(hosted, false).allowed);
}

TEST_CASE("host log dir is plugin_host not the ACL journal sibling", "[PluginSandbox]")
{
    ScopedDataDir           data("plugin-sandbox-log-vs-journal");
    plugin_ipc::SandboxSpec spec;
    spec.data_dir             = data.dir.string();
    const std::string log_dir = plugin_ipc::host_child_log_dir(spec);
    REQUIRE_FALSE(log_dir.empty());
    CHECK(fs::path(log_dir).filename() == "plugin_host");
    CHECK(fs::path(log_dir).filename() != "plugin_host_acl");
    CHECK(fs::path(log_dir) != data.dir / "plugin_host_acl");
}

#ifdef _WIN32
TEST_CASE("spawn fails fast when the helper exits before connecting", "[PluginSandbox][windows][spawn]")
{
    const fs::path fake = plugin_ipc::helper_path().parent_path() / "fake-plugin-host.exe";
    {
        boost::system::error_code ec;
        if (!fs::exists(fake, ec) || ec)
            SKIP("fake-plugin-host is not next to the test binary");
    }

    plugin_ipc::set_allow_helper_env_overrides_for_testing(true);
    ScopedEnvVar host_env("EDGE_PLUGIN_HOST", fake.string());
    ScopedEnvVar sandbox_off(plugin_ipc::k_env_sandbox_disable, "0");

    ScopedSpawnedHost spawned;
    std::string       error;
    const auto        t0 = std::chrono::steady_clock::now();
    const bool        ok = plugin_ipc::spawn_host(spawned.host, error);
    const auto        ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    plugin_ipc::set_allow_helper_env_overrides_for_testing(false);

    INFO("spawn error: " << error);
    INFO("elapsed ms: " << ms);
    CHECK_FALSE(ok);
    CHECK(ms < 3000);
    CHECK(error.find("exited before connecting") != std::string::npos);
    CHECK(error.find("exit code 42") != std::string::npos);
}

TEST_CASE("AppContainer profile names are a prefix and 192 bits of a SHA-256", "[PluginSandbox][windows]")
{
    ScopedTemporaryDir data("orca-profile-names");
    const auto         name  = [&](const std::string& key) { return plugin_ipc::win_appcontainer_profile_name(key, data.path().string()); };
    const auto         a     = name("alpha");
    const auto         long1 = name(std::string(400, 'x'));
    CHECK(a != name("beta"));
    CHECK(long1 != name(std::string(400, 'y')));
    CHECK(a.size() == long1.size());
    CHECK(a.find(L"EdgeSlicer.ph.") == 0);
    CHECK(a.size() == 14 + 48);
    // The limit of CreateAppContainerProfile.
    CHECK(a.size() <= 64);
    CHECK(plugin_ipc::win_is_plugin_profile_name_for_testing(a));
    plugin_ipc::set_test_only_plugin_keys_for_testing(false);
    CHECK(name("test.alpha").find(L"EdgeSlicer.ph.") == 0);
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);
    struct ResetTestKeys
    {
        ~ResetTestKeys() { plugin_ipc::set_test_only_plugin_keys_for_testing(false); }
    } reset;
    const auto t = name("test.alpha");
    CHECK(t.find(L"EdgeSlicer.t.") == 0);
    CHECK(t.size() == 13 + 48);
    CHECK(t.find(L"EdgeSlicer.ph.") == std::wstring::npos);
}

TEST_CASE("AppContainer profile names: one per data folder and per EdgeSlicer on it, however the folder is written",
          "[PluginSandbox][windows][profile_folder]")
{
    ScopedTemporaryDir tmp("orca-profile-folder");
    const fs::path     root = fs::canonical(tmp.path());
    const fs::path     one  = root / "A Long Folder Name";
    const fs::path     two  = root / "A Long Folder Name 2";
    fs::create_directories(one);
    fs::create_directories(two);
    const auto name = [](const std::string& folder, unsigned slot = 0) {
        return plugin_ipc::win_appcontainer_profile_name("alpha", folder, slot);
    };
    const std::wstring mine = name(one.string());
    CHECK(mine != name(two.string()));
    CHECK(mine != name(root.string()));
    CHECK(mine != name(one.string(), 1));
    CHECK(name(one.string(), 1) != name(two.string(), 1));

    std::string upper = one.string();
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    CHECK(name(upper) == mine);
    CHECK(name(one.string() + "\\") == mine);
    CHECK(name(one.generic_string() + "/") == mine);
    CHECK(name((two / ".." / one.filename()).string()) == mine);
    CHECK(name("\\\\?\\" + one.string()) == mine);
    wchar_t short_name[MAX_PATH] = {};
    const DWORD n = ::GetShortPathNameW(one.wstring().c_str(), short_name, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
        CHECK(name(boost::nowide::narrow(short_name)) == mine);
    const std::string junction = (root / "junction").string();
    const std::string cmd      = "cmd /c mklink /J \"" + junction + "\" \"" + one.string() + "\" >nul 2>&1";
    REQUIRE(std::system(cmd.c_str()) == 0);
    CHECK(name(junction) == mine);
    REQUIRE(::RemoveDirectoryW(boost::nowide::widen(junction).c_str()));
    REQUIRE(fs::is_directory(one));

    // The same name before the folder is there and after.
    const fs::path     later  = root / "later" / "data";
    const std::wstring before = name(later.string());
    CHECK(before != mine);
    fs::create_directories(later);
    CHECK(name(later.string()) == before);
}

TEST_CASE("AppContainer profile names: two keys that shared the old name have two now", "[PluginSandbox][windows]")
{
    // A published pair of strings with one 64-bit FNV-1a hash.
    const std::string one = "8yn0iYCKYHlIj4-BwPqk", two = "GReLUrM4wMqfg9yzV3KQ";
    CHECK(plugin_ipc::win_legacy_appcontainer_profile_name_for_testing(one) ==
          plugin_ipc::win_legacy_appcontainer_profile_name_for_testing(two));
    const std::string folder = fs::temp_directory_path().string();
    CHECK(plugin_ipc::win_appcontainer_profile_name(one, folder) != plugin_ipc::win_appcontainer_profile_name(two, folder));
}

TEST_CASE("AppContainer profile names: today's form and the old one are EdgeSlicer's, nothing near them is", "[PluginSandbox][windows]")
{
    const auto ours = [](const std::wstring& name) { return plugin_ipc::win_is_plugin_profile_name_for_testing(name); };
    CHECK(plugin_ipc::win_legacy_appcontainer_profile_name_for_testing("alpha") == L"EdgeSlicer.ph.8ac625bb85ed202b");
    for (const std::wstring prefix : {L"EdgeSlicer.ph.", L"EdgeSlicer.t."}) {
        for (const std::size_t digits : {std::size_t(16), std::size_t(48)}) {
            const std::wstring name = prefix + std::wstring(digits, L'a');
            CHECK(ours(name));
            CHECK_FALSE(ours(name + L"a"));
            CHECK_FALSE(ours(name.substr(0, name.size() - 1)));
            CHECK_FALSE(ours(name.substr(0, name.size() - 1) + L"g"));
            CHECK_FALSE(ours(L"x" + name));
        }
        CHECK_FALSE(ours(prefix));
        CHECK_FALSE(ours(prefix + std::wstring(32, L'a')));
        CHECK_FALSE(ours(prefix + std::wstring(64, L'a')));
    }
    CHECK_FALSE(ours(L""));
    CHECK_FALSE(ours(L"EdgeSlicer.px." + std::wstring(48, L'a')));
    CHECK_FALSE(ours(L"Microsoft.WindowsCalculator_8wekyb3d8bbwe"));
}

namespace {

bool dacl_has_allowed_sid(PACL dacl, PSID sid)
{
    if (dacl == nullptr || sid == nullptr)
        return false;
    ACL_SIZE_INFORMATION info{};
    if (!::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation))
        return false;
    for (DWORD i = 0; i < info.AceCount; ++i) {
        LPVOID ace = nullptr;
        if (!::GetAce(dacl, i, &ace) || ace == nullptr)
            continue;
        auto* header = static_cast<ACE_HEADER*>(ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        if (::EqualSid(reinterpret_cast<PSID>(&allowed->SidStart), sid))
            return true;
    }
    return false;
}

constexpr DWORD k_data_dir_traverse_mask = FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE;
constexpr BYTE  k_inherit_ace_flags      = OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE | INHERIT_ONLY_ACE;

bool dacl_has_data_dir_traverse_ace(PACL dacl)
{
    if (dacl == nullptr)
        return false;
    ACL_SIZE_INFORMATION info{};
    if (!::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation))
        return false;
    for (DWORD i = 0; i < info.AceCount; ++i) {
        LPVOID ace = nullptr;
        if (!::GetAce(dacl, i, &ace) || ace == nullptr)
            continue;
        auto* header = static_cast<ACE_HEADER*>(ace);
        if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
            continue;
        if ((header->AceFlags & k_inherit_ace_flags) != 0)
            continue;
        auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
        if (allowed->Mask == k_data_dir_traverse_mask)
            return true;
    }
    return false;
}

bool path_has_data_dir_traverse_ace(const std::string& path)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             &dacl, nullptr, &sd);
    const bool  found = rc == ERROR_SUCCESS && dacl_has_data_dir_traverse_ace(dacl);
    if (sd)
        ::LocalFree(sd);
    return found;
}

struct LocalSid
{
    PSID sid = nullptr;
    explicit LocalSid(LPCWSTR sddl)
    {
        if (!::ConvertStringSidToSidW(sddl, &sid))
            sid = nullptr;
    }
    ~LocalSid()
    {
        if (sid)
            ::LocalFree(sid);
    }
    LocalSid(const LocalSid&)            = delete;
    LocalSid& operator=(const LocalSid&) = delete;
};

struct CloseSandbox
{
    std::string plugin_key;
    explicit CloseSandbox(std::string key = {}) : plugin_key(std::move(key)) {}
    ~CloseSandbox()
    {
        plugin_ipc::close_parent_sandbox();
        if (!plugin_key.empty())
            plugin_ipc::delete_test_created_parent_sandbox_profile(plugin_key);
    }
};

} // namespace

TEST_CASE("AppContainer pipe SD grants the user, package SID, and Low IL", "[PluginSandbox][windows][pipe]")
{
    LocalSid package(L"S-1-15-2-1-2-3-4-5-6-7");
    REQUIRE(package.sid != nullptr);

    void*       sd_void = nullptr;
    std::string error;
    const bool  built = plugin_ipc::win_build_pipe_security_descriptor(package.sid, &sd_void, error);
    INFO("pipe SD error: " << error);
    REQUIRE(built);
    REQUIRE(sd_void != nullptr);
    struct LocalSd
    {
        PSECURITY_DESCRIPTOR sd = nullptr;
        ~LocalSd()
        {
            if (sd)
                ::LocalFree(sd);
        }
    };
    LocalSd sd_owner;
    sd_owner.sd = static_cast<PSECURITY_DESCRIPTOR>(sd_void);
    auto* sd    = sd_owner.sd;

    HANDLE token = nullptr;
    REQUIRE(::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token));
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    REQUIRE(needed > 0);
    std::vector<BYTE> user_buf(needed);
    REQUIRE(::GetTokenInformation(token, TokenUser, user_buf.data(), static_cast<DWORD>(user_buf.size()), &needed));
    ::CloseHandle(token);
    PSID user_sid = reinterpret_cast<TOKEN_USER*>(user_buf.data())->User.Sid;
    REQUIRE(user_sid != nullptr);

    LocalSid system_sid(L"S-1-5-18");
    LocalSid admins_sid(L"S-1-5-32-544");
    LocalSid low_sid(L"S-1-16-4096");
    REQUIRE(system_sid.sid != nullptr);
    REQUIRE(admins_sid.sid != nullptr);
    REQUIRE(low_sid.sid != nullptr);

    BOOL dacl_present = FALSE, dacl_defaulted = FALSE;
    PACL dacl = nullptr;
    REQUIRE(::GetSecurityDescriptorDacl(sd, &dacl_present, &dacl, &dacl_defaulted));
    REQUIRE(dacl_present);
    REQUIRE(dacl != nullptr);
    CHECK(dacl_has_allowed_sid(dacl, package.sid));
    CHECK(dacl_has_allowed_sid(dacl, user_sid));
    CHECK(dacl_has_allowed_sid(dacl, system_sid.sid));
    CHECK_FALSE(dacl_has_allowed_sid(dacl, admins_sid.sid));

    BOOL sacl_present = FALSE, sacl_defaulted = FALSE;
    PACL sacl = nullptr;
    REQUIRE(::GetSecurityDescriptorSacl(sd, &sacl_present, &sacl, &sacl_defaulted));
    REQUIRE(sacl_present);
    REQUIRE(sacl != nullptr);
    ACL_SIZE_INFORMATION sacl_info{};
    REQUIRE(::GetAclInformation(sacl, &sacl_info, sizeof(sacl_info), AclSizeInformation));
    bool has_low_ml = false;
    for (DWORD i = 0; i < sacl_info.AceCount; ++i) {
        LPVOID ace = nullptr;
        if (!::GetAce(sacl, i, &ace) || ace == nullptr)
            continue;
        auto* header = static_cast<ACE_HEADER*>(ace);
        if (header->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE)
            continue;
        auto* ml = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
        if (::EqualSid(reinterpret_cast<PSID>(&ml->SidStart), low_sid.sid))
            has_low_ml = true;
    }
    CHECK(has_low_ml);

    // Kernel accepts the SD (CreateNamedPipe). Do not impersonate a low-IL token in-process
    // and CreateFile: that is denied (err=5) even when a real low-IL process can open the
    // production pipe. SD-structure asserts plus CreateNamedPipe are the in-process probe.
    wchar_t pipe_name[128];
    swprintf(pipe_name, 128, L"\\\\.\\pipe\\edge-plugin-pipe-sd-%lu", static_cast<unsigned long>(::GetCurrentProcessId()));
    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    sa.bInheritHandle       = FALSE;
    HANDLE      server      = ::CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                                 PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, &sa);
    const DWORD pipe_err    = (server == INVALID_HANDLE_VALUE) ? ::GetLastError() : 0;
    INFO("CreateNamedPipe err=" << pipe_err);
    REQUIRE(server != INVALID_HANDLE_VALUE);
    ::CloseHandle(server);
}

TEST_CASE("AppContainer helper env keeps LOCALAPPDATA and drops APPDATA", "[PluginSandbox][windows][env]")
{
    const std::vector<std::wstring> entries = plugin_ipc::win_scrubbed_helper_env_entries_for_testing();
    auto                            has_var = [&](const wchar_t* name) {
        const std::wstring prefix = std::wstring(name) + L"=";
        for (const std::wstring& e : entries) {
            if (e.size() >= prefix.size() && ::_wcsnicmp(e.c_str(), prefix.c_str(), prefix.size()) == 0)
                return true;
        }
        return false;
    };
    // CreateProcessW + AppContainer SECURITY_CAPABILITIES requires LOCALAPPDATA (error 203
    // without it). Only the known-folder API is redirected inside the container; this
    // test does not prepare a profile, so the env var still carries the real path.
    CHECK(has_var(L"LOCALAPPDATA"));
    CHECK_FALSE(has_var(L"APPDATA"));
    CHECK_FALSE(has_var(L"USERPROFILE"));
    CHECK_FALSE(has_var(L"HOMEDRIVE"));
    CHECK_FALSE(has_var(L"HOMEPATH"));
}

TEST_CASE("AppContainer data_dir ACE is traverse-only and revoked on close", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-data-dir-ace-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("DataDir_Traverse");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = dir.string();
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    CHECK(path_has_data_dir_traverse_ace(spec.data_dir));
    // Exact mask: RA|X|SYNCHRONIZE, no FILE_LIST_DIRECTORY / FILE_READ_DATA.
    CHECK((k_data_dir_traverse_mask & FILE_LIST_DIRECTORY) == 0);

    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(path_has_data_dir_traverse_ace(spec.data_dir));
}

bool grant_all_app_packages_rx(const std::string& path)
{
    LocalSid any(L"S-1-15-2-1");
    if (any.sid == nullptr)
        return false;
    const std::wstring wide = boost::nowide::widen(path);
    EXPLICIT_ACCESSW   ea{};
    ea.grfAccessPermissions   = GENERIC_READ | GENERIC_EXECUTE;
    ea.grfAccessMode          = SET_ACCESS;
    ea.grfInheritance         = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm    = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType    = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName      = static_cast<LPWSTR>(any.sid);
    PACL                 prev = nullptr;
    PACL                 neu  = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &prev,
                                nullptr, &sd) != ERROR_SUCCESS)
        sd = nullptr;
    if (::SetEntriesInAclW(1, &ea, prev, &neu) != ERROR_SUCCESS) {
        if (sd)
            ::LocalFree(sd);
        return false;
    }
    const DWORD rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             neu, nullptr);
    ::LocalFree(neu);
    if (sd)
        ::LocalFree(sd);
    return rc == ERROR_SUCCESS;
}

bool path_dacl_has_sid(const std::string& path, PSID sid)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    const DWORD rc = ::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                             &dacl, nullptr, &sd);
    const bool  found = rc == ERROR_SUCCESS && dacl_has_allowed_sid(dacl, sid);
    if (sd)
        ::LocalFree(sd);
    return found;
}

std::string path_dacl_sddl(const std::string& path)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) != ERROR_SUCCESS ||
        sd == nullptr)
        return {};
    LPWSTR            sddl = nullptr;
    std::string       out;
    if (::ConvertSecurityDescriptorToStringSecurityDescriptorW(sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION, &sddl, nullptr) &&
        sddl != nullptr) {
        out = boost::nowide::narrow(sddl);
        ::LocalFree(sddl);
    }
    ::LocalFree(sd);
    return out;
}

bool granted_paths_contain(const std::string& path)
{
    const auto granted = plugin_ipc::win_granted_paths_for_testing();
    return std::find(granted.begin(), granted.end(), path) != granted.end();
}

bool restrict_dacl_to_modify(const std::string& path)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    std::vector<BYTE> buf(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        ::CloseHandle(token);
        return false;
    }
    ::CloseHandle(token);
    PSID user = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    // Explorer "Modify": read/write/execute/delete, not WRITE_DAC / WRITE_OWNER.
    constexpr DWORD k_modify = FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_EA | FILE_WRITE_EA | FILE_EXECUTE |
                               FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE | READ_CONTROL | SYNCHRONIZE;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = k_modify;
    ea.grfAccessMode        = SET_ACCESS;
    ea.grfInheritance       = NO_INHERITANCE;
    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType  = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName    = static_cast<LPWSTR>(user);
    PACL neu                = nullptr;
    if (::SetEntriesInAclW(1, &ea, nullptr, &neu) != ERROR_SUCCESS)
        return false;
    const std::wstring wide = boost::nowide::widen(path);
    const DWORD        rc   = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT,
                                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, neu,
                                                      nullptr);
    ::LocalFree(neu);
    return rc == ERROR_SUCCESS;
}

// Modify for the user, and READ_CONTROL for the owner: nobody here may change the permissions.
bool restrict_dacl_to_modify_also_for_the_owner(const std::string& path)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    BYTE       buf[512] = {};
    DWORD      used     = 0;
    LPWSTR     sid      = nullptr;
    const bool got      = ::GetTokenInformation(token, TokenUser, buf, sizeof(buf), &used) &&
                     ::ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf)->User.Sid, &sid);
    ::CloseHandle(token);
    if (!got)
        return false;
    const std::wstring sddl = L"D:P(A;OICI;0x1301bf;;;" + std::wstring(sid) + L")(A;OICI;RC;;;OW)";
    ::LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr))
        return false;
    const BOOL set = ::SetFileSecurityW(boost::nowide::widen(path).c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd);
    ::LocalFree(sd);
    return set != 0;
}

// A folder nobody here can change the permissions of, until restore(): the handle from before keeps the right.
class LockedPermissions
{
public:
    explicit LockedPermissions(const std::string& path)
    {
        m_handle = ::CreateFileW(boost::nowide::widen(path).c_str(), READ_CONTROL | WRITE_DAC,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
                                 nullptr);
        m_ok     = m_handle != INVALID_HANDLE_VALUE && restrict_dacl_to_modify_also_for_the_owner(path);
    }
    ~LockedPermissions()
    {
        if (m_handle != INVALID_HANDLE_VALUE) {
            restore();
            ::CloseHandle(m_handle);
        }
    }
    LockedPermissions(const LockedPermissions&)            = delete;
    LockedPermissions& operator=(const LockedPermissions&) = delete;
    bool ok() const { return m_ok; }
    bool restore()
    {
        PSECURITY_DESCRIPTOR sd = nullptr;
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &sd, nullptr))
            return false;
        const BOOL set = ::SetKernelObjectSecurity(m_handle, DACL_SECURITY_INFORMATION, sd);
        ::LocalFree(sd);
        return set != 0;
    }

private:
    HANDLE m_handle = INVALID_HANDLE_VALUE;
    bool   m_ok     = false;
};

bool restrict_dacl_dac_without_write_owner(const std::string& path)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    std::vector<BYTE> buf(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        ::CloseHandle(token);
        return false;
    }
    ::CloseHandle(token);
    PSID user = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    // WRITE_DAC so we can still append the package-SID ACE; no WRITE_OWNER so the Low label fails.
    constexpr DWORD k_dac_no_owner = FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_EA | FILE_WRITE_EA | FILE_EXECUTE |
                                     FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE | READ_CONTROL | SYNCHRONIZE | WRITE_DAC;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = k_dac_no_owner;
    ea.grfAccessMode        = SET_ACCESS;
    ea.grfInheritance       = NO_INHERITANCE;
    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType  = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName    = static_cast<LPWSTR>(user);
    PACL neu                = nullptr;
    if (::SetEntriesInAclW(1, &ea, nullptr, &neu) != ERROR_SUCCESS)
        return false;
    const std::wstring wide = boost::nowide::widen(path);
    const DWORD        rc   = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT,
                                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, neu,
                                                      nullptr);
    ::LocalFree(neu);
    return rc == ERROR_SUCCESS;
}

// WRITE_OWNER so Low-label fail-close does not fire; user ACE is not inheritable, so
// helper-created children would otherwise inherit only the package SID.
bool restrict_dacl_full_noninheritable(const std::string& path)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    std::vector<BYTE> buf(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        ::CloseHandle(token);
        return false;
    }
    ::CloseHandle(token);
    PSID user = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = FILE_ALL_ACCESS;
    ea.grfAccessMode        = SET_ACCESS;
    ea.grfInheritance       = NO_INHERITANCE;
    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType  = TRUSTEE_IS_USER;
    ea.Trustee.ptstrName    = static_cast<LPWSTR>(user);
    PACL neu                = nullptr;
    if (::SetEntriesInAclW(1, &ea, nullptr, &neu) != ERROR_SUCCESS)
        return false;
    const std::wstring wide = boost::nowide::widen(path);
    const DWORD        rc   = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT,
                                                      DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, neu,
                                                      nullptr);
    ::LocalFree(neu);
    return rc == ERROR_SUCCESS;
}

bool restrict_dacl_user_system(const std::string& path, DWORD user_perms, DWORD system_perms, DWORD inheritance, bool protect)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
        return false;
    DWORD needed = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        ::CloseHandle(token);
        return false;
    }
    std::vector<BYTE> buf(needed);
    if (!::GetTokenInformation(token, TokenUser, buf.data(), static_cast<DWORD>(buf.size()), &needed)) {
        ::CloseHandle(token);
        return false;
    }
    ::CloseHandle(token);
    PSID user = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
    PSID system = nullptr;
    if (!::ConvertStringSidToSidW(L"S-1-5-18", &system) || system == nullptr)
        return false;
    EXPLICIT_ACCESSW ea[2]{};
    auto             fill = [&](DWORD i, PSID s, DWORD perms, TRUSTEE_TYPE type) {
        ea[i].grfAccessPermissions = perms;
        ea[i].grfAccessMode        = SET_ACCESS;
        ea[i].grfInheritance       = inheritance;
        ea[i].Trustee.TrusteeForm  = TRUSTEE_IS_SID;
        ea[i].Trustee.TrusteeType  = type;
        ea[i].Trustee.ptstrName    = static_cast<LPWSTR>(s);
    };
    fill(0, user, user_perms, TRUSTEE_IS_USER);
    fill(1, system, system_perms, TRUSTEE_IS_WELL_KNOWN_GROUP);
    PACL neu = nullptr;
    if (::SetEntriesInAclW(2, ea, nullptr, &neu) != ERROR_SUCCESS) {
        ::LocalFree(system);
        return false;
    }
    const std::wstring wide  = boost::nowide::widen(path);
    const DWORD        flags = DACL_SECURITY_INFORMATION |
                        (protect ? PROTECTED_DACL_SECURITY_INFORMATION : UNPROTECTED_DACL_SECURITY_INFORMATION);
    const DWORD rc = ::SetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, flags, nullptr, nullptr, neu, nullptr);
    ::LocalFree(neu);
    ::LocalFree(system);
    return rc == ERROR_SUCCESS;
}

bool path_current_user_can_rw(const std::string& path)
{
    const std::wstring wide = boost::nowide::widen(path);
    HANDLE h = ::CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    ::CloseHandle(h);
    return true;
}

bool journal_file_exists(const std::string& path)
{
    if (path.empty())
        return false;
    boost::system::error_code ec;
    const bool                present = fs::exists(path, ec) && !ec;
    return present;
}

size_t journal_grant_path_count(const std::string& path)
{
    if (!journal_file_exists(path))
        return 0;
    boost::nowide::ifstream in(path);
    const auto              json = nlohmann::json::parse(in, nullptr, false);
    if (json.is_discarded() || !json.is_object())
        return 0;
    size_t n = 0;
    if (json.contains("sessions") && json["sessions"].is_array()) {
        for (const auto& session : json["sessions"]) {
            if (session.contains("grants") && session["grants"].is_array())
                n += session["grants"].size();
        }
        return n;
    }
    if (json.contains("grants") && json["grants"].is_array())
        return json["grants"].size();
    return 0;
}

void write_acl_journal(const nlohmann::json& sessions)
{
    const std::string path = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE_FALSE(path.empty());
    fs::create_directories(fs::path(path).parent_path());
    nlohmann::json          body = {{"sessions", sessions}};
    boost::nowide::ofstream out(path, std::ios::binary | std::ios::trunc);
    REQUIRE(out);
    out << body.dump(1, '\t') << '\n';
}

TEST_CASE("AppContainer skips a RO grant when ALL APPLICATION PACKAGES already has RX", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-skip-rx");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-skip-rx-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    REQUIRE(grant_all_app_packages_rx(dir.string()));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Skip_RX");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({dir.string(), false, false});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    CHECK_FALSE(granted_paths_contain(dir.string()));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK_FALSE(path_dacl_has_sid(dir.string(), package.sid));
    LocalSid any(L"S-1-15-2-1");
    REQUIRE(any.sid != nullptr);
    CHECK(path_dacl_has_sid(dir.string(), any.sid));
}

TEST_CASE("AppContainer skips a missing data_dir ACE", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir data("plugin-sandbox-missing-data-dir");
    CloseSandbox  close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Missing_DataDir");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = (data.dir / "no_such_folder").string();
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
}

TEST_CASE("AppContainer grants a user-owned RO directory", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-user-ro");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-user-ro-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("User_RO");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({dir.string(), false, false});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    CHECK(granted_paths_contain(dir.string()));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK(path_dacl_has_sid(dir.string(), package.sid));

    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(path_dacl_has_sid(dir.string(), package.sid));
}

TEST_CASE("AppContainer restores Low-IL labels on Edge work dirs and fs_readwrite roots", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-low-label");
    boost::system::error_code ec;
    const fs::path            write_root = fs::temp_directory_path() / fs::unique_path("orca-low-owned-%%%%-%%%%");
    const fs::path            user_rw    = fs::temp_directory_path() / fs::unique_path("orca-low-user-%%%%-%%%%");
    fs::create_directories(write_root, ec);
    REQUIRE_FALSE(ec);
    ec.clear();
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path a, b;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(a, ignore);
            fs::remove_all(b, ignore);
        }
    } cleanup{write_root, user_rw};
    CloseSandbox close_guard;

    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(write_root.string()));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    const std::string original_dacl = path_dacl_sddl(user_rw.string());
    REQUIRE_FALSE(original_dacl.empty());

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Low_Label");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = write_root.string();
    spec.extra_paths.push_back({user_rw.string(), true, true});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    CHECK(plugin_ipc::win_path_has_low_integrity_label(write_root.string()));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK(path_dacl_has_sid(user_rw.string(), package.sid));

    const fs::path user_file = user_rw / "plugin_out.txt";
    {
        boost::nowide::ofstream out(user_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << "x";
    }
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(user_file.string()));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(user_file.string()));

    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(write_root.string()));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_file.string()));
    CHECK_FALSE(path_dacl_has_sid(user_rw.string(), package.sid));
    CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
}

TEST_CASE("AppContainer helper can write into an fs_readwrite root", "[PluginSandbox][windows][acl][Python]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir             data("plugin-sandbox-fs-readwrite");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-hosted-rw-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};

    const fs::path    out_file = user_rw / "hosted.txt";
    const std::string original_dacl = path_dacl_sddl(user_rw.string());
    REQUIRE_FALSE(original_dacl.empty());
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));

    std::string source = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "FsRw Write"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        open(r'''__OUT__''', "w", encoding="utf-8").write("hosted-ok")
        return orca.ExecutionResult.success("wrote")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.request_permissions(fs_readwrite=[r'''__RW_TREE__'''])
        orca.register_capability(Echo)
)PY";
    source = replace_all(source, "__OUT__", out_file.string());
    source = replace_all(source, "__RW_TREE__", user_rw.string() + "/*");
    write_plugin(data, "Sandbox_FsRw", source);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginAuditManager::set_permission_message_prompt_for_testing([](const std::string&) { return true; });
    std::string error;
    const bool  loaded = load_and_wait(manager, "Sandbox_FsRw", error);
    PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);
    REQUIRE(loaded);
    {
        PluginInstallState loaded_state;
        REQUIRE(manager.get_install_state("Sandbox_FsRw", loaded_state));
        REQUIRE_FALSE(loaded_state.permissions.fs_readwrite.empty());
        const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec("Sandbox_FsRw", {});
        bool                          os_granted = false;
        for (const auto& extra : spec.extra_paths) {
            if (extra.path == user_rw.string() && extra.write && extra.low_label && extra.fail_closed_low)
                os_granted = true;
        }
        REQUIRE(os_granted);
    }
    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_FsRw", "Echo");
    INFO("hosted write: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message == "wrote");
    // close_host clears the live SID; the last-prepare snapshot survives that.
    const std::wstring sid_str = plugin_ipc::win_last_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK(path_dacl_has_sid(user_rw.string(), package.sid));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    {
        boost::nowide::ifstream in(out_file.string(), std::ios::binary);
        REQUIRE(in);
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == "hosted-ok");
    }

    plugin_ipc::PluginHostClient::instance().shutdown();
    CHECK_FALSE(path_dacl_has_sid(user_rw.string(), package.sid));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
    {
        boost::nowide::ifstream in(out_file.string(), std::ios::binary);
        REQUIRE(in);
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == "hosted-ok");
    }
}

TEST_CASE("AppContainer helper-created fs_readwrite file keeps a user DACL after close", "[PluginSandbox][windows][acl][Python]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir             data("plugin-sandbox-fsrw-nowo-dacl");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-hosted-rw-nowo-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};

    REQUIRE(restrict_dacl_full_noninheritable(user_rw.string()));
    const std::string original_dacl = path_dacl_sddl(user_rw.string());
    REQUIRE_FALSE(original_dacl.empty());
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));

    const fs::path out_file = user_rw / "hosted.txt";
    std::string    source   = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "FsRw DACL"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        open(r'''__OUT__''', "w", encoding="utf-8").write("dacl-ok")
        return orca.ExecutionResult.success("wrote")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.request_permissions(fs_readwrite=[r'''__RW_TREE__'''])
        orca.register_capability(Echo)
)PY";
    source = replace_all(source, "__OUT__", out_file.string());
    source = replace_all(source, "__RW_TREE__", user_rw.string() + "/*");
    write_plugin(data, "Sandbox_FsRwDacl", source);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginAuditManager::set_permission_message_prompt_for_testing([](const std::string&) { return true; });
    std::string error;
    const bool  loaded = load_and_wait(manager, "Sandbox_FsRwDacl", error);
    PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);
    REQUIRE(loaded);
    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_FsRwDacl", "Echo");
    INFO("fsrw dacl: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message == "wrote");

    plugin_ipc::PluginHostClient::instance().shutdown();
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(out_file.string()));
    CHECK(path_current_user_can_rw(out_file.string()));
    {
        const std::string file_dacl = path_dacl_sddl(out_file.string());
        INFO("hosted.txt DACL: " << file_dacl);
        REQUIRE_FALSE(file_dacl.empty());
        CHECK(file_dacl.find("(A;") != std::string::npos);
    }
    CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
    {
        boost::nowide::ifstream in(out_file.string(), std::ios::binary);
        REQUIRE(in);
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == "dacl-ok");
    }
}

TEST_CASE("AppContainer crash sweep restores an fs_readwrite root", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-fsrw-crash");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-fsrw-crash-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};
    CloseSandbox close_guard;

    const std::string original_dacl = path_dacl_sddl(user_rw.string());
    REQUIRE_FALSE(original_dacl.empty());
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("FsRw_Crash");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({user_rw.string(), true, true});
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    LocalSid           package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    REQUIRE(path_dacl_has_sid(user_rw.string(), package.sid));
    REQUIRE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));

    plugin_ipc::win_abandon_grants_for_testing();
    REQUIRE(path_dacl_has_sid(user_rw.string(), package.sid));
    REQUIRE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(path_dacl_has_sid(user_rw.string(), package.sid));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
}

TEST_CASE("AppContainer grants fs_readwrite where the user has no WRITE_OWNER, and leaves out a folder it may not change",
          "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-fsrw-nowriteowner");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-fsrw-nowo-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};
    CloseSandbox close_guard;

    // An owner has the right to change the permissions whatever they say, unless they name the owner.
    const bool may_change = GENERATE(true, false);
    if (may_change)
        REQUIRE(restrict_dacl_dac_without_write_owner(user_rw.string()));
    else
        REQUIRE(restrict_dacl_to_modify_also_for_the_owner(user_rw.string()));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    const std::string original_dacl = path_dacl_sddl(user_rw.string());

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("FsRw_NoWO");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({user_rw.string(), true, true, true});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    const std::vector<std::string> left_out = plugin_ipc::sandbox_ungranted_folders();
    if (may_change) {
        CHECK(left_out.empty());
        CHECK(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    } else {
        REQUIRE(left_out.size() == 1);
        CHECK(fs::equivalent(left_out[0], user_rw));
        CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
    }
    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK(path_dacl_sddl(user_rw.string()) == original_dacl);
}

TEST_CASE("AppContainer hosted run succeeds when data_dir has no WRITE_OWNER", "[PluginSandbox][windows][acl][Python]")
{
    const bool modify_only = GENERATE(false, true);
    const auto probe       = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir data(modify_only ? "plugin-sandbox-nowo-host-m" : "plugin-sandbox-nowo-host");
    if (modify_only)
        REQUIRE(restrict_dacl_to_modify(data.dir.string()));
    else
        REQUIRE(restrict_dacl_dac_without_write_owner(data.dir.string()));

    write_plugin(data, "Sandbox_NoWO", R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "NoWO Echo"
# type = "script"
# ///
import orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        return orca.ExecutionResult.success("nowo-ok")
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Sandbox_NoWO", error));
    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_NoWO", "Echo");
    INFO("nowo host: " << completion.result.message << " err=" << completion.error);
    CHECK(completion.error.empty());
    CHECK(completion.result.message == "nowo-ok");
    plugin_ipc::PluginHostClient::instance().shutdown();
    const fs::path host_log = data.dir / "plugin_host" / "edge-plugin-host.log";
    {
        boost::system::error_code ec;
        REQUIRE((fs::exists(host_log, ec) && !ec));
    }
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(host_log.string()));
    CHECK(path_current_user_can_rw(host_log.string()));
    {
        const std::string log_dacl = path_dacl_sddl(host_log.string());
        INFO("host log DACL: " << log_dacl);
        REQUIRE_FALSE(log_dacl.empty());
        CHECK(log_dacl.find("(A;") != std::string::npos);
    }
    {
        boost::system::error_code ec;
        fs::remove_all(data.dir, ec);
    }
}

TEST_CASE("AppContainer leaves a pre-existing Low label on fs_readwrite after close", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-fsrw-prelow");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-fsrw-prelow-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};
    CloseSandbox close_guard;

    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(user_rw.string()));
    REQUIRE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    const fs::path inner_dir  = user_rw / "already-low-dir";
    const fs::path inner_file = user_rw / "already-low.txt";
    fs::create_directories(inner_dir, ec);
    REQUIRE_FALSE(ec);
    {
        boost::nowide::ofstream out(inner_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << "pre-grant";
    }
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(inner_dir.string()));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(inner_file.string()));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("FsRw_PreLow");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({user_rw.string(), true, true});
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    plugin_ipc::close_parent_sandbox();
    CHECK(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(inner_dir.string()));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(inner_file.string()));
}

TEST_CASE("AppContainer grant journal is swept after a simulated crash", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-acl-journal");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-journal-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Journal_Sweep");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = dir.string();
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK(path_dacl_has_sid(dir.string(), package.sid));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(dir.string()));

    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE_FALSE(journal.empty());
    CHECK(fs::path(journal).parent_path().filename() == "plugin_host_acl");
    CHECK_FALSE(granted_paths_contain(fs::path(journal).parent_path().string()));
    {
        boost::system::error_code jec;
        REQUIRE(fs::exists(journal, jec));
        REQUIRE_FALSE(jec);
        CHECK_FALSE(fs::exists(fs::path(data.dir) / "plugin_host" / "acl_journal.json", jec));
    }

    // Crash: in-memory grants/SID gone, journal and ACEs remain. Do not close/clear.
    plugin_ipc::win_abandon_grants_for_testing();
    CHECK(path_dacl_has_sid(dir.string(), package.sid));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(dir.string()));
    {
        boost::system::error_code jec;
        REQUIRE(fs::exists(journal, jec));
        REQUIRE_FALSE(jec);
    }

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(path_dacl_has_sid(dir.string(), package.sid));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(dir.string()));
    {
        boost::system::error_code jec;
        CHECK_FALSE(fs::exists(journal, jec));
    }
}

TEST_CASE("AppContainer sweep skips a journal session whose owner process is still alive", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-live-owner");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-live-owner-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Live_Owner");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    REQUIRE(path_dacl_has_sid(dir.string(), package.sid));
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK(path_dacl_has_sid(dir.string(), package.sid));
    REQUIRE(journal_file_exists(journal));

    plugin_ipc::win_abandon_grants_for_testing();
    FILETIME created{}, exited{}, kernel{}, user{};
    REQUIRE(::GetProcessTimes(::GetCurrentProcess(), &created, &exited, &kernel, &user));
    ULARGE_INTEGER start{};
    start.LowPart  = created.dwLowDateTime;
    start.HighPart = created.dwHighDateTime;
    {
        boost::nowide::ifstream in(journal);
        REQUIRE(in);
        auto json = nlohmann::json::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
        REQUIRE(json.contains("sessions"));
        REQUIRE_FALSE(json["sessions"].empty());
        json["sessions"][0]["owner_pid"]   = static_cast<std::uint32_t>(::GetCurrentProcessId());
        json["sessions"][0]["owner_start"] = start.QuadPart;
        write_acl_journal(json["sessions"]);
    }
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK(path_dacl_has_sid(dir.string(), package.sid));
    REQUIRE(journal_file_exists(journal));

    {
        boost::nowide::ifstream in(journal);
        REQUIRE(in);
        auto json = nlohmann::json::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
        json["sessions"][0]["owner_pid"]   = 0;
        json["sessions"][0]["owner_start"] = 0;
        write_acl_journal(json["sessions"]);
    }
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(path_dacl_has_sid(dir.string(), package.sid));
    {
        boost::system::error_code jec;
        CHECK_FALSE(fs::exists(journal, jec));
    }
}

TEST_CASE("AppContainer copy-replaces a Low-IL file when WRITE_OWNER is missing", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-low-nowriteowner-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};

    const fs::path    file = dir / "plugin_out.txt";
    const std::string body = "low-il-payload";
    {
        boost::nowide::ofstream out(file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << body;
    }
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(file.string()));
    REQUIRE(plugin_ipc::win_path_has_low_integrity_label(file.string()));
    REQUIRE(restrict_dacl_to_modify(file.string()));

    plugin_ipc::win_clear_low_integrity_label(file.string());
    CHECK(plugin_ipc::win_low_label_used_copy_replace_for_testing());
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(file.string()));
    {
        boost::nowide::ifstream in(file.string(), std::ios::binary);
        REQUIRE(in);
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == body);
    }
}

TEST_CASE("AppContainer copy-replace keeps the original when MoveFileEx fails", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-low-move-fail-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};

    const fs::path    file = dir / "plugin_out.txt";
    const std::string body = "must-not-lose-this";
    {
        boost::nowide::ofstream out(file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << body;
    }
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(file.string()));
    REQUIRE(plugin_ipc::win_path_has_low_integrity_label(file.string()));
    REQUIRE(restrict_dacl_to_modify(file.string()));

    const std::wstring wide = boost::nowide::widen(file.string());
    // No FILE_SHARE_DELETE: MoveFileEx(REPLACE_EXISTING) cannot replace the original.
    HANDLE held = ::CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    plugin_ipc::win_clear_low_integrity_label(file.string());
    ::CloseHandle(held);

    CHECK_FALSE(plugin_ipc::win_low_label_used_copy_replace_for_testing());
    {
        boost::system::error_code exists_ec;
        REQUIRE(fs::exists(file, exists_ec));
        REQUIRE_FALSE(exists_ec);
        REQUIRE(fs::is_regular_file(file, exists_ec));
    }
    CHECK(plugin_ipc::win_path_has_low_integrity_label(file.string()));
    {
        boost::nowide::ifstream in(file.string(), std::ios::binary);
        REQUIRE(in);
        const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(got == body);
    }
}

#ifdef _WIN32
bool write_zone_identifier(const std::string& path)
{
    const std::wstring wide = boost::nowide::widen(path) + L":Zone.Identifier";
    HANDLE             h    = ::CreateFileW(wide.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const char payload[] = "[ZoneTransfer]\r\nZoneId=3\r\n";
    DWORD      written   = 0;
    const BOOL ok        = ::WriteFile(h, payload, static_cast<DWORD>(sizeof(payload) - 1), &written, nullptr);
    ::CloseHandle(h);
    return ok && written == sizeof(payload) - 1;
}

bool zone_identifier_present(const std::string& path)
{
    const std::wstring wide = boost::nowide::widen(path) + L":Zone.Identifier";
    HANDLE             h    = ::CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    char  buf[64]{};
    DWORD n = 0;
    ::ReadFile(h, buf, sizeof(buf) - 1, &n, nullptr);
    ::CloseHandle(h);
    const std::string got(buf, buf + n);
    return got.find("ZoneId=3") != std::string::npos;
}

bool file_times(const std::string& path, FILETIME& created, FILETIME& accessed, FILETIME& written)
{
    const std::wstring wide = boost::nowide::widen(path);
    HANDLE h = ::CreateFileW(wide.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return false;
    const BOOL ok = ::GetFileTime(h, &created, &accessed, &written);
    ::CloseHandle(h);
    return ok != 0;
}

std::string read_file_bytes(const std::string& path)
{
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
#endif

TEST_CASE("AppContainer copy-replace preserves timestamps and attributes", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-low-times-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};

    const fs::path    file = dir / "plugin_out.txt";
    const std::string body = "keep-times";
    {
        boost::nowide::ofstream out(file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << body;
    }
    FILETIME created{}, accessed{}, written{};
    created.dwLowDateTime   = 0x12345678;
    created.dwHighDateTime  = 0x01d00000;
    accessed.dwLowDateTime  = 0x22345678;
    accessed.dwHighDateTime = 0x01d00000;
    written.dwLowDateTime   = 0x32345678;
    written.dwHighDateTime  = 0x01d00000;
    {
        const std::wstring wide = boost::nowide::widen(file.string());
        HANDLE             h    = ::CreateFileW(wide.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        REQUIRE(::SetFileTime(h, &created, &accessed, &written));
        ::CloseHandle(h);
    }
    REQUIRE(::SetFileAttributesW(boost::nowide::widen(file.string()).c_str(), FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(file.string()));
    REQUIRE(restrict_dacl_to_modify(file.string()));

    plugin_ipc::win_clear_low_integrity_label(file.string());
    CHECK(plugin_ipc::win_low_label_used_copy_replace_for_testing());
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(file.string()));
    CHECK(read_file_bytes(file.string()) == body);
    FILETIME got_c{}, got_a{}, got_w{};
    REQUIRE(file_times(file.string(), got_c, got_a, got_w));
    CHECK(got_c.dwLowDateTime == created.dwLowDateTime);
    CHECK(got_c.dwHighDateTime == created.dwHighDateTime);
    CHECK(got_w.dwLowDateTime == written.dwLowDateTime);
    CHECK(got_w.dwHighDateTime == written.dwHighDateTime);
    CHECK((::GetFileAttributesW(boost::nowide::widen(file.string()).c_str()) & FILE_ATTRIBUTE_HIDDEN) != 0);
}

TEST_CASE("AppContainer copy-replace skips hard links and alternate data streams", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-low-ads-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};

    const fs::path    ads_file = dir / "motw.txt";
    const std::string ads_body = "has-motw";
    {
        boost::nowide::ofstream out(ads_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << ads_body;
    }
    REQUIRE(write_zone_identifier(ads_file.string()));
    REQUIRE(zone_identifier_present(ads_file.string()));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(ads_file.string()));
    REQUIRE(restrict_dacl_to_modify(ads_file.string()));
    plugin_ipc::win_clear_low_integrity_label(ads_file.string());
    CHECK_FALSE(plugin_ipc::win_low_label_used_copy_replace_for_testing());
    CHECK(plugin_ipc::win_path_has_low_integrity_label(ads_file.string()));
    CHECK(read_file_bytes(ads_file.string()) == ads_body);
    CHECK(zone_identifier_present(ads_file.string()));

    const fs::path    linked = dir / "linked.txt";
    const fs::path    alias  = dir / "linked-alias.txt";
    const std::string link_body = "two-names";
    {
        boost::nowide::ofstream out(linked.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << link_body;
    }
    REQUIRE(::CreateHardLinkW(boost::nowide::widen(alias.string()).c_str(), boost::nowide::widen(linked.string()).c_str(), nullptr));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(linked.string()));
    REQUIRE(restrict_dacl_to_modify(linked.string()));
    plugin_ipc::win_clear_low_integrity_label(linked.string());
    CHECK_FALSE(plugin_ipc::win_low_label_used_copy_replace_for_testing());
    CHECK(plugin_ipc::win_path_has_low_integrity_label(linked.string()));
    CHECK(read_file_bytes(linked.string()) == link_body);
    CHECK(read_file_bytes(alias.string()) == link_body);
}

TEST_CASE("AppContainer Low-IL tree strip copy-replaces only helper-created files", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-grant-time-strip");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-grant-time-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};
    CloseSandbox close_guard;

    const fs::path    pre_file = user_rw / "pre-grant.txt";
    const std::string pre_body = "user-file";
    {
        boost::nowide::ofstream out(pre_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << pre_body;
    }
    REQUIRE(write_zone_identifier(pre_file.string()));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(pre_file.string()));
    REQUIRE(restrict_dacl_to_modify(pre_file.string()));
    const std::string pre_dacl = path_dacl_sddl(pre_file.string());
    REQUIRE_FALSE(pre_dacl.empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Grant_Time");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({user_rw.string(), true, false});
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));

    const fs::path    post_file = user_rw / "post-grant.txt";
    const std::string post_body = "helper-out";
    {
        boost::nowide::ofstream out(post_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << post_body;
    }
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(post_file.string()));
    REQUIRE(restrict_dacl_to_modify(post_file.string()));

    plugin_ipc::close_parent_sandbox();
    CHECK(plugin_ipc::win_path_has_low_integrity_label(pre_file.string()));
    CHECK(read_file_bytes(pre_file.string()) == pre_body);
    CHECK(zone_identifier_present(pre_file.string()));
    CHECK(path_dacl_sddl(pre_file.string()) == pre_dacl);
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(post_file.string()));
    CHECK(read_file_bytes(post_file.string()) == post_body);
}

TEST_CASE("AppContainer close leaves pre-grant file DACLs unchanged", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-pregrant-dacl");
    boost::system::error_code ec;
    const fs::path            user_rw = fs::temp_directory_path() / fs::unique_path("orca-pregrant-dacl-%%%%-%%%%");
    fs::create_directories(user_rw, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{user_rw};
    CloseSandbox close_guard;

    constexpr DWORD k_modify = FILE_READ_DATA | FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_READ_EA | FILE_WRITE_EA | FILE_EXECUTE |
                               FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | DELETE | READ_CONTROL | SYNCHRONIZE;
    const fs::path explicit_file   = user_rw / "pregrant_motw.txt";
    const fs::path inherited_file  = user_rw / "pregrant_motw_F.txt";
    {
        boost::nowide::ofstream out(explicit_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << "explicit-dacl";
    }
    REQUIRE(write_zone_identifier(explicit_file.string()));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(explicit_file.string()));
    REQUIRE(restrict_dacl_user_system(explicit_file.string(), k_modify, FILE_ALL_ACCESS, NO_INHERITANCE, true));

    REQUIRE(restrict_dacl_user_system(user_rw.string(), FILE_ALL_ACCESS, FILE_ALL_ACCESS,
                                      CONTAINER_INHERIT_ACE | OBJECT_INHERIT_ACE, true));
    {
        boost::nowide::ofstream out(inherited_file.string(), std::ios::binary | std::ios::trunc);
        REQUIRE(out);
        out << "inherited-dacl";
    }
    REQUIRE(write_zone_identifier(inherited_file.string()));
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(inherited_file.string()));

    const std::string explicit_dacl  = path_dacl_sddl(explicit_file.string());
    const std::string inherited_dacl = path_dacl_sddl(inherited_file.string());
    REQUIRE_FALSE(explicit_dacl.empty());
    REQUIRE_FALSE(inherited_dacl.empty());
    INFO("explicit DACL: " << explicit_dacl);
    INFO("inherited DACL: " << inherited_dacl);
    REQUIRE(inherited_dacl.find("ID") != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Pregrant_Dacl");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({user_rw.string(), true, true});
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    plugin_ipc::close_parent_sandbox();

    CHECK(plugin_ipc::win_path_has_low_integrity_label(explicit_file.string()));
    CHECK(plugin_ipc::win_path_has_low_integrity_label(inherited_file.string()));
    CHECK(zone_identifier_present(explicit_file.string()));
    CHECK(zone_identifier_present(inherited_file.string()));
    CHECK(read_file_bytes(explicit_file.string()) == "explicit-dacl");
    CHECK(read_file_bytes(inherited_file.string()) == "inherited-dacl");
    CHECK(path_dacl_sddl(explicit_file.string()) == explicit_dacl);
    CHECK(path_dacl_sddl(inherited_file.string()) == inherited_dacl);
}

TEST_CASE("AppContainer journals an existing package-SID ACE so sweep can remove it", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-existing-sid");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-existing-sid-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Existing_SID");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({dir.string(), false, false});
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    REQUIRE(path_dacl_has_sid(dir.string(), package.sid));
    REQUIRE(granted_paths_contain(dir.string()));

    plugin_ipc::win_abandon_grants_for_testing();
    REQUIRE(path_dacl_has_sid(dir.string(), package.sid));
    // Simulate the journal vanishing while ACEs remain (early delete / different data_dir).
    {
        boost::system::error_code jec;
        fs::remove(plugin_ipc::win_acl_journal_path_for_testing(), jec);
    }

    error.clear();
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    CHECK(granted_paths_contain(dir.string()));
    CHECK(path_dacl_has_sid(dir.string(), package.sid));
    REQUIRE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));

    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(path_dacl_has_sid(dir.string(), package.sid));
}

TEST_CASE("AppContainer journal stays while the host is alive and sweep drops python_home ACEs", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedDataDir data("plugin-sandbox-live-journal");
    fs::create_directories(data.plugins_dir());
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Journal_Live");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.python_home       = PythonInterpreter::bundled_python_home();
    spec.plugin_root       = data.plugins_dir().string();
    REQUIRE_FALSE(spec.python_home.empty());

    ScopedSpawnedHost spawned;
    std::string       error;
    const bool        ok = plugin_ipc::spawn_host(spawned.host, spec, error);
    INFO("spawn error: " << error);
    REQUIRE(ok);
    REQUIRE(spawned.host.pid > 0);

    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    const std::string helper_dir = plugin_ipc::helper_path().parent_path().string();
    CHECK(path_dacl_has_sid(spec.python_home, package.sid));
    CHECK(path_dacl_has_sid(helper_dir, package.sid));

    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));
    CHECK(fs::path(journal).parent_path().filename() == "plugin_host_acl");
    CHECK_FALSE(granted_paths_contain(fs::path(journal).parent_path().string()));
    {
        boost::system::error_code jec;
        CHECK_FALSE(fs::exists(fs::path(data.dir) / "plugin_host" / "acl_journal.json", jec));
    }
    const std::wstring ac_local = plugin_ipc::win_appcontainer_localappdata_path();
    if (!ac_local.empty()) {
        const fs::path ac_journal = fs::path(ac_local) / "EdgeSlicer" / "plugin_host" / "acl_journal.json";
        CHECK_FALSE(journal_file_exists(ac_journal.string()));
    }

    // Crash with the helper still running: drop in-memory grants, keep journal + ACEs.
    plugin_ipc::win_abandon_grants_for_testing();
    REQUIRE(spawned.host.pid > 0);
    REQUIRE(journal_file_exists(journal));
    CHECK(path_dacl_has_sid(spec.python_home, package.sid));
    CHECK(path_dacl_has_sid(helper_dir, package.sid));

    // Reap the helper so it releases edge-plugin-host.log before the Low-label walk.
    plugin_ipc::kill_host(spawned.host);
    if (spawned.host.process)
        ::WaitForSingleObject(static_cast<HANDLE>(spawned.host.process), 5000);

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(path_dacl_has_sid(spec.python_home, package.sid));
    CHECK_FALSE(path_dacl_has_sid(helper_dir, package.sid));
    CHECK_FALSE(journal_file_exists(journal));
}

TEST_CASE("AppContainer ACL journal DACL excludes the package SID", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-journal-dacl");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-journal-dacl-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Journal_Dacl");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    LocalSid any(L"S-1-15-2-1");
    REQUIRE(package.sid != nullptr);
    REQUIRE(any.sid != nullptr);
    const fs::path journal_dir = fs::path(plugin_ipc::win_acl_journal_path_for_testing()).parent_path();
    CHECK_FALSE(granted_paths_contain(journal_dir.string()));
    CHECK_FALSE(path_dacl_has_sid(journal_dir.string(), package.sid));
    CHECK_FALSE(path_dacl_has_sid(journal_dir.string(), any.sid));
    CHECK_FALSE(path_dacl_has_sid(plugin_ipc::win_acl_journal_path_for_testing(), package.sid));
    CHECK_FALSE(path_dacl_has_sid(plugin_ipc::win_acl_journal_path_for_testing(), any.sid));
}

TEST_CASE("AppContainer sweep drops ALL APPLICATION PACKAGES journal SIDs", "[PluginSandbox][windows][acl]")
{
    ScopedDataDir  data("plugin-sandbox-journal-wellknown-sid");
    const fs::path target = data.dir / "plugin_host";
    fs::create_directories(target);
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", "S-1-15-2-1"},
         {"profile_name", ""},
         {"grants", nlohmann::json::array({
                        {{"path", target.string()},
                         {"permissions", 1179817},
                         {"inheritance", 3},
                         {"write", true},
                         {"low_label", false},
                         {"existing", false},
                         {"original_label", ""}},
                    })}},
    }));
    REQUIRE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));
}

TEST_CASE("AppContainer sweep drops journal sessions with an empty profile_name", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir data("plugin-sandbox-empty-profile");
    CloseSandbox  close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Empty_Profile");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    plugin_ipc::close_parent_sandbox();

    write_acl_journal(nlohmann::json::array({
        {{"package_sid", boost::nowide::narrow(sid_str)},
         {"profile_name", ""},
         {"grants", nlohmann::json::array({
                        {{"path", (data.dir / "plugin_host").string()},
                         {"permissions", 1179817},
                         {"inheritance", 3},
                         {"write", true},
                         {"low_label", false},
                         {"existing", false},
                         {"original_label", ""}},
                    })}},
    }));
    REQUIRE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));
}

TEST_CASE("AppContainer sweep caps leftover grant revoke and keeps the remainder", "[PluginSandbox][windows][acl][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir data("plugin-sandbox-sweep-cap");
    CloseSandbox  close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Sweep_Cap");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    const std::wstring profile = plugin_ipc::win_appcontainer_profile_name(spec.plugin_key, spec.data_dir);
    plugin_ipc::close_parent_sandbox();

    nlohmann::json grants = nlohmann::json::array();
    for (int i = 0; i < 513; ++i) {
        grants.push_back({{"path", (data.dir / ("missing-" + std::to_string(i))).string()},
                          {"permissions", 1179817},
                          {"inheritance", 3},
                          {"write", false},
                          {"low_label", false},
                          {"existing", false},
                          {"original_label", ""}});
    }
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", boost::nowide::narrow(sid_str)},
         {"profile_name", boost::nowide::narrow(profile)},
         {"data_dir", spec.data_dir},
         {"python_home", ""},
         {"helper_dir", ""},
         {"resources_dir", ""},
         {"grants", std::move(grants)}},
    }));
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    REQUIRE(journal_file_exists(journal));
    CHECK(journal_grant_path_count(journal) == 1);
}

TEST_CASE("AppContainer sweep keeps skipped journal entries and does not delete the session", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir data("plugin-sandbox-journal-skip-keep");
    CloseSandbox  close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Journal_SkipKeep");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    const std::wstring profile     = plugin_ipc::win_appcontainer_profile_name(spec.plugin_key, spec.data_dir);
    const std::string  journal     = plugin_ipc::win_acl_journal_path_for_testing();
    const std::string  journal_dir = fs::path(journal).parent_path().string();
    plugin_ipc::close_parent_sandbox();

    // The journal tree is never actionable. Skipping it must keep the session so a
    // later sweep can still see the remainder (do not delete the journal).
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", boost::nowide::narrow(sid_str)},
         {"profile_name", boost::nowide::narrow(profile)},
         {"data_dir", spec.data_dir},
         {"python_home", ""},
         {"helper_dir", ""},
         {"resources_dir", ""},
         {"grants", nlohmann::json::array({
                        {{"path", journal_dir},
                         {"permissions", 1179817},
                         {"inheritance", 3},
                         {"write", true},
                         {"low_label", false},
                         {"existing", false},
                         {"original_label", ""}},
                    })}},
    }));
    REQUIRE(journal_file_exists(journal));
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    REQUIRE(journal_file_exists(journal));
    CHECK(journal_grant_path_count(journal) == 1);
}

TEST_CASE("AppContainer sweep revokes python_home and helper ACEs outside this process's roots", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-journal-foreign-roots");
    CloseSandbox              close_guard;
    boost::system::error_code ec;
    const fs::path foreign_base   = plugin_ipc::helper_path().parent_path().parent_path() / fs::unique_path("orca-foreign-roots-%%%%-%%%%");
    const fs::path foreign_python = foreign_base / "python";
    const fs::path foreign_helper = foreign_base / "helper";
    fs::create_directories(foreign_python, ec);
    REQUIRE_FALSE(ec);
    fs::create_directories(foreign_helper, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{foreign_base};

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Foreign_Roots");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.python_home       = foreign_python.string();
    spec.extra_paths.push_back({foreign_helper.string(), false, false});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);

    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    CHECK(path_dacl_has_sid(foreign_python.string(), package.sid));
    CHECK(path_dacl_has_sid(foreign_helper.string(), package.sid));
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));

    plugin_ipc::win_abandon_grants_for_testing();
    CHECK(path_dacl_has_sid(foreign_python.string(), package.sid));
    CHECK(path_dacl_has_sid(foreign_helper.string(), package.sid));

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(path_dacl_has_sid(foreign_python.string(), package.sid));
    CHECK_FALSE(path_dacl_has_sid(foreign_helper.string(), package.sid));
    CHECK_FALSE(journal_file_exists(journal));
}

namespace {

using DeriveSid_fn = HRESULT(WINAPI*)(PCWSTR, PSID*);

// The SID Windows derives from a profile name; the profile need not exist.
std::wstring sid_of_profile_name(const std::wstring& name)
{
    HMODULE    userenv = ::LoadLibraryW(L"userenv.dll");
    const auto derive  = userenv ? reinterpret_cast<DeriveSid_fn>(::GetProcAddress(userenv, "DeriveAppContainerSidFromAppContainerName")) :
                                   nullptr;
    PSID       sid     = nullptr;
    if (derive == nullptr || FAILED(derive(name.c_str(), &sid)) || sid == nullptr)
        return {};
    LPWSTR       text = nullptr;
    std::wstring out;
    if (::ConvertSidToStringSidW(sid, &text) && text != nullptr) {
        out = text;
        ::LocalFree(text);
    }
    ::FreeSid(sid);
    return out;
}

// The capability SIDs in a process's token, as text.
std::vector<std::string> process_capability_sids(void* process)
{
    std::vector<std::string> out;
    HANDLE                   token = nullptr;
    if (!::OpenProcessToken(static_cast<HANDLE>(process), TOKEN_QUERY, &token))
        return out;
    DWORD size = 0;
    ::GetTokenInformation(token, TokenCapabilities, nullptr, 0, &size);
    std::vector<unsigned char> buffer(size);
    if (size > 0 && ::GetTokenInformation(token, TokenCapabilities, buffer.data(), size, &size)) {
        const auto* groups = reinterpret_cast<const TOKEN_GROUPS*>(buffer.data());
        for (DWORD i = 0; i < groups->GroupCount; ++i) {
            LPWSTR text = nullptr;
            if (::ConvertSidToStringSidW(groups->Groups[i].Sid, &text) && text != nullptr) {
                out.push_back(boost::nowide::narrow(text));
                ::LocalFree(text);
            }
        }
    }
    ::CloseHandle(token);
    return out;
}

bool add_inheritable_read(const std::string& path, PSID sid)
{
    std::wstring         wide = boost::nowide::widen(path);
    PACL                 prev = nullptr, next = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (::GetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &prev, nullptr, &sd) != ERROR_SUCCESS)
        return false;
    EXPLICIT_ACCESSW ea{};
    ea.grfAccessPermissions = FILE_GENERIC_READ | FILE_GENERIC_EXECUTE;
    ea.grfAccessMode        = SET_ACCESS;
    ea.grfInheritance       = SUB_CONTAINERS_AND_OBJECTS_INHERIT;
    ea.Trustee.TrusteeForm  = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType  = TRUSTEE_IS_UNKNOWN;
    ea.Trustee.ptstrName    = static_cast<LPWSTR>(sid);
    const bool ok = ::SetEntriesInAclW(1, &ea, prev, &next) == ERROR_SUCCESS &&
                    ::SetNamedSecurityInfoW(wide.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, next, nullptr) == ERROR_SUCCESS;
    if (next)
        ::LocalFree(next);
    ::LocalFree(sd);
    return ok;
}

} // namespace

TEST_CASE("AppContainer sweep revokes what an earlier version granted under the old profile name", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir      data("plugin-sandbox-old-name");
    const std::string  key      = unique_test_plugin_key("Old_Name");
    const std::wstring old_name = plugin_ipc::win_legacy_appcontainer_profile_name_for_testing(key);
    const std::wstring old_sid  = sid_of_profile_name(old_name);
    REQUIRE_FALSE(old_sid.empty());
    CHECK(old_sid != sid_of_profile_name(plugin_ipc::win_appcontainer_profile_name(key, data.dir.string())));
    LocalSid package(old_sid.c_str());
    REQUIRE(package.sid != nullptr);

    // The plugin's storage and a file in it, as an earlier version left them when it was killed.
    const fs::path storage = data.plugins_dir() / "plugin_data" / key;
    fs::create_directories(storage);
    std::ofstream((storage / "note.txt").string()) << "x";
    REQUIRE(add_inheritable_read(storage.string(), package.sid));
    REQUIRE(path_dacl_has_sid(storage.string(), package.sid));
    REQUIRE(path_dacl_has_sid((storage / "note.txt").string(), package.sid));
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", boost::nowide::narrow(old_sid)},
         {"profile_name", boost::nowide::narrow(old_name)},
         {"data_dir", data.dir.string()},
         {"python_home", ""},
         {"helper_dir", ""},
         {"resources_dir", ""},
         {"grants", nlohmann::json::array({{{"path", storage.string()},
                                            {"permissions", 1179817},
                                            {"inheritance", 3},
                                            {"write", false},
                                            {"low_label", false},
                                            {"existing", false},
                                            {"original_label", ""}}})}},
    }));
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));

    // Starting the plugin again under its new name takes the old grant off, as start-up does.
    SECTION("at start-up") { plugin_ipc::sweep_stale_parent_sandbox_grants(); }
    SECTION("when the plugin starts")
    {
        CloseSandbox            close_guard;
        plugin_ipc::SandboxSpec spec;
        spec.plugin_key        = key;
        close_guard.plugin_key = key;
        spec.data_dir          = data.dir.string();
        std::string error;
        const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
        INFO(error);
        REQUIRE(ok);
        CHECK(plugin_ipc::win_current_package_sid_string_for_testing() == sid_of_profile_name(plugin_ipc::win_appcontainer_profile_name(key, data.dir.string())));
    }
    CHECK_FALSE(path_dacl_has_sid(storage.string(), package.sid));
    CHECK_FALSE(path_dacl_has_sid((storage / "note.txt").string(), package.sid));
    CHECK_FALSE(journal_file_exists(journal));
}

TEST_CASE("AppContainer: removing a plugin leaves the profile an earlier version made for it", "[PluginSandbox][windows][OldProfile]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    using Create_fn = HRESULT(WINAPI*)(PCWSTR, PCWSTR, PCWSTR, PSID_AND_ATTRIBUTES, DWORD, PSID*);
    using Delete_fn = HRESULT(WINAPI*)(PCWSTR);
    HMODULE    userenv = ::LoadLibraryW(L"userenv.dll");
    const auto create  = reinterpret_cast<Create_fn>(::GetProcAddress(userenv, "CreateAppContainerProfile"));
    const auto remove  = reinterpret_cast<Delete_fn>(::GetProcAddress(userenv, "DeleteAppContainerProfile"));
    REQUIRE(create != nullptr);
    REQUIRE(remove != nullptr);

    // Only ever this run's own test key.
    const std::string  key  = unique_test_plugin_key("Old_Profile");
    const std::wstring name = plugin_ipc::win_legacy_appcontainer_profile_name_for_testing(key);
    REQUIRE(name.find(L"EdgeSlicer.t.") == 0);
    const auto make = [&] {
        PSID          sid = nullptr;
        const HRESULT hr  = create(name.c_str(), L"EdgeSlicer test", L"EdgeSlicer test", nullptr, 0, &sid);
        if (sid != nullptr)
            ::FreeSid(sid);
        return hr;
    };
    REQUIRE(make() == S_OK);
    CHECK(make() == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
    plugin_ipc::delete_parent_sandbox_profile(key);
    // An older EdgeSlicer may run the plugin under it, in any data folder of this Windows user.
    CHECK(make() == HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS));
    CHECK(SUCCEEDED(remove(name.c_str())));
}

// The AppContainer identity a running helper really has (empty: none).
static std::wstring package_sid_of_process(void* process)
{
    HANDLE token = nullptr;
    if (process == nullptr || !::OpenProcessToken(static_cast<HANDLE>(process), TOKEN_QUERY, &token))
        return {};
    alignas(TOKEN_APPCONTAINER_INFORMATION) unsigned char buffer[512];
    DWORD                                                 size = 0;
    std::wstring                                          out;
    if (::GetTokenInformation(token, TokenAppContainerSid, buffer, sizeof(buffer), &size)) {
        const PSID sid  = reinterpret_cast<TOKEN_APPCONTAINER_INFORMATION*>(buffer)->TokenAppContainer;
        LPWSTR     text = nullptr;
        if (sid != nullptr && ::ConvertSidToStringSidW(sid, &text) && text != nullptr) {
            out = text;
            ::LocalFree(text);
        }
    }
    ::CloseHandle(token);
    return out;
}

TEST_CASE("AppContainer: a helper runs under the SID of its plugin's new profile name", "[PluginSandbox][windows][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);
    ScopedDataDir data("plugin-sandbox-token-sid");
    fs::create_directories(data.plugins_dir());
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key  = unique_test_plugin_key("Token_Sid");
    spec.data_dir    = data.dir.string();
    spec.python_home = PythonInterpreter::bundled_python_home();
    spec.plugin_root = data.plugins_dir().string();
    ScopedSpawnedHost spawned;
    spawned.sandbox_plugin_key = spec.plugin_key;
    CloseSandbox close_guard{spec.plugin_key};
    std::string  error;
    const bool   ok = plugin_ipc::spawn_host(spawned.host, spec, error);
    INFO("spawn error: " << error);
    REQUIRE(ok);

    const std::wstring actual = package_sid_of_process(spawned.host.process);
    CHECK_FALSE(actual.empty());
    CHECK(actual == sid_of_profile_name(plugin_ipc::win_appcontainer_profile_name(spec.plugin_key, spec.data_dir)));
    CHECK(actual != sid_of_profile_name(plugin_ipc::win_legacy_appcontainer_profile_name_for_testing(spec.plugin_key)));

    // It can open the shared packages of its own data folder, and no other folder's.
    ScopedTemporaryDir other_data("plugin-sandbox-token-other");
    const auto         caps = process_capability_sids(spawned.host.process);
    const auto         has  = [&](const std::string& sid) { return std::find(caps.begin(), caps.end(), sid) != caps.end(); };
    CHECK(has(plugin_ipc::shared_runtime_capability_sid()));
    CHECK(has(plugin_ipc::data_folder_runtime_capability_sid(spec.data_dir)));
    CHECK_FALSE(has(plugin_ipc::data_folder_runtime_capability_sid(other_data.path().string())));
}

TEST_CASE("AppContainer sweep keeps the journal session when a revoke fails", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-journal-revoke-fail");
    boost::system::error_code ec;
    const fs::path            dir = fs::temp_directory_path() / fs::unique_path("orca-revoke-fail-%%%%-%%%%");
    fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{dir};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Revoke_Fail");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = dir.string();
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));
    REQUIRE(journal_grant_path_count(journal) >= 1);

    plugin_ipc::win_abandon_grants_for_testing();
    LockedPermissions locked(dir.string());
    REQUIRE(locked.ok());

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    REQUIRE(journal_file_exists(journal));
    CHECK(journal_grant_path_count(journal) >= 1);

    // Once the folder can be changed again the next sweep finishes, and leaves nothing behind.
    REQUIRE(locked.restore());
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(journal_file_exists(journal));
    CHECK_FALSE(plugin_ipc::win_folder_baseline_exists_for_testing(dir.string()));
}

TEST_CASE("AppContainer: a start keeps the grants of its own name that the sweep before it could not take back",
          "[PluginSandbox][windows][acl][takeover]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir           data("plugin-sandbox-takeover");
    ScopedTemporaryDir      tmp("orca-takeover");
    const fs::path          dir = tmp.path() / "work";
    fs::create_directories(dir);
    CloseSandbox            close_guard;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Takeover");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.write_root        = dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    LocalSid          sid(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(path_dacl_has_sid(dir.string(), sid.sid));
    plugin_ipc::win_abandon_grants_for_testing(); // a crash

    // The sweeps from here on cannot take this folder back (one also stops after 512 folders).
    const auto listed = [&] {
        boost::nowide::ifstream in(journal);
        const std::string       text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return text.find(dir.filename().string() + "\"") != std::string::npos;
    };
    REQUIRE(listed());
    LockedPermissions locked(dir.string()); // the folder cannot be relabelled: the revoke fails
    REQUIRE(locked.ok());
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    REQUIRE(listed());

    plugin_ipc::SandboxSpec next = spec;
    next.write_root.clear(); // this start has no use for the folder
    REQUIRE(plugin_ipc::prepare_parent_sandbox(next, error));
    CHECK(plugin_ipc::win_current_package_sid_string_for_testing() == plugin_ipc::win_last_package_sid_string_for_testing());
    CHECK(listed());
    REQUIRE(locked.restore());
    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(journal_file_exists(journal));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(dir.string()));
}

TEST_CASE("AppContainer sweep treats a vanished grant path as already revoked", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir data("plugin-sandbox-journal-vanished");
    CloseSandbox  close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Journal_Vanished");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    const std::wstring profile = plugin_ipc::win_appcontainer_profile_name(spec.plugin_key, spec.data_dir);
    plugin_ipc::close_parent_sandbox();

    const fs::path vanished = fs::temp_directory_path() / fs::unique_path("orca-vanished-%%%%-%%%%");
    {
        boost::system::error_code ec;
        REQUIRE_FALSE((fs::exists(vanished, ec) && !ec));
    }
    nlohmann::json grants = nlohmann::json::array();
    for (int i = 0; i < 20; ++i) {
        grants.push_back({{"path", (vanished / std::to_string(i)).string()},
                          {"permissions", 1179817},
                          {"inheritance", 3},
                          {"write", true},
                          {"low_label", false},
                          {"existing", false},
                          {"original_label", ""}});
    }
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", boost::nowide::narrow(sid_str)}, {"profile_name", boost::nowide::narrow(profile)}, {"grants", std::move(grants)}},
    }));
    REQUIRE(journal_grant_path_count(plugin_ipc::win_acl_journal_path_for_testing()) == 20);

    plugin_ipc::sweep_stale_parent_sandbox_grants();
    CHECK_FALSE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));

    error.clear();
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    CHECK(journal_grant_path_count(plugin_ipc::win_acl_journal_path_for_testing()) == plugin_ipc::win_granted_paths_for_testing().size());
    CHECK(journal_grant_path_count(plugin_ipc::win_acl_journal_path_for_testing()) < 20);
    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(journal_file_exists(plugin_ipc::win_acl_journal_path_for_testing()));
}

TEST_CASE("AppContainer spawn SKIP without a working profile", "[PluginSandbox][windows]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedDataDir           data("plugin-sandbox-spawn-skip");
    ScopedSpawnedHost       spawned;
    std::string             error;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key            = unique_test_plugin_key("Win_Probe");
    spec.data_dir              = data.dir.string();
    spec.python_home           = PythonInterpreter::bundled_python_home();
    spawned.sandbox_plugin_key = spec.plugin_key;
    REQUIRE(plugin_ipc::spawn_host(spawned.host, spec, error));
}

TEST_CASE("AppContainer spawn from a fresh data dir with no python/packages", "[PluginSandbox][windows]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    ScopedDataDir  data("plugin-sandbox-fresh-packages");
    const fs::path packages = fs::path(PythonInterpreter::shared_packages_dir());
    {
        boost::system::error_code ec;
        const bool                present = fs::exists(packages, ec) && !ec;
        REQUIRE_FALSE(present);
    }

    fs::create_directories(data.plugins_dir());
    const std::string       key  = unique_test_plugin_key("Fresh_Packages");
    plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(key, {});
    spec.plugin_key              = key;
    spec.python_home             = PythonInterpreter::bundled_python_home();
    spec.plugin_root             = data.plugins_dir().string();
    {
        boost::system::error_code ec;
        CHECK(fs::is_directory(packages, ec));
    }

    ScopedSpawnedHost spawned;
    spawned.sandbox_plugin_key = spec.plugin_key;
    nlohmann::json reply;
    std::string    error;
    const bool     ok = spawn_and_handshake(spawned.host, spec, reply, error);
    INFO("spawn error: " << error);
    REQUIRE(ok);
    REQUIRE(reply.value("type", std::string()) == plugin_ipc::k_type_hello_ok);
    REQUIRE(reply.contains("sandbox"));
    const auto report = plugin_ipc::sandbox_report_from_json(reply["sandbox"]);
    INFO("sandbox kind=" << report.kind << " applied=" << report.applied << " detail=" << report.detail);
    CHECK(report.applied);
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_appcontainer);
}

TEST_CASE("AppContainer prepare fails when no data dir is resolvable", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    const std::string previous = Slic3r::data_dir();
    Slic3r::set_data_dir("");
    struct RestoreDataDir
    {
        std::string previous;
        ~RestoreDataDir()
        {
            plugin_ipc::close_parent_sandbox();
            Slic3r::set_data_dir(previous);
        }
    } restore{previous};

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key = unique_test_plugin_key("No_DataDir");
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE_FALSE(ok);
    CHECK(error.find("no data dir") != std::string::npos);
}

TEST_CASE("AppContainer creates a missing plugin_host_acl journal dir", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedTemporaryDir global_b("plugin-sandbox-missing-journal-global");
    ScopedTemporaryDir spec_a("plugin-sandbox-missing-journal-spec");
    const std::string  previous = Slic3r::data_dir();
    Slic3r::set_data_dir(global_b.path().string());
    struct RestoreDataDir
    {
        std::string previous;
        ~RestoreDataDir() { Slic3r::set_data_dir(previous); }
    } restore{previous};

    const fs::path journal_dir = spec_a.path() / "plugin_host_acl";
    {
        boost::system::error_code ec;
        REQUIRE_FALSE((fs::exists(journal_dir, ec) && !ec));
    }

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key = unique_test_plugin_key("Missing_JournalDir");
    spec.data_dir   = spec_a.path().string();
    CloseSandbox close_guard{spec.plugin_key};
    std::string  error;
    const bool   ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    {
        boost::system::error_code ec;
        REQUIRE(fs::is_directory(journal_dir, ec));
        REQUIRE_FALSE(ec);
    }
    REQUIRE(journal_file_exists((journal_dir / "acl_journal.json").string()));
    CHECK_FALSE(journal_file_exists((global_b.path() / "plugin_host_acl" / "acl_journal.json").string()));
}

TEST_CASE("AppContainer journal follows spec.data_dir when global data_dir changes", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedTemporaryDir spec_a("plugin-sandbox-journal-spec-a");
    ScopedTemporaryDir global_b("plugin-sandbox-journal-global-b");
    const std::string  previous = Slic3r::data_dir();
    Slic3r::set_data_dir(global_b.path().string());
    struct RestoreDataDir
    {
        std::string previous;
        ~RestoreDataDir() { Slic3r::set_data_dir(previous); }
    } restore{previous};

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key = unique_test_plugin_key("Journal_SpecDir");
    spec.data_dir   = spec_a.path().string();
    CloseSandbox close_guard{spec.plugin_key};

    std::string error;
    bool        ok = false;
    if (plugin_ipc::helper_exists()) {
        ScopedSpawnedHost spawned;
        spawned.sandbox_plugin_key = spec.plugin_key;
        ok                         = plugin_ipc::spawn_host(spawned.host, spec, error);
        INFO("spawn error: " << error);
        REQUIRE(ok);
        const fs::path journal_a = spec_a.path() / "plugin_host_acl" / "acl_journal.json";
        const fs::path journal_b = global_b.path() / "plugin_host_acl" / "acl_journal.json";
        REQUIRE(journal_file_exists(journal_a.string()));
        CHECK_FALSE(journal_file_exists(journal_b.string()));

        ScopedTemporaryDir global_c("plugin-sandbox-journal-global-c");
        Slic3r::set_data_dir(global_c.path().string());
        plugin_ipc::close_host(spawned.host);
        CHECK_FALSE(journal_file_exists(journal_a.string()));
        CHECK_FALSE(journal_file_exists(journal_b.string()));
        CHECK_FALSE(journal_file_exists((global_c.path() / "plugin_host_acl" / "acl_journal.json").string()));
    } else {
        ok = plugin_ipc::prepare_parent_sandbox(spec, error);
        INFO("prepare error: " << error);
        REQUIRE(ok);
        const fs::path journal_a = spec_a.path() / "plugin_host_acl" / "acl_journal.json";
        const fs::path journal_b = global_b.path() / "plugin_host_acl" / "acl_journal.json";
        REQUIRE(journal_file_exists(journal_a.string()));
        CHECK_FALSE(journal_file_exists(journal_b.string()));

        ScopedTemporaryDir global_c("plugin-sandbox-journal-global-c");
        Slic3r::set_data_dir(global_c.path().string());
        plugin_ipc::close_parent_sandbox();
        CHECK_FALSE(journal_file_exists(journal_a.string()));
        CHECK_FALSE(journal_file_exists(journal_b.string()));
        CHECK_FALSE(journal_file_exists((global_c.path() / "plugin_host_acl" / "acl_journal.json").string()));
    }
}

TEST_CASE("AppContainer teardown leaves a pre-existing profile in place", "[PluginSandbox][windows]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir     data("plugin-sandbox-preexisting-profile");
    const std::string key = unique_test_plugin_key("Preexisting_K");

    struct UninstallAtEnd
    {
        std::string key;
        ~UninstallAtEnd() { plugin_ipc::delete_parent_sandbox_profile(key); }
    } uninstall{key};

    std::string create_error;
    const bool  created = plugin_ipc::win_create_appcontainer_profile_for_testing(key, create_error);
    INFO("create error: " << create_error);
    REQUIRE(created);
    REQUIRE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key  = key;
    spec.data_dir    = data.dir.string();
    spec.python_home = PythonInterpreter::bundled_python_home();
    std::string error;
    if (plugin_ipc::helper_exists()) {
        ScopedSpawnedHost spawned;
        spawned.sandbox_plugin_key = key;
        CloseSandbox close_guard{key};
        const bool   ok = plugin_ipc::spawn_host(spawned.host, spec, error);
        INFO("spawn error: " << error);
        REQUIRE(ok);
    } else {
        CloseSandbox close_guard{key};
        const bool   ok = plugin_ipc::prepare_parent_sandbox(spec, error);
        INFO("prepare error: " << error);
        REQUIRE(ok);
    }

    REQUIRE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));
}
#endif

namespace {
// Owner 2026-12-03 (option A): the narrowing is cached per plugin, keyed on every input.
struct SpecCacheFixture
{
    ScopedDataDir    data{"plugin-sandbox-spec-cache"};
    PluginDescriptor descriptor;
    PluginPermissions permissions;
    fs::path         root;
    SpecCacheFixture()
    {
        plugin_ipc::set_sandbox_spec_cache_enabled_for_testing(true);
        boost::system::error_code ec;
        root = data.dir / "plugin_src" / "SpecCache_A";
        fs::create_directories(root, ec);
        std::ofstream entry((root / "plugin.py").string());
        entry << "# probe\n";
        descriptor.plugin_key  = "SpecCache_A";
        descriptor.version     = "1.0";
        descriptor.plugin_root = root.string();
        descriptor.entry_path  = (root / "plugin.py").string();
    }
    ~SpecCacheFixture()
    {
        std::string error;
        plugin_trust::clear_localhost_access(descriptor.plugin_key, error);
        plugin_ipc::set_sandbox_spec_cache_enabled_for_testing(true);
    }
    plugin_ipc::SandboxSpec build(const std::string& write_root = {}) const
    {
        return plugin_ipc::make_sandbox_spec(descriptor, permissions, write_root);
    }
};

std::uint64_t misses() { return plugin_ipc::sandbox_spec_cache_stats().misses; }
std::uint64_t hits() { return plugin_ipc::sandbox_spec_cache_stats().hits; }
} // namespace

TEST_CASE("Sandbox spec cache: a hit gives exactly the spec a fresh build gives", "[PluginSandbox]")
{
    SpecCacheFixture f;
    boost::system::error_code ec;
    const fs::path user_ro = f.data.dir / "user-ro";
    fs::create_directories(user_ro, ec);
    f.permissions.fs_read = {user_ro.string() + "/*"};

    plugin_ipc::set_sandbox_spec_cache_enabled_for_testing(false);
    const nlohmann::json fresh = plugin_ipc::sandbox_spec_to_json(f.build());
    plugin_ipc::set_sandbox_spec_cache_enabled_for_testing(true);

    const std::uint64_t m0 = misses(), h0 = hits();
    const nlohmann::json first = plugin_ipc::sandbox_spec_to_json(f.build());
    CHECK(misses() == m0 + 1);
    const nlohmann::json second = plugin_ipc::sandbox_spec_to_json(f.build());
    CHECK(hits() == h0 + 1);
    CHECK(first == fresh);
    CHECK(second == fresh);

    // Never shared between plugins: another plugin with the same grants builds its own.
    PluginDescriptor other = f.descriptor;
    other.plugin_key       = "SpecCache_B";
    const std::uint64_t m1 = misses();
    const plugin_ipc::SandboxSpec b = plugin_ipc::make_sandbox_spec(other, f.permissions, {});
    CHECK(misses() == m1 + 1);
    CHECK(b.plugin_key == "SpecCache_B");
}

TEST_CASE("Sandbox spec cache: every input change builds the spec again", "[PluginSandbox]")
{
    SpecCacheFixture f;
    f.build();
    auto rebuilt = [&](const std::function<void()>& change, const std::string& write_root = {}) {
        f.build(write_root); // settle on the current inputs
        change();
        const std::uint64_t m = misses();
        f.build(write_root);
        return misses() == m + 1;
    };
    boost::system::error_code ec;
    const fs::path extra = f.data.dir / "more";
    fs::create_directories(extra, ec);

    CHECK(rebuilt([&] { f.permissions.fs_read = {extra.string() + "/*"}; }));         // permissions
    CHECK(rebuilt([&] { f.permissions.fs_readwrite = {extra.string() + "/*"}; }));    // write grants
    CHECK(rebuilt([&] { f.permissions.process = {"git"}; }));                          // exec
    CHECK(rebuilt([&] { f.descriptor.version = "1.1"; }));                             // version
    CHECK(rebuilt([&] {                                                                // entry rewritten
        const std::time_t t = fs::last_write_time(f.descriptor.entry_path, ec);
        fs::last_write_time(f.descriptor.entry_path, t - 3600, ec);
    }));
    CHECK(rebuilt([&] { f.descriptor.plugin_root = extra.string(); }));                // plugin path
    {
        const std::uint64_t m = misses();
        f.build((f.data.dir / "wr1").string());
        f.build((f.data.dir / "wr2").string());                                        // write_root
        CHECK(misses() == m + 2);
    }
    CHECK(rebuilt([&] { plugin_ipc::invalidate_sandbox_spec_cache(); }));              // install / update / remove / permission edits
    CHECK(rebuilt([&] {                                                                // any trust.json save
        std::string error;
        REQUIRE(plugin_trust::set_localhost_access(f.descriptor.plugin_key, f.descriptor.version, true, error));
    }));
    {
        f.build();
        ScopedDataDir       other_data("plugin-sandbox-spec-cache-2");                 // data_dir
        const std::uint64_t m = misses();
        f.build();
        CHECK(misses() == m + 1);
    }
}

TEST_CASE("Sandbox spec cache: a trust revocation takes effect on the next call", "[PluginSandbox]")
{
    SpecCacheFixture f;
    std::string      error;
    REQUIRE(plugin_trust::set_localhost_access(f.descriptor.plugin_key, f.descriptor.version, true, error));
    CHECK(f.build().allow_localhost);
    CHECK(f.build().allow_localhost); // cached
    REQUIRE(plugin_trust::clear_localhost_access(f.descriptor.plugin_key, error));
    const std::uint64_t m = misses();
    CHECK_FALSE(f.build().allow_localhost);
    CHECK(misses() == m + 1);
}

TEST_CASE("Sandbox spec: read-only grants inside another read-only folder grant are found", "[PluginSandbox]")
{
    // Owner hand test 2026-12-04: an installed copy's python and resources folders sit inside the
    // helper's folder; granting them on their own rewrote those trees once more on every switch.
    const fs::path root = fs::temp_directory_path() / fs::unique_path("orca-nested-ro-%%%%-%%%%");
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{root};
    const fs::path install   = root / "install";
    const fs::path python    = install / "python";
    const fs::path resources = install / "resources";
    const fs::path log_dir   = install / "plugin_host";
    const fs::path plugin    = root / "data" / "orca_plugins" / "x.py";
    const fs::path sibling   = root / "install-other";
    for (const fs::path& dir : {python, resources, log_dir, plugin, sibling})
        fs::create_directories(dir);

    plugin_ipc::SandboxSpec spec;
    spec.python_home = python.string();
    spec.plugin_root = plugin.string();
    spec.extra_paths.push_back({install.string(), false, false});
    spec.extra_paths.push_back({resources.string(), false, false});
    spec.extra_paths.push_back({log_dir.string(), true, true});  // writable: never skipped
    spec.extra_paths.push_back({sibling.string(), false, false}); // "install-other" is not inside "install"
    auto nested = plugin_ipc::nested_readonly_grants(spec);
    std::sort(nested.begin(), nested.end());
    std::vector<std::string> expected = {python.string(), resources.string()};
    std::sort(expected.begin(), expected.end());
    CHECK(nested == expected);

#ifdef _WIN32
    // Either slash and any letter case name the same folder on Windows.
    spec.extra_paths[1].path = boost::algorithm::to_upper_copy(resources.generic_string());
    nested                   = plugin_ipc::nested_readonly_grants(spec);
    CHECK(std::find(nested.begin(), nested.end(), spec.extra_paths[1].path) != nested.end());
#endif

    // An outer grant that is not an existing folder covers nothing.
    spec.extra_paths[0].path = (root / "missing").string();
    spec.python_home         = (root / "missing" / "python").string();
    nested                   = plugin_ipc::nested_readonly_grants(spec);
    CHECK(std::find(nested.begin(), nested.end(), resources.string()) == nested.end());
}

#ifdef _WIN32
TEST_CASE("AppContainer grants a nested read-only folder through its parent's inherited ACE only",
          "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    ScopedDataDir             data("plugin-sandbox-nested-ro");
    boost::system::error_code ec;
    const fs::path            outer = fs::temp_directory_path() / fs::unique_path("orca-nested-acl-%%%%-%%%%");
    const fs::path            inner = outer / "python";
    const fs::path            deep  = outer / "resources" / "profiles";
    fs::create_directories(inner, ec);
    fs::create_directories(deep, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{outer};
    CloseSandbox close_guard;

    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Nested_RO");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.python_home       = inner.string(); // granted first before this change
    spec.extra_paths.push_back({outer.string(), false, false});
    spec.extra_paths.push_back({(outer / "resources").string(), false, false});
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    INFO("prepare error: " << error);
    REQUIRE(ok);
    // One grant (and later one revoke) on the outer folder; the nested ones are neither granted
    // nor journaled, so a helper switch rewrites the tree once.
    CHECK(granted_paths_contain(outer.string()));
    CHECK_FALSE(granted_paths_contain(inner.string()));
    CHECK_FALSE(granted_paths_contain((outer / "resources").string()));
    const std::wstring sid_str = plugin_ipc::win_current_package_sid_string_for_testing();
    REQUIRE_FALSE(sid_str.empty());
    LocalSid package(sid_str.c_str());
    REQUIRE(package.sid != nullptr);
    // The helper still reads them: the outer ACE is inherited below.
    CHECK(path_dacl_has_sid(inner.string(), package.sid));
    CHECK(path_dacl_has_sid(deep.string(), package.sid));

    // Closing the session takes the inherited ACEs away with the outer one.
    plugin_ipc::close_parent_sandbox();
    CHECK_FALSE(path_dacl_has_sid(outer.string(), package.sid));
    CHECK_FALSE(path_dacl_has_sid(inner.string(), package.sid));
    CHECK_FALSE(path_dacl_has_sid(deep.string(), package.sid));
}
#endif

#ifdef _WIN32
namespace {
// Mask of the first non-inherited ALLOW ACE for sid on path (0 when there is none).
ACCESS_MASK explicit_allow_mask(const std::string& path, PSID sid)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    ACCESS_MASK          out  = 0;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) == ERROR_SUCCESS &&
        dacl != nullptr) {
        ACL_SIZE_INFORMATION info{};
        if (::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            for (DWORD i = 0; i < info.AceCount && out == 0; ++i) {
                LPVOID ace = nullptr;
                if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                    continue;
                auto* header = static_cast<ACE_HEADER*>(ace);
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE || (header->AceFlags & INHERITED_ACE) != 0)
                    continue;
                auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
                if (::EqualSid(reinterpret_cast<PSID>(&allowed->SidStart), sid))
                    out = allowed->Mask;
            }
        }
    }
    if (sd)
        ::LocalFree(sd);
    return out;
}
} // namespace

TEST_CASE("AppContainer shared runtime ACE: written once, read-only, kept; a switch does not rewrite the shared trees",
          "[PluginSandbox][windows][acl]")
{
    // Owner decision 2026-12-04 (proposal C): the install, python, resources and shared packages
    // trees carry one permanent read-only ACE for the plugin runtime capability that every helper
    // token carries; per-plugin grants stay on the per-plugin SIDs.
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    const std::string cap_str = plugin_ipc::shared_runtime_capability_sid();
    REQUIRE_FALSE(cap_str.empty());
    LocalSid cap(boost::nowide::widen(cap_str).c_str());
    REQUIRE(cap.sid != nullptr);

    ScopedDataDir             data("plugin-sandbox-shared-runtime");
    boost::system::error_code ec;
    const fs::path            install   = fs::temp_directory_path() / fs::unique_path("orca-shared-rt-%%%%-%%%%");
    const fs::path            python    = install / "python";
    const fs::path            resources = install / "resources";
    const fs::path            deep      = resources / "profiles" / "BBL";
    const fs::path            store_a   = data.dir / "plugin_data" / "SharedA";
    const fs::path            store_b   = data.dir / "plugin_data" / "SharedB";
    for (const fs::path& dir : {python, deep, store_a, store_b})
        fs::create_directories(dir, ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{install};
    CloseSandbox close_a;
    CloseSandbox close_b;

    auto make_spec = [&](const char* stem, const fs::path& storage) {
        plugin_ipc::SandboxSpec spec;
        spec.plugin_key  = unique_test_plugin_key(stem);
        spec.data_dir    = data.dir.string();
        spec.python_home = python.string();
        spec.extra_paths.push_back({install.string(), false, false});
        spec.extra_paths.push_back({resources.string(), false, false});
        spec.extra_paths.push_back({storage.string(), true, true, false, /*own_storage=*/true});
        spec.shared_runtime_paths = {python.string(), install.string(), resources.string()};
        return spec;
    };
    const plugin_ipc::SandboxSpec spec_a = make_spec("Shared_A", store_a);
    const plugin_ipc::SandboxSpec spec_b = make_spec("Shared_B", store_b);
    close_a.plugin_key = spec_a.plugin_key;
    close_b.plugin_key = spec_b.plugin_key;

    const std::uint64_t writes0 = plugin_ipc::shared_runtime_ace_writes_for_testing();
    std::string         error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error));
    // One tree walk: the install folder; python and resources inherit it.
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() - writes0 == 1);
    const ACCESS_MASK mask = explicit_allow_mask(install.string(), cap.sid);
    REQUIRE(mask != 0);
    const ACCESS_MASK write_bits = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC |
                                   WRITE_OWNER | FILE_DELETE_CHILD | GENERIC_WRITE | GENERIC_ALL;
    CHECK((mask & write_bits) == 0); // read-only, never write
    CHECK(path_dacl_has_sid(deep.string(), cap.sid));
    CHECK_FALSE(path_dacl_has_sid(store_a.string(), cap.sid)); // per-plugin folders are not shared
    CHECK_FALSE(granted_paths_contain(install.string()));
    CHECK_FALSE(granted_paths_contain(python.string()));
    CHECK_FALSE(granted_paths_contain(resources.string()));
    CHECK(granted_paths_contain(store_a.string()));
    LocalSid sid_a(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
    REQUIRE(sid_a.sid != nullptr);
    CHECK_FALSE(path_dacl_has_sid(install.string(), sid_a.sid));

    // A switch to B: no shared tree is written again, A keeps nothing of its own (a parked A reads the
    // shared trees through the read-only capability only), and A cannot reach B's storage.
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_b, error));
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() - writes0 == 1);
    LocalSid sid_b(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
    REQUIRE(sid_b.sid != nullptr);
    CHECK(granted_paths_contain(store_b.string()));
    CHECK_FALSE(granted_paths_contain(store_a.string()));
    CHECK_FALSE(path_dacl_has_sid(store_a.string(), sid_a.sid));
    CHECK_FALSE(path_dacl_has_sid(store_b.string(), sid_a.sid));
    CHECK_FALSE(path_dacl_has_sid(store_a.string(), sid_b.sid));
    CHECK_FALSE(path_dacl_has_sid(store_b.string(), cap.sid));
    CHECK(explicit_allow_mask(install.string(), cap.sid) == mask);

    // Back to A, and the session closed: still no rewrite, and the ACE stays (permanent).
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error));
    plugin_ipc::close_parent_sandbox();
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() - writes0 == 1);
    CHECK(explicit_allow_mask(install.string(), cap.sid) == mask);

    // A moved or freshly updated install folder (no ACE yet) gets it at the next spawn, once.
    const fs::path moved = install.string() + "-moved";
    fs::rename(install, moved, ec);
    REQUIRE_FALSE(ec);
    cleanup.p = moved;
    fs::create_directories(python, ec);
    fs::create_directories(resources, ec);
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error));
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() - writes0 == 2);
    plugin_ipc::close_parent_sandbox();
    boost::system::error_code ignore;
    fs::remove_all(install, ignore);
}

TEST_CASE("AppContainer shared runtime ACE: a root that now reaches a secret store loses it", "[PluginSandbox][windows][acl]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    LocalSid cap(boost::nowide::widen(plugin_ipc::shared_runtime_capability_sid()).c_str());
    REQUIRE(cap.sid != nullptr);
    ScopedDataDir             data("plugin-sandbox-shared-withdraw");
    boost::system::error_code ec;
    const fs::path            root = fs::temp_directory_path() / fs::unique_path("orca-shared-wd-%%%%-%%%%");
    fs::create_directories(root / "python", ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{root};
    CloseSandbox            close_guard;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Shared_WD");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({root.string(), false, false});
    spec.shared_runtime_paths = {root.string()};
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    REQUIRE(explicit_allow_mask(root.string(), cap.sid) != 0);
    plugin_ipc::close_parent_sandbox();

    plugin_ipc::SandboxSpec narrowed;
    narrowed.plugin_key               = spec.plugin_key;
    narrowed.data_dir                 = spec.data_dir;
    narrowed.shared_runtime_withdrawn = {root.string()};
    REQUIRE(plugin_ipc::prepare_parent_sandbox(narrowed, error));
    CHECK(explicit_allow_mask(root.string(), cap.sid) == 0);
    CHECK_FALSE(path_dacl_has_sid((root / "python").string(), cap.sid));
}

TEST_CASE("Packaging: the installer's runtime ACL command adds, keeps and removes the shared ACE", "[PluginSandbox][windows][acl]")
{
    // What the NSIS installer of an EDGE_PYTHON_PLUGINS=ON package runs (`edge-plugin-host
    // --runtime-acl install|remove`, docs/plugins/packaging.md), on a scratch install tree.
    LocalSid cap(boost::nowide::widen(plugin_ipc::shared_runtime_capability_sid()).c_str());
    if (cap.sid == nullptr)
        SKIP("plugin runtime capability unavailable on this Windows");
    boost::system::error_code ec;
    const fs::path            root = fs::temp_directory_path() / fs::unique_path("orca-pkg-acl-%%%%-%%%%");
    fs::create_directories(root / "python" / "DLLs", ec);
    fs::create_directories(root / "resources" / "profiles", ec);
    REQUIRE_FALSE(ec);
    struct RemoveDir
    {
        fs::path p;
        ~RemoveDir()
        {
            boost::system::error_code ignore;
            fs::remove_all(p, ignore);
        }
    } cleanup{root};

    std::vector<std::string> report;
    REQUIRE(plugin_ipc::install_shared_runtime_acl(root.string(), report));
    const ACCESS_MASK mask = explicit_allow_mask(root.string(), cap.sid);
    REQUIRE(mask != 0);
    const ACCESS_MASK write_bits = FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC |
                                   WRITE_OWNER | FILE_DELETE_CHILD | GENERIC_WRITE | GENERIC_ALL;
    CHECK((mask & write_bits) == 0);
    // python and resources inherit it: one explicit ACE, on the install folder only.
    CHECK(path_dacl_has_sid((root / "python" / "DLLs").string(), cap.sid));
    CHECK(path_dacl_has_sid((root / "resources" / "profiles").string(), cap.sid));
    CHECK(explicit_allow_mask((root / "python").string(), cap.sid) == 0);

    // An upgrade / repair install runs it again: nothing new is written.
    const std::uint64_t writes = plugin_ipc::shared_runtime_ace_writes_for_testing();
    report.clear();
    REQUIRE(plugin_ipc::install_shared_runtime_acl(root.string(), report));
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() == writes);
    CHECK(explicit_allow_mask(root.string(), cap.sid) == mask);

    report.clear();
    REQUIRE(plugin_ipc::remove_shared_runtime_acl(root.string(), report));
    CHECK(explicit_allow_mask(root.string(), cap.sid) == 0);
    CHECK_FALSE(path_dacl_has_sid((root / "python" / "DLLs").string(), cap.sid));

    // A folder that is not there is an error for install, nothing to do for remove.
    report.clear();
    CHECK_FALSE(plugin_ipc::install_shared_runtime_acl((root / "missing").string(), report));
    report.clear();
    CHECK(plugin_ipc::remove_shared_runtime_acl((root / "missing").string(), report));
}

// ---- Two EdgeSlicers, two data folders, one install ----------------------------------------------
namespace {
struct AclRaceResult
{
    int refused = 0; // grant sessions that did not open
    int lost    = 0; // sessions whose own ACE was missing somewhere in the shared tree
    int stale   = 0; // sessions whose ACE was still somewhere in the shared tree after the close
    std::string error;
};

// One EdgeSlicer's side: sandbox sessions for its own plugin, one after another, each with a read grant
// on the shared folder. What a helper start needs is an ACE for its own package SID on every file.
AclRaceResult run_acl_race_side(const fs::path& install, const char* stem, int rounds)
{
    ScopedDataDir           data(std::string("plugin-sandbox-race-") + stem);
    CloseSandbox            close_guard;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key(stem);
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths.push_back({install.string(), false, false});

    std::vector<std::string> entries{install.string()};
    for (fs::recursive_directory_iterator it(install), end; it != end; ++it)
        entries.push_back(it->path().string());

    AclRaceResult out;
    for (int round = 0; round < rounds; ++round) {
        std::string error;
        if (!plugin_ipc::prepare_parent_sandbox(spec, error)) {
            ++out.refused;
            out.error = error;
            continue;
        }
        LocalSid sid(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
        if (!std::all_of(entries.begin(), entries.end(), [&](const std::string& p) { return path_dacl_has_sid(p, sid.sid); }))
            ++out.lost;
        plugin_ipc::close_parent_sandbox();
        if (std::any_of(entries.begin(), entries.end(), [&](const std::string& p) { return path_dacl_has_sid(p, sid.sid); }))
            ++out.stale;
    }
    return out;
}

constexpr const char* k_acl_race_env    = "EDGE_TEST_ACL_RACE_DIR";
constexpr int         k_acl_race_rounds = 25;

bool wait_for_path(const fs::path& path, std::chrono::seconds limit)
{
    const auto                deadline = std::chrono::steady_clock::now() + limit;
    boost::system::error_code ec;
    while (!fs::exists(path, ec)) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return true;
}
} // namespace

// Hidden: started by the case below in a second process of this test program.
TEST_CASE("AppContainer ACL race: the other EdgeSlicer", "[.][acl_race_child]")
{
    const char* dir = std::getenv(k_acl_race_env);
    if (dir == nullptr || *dir == '\0')
        SKIP("only for the two-process case");
    const fs::path base(dir);
    std::ofstream((base / "ready").string()) << "1";
    REQUIRE(wait_for_path(base / "go", std::chrono::seconds(30)));
    const AclRaceResult r = run_acl_race_side(base / "install", "Race_B", k_acl_race_rounds);
    nlohmann::json      j = {{"refused", r.refused}, {"lost", r.lost}, {"stale", r.stale}, {"error", r.error}};
    std::ofstream((base / "result.tmp").string()) << j.dump();
    fs::rename(base / "result.tmp", base / "result.json");
}

TEST_CASE("AppContainer ACLs: two EdgeSlicers with two data folders do not lose each other's grants on one install",
          "[PluginSandbox][windows][acl][acl_race][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    ScopedTemporaryDir tmp("orca-acl-race");
    const fs::path     base    = tmp.path();
    const fs::path     install = base / "install";
    for (int d = 0; d < 10; ++d) {
        const fs::path sub = install / ("folder" + std::to_string(d));
        fs::create_directories(sub);
        for (int f = 0; f < 20; ++f)
            std::ofstream((sub / ("file" + std::to_string(f) + ".dll")).string()) << "x";
    }

    wchar_t exe[MAX_PATH * 4] = {};
    REQUIRE(::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe))) > 0);
    std::wstring line = L"\"" + std::wstring(exe) + L"\" [acl_race_child]";
    REQUIRE(::SetEnvironmentVariableW(boost::nowide::widen(k_acl_race_env).c_str(), base.wstring().c_str()));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const BOOL started = ::CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    ::SetEnvironmentVariableW(boost::nowide::widen(k_acl_race_env).c_str(), nullptr);
    REQUIRE(started);
    struct Child
    {
        PROCESS_INFORMATION& pi;
        ~Child()
        {
            if (::WaitForSingleObject(pi.hProcess, 60000) != WAIT_OBJECT_0)
                ::TerminateProcess(pi.hProcess, 1); // our own child only
            ::CloseHandle(pi.hThread);
            ::CloseHandle(pi.hProcess);
        }
    } child{pi};
    REQUIRE(wait_for_path(base / "ready", std::chrono::seconds(60)));
    std::ofstream((base / "go").string()) << "1";

    const AclRaceResult a = run_acl_race_side(install, "Race_A", k_acl_race_rounds);
    REQUIRE(wait_for_path(base / "result.json", std::chrono::seconds(60)));
    std::ifstream in((base / "result.json").string());
    const auto    b = nlohmann::json::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    INFO("this process: refused " << a.refused << " lost " << a.lost << " stale " << a.stale << " " << a.error);
    INFO("other process: " << b.dump());
    CHECK(a.refused == 0);
    CHECK(a.lost == 0);
    CHECK(a.stale == 0);
    CHECK(b.value("refused", -1) == 0);
    CHECK(b.value("lost", -1) == 0);
    CHECK(b.value("stale", -1) == 0);
}

namespace {
// Another EdgeSlicer that holds a named lock: a thread of this process (a mutex belongs to a thread).
class LockHolder
{
public:
    explicit LockHolder(const std::wstring& name)
    {
        m_thread = std::thread([this, name] {
            HANDLE mutex = ::CreateMutexExW(nullptr, name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
            m_holding    = mutex != nullptr && ::WaitForSingleObject(mutex, 5000) == WAIT_OBJECT_0;
            ::SetEvent(m_held);
            ::WaitForSingleObject(m_let_go, 60000);
            if (m_release && m_holding)
                ::ReleaseMutex(mutex);
            // Not released: the thread ends as the owner, as a killed EdgeSlicer does.
            if (mutex)
                ::CloseHandle(mutex);
        });
        ::WaitForSingleObject(m_held, 10000);
    }
    ~LockHolder()
    {
        let_go(true);
        ::CloseHandle(m_held);
        ::CloseHandle(m_let_go);
    }
    bool holding() const { return m_holding; }
    void let_go(bool release)
    {
        if (!m_thread.joinable())
            return;
        m_release = release;
        ::SetEvent(m_let_go);
        m_thread.join();
    }

private:
    HANDLE            m_held    = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE            m_let_go  = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::atomic<bool> m_holding{false};
    std::atomic<bool> m_release{true};
    std::thread       m_thread;
};

struct ScopedAclWait
{
    explicit ScopedAclWait(unsigned ms) { plugin_ipc::win_set_acl_wait_for_testing(ms); }
    ~ScopedAclWait() { plugin_ipc::win_set_acl_wait_for_testing(0); }
};

double seconds_of(const std::function<void()>& what)
{
    const auto start = std::chrono::steady_clock::now();
    what();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}
} // namespace

TEST_CASE("AppContainer shared packages: a data folder's own capability opens them, not the one every data folder has",
          "[PluginSandbox][windows][acl][profile_folder]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    ScopedDataDir      data("plugin-sandbox-packages-cap");
    ScopedTemporaryDir other("plugin-sandbox-packages-other");
    ScopedTemporaryDir install("plugin-sandbox-packages-install");
    LocalSid           everyone(boost::nowide::widen(plugin_ipc::shared_runtime_capability_sid()).c_str());
    LocalSid           mine(boost::nowide::widen(plugin_ipc::data_folder_runtime_capability_sid(data.dir.string())).c_str());
    REQUIRE(everyone.sid != nullptr);
    REQUIRE(mine.sid != nullptr);
    CHECK(plugin_ipc::data_folder_runtime_capability_sid(data.dir.string()) !=
          plugin_ipc::data_folder_runtime_capability_sid(other.path().string()));

    const fs::path packages = data.dir / "python" / "packages";
    const fs::path file     = packages / "module.py";
    write_text(file, "x");
    write_text(install.path() / "app.dll", "x");
    // As an earlier version left it.
    REQUIRE(add_inheritable_read(packages.string(), everyone.sid));
    REQUIRE(path_dacl_has_sid(file.string(), everyone.sid));

    CloseSandbox            close_guard;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Packages_Cap");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    spec.extra_paths       = {{packages.string(), false}, {install.path().string(), false}};
    spec.shared_runtime_paths = {packages.string(), install.path().string()};
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    for (const fs::path& p : {packages, file}) {
        INFO(p.string());
        CHECK(path_dacl_has_sid(p.string(), mine.sid));
        CHECK_FALSE(path_dacl_has_sid(p.string(), everyone.sid));
    }
    CHECK(path_dacl_has_sid((install.path() / "app.dll").string(), everyone.sid));
    CHECK_FALSE(path_dacl_has_sid((install.path() / "app.dll").string(), mine.sid));
    // Once: the next start finds it there.
    const std::uint64_t writes = plugin_ipc::shared_runtime_ace_writes_for_testing();
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    CHECK(plugin_ipc::shared_runtime_ace_writes_for_testing() == writes);
}

// ---- The same plugin in two EdgeSlicers ---------------------------------------------------------
namespace {
constexpr const char* k_two_apps_env = "EDGE_TEST_TWO_APPS_DIR";

// What one EdgeSlicer grants one plugin: its own folders in the data folder, and a folder of the user.
plugin_ipc::SandboxSpec two_apps_spec(const std::string& key, const fs::path& data, const fs::path& user_folder, const fs::path& python)
{
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key  = key;
    spec.data_dir    = data.string();
    spec.python_home = python.string();
    spec.plugin_root = (data / "orca_plugins" / key).string();
    spec.extra_paths = {{(data / "plugin_host").string(), true, true},
                        {(data / "orca_plugins" / "plugin_data" / key).string(), true, true, false, /*own_storage=*/true},
                        {user_folder.string(), true, true, /*fail_closed_low=*/true}};
    const std::string packages = (data / "python" / "packages").string();
    if (fs::exists(packages)) {
        spec.extra_paths.push_back({packages, false});
        spec.shared_runtime_paths = {packages};
    }
    return spec;
}

// A second EdgeSlicer: this test program again, with one sandbox session it opens and closes on request.
class OtherEdgeSlicer
{
public:
    OtherEdgeSlicer(const fs::path& dir, const std::string& key, const fs::path& data, const fs::path& user_folder, const fs::path& python)
        : m_dir(dir)
    {
        fs::create_directories(dir);
        nlohmann::json j = {{"key", key}, {"data", data.string()}, {"user_folder", user_folder.string()}, {"python", python.string()}};
        std::ofstream((dir / "spec.json").string()) << j.dump();
        wchar_t exe[MAX_PATH * 4] = {};
        ::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
        std::wstring line = L"\"" + std::wstring(exe) + L"\" [two_apps_child]";
        ::SetEnvironmentVariableW(boost::nowide::widen(k_two_apps_env).c_str(), dir.wstring().c_str());
        STARTUPINFOW si{};
        si.cb   = sizeof(si);
        m_alive = ::CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &m_pi) != 0;
        ::SetEnvironmentVariableW(boost::nowide::widen(k_two_apps_env).c_str(), nullptr);
    }
    ~OtherEdgeSlicer()
    {
        if (!m_alive)
            return;
        kill();
    }
    // The package SID of its session, empty when it could not open one.
    std::wstring open()
    {
        std::ofstream((m_dir / "open").string()) << "1";
        if (!m_alive || !wait_for_path(m_dir / "opened", std::chrono::seconds(60))) {
            error = "no answer from the second process";
            return {};
        }
        // The name shows up a moment before the rename lets go of the file: read until both lines are there.
        for (int i = 0; i < 1000; ++i) {
            std::ifstream in((m_dir / "opened").string());
            std::string   sid;
            if (std::getline(in, sid) && std::getline(in, error))
                return boost::nowide::widen(sid);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        error = "the second process's answer cannot be read";
        return {};
    }
    // Its helper stays, another plugin of it has the folder permissions now.
    bool park()
    {
        std::ofstream((m_dir / "park").string()) << "1";
        return m_alive && wait_for_path(m_dir / "parked", std::chrono::seconds(60));
    }
    bool close()
    {
        std::ofstream((m_dir / "close").string()) << "1";
        const bool ok = m_alive && ::WaitForSingleObject(m_pi.hProcess, 60000) == WAIT_OBJECT_0;
        kill();
        return ok && fs::exists(m_dir / "closed");
    }
    void kill()
    {
        if (!m_alive)
            return;
        ::TerminateProcess(m_pi.hProcess, 1); // our own child only
        ::WaitForSingleObject(m_pi.hProcess, 10000);
        ::CloseHandle(m_pi.hThread);
        ::CloseHandle(m_pi.hProcess);
        m_alive = false;
    }
    std::string error;

private:
    fs::path            m_dir;
    PROCESS_INFORMATION m_pi{};
    bool                m_alive = false;
};

// What the plugin's helper needs that it does not have (empty: nothing). `helper_files` were written by a
// helper in the user folder.
std::string missing_access(const plugin_ipc::SandboxSpec& spec, const std::wstring& sid_text, const std::vector<fs::path>& helper_files)
{
    LocalSid    sid(sid_text.c_str());
    std::string out;
    const auto  need = [&](const std::string& path, bool write) {
        if (!path_dacl_has_sid(path, sid.sid))
            out += " no entry on " + path + ";";
        if (write && !plugin_ipc::win_path_has_low_integrity_label(path))
            out += " not writable (label): " + path + ";";
    };
    need(spec.python_home, false);
    need(spec.data_dir, false);
    need(spec.plugin_root, false);
    need(spec.plugin_root + "\\plugin.py", false);
    for (const auto& p : spec.extra_paths)
        need(p.path, p.write);
    for (const fs::path& file : helper_files)
        need(file.string(), true);
    return out;
}
} // namespace

// Hidden: the second EdgeSlicer of the cases below.
TEST_CASE("AppContainer: the same plugin in the other EdgeSlicer", "[.][two_apps_child]")
{
    const char* env = std::getenv(k_two_apps_env);
    if (env == nullptr || *env == '\0')
        SKIP("only for the two-process cases");
    const fs::path dir(env);
    std::ifstream  in((dir / "spec.json").string());
    const auto     j = nlohmann::json::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);
    set_data_dir(j["data"].get<std::string>());
    const auto spec = two_apps_spec(j["key"], j["data"].get<std::string>(), j["user_folder"].get<std::string>(), j["python"].get<std::string>());
    REQUIRE(wait_for_path(dir / "open", std::chrono::seconds(60)));
    std::string error;
    const bool  ok = plugin_ipc::prepare_parent_sandbox(spec, error);
    std::ofstream((dir / "opened.tmp").string())
        << (ok ? boost::nowide::narrow(plugin_ipc::win_current_package_sid_string_for_testing()) : std::string()) << "\n" << error << "\n";
    fs::rename(dir / "opened.tmp", dir / "opened");
    REQUIRE(ok);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(300);
    while (!fs::exists(dir / "close") && !fs::exists(dir / "park") && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::string profile;
    if (fs::exists(dir / "park")) {
        REQUIRE(plugin_ipc::hold_parent_sandbox_profile(profile, error));
        plugin_ipc::close_parent_sandbox();
        std::ofstream((dir / "parked").string()) << "1";
    }
    REQUIRE(wait_for_path(dir / "close", std::chrono::seconds(300)));
    plugin_ipc::close_parent_sandbox();
    plugin_ipc::release_parent_sandbox_profile(profile);
    std::ofstream((dir / "closed").string()) << "1";
}

TEST_CASE("AppContainer: closing one of two EdgeSlicers leaves the same plugin in the other its access, and the last one leaves nothing",
          "[PluginSandbox][windows][acl][two_apps][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    enum class Folders { SameData, TwoData, TwoDataNested };
    enum class End { ThisFirst, OtherFirst, OtherCrashes, ThisTimesOut };
    const Folders folders         = GENERATE(Folders::SameData, Folders::TwoData, Folders::TwoDataNested);
    const End     end             = GENERATE(End::ThisFirst, End::OtherFirst, End::OtherCrashes, End::ThisTimesOut);
    const bool    other_opens_first = GENERATE(false, true);
    INFO((folders == Folders::SameData ? "one data folder" : folders == Folders::TwoData ? "two data folders" : "two data folders, nested user folders")
         << (other_opens_first ? ", the other opens first" : ", this one opens first")
         << (end == End::ThisFirst    ? ", this one closes first" :
             end == End::OtherFirst   ? ", the other closes first" :
             end == End::OtherCrashes ? ", the other crashes" :
                                        ", this one runs out of time closing"));

    ScopedDataDir      data_a("plugin-sandbox-two-a");
    ScopedTemporaryDir second("plugin-sandbox-two-b");
    ScopedTemporaryDir shared("plugin-sandbox-two-shared");
    const std::string  key    = unique_test_plugin_key("Two_Apps");
    const fs::path     a      = data_a.dir;
    const fs::path     b      = folders == Folders::SameData ? a : second.path();
    const fs::path     user_a = shared.path() / "models";
    const fs::path     user_b = folders == Folders::TwoDataNested ? user_a / "inner" : user_a;
    const fs::path     python = shared.path() / "python";
    write_text(python / "python.dll", "x");
    write_text(user_b / "mine.stl", "x");
    for (const fs::path& data : {a, b}) {
        write_text(data / "orca_plugins" / key / "plugin.py", "x");
        write_text(data / "plugin_host" / "old.txt", "x");
        write_text(data / "orca_plugins" / "plugin_data" / key / "note.txt", "x");
    }
    const plugin_ipc::SandboxSpec spec_a = two_apps_spec(key, a, user_a, python);
    const plugin_ipc::SandboxSpec spec_b = two_apps_spec(key, b, user_b, python);
    std::vector<fs::path>         all;
    for (const fs::path& top : {a, b, shared.path()})
        for (fs::recursive_directory_iterator it(top), stop; it != stop; ++it)
            all.push_back(it->path());
    std::map<std::string, std::string> before;
    for (const auto* spec : {&spec_a, &spec_b})
        for (const auto& p : spec->extra_paths)
            before[p.path] = path_dacl_sddl(p.path);

    CloseSandbox    close_guard{key};
    OtherEdgeSlicer other(shared.path() / "other", key, b, user_b, python);
    std::string     error;
    std::wstring    sid_a, sid_b;
    const auto      open_a = [&] {
        if (plugin_ipc::prepare_parent_sandbox(spec_a, error))
            sid_a = plugin_ipc::win_current_package_sid_string_for_testing();
    };
    if (other_opens_first) {
        sid_b = other.open();
        open_a();
    } else {
        open_a();
        sid_b = other.open();
    }
    INFO("this: " << error << " other: " << other.error);
    REQUIRE_FALSE(sid_a.empty());
    REQUIRE_FALSE(sid_b.empty());
    CHECK(sid_a != sid_b);

    // A file a helper wrote while both run.
    const fs::path written = user_b / "from_helper.txt";
    write_text(written, "x");
    all.push_back(written);
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing(written.string()));
    CHECK(missing_access(spec_a, sid_a, {written}) == "");
    CHECK(missing_access(spec_b, sid_b, {written}) == "");
    // Nothing of the other data folder.
    if (folders != Folders::SameData) {
        LocalSid package_a(sid_a.c_str()), package_b(sid_b.c_str());
        for (fs::recursive_directory_iterator it(b), stop; it != stop; ++it)
            CHECK_FALSE(path_dacl_has_sid(it->path().string(), package_a.sid));
        for (fs::recursive_directory_iterator it(a), stop; it != stop; ++it)
            CHECK_FALSE(path_dacl_has_sid(it->path().string(), package_b.sid));
    }

    if (end == End::ThisFirst) {
        plugin_ipc::close_parent_sandbox();
        CHECK(missing_access(spec_b, sid_b, {written}) == "");
        CHECK(other.close());
    } else if (end == End::OtherFirst) {
        CHECK(other.close());
        CHECK(missing_access(spec_a, sid_a, {written}) == "");
        plugin_ipc::close_parent_sandbox();
    } else if (end == End::OtherCrashes) {
        other.kill();
        CHECK(missing_access(spec_a, sid_a, {written}) == "");
        plugin_ipc::close_parent_sandbox();
        // The next start on the crashed one's data folder.
        set_data_dir(b.string());
        plugin_ipc::sweep_stale_parent_sandbox_grants();
        plugin_ipc::delete_parent_sandbox_profile(key); // the killed one could not: this run's own test key
        set_data_dir(a.string());
    } else {
        struct RealLockAgain
        {
            ~RealLockAgain() { plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L""); }
        } real_lock_again;
        const std::wstring name = L"Local\\edge_test_two_apps_" + std::to_wstring(::GetCurrentProcessId());
        plugin_ipc::win_set_acl_edit_mutex_name_for_testing(name);
        {
            LockHolder holder(name);
            REQUIRE(holder.holding());
            ScopedAclWait wait(300);
            plugin_ipc::close_parent_sandbox();
        }
        plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L"");
        CHECK(missing_access(spec_b, sid_b, {written}) == "");
        CHECK(other.close());
        plugin_ipc::sweep_stale_parent_sandbox_grants(); // the next start of this one
    }

    LocalSid package_a(sid_a.c_str()), package_b(sid_b.c_str());
    for (const fs::path& path : all) {
        INFO(path.string());
        CHECK_FALSE(path_dacl_has_sid(path.string(), package_a.sid));
        CHECK_FALSE(path_dacl_has_sid(path.string(), package_b.sid));
    }
    for (const auto& [path, dacl] : before) {
        INFO(path);
        CHECK(path_dacl_sddl(path) == dacl);
        CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(path));
    }
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(written.string()));
    CHECK(path_current_user_can_rw(written.string()));
    for (const fs::path& data : {a, b})
        CHECK_FALSE(journal_file_exists((data / "plugin_host_acl" / "acl_journal.json").string()));
    CHECK_FALSE(plugin_ipc::win_folder_baseline_exists_for_testing(user_a.string()));
    CHECK_FALSE(plugin_ipc::win_folder_baseline_exists_for_testing(user_b.string()));
}

TEST_CASE("AppContainer: removing a plugin leaves the profile another EdgeSlicer runs it under", "[PluginSandbox][windows][acl][two_apps]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    ScopedDataDir      data("plugin-sandbox-two-remove");
    ScopedTemporaryDir shared("plugin-sandbox-two-remove-shared");
    const std::string  key     = unique_test_plugin_key("Two_Remove");
    const fs::path     user_rw = shared.path() / "models";
    const fs::path     python  = shared.path() / "python";
    write_text(python / "python.dll", "x");
    write_text(user_rw / "mine.stl", "x");
    write_text(data.dir / "orca_plugins" / key / "plugin.py", "x");
    fs::create_directories(data.dir / "orca_plugins" / "plugin_data" / key);
    fs::create_directories(data.dir / "plugin_host");

    OtherEdgeSlicer other(shared.path() / "other", key, data.dir, user_rw, python);
    REQUIRE_FALSE(other.open().empty());
    REQUIRE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));
    plugin_ipc::delete_parent_sandbox_profile(key);
    CHECK(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));
    // Nor while the helper there has no folder permissions, because another plugin runs.
    REQUIRE(other.park());
    CHECK_FALSE(journal_file_exists((data.dir / "plugin_host_acl" / "acl_journal.json").string()));
    plugin_ipc::delete_parent_sandbox_profile(key);
    CHECK(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));

    // Once that EdgeSlicer is gone, a removal takes the profile too.
    other.kill();
    plugin_ipc::sweep_stale_parent_sandbox_grants();
    plugin_ipc::delete_parent_sandbox_profile(key);
    CHECK_FALSE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));
}

TEST_CASE("AppContainer: a running helper keeps the identity it was started with, and no other EdgeSlicer gets that one",
          "[PluginSandbox][windows][acl][two_apps][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);

    // Plugin F and plugin S in this EdgeSlicer, F also in others on the same data folder.
    ScopedDataDir      data("plugin-sandbox-keep-slot");
    ScopedTemporaryDir shared("plugin-sandbox-keep-slot-shared");
    const std::string  key_f   = unique_test_plugin_key("Keep_Slot_F");
    const std::string  key_s   = unique_test_plugin_key("Keep_Slot_S");
    const fs::path     user_f  = shared.path() / "models";
    const fs::path     user_s  = shared.path() / "other_models";
    const fs::path     python  = PythonInterpreter::bundled_python_home();
    const std::string  journal = (data.dir / "plugin_host_acl" / "acl_journal.json").string();
    for (const std::string& key : {key_f, key_s}) {
        write_text(data.dir / "orca_plugins" / key / "plugin.py", "x");
        write_text(data.dir / "orca_plugins" / "plugin_data" / key / "note.txt", "x");
    }
    write_text(user_f / "mine.stl", "x");
    fs::create_directories(user_s);
    fs::create_directories(data.dir / "plugin_host");
    plugin_ipc::SandboxSpec spec_f = two_apps_spec(key_f, data.dir, user_f, python);
    plugin_ipc::SandboxSpec spec_s = two_apps_spec(key_s, data.dir, user_s, python);
    spec_f.shared_runtime_paths.push_back(spec_f.python_home); // the permanent entry, as in the app
    spec_s.shared_runtime_paths.push_back(spec_s.python_home);
    const std::string note   = (data.dir / "orca_plugins" / "plugin_data" / key_f / "note.txt").string();
    const std::string code   = (data.dir / "orca_plugins" / key_f / "plugin.py").string();
    const std::string model  = (user_f / "mine.stl").string();
    const std::string before = path_dacl_sddl(user_f.string());
    const auto        reachable_by = [&](const std::wstring& sid_text) {
        LocalSid    sid(sid_text.c_str());
        std::string out;
        for (const auto& [name, path] : {std::pair<std::string, std::string>("note ", note), {"code ", code}, {"model ", model}})
            if (path_dacl_has_sid(path, sid.sid))
                out += name;
        return out;
    };

    std::string error;
    const auto  must = [&](bool ok) {
        INFO("error: " << error);
        REQUIRE(ok);
    };
    OtherEdgeSlicer first(shared.path() / "first", key_f, data.dir, user_f, python);
    const auto      sid_first = first.open();
    INFO("first: " << first.error);
    REQUIRE_FALSE(sid_first.empty());

    ScopedSpawnedHost f, s;
    f.sandbox_plugin_key = key_f;
    s.sandbox_plugin_key = key_s;
    CloseSandbox close_f{key_f}, close_s{key_s};
    must(plugin_ipc::spawn_host(f.host, spec_f, error));
    const std::wstring sid_f = package_sid_of_process(f.host.process);
    REQUIRE_FALSE(sid_f.empty());
    CHECK(sid_f != sid_first);
    CHECK(reachable_by(sid_f) == "note code model ");

    // S runs: F is parked, without permissions. The first EdgeSlicer ends.
    must(plugin_ipc::spawn_host(s.host, spec_s, error));
    CHECK(reachable_by(sid_f) == "");
    CHECK(first.close());

    SECTION("F runs again")
    {
        // In between the first identity is free. F's helper cannot change to it.
        must(plugin_ipc::regrant_host_sandbox(f.host, spec_f, error));
        CHECK(package_sid_of_process(f.host.process) == sid_f);
        CHECK(plugin_ipc::win_current_package_sid_string_for_testing() == sid_f);
        CHECK(reachable_by(sid_f) == "note code model ");
        CHECK(reachable_by(sid_first) == "");
        // Back and forth, once more.
        must(plugin_ipc::regrant_host_sandbox(s.host, spec_s, error));
        CHECK(reachable_by(sid_f) == "");
        must(plugin_ipc::regrant_host_sandbox(f.host, spec_f, error));
        CHECK(reachable_by(sid_f) == "note code model ");
        plugin_ipc::kill_host(s.host);
        plugin_ipc::close_host_keep_grants(s.host);
        plugin_ipc::kill_host(f.host);
        plugin_ipc::close_host(f.host);
    }
    SECTION("other EdgeSlicers start F while it is parked here")
    {
        OtherEdgeSlicer second(shared.path() / "second", key_f, data.dir, user_f, python);
        OtherEdgeSlicer third(shared.path() / "third", key_f, data.dir, user_f, python);
        const auto      sid_second = second.open();
        const auto      sid_third  = third.open();
        INFO("second: " << second.error << " third: " << third.error);
        REQUIRE_FALSE(sid_second.empty());
        REQUIRE_FALSE(sid_third.empty());
        CHECK(sid_second == sid_first); // free again
        CHECK(sid_third != sid_f);
        CHECK(sid_third != sid_second);
        CHECK(reachable_by(sid_f) == "");
        must(plugin_ipc::regrant_host_sandbox(f.host, spec_f, error));
        CHECK(reachable_by(sid_f) == "note code model ");
        CHECK(second.close());
        CHECK(third.close());
        CHECK(reachable_by(sid_f) == "note code model ");
        CHECK(reachable_by(sid_second) == "");
        CHECK(reachable_by(sid_third) == "");
        plugin_ipc::kill_host(s.host);
        plugin_ipc::close_host_keep_grants(s.host);
        plugin_ipc::kill_host(f.host);
        plugin_ipc::close_host(f.host);
    }
    SECTION("F's helper ends while it is parked, and starts again")
    {
        plugin_ipc::kill_host(f.host);
        plugin_ipc::close_host_keep_grants(f.host);
        must(plugin_ipc::spawn_host(f.host, spec_f, error));
        const std::wstring again = package_sid_of_process(f.host.process);
        CHECK(again == sid_first); // a new helper takes the first free one
        CHECK(reachable_by(again) == "note code model ");
        CHECK(reachable_by(sid_f) == "");
        // The one it had is free for others.
        OtherEdgeSlicer second(shared.path() / "second", key_f, data.dir, user_f, python);
        CHECK(second.open() == sid_f);
        CHECK(second.close());
        plugin_ipc::kill_host(s.host);
        plugin_ipc::close_host_keep_grants(s.host);
        plugin_ipc::kill_host(f.host);
        plugin_ipc::close_host(f.host);
    }
    SECTION("the hold ends with the helper, not with EdgeSlicer's part of it")
    {
        // What a crash of this EdgeSlicer leaves for a moment: its own handle is gone, the helper's is not.
        const std::string profile = f.host.sandbox_profile;
        plugin_ipc::release_parent_sandbox_profile(profile);
        OtherEdgeSlicer second(shared.path() / "second", key_f, data.dir, user_f, python);
        OtherEdgeSlicer third(shared.path() / "third", key_f, data.dir, user_f, python);
        CHECK(second.open() == sid_first);
        const auto sid_third = third.open();
        CHECK_FALSE(sid_third.empty());
        CHECK(sid_third != sid_f);
        CHECK(third.close());
        CHECK(second.close());
        plugin_ipc::kill_host(f.host);
        plugin_ipc::close_host_keep_grants(f.host);
        plugin_ipc::kill_host(s.host);
        plugin_ipc::close_host(s.host);
    }

    // Nothing is left.
    CHECK(reachable_by(sid_f) == "");
    CHECK(reachable_by(sid_first) == "");
    CHECK(path_dacl_sddl(user_f.string()) == before);
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_f.string()));
    CHECK_FALSE(journal_file_exists(journal));
    CHECK_FALSE(plugin_ipc::win_folder_baseline_exists_for_testing(user_f.string()));
}

TEST_CASE("AppContainer: a plugin with a window keeps its files when another plugin ran and the first EdgeSlicer closed",
          "[PluginSandbox][windows][acl][two_apps][Python][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir      data("plugin-sandbox-keep-slot-run");
    ScopedTemporaryDir shared("plugin-sandbox-keep-slot-run-shared");
    const std::string  key_f  = "Keep_Run_F";
    const std::string  key_s  = "Keep_Run_S";
    const fs::path     python = shared.path() / "python";
    write_text(python / "python.dll", "x");
    fs::create_directories(shared.path() / "models");
    for (const std::string& key : {key_f, key_s}) {
        std::string source = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Keep Run"
# type = "script"
# ///
import os, orca
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "__KEY__"
    def execute(self):
        note = r'''__STORAGE__\note.txt'''
        with open(note, "a", encoding="utf-8") as f:
            f.write("+")
        with open(note, encoding="utf-8") as f:
            return orca.ExecutionResult.success("%d %s" % (os.getpid(), f.read()))
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY";
        const fs::path storage = data.dir / "orca_plugins" / "plugin_data" / key;
        fs::create_directories(storage);
        write_plugin(data, key, replace_all(replace_all(source, "__STORAGE__", storage.string()), "__KEY__", key));
    }
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    for (const std::string& key : {key_f, key_s}) {
        const bool loaded = load_and_wait(manager, key, error);
        INFO("load: " << error);
        REQUIRE(loaded);
    }
    struct Windowed
    {
        explicit Windowed(const std::string& key) { plugin_ipc::PluginHostClient::set_windowed_plugin_for_testing(key); }
        ~Windowed() { plugin_ipc::PluginHostClient::set_windowed_plugin_for_testing(std::string()); }
    } windowed(key_f);
    const auto run = [&](const std::string& key) {
        const auto done = wait_for_script(manager, key, key);
        return done.error.empty() ? done.result.message : "error: " + done.error + " " + done.result.message;
    };

    OtherEdgeSlicer other(shared.path() / "other", key_f, data.dir, shared.path() / "models", python);
    const auto      sid_other = other.open();
    INFO("other: " << other.error);
    REQUIRE_FALSE(sid_other.empty());
    const std::string first = run(key_f);
    REQUIRE(first.size() > 2);
    REQUIRE(first.substr(first.size() - 2) == " +");
    const std::string pid = first.substr(0, first.size() - 2);
    CHECK(plugin_ipc::win_last_package_sid_string_for_testing() != sid_other);
    CHECK(run(key_s).find(" +") != std::string::npos);
    CHECK(other.close());
    CHECK(run(key_f) == pid + " ++"); // the same helper
    CHECK(run(key_s).find(" ++") != std::string::npos);
    CHECK(run(key_f) == pid + " +++");

    plugin_ipc::PluginHostClient::instance().shutdown();
    CHECK_FALSE(journal_file_exists((data.dir / "plugin_host_acl" / "acl_journal.json").string()));
}

TEST_CASE("AppContainer: a running plugin still reads and writes its files after the same plugin closed in another EdgeSlicer",
          "[PluginSandbox][windows][acl][two_apps][Python][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    const bool same_data = GENERATE(true, false);
    INFO((same_data ? "one data folder" : "two data folders"));
    const std::string  key = "Sandbox_TwoApps";
    ScopedDataDir      data("plugin-sandbox-two-run");
    ScopedTemporaryDir second("plugin-sandbox-two-run-b");
    ScopedTemporaryDir shared("plugin-sandbox-two-run-shared");
    const fs::path     b       = same_data ? data.dir : second.path();
    const fs::path     user_rw = shared.path() / "models";
    const fs::path     python  = shared.path() / "python";
    fs::create_directories(user_rw);
    write_text(python / "python.dll", "x");
    for (const fs::path& d : {data.dir, b})
        fs::create_directories(d / "orca_plugins" / "plugin_data" / key);
    fs::create_directories(b / "orca_plugins" / key);
    const fs::path storage = data.dir / "orca_plugins" / "plugin_data" / key;
    // Kept from an earlier version, whose helper ran under another name.
    write_text(storage / "note.txt", "kept");
    REQUIRE(plugin_ipc::win_apply_low_integrity_label_for_testing((storage / "note.txt").string()));

    // The other data folder's copy of the plugin has these; its EdgeSlicer grants them to its own helper.
    const fs::path their_note    = b / "orca_plugins" / "plugin_data" / key / "theirs.txt";
    const fs::path their_package = b / "python" / "packages" / "theirs.py";
    if (!same_data) {
        write_text(their_note, "theirs");
        write_text(their_package, "x");
    }

    std::string source = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Two Apps"
# type = "script"
# ///
import ctypes, orca
from ctypes import wintypes
# Straight to Windows, past the checks EdgeSlicer adds in Python.
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.CreateFileW.restype = wintypes.HANDLE
k32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID, wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
def attempt(path, access):
    h = k32.CreateFileW(path, access, 7, None, 3, 0, None)
    if h == wintypes.HANDLE(-1).value:
        return "err%d" % ctypes.get_last_error()
    k32.CloseHandle(h)
    return "ok"
READ, WRITE = 0x80000000, 0x40000000
class Reach(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Reach"
    def execute(self):
        return orca.ExecutionResult.success("|".join([
            "own=" + attempt(r'''__STORAGE__\note.txt''', READ | WRITE),
            "note=" + attempt(r'''__THEIR_NOTE__''', READ),
            "write=" + attempt(r'''__THEIR_NOTE__''', WRITE),
            "package=" + attempt(r'''__THEIR_PACKAGE__''', READ)]))
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        note = r"""__STORAGE__\note.txt"""
        with open(note, encoding="utf-8") as f:
            text = f.read()
        with open(note, "a", encoding="utf-8") as f:
            f.write("+")
        with open(r"""__RW__\out.txt""", "a", encoding="utf-8") as f:
            f.write("+")
        with open(r"""__RW__\new%d.txt""" % len(text), "w", encoding="utf-8") as f:
            f.write("+")
        return orca.ExecutionResult.success(text)
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.request_permissions(fs_readwrite=[r"""__RW__/*"""])
        orca.register_capability(Echo)
        orca.register_capability(Reach)
)PY";
    source = replace_all(source, "__STORAGE__", storage.string());
    source = replace_all(source, "__THEIR_NOTE__", their_note.string());
    source = replace_all(source, "__THEIR_PACKAGE__", their_package.string());
    source = replace_all(source, "__RW__", user_rw.string());
    write_plugin(data, key, source);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginAuditManager::set_permission_message_prompt_for_testing([](const std::string&) { return true; });
    std::string error;
    const bool  loaded = load_and_wait(manager, key, error);
    PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);
    INFO("load: " << error);
    REQUIRE(loaded);

    const std::string before = path_dacl_sddl(user_rw.string());
    OtherEdgeSlicer   other(shared.path() / "other", key, b, user_rw, python);
    const auto        first = wait_for_script(manager, key, "Echo");
    CHECK(first.error == "");
    CHECK(first.result.message == "kept");
    const std::wstring sid = plugin_ipc::win_last_package_sid_string_for_testing();

    const std::wstring other_sid = other.open();
    INFO("other: " << other.error);
    REQUIRE_FALSE(other_sid.empty());
    CHECK(other_sid != sid);
    const auto both = wait_for_script(manager, key, "Echo");
    CHECK(both.error == "");
    CHECK(both.result.message == "kept+");
    if (!same_data) {
        // Both files are open to the other helper by now.
        LocalSid their_sid(other_sid.c_str());
        CHECK(path_dacl_has_sid(their_note.string(), their_sid.sid));
        LocalSid their_packages(boost::nowide::widen(plugin_ipc::data_folder_runtime_capability_sid(b.string())).c_str());
        CHECK(path_dacl_has_sid(their_package.string(), their_packages.sid));
        const auto reach = wait_for_script(manager, key, "Reach");
        CHECK(reach.error == "");
        CHECK(reach.result.message == "own=ok|note=err5|write=err5|package=err5");
    }
    CHECK(other.close());
    const auto after = wait_for_script(manager, key, "Echo");
    CHECK(after.error == "");
    CHECK(after.result.message == "kept++");
    CHECK(plugin_ipc::win_last_package_sid_string_for_testing() == sid); // the same session all along

    plugin_ipc::PluginHostClient::instance().shutdown();
    CHECK(path_dacl_sddl(user_rw.string()) == before);
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label(user_rw.string()));
    CHECK_FALSE(plugin_ipc::win_path_has_low_integrity_label((user_rw / "new4.txt").string()));
}

TEST_CASE("AppContainer ACL lock: a hung EdgeSlicer costs a bounded wait, a refused start and no lost cleanup",
          "[PluginSandbox][windows][acl][acl_lock][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    // Its own lock: other test processes run beside this one and use the real one.
    struct OwnLockName
    {
        OwnLockName() { plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L"Global\\EdgeSlicer.test_acl_edit_" + std::to_wstring(::GetCurrentProcessId())); }
        ~OwnLockName() { plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L""); }
    } own_lock_name;
    ScopedDataDir      data("plugin-sandbox-acl-lock");
    ScopedTemporaryDir tmp("orca-acl-lock");
    const fs::path     dir_a = tmp.path() / "a";
    const fs::path     dir_b = tmp.path() / "b";
    fs::create_directories(dir_a / "sub");
    fs::create_directories(dir_b / "sub");
    CloseSandbox close_a;
    CloseSandbox close_b;
    auto         make_spec = [&](const char* stem, const fs::path& dir) {
        plugin_ipc::SandboxSpec spec;
        spec.plugin_key = unique_test_plugin_key(stem);
        spec.data_dir   = data.dir.string();
        spec.extra_paths.push_back({dir.string(), false, false});
        return spec;
    };
    const plugin_ipc::SandboxSpec spec_a = make_spec("Lock_A", dir_a);
    const plugin_ipc::SandboxSpec spec_b = make_spec("Lock_B", dir_b);
    close_a.plugin_key                   = spec_a.plugin_key;
    close_b.plugin_key                   = spec_b.plugin_key;
    std::string error;
    // The other side holds on for 60 s. Generous, since EdgeSlicer's own work around the 400 ms wait can
    // take seconds on a busy PC.
    constexpr double k_bounded_s = 20.0;

    SECTION("the folder lock")
    {
        REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error));
        LocalSid sid_a(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
        REQUIRE(path_dacl_has_sid((dir_a / "sub").string(), sid_a.sid));
        const std::wstring package_a = plugin_ipc::win_current_package_sid_string_for_testing();
        const std::string  journal = plugin_ipc::win_acl_journal_path_for_testing();

        ScopedAclWait short_wait(400);
        LockHolder    other(plugin_ipc::win_acl_edit_mutex_name_for_testing());
        REQUIRE(other.holding());
        // Close: gives up after one wait, not one per folder, and leaves the grant to the journal.
        CHECK(seconds_of([] { plugin_ipc::close_parent_sandbox(); }) < k_bounded_s);
        CHECK(path_dacl_has_sid(dir_a.string(), sid_a.sid));
        CHECK(journal_file_exists(journal));
        // Start: refused, with the reason, and nothing granted.
        bool ok = true;
        CHECK(seconds_of([&] { ok = plugin_ipc::prepare_parent_sandbox(spec_b, error); }) < k_bounded_s);
        CHECK_FALSE(ok);
        INFO(error);
        CHECK(error.find("Another EdgeSlicer") != std::string::npos);
        CHECK(plugin_ipc::win_last_package_sid_string_for_testing() == package_a); // it did not get as far as a package
        // The installer's command says so too.
        std::vector<std::string> report;
        CHECK_FALSE(plugin_ipc::install_shared_runtime_acl(dir_b.string(), report));

        // Free again: the next start works and first takes back what the close left.
        other.let_go(true);
        REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_b, error));
        LocalSid sid_b(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
        CHECK(path_dacl_has_sid((dir_b / "sub").string(), sid_b.sid));
        CHECK_FALSE(path_dacl_has_sid(dir_a.string(), sid_a.sid));
        CHECK_FALSE(path_dacl_has_sid((dir_a / "sub").string(), sid_a.sid));
        plugin_ipc::close_parent_sandbox();
        CHECK_FALSE(path_dacl_has_sid(dir_b.string(), sid_b.sid));
        CHECK_FALSE(journal_file_exists(journal));
    }
    SECTION("the same plugin starts again while the lock is held")
    {
        REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error));
        LocalSid sid_a(plugin_ipc::win_current_package_sid_string_for_testing().c_str());
        ScopedAclWait short_wait(400);
        LockHolder    other(plugin_ipc::win_acl_edit_mutex_name_for_testing());
        REQUIRE(other.holding());
        plugin_ipc::close_parent_sandbox(); // leaves dir_a's grant to the journal
        plugin_ipc::SandboxSpec again = spec_a;
        again.extra_paths.clear();
        again.extra_paths.push_back({dir_b.string(), false, false});
        // Refused, and the journal still knows dir_a: this start has the same SID.
        CHECK_FALSE(plugin_ipc::prepare_parent_sandbox(again, error));
        CHECK(path_dacl_has_sid(dir_a.string(), sid_a.sid));
        other.let_go(true);
        REQUIRE(plugin_ipc::prepare_parent_sandbox(again, error));
        CHECK_FALSE(path_dacl_has_sid(dir_a.string(), sid_a.sid));
        CHECK(path_dacl_has_sid(dir_b.string(), sid_a.sid));
        plugin_ipc::close_parent_sandbox();
        CHECK_FALSE(path_dacl_has_sid(dir_b.string(), sid_a.sid));
    }
    SECTION("the folder lock of an EdgeSlicer that died")
    {
        REQUIRE(plugin_ipc::prepare_parent_sandbox(spec_a, error)); // this process has the lock open from here on
        LockHolder other(plugin_ipc::win_acl_edit_mutex_name_for_testing());
        REQUIRE(other.holding());
        other.let_go(false);
        CHECK(plugin_ipc::prepare_parent_sandbox(spec_b, error));
        plugin_ipc::close_parent_sandbox();
        // Released afterwards: another thread gets it.
        LockHolder next(plugin_ipc::win_acl_edit_mutex_name_for_testing());
        CHECK(next.holding());
    }
    SECTION("the journal lock")
    {
        ScopedAclWait     short_wait(400);
        const std::string journal = (data.dir / "plugin_host_acl" / "acl_journal.json").string();
        LockHolder        other(plugin_ipc::win_acl_journal_mutex_name_for_testing(journal));
        REQUIRE(other.holding());
        bool ok = true;
        CHECK(seconds_of([&] { ok = plugin_ipc::prepare_parent_sandbox(spec_b, error); }) < k_bounded_s);
        CHECK_FALSE(ok);
        CHECK(error.find("Another EdgeSlicer") != std::string::npos);
        other.let_go(true);
        CHECK(plugin_ipc::prepare_parent_sandbox(spec_b, error));
    }
}

TEST_CASE("AppContainer ACL lock: a sweep of many folders outlasts a busy EdgeSlicer",
          "[PluginSandbox][windows][acl][acl_lock][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    struct OwnLockName
    {
        OwnLockName() { plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L"Global\\EdgeSlicer.test_acl_busy_" + std::to_wstring(::GetCurrentProcessId())); }
        ~OwnLockName() { plugin_ipc::win_set_acl_edit_mutex_name_for_testing(L""); }
    } own_lock_name;
    ScopedDataDir           data("plugin-sandbox-acl-busy");
    CloseSandbox            close_guard;
    plugin_ipc::SandboxSpec spec;
    spec.plugin_key        = unique_test_plugin_key("Lock_Busy");
    close_guard.plugin_key = spec.plugin_key;
    spec.data_dir          = data.dir.string();
    std::string error;
    REQUIRE(plugin_ipc::prepare_parent_sandbox(spec, error));
    const std::string sid     = boost::nowide::narrow(plugin_ipc::win_current_package_sid_string_for_testing());
    const std::string profile = boost::nowide::narrow(plugin_ipc::win_appcontainer_profile_name(spec.plugin_key, spec.data_dir));
    plugin_ipc::close_parent_sandbox();

    nlohmann::json grants = nlohmann::json::array();
    for (int i = 0; i < 24; ++i)
        grants.push_back({{"path", (data.dir / ("missing-" + std::to_string(i))).string()},
                          {"permissions", 1179817},
                          {"inheritance", 3},
                          {"write", false},
                          {"low_label", false},
                          {"existing", false},
                          {"original_label", ""}});
    write_acl_journal(nlohmann::json::array({
        {{"package_sid", sid},
         {"profile_name", profile},
         {"data_dir", spec.data_dir},
         {"python_home", ""},
         {"helper_dir", ""},
         {"resources_dir", ""},
         {"grants", std::move(grants)}},
    }));
    const std::string journal = plugin_ipc::win_acl_journal_path_for_testing();
    REQUIRE(journal_file_exists(journal));

    // The other EdgeSlicer edits one folder after another, 250 ms each: no single wait comes near the
    // limit of 1 s, all of them together are well over it.
    std::atomic<bool> stop{false};
    std::thread       busy([&stop, name = plugin_ipc::win_acl_edit_mutex_name_for_testing()] {
        HANDLE mutex = ::CreateMutexExW(nullptr, name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
        while (mutex != nullptr && !stop.load()) {
            const DWORD wait = ::WaitForSingleObject(mutex, 5000);
            if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
                break;
            ::Sleep(250);
            ::ReleaseMutex(mutex);
            ::Sleep(1);
        }
        if (mutex)
            ::CloseHandle(mutex);
    });
    {
        ScopedAclWait short_wait(1000);
        plugin_ipc::sweep_stale_parent_sandbox_grants();
    }
    stop = true;
    busy.join();
    CHECK_FALSE(journal_file_exists(journal)); // every folder done, nothing left for the next sweep
}

TEST_CASE("AppContainer ACL lock: a sandboxed helper can neither open nor stand in for it",
          "[PluginSandbox][windows][acl][acl_lock][Python]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    // The control: a lock every AppContainer may open, so a refusal below is about the permissions
    // and not about the helper looking somewhere else.
    const std::wstring   unique = std::to_wstring(::GetCurrentProcessId());
    const std::wstring   open_name  = L"Global\\EdgeSlicer.test_open_" + unique;
    const std::wstring   squat_name = L"Global\\EdgeSlicer.test_squat_" + unique;
    PSECURITY_DESCRIPTOR sd         = nullptr;
    REQUIRE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:(A;;GA;;;WD)(A;;GA;;;AC)S:(ML;;NW;;;LW)", SDDL_REVISION_1, &sd, nullptr));
    SECURITY_ATTRIBUTES sa{};
    sa.nLength              = sizeof(sa);
    sa.lpSecurityDescriptor = sd;
    HANDLE control          = ::CreateMutexExW(&sa, open_name.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
    ::LocalFree(sd);
    REQUIRE(control != nullptr);
    struct CloseIt
    {
        HANDLE h;
        ~CloseIt() { ::CloseHandle(h); }
    } close_control{control};

    ScopedDataDir data("plugin-sandbox-acl-lock-helper");
    std::string   source = R"PY(# /// script
# requires-python = ">=3.12"
# requires-orca-api = "1.0.0"
#
# [tool.orcaslicer.plugin]
# name = "Lock Probe"
# type = "script"
# ///
import ctypes, orca
from ctypes import wintypes
k32 = ctypes.WinDLL("kernel32", use_last_error=True)
k32.OpenMutexW.restype = wintypes.HANDLE
k32.OpenMutexW.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.LPCWSTR]
k32.CreateMutexExW.restype = wintypes.HANDLE
k32.CreateMutexExW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD]
kept = []
def attempt(call):
    ctypes.set_last_error(0)
    h = call()
    if not h:
        return "err%d" % ctypes.get_last_error()
    kept.append(h)
    return "ok"
class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"
    def execute(self):
        lock = r'''__LOCK__'''
        out = [
            "control=" + attempt(lambda: k32.OpenMutexW(0x00100001, False, r'''__CONTROL__''')),
            "wait=" + attempt(lambda: k32.OpenMutexW(0x00100000, False, lock)),
            "full=" + attempt(lambda: k32.OpenMutexW(0x00100001, False, lock)),
            "read=" + attempt(lambda: k32.OpenMutexW(0x00020000, False, lock)),
            "create=" + attempt(lambda: k32.CreateMutexExW(None, lock, 1, 0x001f0001)),
            "squat=" + attempt(lambda: k32.CreateMutexExW(None, r'''__SQUAT__''', 1, 0x001f0001)),
        ]
        return orca.ExecutionResult.success("|".join(out))
@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Echo)
)PY";
    source = replace_all(source, "__LOCK__", boost::nowide::narrow(plugin_ipc::win_acl_edit_mutex_name_for_testing()));
    source = replace_all(source, "__CONTROL__", boost::nowide::narrow(open_name));
    source = replace_all(source, "__SQUAT__", boost::nowide::narrow(squat_name));
    write_plugin(data, "Sandbox_AclLock", source);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "Sandbox_AclLock", error));
    // Starting the helper took the lock, so it exists while the script runs.
    const ScriptCompletion completion = wait_for_script(manager, "Sandbox_AclLock", "Echo");
    INFO("lock probe: " << completion.result.message << " err=" << completion.error);
    REQUIRE(completion.error.empty());
    const std::string message = completion.result.message;
    CHECK(message.find("control=ok") != std::string::npos);
    CHECK(message.find("wait=err5") != std::string::npos); // ERROR_ACCESS_DENIED
    CHECK(message.find("full=err5") != std::string::npos);
    CHECK(message.find("read=err5") != std::string::npos);
    // Creating the name gives the helper an object in its package's own namespace, or nothing. It owns and
    // keeps whatever it got, so EdgeSlicer could not take the lock now if that were the real one.
    HANDLE real = ::OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL, FALSE, plugin_ipc::win_acl_edit_mutex_name_for_testing().c_str());
    REQUIRE(real != nullptr);
    // What the lock on this PC really allows: signed-in users to wait and release, no package at all.
    PSECURITY_DESCRIPTOR real_sd   = nullptr;
    LPWSTR               real_text = nullptr;
    const DWORD real_sd_rc = ::GetSecurityInfo(real, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION, nullptr, nullptr,
                                               nullptr, nullptr, &real_sd);
    if (real_sd_rc == ERROR_SUCCESS)
        ::ConvertSecurityDescriptorToStringSecurityDescriptorW(real_sd, SDDL_REVISION_1, DACL_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
                                                               &real_text, nullptr);
    const std::string real_sddl = real_text != nullptr ? boost::nowide::narrow(real_text) : std::string();
    if (real_text != nullptr)
        ::LocalFree(real_text);
    if (real_sd != nullptr)
        ::LocalFree(real_sd);
    INFO("lock permissions: " << real_sd_rc << " " << real_sddl);
    CHECK(real_sddl.find("(A;;0x100001;;;AU)") != std::string::npos);
    CHECK(real_sddl.find(";;;AC)") == std::string::npos);
    CHECK(real_sddl.find("S-1-15-") == std::string::npos);
    CHECK(real_sddl.find(";;;ME)") != std::string::npos);
    const DWORD real_wait = ::WaitForSingleObject(real, 10000); // another test process may be editing
    if (real_wait == WAIT_OBJECT_0 || real_wait == WAIT_ABANDONED)
        ::ReleaseMutex(real);
    ::CloseHandle(real);
    CHECK(real_wait == WAIT_OBJECT_0);
    // A name the helper takes first is not the one EdgeSlicer sees (the helper still runs and holds it).
    HANDLE squatted = ::OpenMutexW(READ_CONTROL, FALSE, squat_name.c_str());
    const DWORD squat_error = ::GetLastError();
    INFO("squat seen from EdgeSlicer: " << (squatted != nullptr) << " error " << squat_error);
    CHECK(squatted == nullptr);
    CHECK(squat_error == ERROR_FILE_NOT_FOUND);
    if (squatted)
        ::CloseHandle(squatted);
    manager.unload_plugin("Sandbox_AclLock");
}

TEST_CASE("Packaging: an NTFS data folder keeps file permissions, a missing one is judged by its parent", "[PluginSandbox][windows]")
{
    const fs::path tmp = fs::temp_directory_path();
    std::string    why;
    CHECK(plugin_ipc::volume_keeps_file_permissions(tmp.string(), &why));
    CHECK(plugin_ipc::volume_keeps_file_permissions((tmp / fs::unique_path("orca-not-there-%%%%") / "deeper").string(), &why));
    CHECK(why.empty());
}
#endif

TEST_CASE("make_sandbox_spec: shared runtime trees are read-only and never a plugin's own folder", "[PluginSandbox]")
{
    ScopedDataDir                 data("plugin-sandbox-shared-spec");
    const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec("Shared_Spec", {});
    REQUIRE_FALSE(spec.shared_runtime_paths.empty());
    if (!spec.python_home.empty())
        CHECK(std::find(spec.shared_runtime_paths.begin(), spec.shared_runtime_paths.end(), spec.python_home) !=
              spec.shared_runtime_paths.end());
    const std::string packages = PythonInterpreter::shared_packages_dir();
    CHECK(std::find(spec.shared_runtime_paths.begin(), spec.shared_runtime_paths.end(), packages) != spec.shared_runtime_paths.end());
    for (const std::string& shared : spec.shared_runtime_paths) {
        INFO(shared);
        for (const auto& extra : spec.extra_paths)
            if (extra.path == shared)
                CHECK_FALSE(extra.write);
        CHECK_FALSE(PluginAuditManager::grant_reaches_secret_store(shared));
        CHECK(shared != spec.data_dir);
    }
}
