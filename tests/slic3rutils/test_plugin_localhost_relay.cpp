// Localhost relay (owner decision 2026-12-01, option 2, feat/plugins-localhost-relay). Windows
// AppContainer blocks a sandboxed helper from reaching this computer, so EdgeSlicer performs HTTP
// requests to granted local services for the plugin. Covered here: the grant and target checks,
// refusals, header filtering, size caps and staging, rate limit, consent storage, the helper spec,
// and a [slow] round trip helper -> EdgeSlicer -> a test HTTP server on 127.0.0.1. Only fixture
// plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginLocalhostRelay.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/asio.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace fs    = boost::filesystem;
namespace asio  = boost::asio;
using json      = nlohmann::json;
using plugin_ipc::RelayLimits;
using plugin_ipc::RelayRequest;
using plugin_ipc::RelayTarget;
using plugin_trust::LanAccess;

namespace {

// A tiny HTTP/1.1 server on 127.0.0.1 (one request per connection, Connection: close).
//   /echo     200, the raw request (head and body) as the body
//   /big?n=N  200, N bytes of 'x'
//   /redirect 302 to /echo on the same server
//   /slow     waits 3 s, then 200 "late"
//   /latin    200 with a Latin-1 header value and a cookie
class TestHttpServer
{
public:
    TestHttpServer() : m_acceptor(m_io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0))
    {
        m_port   = m_acceptor.local_endpoint().port();
        m_thread = std::thread([this] { run(); });
    }
    ~TestHttpServer()
    {
        m_stop = true;
        asio::io_context          io;
        asio::ip::tcp::socket     wake(io);
        boost::system::error_code ec;
        wake.connect(asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), m_port), ec);
        m_thread.join();
    }
    int port() const { return m_port; }
    int requests() const { return m_requests.load(); }

private:
    void run()
    {
        while (!m_stop) {
            asio::ip::tcp::socket     sock(m_io);
            boost::system::error_code ec;
            m_acceptor.accept(sock, ec);
            if (ec || m_stop)
                continue;
            try {
                handle(sock);
            } catch (...) {}
        }
    }

    void handle(asio::ip::tcp::socket& sock)
    {
        asio::streambuf           buf;
        boost::system::error_code ec;
        const std::size_t         head_len = asio::read_until(sock, buf, "\r\n\r\n", ec);
        if (ec)
            return;
        std::string all(asio::buffers_begin(buf.data()), asio::buffers_end(buf.data()));
        const std::string head = all.substr(0, head_len);
        std::size_t       content_length = 0;
        {
            std::string lower = head;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
            const auto at = lower.find("\r\ncontent-length:");
            if (at != std::string::npos)
                content_length = std::stoul(lower.substr(at + 17));
        }
        while (all.size() < head_len + content_length) {
            char        chunk[65536];
            std::size_t n = sock.read_some(asio::buffer(chunk), ec);
            if (ec)
                break;
            all.append(chunk, n);
        }
        ++m_requests;
        const std::string target = head.substr(head.find(' ') + 1, head.find(' ', head.find(' ') + 1) - head.find(' ') - 1);
        std::string       status = "200 OK", extra, body;
        if (target.rfind("/echo", 0) == 0) {
            body = all;
        } else if (target.rfind("/big?n=", 0) == 0) {
            body.assign(std::stoul(target.substr(7)), 'x');
        } else if (target == "/redirect") {
            status = "302 Found";
            extra  = "Location: http://127.0.0.1:" + std::to_string(m_port) + "/echo\r\n";
            body   = "moved";
        } else if (target == "/slow") {
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
            body = "late";
        } else if (target == "/latin") {
            extra = std::string("X-Latin: caf\xE9\r\nSet-Cookie: session=abc; Path=/\r\n");
            body  = "ok";
        } else {
            status = "404 Not Found";
            body   = "none";
        }
        const std::string reply = "HTTP/1.1 " + status + "\r\nContent-Type: text/plain\r\n" + extra +
                                  "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        asio::write(sock, asio::buffer(reply), ec);
        sock.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
    }

    asio::io_context        m_io;
    asio::ip::tcp::acceptor m_acceptor;
    int                     m_port = 0;
    std::atomic<bool>       m_stop{false};
    std::atomic<int>        m_requests{0};
    std::thread             m_thread;
};

// The test server lives in this process, which the real probe would (rightly) count as EdgeSlicer.
struct NoOwnPorts
{
    NoOwnPorts() { plugin_ipc::set_own_port_probe_for_testing([](int) { return false; }); }
    ~NoOwnPorts() { plugin_ipc::set_own_port_probe_for_testing({}); }
};

struct FakeAddresses
{
    explicit FakeAddresses(std::vector<std::string> a) { plugin_ipc::set_this_computer_addresses_for_testing(std::move(a)); }
    ~FakeAddresses() { plugin_ipc::set_this_computer_addresses_for_testing(std::nullopt); }
};

struct ScopedLimits
{
    explicit ScopedLimits(RelayLimits l) { plugin_ipc::set_relay_limits_for_testing(l); }
    ~ScopedLimits() { plugin_ipc::set_relay_limits_for_testing(std::nullopt); }
};

struct ScopedLocalhostPrompt
{
    explicit ScopedLocalhostPrompt(plugin_ipc::LanConsentPrompt p) { plugin_ipc::set_localhost_consent_prompt_for_testing(std::move(p)); }
    ~ScopedLocalhostPrompt() { plugin_ipc::set_localhost_consent_prompt_for_testing({}); }
};

PluginPermissions grants(std::vector<std::string> http, std::vector<std::string> socket = {})
{
    PluginPermissions p;
    p.network_http   = std::move(http);
    p.network_socket = std::move(socket);
    return p;
}

std::string b64(const std::string& bytes)
{
    namespace b = boost::beast::detail::base64;
    std::string out(b::encoded_size(bytes.size()), '\0');
    out.resize(b::encode(out.data(), bytes.data(), bytes.size()));
    return out;
}

std::string unb64(const std::string& text)
{
    namespace b = boost::beast::detail::base64;
    std::string out(b::decoded_size(text.size()), '\0');
    out.resize(b::decode(out.data(), text.data(), text.size()).first);
    return out;
}

