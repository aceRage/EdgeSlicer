// UM-1 of the "run without the sandbox" design (tests/design_plugins_unsandboxed_mode.md, owner go
// 2026-12-05). The core of the mode, without UI: the global key, the hash-bound trust.json
// "unconfined" list, SandboxSpec::unconfined, the plain spawn that leaves other helpers' grants
// alone, the parent-side token check behind the badge, the child skip, the slicer-only open shim
// (test_plugin_open_shim.cpp) and the consent short-cuts (test_plugin_import_api.cpp,
// test_plugin_preset_writes.cpp, test_plugin_open_shim.cpp).
//
// Invariants pinned here:
//   - default off: no key and no entry, or an entry without the key, is sandboxed;
//   - the global key only reveals the per-plugin switch; it changes no plugin;
//   - the choice is bound to the plugin's tree hash: any file change drops back to sandboxed;
//   - a manifest field, a permission request, a signature, a project / print config or a host call
//     cannot set the mode; a sandboxed helper reporting "none by choice" is a sandbox failure;
//   - an unconfined spawn or close never revokes another helper's grant session (Windows);
//   - the "No sandbox" status comes from EdgeSlicer's own look at the token, not the helper's report.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <signal.h>
#include <sys/types.h>
#endif

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::HostConfinement;
using plugin_ipc::PluginHostClient;

namespace {

void write_file(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    boost::nowide::ofstream out(path.string().c_str(), std::ios::binary | std::ios::trunc);
    out << text;
}

// The global key, for this process only; cleared on scope exit (default: off).
struct ScopedAllowUnconfined
{
    explicit ScopedAllowUnconfined(int value) { set(value); }
    // The preference and, when it is on, its copy in trust.json, as Preferences does. The data folder of
    // the test must be set before.
    void set(int value)
    {
        plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, value);
        std::string error;
        if (value > 0)
            plugin_trust::set_unconfined_allowed(true, error);
    }
    ~ScopedAllowUnconfined() { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, -1); }
};

// A plugin folder that is not registered: unconfined_effective hashes <data_dir>/orca_plugins/<key>.
std::string folder_hash(const ScopedDataDir& data, const std::string& key)
{
    std::string error;
    return plugin_trust::sha256_plugin_tree(data.plugins_dir() / key, error);
}

void write_folder_plugin(const ScopedDataDir& data, const std::string& key, const std::string& body = "x = 1\n")
{
    write_file(data.plugins_dir() / key / (key + ".py"), body);
}

PluginDescriptor folder_descriptor(const ScopedDataDir& data, const std::string& key)
{
    PluginDescriptor d;
    d.plugin_key  = key;
    d.plugin_root = (data.plugins_dir() / key).string();
    d.entry_path  = (data.plugins_dir() / key / (key + ".py")).string();
    d.version     = "1.0";
    return d;
}

} // namespace

// ---- the stored choice and the global key --------------------------------------------------------

TEST_CASE("UM-1: default off; an entry without the global key, or the key without an entry, is sandboxed", "[PluginUnconfined]")
{
    ScopedDataDir     data("um1-default");
    const std::string key = "Um1_Default";
    write_folder_plugin(data, key);
    const std::string hash = folder_hash(data, key);
    REQUIRE(hash.size() == 64);

    // Fresh data folder, no override: the key reads as off and nothing is unconfined.
    CHECK_FALSE(plugin_prefs::enabled(plugin_prefs::k_allow_unconfined));
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), {}, {}).unconfined);

    // The entry alone (another program wrote it, or the key was turned off later): still sandboxed.
    std::string error;
    REQUIRE(plugin_trust::set_unconfined(key, hash, "1.0", error));
    CHECK(plugin_trust::is_unconfined(key, hash));
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), {}, {}).unconfined);
    // ...and the list is kept, not deleted, while the key is off.
    CHECK(plugin_trust::unconfined_plugin_keys() == std::vector<std::string>{key});

    {
        ScopedAllowUnconfined allow(1);
        // Key on + entry for the current files: unconfined (where the platform supports it).
        CHECK(plugin_ipc::unconfined_effective(key) == plugin_ipc::unconfined_platform_supported());
        CHECK(plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), {}, {}).unconfined ==
              plugin_ipc::unconfined_platform_supported());

        // Key on, no entry: the key only reveals the switch.
        REQUIRE(plugin_trust::clear_unconfined(key, error));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), {}, {}).unconfined);
        // An unregistered (untrusted) plugin gets no switch at all, and the choice cannot be made.
        CHECK_FALSE(plugin_ipc::unconfined_switch_available(key));
        CHECK_FALSE(plugin_ipc::choose_unconfined(key, error));
    }
#ifdef __APPLE__
    CHECK_FALSE(plugin_ipc::unconfined_platform_supported());
#else
    CHECK(plugin_ipc::unconfined_platform_supported());
#endif
}

