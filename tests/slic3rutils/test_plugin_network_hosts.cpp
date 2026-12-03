// Network permissions keyed by host name (owner hand test 2026-12-02, 3D Model Search):
//  - a connect to an address the plugin got from a name lookup is judged and asked as that name;
//    only public addresses are translated, local-network and loopback ones keep their own rules;
//  - one question per plugin and target at a time, a No is remembered for a while;
//  - an Allow given while a hosted plugin runs takes effect for it at once (Windows: every helper
//    starts with internet access; LAN stays off without the LAN Allow).
// No real DNS: a fake resolver stands in for the OS.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginNetworkHosts.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginLocalhostRelay.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using plugin_net::HostMap;
using plugin_net::PromptGate;

namespace {

struct FakeDns
{
    std::map<std::string, std::vector<std::string>> answers;
    int                                             lookups = 0;

    FakeDns()
    {
        plugin_net::set_resolver_for_testing([this](const std::string& host) {
            ++lookups;
            const auto it = answers.find(host);
            return it == answers.end() ? std::vector<std::string>{} : it->second;
        });
        HostMap::instance().clear();
    }
    ~FakeDns()
    {
        plugin_net::set_resolver_for_testing({});
        HostMap::instance().clear();
    }
};

struct ScopedGate
{
    ScopedGate() { PromptGate::instance().forget({}); }
    ~ScopedGate()
    {
        PromptGate::instance().set_deny_ttl_for_testing(std::chrono::minutes(2));
        PromptGate::instance().forget({});
    }
};

const char* const NET_PLUGIN_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Net Hosts"
# description = "Network keying fixture"
# author = "OrcaSlicer"
# version = "1.0"
# type = "script"
# ///
)PY";

} // namespace

TEST_CASE("Network hosts: socket address targets are read as the audit hook prints them", "[PluginNetHosts]")
{
    std::string host;
    int         port = 0;
    REQUIRE(plugin_net::parse_socket_address("('104.18.26.143', 443)", host, port));
    CHECK(host == "104.18.26.143");
    CHECK(port == 443);
    REQUIRE(plugin_net::parse_socket_address("('2606:4700::6812:1A8F', 443, 0, 0)", host, port));
    CHECK(host == "2606:4700::6812:1a8f");
    CHECK(port == 443);
    REQUIRE(plugin_net::parse_socket_address("[::1]:8000", host, port));
    CHECK(host == "::1");
    CHECK(port == 8000);
    REQUIRE(plugin_net::parse_socket_address("Api.Printables.com", host, port));
    CHECK(host == "api.printables.com");
    CHECK(port == -1);
    REQUIRE(plugin_net::parse_socket_address("www.nexprint.com:443", host, port));
    CHECK(host == "www.nexprint.com");
    CHECK(port == 443);
    CHECK_FALSE(plugin_net::parse_socket_address("", host, port));
    CHECK_FALSE(plugin_net::parse_socket_address("('unterminated, 443)", host, port));

    CHECK(plugin_net::is_ip_literal("104.18.26.143"));
    CHECK(plugin_net::is_ip_literal("2606:4700::6812:1a8f"));
    CHECK(plugin_net::is_ip_literal("::1"));
    CHECK_FALSE(plugin_net::is_ip_literal("api.printables.com"));
    CHECK_FALSE(plugin_net::is_ip_literal("1.2.3"));
}