// prepare + perform as handle_localhost_relay does after the consent check.
bool relay(const PluginPermissions& perms, const json& args, const std::string& storage, json& reply, std::string& error,
           std::function<bool()> cancelled = {})
{
    RelayRequest request;
    if (!plugin_ipc::relay_prepare("Relay_Test", perms, args, storage, request, error))
        return false;
    return plugin_ipc::relay_perform(request, storage, cancelled, reply, error);
}

std::string body_of(const json& reply)
{
    if (reply.contains("body_file")) {
        std::ifstream in(reply["body_file"].get<std::string>(), std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    return unb64(reply.value("body_b64", std::string()));
}

std::string header_of(const json& reply, const std::string& name)
{
    for (const auto& h : reply["headers"])
        if (h[0].get<std::string>() == name)
            return h[1].get<std::string>();
    return "<missing>";
}

} // namespace

TEST_CASE("Localhost relay: this computer is loopback names, loopback literals and the PC's own addresses", "[PluginLocalhost]")
{
    FakeAddresses own({"192.168.7.20", "fe80::1234"});
    for (const char* t : {"localhost", "LOCALHOST", "api.localhost", "127.0.0.1", "127.8.9.10", "::1"})
        CHECK(plugin_ipc::relay_is_loopback_host(t));
    for (const char* t : {"localhost.example.com", "192.168.7.20", "10.0.0.1", "example.com", "127.1", "::ffff:127.0.0.1", ""})
        CHECK_FALSE(plugin_ipc::relay_is_loopback_host(t));

    for (const char* t : {"http://localhost:5000", "127.0.0.1:7125", "[::1]:8080", "http://192.168.7.20", "('127.0.0.1', 7125)",
                          "https://[fe80::1234]:443/x"})
        CHECK(plugin_ipc::relay_is_this_computer(t));
    for (const char* t : {"http://192.168.7.21", "http://printer.local", "https://example.com", "http://user@localhost"})
        CHECK_FALSE(plugin_ipc::relay_is_this_computer(t));

    // The PC's own LAN address is a localhost question, not a LAN one (Windows blocks it either way).
    CHECK(plugin_ipc::permissions_want_localhost(grants({"http://127.0.0.1:8000"})));
    CHECK_FALSE(plugin_ipc::permissions_want_localhost(grants({"http://127.0.0.1"}))); // no port: nothing to relay
    CHECK(plugin_ipc::permissions_want_localhost(grants({}, {"192.168.7.20:7125"})));
    CHECK_FALSE(plugin_ipc::permissions_want_lan(grants({"http://192.168.7.20"})));
    CHECK(plugin_ipc::permissions_want_lan(grants({"http://192.168.7.21"})));
    CHECK_FALSE(plugin_ipc::permissions_want_localhost(grants({"http://192.168.7.21", "https://example.com"})));
}

TEST_CASE("Localhost relay: target URLs are parsed once and pinned to a literal address", "[PluginLocalhost]")
{
    FakeAddresses own({"192.168.7.20"});
    RelayTarget   t;
    std::string   error;
    REQUIRE(plugin_ipc::relay_parse_target("http://LocalHost:5000/api/spool?x=1#frag", t, error));
    CHECK(t.scheme == "http");
    CHECK(t.host == "localhost");
    CHECK(t.port == 5000);
    CHECK(t.path == "/api/spool?x=1");
    CHECK(t.connect_ip == "127.0.0.1"); // never a name lookup
    CHECK(t.loopback);

    REQUIRE(plugin_ipc::relay_parse_target("https://[::1]", t, error));
    CHECK(t.port == 443);
    CHECK(t.path == "/");
    CHECK(t.url() == "https://[::1]:443/");

    REQUIRE(plugin_ipc::relay_parse_target("http://192.168.7.20:7125/printer/info", t, error));
    CHECK_FALSE(t.loopback);

    struct Bad
    {
        const char* url;
        const char* why;
    };
    for (const Bad& bad : {Bad{"ftp://127.0.0.1/", "only http"}, Bad{"http://user:pw@127.0.0.1/", "user names"},
                           Bad{"http://example.com/", "no name lookups"}, Bad{"http://192.168.7.21/", "only reaches services"},
                           Bad{"http://127.1/", "no name lookups"}, Bad{"http://[::ffff:127.0.0.1]/", "no name lookups"},
                           Bad{"http://127.0.0.1:99999/", "bad host or port"}, Bad{"http://127.0.0.1/a b", "control characters"},
                           Bad{"/relative", "not absolute"}}) {
        INFO(bad.url);
        error.clear();
        CHECK_FALSE(plugin_ipc::relay_parse_target(bad.url, t, error));
        CHECK(error.find(bad.why) != std::string::npos);
    }
}

TEST_CASE("Localhost relay: only hosts and ports named by the plugin's grants", "[PluginLocalhost]")
{
    FakeAddresses own({"192.168.7.20"});
    RelayTarget   t;
    std::string   error;
    const auto    allows = [&](const PluginPermissions& p, const std::string& url) {
        REQUIRE(plugin_ipc::relay_parse_target(url, t, error));
        return plugin_ipc::relay_grant_allows(p, t, error);
    };
    // A grant for this computer without a port allows nothing (owner 2026-12-01), and says why.
    const PluginPermissions portless = grants({"http://127.0.0.1"});
    CHECK_FALSE(allows(portless, "http://127.0.0.1:5000/"));
    CHECK(error.find("must name a port") != std::string::npos);
    CHECK_FALSE(allows(grants({}, {"localhost"}), "http://localhost:80/"));
    CHECK(error.find("must name a port") != std::string::npos);

    // The stored form of orca.request_permissions(network=["http://127.0.0.1:5000"]).
    const PluginPermissions loop = grants({"http://127.0.0.1:5000"});
    CHECK(allows(loop, "http://127.0.0.1:5000/"));
    CHECK(allows(loop, "http://localhost:5000/")); // every loopback spelling is one host
    CHECK(allows(loop, "http://[::1]:5000/"));
    CHECK_FALSE(allows(loop, "http://127.0.0.1:5001/"));
    CHECK(error.find("no network grant") != std::string::npos);
    CHECK_FALSE(allows(loop, "https://127.0.0.1:5000/")); // scheme is part of an http grant
    CHECK_FALSE(allows(loop, "http://192.168.7.20:5000/")); // the PC's LAN address must be named
    CHECK(allows(grants({"http://localhost:80"}), "http://127.0.0.1/"));

    // A grant with a port allows that port only.
    const PluginPermissions port = grants({}, {"127.0.0.1:7125"});
    CHECK(allows(port, "http://127.0.0.1:7125/printer/info"));
    CHECK(allows(port, "https://localhost:7125/"));
    CHECK_FALSE(allows(port, "http://127.0.0.1:7126/"));
    CHECK(allows(grants({"('localhost', 5000)"}), "http://127.0.0.1:5000/"));
    CHECK_FALSE(allows(grants({"('localhost', 5000)"}), "http://127.0.0.1:5001/"));

    const PluginPermissions own_lan = grants({"http://192.168.7.20:7125"});
    CHECK(allows(own_lan, "http://192.168.7.20:7125/"));
    CHECK_FALSE(allows(own_lan, "http://127.0.0.1:7125/"));
    CHECK_FALSE(allows(grants({"http://192.168.7.20"}), "http://192.168.7.20:7125/"));

    // The consent question lists exactly the grants the relay can use.
    CHECK(plugin_ipc::relay_localhost_grant_targets(grants({"http://127.0.0.1:8000", "http://localhost", "https://example.com:443"},
                                                           {"localhost:7912", "[::1]:9000", "127.0.0.1:8000"})) ==
          std::vector<std::string>{"127.0.0.1:8000", "localhost:7912", "[::1]:9000"});

    CHECK_FALSE(allows(grants({"https://example.com", "http://192.168.7.21"}), "http://127.0.0.1/"));
    CHECK_FALSE(allows(grants({}), "http://127.0.0.1/"));
}

TEST_CASE("Localhost relay: request headers pass an allow-list and keep only what the plugin set", "[PluginLocalhost]")
{
    std::vector<std::string> out;
    std::string              error;
    const json               in = json::array({json::array({"X-Api-Key", "k1"}),
                                               json::array({"Authorization", "Bearer t"}),
                                               json::array({"Cookie", "a=b"}),
                                               json::array({"Host", "evil.example"}),
                                               json::array({"Content-Length", "99"}),
                                               json::array({"Transfer-Encoding", "chunked"}),
                                               json::array({"Connection", "upgrade"}),
                                               json::array({"Upgrade", "websocket"}),
                                               json::array({"Proxy-Authorization", "Basic x"}),
                                               json::array({"Expect", "100-continue"}),
                                               json::array({"X-Empty", ""}),
                                               json::array({"X-Latin", "caf\xC3\xA9"})});
    REQUIRE(plugin_ipc::relay_filter_request_headers(in, out, error));
    CHECK(out == std::vector<std::string>{"X-Api-Key: k1", "Authorization: Bearer t", "Cookie: a=b", "X-Empty;", std::string("X-Latin: caf\xE9")});

    for (const json& bad : {json::array({json::array({"X-Bad", "a\r\nInjected: 1"})}), json::array({json::array({"Bad Name", "v"})}),
                            json::array({json::array({"X-Wide", "\xE2\x82\xAC"})}), json::array({json::array({"X-Only"})}),
                            json(json::object())}) {
        INFO(bad.dump());
        error.clear();
        CHECK_FALSE(plugin_ipc::relay_filter_request_headers(bad, out, error));
        CHECK_FALSE(error.empty());
    }
    json many = json::array();
    for (int i = 0; i < 101; ++i)
        many.push_back(json::array({"X-" + std::to_string(i), "v"}));
    CHECK_FALSE(plugin_ipc::relay_filter_request_headers(many, out, error));

    for (const char* m : {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"})
        CHECK(plugin_ipc::relay_method_allowed(m));
    for (const char* m : {"CONNECT", "TRACE", "get", "PROPFIND", ""})
        CHECK_FALSE(plugin_ipc::relay_method_allowed(m));
}

TEST_CASE("Localhost relay: a per-plugin rate limit", "[PluginLocalhost]")
{
    plugin_ipc::set_relay_rate_for_testing(3., 0.);
    CHECK(plugin_ipc::relay_rate_allows("A"));
    CHECK(plugin_ipc::relay_rate_allows("A"));
    CHECK(plugin_ipc::relay_rate_allows("A"));
    CHECK_FALSE(plugin_ipc::relay_rate_allows("A"));
    CHECK(plugin_ipc::relay_rate_allows("B")); // another plugin has its own bucket
    plugin_ipc::reset_relay_rate_for_testing();
    CHECK(plugin_ipc::relay_rate_allows("A"));
}

TEST_CASE("Localhost relay: decisions persist per plugin and version, next to the LAN answer", "[PluginLocalhost][PluginTrust]")
{
    ScopedDataDir data("plugin-localhost-trust");
    std::string   error;
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Unknown);
    REQUIRE(plugin_trust::set_lan_access("Spool", "1.0", false, error));
    REQUIRE(plugin_trust::set_localhost_access("Spool", "1.0", true, error));
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Allowed);
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Denied); // separate answers
    CHECK(plugin_trust::localhost_access("Spool", "1.1") == LanAccess::Unknown); // update: ask again
    CHECK(plugin_trust::localhost_access("Other", "1.0") == LanAccess::Unknown);

    CHECK(plugin_trust::load_trust_store().localhost.size() == 1);
    CHECK(plugin_trust::load_trust_store().lan.size() == 1);
    {
        std::ifstream in(plugin_trust::trust_sidecar_path().string());
        const json    root = json::parse(in);
        REQUIRE(root.contains("localhost"));
        CHECK(root["localhost"].size() == 1);
    }
    REQUIRE(plugin_trust::set_localhost_access("Spool", "1.0", false, error)); // revoke stores Denied
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Denied);
    REQUIRE(plugin_trust::clear_localhost_access("Spool", error));
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Unknown);
    CHECK(plugin_trust::lan_access("Spool", "1.0") == LanAccess::Denied);

    // A malformed entry never allows.
    std::ofstream(plugin_trust::trust_sidecar_path().string(), std::ios::trunc)
        << R"({"version":1,"localhost":[{"plugin_key":"Spool","version":"1.0","allowed":"yes"},{"plugin_key":"X","allowed":true}]})" << "\n";
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Unknown);
    CHECK(plugin_trust::localhost_access("X", "") == LanAccess::Unknown);
    std::ofstream(plugin_trust::trust_sidecar_path().string(), std::ios::trunc) << "{not json\n";
    CHECK(plugin_trust::localhost_access("Spool", "1.0") == LanAccess::Unknown);
    CHECK_FALSE(plugin_trust::set_localhost_access("Spool", "1.0", true, error));
}

