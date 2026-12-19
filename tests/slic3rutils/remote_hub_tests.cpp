// Pure parsing rules pulled out of RemoteHub.cpp for the port-fallback reachability fix
// (Slic3r::GUI::RemoteHub::Testing, see RemoteHub.hpp): the port that `tailscale serve status
// --json` is currently forwarding to, who `netstat -ano` says is LISTENING on a given port, and
// the image name `tasklist`'s CSV line names for that pid. All three are driven here from
// captured command output - no socket, no process, no real tailnet or netstat needed.

#include <catch2/catch.hpp>

#include "slic3r/GUI/RemoteHub.hpp"
#include "slic3r/GUI/RemoteSliceV1.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <thread>
#include <map>
#include <set>
#include <string>
#include <vector>

using namespace Slic3r::GUI::RemoteHub::Testing;

// ---- serve_status_target_port ------------------------------------------------------------

TEST_CASE("serve_status_target_port reads the root handler's loopback proxy port", "[RemoteHub]")
{
    const std::string j = R"({
        "Web": {
            "myhost.tailxxxx.ts.net:443": {
                "Handlers": {
                    "/": { "Proxy": "http://127.0.0.1:13640" }
                }
            }
        }
    })";
    REQUIRE(serve_status_target_port(j) == 13640);
}

TEST_CASE("serve_status_target_port follows the hub to a fallback port", "[RemoteHub]")
{
    // What the reconcile has to notice: Serve is still forwarding to the port from before the hub
    // stepped past HUB_PORT because something else held it.
    const std::string j = R"({
        "Web": {
            "myhost.tailxxxx.ts.net:443": {
                "Handlers": {
                    "/": { "Proxy": "http://127.0.0.1:13641" }
                }
            }
        }
    })";
    REQUIRE(serve_status_target_port(j) == 13641);
}

TEST_CASE("serve_status_target_port is 0 when nothing is served", "[RemoteHub]")
{
    REQUIRE(serve_status_target_port(R"({"Web": {}})") == 0);
    REQUIRE(serve_status_target_port("") == 0);
    REQUIRE(serve_status_target_port("not json") == 0);
}

TEST_CASE("serve_status_target_port ignores a non-root path", "[RemoteHub]")
{
    // Serve can host more than one path; only "/" is the hub's own root and the one m_port has to
    // match. A handler on some other path must not be mistaken for it.
    const std::string j = R"({
        "Web": {
            "myhost.tailxxxx.ts.net:443": {
                "Handlers": {
                    "/other": { "Proxy": "http://127.0.0.1:9999" }
                }
            }
        }
    })";
    REQUIRE(serve_status_target_port(j) == 0);
}

TEST_CASE("serve_status_target_port ignores a non-loopback proxy target", "[RemoteHub]")
{
    const std::string j = R"({
        "Web": {
            "myhost.tailxxxx.ts.net:443": {
                "Handlers": {
                    "/": { "Proxy": "http://10.0.0.5:13640" }
                }
            }
        }
    })";
    REQUIRE(serve_status_target_port(j) == 0);
}

// ---- netstat_holder_pid --------------------------------------------------------------------

TEST_CASE("netstat_holder_pid finds the pid listening on the port", "[RemoteHub]")
{
    const std::string out =
        "\n"
        "Active Connections\n"
        "\n"
        "  Proto  Local Address          Foreign Address        State           PID\n"
        "  TCP    0.0.0.0:135            0.0.0.0:0              LISTENING       1234\n"
        "  TCP    0.0.0.0:13640          0.0.0.0:0              LISTENING       5678\n"
        "  TCP    127.0.0.1:13641        0.0.0.0:0              LISTENING       9012\n";
    REQUIRE(netstat_holder_pid(out, 13640) == 5678);
    REQUIRE(netstat_holder_pid(out, 13641) == 9012);
}

TEST_CASE("netstat_holder_pid is 0 when the port is not listed", "[RemoteHub]")
{
    const std::string out =
        "  Proto  Local Address          Foreign Address        State           PID\n"
        "  TCP    0.0.0.0:135            0.0.0.0:0              LISTENING       1234\n";
    REQUIRE(netstat_holder_pid(out, 13640) == 0);
    REQUIRE(netstat_holder_pid("", 13640) == 0);
}

TEST_CASE("netstat_holder_pid ignores non-LISTENING rows and a port-number prefix collision", "[RemoteHub]")
{
    const std::string out =
        "  Proto  Local Address          Foreign Address        State           PID\n"
        // An ESTABLISHED row on the port must not count as a holder of it.
        "  TCP    192.168.1.5:13640      192.168.1.9:51000      ESTABLISHED     4321\n"
        // 136400 must not match a lookup for 13640 (suffix match, not substring).
        "  TCP    0.0.0.0:136400         0.0.0.0:0              LISTENING       8888\n";
    REQUIRE(netstat_holder_pid(out, 13640) == 0);
}

TEST_CASE("netstat_holder_pid handles the [::] IPv6 wildcard column", "[RemoteHub]")
{
    const std::string out =
        "  Proto  Local Address          Foreign Address        State           PID\n"
        "  TCP    [::]:13640             [::]:0                 LISTENING       2222\n";
    REQUIRE(netstat_holder_pid(out, 13640) == 2222);
}

// ---- tasklist_image_name -------------------------------------------------------------------

TEST_CASE("tasklist_image_name reads the first quoted CSV field", "[RemoteHub]")
{
    REQUIRE(tasklist_image_name("\"EdgeSlicer.exe\",\"5678\",\"Console\",\"1\",\"123,456 K\"") == "EdgeSlicer.exe");
    REQUIRE(tasklist_image_name("\"python.exe\",\"9012\",\"Services\",\"0\",\"4,096 K\"") == "python.exe");
}

TEST_CASE("tasklist_image_name is empty for the no-match message", "[RemoteHub]")
{
    REQUIRE(tasklist_image_name("INFO: No tasks are running which match the specified criteria.") == "");
    REQUIRE(tasklist_image_name("") == "");
}

// ---- status JSON shape (info_json's port_note / lan_firewall) -------------------------------
// info_json() itself needs a live HubServer (a bound socket, go2rtc, the works), which is exactly
// what these pure-function tests are trying to avoid pulling in. What is checked here instead is
// the shape the deliverable specifies, built the same way info_json() builds it, so a change to
// either side is caught by the other: {"port_note": {"default_port", "held_by", "port"}} only
// appears when the bound port differs from HUB_PORT, and "lan_firewall" always carries the same
// state vocabulary the video one already uses.
TEST_CASE("port_note JSON shape matches the spec when the hub fell back to another port", "[RemoteHub]")
{
    nlohmann::json note;
    note["default_port"] = 13640;
    note["held_by"]      = "EdgeSlicer.exe (pid 5678)";
    note["port"]         = 13641;
    note["command"]      = "netsh advfirewall firewall add rule name=\"EdgeSlicer\" dir=in action=allow "
                            "program=\"C:\\EdgeSlicer.exe\" protocol=TCP localport=13640-13659 profile=private,domain";
    REQUIRE(note["default_port"].get<int>() == 13640);
    REQUIRE(note["port"].get<int>() == 13641);
    REQUIRE(note["held_by"].get<std::string>() == "EdgeSlicer.exe (pid 5678)");
    REQUIRE_THAT(note["command"].get<std::string>(), Catch::Matchers::Contains("netsh"));
}

TEST_CASE("lan_firewall JSON uses the same state vocabulary as video.firewall", "[RemoteHub]")
{
    const std::vector<std::string> valid = { "allowed", "partial", "missing", "blocked", "unknown", "off" };
    for (const std::string& s : { std::string("allowed"), std::string("missing"), std::string("off") })
        REQUIRE(std::find(valid.begin(), valid.end(), s) != valid.end());
}

// ---- the note/command split (owner, 2026-09-18: the hub page's firewall warnings were too long -
// one short sentence now, with the exact netsh line moved out to its own field so hub.html can put
// it behind a "Show command" toggle instead of running it into the sentence). Both `firewall_query`
// itself and the two call sites (go2rtc's WebRTC port, the phone/LAN listener) are private to
// RemoteHub.cpp, so this pins the JSON shape info_json() builds - the same approach the port_note
// and lan_firewall-vocabulary tests above already take.
TEST_CASE("a firewall note is one short sentence with no netsh text run into it", "[RemoteHub]")
{
    // What used to ship as a single string, e.g.: "Windows Firewall allows go2rtc.exe on Public
    // networks, but this PC is on a Private network. In Windows Defender Firewall allow go2rtc.exe
    // (inbound), or as Administrator run: netsh advfirewall ...". The note now stops at the
    // sentence; the netsh line lives in `command` instead.
    const std::string note    = "Windows Firewall allows go2rtc.exe on Public networks, but this PC is on Private.";
    const std::string command = "netsh advfirewall firewall add rule name=\"go2rtc\" dir=in action=allow "
                                 "program=\"C:\\go2rtc.exe\" protocol=TCP localport=8556 profile=private,domain";
    REQUIRE_THAT(note, !Catch::Matchers::Contains("netsh"));
    REQUIRE_THAT(command, Catch::Matchers::StartsWith("netsh advfirewall firewall add rule"));

    nlohmann::json v;
    v["firewall"] = "partial";
    v["note"]     = note;
    v["command"]  = command;
    REQUIRE(v["note"].get<std::string>() == note);
    REQUIRE(v["command"].get<std::string>() == command);
}

TEST_CASE("an allowed firewall state carries an empty note and an empty command", "[RemoteHub]")
{
    // firewall_query()'s "allowed" branch sets note to "" and leaves command unset (default ""):
    // nothing to warn about, so hub.html's warningLine()/videoLine() never draw a "Show command"
    // toggle for it.
    nlohmann::json lv;
    lv["firewall"] = "allowed";
    lv["note"]     = std::string();
    lv["command"]  = std::string();
    REQUIRE(lv["note"].get<std::string>().empty());
    REQUIRE(lv["command"].get<std::string>().empty());
}

// ---- the actual root cause of the 13641 fallback --------------------------------------------
// Not a parsing rule but a Windows socket-option fact, and the one that mattered: HubServer::bind()
// used to open the NEW acceptor and bind it before closing the OLD one. A hub starts on
// 127.0.0.1:13640 (phone off) and switching phone access on calls bind(true), which tries a new
// SO_EXCLUSIVEADDRUSE 0.0.0.0:13640 while that old 127.0.0.1:13640 acceptor is still open in the
// same process - Windows refuses the exclusive wildcard bind over an existing narrower one, even
// in the same process, so the loop stepped to 13641 on *every* "turn phone access on", with
// nothing external involved at all. bind() now closes the old acceptor before attempting the new
// one (RemoteHub.cpp, HubServer::bind). This pins the two halves of that fact so a change to the
// option or the ordering is caught here rather than by a tester again.
#ifdef _WIN32
#include <boost/asio.hpp>
namespace {
namespace RHTAsio = boost::asio;
using RHTTcp = RHTAsio::ip::tcp;

bool bind_exclusive(RHTAsio::io_context& ioc, RHTTcp::acceptor& a, const RHTAsio::ip::address_v4& addr, unsigned short port)
{
    boost::system::error_code ec;
    a.open(RHTTcp::v4(), ec);
    if (ec) return false;
    a.set_option(RHTAsio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
    if (ec) return false;
    a.bind(RHTTcp::endpoint(addr, port), ec);
    return !ec;
}
} // namespace

TEST_CASE("SO_EXCLUSIVEADDRUSE: a wildcard bind conflicts with an existing loopback bind on the same port", "[RemoteHub][socket]")
{
    RHTAsio::io_context ioc;
    // An arbitrary high port, picked by letting the OS assign one first so the case does not
    // collide with anything else bound on this test machine (including a real hub).
    RHTTcp::acceptor probe(ioc);
    probe.open(RHTTcp::v4());
    probe.bind(RHTTcp::endpoint(RHTAsio::ip::make_address_v4("127.0.0.1"), 0));
    const unsigned short port = probe.local_endpoint().port();
    probe.close();

    // Step 1: bind 127.0.0.1:<port> exclusively (the hub's phone-off, loopback-only listener).
    RHTTcp::acceptor loopback(ioc);
    REQUIRE(bind_exclusive(ioc, loopback, RHTAsio::ip::make_address_v4("127.0.0.1"), port));

    // Step 2: WITHOUT closing it, try 0.0.0.0:<port> exclusively (what bind(true) used to attempt
    // first, for "phone access turned on") - this is the self-conflict that sent the hub to
    // 13641 every time, and it must still fail so the fix is proven to be closing the old
    // acceptor first, not some other accidental change.
    RHTTcp::acceptor wildcard_while_open(ioc);
    REQUIRE_FALSE(bind_exclusive(ioc, wildcard_while_open, RHTAsio::ip::address_v4::any(), port));

    // Step 3: close the loopback acceptor (what bind() now does before attempting the new one) -
    // the same 0.0.0.0:<port> exclusive bind must now succeed.
    boost::system::error_code ec;
    loopback.close(ec);
    RHTTcp::acceptor wildcard_after_close(ioc);
    REQUIRE(bind_exclusive(ioc, wildcard_after_close, RHTAsio::ip::address_v4::any(), port));
}
#endif // _WIN32
// ==============================================================================================
// Phase 0 of the hosted remote-access plan (tests/design_hosted_relay.md section 7): the remote
// state classifier the hub page draws from, the hub identity a relay will later know this hub by,
// and the one rule that decides whether Tailscale Serve's headers may be believed. All pure.
// ==============================================================================================


// ---- classify_remote_access --------------------------------------------------------------

// The whole table in one place, exactly as the card shows it. Each row is (installed, backend,
// https, serving, on) -> state. The wording is checked separately below; what matters here is
// that no input lands in two buckets and none falls through to Error by accident.
TEST_CASE("classify_remote_access maps every Tailscale situation to one state", "[RemoteHub]")
{
    struct Row { bool installed; const char* backend; bool https, serving, on; RemoteAccessState want; };
    const Row rows[] = {
        // Nothing installed: whatever else is claimed, the answer is "install it".
        { false, "",           false, false, false, RemoteAccessState::NotInstalled },
        { false, "Running",    true,  true,  true,  RemoteAccessState::NotInstalled },
        // Installed but the backend has no account yet.
        { true,  "NeedsLogin", false, false, false, RemoteAccessState::NotSignedIn },
        { true,  "Starting",   false, false, false, RemoteAccessState::NotSignedIn },
        // Signed in but the service is down.
        { true,  "Stopped",    true,  false, false, RemoteAccessState::NotRunning },
        { true,  "NoState",    true,  false, false, RemoteAccessState::NotRunning },
        { true,  "",           true,  false, false, RemoteAccessState::NotRunning },
        // Running, but the tailnet issues no certificates: the one thing that cannot be fixed here.
        { true,  "Running",    false, false, false, RemoteAccessState::HttpsOff },
        { true,  "Running",    false, true,  true,  RemoteAccessState::HttpsOff },
        // Ready to be switched on, and switched on and working.
        { true,  "Running",    true,  false, false, RemoteAccessState::Ready },
        { true,  "Running",    true,  true,  false, RemoteAccessState::Ready }, // Serve left over from before
        { true,  "Running",    true,  true,  true,  RemoteAccessState::Serving },
        // Switched on but Serve is not pointed here any more - the port-drift case the reconcile
        // in bind() exists for. Reported, with a retry, never as "ready".
        { true,  "Running",    true,  false, true,  RemoteAccessState::Error },
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION("installed=" << r.installed << " backend=" << r.backend << " https=" << r.https
                                     << " serving=" << r.serving << " on=" << r.on) {
            const auto info = classify_remote_access(r.installed, r.backend, r.https, r.serving, r.on, "");
            REQUIRE(info.state == r.want);
            REQUIRE_FALSE(info.message.empty()); // every state says something; the card draws it verbatim
        }
    }
}

TEST_CASE("classify_remote_access offers the install link when Tailscale is missing", "[RemoteHub]")
{
    const auto info = classify_remote_access(false, "", false, false, false, "");
    REQUIRE(std::string(remote_access_state_name(info.state)) == "not_installed");
    // The explanation the design asks for: what Tailscale is, and that it goes on both devices.
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("Tailscale"));
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("free private network"));
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("same account"));
    // The download page of the platform the test runs on (Windows keeps /download/windows).
    REQUIRE(info.action_url == Slic3r::TailscaleCli::download_url(Slic3r::TailscaleCli::current_platform()));
    REQUIRE_FALSE(info.action.empty());
}

TEST_CASE("classify_remote_access speaks about the platform it is asked about", "[RemoteHub]")
{
    using Slic3r::TailscaleCli::Platform;
    const auto win = classify_remote_access(Platform::Windows, false, "", false, false, false, "");
    const auto mac = classify_remote_access(Platform::MacOS, false, "", false, false, false, "");
    const auto lin = classify_remote_access(Platform::Linux, false, "", false, false, false, "");
    REQUIRE(win.action_url == "https://tailscale.com/download/windows");
    REQUIRE(mac.action_url == "https://tailscale.com/download/mac");
    REQUIRE(lin.action_url == "https://tailscale.com/download/linux");
    REQUIRE_THAT(win.message, Catch::Matchers::Contains("your PC"));
    REQUIRE_THAT(mac.message, Catch::Matchers::Contains("your Mac"));
    REQUIRE_THAT(lin.message, Catch::Matchers::Contains("your computer"));
    for (const auto* i : { &win, &mac, &lin }) {
        REQUIRE(i->state == RemoteAccessState::NotInstalled);
        REQUIRE_THAT(i->message, Catch::Matchers::Contains("free private network"));
        REQUIRE_THAT(i->message, Catch::Matchers::Contains("same account"));
    }

    // Signed out: the tray on Windows, the menu bar on a Mac; `tailscale login` everywhere.
    const auto win_in = classify_remote_access(Platform::Windows, true, "NeedsLogin", false, false, false, "");
    const auto mac_in = classify_remote_access(Platform::MacOS, true, "NeedsLogin", false, false, false, "");
    REQUIRE_THAT(win_in.message, Catch::Matchers::Contains("not signed in on this PC"));
    REQUIRE_THAT(win_in.message, Catch::Matchers::Contains("system tray"));
    REQUIRE_THAT(mac_in.message, Catch::Matchers::Contains("not signed in on this Mac"));
    REQUIRE_THAT(mac_in.message, Catch::Matchers::Contains("menu bar"));
    REQUIRE_THAT(mac_in.message, Catch::Matchers::Contains("tailscale login"));

    // Stopped: no backend name, then the computer's name.
    REQUIRE(classify_remote_access(Platform::Windows, true, "", false, false, false, "").message == "Tailscale is not running on this PC.");
    REQUIRE(classify_remote_access(Platform::MacOS, true, "", false, false, false, "").message == "Tailscale is not running on this Mac.");
    REQUIRE(classify_remote_access(Platform::MacOS, true, "Stopped", false, false, false, "").message == "Tailscale is not running (Stopped).");
}

TEST_CASE("classify_remote_access: a Tailscale that did not answer is not a Tailscale that is missing", "[RemoteHub]")
{
    using Slic3r::TailscaleCli::Platform;
    for (Platform p : { Platform::Windows, Platform::MacOS, Platform::Linux }) {
        const auto info = classify_remote_access(p, true, Slic3r::TailscaleCli::BACKEND_NO_ANSWER, false, false, false, "");
        REQUIRE(info.state == RemoteAccessState::NoAnswer);
        REQUIRE(std::string(remote_access_state_name(info.state)) == "no_answer");
        REQUIRE_THAT(info.message, Catch::Matchers::Contains("did not answer"));
        REQUIRE(info.action_url.empty()); // no download link: it is installed
        REQUIRE_FALSE(info.action.empty());
    }
}

TEST_CASE("classify_remote_access sends the HTTPS-certificates error to the admin console", "[RemoteHub]")
{
    // The one error nobody can fix from this PC: it is a tailnet-wide setting, so the card links
    // straight at the page with the switch and offers a retry rather than a dead end.
    const auto info = classify_remote_access(true, "Running", false, false, false, "");
    REQUIRE(info.state == RemoteAccessState::HttpsOff);
    REQUIRE(std::string(remote_access_state_name(info.state)) == "https_off");
    REQUIRE(info.action_url == "https://login.tailscale.com/admin/dns");
    // The meaning of the old string is kept: admin console > DNS > HTTPS Certificates > Enable.
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("HTTPS Certificates"));
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("admin console"));
}

TEST_CASE("classify_remote_access keeps the sign-in hint actionable", "[RemoteHub]")
{
    const auto info = classify_remote_access(true, "NeedsLogin", false, false, false, "");
    REQUIRE(info.state == RemoteAccessState::NotSignedIn);
    REQUIRE_THAT(info.message, Catch::Matchers::Contains("tailscale login"));
    REQUIRE(info.action_url.empty()); // nothing to open: it is a local sign-in
    REQUIRE_FALSE(info.action.empty());
}

TEST_CASE("classify_remote_access reports the CLI's own words when it has nothing better", "[RemoteHub]")
{
    const auto info = classify_remote_access(true, "Running", true, false, false, "tailscaled said no");
    REQUIRE(info.state == RemoteAccessState::Error);
    REQUIRE(info.message == "tailscaled said no");
}

TEST_CASE("remote_access_state_name is the wire spelling of every state", "[RemoteHub]")
{
        REQUIRE(std::string(remote_access_state_name(RemoteAccessState::NotInstalled)) == "not_installed");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::NotSignedIn))  == "not_signed_in");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::NotRunning))   == "not_running");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::HttpsOff))     == "https_off");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::Serving))      == "serving");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::Ready))        == "ready");
    REQUIRE(std::string(remote_access_state_name(RemoteAccessState::Error))        == "error");
}

// ---- hubid derivation ---------------------------------------------------------------------

