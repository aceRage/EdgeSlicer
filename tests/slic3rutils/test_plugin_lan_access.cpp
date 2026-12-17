// Owner decision 2026-12-01 (PR B, feat/plugins-lan-permission): a plugin may talk to devices on
// the local network only if the user allows it. Per plugin and version (trust.json), default deny,
// revocable; on Windows the helper of an allowed plugin also gets the AppContainer capability
// privateNetworkClientServer, and only that plugin's helper. All state lives in a scratch data dir.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>

#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using plugin_ipc::NetworkTargetKind;
using plugin_ipc::SandboxSpec;
using plugin_trust::LanAccess;

namespace {

struct ScopedLanPrompt
{
    explicit ScopedLanPrompt(plugin_ipc::LanConsentPrompt prompt) { plugin_ipc::set_lan_consent_prompt_for_testing(std::move(prompt)); }
    ~ScopedLanPrompt() { plugin_ipc::set_lan_consent_prompt_for_testing({}); }
};

} // namespace

TEST_CASE("LAN: network targets are sorted into internet, local network and loopback", "[PluginLan]")
{
    using K = NetworkTargetKind;
    CHECK(plugin_ipc::sandbox_network_target_kind("https://makerworld.com") == K::Internet);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://8.8.8.8:80/x") == K::Internet);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://192.168.1.50:7912/api") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("10.0.0.5:7125") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://172.16.0.1") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://172.32.0.1") == K::Internet);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://169.254.10.1") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://100.101.102.103") == K::Lan); // CGNAT / tailnet
    CHECK(plugin_ipc::sandbox_network_target_kind("http://spoolman.local:7912") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://printer.home.arpa") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://octopi") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://user:pw@192.168.0.2/") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://[fd12:3456::1]:8080/") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://[fe80::1]/") == K::Lan);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://[2606:4700::1111]/") == K::Internet);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://localhost:5000") == K::Loopback);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://127.0.0.1:5000") == K::Loopback);
    CHECK(plugin_ipc::sandbox_network_target_kind("[::1]:80") == K::Loopback);
    CHECK(plugin_ipc::sandbox_network_target_kind("") == K::Invalid);
    CHECK(plugin_ipc::sandbox_network_target_kind("http://999.1.1.1") == K::Internet); // not an address: a (bad) name with dots

    PluginPermissions internet_only;
    internet_only.network_http = {"https://api.example.com"};
    CHECK_FALSE(plugin_ipc::permissions_want_lan(internet_only));
    PluginPermissions loopback_only;
    loopback_only.network_http = {"http://127.0.0.1:5000"};
    CHECK_FALSE(plugin_ipc::permissions_want_lan(loopback_only));
    PluginPermissions lan_socket;
    lan_socket.network_socket = {"192.168.1.20:7125"};
    CHECK(plugin_ipc::permissions_want_lan(lan_socket));
}

TEST_CASE("LAN: the helper gets privateNetworkClientServer only when the user allowed it", "[PluginLan]")
{
    SandboxSpec spec;
    CHECK(plugin_ipc::sandbox_network_capability_names(spec).empty());
    spec.allow_network = true;
    CHECK(plugin_ipc::sandbox_network_capability_names(spec) == std::vector<std::string>{"internetClient"});
    spec.allow_lan = true;
    CHECK(plugin_ipc::sandbox_network_capability_names(spec) == std::vector<std::string>{"internetClient", "privateNetworkClientServer"});
    spec.allow_network = false;
    CHECK(plugin_ipc::sandbox_network_capability_names(spec) == std::vector<std::string>{"privateNetworkClientServer"});
}

TEST_CASE("LAN: the grant is part of the helper spec, so a change restarts the helper", "[PluginLan]")
{
    SandboxSpec a;
    a.plugin_key    = "P";
    a.allow_network = true;
    SandboxSpec b = a;
    CHECK(plugin_ipc::sandbox_specs_equal(a, b));
    b.allow_lan = true;
    CHECK_FALSE(plugin_ipc::sandbox_specs_equal(a, b));

    // Sent to the helper; the parent-only fields are not.
    b.lan_wanted     = true;
    b.plugin_version = "1.2";
    const auto json  = plugin_ipc::sandbox_spec_to_json(b);
    CHECK(json.value("allow_lan", false));
    CHECK_FALSE(json.contains("lan_wanted"));
    CHECK_FALSE(json.contains("plugin_version"));
    SandboxSpec parsed;
    std::string error;
    REQUIRE(plugin_ipc::sandbox_spec_from_json(json, parsed, error));
    CHECK(parsed.allow_lan);
    CHECK_FALSE(parsed.lan_wanted);
}

TEST_CASE("LAN: decisions persist per plugin and version, are revocable and default to ask", "[PluginLan][PluginTrust]")
{
    ScopedDataDir data("plugin-lan-trust");
    std::string   error;
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Unknown);

    REQUIRE(plugin_trust::set_lan_access("Spool", "1.0", true, error));
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Allowed);
    CHECK(plugin_trust::lan_access("Other", "1.0") == LanAccess::Unknown);
    // An update asks again.
    CHECK(plugin_trust::lan_access("Spool", "1.1") == LanAccess::Unknown);

    // Revoke (Home > Plugins) stores Denied; a new decision replaces the old one.
    REQUIRE(plugin_trust::set_lan_access("Spool", "1.0", false, error));
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Denied);
    REQUIRE(plugin_trust::set_lan_access("Spool", "1.1", true, error));
    CHECK(plugin_trust::lan_access("Spool", "1.1") == LanAccess::Allowed);
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Unknown);
    CHECK(plugin_trust::load_trust_store().lan.size() == 1);

    // Other trust.json content survives a LAN write, and the reverse.
    REQUIRE(plugin_trust::allow_unsandboxed("Spool", std::string(64, 'a'), error));
    CHECK(plugin_trust::lan_access("Spool", "1.1") == LanAccess::Allowed);
    REQUIRE(plugin_trust::set_lan_access("Other", "2", false, error));
    CHECK(plugin_trust::is_unsandboxed("Spool", std::string(64, 'a')));

    REQUIRE(plugin_trust::clear_lan_access("Spool", error));
    CHECK(plugin_trust::lan_access("Spool", "1.1") == LanAccess::Unknown);
    CHECK(plugin_trust::lan_access("Other", "2") == LanAccess::Denied);
}