TEST_CASE("Localhost relay: first use asks once, default deny, a dialog that cannot show stores nothing", "[PluginLocalhost]")
{
    ScopedDataDir data("plugin-localhost-prompt");
    int           asked = 0;
    std::string   error;
    {
        ScopedLocalhostPrompt prompt([&](const std::string&, const std::string&) {
            ++asked;
            return plugin_ipc::LanConsentChoice::Allow;
        });
        CHECK(plugin_ipc::request_localhost_access("Moon", "1", error));
        CHECK(plugin_ipc::request_localhost_access("Moon", "1", error));
        CHECK(asked == 1);
        // The LAN question is a different one.
        CHECK_FALSE(plugin_ipc::request_lan_access("Moon", "1", error));
        CHECK(plugin_trust::lan_access("Moon", "1") == LanAccess::Unknown);
    }
    CHECK_FALSE(plugin_ipc::request_localhost_access("Fresh", "1", error));
    CHECK_FALSE(error.empty());
    CHECK(plugin_trust::localhost_access("Fresh", "1") == LanAccess::Unknown);
    const std::string text = plugin_ipc::localhost_consent_message("Spoolman Sync", {"127.0.0.1:8000", "localhost:7912"});
    CHECK(text.find("\"Spoolman Sync\" wants to talk to services on this computer: 127.0.0.1:8000, localhost:7912") == 0);
}