TEST_CASE("Network hosts: a connect to a resolved public address is judged as the host name", "[PluginNetHosts]")
{
    FakeDns dns;
    dns.answers["api.printables.com"] = {"104.18.26.143", "104.18.27.143", "2606:4700:0:0:0:0:6812:1a8f"};

    CHECK(plugin_net::record_resolution("Search", "api.printables.com") == 3);
    CHECK(plugin_net::connect_host_candidates("Search", "('104.18.26.143', 443)", {}) == std::vector<std::string>{"api.printables.com"});
    CHECK(plugin_net::connect_host_candidates("Search", "('104.18.27.143', 443)", {}) == std::vector<std::string>{"api.printables.com"});
    // IPv6 in another spelling of the same address.
    CHECK(plugin_net::connect_host_candidates("Search", "('2606:4700::6812:1a8f', 443, 0, 0)", {}) ==
          std::vector<std::string>{"api.printables.com"});

    // Per plugin: another plugin's lookups name nothing for this one.
    CHECK(plugin_net::connect_host_candidates("Other", "('104.18.26.143', 443)", {}).empty());
    // An address nobody resolved keeps its address target.
    CHECK(plugin_net::connect_host_candidates("Search", "('203.0.113.9', 443)", {}).empty());
    // An address literal is never "resolved" into the map.
    CHECK(plugin_net::record_resolution("Search", "198.51.100.7") == 0);
    CHECK(plugin_net::connect_host_candidates("Search", "('198.51.100.7', 443)", {}).empty());

    // Two names on one address (a CDN): both are candidates.
    dns.answers["www.nexprint.com"] = {"104.18.26.143"};
    plugin_net::record_resolution("Search", "www.nexprint.com");
    CHECK(plugin_net::connect_host_candidates("Search", "('104.18.26.143', 443)", {}) ==
          std::vector<std::string>{"api.printables.com", "www.nexprint.com"});

    HostMap::instance().forget("Search");
    CHECK(plugin_net::connect_host_candidates("Search", "('104.18.26.143', 443)", {}).empty());
}

TEST_CASE("Network hosts: the last looked-up name is accepted only if it really resolves to the address", "[PluginNetHosts]")
{
    FakeDns dns;
    dns.answers["cdn.example.com"] = {"93.184.216.34"};

    // Not in the map yet (the OS answered differently a moment before): verified by a new lookup.
    CHECK(plugin_net::connect_host_candidates("Search", "('93.184.216.34', 443)", "cdn.example.com") ==
          std::vector<std::string>{"cdn.example.com"});
    CHECK(HostMap::instance().hosts_for("Search", "93.184.216.34") == std::vector<std::string>{"cdn.example.com"});
    // A plugin cannot launder another address through a granted name it looked up.
    CHECK(plugin_net::connect_host_candidates("Search", "('203.0.113.50', 443)", "cdn.example.com").empty());
}

TEST_CASE("Network hosts: local-network and loopback addresses keep their own rules whatever name led there",
          "[PluginNetHosts][PluginLan]")
{
    FakeDns dns;
    // DNS rebinding: a public-looking name that answers with a LAN, loopback or link-local address.
    dns.answers["rebind.example.com"] = {"192.168.1.20", "127.0.0.1", "169.254.1.1", "10.0.0.5", "::1", "fd00::5"};
    plugin_net::record_resolution("Search", "rebind.example.com");

    for (const char* target : {"('192.168.1.20', 80)", "('127.0.0.1', 13640)", "('169.254.1.1', 80)", "('10.0.0.5', 7912)",
                               "('::1', 8000, 0, 0)", "('fd00::5', 80, 0, 0)"}) {
        INFO(target);
        CHECK(plugin_net::connect_host_candidates("Search", target, "rebind.example.com").empty());
    }

    // This computer's own public address goes through the localhost relay's rules (port-required
    // grants, hub ports refused), never through a name that resolved to it.
    plugin_ipc::set_this_computer_addresses_for_testing(std::vector<std::string>{"203.0.113.77"});
    dns.answers["me.example.com"] = {"203.0.113.77"};
    plugin_net::record_resolution("Search", "me.example.com");
    CHECK(plugin_net::connect_host_candidates("Search", "('203.0.113.77', 13640)", "me.example.com").empty());
    plugin_ipc::set_this_computer_addresses_for_testing(std::nullopt);
}