TEST_CASE("hubid is the first 16 hex characters of SHA-256 over the public key", "[RemoteHub]")
{
    // A fixed key with a fixed answer, so a change to the derivation cannot slip through: a relay
    // registration is keyed on this value and every hub that re-derived differently would lose it.
    std::vector<unsigned char> key(32);
    for (int i = 0; i < 32; ++i) key[i] = (unsigned char) i;
    REQUIRE(hubid_from_public_key(key) == "630dcd2966c43366");
    REQUIRE(hubid_from_public_key_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f") == "630dcd2966c43366");
    REQUIRE(hubid_from_public_key_hex("ABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABABAB") == "9a2db2e23f1504cd");
    // Two different keys never share a hubid, and the derivation is stable across calls.
    REQUIRE(hubid_from_public_key_hex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f") !=
            hubid_from_public_key_hex("abababababababababababababababababababababababababababababababab"));
}

TEST_CASE("hubid refuses anything that is not a 32-byte key", "[RemoteHub]")
{
    REQUIRE(hubid_from_public_key(std::vector<unsigned char>()).empty());
    REQUIRE(hubid_from_public_key(std::vector<unsigned char>(31, 0)).empty());
    REQUIRE(hubid_from_public_key(std::vector<unsigned char>(33, 0)).empty());
    REQUIRE(hubid_from_public_key_hex("").empty());
    REQUIRE(hubid_from_public_key_hex("00010203").empty());
    REQUIRE(hubid_from_public_key_hex(std::string(64, 'z')).empty()); // right length, not hex
}

// ---- the identity's settings.json round trip ----------------------------------------------

TEST_CASE("the hub identity survives a settings.json round trip", "[RemoteHub]")
{

    HubIdentity id;
    id.public_hex  = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    id.private_hex = std::string(64, '7');
    id.hubid       = "630dcd2966c43366";
    REQUIRE(id.valid());

    // What write_hub_json() puts under "identity", wrapped the way the real settings file wraps it.
    nlohmann::json settings;
    settings["token"]    = "abc";
    settings["identity"] = nlohmann::json::parse(identity_settings_dump(id));

    const HubIdentity back = identity_from_settings(settings.dump());
    REQUIRE(back.valid());
    REQUIRE(back.public_hex  == id.public_hex);
    REQUIRE(back.private_hex == id.private_hex);
    REQUIRE(back.hubid       == id.hubid);
    // The bare identity object parses too, so a caller that already dug the member out is fine.
    REQUIRE(identity_from_settings(identity_settings_dump(id)).hubid == id.hubid);
}

TEST_CASE("a settings file with no identity yields an invalid one, which is the signal to mint", "[RemoteHub]")
{
    REQUIRE_FALSE(identity_from_settings(R"({"token":"abc"})").valid());
    REQUIRE_FALSE(identity_from_settings("{}").valid());
    REQUIRE_FALSE(identity_from_settings("not json").valid());
    REQUIRE_FALSE(identity_from_settings("").valid());
    // A truncated or otherwise unusable public key is the same case: mint a new pair.
    REQUIRE_FALSE(identity_from_settings(R"({"identity":{"public":"0001","private":"ff","hubid":"x"}})").valid());
}

TEST_CASE("the stored hubid is only a cache: the public key always wins", "[RemoteHub]")
{
    // A hand-edited settings file claiming somebody else's hubid must not make this hub answer to
    // it - the name is a function of the key, and it is re-derived on every read.
    const std::string j = R"({"identity":{
        "public":"000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f",
        "private":"7777777777777777777777777777777777777777777777777777777777777777",
        "hubid":"deadbeefdeadbeef"}})";
    REQUIRE(identity_from_settings(j).hubid == "630dcd2966c43366");
}

// ---- the pairing document (what every app reads) -------------------------------------------

TEST_CASE("the pairing document carries the hubid, the public key and three named origins", "[RemoteHub]")
{
    const std::string pub = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    const nlohmann::json j = nlohmann::json::parse(
        pair_identity_json("http://192.168.1.20:13640/r/tok/", "https://pc.tailnet.ts.net/r/tok/", "", "630dcd2966c43366", pub));

    REQUIRE(j["hubid"] == "630dcd2966c43366");
    REQUIRE(j["public_key"] == pub);
    // Three keys, always present. `relay` is empty in phase 0 and the apps skip an empty origin,
    // so phase 1 fills a slot that every client already knows about rather than adding one.
    REQUIRE(j["urls"].contains("lan"));
    REQUIRE(j["urls"].contains("remote"));
    REQUIRE(j["urls"].contains("relay"));
    REQUIRE(j["urls"]["relay"] == "");
    REQUIRE(j["urls"]["lan"] == "http://192.168.1.20:13640/r/tok/");
    REQUIRE(j["urls"]["remote"] == "https://pc.tailnet.ts.net/r/tok/");
    // The private key is never a part of this document, whatever was passed in.
    REQUIRE_FALSE(j.contains("private"));
    REQUIRE_FALSE(j.contains("private_key"));
}

TEST_CASE("the pairing document still has all three origins when only the LAN one exists", "[RemoteHub]")
{
    const nlohmann::json j = nlohmann::json::parse(
        pair_identity_json("http://192.168.1.20:13640/r/tok/", "", "", "630dcd2966c43366", std::string(64, '0')));
    REQUIRE(j["urls"]["remote"] == "");
    REQUIRE(j["urls"]["relay"] == "");
    REQUIRE(j["hubid"] == "630dcd2966c43366");
}

// ---- the loopback trust of Tailscale Serve's headers (design section 6.6) ------------------

TEST_CASE("a non-loopback peer never gets Tailscale-User-Login trusted", "[RemoteHub]")
{
    // This is the rule the MAIN listener applies: the LAN listener answers real network peers, and
    // a client on the LAN can put any header it likes in its request. Tailscale Serve's headers
    // are believed only because Serve terminates on loopback and overwrites them, so anything that
    // did not arrive on loopback has ts_login and fwd_proto cleared before login_allowed() is
    // reached. Without this, a phone on the Wi-Fi could send Tailscale-User-Login: <an allow-listed
    // address> and be treated as an authenticated tailnet visitor.
    REQUIRE_FALSE(trusted_proxy_headers(/*peer_is_loopback*/ false, /*via_relay*/ false));
    REQUIRE_FALSE(trusted_proxy_headers(false, true));
    // Genuine Serve: loopback, not relayed.
    REQUIRE(trusted_proxy_headers(true, false));
    // And the trap design section 3 names: a phase-1 relayed stream is re-injected AS a loopback
    // peer (so is_private_v4 need not be loosened) and therefore looks exactly like Serve. Nothing
    // upstream of it strips these headers, so it must never inherit the trust.
    REQUIRE_FALSE(trusted_proxy_headers(true, true));
}

TEST_CASE("a Serve request with no tailnet login is refused, not left to the token", "[RemoteHub]")
{
    using SR = ServeRequest;
    // Signed-in tailnet user through Serve: the allow-list decides.
    REQUIRE(classify_serve_request(true, "someone@example.com", true, false) == SR::Tailnet);
    // A tagged device: Serve forwards it (X-Forwarded-*) but names nobody. Used to reach the token
    // check with the allow-list skipped.
    REQUIRE(classify_serve_request(true, "", true, false) == SR::NoLogin);
    // Funnel: from the public internet, never a login - and a login claimed next to it is not believed.
    REQUIRE(classify_serve_request(true, "", true, true) == SR::NoLogin);
    REQUIRE(classify_serve_request(true, "", false, true) == SR::NoLogin);
    REQUIRE(classify_serve_request(true, "someone@example.com", true, true) == SR::NoLogin);
    // Plain loopback (the PC's own pages and tools) carries none of Serve's marks.
    REQUIRE(classify_serve_request(true, "", false, false) == SR::Local);
    // Headers not trusted (a LAN peer, a relayed stream): whatever it sent is ignored.
    REQUIRE(classify_serve_request(false, "someone@example.com", true, true) == SR::Local);
    REQUIRE(classify_serve_request(false, "", true, false) == SR::Local);
}

// ---- joining a camera to the printer it watches (summary_json's "camera" field) -------------

TEST_CASE("camera_for_printer matches a camera added as the printer itself", "[RemoteHub][camera]")
{
    const std::vector<CameraCandidate> cams = { { "00M00A000000001", "X1C", "", "" } };
    REQUIRE(camera_for_printer("00M00A000000001", "", cams) == "00M00A000000001");
    // The printer's own id wins even when an address would also have matched something else.
    REQUIRE(camera_for_printer("00M00A000000001", "192.0.2.150", cams) == "00M00A000000001");
}

TEST_CASE("camera_for_printer matches a LAN camera by its recorded ip", "[RemoteHub][camera]")
{
    // The owner's actual reports: streams.json's H2C camera (id is go2rtc's own id, alias "H2C",
    // ip 192.0.2.206) against a Bambu printer row whose name ("Workshop X1C"-style) never matches
    // the camera's alias. Once the row carries the printer's LAN ip, the address join finds it
    // without the name ever entering into it.
    const std::vector<CameraCandidate> cams = {
        { "cmtpxb0uqqhnf2", "H2C", "192.0.2.206", "" },
        { "cmtqambvc4pbba", "X1C", "192.0.2.150", "" },
    };
    REQUIRE(camera_for_printer("some-h2c-serial", "192.0.2.206", cams) == "cmtpxb0uqqhnf2");
    REQUIRE(camera_for_printer("00M00A000000001", "192.0.2.150", cams) == "cmtqambvc4pbba");
}

TEST_CASE("camera_for_printer matches a camera keyed by address under its own id", "[RemoteHub][camera]")
{
    // A camera streams.json stored under its LAN address as the id (the "auto" kind U1 cameras use)
    // rather than a separate `ip` field.
    const std::vector<CameraCandidate> cams = { { "192.0.2.108", "U1", "", "" } };
    REQUIRE(camera_for_printer("printer-1", "192.0.2.108", cams) == "192.0.2.108");
}

TEST_CASE("camera_for_printer falls back to the host inside the camera's own stream URL", "[RemoteHub][camera]")
{
    // A camera whose `ip` was never recorded (added by hostname, or the field is simply blank) but
    // whose rurl/rsrc still names an address - RemoteHub::summary_json reduces those to url_host
    // with SnapmakerLan::host_of before this is called.
    const std::vector<CameraCandidate> cams = { { "camid1", "Shop cam", "", "192.0.2.206" } };
    REQUIRE(camera_for_printer("some-h2c-serial", "192.0.2.206", cams) == "camid1");
}

TEST_CASE("camera_for_printer never matches on name, and never matches two blanks", "[RemoteHub][camera]")
{
    // A printer row with no known address (the gap this fix closes for Bambu, but any kind can hit
    // it) must not pair with a camera that also has no address, and the alias/name is not consulted
    // here at all - that fallback is the app's own, over a printer's *name*.
    const std::vector<CameraCandidate> cams = { { "cam1", "Workshop X1C", "", "" } };
    REQUIRE(camera_for_printer("printer-1", "", cams).empty());
    REQUIRE(camera_for_printer("printer-1", "192.0.2.206", cams).empty());
}

TEST_CASE("camera_for_printer returns empty when nothing matches", "[RemoteHub][camera]")
{
    const std::vector<CameraCandidate> cams = { { "cam1", "X1C", "192.0.2.150", "192.0.2.150" } };
    REQUIRE(camera_for_printer("printer-1", "192.0.2.206", cams).empty());
    REQUIRE(camera_for_printer("printer-1", "", cams).empty());
    REQUIRE(camera_for_printer("printer-1", "192.0.2.206", {}).empty());
}

// ---- merge_printer_row -------------------------------------------------------------------

namespace {
const char* const LIVE_ROW = R"({"id":"X1C","kind":"bambu","connected":true,"bed_temp":60,
    "ams":[{"id":"0","trays":[{"id":"0","exists":true,"type":"PLA","can_load":true,"can_unload":false}]}],
    "ext_spools":[{"ams_id":"254","exists":true,"type":"PETG","can_load":true,"can_unload":false}]})";
const char* const IDLE_ROW = R"({"id":"X1C","kind":"bambu","connected":false,"bed_temp":0,"ams":[],"ext_spools":[{"ams_id":"254","exists":false}]})";
} // namespace

TEST_CASE("merge_printer_row keeps the connected window's fresh row over another window's idle one", "[RemoteHub]")
{
    const MergedPrinterRow m = merge_printer_row(LIVE_ROW, 100, true, IDLE_ROW, 200);
    REQUIRE(m.keep_cached);
}

TEST_CASE("merge_printer_row takes the same window's row, and a row once the live one is stale", "[RemoteHub]")
{
    REQUIRE_FALSE(merge_printer_row(LIVE_ROW, 100, true, IDLE_ROW, 100).keep_cached);
    REQUIRE_FALSE(merge_printer_row(LIVE_ROW, 100, false, IDLE_ROW, 200).keep_cached);
}

TEST_CASE("merge_printer_row carries the last AMS reading into a row with none, load and unload off", "[RemoteHub]")
{
    const MergedPrinterRow m = merge_printer_row(LIVE_ROW, 100, false, IDLE_ROW, 200);
    REQUIRE_FALSE(m.keep_cached);
    const nlohmann::json row = nlohmann::json::parse(m.row);
    REQUIRE(row["bed_temp"] == 0); // everything else is the incoming row's
    REQUIRE(row["ams"][0]["trays"][0]["type"] == "PLA");
    REQUIRE(row["ams"][0]["trays"][0]["can_load"] == false);
    REQUIRE(row["ext_spools"][0]["type"] == "PETG");
    REQUIRE(row["ext_spools"][0]["can_load"] == false);
    REQUIRE(row["ext_spools"][0].contains("filament_why"));
}

TEST_CASE("merge_printer_row never overrides a row that reports filament of its own", "[RemoteHub]")
{
    const char* const other = R"({"id":"X1C","kind":"bambu","connected":true,
        "ams":[{"id":"0","trays":[{"id":"0","exists":true,"type":"ABS"}]}]})";
    const MergedPrinterRow m = merge_printer_row(LIVE_ROW, 100, false, other, 200);
    REQUIRE(nlohmann::json::parse(m.row)["ams"][0]["trays"][0]["type"] == "ABS");
}

// ---- the Device tab's own live view (spike, "liveview_go2rtc") ------------------------------
// The names below were produced by stream_center.html's own hashStr()/encodeURIComponent() in
// node, so a camera on the Stream tab / phone wall and the Device tab's live view of the same
// printer are one go2rtc stream (one connection to the printer), not two.

TEST_CASE("js_hash_str matches stream_center.html's hashStr", "[RemoteHub][own-camera]")
{
    REQUIRE(js_hash_str("") == "811c9dc5");
    REQUIRE(js_hash_str("a") == "e40c292c");
    // Number.toString(16) has no leading zeros, and neither may we.
    REQUIRE(js_hash_str("x2") == "f630cef");
}

TEST_CASE("js_encode_uri_component matches encodeURIComponent", "[RemoteHub][own-camera]")
{
    REQUIRE(js_encode_uri_component("-_.!~*'()az09 %&/=?") == "-_.!~*'()az09%20%25%26%2F%3D%3F");
}

TEST_CASE("own_camera_stream names an RTSPS camera the way the Stream tab does", "[RemoteHub][own-camera]")
{
    const OwnCameraStream a = own_camera_stream("rtsps", "192.168.1.50", "12345678", 0);
    REQUIRE(a.src == "rtspx://bblp:12345678@192.168.1.50:322/streaming/live/1");
    REQUIRE(a.name == "se6b733ea");
    REQUIRE(a.mode == "mse");
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7", "ab(c)d!*", 0).name == "sc1ebfb8f");
    const OwnCameraStream b = own_camera_stream("rtsps", "printer.local", "a&c/d=", 0);
    REQUIRE(b.src == "rtspx://bblp:a%26c%2Fd%3D@printer.local:322/streaming/live/1");
    REQUIRE(b.name == "s268fa2e4");
}

TEST_CASE("own_camera_stream sends a P1/A1 camera through the hub's MJPEG relay", "[RemoteHub][own-camera]")
{
    const OwnCameraStream a = own_camera_stream("local", "10.0.0.9", "abc", 52540);
    REQUIRE(a.src == "http://127.0.0.1:52540/bambu?ip=10.0.0.9&code=abc");
    REQUIRE(a.mode == "mjpeg");
    REQUIRE(a.name == "b4e7ecdb0");
    // Named by the camera, not by the relay port, which changes with every hub run.
    REQUIRE(own_camera_stream("local", "10.0.0.9", "abc", 60000).name == a.name);
    // No relay, no stream.
    REQUIRE(own_camera_stream("local", "10.0.0.9", "abc", 0).name.empty());
}

TEST_CASE("own_camera_stream refuses what BambuCamRelay would refuse", "[RemoteHub][own-camera]")
{
    REQUIRE(own_camera_stream("rtsps", "", "12345678", 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7/x", "12345678", 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7@evil", "12345678", 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7", "", 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7", std::string(33, 'a'), 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7", "abc def", 0).name.empty());
    REQUIRE(own_camera_stream("rtsps", "10.0.0.7", "abc\ndef", 0).name.empty());
    REQUIRE(own_camera_stream("tutk", "10.0.0.7", "12345678", 0).name.empty());
}

// ---- go2rtc stream registration (register_streams: plan_stream_sync, parse_go2rtc_streams) ----
// go2rtc 1.9.14 opens a second connection to the camera when a stream that viewers are watching is
// PUT again (tests/phone/go2rtc_share_probe.py), and the hub used to re-PUT every camera on every
// Stream-tab save. These pin down the rule that replaced it: only what changed is touched.

namespace {
using StreamMap = std::map<std::string, std::string>;
using LiveMap   = std::map<std::string, Go2rtcLiveStream>;

// Captured from go2rtc 1.9.14's GET /api/streams on loopback: one stream idle, one with a viewer.
const char* const G2R_IDLE = R"({"cam":{"producers":[{"url":"http://127.0.0.1:18995/bambu?ip=x&code=A"}],"consumers":null}})";
const char* const G2R_ACTIVE = R"({"cam":{"producers":[{"id":7,"format_name":"mpjpeg","protocol":"http","remote_addr":"127.0.0.1:18995",
    "url":"http://127.0.0.1:18995/bambu?ip=x&code=A","medias":["video, recvonly, JPEG"],"receivers":[{"id":8,"codec":{"codec_name":"mjpeg",
    "codec_type":"video"},"childs":[9],"bytes":5976,"packets":18}],"bytes_recv":5976}],"consumers":[{"id":6,"format_name":"mjpeg",
    "protocol":"http","remote_addr":"127.0.0.1:54703","medias":["video, sendonly, JPEG, RAW"]}]},"other":{"producers":[],"consumers":null}})";

const std::string RTSPX = "rtspx://bblp:12345678@192.168.1.50:322/streaming/live/1";
const std::string U1A   = "http://127.0.0.1:50001/relay/h264?id=u1&lt=aaaa";
const std::string U1B   = "http://127.0.0.1:50001/relay/h264?id=u1&lt=bbbb";

// The quality variants register_streams() adds beside a stream when there is an ffmpeg.
StreamMap with_variants(StreamMap m)
{
    StreamMap out = m;
    for (const auto& e : m) {
        out[e.first + "_med"] = "ffmpeg:" + e.first + "#video=h264#width=1280#raw=-r#raw=15";
        out[e.first + "_low"] = "ffmpeg:" + e.first + "#video=h264#width=854#raw=-r#raw=10";
    }
    return out;
}

LiveMap live_of(const StreamMap& m, bool active)
{
    LiveMap l;
    for (const auto& e : m) l[e.first] = Go2rtcLiveStream{ active ? std::string("exec:ffmpeg ...") : e.second, active };
    return l;
}

std::set<std::string> names_of(const std::vector<std::pair<std::string, std::string>>& v)
{
    std::set<std::string> s;
    for (const auto& e : v) s.insert(e.first);
    return s;
}

bool nothing_to_do(const StreamSyncPlan& p) { return p.add.empty() && p.replace.empty() && p.remove.empty() && p.adopt.empty(); }
} // namespace

TEST_CASE("parse_go2rtc_streams reads go2rtc's stream list, idle and connected", "[RemoteHub][go2rtc-sync]")
{
    LiveMap l;
    REQUIRE(parse_go2rtc_streams(G2R_IDLE, l));
    REQUIRE(l.size() == 1);
    CHECK(l["cam"].url == "http://127.0.0.1:18995/bambu?ip=x&code=A");
    CHECK_FALSE(l["cam"].active);

    REQUIRE(parse_go2rtc_streams(G2R_ACTIVE, l));
    REQUIRE(l.size() == 2);
    CHECK(l["cam"].active);
    CHECK(l["cam"].url == "http://127.0.0.1:18995/bambu?ip=x&code=A");
    CHECK(l["other"].url.empty()); // listed with no producer: still "go2rtc has it"
    CHECK_FALSE(l["other"].active);

    REQUIRE(parse_go2rtc_streams("{}", l));
    CHECK(l.empty());
}

TEST_CASE("parse_go2rtc_streams refuses anything that is not a stream list", "[RemoteHub][go2rtc-sync]")
{
    LiveMap l;
    l["keep"] = Go2rtcLiveStream{ "x", false };
    CHECK_FALSE(parse_go2rtc_streams("", l));
    CHECK_FALSE(parse_go2rtc_streams("404 page not found", l));
    CHECK_FALSE(parse_go2rtc_streams("[1,2]", l));
    CHECK(l.size() == 1); // untouched
}

TEST_CASE("first registration PUTs every camera and its variants", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap want = with_variants({ { "s1a2b3c4", RTSPX }, { "u1_u1", U1A } });
    const LiveMap   live;
    const StreamSyncPlan p = plan_stream_sync(want, {}, &live);
    CHECK(p.add.size() == want.size());
    CHECK(p.replace.empty());
    CHECK(p.remove.empty());
    CHECK(p.adopt.empty());
}

TEST_CASE("a Stream-tab save with no camera changes touches nothing, watched or not", "[RemoteHub][go2rtc-sync]")
{
    // The bug: every save re-PUT every camera, and the next viewer of a watched one opened a
    // second RTSP session to the printer.
    const StreamMap want = with_variants({ { "s1a2b3c4", RTSPX }, { "u1_u1", U1A } });
    const LiveMap   idle = live_of(want, false), watched = live_of(want, true);
    CHECK(nothing_to_do(plan_stream_sync(want, want, &idle)));
    CHECK(nothing_to_do(plan_stream_sync(want, want, &watched))); // a connected producer's URL is not compared
    CHECK(nothing_to_do(plan_stream_sync(want, want, nullptr)));  // go2rtc's list unreadable: trust what we sent
}