TEST_CASE("Localhost relay: the helper spec carries the stored decision and restarts on change", "[PluginLocalhost][PluginSandbox]")
{
    ScopedDataDir    data("plugin-localhost-spec");
    FakeAddresses    own({"192.168.7.20"});
    PluginDescriptor descriptor;
    descriptor.plugin_key = "Local_Spec";
    descriptor.version    = "2.0";
    const PluginPermissions perms = grants({"http://127.0.0.1:8080"});

    auto spec = plugin_ipc::make_sandbox_spec(descriptor, perms, {});
    CHECK(spec.localhost_wanted);
    CHECK_FALSE(spec.allow_localhost);
    CHECK(spec.relay_hosts.empty());
    CHECK_FALSE(spec.lan_wanted);

    std::string error;
    REQUIRE(plugin_trust::set_localhost_access("Local_Spec", "2.0", true, error));
    auto allowed = plugin_ipc::make_sandbox_spec(descriptor, perms, {});
    CHECK(allowed.allow_localhost);
    CHECK(allowed.relay_hosts == std::vector<std::string>{"192.168.7.20"});
    CHECK_FALSE(plugin_ipc::sandbox_specs_equal(spec, allowed));

    plugin_ipc::SandboxSpec back;
    REQUIRE(plugin_ipc::sandbox_spec_from_json(plugin_ipc::sandbox_spec_to_json(allowed), back, error));
    CHECK(back.allow_localhost);
    CHECK(back.relay_hosts == allowed.relay_hosts);
    CHECK_FALSE(back.localhost_wanted); // parent-only

    descriptor.version = "2.1";
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(descriptor, perms, {}).allow_localhost);
}

TEST_CASE("Localhost relay: requests reach a local server with exactly the plugin's headers", "[PluginLocalhost][relay]")
{
    NoOwnPorts       no_own;
    ScopedDataDir    data("plugin-localhost-perform");
    TestHttpServer   server;
    const fs::path   storage = data.dir / "storage";
    fs::create_directories(storage);
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    const auto       perms = grants({base});
    json             reply;
    std::string      error;

    SECTION("GET with headers")
    {
        const json args = {{"method", "get"},
                           {"url", base + "/echo?q=1"},
                           {"headers", json::array({json::array({"X-Api-Key", "k1"}), json::array({"Proxy-Authorization", "Basic x"}),
                                                    json::array({"Host", "evil.example"})})}};
        REQUIRE(relay(perms, args, storage.string(), reply, error));
        CHECK(reply["status"] == 200);
        CHECK(reply["reason"] == "OK");
        const std::string echoed = body_of(reply);
        CHECK(echoed.rfind("GET /echo?q=1 HTTP/1.1\r\n", 0) == 0);
        CHECK(echoed.find("X-Api-Key: k1\r\n") != std::string::npos);
        CHECK(echoed.find("Host: 127.0.0.1:" + std::to_string(server.port()) + "\r\n") != std::string::npos);
        CHECK(echoed.find("evil.example") == std::string::npos);
        CHECK(echoed.find("Proxy-Authorization") == std::string::npos);
        // The relay adds nothing of its own: no cookie, auth, user agent or Accept.
        CHECK(echoed.find("Cookie") == std::string::npos);
        CHECK(echoed.find("Authorization") == std::string::npos);
        CHECK(echoed.find("User-Agent") == std::string::npos);
        CHECK(echoed.find("Accept") == std::string::npos);
        CHECK(header_of(reply, "Content-Type") == "text/plain");
        CHECK(header_of(reply, "Connection") == "<missing>"); // framing headers are the relay's
        CHECK(header_of(reply, "Content-Length") == "<missing>");
    }
    SECTION("POST inline body")
    {
        const json args = {{"method", "POST"}, {"url", base + "/echo"}, {"body_b64", b64("name=PLA&weight=1000")}};
        REQUIRE(relay(perms, args, storage.string(), reply, error));
        const std::string echoed = body_of(reply);
        CHECK(echoed.find("Content-Length: 20\r\n") != std::string::npos);
        CHECK(echoed.find("Content-Type") == std::string::npos); // curl's form default is not added
        CHECK(echoed.substr(echoed.size() - 20) == "name=PLA&weight=1000");
    }
    SECTION("redirects are handed back, never followed")
    {
        REQUIRE(relay(perms, {{"method", "GET"}, {"url", base + "/redirect"}}, storage.string(), reply, error));
        CHECK(reply["status"] == 302);
        CHECK(header_of(reply, "Location") == base + "/echo");
        CHECK(body_of(reply) == "moved");
        CHECK(server.requests() == 1);
    }
    SECTION("Latin-1 header values and cookies cross intact")
    {
        REQUIRE(relay(perms, {{"method", "GET"}, {"url", base + "/latin"}}, storage.string(), reply, error));
        CHECK(header_of(reply, "X-Latin") == "caf\xC3\xA9"); // U+00E9 in the JSON string
        CHECK(header_of(reply, "Set-Cookie") == "session=abc; Path=/");
    }
    SECTION("HEAD")
    {
        REQUIRE(relay(perms, {{"method", "HEAD"}, {"url", base + "/big?n=10"}}, storage.string(), reply, error));
        CHECK(reply["status"] == 200);
        CHECK(body_of(reply).empty());
    }
}