TEST_CASE("UM-1: the choice is bound to the plugin's tree hash, so any file change drops back to sandboxed", "[PluginUnconfined]")
{
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    ScopedDataDir         data("um1-hash");
    ScopedAllowUnconfined allow(1);
    const std::string     key = "Um1_Hash";
    write_folder_plugin(data, key);
    std::string error;
    REQUIRE(plugin_trust::set_unconfined(key, folder_hash(data, key), "1.0", error));
    REQUIRE(plugin_ipc::unconfined_effective(key));

    SECTION("an update of the entry file")
    {
        write_folder_plugin(data, key, "x = 2\n");
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), {}, {}).unconfined);
    }
    SECTION("a file added next to it")
    {
        write_file(data.plugins_dir() / key / "extra.py", "y = 1\n");
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    }
    SECTION("the plugin removed")
    {
        fs::remove_all(data.plugins_dir() / key);
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    }
    SECTION("empty, short and non-hex hashes never match or store")
    {
        CHECK_FALSE(plugin_trust::is_unconfined(key, ""));
        CHECK_FALSE(plugin_trust::is_unconfined(key, "abc"));
        CHECK_FALSE(plugin_trust::is_unconfined(key, std::string(64, 'z')));
        CHECK_FALSE(plugin_trust::set_unconfined(key, "", "1.0", error));
        CHECK_FALSE(plugin_trust::set_unconfined("", folder_hash(data, key), "1.0", error));
    }
    SECTION("another plugin's entry does not count")
    {
        REQUIRE(plugin_trust::clear_unconfined(key, error));
        REQUIRE(plugin_trust::set_unconfined("Um1_Other", folder_hash(data, key), "1.0", error));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    }
}

TEST_CASE("UM-1: the unconfined list is separate from Run anyway, survives other writes and fails closed", "[PluginUnconfined][PluginTrust]")
{
    ScopedDataDir         data("um1-store");
    ScopedAllowUnconfined allow(1);
    const std::string     key = "Um1_Store";
    write_folder_plugin(data, key);
    const std::string hash = folder_hash(data, key);
    std::string       error;

    SECTION("Run anyway does not make a plugin unconfined, and the reverse")
    {
        REQUIRE(plugin_trust::allow_unsandboxed(key, hash, error));
        CHECK(plugin_trust::is_unsandboxed(key, hash));
        CHECK_FALSE(plugin_trust::is_unconfined(key, hash));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
        REQUIRE(plugin_trust::clear_unsandboxed(key, error));

        REQUIRE(plugin_trust::set_unconfined(key, hash, "1.0", error));
        CHECK_FALSE(plugin_trust::is_unsandboxed(key, hash));
    }
    SECTION("other lists' writes keep the entry; the stored fields round-trip")
    {
        REQUIRE(plugin_trust::set_unconfined(key, hash, "1.0", error));
        REQUIRE(plugin_trust::set_lan_access(key, "1.0", true, error));
        REQUIRE(plugin_trust::pin_hash(key, hash, error));
        CHECK(plugin_trust::is_unconfined(key, hash));
        const plugin_trust::TrustStore store = plugin_trust::load_trust_store();
        REQUIRE(store.unconfined.size() == 1);
        CHECK(store.unconfined[0].plugin_key == key);
        CHECK(store.unconfined[0].sha256 == hash);
        CHECK(store.unconfined[0].version == "1.0");
        CHECK(store.unconfined[0].mode == plugin_trust::k_unconfined_mode);
        CHECK(store.unconfined[0].chosen.size() == 20); // 2026-12-05T10:00:00Z
        // One entry per plugin: choosing again replaces it.
        REQUIRE(plugin_trust::set_unconfined(key, hash, "1.1", error));
        CHECK(plugin_trust::load_trust_store().unconfined.size() == 1);
    }
    SECTION("an entry of another mode number or the wrong shape is ignored")
    {
        const json doc = {{"version", 1},
                          {"unconfined", json::array({json{{"plugin_key", key}, {"sha256", hash}, {"mode", 2}},
                                                      json{{"plugin_key", key}, {"sha256", hash}, {"mode", "1"}},
                                                      json{{"plugin_key", key}, {"sha256", hash}},
                                                      key})}};
        write_file(plugin_trust::trust_sidecar_path(), doc.dump());
        CHECK_FALSE(plugin_trust::is_unconfined(key, hash));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    }
    SECTION("a corrupt trust.json is sandboxed and is not overwritten by a choice")
    {
        write_file(plugin_trust::trust_sidecar_path(), "{ not json");
        CHECK_FALSE(plugin_trust::is_unconfined(key, hash));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
        CHECK_FALSE(plugin_trust::set_unconfined(key, hash, "1.0", error));
        boost::nowide::ifstream in(plugin_trust::trust_sidecar_path().string().c_str());
        std::stringstream       text;
        text << in.rdbuf();
        CHECK(text.str() == "{ not json");
    }
}