TEST_CASE("Network hosts: one question per target at a time, a No is remembered", "[PluginNetHosts]")
{
    ScopedGate        gate_guard;
    PromptGate&       gate = PromptGate::instance();
    const std::string key  = PromptGate::key("Search", 6, {"api.printables.com"});
    CHECK(key != PromptGate::key("Search", 6, {"api.bambulab.com"}));
    CHECK(key != PromptGate::key("Other", 6, {"api.printables.com"}));

    SECTION("concurrent callers share one dialog")
    {
        std::mutex              m;
        std::condition_variable cv;
        bool                    release = false;
        std::atomic<int>        asked{0};
        std::atomic<int>        yes{0};
        const auto              ask = [&] {
            ++asked;
            std::unique_lock<std::mutex> lock(m);
            cv.wait(lock, [&] { return release; });
            return true;
        };
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; ++i)
            threads.emplace_back([&] {
                if (gate.ask(key, ask))
                    ++yes;
            });
        // Let every thread reach the gate, then answer the one dialog.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (asked.load() == 0 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // While it is open, the UI thread does not wait on it.
        CHECK_FALSE(gate.ask(key, [] { return true; }, {}, /*wait_if_open=*/false));
        {
            std::lock_guard<std::mutex> lock(m);
            release = true;
        }
        cv.notify_all();
        for (auto& t : threads)
            t.join();
        CHECK(asked.load() == 1);
        CHECK(yes.load() == 4);
        CHECK_FALSE(gate.recently_denied(key));
    }

    SECTION("a No is not asked again until it expires or a new helper starts")
    {
        int asked = 0;
        CHECK_FALSE(gate.ask(key, [&] { ++asked; return false; }));
        CHECK_FALSE(gate.ask(key, [&] { ++asked; return true; }));
        CHECK(asked == 1);
        CHECK(gate.recently_denied(key));
        // Another target of the same plugin is asked as usual.
        CHECK(gate.ask(PromptGate::key("Search", 6, {"api.bambulab.com"}), [&] { ++asked; return true; }));
        CHECK(asked == 2);

        gate.forget("Search");
        CHECK(gate.ask(key, [&] { ++asked; return true; }));
        CHECK(asked == 3);

        gate.set_deny_ttl_for_testing(std::chrono::milliseconds(1));
        CHECK_FALSE(gate.ask(key, [&] { ++asked; return false; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(gate.ask(key, [&] { ++asked; return true; }));
        CHECK(asked == 5);
    }

    SECTION("a posted question is posted once")
    {
        CHECK(gate.begin_posted(key));
        CHECK_FALSE(gate.begin_posted(key));
        gate.finish_posted(key, false);
        CHECK_FALSE(gate.begin_posted(key)); // just answered No
        gate.forget("Search");
        CHECK(gate.begin_posted(key));
        gate.finish_posted(key, true);
        CHECK(gate.begin_posted(key));
        gate.finish_posted(key, true);
    }
}

TEST_CASE("Network hosts: a helper starts with internet access but no LAN, and a grant leaves its spec alone",
          "[PluginNetHosts][PluginSandbox]")
{
    ScopedDataDir    data("plugin-nethosts-spec");
    PluginDescriptor descriptor;
    descriptor.plugin_key = "Net_Spec";
    descriptor.version    = "1.0";
    PluginPermissions none;
    const plugin_ipc::SandboxSpec before = plugin_ipc::make_sandbox_spec(descriptor, none, {});
    CHECK_FALSE(before.allow_lan);
    PluginPermissions granted;
    granted.network_socket = {"api.printables.com"};
    const plugin_ipc::SandboxSpec after = plugin_ipc::make_sandbox_spec(descriptor, granted, {});
    CHECK(after.allow_network);
    CHECK_FALSE(after.allow_lan);
#ifdef _WIN32
    // A running helper is not restarted (its window would close) when the user allows a site.
    CHECK(before.allow_network);
    CHECK(plugin_ipc::sandbox_network_capability_names(before) == std::vector<std::string>{"internetClient"});
    CHECK(plugin_ipc::sandbox_specs_equal(before, after));
#else
    CHECK_FALSE(before.allow_network);
#endif
}

TEST_CASE("Network hosts: an Allow given to a hosted plugin applies at once, per host", "[PluginNetHosts][Python]")
{
    ScopedDataDir data("plugin-nethosts-live");
    if (!PluginManager::instance().initialize())
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    struct Shutdown
    {
        ~Shutdown() { PluginManager::instance().shutdown(); }
    } shutdown;
    ScopedGate gate_guard;

    const std::string key  = "NetHosts_Live";
    const fs::path    root = data.plugins_dir() / key;
    fs::create_directories(root);
    std::ofstream((root / (key + ".py")).string(), std::ios::binary) << NET_PLUGIN_SOURCE;
    PluginInstallState state;
    state.installed_from    = "local";
    state.installed_version = "1.0";
    state.plugin_name       = key;
    REQUIRE(write_install_state(root, state));
    PluginManager::instance().discover_plugins(/*async=*/false, /*clear=*/true);

    std::vector<std::string>          asked;
    std::map<std::string, bool>       answer = {{"api.printables.com", true}, {"evil.example.com", false}, {"rebind.example.com", true}};
    PluginAuditManager::set_permission_prompt_for_testing([&](const std::string& event, const std::vector<std::string>& targets) {
        asked.push_back(event + ":" + (targets.empty() ? std::string() : targets.front()));
        return !targets.empty() && answer.count(targets.front()) && answer[targets.front()];
    });
    struct ResetPrompt
    {
        ~ResetPrompt() { PluginAuditManager::set_permission_prompt_for_testing(nullptr); }
    } reset_prompt;

    ScopedPluginAuditContext context(key);
    PluginAuditManager&      audit  = PluginAuditManager::instance();
    const int                socket = static_cast<int>(AuditEventCategory::Socket);

    // The lookup asks once, by name; the grant is live for the next lookup and the connect the
    // helper judges as that name (no restart, no second question).
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"api.printables.com"}, true).allowed);
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"api.printables.com"}, true).allowed);
    CHECK(audit.decide_hosted_event("socket.connect", socket, {"api.printables.com"}, true).allowed);
    CHECK(asked == std::vector<std::string>{"socket.getaddrinfo:api.printables.com"});
    PluginInstallState saved;
    REQUIRE(read_install_state(root, saved));
    CHECK(saved.permissions.network_socket == std::vector<std::string>{"api.printables.com"});

    // A No is asked once; the retries of the plugin's HTTP library get the same answer silently.
    asked.clear();
    CHECK_FALSE(audit.decide_hosted_event("socket.getaddrinfo", socket, {"evil.example.com"}, true).allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.getaddrinfo", socket, {"evil.example.com"}, true).allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"evil.example.com"}, true).allowed);
    CHECK(asked == std::vector<std::string>{"socket.getaddrinfo:evil.example.com"});

    // A granted name does not open the local network: a connect to a LAN or loopback address it
    // resolved to arrives as the address (connect_host_candidates) and is asked about as such.
    asked.clear();
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"rebind.example.com"}, true).allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('192.168.1.20', 80)"}, true).allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('127.0.0.1', 13640)"}, true).allowed);
    CHECK(asked == std::vector<std::string>{"socket.getaddrinfo:rebind.example.com", "socket.connect:('192.168.1.20', 80)",
                                            "socket.connect:('127.0.0.1', 13640)"});
}