TEST_CASE("Localhost relay: refusals", "[PluginLocalhost][relay]")
{
    ScopedDataDir     data("plugin-localhost-refuse");
    TestHttpServer    server;
    const std::string storage = (data.dir / "storage").string();
    fs::create_directories(storage);
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    const auto        granted = grants({base});
    json              reply;
    std::string       error;

    SECTION("a port of EdgeSlicer itself (here: this test process) is refused")
    {
#ifdef _WIN32
        std::string owner;
        CHECK(plugin_ipc::relay_port_owned_by_edgeslicer(server.port(), owner));
        CHECK_FALSE(relay(granted, {{"method", "GET"}, {"url", base + "/echo"}}, storage, reply, error));
        CHECK(error.find("belongs to EdgeSlicer") != std::string::npos);
#endif
        NoOwnPorts no_own;
        CHECK(relay(granted, {{"method", "GET"}, {"url", base + "/echo"}}, storage, reply, error));
    }
    NoOwnPorts no_own;
    SECTION("no grant, wrong port, wrong method")
    {
        CHECK_FALSE(relay(grants({"https://example.com"}), {{"method", "GET"}, {"url", base + "/echo"}}, storage, reply, error));
        CHECK(error.find("no network grant") != std::string::npos);
        CHECK_FALSE(relay(grants({}, {"127.0.0.1:1"}), {{"method", "GET"}, {"url", base + "/echo"}}, storage, reply, error));
        CHECK_FALSE(relay(granted, {{"method", "TRACE"}, {"url", base + "/echo"}}, storage, reply, error));
        CHECK(error.find("not relayed") != std::string::npos);
        CHECK_FALSE(relay(granted, {{"url", base + "/echo"}}, storage, reply, error));
        CHECK(server.requests() == 0);
    }
    SECTION("nothing listening")
    {
        asio::io_context        io;
        asio::ip::tcp::acceptor probe(io, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0));
        const int               closed = probe.local_endpoint().port();
        probe.close();
        CHECK_FALSE(relay(grants({"http://127.0.0.1:" + std::to_string(closed)}),
                          {{"method", "GET"}, {"url", "http://127.0.0.1:" + std::to_string(closed) + "/"}}, storage, reply, error));
        CHECK(error == "connection refused");
    }
    SECTION("timeout and cancel")
    {
        CHECK_FALSE(relay(granted, {{"method", "GET"}, {"url", base + "/slow"}, {"timeout_ms", 300}}, storage, reply,
                          error));
        CHECK(error == "timed out");
        const auto started = std::chrono::steady_clock::now();
        CHECK_FALSE(relay(granted, {{"method", "GET"}, {"url", base + "/slow"}}, storage, reply, error,
                          [] { return true; }));
        CHECK(error == "cancelled");
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2500));
    }
}

TEST_CASE("Localhost relay: EdgeSlicer's own services are refused even when granted", "[PluginLocalhost][relay]")
{
    NoOwnPorts     no_own; // the process probe is checked separately below
    ScopedDataDir  data("plugin-localhost-reserved");
    TestHttpServer server;
    std::string    what, error;
    // Default hub and WebRTC ranges.
    for (int port : {13640, 13659, 8555, 8574})
        CHECK(plugin_ipc::relay_port_reserved_for_edgeslicer(port, what));
    for (int port : {13639, 13660, 8554, 8575, 8000, 7912})
        CHECK_FALSE(plugin_ipc::relay_port_reserved_for_edgeslicer(port, what));
    json reply;
    CHECK_FALSE(relay(grants({"http://127.0.0.1:13640"}), {{"method", "GET"}, {"url", "http://127.0.0.1:13640/api/info"}},
                      data.dir.string(), reply, error));
    CHECK(error.find("phone hub") != std::string::npos);

    // The ports this data folder's hub wrote to hub.json (here: the test server's), and a slicer
    // window's instance file.
    const std::string base = "http://127.0.0.1:" + std::to_string(server.port());
    CHECK(relay(grants({base}), {{"method", "GET"}, {"url", base + "/echo"}}, data.dir.string(), reply, error));
    fs::create_directories(data.dir / "hub" / "instances");
    std::ofstream((data.dir / "hub" / "hub.json").string()) << R"({"port":13640,"admin_port":45001,"go2rtc_port":)"
                                                           << server.port() << R"(,"token":"x"})";
    std::ofstream((data.dir / "hub" / "instances" / "1234.json").string()) << R"({"pid":1234,"port":45777})";
    CHECK(plugin_ipc::relay_port_reserved_for_edgeslicer(45001, what));
    CHECK(plugin_ipc::relay_port_reserved_for_edgeslicer(45777, what));
    CHECK(what.find("1234.json") != std::string::npos);
    CHECK_FALSE(relay(grants({base}), {{"method", "GET"}, {"url", base + "/echo"}}, data.dir.string(), reply, error));
    CHECK(error.find("belongs to EdgeSlicer") != std::string::npos);
    CHECK(server.requests() == 1); // only the request before hub.json named its port

    // Any EdgeSlicer process (another install's hub, its go2rtc), not only this one.
    using Chain = std::vector<std::pair<unsigned long, std::string>>;
    CHECK(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{500, "go2rtc.exe"}, {400, "EdgeSlicer.exe"}, {4, "explorer.exe"}}, 99));
    CHECK(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{400, "EDGESLICER.EXE"}}, 99));
    CHECK(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{700, "edge-plugin-host.exe"}}, 99));
    CHECK(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{500, "python.exe"}, {99, "slic3rutils_tests.exe"}}, 99));
    CHECK_FALSE(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{500, "python.exe"}, {400, "cmd.exe"}, {4, "explorer.exe"}}, 99));
    CHECK_FALSE(plugin_ipc::relay_owner_chain_is_edgeslicer(Chain{{500, "EdgeSlicerHelper.exe"}}, 99));
}