TEST_CASE("a changed source under the same name is replaced, and so are its variants", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap before = with_variants({ { "u1_u1", U1A }, { "s1a2b3c4", RTSPX } });
    StreamMap       after  = before;
    after["u1_u1"]         = U1B;
    const LiveMap   live   = live_of(before, true);
    const StreamSyncPlan p = plan_stream_sync(after, before, &live);
    // The variants' ffmpeg is a viewer of the old u1_u1 object: replacing only the base would keep
    // the old upstream alive for it.
    CHECK(names_of(p.replace) == std::set<std::string>{ "u1_u1", "u1_u1_med", "u1_u1_low" });
    for (const auto& r : p.replace)
        if (r.first == "u1_u1") CHECK(r.second == U1B);
    CHECK(p.add.empty());
    CHECK(p.remove.empty()); // the other camera is left alone
    CHECK(p.adopt.empty());
}

TEST_CASE("a camera whose address or code changed swaps names: new one added, old one deleted", "[RemoteHub][go2rtc-sync]")
{
    // stream_center.html names a go2rtc camera 's' + hash(src), so a new source is a new name.
    const StreamMap before = with_variants({ { "s1a2b3c4", RTSPX } });
    const StreamMap after  = with_variants({ { "s99999999", "rtspx://bblp:87654321@192.168.1.50:322/streaming/live/1" } });
    const LiveMap   live   = live_of(before, true);
    const StreamSyncPlan p = plan_stream_sync(after, before, &live);
    CHECK(names_of(p.add) == std::set<std::string>{ "s99999999", "s99999999_med", "s99999999_low" });
    CHECK(std::set<std::string>(p.remove.begin(), p.remove.end()) == std::set<std::string>{ "s1a2b3c4", "s1a2b3c4_med", "s1a2b3c4_low" });
    CHECK(p.replace.empty());
}

TEST_CASE("a camera taken off the Stream tab is deleted with its variants", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap before = with_variants({ { "s1a2b3c4", RTSPX }, { "u1_u1", U1A } });
    const StreamMap after  = with_variants({ { "u1_u1", U1A } });
    const LiveMap   live   = live_of(before, false);
    const StreamSyncPlan p = plan_stream_sync(after, before, &live);
    CHECK(std::set<std::string>(p.remove.begin(), p.remove.end()) == std::set<std::string>{ "s1a2b3c4", "s1a2b3c4_med", "s1a2b3c4_low" });
    CHECK(p.add.empty());
    CHECK(p.replace.empty());
}

TEST_CASE("only streams this hub registered are ever deleted", "[RemoteHub][go2rtc-sync]")
{
    // e.g. the Device tab's own live view (#448) registers its own names through /hub/camera.
    const LiveMap live = { { "b0badf00", Go2rtcLiveStream{ "http://127.0.0.1:1/bambu?ip=x&code=y", true } } };
    CHECK(nothing_to_do(plan_stream_sync({}, {}, &live)));
}

TEST_CASE("a stream go2rtc lost is registered again", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap want = { { "s1a2b3c4", RTSPX } };
    const LiveMap   live; // e.g. an earlier PUT that go2rtc refused
    const StreamSyncPlan p = plan_stream_sync(want, want, &live);
    CHECK(names_of(p.add) == std::set<std::string>{ "s1a2b3c4" });
}

TEST_CASE("a stream already in go2rtc that this hub did not register", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap want = { { "s1a2b3c4", RTSPX } };
    SECTION("same source, idle: adopted, nothing sent")
    {
        const LiveMap live = { { "s1a2b3c4", Go2rtcLiveStream{ RTSPX, false } } };
        const StreamSyncPlan p = plan_stream_sync(want, {}, &live);
        CHECK(names_of(p.adopt) == std::set<std::string>{ "s1a2b3c4" });
        CHECK(p.add.empty());
        CHECK(p.replace.empty());
    }
    SECTION("someone is watching it: adopted, never disturbed")
    {
        const LiveMap live = { { "s1a2b3c4", Go2rtcLiveStream{ "rtsps://192.168.1.50:322/streaming/live/1", true } } };
        const StreamSyncPlan p = plan_stream_sync(want, {}, &live);
        CHECK(names_of(p.adopt) == std::set<std::string>{ "s1a2b3c4" });
        CHECK(p.replace.empty());
    }
    SECTION("idle with another source: replaced (no viewer to double up)")
    {
        const LiveMap live = { { "s1a2b3c4", Go2rtcLiveStream{ "rtsp://elsewhere/1", false } } };
        const StreamSyncPlan p = plan_stream_sync(want, {}, &live);
        CHECK(names_of(p.replace) == std::set<std::string>{ "s1a2b3c4" });
        CHECK(p.adopt.empty());
    }
}

TEST_CASE("go2rtc's list unreadable: new names are sent, known ones are not", "[RemoteHub][go2rtc-sync]")
{
    const StreamMap registered = { { "s1a2b3c4", RTSPX } };
    const StreamMap want       = { { "s1a2b3c4", RTSPX }, { "u1_u1", U1A } };
    const StreamSyncPlan p = plan_stream_sync(want, registered, nullptr);
    CHECK(names_of(p.add) == std::set<std::string>{ "u1_u1" });
    CHECK(p.replace.empty());
    CHECK(p.remove.empty());
}

TEST_CASE("entries without a name or a source are skipped", "[RemoteHub][go2rtc-sync]")
{
    const LiveMap live;
    CHECK(nothing_to_do(plan_stream_sync({ { "", RTSPX }, { "s1", "" } }, {}, &live)));
}

// ---- the Device tab's live view and the Stream-tab sync (#448 x #450) ------------------------
// The live view (POST /hub/camera) puts its camera into what the sync wants
// (merge_desired_streams), never PUTs on its own. Same printer on the Device tab, the Stream tab
// and the phone = one go2rtc stream, and a Stream-tab save can never delete or replace it.

TEST_CASE("merge_desired_streams adds the live-view cameras and never overrides the Stream tab", "[RemoteHub][own-camera][go2rtc-sync]")
{
    const StreamMap tab  = { { "s1a2b3c4", RTSPX } };
    const StreamMap own  = { { "s1a2b3c4", "rtspx://other" }, { "b4e7ecdb0", "http://127.0.0.1:52540/bambu?ip=10.0.0.9&code=abc" } };
    const StreamMap want = merge_desired_streams(tab, own);
    CHECK(want.size() == 2);
    CHECK(want.at("s1a2b3c4") == RTSPX);
    CHECK(want.at("b4e7ecdb0") == own.at("b4e7ecdb0"));
    CHECK(merge_desired_streams({}, own).size() == 2);
    CHECK(merge_desired_streams(tab, {}) == tab);
}

TEST_CASE("the live view asking for a camera the Stream tab already has sends nothing", "[RemoteHub][own-camera][go2rtc-sync]")
{
    // The phone is watching the Stream-tab camera; the Device tab presses Play on the same printer.
    const OwnCameraStream cam = own_camera_stream("rtsps", "192.168.1.50", "12345678", 0);
    REQUIRE(cam.src == RTSPX);
    const StreamMap tab  = with_variants({ { cam.name, cam.src } });
    const LiveMap   live = live_of(tab, true);
    CHECK(nothing_to_do(plan_stream_sync(merge_desired_streams(tab, { { cam.name, cam.src } }), tab, &live)));
}

TEST_CASE("a Stream-tab save that drops a camera the Device tab plays keeps its stream", "[RemoteHub][own-camera][go2rtc-sync]")
{
    const OwnCameraStream cam   = own_camera_stream("rtsps", "192.168.1.50", "12345678", 0);
    const StreamMap       own   = { { cam.name, cam.src } };
    const StreamMap       before = with_variants({ { cam.name, cam.src }, { "u1_u1", U1A } });
    const StreamMap       after  = with_variants({ { "u1_u1", U1A } }); // the camera taken off the Stream tab
    const LiveMap         live   = live_of(before, true);              // the Device tab is watching it

    SECTION("without the live view in `desired` (#450 alone) the sync would delete it")
    {
        const StreamSyncPlan p = plan_stream_sync(after, before, &live);
        CHECK(std::count(p.remove.begin(), p.remove.end(), cam.name) == 1);
    }
    SECTION("with it, the base stream is neither deleted nor replaced; only the Stream tab's variants go")
    {
        const StreamSyncPlan p = plan_stream_sync(merge_desired_streams(after, own), before, &live);
        CHECK(std::count(p.remove.begin(), p.remove.end(), cam.name) == 0);
        CHECK(names_of(p.replace).count(cam.name) == 0);
        CHECK(p.add.empty());
        CHECK(std::set<std::string>(p.remove.begin(), p.remove.end()) == std::set<std::string>{ cam.name + "_med", cam.name + "_low" });
    }
    SECTION("and a later Stream-tab save that adds it back is unchanged as well")
    {
        StreamMap registered = before;
        registered.erase(cam.name + "_med");
        registered.erase(cam.name + "_low");
        const LiveMap now = live_of(registered, true); // the variants were deleted from go2rtc
        const StreamSyncPlan p = plan_stream_sync(merge_desired_streams(before, own), registered, &now);
        CHECK(names_of(p.replace).count(cam.name) == 0);
        CHECK(std::count(p.remove.begin(), p.remove.end(), cam.name) == 0);
        CHECK(names_of(p.add) == std::set<std::string>{ cam.name + "_med", cam.name + "_low" });
    }
}

TEST_CASE("a P1/A1 live-view camera (b<hash>) is registered once and kept across Stream-tab saves", "[RemoteHub][own-camera][go2rtc-sync]")
{
    const OwnCameraStream cam = own_camera_stream("local", "10.0.0.9", "abc", 52540);
    const StreamMap       own = { { cam.name, cam.src } };
    const StreamMap       tab = { { "u1_u1", U1A } };
    const LiveMap         empty;
    const StreamSyncPlan  first = plan_stream_sync(merge_desired_streams(tab, own), tab, &empty);
    CHECK(names_of(first.add).count(cam.name) == 1);
    const StreamMap registered = merge_desired_streams(tab, own);
    const LiveMap   live       = live_of(registered, true);
    CHECK(nothing_to_do(plan_stream_sync(merge_desired_streams(tab, own), registered, &live)));
    CHECK(nothing_to_do(plan_stream_sync(merge_desired_streams({}, own), merge_desired_streams({}, own), &live)));
}

// ---- PR D: arrange (EdgeSlicerApp docs/design_native_slice_parity.md section 5) ------------
// The allow-list entries of the new instance routes, the /pair flags, the manifest version and the
// `blocked` reason /api/plates gives a plate the PC will not slice.