TEST_CASE("LAN: malformed or corrupt entries never allow", "[PluginLan][PluginTrust]")
{
    ScopedDataDir  data("plugin-lan-corrupt");
    const fs::path sidecar = plugin_trust::trust_sidecar_path();
    fs::create_directories(sidecar.parent_path());
    std::ofstream(sidecar.string()) << R"({"version":1,"publishers":[],"pins":[],"unsandboxed":[],)"
                                    << R"("lan":["Spool",{"plugin_key":"Spool","version":"1","allowed":"yes"},)"
                                    << R"({"plugin_key":"","version":"1","allowed":true},{"plugin_key":"Ok","version":"1","allowed":true}]})"
                                    << "\n";
    CHECK(plugin_trust::lan_access("Spool", "1") == LanAccess::Unknown);
    CHECK(plugin_trust::lan_access("Ok", "1") == LanAccess::Allowed);

    std::ofstream(sidecar.string(), std::ios::trunc) << "{not json\n";
    CHECK(plugin_trust::lan_access("Ok", "1") == LanAccess::Unknown);
    std::string error;
    CHECK_FALSE(plugin_trust::set_lan_access("Ok", "1", true, error));
}

TEST_CASE("LAN: the spec carries the stored decision for this plugin version only", "[PluginLan][PluginSandbox]")
{
    ScopedDataDir    data("plugin-lan-spec");
    PluginDescriptor descriptor;
    descriptor.plugin_key = "Lan_Spec";
    descriptor.version    = "3.0";
    PluginPermissions permissions;
    permissions.network_http = {"http://192.168.1.50"};

    SandboxSpec spec = plugin_ipc::make_sandbox_spec(descriptor, permissions, {});
    CHECK(spec.allow_network);
    CHECK(spec.lan_wanted);
    CHECK_FALSE(spec.allow_lan); // default deny
    CHECK(spec.plugin_version == "3.0");

    std::string error;
    REQUIRE(plugin_trust::set_lan_access("Lan_Spec", "3.0", true, error));
    spec = plugin_ipc::make_sandbox_spec(descriptor, permissions, {});
    CHECK(spec.allow_lan);

    // Another plugin (same grants) gets nothing from this decision.
    PluginDescriptor other = descriptor;
    other.plugin_key       = "Not_Allowed";
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(other, permissions, {}).allow_lan);

    descriptor.version = "3.1";
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(descriptor, permissions, {}).allow_lan);
}