TEST_CASE("Localhost relay: grants for this computer are stored and checked with their port", "[PluginLocalhost][Audit]")
{
    FakeAddresses own({"192.168.7.20"});
    using Slic3r::PluginAuditManager;
    CHECK(PluginAuditManager::normalize_network_url("http://127.0.0.1:8000/api?x=1") == "http://127.0.0.1:8000");
    CHECK(PluginAuditManager::normalize_network_url("http://LOCALHOST/") == "http://localhost:80");
    CHECK(PluginAuditManager::normalize_network_url("https://[::1]/") == "https://[::1]:443");
    CHECK(PluginAuditManager::normalize_network_url("http://192.168.7.20:7125") == "http://192.168.7.20:7125");
    CHECK(PluginAuditManager::normalize_network_url("https://api.example.com:8443/v1") == "https://api.example.com"); // unchanged
    const std::vector<std::string> grant{"http://127.0.0.1:8000"};
    CHECK(PluginAuditManager::network_permission_matches(grant, "http://127.0.0.1:8000/a"));
    CHECK(PluginAuditManager::network_permission_matches(grant, "http://localhost:8000/b")); // same local service
    CHECK_FALSE(PluginAuditManager::network_permission_matches(grant, "http://127.0.0.1:8001/a"));
    CHECK_FALSE(PluginAuditManager::network_permission_matches(grant, "https://127.0.0.1:8000/a"));
    CHECK(PluginAuditManager::network_permission_matches(grant, "127.0.0.1")); // bare host events compare the host
    CHECK_FALSE(PluginAuditManager::network_permission_matches({"http://127.0.0.1"}, "http://127.0.0.1:8000/a"));
}

TEST_CASE("Localhost relay: size caps and staged bodies", "[PluginLocalhost][relay]")
{
    NoOwnPorts        no_own;
    ScopedDataDir     data("plugin-localhost-sizes");
    TestHttpServer    server;
    const fs::path    storage = data.dir / "storage";
    fs::create_directories(storage);
    const std::string base  = "http://127.0.0.1:" + std::to_string(server.port());
    const auto        perms = grants({base});
    RelayLimits       limits;
    limits.inline_body_bytes  = 1024;
    limits.max_request_bytes  = 8000;
    limits.max_response_bytes = 6000;
    ScopedLimits scoped(limits);
    json         reply;
    std::string  error;

    SECTION("a large response comes back as a staged file in the plugin's storage folder")
    {
        REQUIRE(relay(perms, {{"method", "GET"}, {"url", base + "/big?n=5000"}}, storage.string(), reply, error));
        REQUIRE(reply.contains("body_file"));
        const fs::path staged = reply["body_file"].get<std::string>();
        CHECK(staged.parent_path() == storage / plugin_ipc::k_relay_stage_dir);
        CHECK(reply["body_size"] == 5000);
        CHECK(body_of(reply) == std::string(5000, 'x'));
        // Small ones stay inline.
        REQUIRE(relay(perms, {{"method", "GET"}, {"url", base + "/big?n=1000"}}, storage.string(), reply, error));
        CHECK_FALSE(reply.contains("body_file"));
        CHECK(body_of(reply).size() == 1000);
    }
    SECTION("over the response cap")
    {
        CHECK_FALSE(relay(perms, {{"method", "GET"}, {"url", base + "/big?n=7000"}}, storage.string(), reply, error));
        CHECK(error.find("response larger than") != std::string::npos);
        // The partial staged file is gone.
        boost::system::error_code ec;
        for (fs::directory_iterator it(storage / plugin_ipc::k_relay_stage_dir, ec), end; !ec && it != end; it.increment(ec))
            CHECK(it->path().filename().string().rfind("resp-", 0) != 0);
    }
    SECTION("a large request body goes through a file EdgeSlicer created, once")
    {
        json staged;
        REQUIRE(plugin_ipc::relay_stage_request_file("Relay_Test", storage.string(), staged, error));
        const std::string name = staged["name"].get<std::string>();
        CHECK(fs::path(staged["path"].get<std::string>()).parent_path() == storage / plugin_ipc::k_relay_stage_dir);
        {
            std::ofstream out(staged["path"].get<std::string>(), std::ios::binary | std::ios::trunc);
            out << std::string(3000, 'b');
        }
        const json args = {{"method", "PUT"}, {"url", base + "/echo"}, {"body_file", name}};
        REQUIRE(relay(perms, args, storage.string(), reply, error));
        const std::string echoed = body_of(reply);
        CHECK(echoed.find("Content-Length: 3000\r\n") != std::string::npos);
        CHECK_FALSE(fs::exists(staged["path"].get<std::string>())); // read and removed
        // A name is accepted once, and only names EdgeSlicer handed out.
        CHECK_FALSE(relay(perms, args, storage.string(), reply, error));
        CHECK(error.find("unknown staged") != std::string::npos);
        CHECK_FALSE(relay(perms, {{"method", "PUT"}, {"url", base + "/echo"}, {"body_file", "../../trust.json"}}, storage.string(), reply,
                          error));
        CHECK_FALSE(relay(perms, {{"method", "PUT"}, {"url", base + "/echo"}, {"body_file", "req-0123456789abcdef0123456789abcdef.bin"}},
                          storage.string(), reply, error));
    }
    SECTION("over the request cap, inline or staged")
    {
        CHECK_FALSE(relay(perms, {{"method", "POST"}, {"url", base + "/echo"}, {"body_b64", b64(std::string(2000, 'a'))}}, storage.string(),
                          reply, error));
        json staged;
        REQUIRE(plugin_ipc::relay_stage_request_file("Relay_Test", storage.string(), staged, error));
        {
            std::ofstream out(staged["path"].get<std::string>(), std::ios::binary | std::ios::trunc);
            out << std::string(9000, 'b');
        }
        CHECK_FALSE(relay(perms, {{"method", "POST"}, {"url", base + "/echo"}, {"body_file", staged["name"]}}, storage.string(), reply,
                          error));
        CHECK(error.find("larger than") != std::string::npos);
        CHECK(server.requests() == 0);
    }
}

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-localhost-python"};
    bool          initialized = false;
    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