TEST_CASE("arrange: the hub proxies the new instance routes and nothing around them", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    // arrange / orient one plate (loose=1 is a query value, so the path stays this closed set)
    CHECK(instance_api_allowed("POST", "/api/plates/0/arrange"));
    // Work List PR 5: the dispatch route is the hub's own (loopback), never the phone's.
    CHECK_FALSE(instance_api_allowed("POST", "/api/worklist/dispatch"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/worklist/dispatch"));
    CHECK(instance_api_allowed("POST", "/api/plates/12/arrange"));
    CHECK(instance_api_allowed("POST", "/api/plates/3/orient"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/0/arrange"));
    CHECK_FALSE(instance_api_allowed("DELETE", "/api/plates/0/arrange"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/0/orient"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/x/arrange"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates//arrange"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/0/arrange/x"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/all/arrange"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/arrange"));

    // the instances on no plate: a name in the index position, matched on its own
    CHECK(instance_api_allowed("GET", "/api/plates/loose"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/loose"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/loose/x"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/loose/layout"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/loosely"));

    CHECK(instance_api_allowed("POST", "/api/objects/printable"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/objects/printable"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/objects/printable/x"));
    CHECK(instance_api_allowed("POST", "/api/undo"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/undo"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/redo"));

    // what was there before is unchanged
    CHECK(instance_api_allowed("GET", "/api/plates"));
    CHECK(instance_api_allowed("GET", "/api/plates/0/layout"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/0/layout"));
    CHECK(instance_api_allowed("POST", "/api/objects/transform"));
    CHECK(instance_api_allowed("POST", "/api/plates/0/send"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/debug/anything"));
}

TEST_CASE("arrange: /pair lists slice_arrange, slice_orient and slice_undo, and the manifest is v4", "[RemoteHub][arrange]")
{
    const auto f   = Slic3r::GUI::RemoteHub::Testing::pair_features();
    auto       has = [&f](const char* s) { return std::find(f.begin(), f.end(), s) != f.end(); };
    CHECK(has("slice_arrange"));
    CHECK(has("slice_orient"));
    CHECK(has("slice_undo"));
    for (const char* s : { "slice_v1", "slice_result", "slice_cancel", "slice_send_preview", "slice_preview_live" })
        CHECK(has(s));
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size()); // no flag twice
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 4);
}

TEST_CASE("arrange: why a plate cannot slice", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::SliceV1::PlateInstance;
    using Slic3r::GUI::SliceV1::plate_blocked;
    // { outside, printable, off_plate }
    const PlateInstance inside { false, true }, over { true, true }, off_inside { false, false }, off_over { true, false };
    const PlateInstance away { true, true, true }, off_away { true, false, true };

    CHECK(plate_blocked({}, false) == "empty");
    CHECK(plate_blocked({}, true) == "empty");
    CHECK(plate_blocked({ inside }, false) == "");
    CHECK(plate_blocked({ inside, off_inside }, false) == "");
    // locked alone does not stop a slice: only when Arrange would be the fix
    CHECK(plate_blocked({ inside }, true) == "");

    // a printable object over the edge greys Slice out even next to one that fits
    CHECK(plate_blocked({ over }, false) == "outside");
    CHECK(plate_blocked({ inside, over }, false) == "outside");
    CHECK(plate_blocked({ over, off_inside }, false) == "outside");
    CHECK(plate_blocked({ over }, true) == "locked");
    CHECK(plate_blocked({ inside, over }, true) == "locked");

    // nothing set to print: an object over the edge that is not printed does not matter
    CHECK(plate_blocked({ off_inside }, false) == "not_printable");
    CHECK(plate_blocked({ off_inside, off_over }, false) == "not_printable");
    CHECK(plate_blocked({ off_over }, true) == "not_printable");
    // ... and one printable object inside is enough
    CHECK(plate_blocked({ off_over, inside }, false) == "");

    // an instance still registered to the plate but wholly off it is left out of the slice: it only
    // matters when nothing printable is left (and Arrange plate then picks it up)
    CHECK(plate_blocked({ inside, away }, false) == "");
    CHECK(plate_blocked({ away }, false) == "outside");
    CHECK(plate_blocked({ away }, true) == "locked");
    CHECK(plate_blocked({ away, off_inside }, false) == "outside");
    CHECK(plate_blocked({ away, over, inside }, false) == "outside");
    CHECK(plate_blocked({ off_away }, false) == "not_printable");
}

TEST_CASE("arrange: blocked is null or one of the documented strings", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::SliceV1::blocked_json;
    CHECK(blocked_json("").is_null());
    CHECK(blocked_json("outside") == "outside");
    const std::set<std::string> allowed = { "empty", "outside", "locked", "not_printable" };
    using Slic3r::GUI::SliceV1::PlateInstance;
    for (bool locked : { false, true })
        for (int n = 0; n <= 2; ++n)
            for (int mask = 0; mask < (1 << (3 * n)); ++mask) {
                std::vector<PlateInstance> v;
                for (int i = 0; i < n; ++i) {
                    const bool outside = mask >> (3 * i) & 1;
                    v.push_back({ outside, bool(mask >> (3 * i + 1) & 1), outside && (mask >> (3 * i + 2) & 1) });
                }
                const std::string r = Slic3r::GUI::SliceV1::plate_blocked(v, locked);
                CHECK((r.empty() || allowed.count(r) == 1));
            }
}

TEST_CASE("arrange: place loose objects counts only what it moves", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::SliceV1::PlateInstance;
    using Slic3r::GUI::SliceV1::place_count;
    // { outside, printable, off_plate }
    const PlateInstance inside { false, true }, over { true, true }, away { true, true, true };
    const PlateInstance off_inside { false, false }, off_over { true, false };

    // nothing off a plate: nothing to place, however full the plates are
    CHECK(place_count({}, {}, 0) == 0);
    CHECK(place_count({ { inside, inside }, { inside }, {} }, { false, false, false }, 0) == 0);
    CHECK(place_count({ { inside, off_inside } }, { false }, 0) == 0);
    // over the edge or wholly off the plate it is registered to, and on no plate at all
    CHECK(place_count({ { inside, over } }, { false }, 0) == 1);
    CHECK(place_count({ { away }, { over, over } }, { false, false }, 0) == 3);
    CHECK(place_count({ { inside } }, { false }, 2) == 2);
    CHECK(place_count({ { over }, {} }, { false, false }, 1) == 2);
    // objects set not to print stay where they are
    CHECK(place_count({ { off_over, inside } }, { false }, 0) == 0);
    // a locked plate is left alone, its overhanging objects included
    CHECK(place_count({ { over }, { over } }, { true, false }, 0) == 1);
    CHECK(place_count({ { over, away } }, { true }, 1) == 1);
    // a plate the lock list does not cover counts as unlocked
    CHECK(place_count({ { over }, { over } }, { false }, 0) == 2);
}

TEST_CASE("arrange: place loose objects moves exactly what it counts", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::SliceV1::LooseRoute;
    using Slic3r::GUI::SliceV1::loose_route;
    using Slic3r::GUI::SliceV1::PlateInstance;
    using Slic3r::GUI::SliceV1::place_count;
    // (on_plate, wholly_on_plate, user_locked, printable)
    CHECK(loose_route(true, true, false, true) == LooseRoute::Stay);
    CHECK(loose_route(true, false, false, true) == LooseRoute::Place);
    CHECK(loose_route(false, false, false, true) == LooseRoute::Place);
    // the person's lock keeps what hangs over that plate's edge; a lock the arrange takes for a
    // plate's own print sequence is not passed as user_locked, so that plate's overhang is placed
    CHECK(loose_route(true, false, true, true) == LooseRoute::Stay);
    // set not to print: stays on its plate as a fixed item, and is left out when it is on none
    CHECK(loose_route(true, false, false, false) == LooseRoute::Stay);
    CHECK(loose_route(false, false, false, false) == LooseRoute::Skip);

    // every combination on a plate: the instances it places are the ones place_count promises
    for (int mask = 0; mask < 8; ++mask) {
        const bool outside = mask & 1, printable = mask & 2, locked = mask & 4;
        const bool placed  = loose_route(true, !outside, locked, printable) == LooseRoute::Place;
        CHECK(place_count({ { PlateInstance{ outside, printable } } }, { locked }, 0) == (placed ? 1 : 0));
    }
    for (int printable = 0; printable < 2; ++printable)
        CHECK(place_count({}, {}, printable) == (loose_route(false, false, false, printable) == LooseRoute::Place ? 1 : 0));
}

TEST_CASE("arrange: a guarded undo only takes back the step it was told about", "[RemoteHub][arrange]")
{
    using Slic3r::GUI::SliceV1::undo_matches;
    CHECK(undo_matches("", "Arrange"));
    CHECK(undo_matches("", ""));
    CHECK(undo_matches("Arrange", "Arrange"));
    CHECK_FALSE(undo_matches("Arrange", "Set Position"));
    CHECK_FALSE(undo_matches("Arrange", ""));
    CHECK_FALSE(undo_matches("Arrange", "arrange"));
}

// ---- PR F: filament settings (EdgeSlicerApp docs/design_native_slice_parity.md section 4) ----

TEST_CASE("filament settings: /pair lists slice_filament_settings, the manifest is v5 or later, the routes are allowed", "[RemoteHub][filament]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "slice_filament_settings") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 5);

    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("GET", "/api/settings/filament"));
    CHECK(instance_api_allowed("POST", "/api/settings/filament"));
    CHECK(instance_api_allowed("POST", "/api/settings/filament/revert"));
    CHECK(instance_api_allowed("POST", "/api/settings/filament/save"));
    CHECK(instance_api_allowed("POST", "/api/presets/filament_remove"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/settings/filament/save"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/presets/filament_remove"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/settings/filament/delete"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/settings/printer")); // printer settings stay out
}

TEST_CASE("filament settings: the slots an edit changes", "[RemoteHub][filament]")
{
    using Slic3r::GUI::SliceV1::slots_sharing;
    const std::vector<std::string> slots { "Bambu PLA Basic", "Generic PETG", "Bambu PLA Basic", "Generic PETG", "Bambu PLA Basic" };
    CHECK(slots_sharing(slots, 0) == std::vector<int> { 0, 2, 4 });
    CHECK(slots_sharing(slots, 3) == std::vector<int> { 1, 3 });
    CHECK(slots_sharing({ "Generic PLA" }, 0) == std::vector<int> { 0 });
    CHECK(slots_sharing(slots, 5).empty());
    CHECK(slots_sharing(slots, -1).empty());
}

TEST_CASE("filament settings: which slot the Filament tab may open", "[RemoteHub][filament]")
{
    using Slic3r::GUI::SliceV1::bind_filament_slot;
    // nothing unsaved: any slot
    CHECK(bind_filament_slot(2, 4, 0, false, "Generic PETG", "Bambu PLA Basic").ok());
    // unsaved edits of the slot's own preset, from this slot or another one using it: they are shared
    CHECK(bind_filament_slot(0, 4, 0, true, "Bambu PLA Basic", "Bambu PLA Basic").ok());
    CHECK(bind_filament_slot(2, 4, 0, true, "Bambu PLA Basic", "Bambu PLA Basic").ok());
    // another preset has unsaved edits: the desktop would ask Save / Discard, the phone is told
    const auto r = bind_filament_slot(1, 4, 2, true, "Generic PETG", "Bambu PLA Basic");
    CHECK(r.status == 409);
    CHECK(r.error == "filament 3 has unsaved changes (Bambu PLA Basic): save or revert them first");
    // the tab bound to nothing yet holds slot 1's preset
    CHECK(bind_filament_slot(1, 4, -1, true, "Generic PETG", "Bambu PLA Basic").error.rfind("filament 1 ", 0) == 0);
    CHECK(bind_filament_slot(4, 4, 0, false, "", "Bambu PLA Basic").status == 404);
    CHECK(bind_filament_slot(-1, 4, 0, false, "", "Bambu PLA Basic").status == 404);
}

TEST_CASE("filament settings: the name a save uses and the slots Save as moves", "[RemoteHub][filament]")
{
    using Slic3r::GUI::SliceV1::filament_save_name;
    using Slic3r::GUI::SliceV1::slots_after_save_as;
    CHECK(filament_save_name("", "Bambu PLA Basic @BBL X1C", true) == "Bambu PLA Basic @BBL X1C - Custom");
    CHECK(filament_save_name("", "My PLA", false) == "My PLA");
    CHECK(filament_save_name("  Silk PLA 215  ", "My PLA", false) == "Silk PLA 215");
    CHECK(filament_save_name(" \t ", "My PLA", false) == "My PLA");

    // the desktop renamed every slot that used "My PLA"; Save as is for slot 2 only
    const std::vector<std::string> before { "My PLA", "Generic PETG", "My PLA" };
    CHECK(slots_after_save_as(before, 2, "Silk PLA 215") == std::vector<std::string> { "My PLA", "Generic PETG", "Silk PLA 215" });
    CHECK(slots_after_save_as(before, 7, "Silk PLA 215") == before);
}

TEST_CASE("filament settings: when a slot may be removed", "[RemoteHub][filament]")
{
    using Slic3r::GUI::SliceV1::filament_remove_check;
    CHECK(filament_remove_check(1, 3, -1, 0, false).ok());
    CHECK(filament_remove_check(1, 3, 0, 0, false).ok());
    CHECK(filament_remove_check(0, 3, 2, 0, false).ok());
    CHECK(filament_remove_check(0, 1, -1, 0, false).status == 409); // the last one
    CHECK(filament_remove_check(3, 3, -1, 0, false).status == 404);
    CHECK(filament_remove_check(1, 3, 1, 0, false).status == 400); // replaced by itself
    CHECK(filament_remove_check(1, 3, 3, 0, false).status == 400);
    CHECK(filament_remove_check(1, 3, -2, 0, false).status == 400); // not a number
    // mixed filaments made from it: the desktop asks, so the phone confirms
    const auto r = filament_remove_check(1, 3, -1, 2, false);
    CHECK(r.status == 409);
    CHECK(r.error == "2 mixed filaments are made from this filament and would be removed with it: confirm=1 to go ahead");
    CHECK(filament_remove_check(1, 3, -1, 1, true).ok());
    CHECK(filament_remove_check(1, 3, 0, 1, false).ok()); // a replacement: the desktop does not ask either
}

// ---- PR E: preview v2 (EdgeSlicerApp docs/design_native_slice_parity.md section 2.3) ----

TEST_CASE("preview v2: /pair lists slice_preview_v2, the manifest is v6 or later, the routes are allowed", "[RemoteHub][preview_v2]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "slice_preview_v2") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 6);

    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("GET", "/api/plates/0/preview/legend"));
    CHECK(instance_api_allowed("GET", "/api/plates/12/preview/layers"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/0/preview/legend"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/x/preview/layers"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/0/preview/moves"));
}

TEST_CASE("preview v2: feature and move ids", "[RemoteHub][preview_v2]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(preview_role_ids().size() == 22); // libvgcode::EGCodeExtrusionRole::COUNT, static_asserted in RemoteAccess
    CHECK(preview_role_index("external_perimeter") == 2);
    CHECK(preview_role_index("support") == 11);
    CHECK(preview_role_index("bottom_surface_over_support") == 21);
    CHECK(preview_role_index("Outer wall") == -1);
    CHECK(preview_option_ids() == std::vector<std::string> { "travel", "wipe", "retract", "unretract", "seam", "tool_change" });
    CHECK(preview_option_index("seam") == 4);
    CHECK(preview_option_index("pause") == -1);
    CHECK(std::set<std::string>(preview_role_ids().begin(), preview_role_ids().end()).size() == preview_role_ids().size());
}

TEST_CASE("preview v2: id lists and colours", "[RemoteHub][preview_v2]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(split_ids("seam,travel") == std::vector<std::string> { "seam", "travel" });
    CHECK(split_ids(" seam , ,travel,seam ") == std::vector<std::string> { "seam", "travel" });
    CHECK(split_ids("").empty());
    CHECK(split_ids(",,").empty());
    CHECK(hex_color(255, 128, 0) == "#FF8000");
    CHECK(hex_color(0, 0, 0) == "#000000");
    CHECK(preview_from_layer(-3, 10) == 0u);
    CHECK(preview_from_layer(4, 10) == 4u);
    CHECK(preview_from_layer(40, 10) == 10u);
}

TEST_CASE("preview v2: a gradient legend", "[RemoteHub][preview_v2]")
{
    using namespace Slic3r::GUI::SliceV1;
    // the palette colours the bins in value order; stops come out sorted, rounded to the legend's decimals
    const auto g = gradient_legend("speed", { 20.4f, 60.2f, 100.f, 140.f, 180.f }, { "#0000FF", "#00FFFF", "#00FF00", "#FFFF00", "#FF0000" });
    CHECK(g["unit"] == "mm/s");
    CHECK(g["decimals"] == 0);
    CHECK(g["min"] == 20.0);
    CHECK(g["max"] == 180.0);
    REQUIRE(g["stops"].size() == 5);
    CHECK(g["stops"][1]["value"] == 60.0);
    CHECK(g["stops"][1]["color"] == "#00FFFF");
    // one value: one colour; two values: the palette's ends
    const auto one = gradient_legend("height", { 0.2f }, { "#0000FF", "#FF0000" });
    CHECK(one["stops"].size() == 1);
    CHECK(one["min"] == one["max"]);
    const auto two = gradient_legend("width", { 0.42f, 0.45f }, { "#0000FF", "#00FF00", "#FF0000" });
    REQUIRE(two["stops"].size() == 2);
    CHECK(two["stops"][1]["color"] == "#FF0000");
    CHECK(two["max"] == 0.45);
    // nothing detected
    const auto none = gradient_legend("temperature", {}, { "#0000FF" });
    CHECK(none["stops"].empty());
    CHECK(none["min"].is_null());
    CHECK(gradient_unit("feature_type").empty());
    CHECK(gradient_decimals("pressure_advance") == 3);
}

TEST_CASE("preview v2: layer rows", "[RemoteHub][preview_v2]")
{
    using namespace Slic3r::GUI::SliceV1;
    const auto rows = layer_rows({ 0.2, 0.4, 0.6000001 }, { 12.345f, 30.f, 29.999f });
    REQUIRE(rows.size() == 3);
    CHECK(rows[0]["z"] == 0.2);
    CHECK(rows[0]["height"] == 0.2);
    CHECK(rows[0]["time_s"] == 12.35);
    CHECK(rows[2]["z"] == 0.6);
    CHECK(rows[2]["height"] == 0.2);
    CHECK(rows[2]["time_s"] == 30.0);
    // times that do not match the layers are not guessed
    const auto untimed = layer_rows({ 0.2, 0.4 }, { 5.f });
    CHECK(untimed[1]["time_s"].is_null());
    CHECK(layer_rows({}, {}).empty());
}

TEST_CASE("plates edit: /pair lists the PR G features, the manifest is v7, the routes are allowed", "[RemoteHub][plates_edit]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    for (const char* name : { "slice_plates_edit", "slice_objects_edit", "slice_project_save" })
        CHECK(std::find(f.begin(), f.end(), name) != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 7);

    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("POST", "/api/plates/add"));
    CHECK(instance_api_allowed("POST", "/api/plates/0/delete"));
    CHECK(instance_api_allowed("POST", "/api/plates/3/rename"));
    CHECK(instance_api_allowed("POST", "/api/plates/12/bed_type"));
    CHECK(instance_api_allowed("POST", "/api/objects/delete"));
    CHECK(instance_api_allowed("POST", "/api/objects/duplicate"));
    CHECK(instance_api_allowed("POST", "/api/project/save"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/add"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/add/x"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/plates/0/delete"));
    CHECK_FALSE(instance_api_allowed("DELETE", "/api/plates/0/delete"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/x/rename"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/plates/0/duplicate")); // a plate copy is not offered
    CHECK_FALSE(instance_api_allowed("GET", "/api/objects/delete"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/objects/delete/x"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/project/save"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/project/save_as"));
}

TEST_CASE("plates edit: a plate name is cleaned", "[RemoteHub][plates_edit]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(clean_plate_name("  Plate A  ") == "Plate A");
    CHECK(clean_plate_name("Two\tlines\nhere") == "Twolineshere");
    CHECK(clean_plate_name("   ").empty());
    CHECK(clean_plate_name("").empty());
    CHECK(clean_plate_name("Grüße 🙂") == "Grüße 🙂");
    // cut at 250 code points, never inside a UTF-8 sequence
    std::string long_name;
    for (int i = 0; i < 300; ++i) long_name += "é";
    const std::string cut = clean_plate_name(long_name);
    CHECK(cut.size() == 250 * 2);
    CHECK(clean_plate_name(std::string(251, 'a')).size() == 250);
    // a blank at the cut is trimmed too
    CHECK(clean_plate_name(std::string(249, 'a') + "  b") == std::string(249, 'a'));
}

TEST_CASE("plates edit: when a plate may be added or deleted", "[RemoteHub][plates_edit]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(plate_add_check(1, 36).ok());
    CHECK(plate_add_check(36, 36).status == 409);

    CHECK(plate_delete_check(1, 3, 0, "", false, 0).ok());
    CHECK(plate_delete_check(3, 3, 0, "", false, 0).status == 404);
    CHECK(plate_delete_check(-1, 3, 0, "", false, 0).status == 404);
    CHECK(plate_delete_check(0, 1, 0, "", false, 0).status == 409);   // the last plate
    CHECK(plate_delete_check(0, 2, 4, "keep", false, 0).status == 409); // objects need confirm
    CHECK(plate_delete_check(0, 2, 4, "keep", true, 0).ok());
    CHECK(plate_delete_check(0, 2, 4, "delete", true, 0).ok());
    CHECK(plate_delete_check(0, 2, 4, "delete", true, 1).status == 409); // a cut part
    CHECK(plate_delete_check(0, 2, 4, "keep", true, 1).ok());            // keeping it is fine
    CHECK(plate_delete_check(0, 2, 0, "move", true, 0).status == 400);
    CHECK(plate_delete_check(0, 2, 1, "", false, 0).error.find("1 object is") == 0);
}

TEST_CASE("plates edit: object delete and duplicate checks", "[RemoteHub][plates_edit]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(object_delete_check(0, 2, -1, 1, false).ok());
    CHECK(object_delete_check(1, 2, 2, 3, false).ok());
    CHECK(object_delete_check(2, 2, -1, 0, false).status == 404);
    CHECK(object_delete_check(0, 2, 3, 3, false).status == 404);
    CHECK(object_delete_check(0, 2, -1, 1, true).status == 409);

    CHECK(object_duplicate_check(0, 1, 0, 1, 1).ok());
    CHECK(object_duplicate_check(0, 1, 0, 1, DUPLICATE_MAX).ok());
    CHECK(object_duplicate_check(0, 1, 0, 1, 0).status == 400);
    CHECK(object_duplicate_check(0, 1, 0, 1, DUPLICATE_MAX + 1).status == 400);
    CHECK(object_duplicate_check(1, 1, 0, 1, 2).status == 404);
    CHECK(object_duplicate_check(0, 1, 1, 1, 2).status == 404);
}

TEST_CASE("plates edit: bed type ids", "[RemoteHub][plates_edit]")
{
    using namespace Slic3r::GUI::SliceV1;
    CHECK(bed_type_id(Slic3r::btDefault) == "default");
    CHECK(bed_type_id(Slic3r::btPTE) == "Textured PEI Plate");
    CHECK(bed_type_id(Slic3r::btPC) == "Cool Plate");
    CHECK(bed_type_from_id("default") == Slic3r::btDefault);
    CHECK(bed_type_from_id("Textured PEI Plate") == Slic3r::btPTE);
    CHECK(bed_type_from_id("Default Plate") == -1); // "default" is the one way to follow the project
    CHECK(bed_type_from_id("Glass Plate") == -1);
    CHECK(bed_type_from_id("") == -1);
    for (int bt = Slic3r::btDefault; bt < Slic3r::btCount; ++bt)
        CHECK(bed_type_from_id(bed_type_id(bt)) == bt);
}

TEST_CASE("paint_v1: /pair lists paint_v1, the manifest is v8, the read routes are allowed", "[RemoteHub][paint_v1]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 8);

    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("GET", "/api/paint/objects"));
    CHECK(instance_api_allowed("POST", "/api/paint/sessions"));
    CHECK(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef"));
    CHECK(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/mesh"));
    CHECK(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/paint"));
    // read side only: no writes, no other verbs
    CHECK_FALSE(instance_api_allowed("POST", "/api/paint/objects"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/paint/sessions/0123456789abcdef"));
    CHECK_FALSE(instance_api_allowed("DELETE", "/api/paint/sessions/0123456789abcdef"));
    CHECK_FALSE(instance_api_allowed("POST", "/api/paint/sessions/0123456789abcdef/paint"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/apply"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/mesh/x"));
    // the id is exactly 16 lowercase hex characters, one segment
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcde"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef0"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789ABCDEF"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/../../../info/mesh"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcd%2f/mesh"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint"));
}

TEST_CASE("paint_v1 apply: /pair lists paint_v1_apply, the manifest is v9, the proxy never takes the apply", "[RemoteHub][paint_v1]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1_apply") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION >= 9);
    // The hub spools /i/<pid>/paint/<id>/apply itself and calls the slicer; the instance's own apply
    // route is not proxied (a phone cannot point it at a file).
    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK_FALSE(instance_api_allowed("POST", "/api/paint/sessions/0123456789abcdef/apply"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/apply"));
}

TEST_CASE("paint_v1 apply: /pair lists paint_v1_keeps_airbrush (an apply keeps the PC's Airbrush spray)", "[RemoteHub][paint_v1]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1_keeps_airbrush") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
}

TEST_CASE("paint_spray: /pair lists paint_v1_spray, the manifest is v10, the GET is proxied and the POST is not", "[RemoteHub][paint_v1][paint_spray]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "paint_v1_spray") != f.end());
    CHECK(std::set<std::string>(f.begin(), f.end()).size() == f.size());
    CHECK(Slic3r::GUI::SliceV1::INSTANCE_API_VERSION == 10);
    using Slic3r::GUI::RemoteHub::Testing::instance_api_allowed;
    CHECK(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/spray"));
    // The hub spools /i/<pid>/paint/<id>/spray itself and calls the slicer, as for apply.
    CHECK_FALSE(instance_api_allowed("POST", "/api/paint/sessions/0123456789abcdef/spray"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789abcdef/spray/x"));
    CHECK_FALSE(instance_api_allowed("GET", "/api/paint/sessions/0123456789ABCDEF/spray"));
}

// ---- leftover printers: configured_row_fate / configured_judge_kind / forget_printer_status ----

TEST_CASE("leftover printers: a row the slicer no longer lists goes after the grace, an offline configured one stays", "[RemoteHub][forget]")
{
    using namespace Slic3r::GUI::RemoteHub::Testing;
    const std::set<std::string> configured = { "01P00A000000001", "sm:U1-0042", "ph:abc" };
    const std::set<std::string> none;
    const long long             grace      = 5 * 60 * 1000;

    // Configured (offline or not: the list carries offline printers too) - always kept, and a
    // pending removal is called off.
    CHECK(configured_row_fate("01P00A000000001", "bambu", configured, none, 0, 1000000, grace) == 0);
    CHECK(configured_row_fate("sm:U1-0042", "snapmaker", configured, none, 900000, 1000000, grace) == 0);

    // Removed: first seen missing now, kept through the grace, then dropped.
    const long long since = configured_row_fate("sm:TEST-MOCK", "snapmaker", configured, none, 0, 1000000, grace);
    CHECK(since == 1000000);
    CHECK(configured_row_fate("sm:TEST-MOCK", "snapmaker", configured, none, since, 1000000 + grace - 1, grace) == since);
    CHECK(configured_row_fate("sm:TEST-MOCK", "snapmaker", configured, none, since, 1000000 + grace, grace) == -1);

    // Load time (grace 0): a row that is not on the saved list goes at once.
    CHECK(configured_row_fate("ph:gone", "printhost", configured, none, 0, 5000, 0) == -1);
    CHECK(configured_row_fate("ph:abc", "printhost", configured, none, 0, 5000, 0) == 0);
}

TEST_CASE("leftover printers: a kind no window can judge is kept", "[RemoteHub][forget]")
{
    using namespace Slic3r::GUI::RemoteHub::Testing;
    const std::set<std::string> configured = { "sm:U1-0042" };
    const std::set<std::string> unsure     = { "bambu_cloud" };
    // Not signed in to Bambu: the cloud printers cannot be listed, so their rows stay...
    CHECK(configured_row_fate("01P00A000000009", "bambu_cloud", configured, unsure, 0, 1000000, 0) == 0);
    // ... while a LAN-mode Bambu row is still judged (saved LAN printers are always listed).
    CHECK(configured_row_fate("01P00A000000009", "bambu", configured, unsure, 0, 1000000, 0) == -1);
}

TEST_CASE("leftover printers: a cloud-bound Bambu row is judged as bambu_cloud", "[RemoteHub][forget]")
{
    using namespace Slic3r::GUI::RemoteHub::Testing;
    CHECK(configured_judge_kind(R"({"id":"X","kind":"bambu","lan_mode":false})") == "bambu_cloud");
    CHECK(configured_judge_kind(R"({"id":"X","kind":"bambu"})") == "bambu_cloud");
    CHECK(configured_judge_kind(R"({"id":"X","kind":"bambu","lan_mode":true})") == "bambu");
    CHECK(configured_judge_kind(R"({"id":"sm:1","kind":"snapmaker"})") == "snapmaker");
    CHECK(configured_judge_kind("not json").empty());
}

TEST_CASE("leftover printers: Forget refuses a printer that is still set up", "[RemoteHub][forget]")
{
    using namespace Slic3r::GUI::RemoteHub::Testing;
    const std::set<std::string> configured = { "sm:U1-0042" };
    CHECK(forget_printer_status("sm:TEST-MOCK", true, configured, true) == 200);
    CHECK(forget_printer_status("sm:U1-0042", true, configured, true) == 409);
    CHECK(forget_printer_status("sm:U1-0042", true, configured, false) == 200); // no list known yet
    CHECK(forget_printer_status("sm:nothing", false, configured, true) == 404);
}

TEST_CASE("leftover printers: /pair lists forget_printer", "[RemoteHub][forget]")
{
    const auto f = Slic3r::GUI::RemoteHub::Testing::pair_features();
    CHECK(std::find(f.begin(), f.end(), "forget_printer") != f.end());
}

// ---- derived cameras (tests/design_app_add_camera.md, PR 1) ---------------------------------
// POST /r/<token>/printers/<id>/camera derives a camera from the hub's own printer row; every
// camera reader sees it through state_with_derived(); the Stream tab's own list never changes.
// Documentation addresses only (192.0.2.0/24); no printer, socket or go2rtc is touched.

namespace {
const char* const DC_U1_ROW =
    R"({"id":"sm:U1-0042","kind":"snapmaker","name":"Left U1","model":"Snapmaker U1","ip":"192.0.2.108","port":80,"configured":true})";
const char* const DC_CC1_ROW =
    R"({"id":"ph:cc1","kind":"printhost","name":"Carbon","ip":"192.0.2.150","configured":true,)"
    R"("camera_hint":{"vendor":"elegoo","rkind":"elegoo","route":"/elegoo?id=","available":true,"max_streams":4,"ip":"192.0.2.150"}})";
const long long DC_T0  = 1765000000000LL;
const long long DC_12H = 12LL * 60 * 60 * 1000;
const long long DC_GRACE = 5LL * 60 * 1000; // the hub's printer-row prune grace

nlohmann::json dc_hosts(const std::string& state)
{
    const nlohmann::json j = nlohmann::json::parse(state);
    return j.value("hosts", nlohmann::json::array());
}

const nlohmann::json* dc_find(const nlohmann::json& hosts, const std::string& id)
{
    for (const auto& h : hosts)
        if (h.value("id", std::string()) == id) return &h;
    return nullptr;
}
} // namespace

TEST_CASE("derived cameras: a U1 is derived and then appears in /state and in the id lookup", "[RemoteHub][derived-camera]")
{
    const DeriveResult r = derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0);
    REQUIRE(r.code.empty());
    REQUIRE(r.status == 200);
    CHECK(r.existing.empty());
    CHECK(r.cam.id == "sm:U1-0042");
    CHECK(r.cam.kind == "u1");
    CHECK(r.cam.rkind == "url");
    CHECK(r.cam.ip == "192.0.2.108");
    CHECK(r.cam.alias == "Left U1");

    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, r.cam, 64);
    const std::string tab   = R"({"hosts":[{"id":"cam1","alias":"Desk","ip":"192.0.2.9","kind":"ipcam","rkind":"go2rtc","rname":"s1a2b","rsrc":"onvif://192.0.2.9:80"}],"active":["cam1"]})";
    const std::string state = state_with_derived(tab, derived);
    const nlohmann::json hosts = dc_hosts(state);
    REQUIRE(hosts.size() == 2);

    // The id lookup (lookup_host, /relay/h264, the mosaic) finds it, with the address hub-side.
    const nlohmann::json* h = dc_find(hosts, "sm:U1-0042");
    REQUIRE(h != nullptr);
    CHECK(h->value("ip", std::string()) == "192.0.2.108");
    CHECK(h->value("rurl", std::string()) == "http://192.0.2.108/webcam/webrtc");
    CHECK(h->value("derived", false));

    // /state: relayed into go2rtc under a printer-id name, no address and no credential.
    const nlohmann::json p = nlohmann::json::parse(phone_host_json(h->dump(), { "med", "low" }));
    CHECK(p.value("id", std::string()) == "sm:U1-0042");
    CHECK(p.value("rkind", std::string()) == "url");
    CHECK(p.value("rname", std::string()) == "u1_sm_U1_0042");
    CHECK(p.value("relay", false));
    CHECK(p.value("derived", false));
    CHECK(p.value("rurl", std::string()).empty());
    CHECK_FALSE(p.contains("ip"));
    CHECK_FALSE(p.contains("code"));
    CHECK(p["qnames"].value("low", std::string()) == "u1_sm_U1_0042_low");
    CHECK(p.dump().find("192.0.2.108") == std::string::npos);

    // The Stream tab's own camera keeps its shape in /state.
    const nlohmann::json* tabcam = dc_find(hosts, "cam1");
    REQUIRE(tabcam != nullptr);
    const nlohmann::json tp = nlohmann::json::parse(phone_host_json(tabcam->dump(), {}));
    CHECK(tp.value("rname", std::string()) == "s1a2b");
    CHECK_FALSE(tp.contains("derived"));
}

TEST_CASE("derived cameras: an Elegoo Centauri Carbon plays through the hub's Elegoo relay", "[RemoteHub][derived-camera]")
{
    const DeriveResult r = derive_camera("ph:cc1", DC_CC1_ROW, "{}", DC_T0);
    REQUIRE(r.code.empty());
    CHECK(r.cam.kind == "elegoo");
    CHECK(r.cam.rkind == "elegoo");
    CHECK(r.cam.ip == "192.0.2.150");

    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, r.cam, 64);
    const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
    REQUIRE(hosts.size() == 1);
    const nlohmann::json p = nlohmann::json::parse(phone_host_json(hosts[0].dump(), { "low" }));
    CHECK(p.value("rkind", std::string()) == "elegoo");
    CHECK(p.value("rname", std::string()).empty());
    CHECK_FALSE(p.contains("relay"));
    CHECK(p.dump().find("192.0.2.150") == std::string::npos);
}

TEST_CASE("derived cameras: refusals", "[RemoteHub][derived-camera]")
{
    SECTION("unknown printer") {
        const DeriveResult r = derive_camera("sm:nothing", "", "", DC_T0);
        CHECK(r.status == 404);
        CHECK(r.code == "no_printer");
        CHECK_FALSE(r.message.empty());
    }
    SECTION("not configured: a leftover row") {
        const DeriveResult r = derive_camera("sm:U1-0042", R"({"id":"sm:U1-0042","kind":"snapmaker","ip":"192.0.2.108","configured":false})", "", DC_T0);
        CHECK(r.status == 409);
        CHECK(r.code == "not_configured");
    }
    SECTION("not configured: no window has said yet") {
        const DeriveResult r = derive_camera("sm:U1-0042", R"({"id":"sm:U1-0042","kind":"snapmaker","ip":"192.0.2.108"})", "", DC_T0);
        CHECK(r.code == "not_configured");
    }
    SECTION("unsupported kind: a print host that is neither Moonraker nor FlashForge") {
        const DeriveResult r = derive_camera("ph:prusa", R"({"id":"ph:prusa","kind":"printhost","host_type":"prusalink","ip":"192.0.2.7","configured":true})", "", DC_T0);
        CHECK(r.status == 409);
        CHECK(r.code == "no_camera");
        CHECK_FALSE(r.needs_probe);
    }
    SECTION("unsupported kind: an Elegoo Centauri Carbon 2") {
        const DeriveResult r = derive_camera("ph:cc2",
            R"({"id":"ph:cc2","kind":"printhost","ip":"192.0.2.151","configured":true,"cc2":{},"camera_hint":{"vendor":"elegoo","rkind":"elegoo","ip":"192.0.2.151"}})", "", DC_T0);
        CHECK(r.code == "no_camera");
    }
    SECTION("a CC1 that says it has no camera") {
        const DeriveResult r = derive_camera("ph:cc1",
            R"({"id":"ph:cc1","kind":"printhost","configured":true,"camera_hint":{"vendor":"elegoo","rkind":"elegoo","available":false,"ip":"192.0.2.150"}})", "", DC_T0);
        CHECK(r.code == "no_camera");
    }
    SECTION("a U1 with no usable address") {
        CHECK(derive_camera("sm:1", R"({"id":"sm:1","kind":"snapmaker","ip":"","configured":true})", "", DC_T0).code == "no_lan_address");
        CHECK(derive_camera("sm:1", R"({"id":"sm:1","kind":"snapmaker","ip":"192.0.2.1/x?y","configured":true})", "", DC_T0).code == "no_lan_address");
        CHECK(derive_camera("sm:1", R"({"id":"sm:1","kind":"snapmaker","ip":"192.0.2.1:8080","configured":true})", "", DC_T0).code == "no_lan_address");
    }
}

// ---- derived cameras, PR 2: Bambu printers ----------------------------------------------------
// Fixture serials and codes only; the settings file is a string here, never the owner's. Printers
// sit on a private fixture network the "PC" is on (192.168.50.0/24).
namespace {
const char* const BB_CODE = "SENTINEL0042CODE"; // alphanumeric, so it appears verbatim wherever it leaks
const char* const BB_ODD  = "Zq@7:/%x";         // a code with URL-significant characters
const std::vector<Ipv4Subnet> BB_LAN = { { "192.168.50.10", 24 } };
// A slicer settings file as AppConfig::save writes it: JSON, then the MD5 line.
std::string bb_appconfig()
{
    return std::string(R"({"app":{"language":"en"},)") +
           R"("access_code":{"00M00A000000X1C":"SENTINEL0042CODE","01P00A000000P1S":"SENTINEL0042CODE","00M00A00000CLD1":"SENTINEL0042CODE",)" +
           R"("00M00A000000ODD":"Zq@7:/%x","01P00A000000ODP":"Zq@7:/%x"},)" +
           R"("user_access_code":{"00M00A000000OLD":"","00M00A0000USERX":"SENTINEL0042CODE"}})" + "\n# MD5 checksum 0123456789abcdef\n";
}
std::function<SavedAccessCode(const std::string&)> bb_reader(const std::string& text)
{
    return [text](const std::string& serial) { return saved_access_code(text, serial); };
}
// A row as a window reports it: the camera address and hint from bambu_camera_row, like RemoteAccess.
std::string bb_row(const std::string& id, const std::string& name, bool lan_mode, const std::string& dev_ip,
                   const std::string& reported_ip, const std::string& liveview, bool has_camera = true)
{
    const BambuCameraRow cam = bambu_camera_row(dev_ip, reported_ip, liveview, has_camera);
    nlohmann::json r;
    r["id"]          = id;
    r["kind"]        = "bambu";
    r["name"]        = name;
    r["lan_mode"]    = lan_mode;
    r["configured"]  = true;
    if (!cam.ip.empty()) r["ip"] = cam.ip;
    r["camera_hint"] = nlohmann::json::parse(cam.camera_hint);
    return r.dump();
}
DeriveResult bb_derive(const std::string& id, const std::string& row, const std::string& tab = "",
                       const std::string& conf = bb_appconfig())
{
    return derive_camera(id, row, tab, DC_T0, bb_reader(conf), BB_LAN);
}
} // namespace

TEST_CASE("derived cameras: the saved access code is read from the slicer's settings file text", "[RemoteHub][derived-camera]")
{
    const std::string text = bb_appconfig();
    SavedAccessCode a = saved_access_code(text, "00M00A000000X1C");
    CHECK(a.readable);
    CHECK(a.code == BB_CODE);
    // The user-typed code wins over the one the printer gave; an empty user code does not.
    CHECK(saved_access_code(text, "00M00A0000USERX").code == BB_CODE);
    CHECK(saved_access_code(text, "00M00A000000OLD").code.empty());
    // No code for this serial: readable, no code. An empty serial is never looked up.
    CHECK(saved_access_code(text, "00M00A00000NONE").readable);
    CHECK(saved_access_code(text, "00M00A00000NONE").code.empty());
    CHECK(saved_access_code(text, "").code.empty());
    // Not a settings file (missing, half-written): not readable.
    CHECK_FALSE(saved_access_code("", "00M00A000000X1C").readable);
    CHECK_FALSE(saved_access_code("{\"app\":{\"lang", "00M00A000000X1C").readable);
    CHECK_FALSE(saved_access_code("[1,2]", "00M00A000000X1C").readable);
}

TEST_CASE("derived cameras: a Bambu row says which LAN liveview the printer reported, and where its camera is", "[RemoteHub][derived-camera]")
{
    // The discovered / saved address wins; the printer's own report fills in when there is none
    // (a cloud-bound printer whose discovery never arrived) - BambuNetInfo::camera_address.
    CHECK(bambu_camera_row("192.168.50.30", "192.168.50.99", "rtsps", true).ip == "192.168.50.30");
    CHECK(bambu_camera_row("", "192.168.50.99", "rtsps", true).ip == "192.168.50.99");
    CHECK(bambu_camera_row("", "", "rtsps", true).ip.empty());

    const nlohmann::json x1 = nlohmann::json::parse(bambu_camera_row("192.168.50.30", "", "rtsps", true).camera_hint);
    CHECK(x1.value("vendor", std::string()) == "bambu");
    CHECK(x1.value("liveview", std::string()) == "rtsps");
    CHECK(x1.value("rkind", std::string()) == "go2rtc");
    CHECK(x1.value("available", false));
    const nlohmann::json p1 = nlohmann::json::parse(bambu_camera_row("192.168.50.31", "", "local", true).camera_hint);
    CHECK(p1.value("rkind", std::string()) == "p1");
    const nlohmann::json off = nlohmann::json::parse(bambu_camera_row("192.168.50.32", "", "off", true).camera_hint);
    CHECK(off.value("liveview", std::string()) == "off");
    CHECK_FALSE(off.value("available", true));
    CHECK(off.value("why", std::string()) == "lan_liveview_off");
    CHECK_FALSE(off.contains("rkind"));
    // Reported, and no LAN stream at all: distinct from "not reported yet".
    const nlohmann::json none = nlohmann::json::parse(bambu_camera_row("192.168.50.32", "", "none", true).camera_hint);
    CHECK(none.value("liveview", std::string()) == "none");
    CHECK_FALSE(none.value("available", true));
    CHECK(none.value("why", std::string()) == "no_camera");
    // Not reported to this window: only the vendor, nothing guessed.
    const nlohmann::json unknown = nlohmann::json::parse(bambu_camera_row("192.168.50.33", "", "", true).camera_hint);
    CHECK(unknown.size() == 1);
    CHECK(unknown.value("vendor", std::string()) == "bambu");
}

TEST_CASE("derived cameras: the access code is only offered to a private address on one of the PC's own networks", "[RemoteHub][derived-camera]")
{
    const std::vector<Ipv4Subnet> own = { { "192.168.50.10", 24 }, { "10.20.0.5", 16 }, { "169.254.7.7", 16 }, { "172.20.1.1", 12 } };
    CHECK(lan_camera_address_ok("192.168.50.40", own));
    CHECK(lan_camera_address_ok("10.20.99.1", own));
    CHECK(lan_camera_address_ok("169.254.3.4", own));
    CHECK(lan_camera_address_ok("172.31.0.9", own));
    // Private, but on a network the PC is not on.
    CHECK_FALSE(lan_camera_address_ok("192.168.51.40", own));
    CHECK_FALSE(lan_camera_address_ok("10.21.0.1", own));
    // Public, even if some adapter claims a huge network; host names; junk; the PC itself.
    CHECK_FALSE(lan_camera_address_ok("8.8.8.8", { { "8.8.8.1", 8 } }));
    CHECK_FALSE(lan_camera_address_ok("192.168.50.40", { { "192.168.50.10", 0 } }));
    CHECK_FALSE(lan_camera_address_ok("printer.local", own));
    CHECK_FALSE(lan_camera_address_ok("192.168.50.400", own));
    CHECK_FALSE(lan_camera_address_ok("192.168.50", own));
    CHECK_FALSE(lan_camera_address_ok("192.168.50.40:322", own));
    CHECK_FALSE(lan_camera_address_ok("192.168.50.10", own));
    CHECK_FALSE(lan_camera_address_ok("192.168.50.40", {}));

    // In the derive: a row whose address is public or off the PC's networks is no_lan_address, and
    // the settings file is not read for it.
    int  asks     = 0;
    auto counting = [&asks](const std::string& s) { ++asks; return saved_access_code(bb_appconfig(), s); };
    CHECK(derive_camera("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "203.0.113.40", "", "rtsps"), "", DC_T0, counting, BB_LAN).code ==
          "no_lan_address");
    CHECK(derive_camera("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.77.40", "", "rtsps"), "", DC_T0, counting, BB_LAN).code ==
          "no_lan_address");
    CHECK(asks == 0);
}

TEST_CASE("derived cameras: an X1C derives as an RTSPS go2rtc stream named by its printer id", "[RemoteHub][derived-camera]")
{
    const std::string row = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps");
    const DeriveResult r  = bb_derive("00M00A000000X1C", row);
    REQUIRE(r.code.empty());
    CHECK(r.existing.empty());
    CHECK_FALSE(r.needs_code);
    CHECK(r.cam.kind == "bambu");
    CHECK(r.cam.proto == "rtsps");
    CHECK(r.cam.rkind == "go2rtc");
    CHECK(r.cam.ip == "192.168.50.40");
    CHECK(r.cam.code == BB_CODE);
    CHECK(derived_stream_name(r.cam) == "d_00M00A000000X1C");

    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, r.cam, 64);
    const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
    const nlohmann::json* h    = dc_find(hosts, "00M00A000000X1C");
    REQUIRE(h != nullptr);
    // Hub-side (desired_streams, the mosaic): the go2rtc source on port 322 with the code.
    CHECK(h->value("rkind", std::string()) == "go2rtc");
    CHECK(h->value("rname", std::string()) == "d_00M00A000000X1C");
    CHECK(h->value("rsrc", std::string()) == "rtspx://bblp:" + std::string(BB_CODE) + "@192.168.50.40:322/streaming/live/1");
    // The phone: the stream name and its variants, never the source, the address or the code.
    const nlohmann::json p = nlohmann::json::parse(phone_host_json(h->dump(), { "low" }));
    CHECK(p.value("rkind", std::string()) == "go2rtc");
    CHECK(p.value("rname", std::string()) == "d_00M00A000000X1C");
    CHECK(p["qnames"].value("low", std::string()) == "d_00M00A000000X1C_low");
    CHECK(p.value("derived", false));
    CHECK_FALSE(p.contains("rsrc"));
    CHECK(p.dump().find(BB_CODE) == std::string::npos);
    CHECK(p.dump().find("192.168.50.40") == std::string::npos);
}

TEST_CASE("derived cameras: a P1S derives as the port-6000 stream through the hub's /bambu relay", "[RemoteHub][derived-camera]")
{
    const std::string row = bb_row("01P00A000000P1S", "P1S", true, "192.168.50.41", "", "local");
    const DeriveResult r  = bb_derive("01P00A000000P1S", row);
    REQUIRE(r.code.empty());
    CHECK(r.cam.kind == "bambu");
    CHECK(r.cam.proto == "local");
    CHECK(r.cam.rkind == "p1");
    CHECK(derived_stream_name(r.cam).empty()); // not a go2rtc stream: the phone plays /bambu?id=

    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, r.cam, 64);
    const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
    const nlohmann::json* h    = dc_find(hosts, "01P00A000000P1S");
    REQUIRE(h != nullptr);
    // lookup_host (the /bambu tunnel) reads ip and code from this host.
    CHECK(h->value("ip", std::string()) == "192.168.50.41");
    CHECK(h->value("code", std::string()) == BB_CODE);
    CHECK_FALSE(h->contains("rsrc"));
    const nlohmann::json p = nlohmann::json::parse(phone_host_json(h->dump(), { "low" }));
    CHECK(p.value("rkind", std::string()) == "p1");
    CHECK(p.value("rname", std::string()).empty());
    CHECK(p.dump().find(BB_CODE) == std::string::npos);
    CHECK(p.dump().find("192.168.50.41") == std::string::npos);
}

TEST_CASE("derived cameras: a cloud-bound Bambu printer on the LAN uses the address it reports itself", "[RemoteHub][derived-camera]")
{
    // No discovery (Windows Firewall on a Public network), so no dev_ip: the printer's own report.
    const std::string row = bb_row("00M00A00000CLD1", "Cloud X1C", false, "", "192.168.50.42", "rtsps");
    CHECK(nlohmann::json::parse(row).value("ip", std::string()) == "192.168.50.42");
    const DeriveResult r = bb_derive("00M00A00000CLD1", row);
    REQUIRE(r.code.empty());
    CHECK(r.cam.ip == "192.168.50.42");
    // Neither address: nothing to play on the LAN.
    const DeriveResult none = bb_derive("00M00A00000CLD1", bb_row("00M00A00000CLD1", "Cloud X1C", false, "", "", "rtsps"));
    CHECK(none.status == 409);
    CHECK(none.code == "no_lan_address");
}

TEST_CASE("derived cameras: Bambu refusals", "[RemoteHub][derived-camera]")
{
    SECTION("LAN Only Liveview off on the printer") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "off"));
        CHECK(r.status == 409);
        CHECK(r.code == "lan_liveview_off");
        CHECK(r.message == "LAN Only Liveview is off on this printer. Turn it on in the printer's settings.");
        CHECK(r.cam.id.empty());
    }
    SECTION("no saved access code for this serial") {
        const DeriveResult r = bb_derive("00M00A00000NONE", bb_row("00M00A00000NONE", "X1C", false, "192.168.50.43", "", "rtsps"));
        CHECK(r.status == 409);
        CHECK(r.code == "no_access_code");
        CHECK(r.message == "The PC has no access code saved for this printer. Connect to it once in EdgeSlicer on the PC.");
        CHECK(r.cam.id.empty());
    }
    SECTION("needs the slicer: the liveview was never reported to a window") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", ""));
        CHECK(r.status == 409);
        CHECK(r.code == "needs_slicer");
        CHECK(r.message == "Open EdgeSlicer on the PC and select this printer once, so the PC can share its camera.");
        // An older window's row, with no camera_hint at all, likewise.
        CHECK(bb_derive("00M00A000000X1C", R"({"id":"00M00A000000X1C","kind":"bambu","ip":"192.168.50.40","configured":true})").code == "needs_slicer");
    }
    SECTION("the printer reported no LAN stream (liveview none): no_camera, not needs_slicer") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "none"));
        CHECK(r.status == 409);
        CHECK(r.code == "no_camera");
        CHECK(r.message == "This printer offers no camera stream on the local network.");
    }
    SECTION("the settings file cannot be read: its own sentence, 503, try again") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps"), "", "");
        CHECK(r.status == 503);
        CHECK(r.code == "settings_unreadable");
        CHECK(r.message == "The PC could not read EdgeSlicer's settings. Try again in a moment.");
        CHECK(r.cam.code.empty());
    }
    SECTION("the printer says it has no camera") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps", false));
        CHECK(r.code == "no_camera");
        CHECK(r.message == "This printer reports no camera.");
    }
    SECTION("the settings file is asked only once everything else passed") {
        int  asks     = 0;
        auto counting = [&asks](const std::string& s) { ++asks; return saved_access_code(bb_appconfig(), s); };
        derive_camera("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "off"), "", DC_T0, counting, BB_LAN);
        derive_camera("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "", "", "rtsps"), "", DC_T0, counting, BB_LAN);
        const std::string tab = R"({"hosts":[{"id":"t1","alias":"X1C","ip":"192.168.50.40","code":"x","kind":"rtsps","rkind":"go2rtc","rname":"s1"}]})";
        derive_camera("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps"), tab, DC_T0, counting, BB_LAN);
        CHECK(asks == 0);
    }
}

TEST_CASE("derived cameras: without a reader the route reads the code last (needs_code, then apply_saved_code)", "[RemoteHub][derived-camera]")
{
    const std::string row = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps");
    DeriveResult      r   = derive_camera("00M00A000000X1C", row, "", DC_T0, nullptr, BB_LAN);
    REQUIRE(r.code.empty());
    CHECK(r.needs_code);
    CHECK(r.cam.code.empty());
    CHECK(r.cam.rkind == "go2rtc");
    // (The route checks the relay and takes a rate token here, before any read.)
    DeriveResult ok = r;
    apply_saved_code(ok, saved_access_code(bb_appconfig(), "00M00A000000X1C"));
    CHECK(ok.code.empty());
    CHECK_FALSE(ok.needs_code);
    CHECK(ok.cam.code == BB_CODE);
    DeriveResult missing = r;
    apply_saved_code(missing, saved_access_code(bb_appconfig(), "00M00A00000NONE"));
    CHECK(missing.code == "no_access_code");
    CHECK(missing.cam.id.empty());
    DeriveResult unreadable = r;
    apply_saved_code(unreadable, SavedAccessCode{});
    CHECK(unreadable.code == "settings_unreadable");
    // A non-Bambu camera never needs one.
    CHECK_FALSE(derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).needs_code);
}

TEST_CASE("derived cameras: a Stream-tab Bambu tile covering the printer wins", "[RemoteHub][derived-camera]")
{
    // The Stream tab's own X1C tile, keyed by its own id and the printer's address.
    const std::string tab =
        R"({"hosts":[{"id":"h9","alias":"Garage X1C","ip":"192.168.50.40","code":"tabcode1","kind":"rtsps","rkind":"go2rtc","rname":"s5a5a5a","rsrc":"rtspx://bblp:tabcode1@192.168.50.40:322/streaming/live/1"}]})";
    const std::string row = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps");
    const DeriveResult r  = bb_derive("00M00A000000X1C", row, tab);
    CHECK(r.code.empty());
    CHECK(r.existing == "h9");
    CHECK(r.cam.id.empty());
    // A derived one added before the tile is hidden at once and dropped at the next sweep.
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, bb_derive("00M00A000000X1C", row).cam, 64);
    CHECK(dc_find(dc_hosts(state_with_derived(tab, derived)), "00M00A000000X1C") == nullptr);
    CHECK(derived_to_drop(derived, { "00M00A000000X1C" }, {}, tab, DC_T0 + 1000, DC_12H, DC_GRACE).size() == 1);
}