TEST_CASE("Network hosts: public addresses for the all public HTTPS grant", "[PluginNetHosts][publichttps]")
{
    using plugin_net::is_public_address;
    // Public IPv4 and IPv6 (global unicast), IPv4-mapped judged as IPv4, scope id ignored.
    for (const char* address : {"8.8.8.8", "104.18.26.143", "203.0.113.10", "100.63.255.255", "100.128.0.1", "172.15.0.1",
                                "172.32.0.1", "169.253.1.1", "223.255.255.255", "2606:4700::6812:1a8f", "2001:db8::1",
                                "::ffff:8.8.8.8", "2a00:1450:4001::200e%3"})
        CHECK(is_public_address(address));
    // Loopback, RFC 1918, link-local, CGNAT, ULA, multicast, unspecified, reserved, broadcast.
    for (const char* address : {"127.0.0.1", "127.255.0.9", "10.0.0.1", "10.255.255.255", "172.16.0.1", "172.31.255.255",
                                "192.168.0.1", "192.168.255.254", "169.254.0.1", "169.254.255.255", "100.64.0.1", "100.127.255.255",
                                "0.0.0.0", "0.1.2.3", "224.0.0.251", "239.255.255.250", "240.0.0.1", "255.255.255.255", "::",
                                "::1", "fc00::1", "fd12:3456::1", "fe80::1", "fe80::1%12", "febf::1", "ff02::fb", "ff05::1:3",
                                "::ffff:192.168.1.5", "::ffff:127.0.0.1", "::ffff:100.64.0.1", "fec0::1", "100::1"})
        CHECK_FALSE(is_public_address(address));
    // Not an address at all: fail closed.
    for (const char* address : {"", "api.printables.com", "1.2.3", "1.2.3.4.5", "999.1.1.1", "localhost", "[2606:4700::1]"})
        CHECK_FALSE(is_public_address(address));

    using plugin_net::is_public_host;
    CHECK(is_public_host("8.8.8.8", {}));
    CHECK(is_public_host("[2606:4700::1]", {}));
    CHECK_FALSE(is_public_host("192.168.1.5", {}));
    CHECK_FALSE(is_public_host("[::1]", {}));
    CHECK(is_public_host("api.printables.com", {"104.18.26.143", "2606:4700::6812:1a8f"}));
    CHECK(is_public_host("Api.Printables.COM.", {"104.18.26.143"}));
    // A name is judged on what it resolved to: one private answer is enough to refuse it.
    CHECK_FALSE(is_public_host("rebind.example.com", {"104.18.26.143", "192.168.1.5"}));
    CHECK_FALSE(is_public_host("rebind.example.com", {"127.0.0.1"}));
    CHECK_FALSE(is_public_host("unresolved.example.com", {}));
    // Local-looking names never count, whatever they resolve to.
    for (const char* name : {"localhost", "printer.local", "octopi.lan", "nas.home", "router.home.arpa", "svc.internal", "octopi",
                             "box.localdomain", "app.localhost"})
        CHECK_FALSE(is_public_host(name, {"104.18.26.143"}));
}