std::string relay_plugin_source(int port)
{
    return R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Localhost Relay Probe"
# type = "script"
# ///
import orca, socket, threading, urllib.request, http.client

BASE = "http://127.0.0.1:)PY" + std::to_string(port) + R"PY("

def attempt(fn):
    try:
        return "ok:" + str(fn())
    except Exception as e:
        return type(e).__name__ + ":" + str(e)

def direct():
    s = socket.create_connection(("127.0.0.1", )PY" + std::to_string(port) + R"PY(), timeout=3)
    s.close()
    return "connected"

def via_urllib():
    with urllib.request.urlopen(BASE + "/echo?from=urllib", timeout=10) as r:
        body = r.read().decode("latin-1")
        return "%d/%s/%s" % (r.status, "from=urllib" in body, r.headers.get("Content-Type"))

def via_http_client():
    c = http.client.HTTPConnection("localhost", )PY" + std::to_string(port) + R"PY(, timeout=10)
    c.request("POST", "/echo", body=b"payload-123", headers={"X-Probe": "1"})
    r = c.getresponse()
    body = r.read().decode("latin-1")
    c.close()
    return "%d/%s/%s" % (r.status, "X-Probe: 1" in body, body.endswith("payload-123"))

def big_both_ways():
    c = http.client.HTTPConnection("127.0.0.1", )PY" + std::to_string(port) + R"PY(, timeout=30)
    c.request("PUT", "/echo", body=b"z" * (5 * 1024 * 1024))
    r = c.getresponse()
    echoed = len(r.read())
    c.request("GET", "/big?n=6000000")
    r = c.getresponse()
    got = r.read()
    c.close()
    return "%s/%d" % (echoed > 5 * 1024 * 1024, len(got))

def near_inline_limit():
    # Just under the 4 MiB inline limit in both directions: base64 inside the IPC messages.
    c = http.client.HTTPConnection("127.0.0.1", )PY" + std::to_string(port) + R"PY(, timeout=30)
    c.request("POST", "/big?n=4190000", body=b"y" * (4 * 1024 * 1024 - 1000))
    r = c.getresponse()
    got = r.read()
    c.close()
    return "%d/%d" % (r.status, len(got))

def via_requests():
    try:
        import requests
    except ImportError:
        return "missing"
    r = requests.get(BASE + "/echo?from=requests", headers={"X-Req": "2"}, timeout=10)
    return "%d/%s" % (r.status_code, "X-Req: 2" in r.text)

def from_thread():
    out = []
    def work():
        out.append(attempt(via_urllib))
    t = threading.Thread(target=work)
    t.start()
    t.join(30)
    return out[0] if out else "no result"

LATE = ["none yet"]

def late_call():
    # Runs after execute() returned: EdgeSlicer is not waiting on the helper then.
    import time
    time.sleep(2)
    LATE[0] = attempt(via_urllib)

def raw_relay():
    import _edge_localhost
    return _edge_localhost.request("GET", BASE + "/echo", [], None, 5, True)[0]

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RelayProbe"
    def execute(self):
        parts = [
            "direct=" + attempt(direct),
            "urllib=" + attempt(via_urllib),
            "httpclient=" + attempt(via_http_client),
            "big=" + attempt(big_both_ways),
            "edge=" + attempt(near_inline_limit),
            "requests=" + attempt(via_requests),
            "thread=" + attempt(from_thread),
            "raw=" + attempt(raw_relay),
            "other=" + attempt(lambda: urllib.request.urlopen("http://127.0.0.1:1/", timeout=5).status),
            "late=" + LATE[0],
        ]
        threading.Thread(target=late_call, daemon=True).start()
        return orca.ExecutionResult.success("|".join(parts))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
}

ScriptCompletion run_relay_probe(PluginManager& manager, const std::string& plugin_key)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, "RelayProbe", [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(180), [&] { return done; }));
    return completion;
}

std::string field(const std::string& message, const std::string& key)
{
    const std::string tag  = "|" + key + "=";
    const std::string text = "|" + message;
    const auto        at   = text.find(tag);
    if (at == std::string::npos)
        return "<missing>";
    const auto end = text.find('|', at + 1);
    return text.substr(at + tag.size(), end == std::string::npos ? std::string::npos : end - at - tag.size());
}

} // namespace