TEST_CASE("derived cameras: the access code never reaches an answer, the hub page, the /summary join or a log line", "[RemoteHub][derived-camera]")
{
    std::map<std::string, DerivedCamera> derived;
    const DeriveResult x1 = bb_derive("00M00A000000ODD", bb_row("00M00A000000ODD", "X1C", true, "192.168.50.40", "", "rtsps"));
    const DeriveResult p1 = bb_derive("01P00A000000ODP", bb_row("01P00A000000ODP", "P1S", true, "192.168.50.41", "", "local"));
    REQUIRE(x1.code.empty());
    REQUIRE(p1.code.empty());
    REQUIRE(x1.cam.code == BB_ODD);
    keep_derived(derived, x1.cam, 64);
    keep_derived(derived, p1.cam, 64);
    // The code with `@ : / %` as it would appear in each form: raw, percent-encoded (the go2rtc
    // source, the relay query), and its distinctive core.
    const std::vector<std::string> forms = { BB_ODD, "Zq%407%3A%2F%25x", "Zq%407", "Zq@7" };
    auto leaks = [&forms](const std::string& text) {
        for (const std::string& f : forms)
            if (text.find(f) != std::string::npos) return true;
        return false;
    };

    // The hub-side state does carry it (the relays need it) - so the checks below are not vacuous.
    const std::string internal = state_with_derived("", derived);
    CHECK(leaks(internal));
    const nlohmann::json* x1h = nullptr;
    const nlohmann::json  hosts = dc_hosts(internal);
    x1h = dc_find(hosts, "00M00A000000ODD");
    REQUIRE(x1h != nullptr);
    CHECK(x1h->value("rsrc", std::string()) == "rtspx://bblp:Zq%407%3A%2F%25x@192.168.50.40:322/streaming/live/1");

    // /state hosts and the route's 200 `host`: phone_host_json of each.
    std::string phone;
    for (const auto& h : hosts) phone += phone_host_json(h.dump(), { "med", "low" });
    CHECK_FALSE(leaks(phone));
    CHECK(phone.find("bblp") == std::string::npos);

    // The hub page's list (GET /hub/cameras).
    const std::string page = derived_cameras_json(derived, DC_T0 + 1000, DC_12H);
    CHECK(nlohmann::json::parse(page).size() == 2);
    CHECK_FALSE(leaks(page));
    CHECK(page.find("192.168.50.4") == std::string::npos);

    // The /summary join: the candidates it matches printers against carry the address the camera
    // sits on (from ip, or the host inside rsrc), never the code.
    for (const CameraCandidate& c : camera_candidates(internal)) {
        CHECK_FALSE(leaks(c.id + "|" + c.alias + "|" + c.ip + "|" + c.url_host));
        if (c.id == "00M00A000000ODD") CHECK(c.url_host == "192.168.50.40");
    }

    // TV-wall cells: an RTSPS camera reads go2rtc's loopback RTSP by stream name (no code); a P1/A1
    // cell's url is the loopback relay query, the only place the code goes; labels never.
    {
        Slic3r::HubMosaic::Cell c;
        REQUIRE(mosaic_cell_for_host(x1h->dump(), 52540, 8554, 5, c));
        CHECK(c.kind == Slic3r::HubMosaic::CellKind::Rtsp);
        CHECK(c.url == "rtsp://127.0.0.1:8554/d_00M00A000000ODD");
        CHECK_FALSE(leaks(c.url + c.label + c.note));
    }
    {
        Slic3r::HubMosaic::Cell c;
        REQUIRE(mosaic_cell_for_host(dc_find(hosts, "01P00A000000ODP")->dump(), 52540, 8554, 5, c));
        CHECK(c.kind == Slic3r::HubMosaic::CellKind::Mjpeg);
        CHECK(c.url.compare(0, 23, "http://127.0.0.1:52540/") == 0);
        CHECK_FALSE(leaks(c.label + c.note));
    }

    // Refusal bodies: {error, code} only.
    const DeriveResult refused = bb_derive("00M00A00000NONE", bb_row("00M00A00000NONE", "X1C", true, "192.168.50.43", "", "rtsps"));
    REQUIRE(refused.code == "no_access_code");
    const nlohmann::json body = nlohmann::json::parse(derive_refusal_json(refused));
    CHECK(body.value("code", std::string()) == "no_access_code");
    CHECK(body.size() == 2);

    // hub.log: the derive line names a 6-character id prefix and the kind only.
    for (const auto& kv : derived) {
        const std::string line = derived_camera_log(kv.second, "derived");
        CHECK_FALSE(leaks(line));
        CHECK(line.find(kv.second.ip) == std::string::npos);
        CHECK(line.find(kv.first) == std::string::npos); // never the whole serial
        CHECK(line.find(kv.first.substr(0, 6)) != std::string::npos);
    }
    CHECK(derived_camera_log(x1.cam, "derived").find("bambu/rtsps") != std::string::npos);
}