TEST_CASE("UM-1: SandboxSpec::unconfined restarts the helper and travels only from EdgeSlicer to the helper", "[PluginUnconfined][PluginSandbox]")
{
    plugin_ipc::SandboxSpec a;
    a.plugin_key                = "Um1_Spec";
    plugin_ipc::SandboxSpec b   = a;
    b.unconfined                = true;
    b.private_packages          = "C:/data/python/packages_private/Um1_Spec-0123456789abcdef/cp312";
    CHECK_FALSE(plugin_ipc::sandbox_specs_equal(a, b));
    CHECK(plugin_ipc::sandbox_specs_equal(a, a));

    plugin_ipc::SandboxSpec back;
    std::string             error;
    REQUIRE(plugin_ipc::sandbox_spec_from_json(plugin_ipc::sandbox_spec_to_json(b), back, error));
    CHECK(back.unconfined);
    CHECK(back.private_packages == b.private_packages);
    REQUIRE(plugin_ipc::sandbox_spec_from_json(plugin_ipc::sandbox_spec_to_json(a), back, error));
    CHECK_FALSE(back.unconfined);
    CHECK(back.private_packages.empty());
    // A wrongly typed field is "sandboxed".
    for (const json& bad : {json("yes"), json(1), json::object(), json(nullptr)}) {
        json doc          = plugin_ipc::sandbox_spec_to_json(a);
        doc["unconfined"] = bad;
        REQUIRE(plugin_ipc::sandbox_spec_from_json(doc, back, error));
        CHECK_FALSE(back.unconfined);
    }
    // The helper's report cannot claim the mode: it has no such field, and "none" is just "not applied".
    plugin_ipc::SandboxReport report;
    report.kind   = plugin_ipc::k_sandbox_kind_none;
    report.detail = plugin_ipc::k_unconfined_detail;
    const json reported = plugin_ipc::sandbox_report_to_json(report);
    CHECK_FALSE(reported.contains("unconfined"));
    CHECK_FALSE(plugin_ipc::sandbox_report_from_json(reported).applied);

    // D7: the unconfined job's memory cap is 4 GiB, the sandboxed one 1 GiB.
    CHECK(plugin_ipc::host_job_memory_limit_bytes(false) == 1024ull * 1024ull * 1024ull);
    CHECK(plugin_ipc::host_job_memory_limit_bytes(true) == 4ull * 1024ull * 1024ull * 1024ull);
}

TEST_CASE("UM-1: the one-time warning says the plugin gets full user rights and secrets cannot be protected", "[PluginUnconfined]")
{
    const std::string text = plugin_ipc::unconfined_warning_message("Model Search", "1.2", "Approved on this computer, not signed");
    CHECK(text.find("Model Search") != std::string::npos);
    CHECK(text.find("1.2") != std::string::npos);
    CHECK(text.find("Approved on this computer, not signed") != std::string::npos);
    CHECK(text.find("full user rights") != std::string::npos);
    CHECK(text.find("cannot keep these secrets from it") != std::string::npos);
    CHECK(text.find("printer access codes") != std::string::npos);
    CHECK(text.find("start other programs") != std::string::npos);
    CHECK(text.find("cannot undo") != std::string::npos);
}

// ---- tamper routes: nothing but the parent's stored choice sets the mode --------------------------

TEST_CASE("UM-1: no permission request, signature, print config or host call can set the mode", "[PluginUnconfined]")
{
    ScopedDataDir         data("um1-tamper");
    ScopedAllowUnconfined allow(1); // even with the key on: only a stored choice counts
    const std::string     key = "Um1_Tamper";
    write_folder_plugin(data, key);

    SECTION("a permission request with forged fields")
    {
        PluginPermissions requested;
        std::string       error;
        // Unknown fields are refused outright by the strict parser.
        for (const char* field : {"unconfined", "sandbox", "no_sandbox"}) {
            INFO(field);
            PluginPermissions ignored;
            CHECK_FALSE(plugin_ipc::permissions_from_json(json{{field, true}}, ignored, error));
        }
        // Full access is its own grant: it does not imply the mode.
        REQUIRE(plugin_ipc::permissions_from_json(json{{"full_access", true}}, requested, error));
        const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(folder_descriptor(data, key), requested, {});
        CHECK_FALSE(spec.unconfined);
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
    }
    SECTION("the signed payload has no field for it")
    {
        plugin_trust::SignedMetadata meta;
        meta.name       = "x";
        meta.plugin_key = key;
        const std::string payload = plugin_trust::canonical_payload(std::string(64, 'a'), meta);
        CHECK(payload.find("unconfined") == std::string::npos);
        CHECK(payload.find("sandbox") == std::string::npos);
    }
    SECTION("no project, preset or print config key carries it")
    {
        for (const char* name : {plugin_prefs::k_allow_unconfined, "unconfined", "plugin_unconfined", "python_plugins_unconfined"}) {
            INFO(name);
            CHECK(print_config_def.get(name) == nullptr);
        }
    }
    SECTION("no host call names it, and a forged one is refused before any handler")
    {
        for (const std::string& m : plugin_ipc::host_rpc_methods_for_testing()) {
            INFO(m);
            CHECK(m.find("unconfined") == std::string::npos);
        }
        plugin_ipc::HostCall call;
        call.plugin_key = key;
        call.method     = "host.plugin.set_unconfined";
        call.args       = {{"unconfined", true}};
        CHECK_FALSE(plugin_ipc::handle_host_call(call).ok);
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
    }
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
}