TEST_CASE("Network hosts: the all public HTTPS grant judges scheme, port and resolved addresses", "[PluginNetHosts][publichttps]")
{
    FakeDns dns;
    dns.answers["api.printables.com"] = {"104.18.26.143"};
    dns.answers["rebind.example.com"] = {"192.168.1.20"};

    using plugin_net::HttpsDestination;
    using plugin_net::public_https_allows;
    CHECK(public_https_allows(HttpsDestination{"api.printables.com", 443, true}));
    CHECK(public_https_allows(HttpsDestination{"104.18.26.143", 443, true}));
    CHECK(public_https_allows(HttpsDestination{"2606:4700::6812:1a8f", 443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"api.printables.com", 443, false})); // not https
    CHECK_FALSE(public_https_allows(HttpsDestination{"api.printables.com", 8443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"api.printables.com", -1, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"rebind.example.com", 443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"nowhere.example.com", 443, true})); // no answer
    CHECK_FALSE(public_https_allows(HttpsDestination{"192.168.1.20", 443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"127.0.0.1", 443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"", 443, true}));
    // A local-looking name is refused before any lookup.
    const int lookups = dns.lookups;
    CHECK_FALSE(public_https_allows(HttpsDestination{"printer.local", 443, true}));
    CHECK_FALSE(public_https_allows(HttpsDestination{"octopi", 443, true}));
    CHECK(dns.lookups == lookups);
}