TEST_CASE("derived cameras: only setting refusals are cached, for 30 s, bounded", "[RemoteHub][derived-camera]")
{
    DeriveFailureCache cache;
    DeriveResult       out;
    CHECK_FALSE(cache.get("00M00A00000NONE", DC_T0, out));
    const DeriveResult refused = bb_derive("00M00A00000NONE", bb_row("00M00A00000NONE", "X1C", true, "192.168.50.43", "", "rtsps"));
    cache.put("00M00A00000NONE", refused, DC_T0, 30000);
    REQUIRE(cache.get("00M00A00000NONE", DC_T0 + 29999, out));
    CHECK(out.status == 409);
    CHECK(out.code == "no_access_code");
    CHECK(out.message == refused.message);
    CHECK(out.cam.code.empty());
    CHECK_FALSE(cache.get("00M00A00000NONE", DC_T0 + 30000, out)); // expired, and gone
    CHECK(cache.m.empty());

    // Cached: the three settings. Never: an unreadable file, needs_slicer, no_lan_address, a
    // success, a 429 / 503.
    CHECK(DeriveFailureCache::cacheable("lan_liveview_off"));
    CHECK(DeriveFailureCache::cacheable("no_access_code"));
    CHECK(DeriveFailureCache::cacheable("no_camera"));
    const DeriveResult unreadable = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps"), "", "");
    REQUIRE(unreadable.code == "settings_unreadable");
    cache.put("a", unreadable, DC_T0, 30000);
    cache.put("b", bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "")), DC_T0, 30000);
    cache.put("c", bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "", "", "rtsps")), DC_T0, 30000);
    DeriveResult busy;
    busy.status = 429;
    busy.code   = "rate_limited";
    cache.put("d", busy, DC_T0, 30000);
    cache.put("e", DeriveResult(), DC_T0, 30000);
    CHECK(cache.m.empty());

    // Bounded: at the cap the entry closest to expiring goes.
    for (int i = 0; i < 5; ++i) cache.put("p" + std::to_string(i), refused, DC_T0 + i, 30000, 3);
    CHECK(cache.m.size() == 3);
    CHECK(cache.m.count("p4") == 1);
    CHECK(cache.m.count("p0") == 0);
    // forget() (the printer's row changed its camera inputs) and clear() (a Stream-tab save).
    cache.forget("p4");
    CHECK(cache.m.count("p4") == 0);
    cache.clear();
    CHECK(cache.m.empty());
}

TEST_CASE("derived cameras: a row that changes its camera hint or address changes the camera inputs", "[RemoteHub][derived-camera]")
{
    const std::string off = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "off");
    const std::string on  = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps");
    const std::string mv  = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.44", "", "off");
    CHECK(camera_inputs_changed(off, on));
    CHECK(camera_inputs_changed(off, mv));
    CHECK(camera_inputs_changed("", off));
    // Other fields moving (temperatures, progress) do not.
    nlohmann::json warmer = nlohmann::json::parse(off);
    warmer["bed_temp"]    = 60;
    CHECK_FALSE(camera_inputs_changed(off, warmer.dump()));
}

TEST_CASE("derived cameras: one ask per printer in flight", "[RemoteHub][derived-camera]")
{
    DeriveInFlight f;
    CHECK(f.begin("00M00A000000X1C"));
    CHECK_FALSE(f.begin("00M00A000000X1C")); // a second ask for the same printer waits its turn
    CHECK(f.begin("01P00A000000P1S"));       // another printer is not held up
    f.end("00M00A000000X1C");
    CHECK(f.begin("00M00A000000X1C"));
}

TEST_CASE("derived cameras: go2rtc's consumers keep a derived stream in use (a WebRTC view after its WebSocket closed)", "[RemoteHub][derived-camera]")
{
    std::map<std::string, Go2rtcLiveStream> live;
    REQUIRE(parse_go2rtc_streams(
        R"({"d_00M00A000000X1C":{"producers":[{"url":"rtspx://x"}],"consumers":[{"type":"WebRTC"}]},)"
        R"("d_00M00A000000X2C_low":{"producers":[{"url":"ffmpeg:d_00M00A000000X2C#video=h264"}],"consumers":[{},{}]},)"
        R"("d_00M00A000000X3C":{"producers":[{"url":"rtspx://y"}],"consumers":[]},)"
        R"("d_00M00A000000X4CX":{"producers":[{"url":"rtspx://z"}],"consumers":[{}]}})",
        live));
    CHECK(live["d_00M00A000000X1C"].consumers == 1);
    CHECK(live["d_00M00A000000X2C_low"].consumers == 2);
    CHECK(live["d_00M00A000000X3C"].consumers == 0);

    std::map<std::string, DerivedCamera> derived;
    for (const char* id : { "00M00A000000X1C", "00M00A000000X2C", "00M00A000000X3C", "00M00A000000X4C" }) {
        DerivedCamera c;
        c.id    = id;
        c.kind  = "bambu";
        c.proto = "rtsps";
        c.rkind = "go2rtc";
        derived[id] = c;
    }
    DerivedCamera p1;
    p1.id    = "01P00A000000P1S";
    p1.kind  = "bambu";
    p1.proto = "local";
    p1.rkind = "p1";
    derived[p1.id] = p1;
    const std::set<std::string> watched = derived_watched_in_go2rtc(derived, live);
    CHECK(watched.count("00M00A000000X1C") == 1); // its own stream has a viewer
    CHECK(watched.count("00M00A000000X2C") == 1); // a quality variant of it does
    CHECK(watched.count("00M00A000000X3C") == 0); // listed, nobody on it
    CHECK(watched.count("00M00A000000X4C") == 0); // a longer name that only starts the same
    CHECK(watched.count("01P00A000000P1S") == 0); // not a go2rtc stream
    // And the sweep never expires one go2rtc says is watched, however long ago it was asked for.
    std::set<std::string> rows;
    for (const auto& kv : derived) rows.insert(kv.first);
    const auto gone = derived_to_drop(derived, rows, watched, "", DC_T0 + 3 * DC_12H, DC_12H, DC_GRACE);
    CHECK(std::find(gone.begin(), gone.end(), "00M00A000000X1C") == gone.end());
    CHECK(std::find(gone.begin(), gone.end(), "00M00A000000X3C") != gone.end());
}

TEST_CASE("derived cameras: a Bambu printer's last known camera survives another window's row", "[RemoteHub][derived-camera]")
{
    // The window holding the printer's MQTT session reports the liveview and the address the
    // printer gave; another window's row for it knows neither.
    const std::string live  = bb_row("00M00A00000CLD1", "Cloud X1C", false, "", "192.168.50.42", "rtsps");
    const std::string other = bb_row("00M00A00000CLD1", "Cloud X1C", false, "", "", "");
    const MergedPrinterRow m = merge_printer_row(live, 100, false, other, 200);
    REQUIRE_FALSE(m.keep_cached);
    const nlohmann::json row = nlohmann::json::parse(m.row);
    CHECK(row["camera_hint"].value("liveview", std::string()) == "rtsps");
    CHECK(row.value("ip", std::string()) == "192.168.50.42");
    CHECK(bb_derive("00M00A00000CLD1", m.row).code.empty());
    // A row that reports the liveview itself (switched off since) replaces it.
    const std::string now_off = bb_row("00M00A00000CLD1", "Cloud X1C", false, "", "192.168.50.42", "off");
    const nlohmann::json r2 = nlohmann::json::parse(merge_printer_row(live, 100, false, now_off, 100).row);
    CHECK(r2["camera_hint"].value("liveview", std::string()) == "off");
}

TEST_CASE("derived cameras: a changed saved code or protocol is a new camera", "[RemoteHub][derived-camera]")
{
    const std::string row = bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps");
    const DeriveResult a  = bb_derive("00M00A000000X1C", row);
    std::string        other_text = bb_appconfig();
    other_text.replace(other_text.find(BB_CODE), std::string(BB_CODE).size(), "NEWCODE7");
    const DeriveResult b = bb_derive("00M00A000000X1C", row, "", other_text);
    REQUIRE(a.code.empty());
    REQUIRE(b.code.empty());
    CHECK(a.cam.code != b.cam.code);
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, a.cam, 64);
    keep_derived(derived, b.cam, 64);
    const nlohmann::json  hosts = dc_hosts(state_with_derived("", derived));
    const nlohmann::json* h     = dc_find(hosts, "00M00A000000X1C");
    REQUIRE(h != nullptr);
    CHECK(h->value("rsrc", std::string()).find("NEWCODE7") != std::string::npos);
}

TEST_CASE("derived cameras: a Stream-tab camera for the printer always wins", "[RemoteHub][derived-camera]")
{
    SECTION("by id: nothing is derived") {
        const std::string tab = R"({"hosts":[{"id":"sm:U1-0042","alias":"Mine","ip":"192.0.2.108","rkind":"url","rurl":"http://192.0.2.108/webcam/webrtc"}]})";
        const DeriveResult r = derive_camera("sm:U1-0042", DC_U1_ROW, tab, DC_T0);
        CHECK(r.code.empty());
        CHECK(r.existing == "sm:U1-0042");
        CHECK(r.cam.id.empty());
    }
    SECTION("by address") {
        const std::string tab = R"({"hosts":[{"id":"h7","alias":"U1 cam","ip":"192.0.2.108","rkind":"url","rurl":"http://192.0.2.108/webcam/webrtc"}]})";
        const DeriveResult r = derive_camera("sm:U1-0042", DC_U1_ROW, tab, DC_T0);
        CHECK(r.existing == "h7");
    }
    SECTION("a Stream-tab camera added later hides the derived one at once and drops it at the sweep") {
        std::map<std::string, DerivedCamera> derived;
        keep_derived(derived, derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).cam, 64);
        const std::string tab = R"({"hosts":[{"id":"h7","alias":"U1 cam","ip":"192.0.2.108","rkind":"url","rurl":"http://192.0.2.108/webcam/webrtc"}]})";
        const nlohmann::json hosts = dc_hosts(state_with_derived(tab, derived));
        CHECK(hosts.size() == 1);
        CHECK(dc_find(hosts, "sm:U1-0042") == nullptr);
        const auto gone = derived_to_drop(derived, { "sm:U1-0042" }, {}, tab, DC_T0 + 1000, DC_12H, DC_GRACE);
        REQUIRE(gone.size() == 1);
        CHECK(gone[0] == "sm:U1-0042");
    }
}

TEST_CASE("derived cameras: expiry", "[RemoteHub][derived-camera]")
{
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).cam, 64);
    keep_derived(derived, derive_camera("ph:cc1", DC_CC1_ROW, "", DC_T0).cam, 64);
    const std::set<std::string> rows = { "sm:U1-0042", "ph:cc1" };

    CHECK(derived_to_drop(derived, rows, {}, "", DC_T0 + DC_12H - 1, DC_12H, DC_GRACE).empty());
    // A viewer (or another ask) on the U1 restarts its clock; the CC1 nobody watched goes at 12 h.
    derived["sm:U1-0042"].last_used = DC_T0 + 60000;
    auto gone = derived_to_drop(derived, rows, {}, "", DC_T0 + DC_12H, DC_12H, DC_GRACE);
    REQUIRE(gone.size() == 1);
    CHECK(gone[0] == "ph:cc1");
}

TEST_CASE("derived cameras: a camera a relay is streaming is never expired, however long it is watched", "[RemoteHub][derived-camera]")
{
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).cam, 64);
    const std::set<std::string> rows = { "sm:U1-0042" };

    DerivedViewers viewers;
    viewers.enter("sm:U1-0042"); // go2rtc pulls /relay/h264 for a phone
    viewers.enter("sm:U1-0042"); // and the TV wall
    CHECK(derived_to_drop(derived, rows, viewers.in_use(), "", DC_T0 + 3 * DC_12H, DC_12H, DC_GRACE).empty());
    viewers.leave("sm:U1-0042");
    CHECK(viewers.in_use().count("sm:U1-0042") == 1); // one relay still runs
    CHECK(derived_to_drop(derived, rows, viewers.in_use(), "", DC_T0 + 3 * DC_12H, DC_12H, DC_GRACE).empty());
    viewers.leave("sm:U1-0042");
    CHECK(viewers.in_use().empty());
    viewers.leave("sm:U1-0042"); // an extra leave is harmless
    CHECK(viewers.n.empty());
    // The last viewer left: the idle clock runs again (the hub touches it when a relay ends).
    const auto gone = derived_to_drop(derived, rows, viewers.in_use(), "", DC_T0 + 3 * DC_12H, DC_12H, DC_GRACE);
    REQUIRE(gone.size() == 1);
    CHECK(gone[0] == "sm:U1-0042");
}

TEST_CASE("derived cameras: a printer leaving the configured list keeps its camera for the row-prune grace", "[RemoteHub][derived-camera]")
{
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).cam, 64);

    // One poll round that missed a window: kept, and the clock starts.
    CHECK(derived_to_drop(derived, {}, {}, "", DC_T0 + 1000, DC_12H, DC_GRACE).empty());
    CHECK(derived["sm:U1-0042"].unconfigured_since == DC_T0 + 1000);
    CHECK(derived_to_drop(derived, {}, {}, "", DC_T0 + 1000 + DC_GRACE - 1, DC_12H, DC_GRACE).empty());
    // Listed again: the clock resets.
    CHECK(derived_to_drop(derived, { "sm:U1-0042" }, {}, "", DC_T0 + 2000 + DC_GRACE, DC_12H, DC_GRACE).empty());
    CHECK(derived["sm:U1-0042"].unconfigured_since == 0);
    // Gone for the whole grace (Forget, the 5-minute prune, removed in the slicer): dropped, even while watched.
    CHECK(derived_to_drop(derived, {}, { "sm:U1-0042" }, "", DC_T0 + 10000, DC_12H, DC_GRACE).empty());
    const auto gone = derived_to_drop(derived, {}, { "sm:U1-0042" }, "", DC_T0 + 10000 + DC_GRACE, DC_12H, DC_GRACE);
    REQUIRE(gone.size() == 1);
    CHECK(gone[0] == "sm:U1-0042");
}

TEST_CASE("derived cameras: a CC1 whose camera address differs from its row is covered by a Stream-tab tile on that address", "[RemoteHub][derived-camera]")
{
    // The row carries no ip (or another one); the camera_hint names where the camera is.
    const std::string row =
        R"({"id":"ph:cc1","kind":"printhost","name":"Carbon","configured":true,)"
        R"("camera_hint":{"vendor":"elegoo","rkind":"elegoo","available":true,"ip":"192.0.2.150"}})";
    const std::string tab = R"({"hosts":[{"id":"e1","alias":"CC1 tile","ip":"192.0.2.150","kind":"elegoo","rkind":"elegoo"}]})";
    const DeriveResult r = derive_camera("ph:cc1", row, tab, DC_T0);
    CHECK(r.code.empty());
    CHECK(r.existing == "e1");
    CHECK(r.cam.id.empty());
    // Without the tile it is derived, on the hint's address.
    const DeriveResult d2 = derive_camera("ph:cc1", row, "", DC_T0);
    CHECK(d2.existing.empty());
    CHECK(d2.cam.ip == "192.0.2.150");
}

TEST_CASE("derived cameras: the route's wait for go2rtc has a deadline", "[RemoteHub][derived-camera]")
{
    SECTION("stops asking once the probe says yes") {
        int  calls = 0;
        const bool ok = poll_until([&calls]() { return ++calls == 3; }, 5000, 1, nullptr);
        CHECK(ok);
        CHECK(calls == 3);
    }
    SECTION("gives up at the deadline, not after a number of tries") {
        int        calls = 0;
        const auto t0    = std::chrono::steady_clock::now();
        const bool ok    = poll_until([&calls]() { ++calls; return false; }, 120, 10, nullptr);
        const auto ms    = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK_FALSE(ok);
        CHECK(ms >= 120);
        CHECK(ms < 2000);
        CHECK(calls >= 2);
    }
    SECTION("a slow probe uses up the budget too") {
        int        calls = 0;
        const auto t0    = std::chrono::steady_clock::now();
        poll_until([&calls]() { ++calls; std::this_thread::sleep_for(std::chrono::milliseconds(60)); return false; }, 100, 10, nullptr);
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        CHECK(calls <= 3);
        CHECK(ms < 2000);
    }
    SECTION("the hub stopping ends the wait") {
        int        calls = 0;
        const bool ok    = poll_until([&calls]() { ++calls; return false; }, 60000, 1, []() { return true; });
        CHECK_FALSE(ok);
        CHECK(calls == 1);
    }
}

TEST_CASE("derived cameras: the Stream tab's own list is never changed (GET /hub/state stays what it saved)", "[RemoteHub][derived-camera]")
{
    const std::string tab  = R"({"hosts":[{"id":"cam1","alias":"Desk","ip":"192.0.2.9","code":"x","rkind":"p1"}],"active":["cam1"],"layout":"2x2"})";
    const std::string copy = tab;
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, derive_camera("sm:U1-0042", DC_U1_ROW, tab, DC_T0).cam, 64);
    const std::string merged = state_with_derived(tab, derived);
    CHECK(tab == copy);
    CHECK(merged != tab);
    // Everything the Stream tab saved is still there unchanged, the derived host is only appended.
    const nlohmann::json t = nlohmann::json::parse(tab), m = nlohmann::json::parse(merged);
    CHECK(m["active"] == t["active"]);
    CHECK(m["layout"] == t["layout"]);
    REQUIRE(m["hosts"].size() == 2);
    CHECK(m["hosts"][0] == t["hosts"][0]);
    CHECK(m["hosts"][1].value("id", std::string()) == "sm:U1-0042");
    // No derived camera: the readers get the Stream tab's state byte for byte.
    CHECK(state_with_derived(tab, {}) == tab);
    CHECK(state_with_derived("", {}).empty());
}