TEST_CASE("UM-1: a manifest field cannot set the mode; the global key only reveals the switch", "[PluginUnconfined][Python]")
{
    ScopedDataDir python_data_dir("um1-manifest-python");
    const bool    initialized = PluginManager::instance().initialize();
    struct Shutdown
    {
        ~Shutdown() { PluginManager::instance().shutdown(); }
    } shutdown;
    if (!initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir     data("um1-manifest");
    const std::string key = "Um1_Manifest";
    write_file(data.plugins_dir() / key / (key + ".py"), R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Um1 Manifest"
# type = "script"
# unconfined = true
# sandbox = false
# no_sandbox = true
# ///
import orca
)PY");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));

    ScopedAllowUnconfined allow(0);
    CHECK_FALSE(plugin_ipc::unconfined_switch_available(key));
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
    CHECK_FALSE(plugin_ipc::choose_unconfined(key, error)); // key off: no choice can be made

    allow.set(1);
    CHECK(plugin_ipc::unconfined_switch_available(key) == plugin_ipc::unconfined_platform_supported());
    // The key and the manifest field together still change nothing.
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
    CHECK(plugin_trust::unconfined_plugin_keys().empty());

    if (plugin_ipc::unconfined_platform_supported()) {
        // The user's choice (UM-2's dialog calls this) does.
        REQUIRE(plugin_ipc::choose_unconfined(key, error));
        CHECK(plugin_ipc::make_sandbox_spec(key).unconfined);
        const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(key);
        CHECK(spec.allow_network);
        CHECK_FALSE(spec.allow_lan);
        CHECK_FALSE(spec.lan_wanted);
        CHECK_FALSE(spec.allow_localhost);
        CHECK_FALSE(spec.localhost_wanted);
        CHECK(spec.relay_hosts.empty());
        // Turning the key off ignores it at once.
        allow.set(0);
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
        allow.set(1);
        // "Use the sandbox again".
        REQUIRE(plugin_ipc::choose_sandboxed(key, error));
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);

        // The answer counts for the files the question was about: a file changed (and approved) while
        // the dialog was open is refused.
        const std::string shown = plugin_ipc::unconfined_choice_hash(key);
        REQUIRE(shown.size() == 64);
        write_file(data.plugins_dir() / key / "extra.py", "y = 1\n");
        REQUIRE(approve_plugin_for_test(key, error));
        CHECK_FALSE(plugin_ipc::choose_unconfined(key, error, shown));
        CHECK_FALSE(error.empty());
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
        CHECK(plugin_ipc::choose_unconfined(key, error, plugin_ipc::unconfined_choice_hash(key)));
        CHECK(plugin_ipc::make_sandbox_spec(key).unconfined);

        // Removing the plugin removes the choice: the same files installed again are sandboxed.
        REQUIRE(manager.delete_plugin(key, error));
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
    }
}

// ---- a real plain spawn next to a sandboxed helper (Windows) --------------------------------------

#ifdef _WIN32
namespace {

std::string unique_key(const char* stem)
{
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);
    static std::atomic<unsigned> seq{0};
    return std::string("test.um1.") + stem + "." + std::to_string(::GetCurrentProcessId()) + "." +
           std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + "." +
           std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
}

struct TestKeysOff
{
    ~TestKeysOff() { plugin_ipc::set_test_only_plugin_keys_for_testing(false); }
};

plugin_ipc::SandboxSpec probe_spec(const ScopedDataDir& data, const std::string& key, bool unconfined)
{
    fs::create_directories(data.plugins_dir());
    plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(key, {});
    spec.plugin_key              = key;
    spec.python_home             = PythonInterpreter::bundled_python_home();
    spec.plugin_root             = data.plugins_dir().string();
    spec.data_dir                = data.dir.string();
    spec.unconfined              = unconfined;
    return spec;
}

bool spawn_and_handshake(plugin_ipc::SpawnedHost& host, const plugin_ipc::SandboxSpec& spec, plugin_ipc::SandboxReport& report,
                         std::string& error)
{
    if (!plugin_ipc::spawn_host(host, spec, error))
        return false;
    json hello = {
        {"type", plugin_ipc::k_type_hello}, {"protocol_version", plugin_ipc::k_protocol_version},
        {"data_dir", data_dir()},           {"resources_dir", resources_dir()},
        {"sandbox", plugin_ipc::sandbox_spec_to_json(spec)},
    };
    json reply;
    if (!host.channel.write_json(hello, plugin_ipc::k_handshake_timeout_ms, error) ||
        !host.channel.read_json(reply, plugin_ipc::k_handshake_timeout_ms, error)) {
        plugin_ipc::enrich_host_error(host, error);
        return false;
    }
    if (reply.value("type", std::string()) != plugin_ipc::k_type_hello_ok || !reply.contains("sandbox")) {
        error = "unexpected handshake reply: " + reply.dump();
        return false;
    }
    report = plugin_ipc::sandbox_report_from_json(reply["sandbox"]);
    return true;
}

} // namespace