TEST_CASE("Network hosts: a hosted plugin's public HTTPS grant is applied by EdgeSlicer and can be revoked",
          "[PluginNetHosts][publichttps][Python]")
{
    ScopedDataDir data("plugin-nethosts-public-https");
    if (!PluginManager::instance().initialize())
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    struct Shutdown
    {
        ~Shutdown() { PluginManager::instance().shutdown(); }
    } shutdown;
    ScopedGate gate_guard;
    FakeDns    dns;
    dns.answers["api.printables.com"] = {"104.18.26.143"};
    dns.answers["files.printables.com"] = {"104.18.27.143"};
    dns.answers["rebind.example.com"]   = {"192.168.1.20"};

    const std::string key  = "NetHosts_PublicHttps";
    const fs::path    root = data.plugins_dir() / key;
    fs::create_directories(root);
    std::ofstream((root / (key + ".py")).string(), std::ios::binary) << NET_PLUGIN_SOURCE;
    PluginInstallState state;
    state.installed_from    = "local";
    state.installed_version = "1.0";
    state.plugin_name       = key;
    REQUIRE(write_install_state(root, state));
    PluginManager::instance().discover_plugins(/*async=*/false, /*clear=*/true);

    std::vector<std::string> asked;
    bool                     approve = false;
    PluginAuditManager::set_permission_prompt_for_testing([&](const std::string& event, const std::vector<std::string>& targets) {
        asked.push_back(event + ":" + (targets.empty() ? std::string() : targets.front()));
        return approve;
    });
    struct ResetPrompt
    {
        ~ResetPrompt()
        {
            PluginAuditManager::set_permission_prompt_for_testing(nullptr);
            PluginAuditManager::set_public_https_checkbox_for_testing(false);
        }
    } reset_prompt;

    ScopedPluginAuditContext context(key);
    PluginAuditManager&      audit  = PluginAuditManager::instance();
    const int                socket = static_cast<int>(AuditEventCategory::Socket);
    const int                http   = static_cast<int>(AuditEventCategory::Http);
    using plugin_net::HttpsDestination;

    // The helper's first question about a site: a Yes with the checkbox ticked grants the name and
    // saves the boolean.
    approve = true;
    PluginAuditManager::set_public_https_checkbox_for_testing(true);
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"api.printables.com"}, true,
                                    HttpsDestination{"api.printables.com", 443, true})
              .allowed);
    PluginAuditManager::set_public_https_checkbox_for_testing(false);
    CHECK(asked == std::vector<std::string>{"socket.getaddrinfo:api.printables.com"});
    PluginInstallState saved;
    REQUIRE(read_install_state(root, saved));
    CHECK(saved.permissions.network_public_https);
    CHECK(saved.permissions.network_socket == std::vector<std::string>{"api.printables.com"});

    // Other public https destinations are allowed without a question.
    approve = false;
    asked.clear();
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"files.printables.com"}, true,
                                    HttpsDestination{"files.printables.com", 443, true})
              .allowed);
    CHECK(audit.decide_hosted_event("socket.connect", socket, {"('104.18.27.143', 443)"}, true,
                                    HttpsDestination{"104.18.27.143", 443, true})
              .allowed);
    CHECK(audit.decide_hosted_event("urllib.Request", http, {"https://files.printables.com/a.stl"}, true,
                                    HttpsDestination{"files.printables.com", 443, true})
              .allowed);
    CHECK(asked.empty());

    // Plain http, another port, a private or loopback address, a name resolving privately, or an
    // event the helper sent no destination for: asked as before (and refused here).
    CHECK_FALSE(audit.decide_hosted_event("urllib.Request", http, {"http://files.printables.com/a.stl"}, true,
                                          HttpsDestination{"files.printables.com", 80, false})
                    .allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('104.18.27.143', 8443)"}, true,
                                          HttpsDestination{"104.18.27.143", 8443, false})
                    .allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('192.168.1.20', 443)"}, true,
                                          HttpsDestination{"192.168.1.20", 443, true})
                    .allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('127.0.0.1', 443)"}, true,
                                          HttpsDestination{"127.0.0.1", 443, true})
                    .allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.getaddrinfo", socket, {"rebind.example.com"}, true,
                                          HttpsDestination{"rebind.example.com", 443, true})
                    .allowed);
    CHECK_FALSE(audit.decide_hosted_event("socket.getaddrinfo", socket, {"files.printables.com:443"}, true).allowed);
    CHECK(asked.size() == 6);

    // Revoked in the plugin's permissions: the sidecar is re-read, so the next event is asked about.
    PluginPermissionMutation revoke;
    revoke.network_public_https = false;
    REQUIRE(PluginManager::instance().mutate_plugin_permissions(key, revoke));
    asked.clear();
    CHECK_FALSE(audit.decide_hosted_event("socket.connect", socket, {"('104.18.27.143', 443)"}, true,
                                          HttpsDestination{"104.18.27.143", 443, true})
                    .allowed);
    CHECK(asked == std::vector<std::string>{"socket.connect:('104.18.27.143', 443)"});
    // The host granted with the Yes stays granted.
    CHECK(audit.decide_hosted_event("socket.getaddrinfo", socket, {"api.printables.com"}, true).allowed);
    CHECK(asked.size() == 1);
}