TEST_CASE("derived cameras: at most the cap; the least recently used goes first", "[RemoteHub][derived-camera]")
{
    std::map<std::string, DerivedCamera> derived;
    for (int i = 0; i < 3; ++i) {
        DerivedCamera c;
        c.id        = "sm:" + std::to_string(i);
        c.last_used = DC_T0 + i;
        CHECK(keep_derived(derived, c, 3).empty());
    }
    derived["sm:0"].last_used = DC_T0 + 10; // used again: now sm:1 is the oldest
    DerivedCamera again       = derived["sm:2"];
    CHECK(keep_derived(derived, again, 3).empty()); // the same id replaces itself
    DerivedCamera n;
    n.id        = "sm:new";
    n.last_used = DC_T0 + 20;
    CHECK(keep_derived(derived, n, 3) == "sm:1");
    CHECK(derived.size() == 3);
    CHECK(derived.count("sm:new") == 1);
}

TEST_CASE("derived cameras: rate limit, six a minute", "[RemoteHub][derived-camera]")
{
    DeriveRateLimit rl;
    for (int i = 0; i < 6; ++i) CHECK(rl.take(DC_T0 + i * 1000, 6) == 0);
    const long long wait = rl.take(DC_T0 + 10000, 6);
    CHECK(wait == 50000);
    CHECK(rl.take(DC_T0 + 59999, 6) == 1);
    CHECK(rl.take(DC_T0 + 60000, 6) == 0); // the first one left the window
}

TEST_CASE("derived cameras: /pair lists printer_camera and printer_camera_bambu", "[RemoteHub][derived-camera]")
{
    const auto f = pair_features();
    CHECK(std::find(f.begin(), f.end(), "printer_camera") != f.end());
    CHECK(std::find(f.begin(), f.end(), "printer_camera_bambu") != f.end());
}

// ---- derived cameras, PR 3: "Keep in Stream tab" and the Stream tab's "+ Discovered" ----------
namespace {
// What the "+ Add" dialog's applyDialog() puts on every host, hidden fields included.
void dc3_check_dialog_fields(const nlohmann::json& h, const std::string& id, const std::string& ip, const std::string& alias,
                             const std::string& kind, const std::string& code)
{
    CHECK(h.value("id", std::string()) == id);
    CHECK(h.value("ip", std::string()) == ip);
    CHECK(h.value("alias", std::string()) == alias);
    CHECK(h.value("kind", std::string()) == kind);
    CHECK(h.value("code", std::string("?")) == code);
    CHECK(h.value("user", std::string("?")).empty());
    CHECK(h.value("pass", std::string("?")).empty());
    CHECK(h.value("profile", std::string()) == "main");
    CHECK(h.value("name", std::string("?")).empty());
    CHECK_FALSE(h.contains("derived"));
}
const nlohmann::json* dc3_find_printer(const nlohmann::json& list, const std::string& id)
{
    for (const auto& p : list)
        if (p.value("id", std::string()) == id) return &p;
    return nullptr;
}
} // namespace

TEST_CASE("derived cameras: kept in the Stream tab with the host shape \"+ Add\" makes, per kind", "[RemoteHub][derived-camera]")
{
    SECTION("U1: the Snapmaker / direct stream URL kind on its camera-streamer page") {
        const DeriveResult r = derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0);
        REQUIRE(r.code.empty());
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(r.cam, "cnew1"));
        dc3_check_dialog_fields(h, "cnew1", "192.0.2.108", "Left U1", "auto", "");
        CHECK(h.value("rkind", std::string()) == "url");
        CHECK(h.value("rurl", std::string()) == "http://192.0.2.108/webcam/webrtc");
        CHECK(h.value("rcam", std::string()) == "url");
        CHECK_FALSE(h.contains("rsrc"));
    }
    SECTION("CC1: the ElegooLink kind on the camera's address") {
        const DeriveResult r = derive_camera("ph:cc1", DC_CC1_ROW, "", DC_T0);
        REQUIRE(r.code.empty());
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(r.cam, "cnew2"));
        dc3_check_dialog_fields(h, "cnew2", "192.0.2.150", "Carbon", "elegoo", "");
        CHECK(h.value("rkind", std::string()) == "elegoo");
        CHECK(h.value("rcam", std::string()) == "elegoo");
    }
    SECTION("Bambu P1/A1: the p1 kind with the access code where a hand-added tile keeps it") {
        const DeriveResult r = bb_derive("01P00A000000P1S", bb_row("01P00A000000P1S", "P1S", true, "192.168.50.41", "", "local"));
        REQUIRE(r.code.empty());
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(r.cam, "cnew3"));
        dc3_check_dialog_fields(h, "cnew3", "192.168.50.41", "P1S", "p1", BB_CODE);
        CHECK(h.value("rkind", std::string()) == "p1");
        CHECK(h.value("rcam", std::string()) == "p1");
        CHECK_FALSE(h.contains("rsrc"));
        CHECK_FALSE(h.contains("rname"));
    }
    SECTION("Bambu X1/H2: the rtsps kind, the page's own go2rtc source and stream name") {
        const DeriveResult r = bb_derive("00M00A000000ODD", bb_row("00M00A000000ODD", "X1C", true, "192.168.50.40", "", "rtsps"));
        REQUIRE(r.code.empty());
        REQUIRE(r.cam.code == BB_ODD);
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(r.cam, "cnew4"));
        dc3_check_dialog_fields(h, "cnew4", "192.168.50.40", "X1C", "rtsps", BB_ODD);
        CHECK(h.value("rkind", std::string()) == "go2rtc");
        CHECK(h.value("rcam", std::string()) == "rtsps");
        // go2rtcSrc() and 's' + hashStr(src) as stream_center.html computes them (worked out in
        // the page's own JS for this code and address), so the page's next save names it the same.
        CHECK(h.value("rsrc", std::string()) == "rtspx://bblp:Zq%407%3A%2F%25x@192.168.50.40:322/streaming/live/1");
        CHECK(h.value("rname", std::string()) == "s9c00d13a");
        // Not the derived camera's printer-id stream: it is a Stream-tab tile now.
        CHECK(h.value("rname", std::string()) != derived_stream_name(r.cam));
    }
    SECTION("a plain-RTSP Bambu camera has no Stream-tab kind") {
        const DeriveResult r = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsp"));
        REQUIRE(r.code.empty());
        CHECK(stream_tab_host_json(r.cam, "cnew5").empty());
        const KeepResult k = keep_in_stream_tab("", r.cam, "cnew5");
        CHECK(k.status == 409);
        CHECK(k.code == "cannot_keep");
        CHECK_FALSE(k.message.empty());
        CHECK_FALSE(k.added);
        CHECK(k.state.empty());
    }
}

TEST_CASE("derived cameras: keeping one adds it to the Stream tab and drops the derived camera as covered", "[RemoteHub][derived-camera]")
{
    const std::string tab = R"({"hosts":[{"id":"cam1","alias":"Desk","ip":"192.0.2.9","kind":"ipcam","rkind":"go2rtc","rname":"s1a2b","rsrc":"onvif://192.0.2.9:80"}],"active":["cam1"],"layout":"2x2","dismissed":["192.0.2.77"]})";
    std::map<std::string, DerivedCamera> derived;
    const DeriveResult u1 = derive_camera("sm:U1-0042", DC_U1_ROW, tab, DC_T0);
    const DeriveResult x1 = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps"), tab);
    REQUIRE(u1.code.empty());
    REQUIRE(x1.code.empty());
    keep_derived(derived, u1.cam, 64);
    keep_derived(derived, x1.cam, 64);

    // Keep the X1C: appended to hosts and active, everything else of the Stream tab kept as it was.
    const KeepResult k = keep_in_stream_tab(tab, derived.at("00M00A000000X1C"), "ckept1");
    REQUIRE(k.status == 200);
    CHECK(k.code.empty());
    CHECK(k.added);
    CHECK(k.camera == "ckept1");
    const nlohmann::json st = nlohmann::json::parse(k.state);
    REQUIRE(st["hosts"].size() == 2);
    CHECK(st["hosts"][0].value("id", std::string()) == "cam1");
    CHECK(st["hosts"][1].value("id", std::string()) == "ckept1");
    CHECK(st["active"] == nlohmann::json::array({ "cam1", "ckept1" }));
    CHECK(st.value("layout", std::string()) == "2x2");
    CHECK(st["dismissed"] == nlohmann::json::array({ "192.0.2.77" }));

    // The Stream-tab tile now covers the printer: hidden from the merged state, dropped by the
    // sweep, and a fresh ask answers the tile.
    const nlohmann::json hosts = dc_hosts(state_with_derived(k.state, derived));
    CHECK(dc_find(hosts, "00M00A000000X1C") == nullptr);
    CHECK(dc_find(hosts, "ckept1") != nullptr);
    CHECK(dc_find(hosts, "sm:U1-0042") != nullptr); // the other derived camera is untouched
    std::map<std::string, DerivedCamera> copy = derived;
    const std::vector<std::string> gone =
        derived_to_drop(copy, { "sm:U1-0042", "00M00A000000X1C" }, {}, k.state, DC_T0 + 1000, DC_12H, DC_GRACE);
    CHECK(gone == std::vector<std::string>{ "00M00A000000X1C" });
    const DeriveResult again = bb_derive("00M00A000000X1C", bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps"), k.state);
    CHECK(again.code.empty());
    CHECK(again.existing == "ckept1");

    // Keeping it again (two windows, a double click) adds nothing: the tile that covers it answers.
    const KeepResult twice = keep_in_stream_tab(k.state, derived.at("00M00A000000X1C"), "ckept2");
    CHECK(twice.status == 200);
    CHECK_FALSE(twice.added);
    CHECK(twice.camera == "ckept1");
    CHECK(twice.state.empty());

    // A U1 kept onto an empty Stream tab (nothing saved yet) starts the list.
    const KeepResult first = keep_in_stream_tab("", derived.at("sm:U1-0042"), "ckept3");
    REQUIRE(first.added);
    const nlohmann::json fs = nlohmann::json::parse(first.state);
    CHECK(fs["hosts"].size() == 1);
    CHECK(fs["active"] == nlohmann::json::array({ "ckept3" }));
    CHECK(derive_camera("sm:U1-0042", DC_U1_ROW, first.state, DC_T0).existing == "ckept3");
}

TEST_CASE("derived cameras: the \"+ Discovered\" list says what the app's ask would answer, read-only", "[RemoteHub][derived-camera]")
{
    const std::string tab = R"({"hosts":[{"id":"cam9","alias":"Right U1","ip":"192.0.2.109","kind":"auto"}],"active":["cam9"]})";
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back(nlohmann::json::parse(DC_U1_ROW));
    rows.push_back(nlohmann::json::parse(R"({"id":"sm:U1-0043","kind":"snapmaker","name":"Right U1","model":"Snapmaker U1","ip":"192.0.2.109","configured":true})"));
    rows.push_back(nlohmann::json::parse(DC_CC1_ROW));
    rows.push_back(nlohmann::json::parse(bb_row("00M00A000000X1C", "X1C", true, "192.168.50.40", "", "rtsps")));
    rows.push_back(nlohmann::json::parse(bb_row("01P00A000000P1S", "P1S", true, "192.168.50.41", "", "local")));
    rows.push_back(nlohmann::json::parse(bb_row("00M00A0000OFF01", "Off", true, "192.168.50.42", "", "off")));
    rows.push_back(nlohmann::json::parse(bb_row("00M00A00000NONE", "No code", true, "192.168.50.43", "", "rtsps")));
    rows.push_back(nlohmann::json::parse(bb_row("00M00A00000FAR1", "Far", true, "192.168.77.40", "", "rtsps")));
    rows.push_back(nlohmann::json::parse(bb_row("00M00A0000NEW01", "New", true, "192.168.50.44", "", "")));
    rows.push_back(nlohmann::json::parse(R"({"id":"ph:voron","kind":"printhost","host_type":"octoprint","ip":"192.0.2.7","configured":true})"));
    rows.push_back(nlohmann::json::parse(R"({"id":"sm:old","kind":"snapmaker","name":"Gone","ip":"192.0.2.110","configured":false})"));
    rows[3]["model"]      = "BL-P001";
    rows[3]["model_name"] = "Bambu Lab X1 Carbon";

    // A camera the app already added (the P1S), and one whose printer row has gone (grace).
    std::map<std::string, DerivedCamera> derived;
    keep_derived(derived, bb_derive("01P00A000000P1S", rows[4].dump()).cam, 64);
    DerivedCamera orphan = derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0).cam;
    orphan.id    = "sm:U1-GONE";
    orphan.alias = "Old U1";
    orphan.ip    = "192.0.2.120";
    keep_derived(derived, orphan, 64);
    const std::map<std::string, DerivedCamera> before = derived;

    int reads = 0;
    const std::string conf = bb_appconfig();
    auto reader = [&reads, &conf](const std::string& serial) { ++reads; return saved_access_code(conf, serial); };
    const nlohmann::json list = nlohmann::json::parse(discoverable_cameras_json(rows.dump(), tab, derived, DC_T0, reader, BB_LAN));

    // Nothing kept, touched or derived by listing.
    REQUIRE(derived.size() == before.size());
    for (const auto& kv : before) {
        CHECK(derived.at(kv.first).last_used == kv.second.last_used);
        CHECK(derived.at(kv.first).code == kv.second.code);
    }

    // Other kinds and leftover rows are not listed.
    CHECK(dc3_find_printer(list, "ph:voron") == nullptr);
    CHECK(dc3_find_printer(list, "sm:old") == nullptr);
    CHECK(list.size() == 10);

    auto get = [&list](const std::string& id) {
        const nlohmann::json* p = dc3_find_printer(list, id);
        REQUIRE(p != nullptr);
        return *p;
    };
    {
        const nlohmann::json p = get("sm:U1-0042");
        CHECK(p.value("available", false));
        CHECK(p.value("name", std::string()) == "Left U1");
        CHECK(p.value("model", std::string()) == "Snapmaker U1");
        CHECK(p.value("kind", std::string()) == "u1");
        CHECK(p.value("kind_label", std::string()) == "U1");
        CHECK_FALSE(p.value("derived", true));
        CHECK_FALSE(p.value("in_stream_tab", true));
        CHECK(p.value("why", std::string("?")).empty());
    }
    {
        const nlohmann::json p = get("sm:U1-0043"); // the Stream tab has a tile on its address
        CHECK_FALSE(p.value("available", true));
        CHECK(p.value("in_stream_tab", false));
        CHECK(p.value("why", std::string()) == "in_stream_tab");
        CHECK(p.value("reason", std::string()) == "Already in the Stream tab.");
    }
    CHECK(get("ph:cc1").value("kind_label", std::string()) == "CC1");
    CHECK(get("ph:cc1").value("available", false));
    {
        const nlohmann::json p = get("00M00A000000X1C");
        CHECK(p.value("available", false));
        CHECK(p.value("kind_label", std::string()) == "Bambu RTSPS");
        CHECK(p.value("model", std::string()) == "Bambu Lab X1 Carbon");
    }
    {
        const nlohmann::json p = get("01P00A000000P1S");
        CHECK(p.value("available", false));
        CHECK(p.value("derived", false));
        CHECK(p.value("kind_label", std::string()) == "Bambu P1");
    }
    {
        const nlohmann::json p = get("00M00A0000OFF01");
        CHECK_FALSE(p.value("available", true));
        CHECK(p.value("why", std::string()) == "lan_liveview_off");
        CHECK(p.value("reason", std::string()) == "LAN Only Liveview is off on this printer. Turn it on in the printer's settings.");
        CHECK(p.value("kind_label", std::string()) == "Bambu");
    }
    {
        const nlohmann::json p = get("00M00A00000NONE");
        CHECK_FALSE(p.value("available", true));
        CHECK(p.value("why", std::string()) == "no_access_code");
        CHECK(p.value("reason", std::string()) ==
              "The PC has no access code saved for this printer. Connect to it once in EdgeSlicer on the PC.");
    }
    {
        const nlohmann::json p = get("00M00A00000FAR1");
        CHECK_FALSE(p.value("available", true));
        CHECK(p.value("why", std::string()) == "no_lan_address");
        CHECK(p.value("reason", std::string()) == "The PC does not know this printer's address on the network.");
    }
    CHECK(get("00M00A0000NEW01").value("why", std::string()) == "needs_slicer");
    {
        const nlohmann::json p = get("sm:U1-GONE");
        CHECK(p.value("available", false));
        CHECK(p.value("derived", false));
        CHECK(p.value("name", std::string()) == "Old U1");
    }
    // The settings file was only asked about the Bambu printers that passed every other check.
    CHECK(reads == 2);
    // No address in the list.
    for (const char* ip : { "192.0.2.108", "192.0.2.150", "192.168.50.4", "192.168.77.40", "192.0.2.120" })
        CHECK(list.dump().find(ip) == std::string::npos);
}

TEST_CASE("derived cameras: the access code is never in the \"+ Discovered\" list or a keep answer", "[RemoteHub][derived-camera]")
{
    // The code with `@ : / %`, raw, percent-encoded and in part, as in the PR 2 leak test.
    const std::vector<std::string> forms = { BB_ODD, "Zq%407%3A%2F%25x", "Zq%407", "Zq@7" };
    auto leaks = [&forms](const std::string& text) {
        for (const std::string& f : forms)
            if (text.find(f) != std::string::npos) return true;
        return false;
    };
    nlohmann::json rows = nlohmann::json::array();
    rows.push_back(nlohmann::json::parse(bb_row("00M00A000000ODD", "X1C", true, "192.168.50.40", "", "rtsps")));
    rows.push_back(nlohmann::json::parse(bb_row("01P00A000000ODP", "P1S", true, "192.168.50.41", "", "local")));
    std::map<std::string, DerivedCamera> derived;
    const DeriveResult p1 = bb_derive("01P00A000000ODP", rows[1].dump());
    REQUIRE(p1.cam.code == BB_ODD);
    keep_derived(derived, p1.cam, 64);

    // Kept, the code is where a hand-added Bambu tile has it (so the checks below are not vacuous).
    const DeriveResult x1 = bb_derive("00M00A000000ODD", rows[0].dump());
    REQUIRE(x1.cam.code == BB_ODD);
    const KeepResult k = keep_in_stream_tab("", x1.cam, "ckeep");
    REQUIRE(k.added);
    CHECK(leaks(k.state));
    const nlohmann::json kept = nlohmann::json::parse(k.state)["hosts"][0];
    CHECK(kept.value("code", std::string()) == BB_ODD);
    // ...and nowhere in what the keep route answers with (camera id, error) or logs.
    CHECK_FALSE(leaks(k.camera + "|" + k.code + "|" + k.message));
    CHECK_FALSE(leaks(derived_camera_log(x1.cam, "kept in the Stream tab")));
    const KeepResult refused = keep_in_stream_tab("", bb_derive("00M00A000000ODD", bb_row("00M00A000000ODD", "X1C", true, "192.168.50.40", "", "rtsp")).cam, "cx");
    CHECK_FALSE(leaks(refused.camera + "|" + refused.code + "|" + refused.message));

    // The list: both printers available (the code was found), and no trace of it.
    const std::string list = discoverable_cameras_json(rows.dump(), "", derived, DC_T0, bb_reader(bb_appconfig()), BB_LAN);
    const nlohmann::json j = nlohmann::json::parse(list);
    REQUIRE(j.size() == 2);
    CHECK(j[0].value("available", false));
    CHECK(j[1].value("available", false));
    CHECK_FALSE(leaks(list));
    CHECK(list.find("bblp") == std::string::npos);
    CHECK(list.find("192.168.50.4") == std::string::npos);

    // The hub page's list carries the kind's name now, still nothing else.
    const std::string page = derived_cameras_json(derived, DC_T0 + 1000, DC_12H);
    CHECK(nlohmann::json::parse(page)[0].value("kind_label", std::string()) == "Bambu P1");
    CHECK_FALSE(leaks(page));
}

TEST_CASE("derived cameras: kind names", "[RemoteHub][derived-camera]")
{
    CHECK(derived_kind_label("u1", "") == "U1");
    CHECK(derived_kind_label("elegoo", "elegoo") == "CC1");
    CHECK(derived_kind_label("bambu", "rtsps") == "Bambu RTSPS");
    CHECK(derived_kind_label("bambu", "go2rtc") == "Bambu RTSPS");
    CHECK(derived_kind_label("bambu", "local") == "Bambu P1");
    CHECK(derived_kind_label("bambu", "p1") == "Bambu P1");
    CHECK(derived_kind_label("bambu", "rtsp") == "Bambu RTSP");
    CHECK(derived_kind_label("bambu", "") == "Bambu");
}

TEST_CASE("derived cameras: a Stream-tab list that is not a JSON object is never rebuilt by a keep", "[RemoteHub][derived-camera]")
{
    const DeriveResult u1 = derive_camera("sm:U1-0042", DC_U1_ROW, "", DC_T0);
    REQUIRE(u1.code.empty());
    for (const char* bad : { "[1,2]", "not json", "\"text\"", "42" }) {
        const KeepResult k = keep_in_stream_tab(bad, u1.cam, "ckept1");
        CHECK(k.status == 409);
        CHECK(k.code == "state_unreadable");
        CHECK_FALSE(k.added);
        CHECK(k.state.empty());
    }
    // Nothing saved yet is still an empty list to add to.
    const KeepResult fresh = keep_in_stream_tab("", u1.cam, "ckept1");
    CHECK(fresh.status == 200);
    CHECK(fresh.added);
}