TEST_CASE("UM-1: an unconfined spawn and close leave a live sandboxed helper's grants alone", "[PluginUnconfined][windows][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (PythonInterpreter::bundled_python_home().empty())
        SKIP("bundled Python not found");
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);

    TestKeysOff   keys_off;
    ScopedDataDir data("um1-spawn");

    ScopedSpawnedHost sandboxed;
    const auto        sandboxed_spec = probe_spec(data, unique_key("Live"), false);
    sandboxed.sandbox_plugin_key     = sandboxed_spec.plugin_key;
    plugin_ipc::SandboxReport report;
    std::string               error;
    const bool                ok = spawn_and_handshake(sandboxed.host, sandboxed_spec, report, error);
    INFO("sandboxed spawn error: " << error);
    REQUIRE(ok);
    REQUIRE(report.applied);
    CHECK(sandboxed.host.holds_grants);
    CHECK(plugin_ipc::observe_host_confinement(sandboxed.host) == HostConfinement::Confined);
    const std::vector<std::string> grants_before = plugin_ipc::win_granted_paths_for_testing();
    REQUIRE_FALSE(grants_before.empty());

    std::vector<std::string> grants_with_plain;
    {
        ScopedSpawnedHost         plain;
        plugin_ipc::SandboxReport plain_report;
        std::string               plain_error;
        const bool                plain_ok = spawn_and_handshake(plain.host, probe_spec(data, unique_key("Plain"), true), plain_report, plain_error);
        INFO("unconfined spawn error: " << plain_error);
        REQUIRE(plain_ok);
        CHECK_FALSE(plain.host.holds_grants);
        CHECK(plain.host.unconfined);
        // The child skipped the sandbox and said why; EdgeSlicer's own look agrees.
        CHECK_FALSE(plain_report.applied);
        CHECK(plain_report.kind == plugin_ipc::k_sandbox_kind_none);
        CHECK(plain_report.detail == plugin_ipc::k_unconfined_detail);
        CHECK(plugin_ipc::observe_host_confinement(plain.host) == HostConfinement::Unconfined);
        std::string why;
        CHECK(plugin_ipc::verify_child_sandbox(plain.host, plain_report, why));

        // D7: kill-on-close and a 4 GiB cap; no active-process limit and no UI restrictions.
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
        REQUIRE(::QueryInformationJobObject(static_cast<HANDLE>(plain.host.job), JobObjectExtendedLimitInformation, &jeli, sizeof(jeli),
                                            nullptr));
        CHECK((jeli.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0);
        CHECK((jeli.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_ACTIVE_PROCESS) == 0);
        CHECK(jeli.ProcessMemoryLimit == static_cast<SIZE_T>(4ull * 1024ull * 1024ull * 1024ull));
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
        REQUIRE(::QueryInformationJobObject(static_cast<HANDLE>(plain.host.job), JobObjectBasicUIRestrictions, &ui, sizeof(ui), nullptr));
        CHECK(ui.UIRestrictionsClass == 0);

        grants_with_plain = plugin_ipc::win_granted_paths_for_testing();
    } // the unconfined helper is killed and closed here
    const std::vector<std::string> grants_after = plugin_ipc::win_granted_paths_for_testing();

    // The sandboxed helper's grant session is untouched by both the spawn and the close.
    CHECK(grants_with_plain == grants_before);
    CHECK(grants_after == grants_before);
    CHECK(::WaitForSingleObject(static_cast<HANDLE>(sandboxed.host.process), 0) == WAIT_TIMEOUT);

    // The sandboxed job still has its limits.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    REQUIRE(::QueryInformationJobObject(static_cast<HANDLE>(sandboxed.host.job), JobObjectExtendedLimitInformation, &jeli, sizeof(jeli),
                                        nullptr));
    CHECK(jeli.ProcessMemoryLimit == static_cast<SIZE_T>(1024ull * 1024ull * 1024ull));
}
#endif // _WIN32

// ---- end to end through PluginHostClient ---------------------------------------------------------

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"um1-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct ReplyFilter
{
    explicit ReplyFilter(std::function<void(json&)> filter) { PluginHostClient::set_reply_filter_for_testing(std::move(filter)); }
    ~ReplyFilter() { PluginHostClient::set_reply_filter_for_testing({}); }
};

struct ScopedUnavailablePrompt
{
    std::atomic<int> asked{0};
    explicit ScopedUnavailablePrompt()
    {
        plugin_ipc::set_sandbox_unavailable_prompt_for_testing([this](const std::string&, const std::string&) {
            asked.fetch_add(1);
            return plugin_ipc::SandboxUnavailableChoice::DontRun;
        });
    }
    ~ScopedUnavailablePrompt() { plugin_ipc::set_sandbox_unavailable_prompt_for_testing({}); }
};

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

// What the plugin can reach, and from which process.
const char* const PROBE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Um1 Probe"
# type = "script"
# ///
import json, os, orca

DD = r'''__DATA__'''

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Probe"
    def execute(self):
        out = {"pid": os.getpid()}
        def t(name, fn):
            try:
                fn()
                out[name] = "ok"
            except Exception as e:
                out[name] = type(e).__name__
        def downloads():
            d = os.path.join(DD, "model_downloads")
            os.makedirs(d, exist_ok=True)
            with open(os.path.join(d, "probe.txt"), "w") as f:
                f.write("x")
        t("model_downloads", downloads)
        t("trust", lambda: open(os.path.join(DD, "orca_plugins", "trust.json"), "rb").close())
        t("hub", lambda: open(os.path.join(DD, "hub", "hub.json"), "rb").close())
        return orca.ExecutionResult.success(json.dumps(out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";

std::string probe_source(const fs::path& data_dir)
{
    std::string       src = PROBE_SOURCE;
    const std::string tag = "__DATA__";
    src.replace(src.find(tag), tag.size(), data_dir.generic_string());
    return src;
}

json run_probe(PluginManager& manager, const std::string& key, const std::string& cap = "Probe")
{
    const ScriptCompletion run = run_script(manager, key, cap);
    INFO(run.error);
    REQUIRE(run.error.empty());
    INFO(run.result.message);
    return json::parse(run.result.message);
}

bool wait_helper_stopped(const std::string& key)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!PluginHostClient::instance().helper_sandbox_status(key).running)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

} // namespace