TEST_CASE("Network hosts: registrable domain of a granted host", "[PluginNetHosts][csp]")
{
    CHECK(plugin_net::registrable_domain("api.printables.com") == "printables.com");
    CHECK(plugin_net::registrable_domain("Media.Printables.com.") == "printables.com");
    CHECK(plugin_net::registrable_domain("printables.com") == "printables.com");
    CHECK(plugin_net::registrable_domain("api.bambulab.com") == "bambulab.com");
    CHECK(plugin_net::registrable_domain("img.shop.example.co.uk") == "example.co.uk");
    CHECK(plugin_net::registrable_domain("example.co.uk") == "example.co.uk");
    CHECK(plugin_net::registrable_domain("cdn.example.com.au") == "example.com.au");
    CHECK(plugin_net::registrable_domain("alice.github.io") == "alice.github.io");
    CHECK(plugin_net::registrable_domain("bucket.s3.amazonaws.com") == "bucket.s3.amazonaws.com");
    // A public suffix alone, IPs, local and malformed names: nothing.
    CHECK(plugin_net::registrable_domain("co.uk").empty());
    CHECK(plugin_net::registrable_domain("github.io").empty());
    CHECK(plugin_net::registrable_domain("com").empty());
    CHECK(plugin_net::registrable_domain("104.18.26.143").empty());
    CHECK(plugin_net::registrable_domain("2606:4700::1").empty());
    CHECK(plugin_net::registrable_domain("localhost").empty());
    CHECK(plugin_net::registrable_domain("printer.local").empty());
    CHECK(plugin_net::registrable_domain("spoolman.lan").empty());
    CHECK(plugin_net::registrable_domain("nas").empty());
    CHECK(plugin_net::registrable_domain("bad host.com").empty());
    CHECK(plugin_net::registrable_domain("a..com").empty());
}