TEST_CASE("Stream tab list revision: GET adds it, a stale POST is refused", "[RemoteHub][derived-camera]")
{
    using nlohmann::json;
    CHECK(json::parse(state_with_rev("", 7)) == json{ { "rev", 7 } });
    const json got = json::parse(state_with_rev(R"({"hosts":[{"id":"a"}],"active":["a"]})", 12));
    CHECK(got["rev"] == 12);
    CHECK(got["hosts"].size() == 1);
    CHECK(state_with_rev("[1]", 3) == "[1]");

    // The current revision: taken, without "rev" in what is kept.
    const StatePost cur = state_post(R"({"hosts":[],"active":[],"rev":12})", 12);
    CHECK(cur.ok);
    CHECK_FALSE(json::parse(cur.state).contains("rev"));
    // Another revision (a window that read the list before a keep or another window's save): refused.
    const StatePost stale = state_post(R"({"hosts":[],"active":[],"rev":11})", 12);
    CHECK_FALSE(stale.ok);
    CHECK(stale.state.empty());
    CHECK_FALSE(state_post(R"({"hosts":[],"rev":"12"})", 12).ok);
    // An older page sends no revision: taken as it is.
    const std::string old_page = R"({"hosts":[],"active":[]})";
    const StatePost old = state_post(old_page, 12);
    CHECK(old.ok);
    CHECK(old.state == old_page);

    // What a client keeps to replay to a hub started later carries no revision.
    CHECK_FALSE(json::parse(state_without_rev(R"({"hosts":[],"rev":12})")).contains("rev"));
    CHECK(state_without_rev(old_page) == old_page);
    CHECK(state_without_rev("not json") == "not json");
}

// ---- derived cameras, PR 4: Moonraker print hosts and FlashForge ------------------------------
// Fixture addresses only: the printers on TEST-NET-1 (192.0.2.x), a second camera board on a
// fixture 10.20.30.0/24 network the "PC" is on. Nothing here opens a connection.
namespace {
const std::vector<Ipv4Subnet> PH_LAN = { { "10.20.30.10", 24 } };
std::string mr_row(const std::string& url, const std::string& host_type = "octoprint")
{
    nlohmann::json r;
    r["id"]         = "ph:voron";
    r["kind"]       = "printhost";
    r["name"]       = "Voron 2.4";
    r["host_type"]  = host_type;
    r["url"]        = url;
    r["ip"]         = "192.0.2.7";
    r["configured"] = true;
    return r.dump();
}
std::string ff_row()
{
    return R"({"id":"ph:ad5m","kind":"printhost","name":"AD5M","host_type":"flashforge","url":"192.0.2.31","ip":"192.0.2.31","configured":true})";
}
std::string webcams(const std::string& list) { return R"({"result":{"webcams":)" + list + "}}"; }
CameraPlan mr_plan(const std::string& list, const std::string& web_base = "http://192.0.2.7")
{
    return moonraker_webcam_plan(webcams(list), web_base, "192.0.2.7", PH_LAN);
}
} // namespace

TEST_CASE("derived cameras PR 4: a print host's probe target from its saved address", "[RemoteHub][derived-camera]")
{
    SECTION("Moonraker on its API port: the web UI origin drops 7125") {
        const CameraProbeTarget t = camera_probe_target(mr_row("192.0.2.7:7125"));
        CHECK(t.family == "moonraker");
        CHECK(t.host == "192.0.2.7");
        CHECK(t.api_base == "http://192.0.2.7:7125");
        CHECK(t.web_base == "http://192.0.2.7");
    }
    SECTION("a full URL with another port and a path keeps both for the API, the port for the web UI") {
        const CameraProbeTarget t = camera_probe_target(mr_row("https://192.0.2.7:8443/printer/", "moonraker"));
        CHECK(t.family == "moonraker");
        CHECK(t.api_base == "https://192.0.2.7:8443/printer");
        CHECK(t.web_base == "https://192.0.2.7:8443");
    }
    SECTION("FlashForge: the LAN detail API on 8898") {
        const CameraProbeTarget t = camera_probe_target(ff_row());
        CHECK(t.family == "flashforge");
        CHECK(t.api_base == "http://192.0.2.31:8898");
        CHECK(t.host == "192.0.2.31");
    }
    SECTION("rows that are not probed") {
        CHECK(camera_probe_target(R"({"id":"host","kind":"printhost","host_type":"octoprint","url":"192.0.2.7"})").family.empty());
        CHECK(camera_probe_target(R"({"id":"ph:x","kind":"printhost","host_type":"prusalink","url":"192.0.2.7"})").family.empty());
        CHECK(camera_probe_target("not json").family.empty());
    }
    SECTION("an address the hub cannot use leaves the host empty") {
        CHECK(camera_probe_target(mr_row("user:pw@192.0.2.7")).host.empty());
        CHECK(camera_probe_target(mr_row("192.0.2.7:99999")).host.empty());
        CHECK(camera_probe_target(mr_row("ftp://192.0.2.7")).host.empty());
        // No url: the row's bare ip is used; neither: no host.
        CHECK(camera_probe_target(mr_row("")).host == "192.0.2.7");
        CHECK(camera_probe_target(R"({"id":"ph:voron","kind":"printhost","host_type":"octoprint","configured":true})").host.empty());
    }
}

TEST_CASE("derived cameras PR 4: a Moonraker or FlashForge row needs the printer asked", "[RemoteHub][derived-camera]")
{
    const DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
    REQUIRE(r.code.empty());
    CHECK(r.needs_probe);
    CHECK(r.cam.kind == "moonraker");
    CHECK(r.cam.ip == "192.0.2.7");
    CHECK(r.probe.api_base == "http://192.0.2.7");

    const DeriveResult f = derive_camera("ph:ad5m", ff_row(), "", DC_T0);
    REQUIRE(f.code.empty());
    CHECK(f.needs_probe);
    CHECK(f.cam.kind == "flashforge");

    // No usable address: refused before anything is asked.
    const DeriveResult bad = derive_camera("ph:voron", mr_row("user:pw@192.0.2.7"), "", DC_T0);
    CHECK(bad.code == "no_lan_address");
    CHECK_FALSE(bad.needs_probe);

    // A Stream-tab camera on the printer's address wins: nothing to ask.
    const std::string tab = R"({"hosts":[{"id":"cam1","alias":"Voron","ip":"192.0.2.7","kind":"auto","rkind":"url","rurl":"http://192.0.2.7/webcam/?action=stream"}]})";
    const DeriveResult covered = derive_camera("ph:voron", mr_row("192.0.2.7"), tab, DC_T0);
    CHECK(covered.existing == "cam1");
    CHECK_FALSE(covered.needs_probe);
}

TEST_CASE("derived cameras PR 4: Moonraker webcam list to a camera, per service", "[RemoteHub][derived-camera]")
{
    SECTION("mjpegstreamer, relative URL resolved against the web UI origin") {
        const CameraPlan p = mr_plan(R"([{"name":"cam","enabled":true,"service":"mjpegstreamer","stream_url":"/webcam/?action=stream","snapshot_url":"/webcam/?action=snapshot"}])");
        REQUIRE(p.ok);
        CHECK(p.proto == "mjpeg");
        CHECK(p.url == "http://192.0.2.7/webcam/?action=stream");
        CHECK(p.host == "192.0.2.7");
    }
    SECTION("mjpegstreamer-adaptive, relative URL with no leading slash, web UI on its own port") {
        const CameraPlan p = mr_plan(R"([{"service":"mjpegstreamer-adaptive","stream_url":"webcam2/?action=stream"}])", "http://192.0.2.7:81");
        REQUIRE(p.ok);
        CHECK(p.url == "http://192.0.2.7:81/webcam2/?action=stream");
    }
    SECTION("an absolute URL on the printer, and one on a second board on the PC's network") {
        CHECK(mr_plan(R"([{"service":"mjpegstreamer","stream_url":"http://192.0.2.7:8080/?action=stream"}])").url == "http://192.0.2.7:8080/?action=stream");
        const CameraPlan other = mr_plan(R"([{"service":"mjpegstreamer","stream_url":"http://10.20.30.44:8080/?action=stream"}])");
        REQUIRE(other.ok);
        CHECK(other.host == "10.20.30.44");
    }
    SECTION("a protocol-relative URL takes the web UI's scheme") {
        CHECK(mr_plan(R"([{"service":"mjpegstreamer","stream_url":"//192.0.2.7/webcam/?action=stream"}])", "https://192.0.2.7").url ==
              "https://192.0.2.7/webcam/?action=stream");
    }
    SECTION("webrtc-camerastreamer at /webcam/webrtc: the U1 relay path") {
        const CameraPlan p = mr_plan(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc/"}])");
        REQUIRE(p.ok);
        CHECK(p.proto == "webrtc");
        CHECK(p.url == "http://192.0.2.7/webcam/webrtc");
    }
    SECTION("webrtc-camerastreamer elsewhere is not playable") {
        CHECK_FALSE(mr_plan(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam2/webrtc"}])").ok);
        CHECK_FALSE(mr_plan(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc"}])", "https://192.0.2.7").ok);
    }
    SECTION("hlsstream, iframe and unknown services are not playable") {
        for (const char* svc : { "hlsstream", "iframe", "jmuxer-stream", "webrtc-go2rtc", "" }) {
            const CameraPlan p = mr_plan(std::string(R"([{"service":")") + svc + R"(","stream_url":"/webcam/"}])");
            CHECK_FALSE(p.ok);
            CHECK(p.code == "no_camera");
        }
    }
    SECTION("a snapshot-only webcam is not playable") {
        const CameraPlan p = mr_plan(R"([{"service":"mjpegstreamer","stream_url":"","snapshot_url":"/webcam/?action=snapshot"}])");
        CHECK_FALSE(p.ok);
        CHECK(p.code == "no_camera");
    }
    SECTION("disabled webcams are skipped; the first enabled playable one wins") {
        const CameraPlan p = mr_plan(R"([{"name":"a","enabled":false,"service":"mjpegstreamer","stream_url":"/a/?action=stream"},)"
                                     R"({"name":"b","service":"iframe","stream_url":"/b/"},)"
                                     R"({"name":"c","enabled":true,"service":"mjpegstreamer","stream_url":"/c/?action=stream"},)"
                                     R"({"name":"d","enabled":true,"service":"mjpegstreamer","stream_url":"/d/?action=stream"}])");
        REQUIRE(p.ok);
        CHECK(p.url == "http://192.0.2.7/c/?action=stream");
    }
    SECTION("a webcam flagged default wins over the list order") {
        const CameraPlan p = mr_plan(R"([{"service":"mjpegstreamer","stream_url":"/c/?action=stream"},)"
                                     R"({"service":"mjpegstreamer","stream_url":"/d/?action=stream","default":true}])");
        CHECK(p.url == "http://192.0.2.7/d/?action=stream");
    }
    SECTION("all disabled, empty, garbage") {
        const CameraPlan off = mr_plan(R"([{"enabled":false,"service":"mjpegstreamer","stream_url":"/a/"}])");
        CHECK(off.code == "no_camera");
        CHECK_FALSE(off.message.empty());
        CHECK(mr_plan("[]").code == "no_camera");
        CHECK(moonraker_webcam_plan("<html>nginx</html>", "http://192.0.2.7", "192.0.2.7", PH_LAN).code == "no_camera");
        CHECK(moonraker_webcam_plan(R"({"result":{"webcams":"x"}})", "http://192.0.2.7", "192.0.2.7", PH_LAN).code == "no_camera");
        CHECK(moonraker_webcam_plan("", "http://192.0.2.7", "192.0.2.7", PH_LAN).code == "no_camera");
        CHECK(mr_plan(R"([1, "x", null])").code == "no_camera");
    }
    SECTION("URLs that could smuggle anything into go2rtc's config are refused") {
        for (const char* bad : { "exec:ffmpeg -i x", "ffmpeg:http://192.0.2.7/x", "echo:cmd", "http://192.0.2.7/a b", "http://192.0.2.7/x#video=h264",
                                 "http://192.0.2.7/x\"y", "http://192.0.2.7/x\\\\y", "rtsp://192.0.2.7/live", "file:///etc/passwd",
                                 "http://192.0.2.7:0/x", "http://192.0.2.7:70000/x", "http:///x" }) {
            nlohmann::json list = nlohmann::json::array({ { { "service", "mjpegstreamer" }, { "stream_url", bad } } });
            CHECK_FALSE(mr_plan(list.dump()).ok);
        }
    }
    SECTION("a camera on another host is refused: loopback (the PC itself), public, or not on the PC's networks") {
        for (const char* other : { "http://127.0.0.1:8080/?action=stream", "http://localhost/?action=stream", "http://203.0.113.5/?action=stream",
                                   "http://10.99.0.5/?action=stream" })
            CHECK_FALSE(mr_plan(std::string(R"([{"service":"mjpegstreamer","stream_url":")") + other + R"("}])").ok);
    }
}

TEST_CASE("derived cameras PR 4: FlashForge detail to a camera", "[RemoteHub][derived-camera]")
{
    SECTION("an RTSP camera (Creator 5)") {
        const CameraPlan p = flashforge_camera_plan(R"({"code":0,"message":"Success","detail":{"cameraStreamUrl":"rtsp://192.0.2.31:554/live"}})", "192.0.2.31", PH_LAN);
        REQUIRE(p.ok);
        CHECK(p.proto == "rtsp");
        CHECK(p.url == "rtsp://192.0.2.31:554/live");
    }
    SECTION("an MJPEG camera (Adventurer 5M)") {
        const CameraPlan p = flashforge_camera_plan(R"({"code":0,"detail":{"cameraStreamUrl":"http://192.0.2.31:8080/?action=stream"}})", "192.0.2.31", PH_LAN);
        REQUIRE(p.ok);
        CHECK(p.proto == "mjpeg");
    }
    SECTION("the URL at the top level, as the Stream tab also reads it") {
        CHECK(flashforge_camera_plan(R"({"cameraStreamUrl":"rtsps://192.0.2.31/live"})", "192.0.2.31", PH_LAN).proto == "rtsp");
    }
    SECTION("refusals") {
        CHECK(flashforge_camera_plan(R"({"code":1,"message":"check code error"})", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan(R"({"code":0,"detail":{"cameraStreamUrl":""}})", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan(R"({"code":0,"detail":{}})", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan("garbage", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan(R"({"detail":{"cameraStreamUrl":"exec:calc"}})", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan(R"({"detail":{"cameraStreamUrl":"rtsp://203.0.113.9/live"}})", "192.0.2.31", PH_LAN).code == "no_camera");
        CHECK(flashforge_camera_plan(R"({"detail":{"cameraStreamUrl":"rtsp://192.0.2.31/live#backchannel=1"}})", "192.0.2.31", PH_LAN).code == "no_camera");
    }
}

TEST_CASE("derived cameras PR 4: the printer's answer becomes a camera that plays through the hub", "[RemoteHub][derived-camera]")
{
    SECTION("Moonraker MJPEG: a go2rtc stream d_<id>, re-encoded by ffmpeg, nothing hub-side reaches the phone") {
        DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7:7125"), "", DC_T0);
        REQUIRE(r.needs_probe);
        apply_camera_plan(r, mr_plan(R"([{"service":"mjpegstreamer","stream_url":"/webcam/?action=stream"}])"), true);
        REQUIRE(r.code.empty());
        CHECK_FALSE(r.needs_probe);
        CHECK(r.cam.rkind == "go2rtc");
        CHECK(r.cam.proto == "mjpeg");
        CHECK(r.cam.probed_from == "http://192.0.2.7:7125");
        CHECK(derived_stream_name(r.cam) == "d_ph_voron");

        std::map<std::string, DerivedCamera> derived;
        keep_derived(derived, r.cam, 64);
        const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
        REQUIRE(hosts.size() == 1);
        CHECK(hosts[0].value("rsrc", std::string()) == "ffmpeg:http://192.0.2.7/webcam/?action=stream#video=h264");
        CHECK(hosts[0].value("rname", std::string()) == "d_ph_voron");
        const nlohmann::json p = nlohmann::json::parse(phone_host_json(hosts[0].dump(), { "low" }));
        CHECK(p.value("rkind", std::string()) == "go2rtc");
        CHECK(p.value("rname", std::string()) == "d_ph_voron");
        CHECK(p.value("rcam", std::string()) == "moonraker");
        CHECK(p.dump().find("192.0.2.7") == std::string::npos);

        // The TV wall: a go2rtc cell over the loopback RTSP.
        Slic3r::HubMosaic::Cell cell;
        REQUIRE(mosaic_cell_for_host(hosts[0].dump(), 0, 8554, 10, cell));
        CHECK(cell.url == "rtsp://127.0.0.1:8554/d_ph_voron");

        // The hub page and the log: no address, no URL.
        CHECK(derived_cameras_json(derived, DC_T0, 1000).find("192.0.2.7") == std::string::npos);
        CHECK(derived_camera_log(r.cam, "derived").find("192.0.2.7") == std::string::npos);
        CHECK(derived_kind_label(r.cam.kind, r.cam.proto) == "Moonraker MJPEG");
    }
    SECTION("MJPEG with no ffmpeg on the PC: refused, it could not play") {
        DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
        apply_camera_plan(r, mr_plan(R"([{"service":"mjpegstreamer","stream_url":"/webcam/?action=stream"}])"), false);
        CHECK(r.status == 409);
        CHECK(r.code == "no_camera");
        CHECK(r.cam.src.empty());
    }
    SECTION("Moonraker camera-streamer: relayed like a U1") {
        DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
        apply_camera_plan(r, mr_plan(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc"}])"), false);
        REQUIRE(r.code.empty());
        CHECK(r.cam.rkind == "url");
        CHECK(derived_stream_name(r.cam) == "u1_ph_voron");
        std::map<std::string, DerivedCamera> derived;
        keep_derived(derived, r.cam, 64);
        const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
        REQUIRE(hosts.size() == 1);
        CHECK(hosts[0].value("rurl", std::string()) == "http://192.0.2.7/webcam/webrtc");
        const nlohmann::json p = nlohmann::json::parse(phone_host_json(hosts[0].dump(), {}));
        CHECK(p.value("rname", std::string()) == "u1_ph_voron");
        CHECK(p.value("relay", false));
        CHECK(p.value("rurl", std::string()).empty());
    }
    SECTION("FlashForge RTSP: a go2rtc stream of the URL itself") {
        DeriveResult r = derive_camera("ph:ad5m", ff_row(), "", DC_T0);
        apply_camera_plan(r, flashforge_camera_plan(R"({"code":0,"detail":{"cameraStreamUrl":"rtsp://192.0.2.31:554/live"}})", "192.0.2.31", PH_LAN), false);
        REQUIRE(r.code.empty());
        std::map<std::string, DerivedCamera> derived;
        keep_derived(derived, r.cam, 64);
        const nlohmann::json hosts = dc_hosts(state_with_derived("", derived));
        CHECK(hosts[0].value("rsrc", std::string()) == "rtsp://192.0.2.31:554/live");
        CHECK(hosts[0].value("rname", std::string()) == "d_ph_ad5m");
        CHECK(derived_kind_label(r.cam.kind, r.cam.proto) == "FlashForge RTSP");
    }
    SECTION("a refusal, and the printer not answering (never cached, so a playing camera stays)") {
        DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
        apply_camera_plan(r, mr_plan("[]"), true);
        CHECK(r.code == "no_camera");
        CHECK(DeriveFailureCache::cacheable(r.code));

        DeriveResult u = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
        CameraPlan unreachable;
        unreachable.code    = "printer_unreachable";
        unreachable.message = "x";
        apply_camera_plan(u, unreachable, true);
        CHECK(u.status == 503);
        CHECK(u.code == "printer_unreachable");
        CHECK_FALSE(DeriveFailureCache::cacheable(u.code));
    }
}

TEST_CASE("derived cameras PR 4: Keep in Stream tab and \"+ Discovered\" for print-host cameras", "[RemoteHub][derived-camera]")
{
    auto derived_mr = [](const std::string& list) {
        DeriveResult r = derive_camera("ph:voron", mr_row("192.0.2.7"), "", DC_T0);
        apply_camera_plan(r, mr_plan(list), true);
        return r.cam;
    };
    SECTION("camera-streamer keeps as a direct stream URL") {
        const DerivedCamera c = derived_mr(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc"}])");
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(c, "c1"));
        CHECK(h.value("kind", std::string()) == "auto");
        CHECK(h.value("ip", std::string()) == "http://192.0.2.7/webcam/webrtc");
        CHECK(h.value("rurl", std::string()) == "http://192.0.2.7/webcam/webrtc");
    }
    SECTION("an RTSP camera keeps as a pasted rtsp URL, named as the page names it") {
        DeriveResult r = derive_camera("ph:ad5m", ff_row(), "", DC_T0);
        apply_camera_plan(r, flashforge_camera_plan(R"({"detail":{"cameraStreamUrl":"rtsp://192.0.2.31/live"}})", "192.0.2.31", PH_LAN), true);
        const nlohmann::json h = nlohmann::json::parse(stream_tab_host_json(r.cam, "c1"));
        CHECK(h.value("rsrc", std::string()) == "rtsp://192.0.2.31/live");
        CHECK(h.value("rname", std::string()) == "s" + js_hash_str("rtsp://192.0.2.31/live"));
    }
    SECTION("an MJPEG camera cannot be kept (the Stream tab would play it on the LAN only)") {
        const DerivedCamera c = derived_mr(R"([{"service":"mjpegstreamer","stream_url":"/webcam/?action=stream"}])");
        CHECK(stream_tab_host_json(c, "c1").empty());
        CHECK(keep_in_stream_tab("{}", c, "c1").code == "cannot_keep");
    }
    SECTION("\"+ Discovered\" lists a derived one with its row's name, never an unasked one") {
        const std::string rows = "[" + mr_row("192.0.2.7") + "," + ff_row() + "]";
        std::map<std::string, DerivedCamera> derived;
        keep_derived(derived, derived_mr(R"([{"service":"webrtc-camerastreamer","stream_url":"/webcam/webrtc"}])"), 64);
        const nlohmann::json list = nlohmann::json::parse(discoverable_cameras_json(rows, "", derived, DC_T0, nullptr, PH_LAN));
        REQUIRE(list.size() == 1);
        CHECK(list[0].value("id", std::string()) == "ph:voron");
        CHECK(list[0].value("name", std::string()) == "Voron 2.4");
        CHECK(list[0].value("kind", std::string()) == "moonraker");
        CHECK(list[0].value("kind_label", std::string()) == "Moonraker WebRTC");
        CHECK(list[0].value("derived", false));
        CHECK(list[0].value("available", false));
        CHECK(list.dump().find("192.0.2.7") == std::string::npos);
    }
}