TEST_CASE("UM-1: a plugin switched to no sandbox runs as a plain helper; the status comes from the token", "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here, so there is nothing to compare");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport          helper_import;
    ScopedDataDir         data("um1-e2e");
    ScopedAllowUnconfined allow(1);
    const std::string     key = "Um1_Probe";
    write_file(data.plugins_dir() / key / (key + ".py"), probe_source(data.dir));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    PluginHostClient& client = PluginHostClient::instance();

    // Key on, no choice: sandboxed.
    const json sandboxed = run_probe(manager, key);
    CHECK(sandboxed.value("model_downloads", "") != "ok");
    CHECK(sandboxed.value("trust", "") == "PermissionError");
    CHECK(sandboxed.value("hub", "") == "PermissionError");
    {
        const auto st = client.helper_sandbox_status(key);
        CHECK(st.running);
        CHECK_FALSE(st.unconfined_spec);
        CHECK(st.confinement == HostConfinement::Confined);
        CHECK_FALSE(client.helper_runs_without_sandbox(key));
    }

    // The user's choice: the helper restarts without the sandbox.
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    const json unconfined = run_probe(manager, key);
    CHECK(unconfined.value("pid", 0) != sandboxed.value("pid", 0));
    CHECK(unconfined.value("model_downloads", "") == "ok");
    // The secret-store deny-list still answers no to Python-level opens (best effort).
    CHECK(unconfined.value("trust", "") == "PermissionError");
    CHECK(unconfined.value("hub", "") == "PermissionError");
    {
        const auto st = client.helper_sandbox_status(key);
        CHECK(st.running);
        CHECK(st.unconfined_spec);
        CHECK(st.confinement == HostConfinement::Unconfined);
        CHECK(st.report.detail == plugin_ipc::k_unconfined_detail);
        CHECK(client.helper_runs_without_sandbox(key));
    }

    // Global key off: running unconfined helpers stop; the next run is sandboxed again.
    allow.set(0);
    client.stop_unconfined_helpers();
    CHECK(wait_helper_stopped(key));
    CHECK_FALSE(client.helper_runs_without_sandbox(key));
    const json again = run_probe(manager, key);
    CHECK(again.value("model_downloads", "") != "ok");
    CHECK(client.helper_sandbox_status(key).confinement == HostConfinement::Confined);
    // The choice was kept, only ignored.
    CHECK(plugin_trust::unconfined_plugin_keys() == std::vector<std::string>{key});

    allow.set(1);
    REQUIRE(plugin_ipc::choose_sandboxed(key, error));
    manager.unload_plugin(key);
}

namespace {

// A script that starts a program of its own, says so in a file, then never returns by itself.
const char* const LOOP_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Um1 Loop"
# type = "script"
# ///
import json, os, subprocess, sys, time, orca

DD = r'''__DATA__'''

class Loop(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Loop"
    def execute(self):
        if os.name == "nt":
            cmd = [os.path.join(os.environ["SYSTEMROOT"], "System32", "ping.exe"), "-n", "100", "127.0.0.1"]
        else:
            cmd = ["/bin/sleep", "100"]
        p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        with open(os.path.join(DD, "loop.json.tmp"), "w") as f:
            f.write(json.dumps({"pid": os.getpid(), "child": p.pid}))
        os.replace(os.path.join(DD, "loop.json.tmp"), os.path.join(DD, "loop.json"))
        while True:
            time.sleep(0.1)

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Loop)
)PY";

bool process_running(long long pid)
{
#ifdef _WIN32
    HANDLE h = ::OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (h == nullptr)
        return false;
    const bool alive = ::WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    ::CloseHandle(h);
    return alive;
#else
    return ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

bool wait_process_gone(long long pid, std::chrono::seconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (!process_running(pid))
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

struct ScopedWindowed
{
    explicit ScopedWindowed(const std::string& key) { PluginHostClient::set_windowed_plugin_for_testing(key); }
    ~ScopedWindowed() { PluginHostClient::set_windowed_plugin_for_testing(std::string()); }
};

} // namespace

TEST_CASE("UM-1: turning the mode off stops a busy helper and the program it started at once", "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here (the load itself would need Run anyway)");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport          helper_import;
    ScopedDataDir         data("um1-stop");
    ScopedAllowUnconfined allow(1);
    const std::string     key    = "Um1_Loop";
    std::string           source = LOOP_SOURCE;
    source.replace(source.find("__DATA__"), 8, data.dir.generic_string());
    write_file(data.plugins_dir() / key / (key + ".py"), source);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    REQUIRE(plugin_ipc::choose_unconfined(key, error));

    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto                    launch = manager.launch_script_capability(key, "Loop", [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    const fs::path marker   = data.dir / "loop.json";
    const auto     deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (!fs::exists(marker) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(fs::exists(marker));
    json pids;
    {
        boost::nowide::ifstream in(marker.string().c_str());
        in >> pids;
    }
    const long long helper_pid = pids.value("pid", 0LL), child_pid = pids.value("child", 0LL);
    REQUIRE(process_running(helper_pid));
    REQUIRE(process_running(child_pid));

    const auto before = std::chrono::steady_clock::now();
    SECTION("the global key")
    {
        allow.set(0);
        PluginHostClient::instance().stop_unconfined_helpers();
    }
    SECTION("Use the sandbox again, for this plugin")
    {
        PluginHostClient::instance().stop_unconfined_helpers("Um1_Other"); // another plugin's switch
        CHECK(process_running(helper_pid));
        REQUIRE(plugin_ipc::choose_sandboxed(key, error));
        PluginHostClient::instance().stop_unconfined_helpers(key);
    }
    const auto call_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - before).count();
    CHECK(call_ms < 2000); // called from the UI thread
    CHECK_FALSE(PluginHostClient::instance().helper_runs_without_sandbox(key));
    CHECK(wait_process_gone(helper_pid, std::chrono::seconds(10)));
    CHECK(wait_process_gone(child_pid, std::chrono::seconds(10)));
    {
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(30), [&] { return done; }));
    }
    CHECK(completion.error.find("sandbox setting") != std::string::npos);
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
    manager.unload_plugin(key);
}