TEST_CASE("Network hosts: a hosted page's image sources come from the plugin's public grants only", "[PluginNetHosts][csp]")
{
    PluginPermissions permissions;
    permissions.network_socket = {"api.printables.com", "('104.18.26.143', 443)", "192.168.1.20", "spoolman.local",
                                  "('127.0.0.1', 8000)"};
    permissions.network_http   = {"https://api.bambulab.com", "http://www.makeronline.com", "http://127.0.0.1:7912",
                                  "https://cdn.example.co.uk/x?y=1"};
    const std::vector<std::string> sources = plugin_net::image_sources_for_grants(permissions);
    CHECK(sources == std::vector<std::string>{"https://*.bambulab.com", "https://*.example.co.uk", "https://*.makeronline.com",
                                              "https://*.printables.com", "https://bambulab.com", "https://example.co.uk",
                                              "https://makeronline.com", "https://printables.com"});
    for (const std::string& s : sources) {
        CHECK(s.rfind("https://", 0) == 0);
        CHECK(s.find("192.168") == std::string::npos);
        CHECK(s.find("127.0.0.1") == std::string::npos);
    }

    // This computer's own public address never becomes an image source.
    plugin_ipc::set_this_computer_addresses_for_testing(std::vector<std::string>{"203.0.113.77"});
    PluginPermissions own;
    own.network_http = {"https://203.0.113.77:8443"};
    CHECK(plugin_net::image_sources_for_grants(own).empty());
    plugin_ipc::set_this_computer_addresses_for_testing(std::nullopt);
    CHECK(plugin_net::image_sources_for_grants(PluginPermissions{}).empty());
}

TEST_CASE("Network hosts: the hosted page CSP string", "[PluginNetHosts][csp]")
{
    const std::string locked =
        "default-src 'none'; script-src 'unsafe-inline' 'unsafe-eval'; style-src 'unsafe-inline'; img-src data: blob:; "
        "font-src data:; media-src data: blob:; connect-src 'none'; frame-src 'none'; child-src 'none'; worker-src 'none'; "
        "form-action 'none'; base-uri 'none'";
    // No grants: the policy is exactly the earlier fixed one.
    CHECK(plugin_net::hosted_page_csp({}) == locked);

    const std::string with = plugin_net::hosted_page_csp({"https://*.printables.com", "https://printables.com"});
    CHECK(with.find("img-src data: blob: https://*.printables.com https://printables.com; ") != std::string::npos);
    CHECK(with.find("connect-src 'none'") != std::string::npos);
    CHECK(with.find("default-src 'none'") != std::string::npos);

    // Anything that is not a plain https source is dropped (no injection into the policy).
    const std::string odd = plugin_net::hosted_page_csp({"http://printables.com", "https://a.com; script-src *", "https:", "*"});
    CHECK(odd == locked);
}

TEST_CASE("Network hosts: an open page's image rule follows grants and revokes, not full access", "[PluginNetHosts][csp]")
{
    // Owner hand test 2026-12-02: the rule was built once at page load. The window now compares the
    // rule from the plugin's current grants with the one the page carries and reloads on a change.
    PluginPermissions p;
    const std::string none = plugin_net::hosted_page_csp_for_grants(p);
    CHECK(none == plugin_net::hosted_page_csp({}));

    // An Allow while the page is open: the rule gains the host.
    p.network_http = {"https://api.printables.com"};
    const std::string allowed = plugin_net::hosted_page_csp_for_grants(p);
    CHECK(allowed != none);
    CHECK(allowed.find("https://*.printables.com") != std::string::npos);

    // A second grant on the same registrable domain changes nothing: no reload.
    p.network_socket = {"media.printables.com"};
    CHECK(plugin_net::hosted_page_csp_for_grants(p) == allowed);

    // Full access, threading and file grants do not touch the image rule.
    p.full_access = true;
    p.threading   = true;
    p.fs_read     = {"C:/Temp/x"};
    CHECK(plugin_net::hosted_page_csp_for_grants(p) == allowed);

    // A revoke: the rule shrinks back to the earlier one.
    p.network_http.clear();
    p.network_socket.clear();
    CHECK(plugin_net::hosted_page_csp_for_grants(p) == none);
}