TEST_CASE("Localhost relay: a hosted plugin reaches a local server through EdgeSlicer", "[PluginLocalhost][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    NoOwnPorts     no_own; // the test server runs in this process
    HelperImport   helper_import;
    TestHttpServer server;
    ScopedDataDir  data_dir_guard("plugin-localhost-hosted");
    const std::string key = "Relay_Hosted";
    {
        const fs::path dir = data_dir_guard.plugins_dir() / key;
        fs::create_directories(dir);
        std::ofstream out((dir / (key + ".py")).string(), std::ios::binary);
        out << relay_plugin_source(server.port());
        out.close();
        PluginInstallState state;
        state.installed_from             = "local";
        state.plugin_name                = "Localhost Relay Probe";
        state.enabled                    = true;
        state.permissions.network_http   = {"http://127.0.0.1:" + std::to_string(server.port())};
        state.permissions.network_socket = {"127.0.0.1:" + std::to_string(server.port())};
        state.permissions.threading      = true;
        REQUIRE(write_install_state(dir, state));
    }
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    std::string error;

    // 1. Denied: the shim is not installed and EdgeSlicer refuses the relay itself.
    REQUIRE(plugin_trust::set_localhost_access(key, descriptor.version, false, error));
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load(key, std::chrono::seconds(150), error));
    {
        const ScriptCompletion probe = run_relay_probe(manager, key);
        INFO(probe.error);
        INFO(probe.result.message);
        REQUIRE(probe.error.empty());
        const std::string& msg = probe.result.message;
        CHECK(field(msg, "raw").find("PermissionError:") == 0);
        CHECK(field(msg, "raw").find("not allowed") != std::string::npos);
        CHECK(field(msg, "urllib").find("ok:") != 0);
        if (test_os_sandbox_will_apply()) {
            // Negative control: the sandbox really blocks loopback, so a pass below is the relay's.
            CHECK(field(msg, "direct").find("ok:") != 0);
        } else {
            WARN("OS sandbox not applied here; the direct-connection control is not meaningful: " + field(msg, "direct"));
        }
    }
    const int seen_denied = server.requests();
    CHECK(seen_denied == (test_os_sandbox_will_apply() ? 0 : seen_denied));

    // 2. Allowed: restart the helper with the new grant (as Home > Plugins does).
    REQUIRE(plugin_trust::set_localhost_access(key, descriptor.version, true, error));
    plugin_ipc::PluginHostClient::instance().drop_helper(key);
    {
        const ScriptCompletion probe = run_relay_probe(manager, key);
        INFO(probe.error);
        INFO(probe.result.message);
        REQUIRE(probe.error.empty());
        const std::string& msg = probe.result.message;
        CHECK(field(msg, "urllib") == "ok:200/True/text/plain");
        CHECK(field(msg, "httpclient") == "ok:200/True/True");
        CHECK(field(msg, "big") == "ok:True/6000000");
        CHECK(field(msg, "edge") == "ok:200/4190000");
        CHECK(field(msg, "raw") == "ok:200");
        const std::string requests_result = field(msg, "requests");
        if (requests_result == "ok:missing")
            WARN("requests is not installed for the test interpreter: the requests path is unverified here");
        else
            CHECK(requests_result == "ok:200/True");
        // A thread the plugin starts and waits for inside its run is relayed.
        CHECK(field(msg, "thread") == "ok:ok:200/True/text/plain");
        // Port 1: not granted, so the relay refuses it.
        CHECK(field(msg, "other").find("ok:") != 0);
        if (test_os_sandbox_will_apply())
            CHECK(field(msg, "direct").find("ok:") != 0);
    }
    // 3. A background thread calling between runs (EdgeSlicer is not reading the channel then) is
    //    refused with a clear error instead of crossing the helper's main loop.
    std::this_thread::sleep_for(std::chrono::seconds(4));
    {
        const ScriptCompletion probe = run_relay_probe(manager, key);
        INFO(probe.result.message);
        REQUIRE(probe.error.empty());
        const std::string late = field(probe.result.message, "late");
        CHECK(late.find("ConnectionRefusedError:") == 0);
        CHECK(late.find("not from a background thread") != std::string::npos);
        CHECK(field(probe.result.message, "urllib") == "ok:200/True/text/plain"); // the channel is still in step
    }
    manager.unload_plugin(key);
}

TEST_CASE("Localhost relay: the hand-test probe as shipped (grant asked at load, consent asked at first use)",
          "[PluginLocalhost][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    NoOwnPorts     no_own;
    HelperImport   helper_import;
    TestHttpServer server;
    ScopedDataDir  data_dir_guard("plugin-localhost-probe");
    const std::string key  = "Relay_Probe";
    const std::string port = std::to_string(server.port());
    {
        const fs::path dir = data_dir_guard.plugins_dir() / key;
        fs::create_directories(dir);
        std::ofstream out((dir / (key + ".py")).string(), std::ios::binary);
        // Same shape as plugin_tests/LOCALHOST_RelayProbe: no sidecar grants, the plugin asks for
        // the network grant while it loads.
        out << R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Localhost Relay Probe"
# type = "script"
# ///
import http.client, urllib.request, orca

orca.request_permissions(network=["http://127.0.0.1:)PY" << port << R"PY("])

def attempt(fn):
    try:
        return "ok:" + str(fn())
    except Exception as e:
        return type(e).__name__ + ":" + str(e)

def via_urllib():
    with urllib.request.urlopen("http://127.0.0.1:)PY" << port << R"PY(/echo", timeout=10) as r:
        return r.status

def via_http_client():
    c = http.client.HTTPConnection("localhost", )PY" << port << R"PY(, timeout=10)
    c.request("GET", "/echo")
    r = c.getresponse()
    r.read()
    c.close()
    return r.status

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "RelayProbe"
    def execute(self):
        return orca.ExecutionResult.success("|".join(["urllib=" + attempt(via_urllib), "httpclient=" + attempt(via_http_client)]))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";
    }
    PluginAuditManager::set_permission_message_prompt_for_testing([](const std::string&) { return true; });
    PluginAuditManager::set_permission_prompt_for_testing([](const std::string&, const std::vector<std::string>&) { return true; });
    int asked = 0;
    ScopedLocalhostPrompt consent([&](const std::string&, const std::string&) {
        ++asked;
        return plugin_ipc::LanConsentChoice::Allow;
    });
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    const bool loaded = manager.wait_for_plugin_load(key, std::chrono::seconds(150), error);
    PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);
    PluginAuditManager::set_permission_prompt_for_testing(nullptr);
    INFO(error);
    REQUIRE(loaded);
    PluginInstallState state;
    REQUIRE(manager.get_install_state(key, state));
    INFO("network_http: " << (state.permissions.network_http.empty() ? std::string("<none>") : state.permissions.network_http.front()));
    REQUIRE(state.permissions.network_http == std::vector<std::string>{"http://127.0.0.1:" + port});

    for (int run = 0; run < 2; ++run) {
        const ScriptCompletion probe = run_relay_probe(manager, key);
        INFO("run " << run << ": " << probe.error << " / " << probe.result.message);
        REQUIRE(probe.error.empty());
        CHECK(field(probe.result.message, "urllib") == "ok:200");
        CHECK(field(probe.result.message, "httpclient") == "ok:200");
    }
    CHECK(asked == 1); // asked at the first use only
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    CHECK(plugin_trust::localhost_access(key, descriptor.version) == LanAccess::Allowed);
    manager.unload_plugin(key);
}