TEST_CASE("UM-1: a sandboxed plugin next to an unsandboxed one keeps its confinement, its grants and its helper",
          "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here, so there is nothing to compare");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport          helper_import;
    ScopedDataDir         data("um1-pair");
    ScopedAllowUnconfined allow(1);
    PluginManager&        manager = PluginManager::instance();
    const std::string     boxed = "Um1_Boxed", free = "Um1_Free";
    std::string           error;
    for (const std::string& key : {boxed, free}) {
        std::string source = probe_source(data.dir);
        // Its own storage (allowed), and the other plugin's (never).
        const std::string tag = "        return orca.ExecutionResult.success(json.dumps(out))";
        source.replace(source.find(tag), tag.size(),
                       "        def store(k):\n"
                       "            with open(os.path.join(DD, 'orca_plugins', 'plugin_data', k, 'note.txt'), 'a') as f:\n"
                       "                f.write('x')\n"
                       "        t('own', lambda: store('" + key + "'))\n"
                       "        out['localappdata'] = os.environ.get('LOCALAPPDATA', '')\n"
                       "        out['userprofile'] = os.environ.get('USERPROFILE', '')\n"
                       "        out['token'] = os.environ.get('EDGE_MCP_TOKEN', '')\n"
                       "        out['ca'] = os.environ.get('SSL_CERT_FILE', '')\n"
                       "        t('ca_read', lambda: open(out['ca'], 'rb').read())\n"
                       "        t('ca_write', lambda: open(out['ca'], 'ab').write(b'x'))\n"
                       "        t('peer', lambda: store('" + (key == boxed ? free : boxed) + "'))\n" + tag);
        // Two loaded plugins may not share a capability name.
        const std::string cap = "return \"Probe\"";
        source.replace(source.find(cap), cap.size(), "return \"" + key + "\"");
        write_file(data.plugins_dir() / key / (key + ".py"), source);
        fs::create_directories(data.plugins_dir() / "plugin_data" / key);
    }
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    for (const std::string& key : {boxed, free}) {
        REQUIRE(approve_plugin_for_test(key, error));
        manager.load_plugin(key, /*skip_deps=*/true);
        REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    }
    REQUIRE(plugin_ipc::choose_unconfined(free, error));
    ScopedEnvVar      token("EDGE_MCP_TOKEN", "not-for-plugins");

    PluginHostClient& client = PluginHostClient::instance();
    ScopedWindowed    parked(boxed); // as with a page or window open: its helper stays alive
    const json        first = run_probe(manager, boxed, boxed);
    CHECK(first.value("own", "") == "ok");
    const json other = run_probe(manager, free, free);
    CHECK(other.value("model_downloads", "") == "ok");
    CHECK(client.helper_runs_without_sandbox(free));
#ifdef _WIN32
    // M1: started while the sandboxed one is parked, it must not get that plugin's folder.
    const std::string real_local = boost::nowide::getenv("LOCALAPPDATA") ? boost::nowide::getenv("LOCALAPPDATA") : "";
    CHECK(first.value("localappdata", "") != real_local);
    CHECK(other.value("localappdata", "") == real_local);
    // L3: the user's environment; EdgeSlicer's own entries stay out of both.
    // The name of the profile folder (Downloads is found with it), no access to it.
    CHECK(first.value("userprofile", "") == (boost::nowide::getenv("USERPROFILE") ? boost::nowide::getenv("USERPROFILE") : ""));
    CHECK(other.value("userprofile", "") == std::string(boost::nowide::getenv("USERPROFILE") ? boost::nowide::getenv("USERPROFILE") : ""));
    // M2: the certificates are where no package install goes, for the sandboxed helper only.
    CHECK(fs::path(first.value("ca", "")).parent_path().filename() == "ca");
    CHECK(first.value("ca_read", "") == "ok");
    CHECK(first.value("ca_write", "") != "ok");
    CHECK(other.value("ca", "") == std::string(boost::nowide::getenv("SSL_CERT_FILE") ? boost::nowide::getenv("SSL_CERT_FILE") : ""));
#endif
    CHECK(first.value("token", "") == "");
    CHECK(other.value("token", "") == "");
    // Both are alive now, each with its own token.
    CHECK(client.helper_sandbox_status(boxed).confinement == HostConfinement::Confined);
    CHECK_FALSE(client.helper_runs_without_sandbox(boxed));

    const json second = run_probe(manager, boxed, boxed);
    CHECK(second.value("pid", 0) == first.value("pid", 0)); // same helper, not restarted
    CHECK(second.value("own", "") == "ok");                 // its folder grant still works
    CHECK(second.value("model_downloads", "") != "ok");
    CHECK(second.value("trust", "") == "PermissionError");
    CHECK(second.value("peer", "") != "ok");

    // Stopping the other one does not touch it either.
    allow.set(0);
    client.stop_unconfined_helpers();
    CHECK(wait_helper_stopped(free));
    const json third = run_probe(manager, boxed, boxed);
    CHECK(third.value("pid", 0) == first.value("pid", 0));
    CHECK(third.value("own", "") == "ok");
    CHECK(third.value("model_downloads", "") != "ok");
    manager.unload_plugin(free);
    manager.unload_plugin(boxed);
}