TEST_CASE("LAN: first use asks once; the answer is stored and not asked again", "[PluginLan]")
{
    ScopedDataDir data("plugin-lan-prompt");
    int           asked = 0;
    std::string   asked_name;
    std::string   error;
    {
        ScopedLanPrompt prompt([&](const std::string&, const std::string& name) {
            ++asked;
            asked_name = name;
            return plugin_ipc::LanConsentChoice::Allow;
        });
        CHECK(plugin_ipc::request_lan_access("Spool", "1.0", error));
        CHECK(asked == 1);
        CHECK(asked_name == "Spool"); // no descriptor: the key stands in for the name
        CHECK(plugin_ipc::request_lan_access("Spool", "1.0", error));
        CHECK(asked == 1);
        CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Allowed);
    }
    {
        ScopedLanPrompt prompt([&](const std::string&, const std::string&) {
            ++asked;
            return plugin_ipc::LanConsentChoice::Deny;
        });
        CHECK_FALSE(plugin_ipc::request_lan_access("Spool", "2.0", error)); // update: asked again
        CHECK(asked == 2);
        CHECK(plugin_trust::lan_access("Spool", "2.0") == LanAccess::Denied);
        CHECK_FALSE(plugin_ipc::request_lan_access("Spool", "2.0", error));
        CHECK(asked == 2);
    }
    // No dialog can be shown (no app, no seam): deny and store nothing.
    CHECK_FALSE(plugin_ipc::request_lan_access("Fresh", "1", error));
    CHECK_FALSE(error.empty());
    CHECK(plugin_trust::lan_access("Fresh", "1") == LanAccess::Unknown);
    CHECK(plugin_ipc::lan_consent_message("Spoolman Sync").find("Spoolman Sync") != std::string::npos);
}

#ifdef _WIN32
TEST_CASE("LAN: a spawned helper's token has privateNetworkClientServer only when granted", "[PluginLan][PluginSandbox][windows][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!test_os_sandbox_will_apply())
        SKIP("OS sandbox is not applied in this environment: " + plugin_ipc::probe_os_sandbox().reason);

    ScopedDataDir data("plugin-lan-spawn");
    fs::create_directories(data.plugins_dir());
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);

    for (const bool lan : {false, true}) {
        DYNAMIC_SECTION("allow_lan=" << lan)
        {
            SandboxSpec spec;
            spec.plugin_key    = std::string("test.lanspawn.") + (lan ? "on" : "off");
            spec.python_home   = PythonInterpreter::bundled_python_home();
            spec.plugin_root   = data.plugins_dir().string();
            spec.allow_network = true;
            spec.allow_lan     = lan;
            ScopedSpawnedHost spawned;
            spawned.sandbox_plugin_key = spec.plugin_key;
            std::string error;
            const bool  spawned_ok = plugin_ipc::spawn_host(spawned.host, spec, error);
            INFO("spawn error: " << error);
            REQUIRE(spawned_ok);
            std::string why_internet, why_lan;
            const bool  internet = plugin_ipc::win_process_has_capability_for_testing(spawned.host.process, "internetClient", &why_internet);
            const bool  private_net =
                plugin_ipc::win_process_has_capability_for_testing(spawned.host.process, "privateNetworkClientServer", &why_lan);
            INFO("internetClient: " << why_internet);
            INFO("privateNetworkClientServer: " << why_lan);
            CHECK(internet);
            CHECK(private_net == lan);
        }
    }
}
#endif