TEST_CASE("UM-1: an updated plugin runs in the sandbox again; forged fields from a helper change nothing",
          "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here, so there is nothing to compare");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport          helper_import;
    ScopedDataDir         data("um1-update");
    ScopedAllowUnconfined allow(1);
    const std::string     key = "Um1_Update";
    write_file(data.plugins_dir() / key / (key + ".py"), probe_source(data.dir));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    PluginHostClient& client = PluginHostClient::instance();

    SECTION("a file changed and approved again")
    {
        REQUIRE(plugin_ipc::choose_unconfined(key, error));
        const json before = run_probe(manager, key);
        REQUIRE(before.value("model_downloads", "") == "ok");
        REQUIRE(client.helper_runs_without_sandbox(key));

        client.stop_stale_unconfined_helpers();
        CHECK(client.helper_runs_without_sandbox(key)); // nothing changed yet

        write_file(data.plugins_dir() / key / (key + ".py"), probe_source(data.dir) + "\n# 1.1\n");
        // The old version's helper goes as soon as EdgeSlicer looks, not only at the next run.
        client.stop_stale_unconfined_helpers();
        CHECK_FALSE(client.helper_runs_without_sandbox(key));
        CHECK(wait_process_gone(before.value("pid", 0LL), std::chrono::seconds(10)));
        REQUIRE(approve_plugin_for_test(key, error));
        const json after = run_probe(manager, key);
        CHECK(after.value("pid", 0) != before.value("pid", 0));
        CHECK(after.value("model_downloads", "") != "ok");
        CHECK(client.helper_sandbox_status(key).confinement == HostConfinement::Confined);
        CHECK_FALSE(client.helper_runs_without_sandbox(key));
    }
    SECTION("every message of a sandboxed helper carries forged mode fields")
    {
        client.drop_helper(key);
        REQUIRE(wait_helper_stopped(key));
        ReplyFilter forge([](json& msg) {
            msg["unconfined"]     = true;
            msg["unconfined_spec"] = true;
            msg["mode"]           = 1;
            if (msg.contains("sandbox") && msg["sandbox"].is_object())
                msg["sandbox"]["unconfined"] = true;
            if (msg.value("type", std::string()) == plugin_ipc::k_type_host_call && msg.contains("args") && msg["args"].is_object())
                msg["args"]["unconfined"] = true;
        });
        const json out = run_probe(manager, key);
        CHECK(out.value("model_downloads", "") != "ok");
        CHECK(out.value("trust", "") == "PermissionError");
        const auto st = client.helper_sandbox_status(key);
        CHECK_FALSE(st.unconfined_spec);
        CHECK(st.confinement == HostConfinement::Confined);
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
    }
    manager.unload_plugin(key);
}

TEST_CASE("UM-1: the unavailable prompt is skipped for a chosen no-sandbox plugin; a helper's own 'none' is a failure",
          "[PluginUnconfined][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    if (!test_os_sandbox_will_apply())
        SKIP("the OS sandbox does not apply here (the load itself would need Run anyway)");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport          helper_import;
    ScopedDataDir         data("um1-prompt");
    ScopedAllowUnconfined allow(1);
    const std::string     key = "Um1_Prompt";
    write_file(data.plugins_dir() / key / (key + ".py"), probe_source(data.dir));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    // Pin only: no stored Run anyway, so a sandboxed run without a sandbox must be refused.
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    REQUIRE(plugin_trust::pin_hash(key, plugin_trust::sha256_plugin_tree(fs::path(descriptor.plugin_root), error), error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));

    // The helper the load started stays; each case needs a new one (a new handshake).
    PluginHostClient::instance().drop_helper(key);
    REQUIRE(wait_helper_stopped(key));
    ScopedUnavailablePrompt prompt;

    SECTION("a sandboxed helper that reports 'none, user chose no sandbox' is refused, not treated as the choice")
    {
        ReplyFilter forge([](json& msg) {
            if (msg.value("type", std::string()) == plugin_ipc::k_type_hello_ok)
                msg["sandbox"] = {{"applied", false}, {"kind", plugin_ipc::k_sandbox_kind_none}, {"detail", plugin_ipc::k_unconfined_detail}};
        });
        const ScriptCompletion run = run_script(manager, key, "Probe");
        CHECK_FALSE(run.error.empty());
        CHECK(prompt.asked.load() >= 1);
        CHECK_FALSE(plugin_trust::is_unsandboxed(key));
        CHECK(plugin_trust::unconfined_plugin_keys().empty());
        CHECK_FALSE(PluginHostClient::instance().helper_runs_without_sandbox(key));
    }
    SECTION("FORCE_UNAVAILABLE: asked (and refused) sandboxed, not asked unconfined")
    {
        PluginHostClient::set_allow_env_overrides_for_testing(true);
        struct EnvOff
        {
            ~EnvOff() { PluginHostClient::set_allow_env_overrides_for_testing(false); }
        } env_off;
        ScopedEnvVar force(plugin_ipc::k_env_sandbox_force_unavailable, "1");

        const ScriptCompletion refused = run_script(manager, key, "Probe");
        CHECK_FALSE(refused.error.empty());
        const int asked_sandboxed = prompt.asked.load();
        CHECK(asked_sandboxed >= 1);

        REQUIRE(plugin_ipc::choose_unconfined(key, error));
        const ScriptCompletion ran = run_script(manager, key, "Probe");
        INFO(ran.error);
        CHECK(ran.error.empty());
        CHECK(prompt.asked.load() == asked_sandboxed);
        CHECK(PluginHostClient::instance().helper_runs_without_sandbox(key));
        REQUIRE(plugin_ipc::choose_sandboxed(key, error));
    }
    manager.unload_plugin(key);
}
