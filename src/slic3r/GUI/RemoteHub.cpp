// The hub process (see RemoteHub.hpp). The server itself is wx-free (Boost.Asio, libcurl via
// Http, nlohmann::json, the OS); only the tray icon at the bottom of this file uses wx, with its
// own minimal wxApp (never GUI_App) created by run_server().
#include "RemoteHub.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "BambuCamRelay.hpp"
#include "ElegooCamRelay.hpp"
#include "RemoteNotify.hpp"
#include "RemotePaintV1.hpp"
#include "RemoteSliceV1.hpp"
#include "WebPush.hpp"
#include "AppPush.hpp"
#include "HubEventDedupe.hpp"
#include "BambuCloudWatch.hpp" // a Bambu row's age is its report's, not only the poll's
#include "BambuNetInfo.hpp"    // camera_address: a Bambu row's camera address (derived cameras)
#include "libslic3r/libslic3r.h" // SLIC3R_APP_KEY: the slicer's settings file the hub reads a saved access code from
#include "HubPushOwner.hpp"
#include "GcodeArchive.hpp" // normalize_printer: the Reprint list's printer names
#include "SnapmakerLan.hpp" // the LAN cards a "connect" record may belong to
#include "U1AccountRows.hpp" // which window reads the Snapmaker account's printers
#include "SkipObjects.hpp" // PAIR_FEATURE: skip objects v1
#include "PrinterRowsBridge.hpp" // remove_files: the phone's Remove with no slicer window open
#include "slic3r/Utils/PrintHostDevices.hpp" // derived cameras: a print host's type and saved API key / check code
#include "slic3r/Utils/PrintersMonitor.hpp" // removal_plan: what removing a row means
#include "slic3r/Utils/HubAddresses.hpp" // which of this PC's addresses a phone is told about
#include "HMS.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/ServerLifetime.hpp"
#include "slic3r/Utils/HubHandover.hpp"
#include "slic3r/Utils/PrivateHubRules.hpp"
#include "common_func/PrivateHubGuard.hpp"
#include "slic3r/Utils/WinFirewall.hpp"
#include "slic3r/Utils/TailscaleCli.hpp" // where the CLI lives per platform, and the POSIX way to run it
#include "slic3r/Utils/HubPlatform.hpp"   // go2rtc/ffmpeg lookup, macOS/Linux firewall, port holder, route, keep-alive, child processes
#include "slic3r/Utils/HubQuit.hpp"
#include "slic3r/Utils/HubPairing.hpp"    // LAN discovery: the TXT record, pairing requests, known-phone reconnect
#include "slic3r/Utils/HubAnnounce.hpp"   // LAN discovery: the OS mDNS registration
#include "slic3r/Utils/WorkListStore.hpp"   // the Work List's store and its /hub/worklist routes
#include "slic3r/Utils/WorkListPhone.hpp"   // PR 9: the app's /r/<token>/worklist routes (D13)
#include "slic3r/Utils/WorkListDispatcher.hpp" // PR 10: the hidden dispatcher's rules
#include "slic3r/Utils/HubMoonrakerThumb.hpp" // a printer's own job picture when the archive has none
#include "slic3r/Utils/HubMosaic.hpp"     // the TV wall's camera mosaic (one H.264 stream per page)       // SIGTERM/SIGINT/SIGHUP -> the tray's Quit, and the shutdown safety net

#include <boost/asio.hpp>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

// The hub identity (design_hosted_relay.md section 2) is an Ed25519 key pair, minted and kept by
// the same OpenSSL that WebPush's VAPID keys and AppPush's APNs signing already use - no new
// dependency, and EVP_PKEY_ED25519 has been in every OpenSSL we build against since 1.1.1.
#include <openssl/evp.h>
#include <openssl/sha.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <initializer_list>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <random>
#include <sstream>
#include <thread>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <mstcpip.h>
#  include <iphlpapi.h>
#  include <netioapi.h>
#  include <windows.h>
#  include <psapi.h>
#  pragma comment(lib, "iphlpapi.lib")
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <signal.h>
#  include <sys/file.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include <wx/app.h>
#include <wx/dialog.h>
#include <wx/icon.h>
#include <wx/image.h>
#include <wx/init.h>
#include <wx/menu.h>
#include <wx/msgdlg.h>
#include <wx/notifmsg.h>
#include <wx/taskbar.h>
#include <wx/button.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#ifdef __APPLE__
#include "slic3r/Utils/MacDarkMode.hpp" // mac_make_accessory_app, mac_activate_app
#endif
#include <wx/timer.h>
#include <wx/utils.h>

#ifndef _WIN32
#  include <arpa/inet.h>
#  include <ifaddrs.h>
#  include <net/if.h>
#  include <netinet/in.h>
#endif

namespace Slic3r {
namespace GUI {
namespace RemoteHub {

namespace asio = boost::asio;
namespace fs   = boost::filesystem;
using tcp      = asio::ip::tcp;
using json     = nlohmann::json;

static const int         HUB_PORT           = 13640;
// This process runs a hub of its own, an agent's test copy's (namespace PrivateHub at the end of this file). Set once
// at start-up, only in agent test mode; false in every other process.
static std::atomic<bool> s_private_hub { false };
// The stream player is served by the hub itself (resources/web/orca/player.html plus verbatim
// copies of go2rtc's two scripts); only its WebSocket goes on to go2rtc, with the hub's
// credentials attached. go2rtc's own API is never reachable from a browser.
static const char* const PLAYER_PAGE = "/stream.html";
static const char* const PLAYER_JS[] = { "/video-stream.js", "/video-rtc.js" };
static const char* const GO2RTC_WS   = "/api/ws";
// ServerLifetime tag of a viewer tunnel on /api/ws: this prefix + the go2rtc stream name it plays.
static const char GO2RTC_VIEWER_TAG[] = "go2rtc:";
static const size_t      MAX_API_BODY       = 64 * 1024;
static const uint64_t    MAX_UPLOAD         = 2ull * 1024 * 1024 * 1024;
static const int         IDLE_EXIT_SECONDS  = 60;
// How long shutdown() waits for connection and helper threads once it has shut their sockets.
// Past it the server is left alive for them rather than destroyed underneath them.
static const int         SHUTDOWN_DRAIN_MS  = 3000;
// Where the remote-access card sends people who have no Tailscale yet (the download page for the
// platform this hub runs on, TailscaleCli::download_url), and where the one error nobody can fix
// from this PC (tailnet-wide HTTPS certificates) is actually switched on.
static const char* const TAILSCALE_DNS_ADMIN_URL = "https://login.tailscale.com/admin/dns";
// Request hygiene. The head cap is generous for a browser (cookies + a long referer) and small
// enough that a dribbling client cannot grow the buffer. The connection caps leave room for a
// phone with six live camera WebSockets plus its polling, several times over; the admin listener
// only ever talks to this PC's slicer instances and its own page.
static const size_t      MAX_HEAD           = 16 * 1024;
static const int         HEAD_TIMEOUT_S     = 10;   // to read the request head
static const int         BODY_TIMEOUT_S     = 30;   // between reads of a body we buffer
static const int         UPLOAD_TIMEOUT_S   = 120;  // between reads of an upload (phones stall)
static const int         WRITE_TIMEOUT_S    = 30;   // a peer that stops reading a plain response
static const int         TUNNEL_WRITE_S     = 120;  // ... and one that stops reading a video stream
static const int         MAX_CONNECTIONS    = 128;  // main listener
static const int         MAX_ADMIN_CONNECTIONS = 64;
// Uploads (<datadir>/hub/uploads) are scratch: the hub keeps them under a total quota and drops
// the oldest, but never one younger than an hour (it may still be opening in a slicer).
static const uint64_t    UPLOAD_QUOTA       = 1ull * 1024 * 1024 * 1024;
static const long long   UPLOAD_MIN_AGE_S   = 3600;
// A slicer instance is a full wxWidgets + OpenGL process; a phone must not be able to fork the PC.
static const int         MAX_INSTANCES      = 6;
// Printer events (RemoteEvents.hpp): how many the hub keeps, and how many of those it writes back
// to disk so a hub restart does not lose the last hour of a print.
static const size_t      MAX_EVENTS         = 200;
// The last-known printer status the hub keeps for itself, so /summary and /state can answer with
// no slicer window open at all (the app's follow-up 2). The hub polls each live instance's own
// /api/printers on this cadence, merges the rows by printer id and remembers them in
// <datadir>/hub/printers.json; a row nobody has refreshed since is served with its age, marked
// stale, rather than withheld. STALE_AFTER_MS only decides the `stale` flag - the row is served
// either way, because a status from an hour ago is still what the printer was last seen doing.
static const int         PRINTERS_POLL_MS   = 10000;
static const long long   PRINTERS_STALE_MS  = 30000;
static const size_t      MAX_CACHED_PRINTERS = 64;
// Derived cameras (tests/design_app_add_camera.md): dropped after 12 h with no viewer and no ask,
// at most MAX_CACHED_PRINTERS of them, and at most DERIVE_PER_MINUTE new derives a minute.
static const long long   DERIVED_IDLE_MS    = 12LL * 60 * 60 * 1000;
static const size_t      DERIVE_PER_MINUTE  = 6;
// A refused derive (no access code, LAN Liveview off, ...) is answered from memory for this long.
static const long long   DERIVE_FAILURE_TTL_MS = 30 * 1000;
// A remembered row whose printer the slicer no longer lists (a removed printer, a test printer a
// test copy reported) goes once it has been missing from every live window's `configured` list for
// this long. The grace covers a window that has just started and not yet read its Bambu cloud list.
static const long long   PRINTERS_PRUNE_GRACE_MS = 5 * 60 * 1000;

// ------------------------------------------------------------------ paths ----

std::string hub_dir()       { return (fs::path(data_dir()) / "hub").string(); }
std::string instances_dir() { return (fs::path(hub_dir()) / "instances").string(); }
std::string removed_printers_path() { return (fs::path(hub_dir()) / "removed_printers.json").string(); }
std::string printer_aliases_path() { return (fs::path(hub_dir()) / "printer_aliases.json").string(); }
std::string uploads_dir()   { return (fs::path(hub_dir()) / "uploads").string(); }
std::string saves_dir()     { return (fs::path(hub_dir()) / "saves").string(); }
static std::string hub_json_path()     { return (fs::path(hub_dir()) / "hub.json").string(); }
// Held (an OS lock) by the hub process from its first moment to its last: one hub per data dir.
static std::string hub_lock_path()     { return (fs::path(hub_dir()) / "hub.lock").string(); }
// Left by a clean quit next to where hub.json was: why the hub quit ("tray", "request", "idle"), so
// a slicer that finds no hub can say which it was. Removed again when a hub starts.
static std::string last_exit_json_path() { return (fs::path(hub_dir()) / "last_exit.json").string(); }
static std::string streams_json_path() { return (fs::path(hub_dir()) / "streams.json").string(); }
static std::string settings_json_path() { return (fs::path(hub_dir()) / "settings.json").string(); } // survives a hub quit (hub.json does not)
static std::string events_json_path()   { return (fs::path(hub_dir()) / "events.json").string(); }   // the printer-event ring, likewise
static std::string printers_json_path() { return (fs::path(hub_dir()) / "printers.json").string(); } // the last-known printer status, likewise

static void ensure_dirs()
{
    boost::system::error_code ec;
    for (const std::string& d : { hub_dir(), instances_dir(), uploads_dir(), saves_dir() })
        fs::create_directories(d, ec);
}

static std::string read_file(const std::string& path)
{
    boost::nowide::ifstream f(path, std::ios::binary);
    if (!f) return "";
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

static bool write_file(const std::string& path, const std::string& data)
{
    // A name of its own per write: two writers of one file never share (and truncate) a temp file.
    static std::atomic<unsigned> s_seq { 0 };
#ifdef _WIN32
    const unsigned long pid = (unsigned long) ::GetCurrentProcessId();
#else
    const unsigned long pid = (unsigned long) ::getpid();
#endif
    const std::string tmp = path + ".tmp." + std::to_string(pid) + "." + std::to_string(++s_seq);
    {
        boost::nowide::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << data;
    }
    boost::system::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) { // rename over an open file can fail on Windows: write in place instead
        boost::nowide::ofstream f(path, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f << data;
        fs::remove(tmp, ec);
    }
    return true;
}

// ---------------------------------------------------------------- helpers ----

static bool is_private_v4(const asio::ip::address& a)
{
    if (!a.is_v4()) return false;
    const uint32_t v = a.to_v4().to_uint();
    return (v >> 24) == 10 || (v >> 24) == 127 || (v >> 20) == 0xAC1 || (v >> 16) == 0xC0A8 || (v >> 16) == 0xA9FE;
}

static std::string percent_encode(const std::string& s)
{
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (Slic3r::is_ascii_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char) c;
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

static std::string percent_decode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char) s[i + 1]) && std::isxdigit((unsigned char) s[i + 2])) {
            out += (char) std::stoi(s.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else if (s[i] == '+') out += ' ';
        else out += s[i];
    }
    return out;
}

static std::string query_param(const std::string& query, const std::string& key)
{
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        std::string kv = query.substr(pos, amp - pos);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.substr(0, eq) == key) return percent_decode(kv.substr(eq + 1));
        pos = amp + 1;
    }
    return "";
}

static std::string cookie_value(const std::string& cookie_header, const std::string& name)
{
    size_t pos = 0;
    while (pos < cookie_header.size()) {
        size_t semi = cookie_header.find(';', pos);
        if (semi == std::string::npos) semi = cookie_header.size();
        std::string kv = cookie_header.substr(pos, semi - pos);
        size_t b = kv.find_first_not_of(' ');
        if (b != std::string::npos) kv = kv.substr(b);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.substr(0, eq) == name) return kv.substr(eq + 1);
        pos = semi + 1;
    }
    return "";
}

static bool valid_token(const std::string& t)
{
    return t.size() >= 10 && t.size() <= 32 && t.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") == std::string::npos;
}

// Compare a secret without an early exit, so a wrong value takes the same time whatever prefix
// it got right. The lengths are compared normally (they are not the secret) and an empty value
// never matches - an unset token or secret must not authenticate anybody.
static bool ct_equal(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty() || a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= (unsigned char) (a[i] ^ b[i]);
    return diff == 0;
}

// The phone link's token, straight from the OS CSPRNG (std::random_device; a seeded mt19937 has
// only as much entropy as its seed). Rejection sampling keeps the 32 symbols equally likely.
static std::string random_token()
{
    static const char alphabet[] = "abcdefghijkmnpqrstuvwxyz23456789"; // no 0/o/1/l look-alikes
    const unsigned    n     = (unsigned) sizeof(alphabet) - 1;
    const unsigned    limit = 256u - (256u % n); // 256 % 32 == 0 today; correct if the alphabet changes
    std::random_device rd;
    std::string        t;
    while (t.size() < 14) {
        const unsigned v = rd() & 0xffu;
        if (v >= limit) continue;
        t += alphabet[v % n];
    }
    return t;
}

static long long now_unix() { return (long long) std::time(nullptr); }

static std::string timestamp_compact()
{
    std::time_t t = std::time(nullptr);
    std::tm tm {};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

static std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char) Slic3r::ascii_tolower(c); });
    return s;
}

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static std::string to_hex(const unsigned char* p, size_t n)
{
    static const char* hx = "0123456789abcdef";
    std::string        s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) { s += hx[p[i] >> 4]; s += hx[p[i] & 15]; }
    return s;
}


static std::string json_error(const std::string& msg)
{
    json j;
    j["error"] = msg;
    return j.dump();
}

static const char* status_text(int status)
{
    switch (status) {
    case 200: return "200 OK";                   case 202: return "202 Accepted";
    case 302: return "302 Found";                case 400: return "400 Bad Request";
    case 403: return "403 Forbidden";            case 415: return "415 Unsupported Media Type";
    case 404: return "404 Not Found";            case 409: return "409 Conflict";
    case 413: return "413 Payload Too Large";    case 502: return "502 Bad Gateway";
    case 410: return "410 Gone";                 case 429: return "429 Too Many Requests";
    case 503: return "503 Service Unavailable";  default:  return "500 Internal Server Error";
    }
}

// This PC's network adapters as the hub's address rules (HubAddresses.hpp) see them. Empty when the
// system would not say; lan_ips() then does what it did before adapters were looked at.
#ifdef _WIN32
static std::string narrow_utf8(const wchar_t* w)
{
    if (!w || !*w) return std::string();
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return std::string();
    std::string s((size_t) n - 1, '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

static std::vector<HubAddresses::Adapter> host_adapters()
{
    std::vector<HubAddresses::Adapter> out;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER | GAA_FLAG_INCLUDE_GATEWAYS;
    ULONG size = 16 * 1024, rc = ERROR_BUFFER_OVERFLOW;
    std::vector<unsigned char> buf;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.assign(size, 0);
        rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (const IP_ADAPTER_ADDRESSES* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        HubAddresses::Adapter ad;
        ad.name        = narrow_utf8(a->FriendlyName);
        ad.description = narrow_utf8(a->Description);
        ad.if_type     = (unsigned) a->IfType;
        ad.up          = a->OperStatus == IfOperStatusUp;
        ad.loopback    = a->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        ad.has_gateway = a->FirstGatewayAddress != nullptr;
        for (const IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char text[INET_ADDRSTRLEN] = {};
            if (::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, text, sizeof(text)))
                ad.ipv4.push_back(text);
        }
        out.push_back(std::move(ad));
    }
    return out;
}
#else
static std::vector<HubAddresses::Adapter> host_adapters()
{
    std::vector<HubAddresses::Adapter> out;
    struct ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0 || !list) return out;
    for (const struct ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_name || !i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        auto it = std::find_if(out.begin(), out.end(), [&](const HubAddresses::Adapter& a) { return a.name == i->ifa_name; });
        if (it == out.end()) {
            HubAddresses::Adapter ad;
            ad.name     = i->ifa_name;
            ad.up       = (i->ifa_flags & IFF_UP) != 0 && (i->ifa_flags & IFF_RUNNING) != 0;
            ad.loopback = (i->ifa_flags & IFF_LOOPBACK) != 0;
            out.push_back(std::move(ad));
            it = out.end() - 1;
        }
        char text[INET_ADDRSTRLEN] = {};
        if (::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr, text, sizeof(text)))
            it->ipv4.push_back(text);
    }
    ::freeifaddrs(list);
    return out;
}
#endif

// This PC's own IPv4 networks (address + prefix) on adapters that are up, loopback left out: what
// a derived Bambu camera's address must be on before the hub offers it the access code
// (Testing::lan_camera_address_ok).
static std::vector<Testing::Ipv4Subnet> host_ipv4_subnets()
{
    std::vector<Testing::Ipv4Subnet> out;
#ifdef _WIN32
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024, rc = ERROR_BUFFER_OVERFLOW;
    std::vector<unsigned char> buf;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.assign(size, 0);
        rc = ::GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (const IP_ADAPTER_ADDRESSES* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (const IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char text[INET_ADDRSTRLEN] = {};
            if (::inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, text, sizeof(text)))
                out.push_back({ text, (int) u->OnLinkPrefixLength });
        }
    }
#else
    struct ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0 || !list) return out;
    for (const struct ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask) continue;
        if ((i->ifa_flags & IFF_UP) == 0 || (i->ifa_flags & IFF_LOOPBACK) != 0) continue;
        char text[INET_ADDRSTRLEN] = {};
        if (!::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr, text, sizeof(text))) continue;
        uint32_t mask = ntohl(reinterpret_cast<const sockaddr_in*>(i->ifa_netmask)->sin_addr.s_addr);
        int prefix = 0;
        while (mask & 0x80000000u) { ++prefix; mask <<= 1; }
        out.push_back({ text, prefix });
    }
    ::freeifaddrs(list);
#endif
    return out;
}

#ifdef _WIN32
// The address of the interface that owns the 0.0.0.0/0 route with the best metric (VPNs
// usually route through 0.0.0.0/1 + 128.0.0.0/1, so this stays the real LAN adapter).
static std::string default_route_ipv4_win()
{
    std::string           out;
    PMIB_IPFORWARD_TABLE2 routes = nullptr;
    if (GetIpForwardTable2(AF_INET, &routes) != NO_ERROR || !routes) return out;
    ULONG best_if = 0, best_metric = ~0UL;
    for (ULONG i = 0; i < routes->NumEntries; ++i) {
        const MIB_IPFORWARD_ROW2& r = routes->Table[i];
        if (r.DestinationPrefix.PrefixLength != 0) continue;
        MIB_IPINTERFACE_ROW iface = {};
        iface.Family              = AF_INET;
        iface.InterfaceIndex      = r.InterfaceIndex;
        ULONG metric = r.Metric + (GetIpInterfaceEntry(&iface) == NO_ERROR ? iface.Metric : 0);
        if (metric < best_metric) { best_metric = metric; best_if = r.InterfaceIndex; }
    }
    FreeMibTable(routes);
    if (best_if == 0) return out;
    PMIB_UNICASTIPADDRESS_TABLE addrs = nullptr;
    if (GetUnicastIpAddressTable(AF_INET, &addrs) != NO_ERROR || !addrs) return out;
    for (ULONG i = 0; i < addrs->NumEntries; ++i) {
        const MIB_UNICASTIPADDRESS_ROW& a = addrs->Table[i];
        if (a.InterfaceIndex == best_if && a.DadState == IpDadStatePreferred) {
            char buf[INET_ADDRSTRLEN] = {};
            if (inet_ntop(AF_INET, (void*) &a.Address.Ipv4.sin_addr, buf, sizeof(buf))) out = buf;
            break;
        }
    }
    FreeMibTable(addrs);
    return out;
}
#endif

// Defined with the tailscale code below; declared here for the route lookup.
static bool run_capture(const std::vector<std::string>& args, std::string& out, int& exit_code, int timeout_ms,
                        bool* timed_out = nullptr, const std::function<bool(const std::string&)>& stop_early = nullptr);

#ifndef _WIN32
// The first address of the interface that carries the default route, like default_route_ipv4_win().
// Linux reads /proc/net/route; macOS has no such file, so `route -n get default` is asked, at most
// once every 10 seconds (lan_ips() is called when the link is rebuilt, not per request, but a laptop
// changes networks and this keeps the cost bounded either way).
static std::string default_route_ipv4_posix(const std::vector<HubAddresses::Adapter>& adapters)
{
    static std::mutex                                  mtx;
    static std::chrono::steady_clock::time_point       at;
    static std::string                                 cached_iface;
    static bool                                        have = false;
    std::string                                        iface;
    {
        std::lock_guard<std::mutex> lock(mtx);
        if (have && std::chrono::steady_clock::now() - at < std::chrono::seconds(10)) iface = cached_iface;
        else {
#  ifdef __linux__
            iface = HubPlatform::default_iface_from_proc_net_route(HubPlatform::read_file_posix("/proc/net/route"));
#  else
            std::string out; int code = 0;
            if (run_capture({ "/sbin/route", "-n", "get", "default" }, out, code, 3000) && code == 0)
                iface = HubPlatform::default_iface_from_route_get(out);
#  endif
            cached_iface = iface;
            at           = std::chrono::steady_clock::now();
            have         = true;
        }
    }
    return HubPlatform::preferred_ipv4_for_iface(adapters, iface);
}
#endif

static std::vector<std::string> lan_ips()
{
    // What a phone can actually be on the same network as: the Wi-Fi / Ethernet adapters (and the
    // Tailscale one, last), never WSL, Hyper-V, Docker, VM host-only or VPN-client adapters. The
    // default-route address leads. When the system will not list adapters, `adapters` is empty and
    // the two older sources below are used as they were, unfiltered.
    const std::vector<HubAddresses::Adapter> adapters = host_adapters();
    std::string                              preferred;
#ifdef _WIN32
    preferred = default_route_ipv4_win();
#else
    preferred = default_route_ipv4_posix(adapters);
#endif
    std::vector<std::string> out    = HubAddresses::candidate_ips(adapters, preferred);
    const auto               usable = [&](const std::string& a) { return adapters.empty() || std::find(out.begin(), out.end(), a) != out.end(); };
    if (adapters.empty() && !preferred.empty()) out.push_back(preferred);
    try {
        asio::io_context      ioc;
        asio::ip::udp::socket s(ioc);
        s.open(asio::ip::udp::v4());
        s.connect(asio::ip::udp::endpoint(asio::ip::make_address_v4("8.8.8.8"), 53)); // sends nothing
        const std::string a = s.local_endpoint().address().to_string();
        if (a != "0.0.0.0" && usable(a) && std::find(out.begin(), out.end(), a) == out.end()) out.push_back(a);
    } catch (...) {}
    try {
        asio::io_context ioc;
        tcp::resolver    r(ioc);
        for (const auto& e : r.resolve(asio::ip::host_name(), "")) {
            const auto a = e.endpoint().address();
            if (a.is_v4() && !a.is_loopback()) {
                const std::string s = a.to_string();
                if (usable(s) && std::find(out.begin(), out.end(), s) == out.end()) out.push_back(s);
            }
        }
    } catch (...) {}
    return out;
}

// ------------------------------------------------------------ processes ----

static bool pid_alive(long pid)
{
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) pid);
    if (!h) return false;
    DWORD code = 0;
    const bool alive = ::GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    ::CloseHandle(h);
    return alive;
#else
    return ::kill((pid_t) pid, 0) == 0;
#endif
}

static long current_pid()
{
#ifdef _WIN32
    return (long) ::GetCurrentProcessId();
#else
    return (long) ::getpid();
#endif
}

static std::string current_exe()
{
#ifdef __linux__
    // Inside an AppImage, start the AppImage, not the unpacked binary.
    if (const char* appimage = std::getenv("APPIMAGE"); appimage && *appimage) return appimage;
#endif
    boost::system::error_code ec;
    return boost::dll::program_location(ec).string();
}

#ifdef _WIN32
static std::wstring widen(const std::string& s)
{
    if (s.empty()) return L"";
    int n = ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int) s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int) s.size(), &w[0], n);
    return w;
}

static std::wstring quote_arg(const std::wstring& a)
{
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring out = L"\"";
    size_t       bs  = 0;
    for (wchar_t c : a) {
        if (c == L'\\') { ++bs; continue; }
        if (c == L'"') { out.append(bs * 2 + 1, L'\\'); out += c; bs = 0; continue; }
        out.append(bs, L'\\'); bs = 0;
        out += c;
    }
    out.append(bs * 2, L'\\');
    return out + L"\"";
}
#endif

static const bool k_case_insensitive_paths =
#ifdef _WIN32
    true;
#else
    false;
#endif

// The path with junctions and symlinks followed (Windows: the final path of the open file, without
// the \?\ prefix), or the path itself when it cannot be resolved (the file is gone). The install
// folders are reached through a junction (C:\Dev\EdgeSlicerBuilds\current), so the launch path of
// two builds can be the same string while the files differ; the real path tells them apart.
#ifdef _WIN32
static std::string real_path_w(const std::wstring& w)
{
    if (w.empty()) return std::string();
    HANDLE h = ::CreateFileW(w.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        wchar_t buf[2048];
        const DWORD n = ::GetFinalPathNameByHandleW(h, buf, (DWORD) (sizeof(buf) / sizeof(buf[0])), VOLUME_NAME_DOS);
        ::CloseHandle(h);
        if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) {
            // GetFinalPathNameByHandle answers with an extended-length prefix: \\?\C:\dir or \\?\UNC\server\share.
            std::wstring out(buf, n);
            if (out.rfind(L"\\\\?\\UNC\\", 0) == 0) out = L"\\" + out.substr(7);
            else if (out.rfind(L"\\\\?\\", 0) == 0) out = out.substr(4);
            return boost::nowide::narrow(out);
        }
    }
    return boost::nowide::narrow(w);
}
#endif

// The executable this process runs from, as hub.json and /hub/info report it and as another
// instance compares it. Resolved once. "" when it cannot be read or is not valid UTF-8 (hub.json is
// JSON): "" never leads to a handover.
static const std::string& own_exe_identity()
{
    static const std::string id = [] {
        std::string out;
#ifdef _WIN32
        wchar_t buf[2048];
        const DWORD n = ::GetModuleFileNameW(nullptr, buf, (DWORD) (sizeof(buf) / sizeof(buf[0])));
        if (n > 0 && n < sizeof(buf) / sizeof(buf[0])) out = real_path_w(std::wstring(buf, n));
#else
        out = current_exe();
        boost::system::error_code ec;
        const fs::path            c = fs::canonical(fs::path(out), ec);
        if (!ec) out = c.string();
#endif
        return HubHandover::is_valid_utf8(out) ? out : std::string();
    }();
    return id;
}

// The image path the OS has for a running pid, "" when it cannot be read or this platform has no
// cheap way. Only used for a hub too old to report its own exe (Windows: QueryFullProcessImageName).
static std::string process_image_path(long pid)
{
    if (pid <= 0) return std::string();
#ifdef _WIN32
    HANDLE h = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD) pid);
    if (!h) return std::string();
    wchar_t    buf[2048];
    DWORD      n  = (DWORD) (sizeof(buf) / sizeof(buf[0]));
    const BOOL ok = ::QueryFullProcessImageNameW(h, 0, buf, &n);
    ::CloseHandle(h);
    if (!ok || n == 0) return std::string();
    return real_path_w(std::wstring(buf, n));
#else
    // macOS proc_pidpath, Linux /proc/<pid>/exe (not inside an AppImage: its image path is the
    // mount, not the file a slicer launches, so it is not comparable and stays empty).
    std::string p = HubPlatform::process_image_path_posix(pid);
    if (p.empty()) return p;
    boost::system::error_code ec;
    const fs::path            c = fs::canonical(fs::path(p), ec);
    return ec ? p : c.string();
#endif
}

// Set by HubServer::spawn_slicer() for the slicer instances the hub starts (hidden ones, and the
// service-mode supervisor's). They inherit it and must never ask their own hub to step aside.
static const char* const ENV_HUB_CHILD = "EDGESLICER_HUB_CHILD";
static bool              started_by_hub()
{
    const char* v = std::getenv(ENV_HUB_CHILD);
    return v != nullptr && *v != '\0';
}

// Start a process that outlives us. `env` entries are added to the child's environment;
// `job` (Windows Job Object handle) ties the child to OUR lifetime instead. `process_out` (Windows)
// receives the child's process handle, for a caller that may have to stop exactly that process
// later without trusting a pid that could have been reused; the caller closes it.
static long spawn_process(const std::vector<std::string>& args, const std::vector<std::pair<std::string, std::string>>& env,
                          bool hide_console, void* job, void** process_out = nullptr)
{
    if (Slic3r::AgentTestMode::refuse("starting a hub helper program")) return 0;
    if (process_out) *process_out = nullptr;
#ifdef _WIN32
    std::wstring cmd;
    for (const std::string& a : args) {
        if (!cmd.empty()) cmd += L' ';
        cmd += quote_arg(widen(a));
    }
    std::vector<std::pair<std::wstring, std::wstring>> saved;
    for (const auto& kv : env) {
        wchar_t old[4096] = {};
        DWORD   n         = ::GetEnvironmentVariableW(widen(kv.first).c_str(), old, 4096);
        saved.emplace_back(widen(kv.first), n > 0 && n < 4096 ? std::wstring(old) : std::wstring());
        ::SetEnvironmentVariableW(widen(kv.first).c_str(), widen(kv.second).c_str());
    }
    STARTUPINFOW        si = {};
    PROCESS_INFORMATION pi = {};
    si.cb                  = sizeof(si);
    DWORD flags            = CREATE_UNICODE_ENVIRONMENT | (hide_console ? CREATE_NO_WINDOW : 0);
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    BOOL ok = FALSE;
    if (!job) {
        // Leave any job we are in, so the child is not killed together with us.
        std::vector<wchar_t> buf2 = buf;
        ok = ::CreateProcessW(nullptr, buf2.data(), nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
    }
    if (!ok)
        ok = ::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi);
    for (const auto& kv : saved)
        ::SetEnvironmentVariableW(kv.first.c_str(), kv.second.empty() ? nullptr : kv.second.c_str());
    if (!ok) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: CreateProcess failed (" << ::GetLastError() << ") for " << args.front();
        return 0;
    }
    if (job) ::AssignProcessToJobObject((HANDLE) job, pi.hProcess);
    ::CloseHandle(pi.hThread);
    if (process_out) *process_out = pi.hProcess;
    else ::CloseHandle(pi.hProcess);
    return (long) pi.dwProcessId;
#else
    (void) hide_console; (void) job;
    // Double fork: the grandchild is re-parented to init, so nobody has to reap it.
    int pipefd[2];
    if (::pipe(pipefd) != 0) return 0;
    pid_t child = ::fork();
    if (child < 0) { ::close(pipefd[0]); ::close(pipefd[1]); return 0; }
    if (child == 0) {
        ::close(pipefd[0]);
        ::setsid();
        pid_t grand = ::fork();
        if (grand == 0) {
            ::close(pipefd[1]);
            for (const auto& kv : env) ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
            std::vector<char*> argv;
            for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            ::execv(args.front().c_str(), argv.data());
            ::_exit(127);
        }
        long gp = (long) grand;
        (void) !::write(pipefd[1], &gp, sizeof(gp));
        ::_exit(0);
    }
    ::close(pipefd[1]);
    long gp = 0;
    (void) !::read(pipefd[0], &gp, sizeof(gp));
    ::close(pipefd[0]);
    int status = 0;
    ::waitpid(child, &status, 0);
    return gp;
#endif
}

// ---- hub.lock: one hub per data dir ----
// The hub takes an exclusive lock on hub.lock before it does anything else and keeps it until the
// process ends; an exit, a crash and a kill all release it. A second hub, however it was started
// (two slicers at once, a slicer that gave up on a slow hub and spawned another, a gate), cannot
// take it and exits. Checking hub.json or /hub/info instead was racy: a hub that is still starting
// has written neither. The pid goes into the file for whoever wants to know which process holds
// it; on Windows the lock sits on a byte 2 GiB in, far past that text, because a locked range
// cannot be read and readers fetch in buffers (PowerShell's Get-Content failed on a lock at 4096).
#ifdef _WIN32
static HANDLE      s_hub_lock    = INVALID_HANDLE_VALUE;
static const DWORD HUB_LOCK_BYTE = 0x80000000u;
#else
static int s_hub_lock = -1;
#endif

enum class LockTry { Taken, Busy, Error };

// `keep`: the hub taking it for good. Otherwise a probe: take it and let go at once, which tells
// "held" from "free" without ever making a starting hub fail (it retries for LOCK_RETRY_MS).
static LockTry try_hub_lock(bool keep)
{
#ifdef _WIN32
    HANDLE h = ::CreateFileW(widen(hub_lock_path()).c_str(), keep ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, keep ? OPEN_ALWAYS : OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return LockTry::Error;
    OVERLAPPED ov = {};
    ov.Offset     = HUB_LOCK_BYTE;
    if (!::LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(h);
        return err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING ? LockTry::Busy : LockTry::Error;
    }
    if (keep) {
        s_hub_lock = h; // never closed: the process ending is what releases it
        return LockTry::Taken;
    }
    ::UnlockFileEx(h, 0, 1, 0, &ov);
    ::CloseHandle(h);
    return LockTry::Taken;
#else
    const int fd = ::open(hub_lock_path().c_str(), keep ? (O_RDWR | O_CREAT | O_CLOEXEC) : (O_RDONLY | O_CLOEXEC), 0644);
    if (fd < 0) return LockTry::Error;
    if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
        const int err = errno;
        ::close(fd);
        return err == EWOULDBLOCK ? LockTry::Busy : LockTry::Error;
    }
    if (keep) {
        s_hub_lock = fd; // O_CLOEXEC: the slicers this hub starts do not inherit it
        return LockTry::Taken;
    }
    ::flock(fd, LOCK_UN);
    ::close(fd);
    return LockTry::Taken;
#endif
}

// Record who holds it, once taken.
static void write_hub_lock_owner()
{
    nlohmann::json j;
    j["pid"] = current_pid();
    j["exe"] = own_exe_identity();
    const std::string text = j.dump() + "\n";
#ifdef _WIN32
    if (s_hub_lock == INVALID_HANDLE_VALUE) return;
    DWORD      n  = 0;
    OVERLAPPED ov = {}; // offset 0
    ::WriteFile(s_hub_lock, text.data(), (DWORD) text.size(), &n, &ov);
    LARGE_INTEGER end;
    end.QuadPart = (LONGLONG) text.size();
    ::SetFilePointerEx(s_hub_lock, end, nullptr, FILE_BEGIN);
    ::SetEndOfFile(s_hub_lock);
#else
    if (s_hub_lock < 0) return;
    (void) !::ftruncate(s_hub_lock, 0);
    (void) !::pwrite(s_hub_lock, text.data(), text.size(), 0);
#endif
}

static long hub_lock_owner_pid()
{
    try {
        return nlohmann::json::parse(read_file(hub_lock_path())).value("pid", 0L);
    } catch (...) {}
    return 0;
}

struct HubLockState
{
    bool held { false };
    long pid { 0 }; // 0: held, but the owner has not written itself in yet
};

// What a slicer sees: is a hub (starting or running) holding the lock, and which pid.
static HubLockState hub_lock_state()
{
    HubLockState s;
    if (try_hub_lock(false) != LockTry::Busy) return s; // free, or no file: nobody holds it
    s.held = true;
    s.pid  = hub_lock_owner_pid();
    return s;
}

// The hub's side: take it, riding out a slicer's probe that happens to hold it for a moment.
// Busy when another hub has it (`holder` its pid, if it wrote one). Error when no lock can be made
// at all (a read-only data dir, a file system without locks): the caller starts anyway, which is
// how the hub ran before the lock existed. Runs before the log is set up, so it logs nothing.
static LockTry take_hub_lock(long& holder)
{
    holder           = 0;
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(HubHandover::LOCK_RETRY_MS);
    for (;;) {
        const LockTry t = try_hub_lock(true);
        if (t == LockTry::Taken) write_hub_lock_owner();
        if (t != LockTry::Busy) return t;
        if (std::chrono::steady_clock::now() >= until) {
            holder = hub_lock_owner_pid();
            return LockTry::Busy;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

// ------------------------------------------------------------ HTTP bits ----

// Every connection is served on its own detached thread, so a peer that stops talking must not
// be able to hold one for ever. These are blocking sockets: a receive timeout is what makes a
// stalled read fail instead of parking the thread, and 0 puts it back to "wait as long as it
// takes" for the long-lived tunnels (WebSocket, MJPEG, the U1 relay).
static void set_socket_timeout(tcp::socket& s, int option, int seconds)
{
    if (!s.is_open()) return;
#ifdef _WIN32
    DWORD ms = (DWORD) seconds * 1000;
    ::setsockopt(s.native_handle(), SOL_SOCKET, option, (const char*) &ms, sizeof(ms));
#else
    struct timeval tv { seconds, 0 };
    ::setsockopt(s.native_handle(), SOL_SOCKET, option, &tv, sizeof(tv));
#endif
}
static void set_read_timeout(tcp::socket& s, int seconds) { set_socket_timeout(s, SO_RCVTIMEO, seconds); }
// A peer that stops reading fills our send buffer; without this the write parks the thread.
static void set_write_timeout(tcp::socket& s, int seconds) { set_socket_timeout(s, SO_SNDTIMEO, seconds); }

// A tunnel has no timeout (a camera can be quiet for a while), so keep-alive probes are what
// tell us the phone went away - without them a lost Wi-Fi connection holds two threads until
// the OS default of two hours.
static void set_keepalive(tcp::socket& s, int idle_seconds)
{
    if (!s.is_open()) return;
    boost::system::error_code ig;
    s.set_option(asio::socket_base::keep_alive(true), ig);
#ifdef _WIN32
    struct tcp_keepalive ka = { 1, (ULONG) idle_seconds * 1000, 5000 };
    DWORD                out = 0;
    ::WSAIoctl(s.native_handle(), SIO_KEEPALIVE_VALS, &ka, sizeof(ka), nullptr, 0, &out, nullptr, nullptr);
#else
    HubPlatform::set_tcp_keepalive_posix(s.native_handle(), idle_seconds);
#endif
}

// How many connections each listener is serving right now; the cap answers 503 beyond it so a
// flood cannot exhaust threads or handles.
struct ConnCount
{
    std::atomic<int> n { 0 };
};

class ConnGuard
{
public:
    ConnGuard(ConnCount& c, int limit) : m_c(c) { m_ok = ++m_c.n <= limit; }
    ~ConnGuard() { --m_c.n; }
    bool ok() const { return m_ok; }
private:
    ConnCount& m_c;
    bool       m_ok { false };
};

struct Request
{
    std::string method, target, path, query, head, pending, cookies, file_name;
    std::string host, secret, sec_fetch_site, content_type; // Host, X-Hub-Secret, Sec-Fetch-Site, Content-Type (lower-cased where compared)
    std::string ts_login, fwd_proto; // Tailscale-User-Login, X-Forwarded-Proto: set by Tailscale Serve, trusted from loopback only
    // Set by phase 1's relay for a stream it re-injected on loopback, so that the trust rule above
    // can tell it apart from a genuine Serve connection. Always false today; the rule is already
    // written to honour it (Testing::trusted_proxy_headers).
    bool        via_relay { false };
    // Serve's own marks on what it forwards (X-Forwarded-For / -Host / -Proto) and on a Funnel
    // request (Tailscale-Funnel-Request). Only believed from loopback, like ts_login.
    bool        forwarded { false }, funnel { false };
    size_t      content_length { 0 };
};

static bool read_request(tcp::socket& client, Request& r)
{
    // Bounded and deadlined: a client that dribbles bytes without ever finishing the head hits
    // either the buffer limit (read_until then fails) or the receive timeout, and the connection
    // is dropped instead of growing without limit.
    set_read_timeout(client, HEAD_TIMEOUT_S);
    set_write_timeout(client, WRITE_TIMEOUT_S);
    asio::streambuf req(MAX_HEAD);
    boost::system::error_code ec;
    asio::read_until(client, req, "\r\n\r\n", ec);
    if (ec) return false;
    std::string head(asio::buffers_begin(req.data()), asio::buffers_end(req.data()));
    const size_t head_end = head.find("\r\n\r\n") + 4;
    r.pending             = head.substr(head_end);
    head.resize(head_end);
    r.head = head;
    std::istringstream first(head.substr(0, head.find("\r\n")));
    std::string        version;
    first >> r.method >> r.target >> version;
    size_t pos = head.find("\r\n") + 2;
    while (pos < head_end - 2) {
        size_t      nl   = head.find("\r\n", pos);
        std::string line = head.substr(pos, nl - pos);
        size_t      colon = line.find(':');
        if (colon != std::string::npos) {
            std::string key = lower(line.substr(0, colon));
            std::string val = line.substr(colon + 1);
            size_t b = val.find_first_not_of(' ');
            val = b == std::string::npos ? "" : val.substr(b);
            if (key == "cookie") r.cookies = val;
            else if (key == "content-length") r.content_length = (size_t) std::max(0LL, std::atoll(val.c_str()));
            else if (key == "x-file-name") r.file_name = val;
            else if (key == "host") r.host = lower(val);
            else if (key == "x-hub-secret") r.secret = val;
            else if (key == "sec-fetch-site") r.sec_fetch_site = lower(val);
            else if (key == "content-type") r.content_type = lower(val);
            else if (key == "tailscale-user-login") r.ts_login = val;
            else if (key == "x-forwarded-proto") { r.fwd_proto = lower(val); r.forwarded = true; }
            else if (key == "x-forwarded-for" || key == "x-forwarded-host") r.forwarded = true;
            else if (key == "tailscale-funnel-request") r.funnel = true;
        }
        pos = nl + 2;
    }
    const size_t q = r.target.find('?');
    r.path         = q == std::string::npos ? r.target : r.target.substr(0, q);
    r.query        = q == std::string::npos ? "" : r.target.substr(q + 1);
    return !r.method.empty();
}

static void write_all(tcp::socket& s, const std::string& data)
{
    boost::system::error_code ec;
    asio::write(s, asio::buffer(data), ec);
}

static void respond(tcp::socket& s, int status, const std::string& type, const std::string& body, const std::string& extra_headers = "")
{
    std::ostringstream o;
    // nosniff so a body the hub relays (an uploaded name, a printer's answer) can never be
    // re-interpreted as script; no-referrer because the phone's token is in the path and the page
    // loads printer pages in iframes.
    o << "HTTP/1.1 " << status_text(status) << "\r\n"
      << "Content-Type: " << type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: no-store\r\n"
      << "X-Content-Type-Options: nosniff\r\n"
      << "Referrer-Policy: no-referrer\r\n"
      << extra_headers
      << "Connection: close\r\n\r\n"
      << body;
    write_all(s, o.str());
    // A request rejected before its body was read still has that body in flight. Closing now makes
    // Windows answer the unread bytes with RST, and the client sees a connection reset instead of
    // the 4xx it was sent (the gates hit this as a random status 0). Half-close and drain what is
    // left, briefly and bounded, so the response reaches the client whole.
    boost::system::error_code ig;
    s.shutdown(tcp::socket::shutdown_send, ig);
    s.non_blocking(true, ig);
    char       sink[16384];
    size_t     drained  = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (drained < (4u << 20) && std::chrono::steady_clock::now() < deadline) {
        const size_t n = s.read_some(boost::asio::buffer(sink), ig);
        if (ig == boost::asio::error::would_block) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); ig.clear(); continue; }
        if (ig || n == 0) break; // EOF: the client has closed its side
        drained += n;
    }
    s.non_blocking(false, ig);
}

static void respond_json(tcp::socket& s, int status, const std::string& body) { respond(s, status, "application/json", body); }

// A page or script the hub serves from <resources>/web/orca. read_file() answers "" for a file it
// cannot open, and the callers used to send that as a 200 with an empty body: a hub whose install
// folder had been deleted under it (a leftover process from a removed test copy) served blank
// camera pages and said nothing. This reads the file and, when it is missing or empty, logs the
// full path once per asset and answers 503 with a page that says what is wrong, instead.
// `rel` is relative to web/orca, no leading slash. Returns false when it has already answered.
static bool serve_web_asset(tcp::socket& s, const std::string& rel, std::string& out,
                            const std::string& extra_headers = "")
{
    const std::string path = resources_dir() + "/web/orca/" + rel;
    out = read_file(path);
    if (!out.empty()) return true;
    static std::mutex            m;
    static std::set<std::string> logged;
    bool                         first;
    {
        std::lock_guard<std::mutex> lock(m);
        first = logged.insert(rel).second;
    }
    if (first)
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: the web asset " << path << " is missing or empty, so the hub cannot serve it. "
                                 << "This hub is probably running from an install folder that was moved or deleted - "
                                 << "restart it from a current install.";
    respond(s, 503, "text/html; charset=utf-8",
            "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
            "<title>Hub pages missing</title></head><body style=\"font:16px sans-serif;margin:2em;background:#222;color:#eee\">"
            "<h2>This hub cannot find its web pages</h2>"
            "<p>The file <code>" + rel + "</code> is missing from the install folder this hub is running from, "
            "so this page and the cameras on it cannot load.</p>"
            "<p>On the PC, close this hub and start it again from the current EdgeSlicer install (the hub log has the full path).</p>"
            "</body></html>",
            extra_headers);
    return false;
}

// A 200 the phone may keep: an archive record's preview, which never changes under its URL. The
// same headers as respond() except the cache line (private: the URL carries the phone's token).
static void respond_cacheable(tcp::socket& s, const std::string& type, const std::string& body)
{
    std::ostringstream o;
    o << "HTTP/1.1 200 OK\r\n"
      << "Content-Type: " << type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << "Cache-Control: private, max-age=604800, immutable\r\n"
      << "X-Content-Type-Options: nosniff\r\n"
      << "Referrer-Policy: no-referrer\r\n"
      << "Connection: close\r\n\r\n"
      << body;
    write_all(s, o.str());
    boost::system::error_code ig;
    s.shutdown(tcp::socket::shutdown_send, ig);
}

// Make the upstream close after this response (unless it is a WebSocket upgrade), so the
// browser cannot reuse the spliced connection for a request that belongs to us.
static std::string force_close(const std::string& head)
{
    std::string out;
    bool        upgrade = false;
    size_t      pos     = 0;
    while (pos < head.size()) {
        size_t nl = head.find("\r\n", pos);
        if (nl == std::string::npos) nl = head.size();
        std::string line = head.substr(pos, nl - pos);
        std::string key  = lower(line.substr(0, std::min<size_t>(11, line.size())));
        if (key.compare(0, 8, "upgrade:") == 0) upgrade = true;
        if (key.compare(0, 11, "connection:") != 0 && !line.empty()) out += line + "\r\n";
        pos = nl + 2;
    }
    if (upgrade) return head;
    return out + "Connection: close\r\n\r\n";
}

static void pump(tcp::socket& from, tcp::socket& to)
{
    char                      buf[16384];
    boost::system::error_code ec;
    for (;;) {
        size_t n = from.read_some(asio::buffer(buf), ec);
        if (ec) break;
        asio::write(to, asio::buffer(buf, n), ec);
        if (ec) break;
    }
    boost::system::error_code ig;
    to.shutdown(tcp::socket::shutdown_both, ig);
    from.shutdown(tcp::socket::shutdown_both, ig);
}

// Splice the client onto 127.0.0.1:<port>, replaying the (rewritten) request head first.
// Works for plain responses and WebSocket upgrades alike.
// Run a command to completion and capture what it prints (the tailscale CLI; on Windows also netstat
// and friends). True when it ran to completion; false when it could not be started or had to be
// killed for taking longer than `timeout_ms`. Off Windows this is TailscaleCli::run_capture_posix.
//
// `timed_out` (optional) is set when the false was a timeout rather than "could not start".
// `stop_early` (optional) is shown all the output so far after every read; when it returns true the
// command is killed at once (a `tailscale serve` that printed the admin-console link it is now
// waiting on) and the call returns false with `timed_out` unset.
static bool run_capture(const std::vector<std::string>& args, std::string& out, int& exit_code, int timeout_ms,
                        bool* timed_out, const std::function<bool(const std::string&)>& stop_early)
{
    if (Slic3r::AgentTestMode::refuse("running a helper program")) return false;
    out.clear();
    exit_code = -1;
    if (timed_out) *timed_out = false;
#ifdef _WIN32
    std::wstring cmd;
    for (const std::string& a : args) {
        if (!cmd.empty()) cmd += L' ';
        cmd += quote_arg(widen(a));
    }
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!::CreatePipe(&rd, &wr, &sa, 0)) return false;
    ::SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {};
    si.cb          = sizeof(si);
    si.dwFlags     = STARTF_USESTDHANDLES;
    si.hStdOutput  = wr;
    si.hStdError   = wr;
    PROCESS_INFORMATION  pi = {};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');
    const BOOL ok = ::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, nullptr, &si, &pi);
    ::CloseHandle(wr);
    if (!ok) { ::CloseHandle(rd); return false; }
    std::atomic<bool> stopped { false };
    std::thread reader([&]() {
        char  b[4096];
        DWORD n = 0;
        while (::ReadFile(rd, b, sizeof(b), &n, nullptr) && n > 0) {
            out.append(b, n);
            if (stop_early && !stopped && stop_early(out)) stopped = true;
        }
    });
    DWORD w = WAIT_TIMEOUT;
    if (!stop_early) {
        w = ::WaitForSingleObject(pi.hProcess, (DWORD) timeout_ms);
    } else {
        const ULONGLONG deadline = ::GetTickCount64() + (ULONGLONG) timeout_ms;
        do {
            w = ::WaitForSingleObject(pi.hProcess, 50);
        } while (w == WAIT_TIMEOUT && !stopped && ::GetTickCount64() < deadline);
    }
    if (w != WAIT_OBJECT_0) ::TerminateProcess(pi.hProcess, 1);
    reader.join();
    if (timed_out) *timed_out = w != WAIT_OBJECT_0 && !stopped;
    DWORD code = 1;
    ::GetExitCodeProcess(pi.hProcess, &code);
    exit_code = (int) code;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    ::CloseHandle(rd);
    return w == WAIT_OBJECT_0;
#else
    // cli_environment(): without it the macOS Tailscale app's binary starts its GUI instead of
    // answering as the CLI (see there). Only Tailscale reads it, so every helper run can carry it.
    return TailscaleCli::run_capture_posix(args, out, exit_code, timeout_ms, 1024 * 1024, timed_out, stop_early,
                                           TailscaleCli::cli_environment(TailscaleCli::current_platform()));
#endif
}

// ---- A child process whose stdout is read as it runs (the camera mosaic's ffmpeg) ----------
// run_capture() collects a command's whole output after it ends; the mosaic needs the opposite: an
// ffmpeg that runs for as long as somebody watches, its raw H.264 read off stdout and passed on as
// it arrives. stderr is kept (the last few KB) for the log when it fails. kill() may be called from
// another thread; read() then returns 0.
class StreamProc
{
public:
    StreamProc() = default;
    StreamProc(const StreamProc&) = delete;
    StreamProc& operator=(const StreamProc&) = delete;
    ~StreamProc() { kill(); wait_reap(); }

    // `job` (Windows): the Job Object that ties the child to the hub (go2rtc's), or null.
    // `with_stdin`: the child reads what write() sends (the mosaic encoder's raw frames);
    // otherwise its stdin is empty.
    bool start(const std::vector<std::string>& args, void* job, bool with_stdin = false)
    {
        if (Slic3r::AgentTestMode::refuse("running a helper program")) return false;
#ifdef _WIN32
        std::wstring cmd;
        for (const std::string& a : args) {
            if (!cmd.empty()) cmd += L' ';
            cmd += quote_arg(widen(a));
        }
        SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
        HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
        if (!::CreatePipe(&out_r, &out_w, &sa, 1 << 20)) return false;
        if (!::CreatePipe(&err_r, &err_w, &sa, 0)) { ::CloseHandle(out_r); ::CloseHandle(out_w); return false; }
        ::SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        ::SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
        HANDLE in_r = nullptr, in_w = nullptr;
        if (with_stdin) {
            if (!::CreatePipe(&in_r, &in_w, &sa, 1 << 20)) {
                ::CloseHandle(out_r); ::CloseHandle(out_w); ::CloseHandle(err_r); ::CloseHandle(err_w);
                return false;
            }
            ::SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        }
        // The child inherits exactly its own pipe ends. The mosaic starts several of these at once
        // (a feeder per camera, the encoder, the cards), and a plain bInheritHandles=TRUE would
        // hand each child the other children's pipe ends that happen to be open at that moment:
        // a feeder whose camera died then never reads as ended, because a sibling still holds its
        // stdout open.
        HANDLE inherit[3];
        DWORD  n_inherit = 0;
        inherit[n_inherit++] = out_w;
        inherit[n_inherit++] = err_w;
        if (in_r) inherit[n_inherit++] = in_r;
        SIZE_T attr_size = 0;
        ::InitializeProcThreadAttributeList(nullptr, 1, 0, &attr_size);
        std::vector<char> attr_buf(attr_size);
        auto attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr_buf.data());
        const bool inited = attr_size > 0 && ::InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size);
        const bool listed = inited && ::UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, n_inherit * sizeof(HANDLE),
                                                        nullptr, nullptr);
        STARTUPINFOEXW six = {};
        STARTUPINFOW&  si  = six.StartupInfo;
        si.cb         = listed ? sizeof(six) : sizeof(si);
        si.dwFlags    = STARTF_USESTDHANDLES;
        si.hStdInput  = in_r;
        si.hStdOutput = out_w;
        si.hStdError  = err_w;
        if (listed) six.lpAttributeList = attrs;
        PROCESS_INFORMATION  pi = {};
        std::vector<wchar_t> buf(cmd.begin(), cmd.end());
        buf.push_back(L'\0');
        const BOOL ok = ::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, TRUE,
                                         CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED |
                                             (listed ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                         nullptr, nullptr, &si, &pi);
        if (inited) ::DeleteProcThreadAttributeList(attrs);
        ::CloseHandle(out_w);
        ::CloseHandle(err_w);
        if (in_r) ::CloseHandle(in_r);
        if (!ok) { ::CloseHandle(out_r); ::CloseHandle(err_r); if (in_w) ::CloseHandle(in_w); return false; }
        if (job) ::AssignProcessToJobObject((HANDLE) job, pi.hProcess); // dies with the hub
        ::ResumeThread(pi.hThread);
        ::CloseHandle(pi.hThread);
        m_proc = pi.hProcess;
        m_out  = out_r;
        m_err  = err_r;
        m_in   = in_w;
        m_err_reader = std::thread([this]() {
            char  b[2048];
            DWORD n = 0;
            while (::ReadFile((HANDLE) m_err, b, sizeof(b), &n, nullptr) && n > 0) append_err(b, n);
        });
        return true;
#else
        (void) job;
        int out_p[2], err_p[2], in_p[2] = { -1, -1 };
        if (::pipe(out_p) != 0) return false;
        if (::pipe(err_p) != 0) { ::close(out_p[0]); ::close(out_p[1]); return false; }
        if (with_stdin && ::pipe(in_p) != 0) {
            ::close(out_p[0]); ::close(out_p[1]); ::close(err_p[0]); ::close(err_p[1]);
            return false;
        }
        const pid_t pid = ::fork();
        if (pid < 0) {
            ::close(out_p[0]); ::close(out_p[1]); ::close(err_p[0]); ::close(err_p[1]);
            if (in_p[0] >= 0) { ::close(in_p[0]); ::close(in_p[1]); }
            return false;
        }
        if (pid == 0) {
            ::dup2(out_p[1], 1);
            ::dup2(err_p[1], 2);
            ::close(out_p[0]); ::close(out_p[1]); ::close(err_p[0]); ::close(err_p[1]);
            if (in_p[0] >= 0) {
                ::dup2(in_p[0], 0);
                ::close(in_p[0]); ::close(in_p[1]);
            } else {
                const int devnull = ::open("/dev/null", O_RDONLY);
                if (devnull >= 0) { ::dup2(devnull, 0); ::close(devnull); }
            }
            std::vector<char*> argv;
            for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
            argv.push_back(nullptr);
            ::execv(args.front().c_str(), argv.data());
            ::_exit(127);
        }
        ::close(out_p[1]);
        ::close(err_p[1]);
        if (in_p[0] >= 0) ::close(in_p[0]);
        m_pid  = pid;
        m_fd   = out_p[0];
        m_efd  = err_p[0];
        m_ifd  = in_p[1];
        m_err_reader = std::thread([this]() {
            char b[2048];
            for (;;) {
                const ssize_t n = ::read(m_efd, b, sizeof(b));
                if (n <= 0) break;
                append_err(b, (size_t) n);
            }
        });
        return true;
#endif
    }

    // Up to `cap` bytes of stdout; 0 at the end (the process ended or was killed).
    size_t read(char* buf, size_t cap)
    {
#ifdef _WIN32
        DWORD n = 0;
        if (!m_out || !::ReadFile((HANDLE) m_out, buf, (DWORD) cap, &n, nullptr)) return 0;
        return (size_t) n;
#else
        if (m_fd < 0) return 0;
        for (;;) {
            const ssize_t n = ::read(m_fd, buf, cap);
            if (n < 0 && errno == EINTR) continue;
            return n > 0 ? (size_t) n : 0;
        }
#endif
    }

    // All of `n` bytes to the child's stdin (started with_stdin); false once it is gone.
    bool write(const char* data, size_t n)
    {
#ifdef _WIN32
        while (n > 0) {
            DWORD w = 0;
            if (!m_in || !::WriteFile((HANDLE) m_in, data, (DWORD) std::min<size_t>(n, 1u << 20), &w, nullptr) || w == 0) return false;
            data += w;
            n -= w;
        }
        return true;
#else
        while (n > 0) {
            if (m_ifd < 0) return false;
            const ssize_t w = ::write(m_ifd, data, n);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) return false; // EPIPE: SIGPIPE is ignored by the hub
            data += w;
            n -= (size_t) w;
        }
        return true;
#endif
    }

    void kill()
    {
        std::lock_guard<std::mutex> lock(m_kill_mutex);
#ifdef _WIN32
        if (m_proc && !m_killed) ::TerminateProcess((HANDLE) m_proc, 1);
#else
        if (m_pid > 0 && !m_killed) ::kill(m_pid, SIGKILL);
#endif
        m_killed = true;
    }

    std::string err_tail()
    {
        std::lock_guard<std::mutex> lock(m_err_mutex);
        return m_err_text;
    }

private:
    void append_err(const char* b, size_t n)
    {
        std::lock_guard<std::mutex> lock(m_err_mutex);
        m_err_text.append(b, n);
        if (m_err_text.size() > 4096) m_err_text.erase(0, m_err_text.size() - 4096);
    }

    void wait_reap()
    {
#ifdef _WIN32
        if (m_proc) ::WaitForSingleObject((HANDLE) m_proc, 5000);
        if (m_err_reader.joinable()) m_err_reader.join();
        if (m_out) ::CloseHandle((HANDLE) m_out);
        if (m_err) ::CloseHandle((HANDLE) m_err);
        if (m_in) ::CloseHandle((HANDLE) m_in);
        if (m_proc) ::CloseHandle((HANDLE) m_proc);
        m_out = m_err = m_in = m_proc = nullptr;
#else
        if (m_pid > 0) { int st = 0; ::waitpid(m_pid, &st, 0); }
        if (m_err_reader.joinable()) m_err_reader.join();
        if (m_fd >= 0) ::close(m_fd);
        if (m_efd >= 0) ::close(m_efd);
        if (m_ifd >= 0) ::close(m_ifd);
        m_pid = -1;
        m_fd = m_efd = m_ifd = -1;
#endif
    }

#ifdef _WIN32
    void* m_proc = nullptr;
    void* m_out  = nullptr;
    void* m_err  = nullptr;
    void* m_in   = nullptr;
#else
    pid_t m_pid = -1;
    int   m_fd  = -1;
    int   m_efd = -1;
    int   m_ifd = -1;
#endif
    bool        m_killed = false;
    std::mutex  m_kill_mutex;
    std::mutex  m_err_mutex;
    std::string m_err_text;
    std::thread m_err_reader;
};

// ---- The camera mosaic's pipeline (the TV wall; see "Camera mosaic" below and HubMosaic.hpp) ----
// One small ffmpeg per live cell decodes its camera into raw frames at the cell's size (a feeder);
// a compositor thread puts the latest frame of every cell into the canvas at a steady rate and
// writes it into ONE encoder ffmpeg; a reader thread passes the encoder's H.264 to whoever reads it
// (go2rtc's /relay/mosaic connection) and keeps the latest GOP for the next one to connect.
//
// Startup is what this is built for. The encoder never waits on a camera: its first keyframe shows
// a "Connecting..." card per cell, each camera appears when its own first frame arrives, and one
// that fails becomes an "Offline" card (tried again with backoff) without disturbing the rest.
// The hub starts the pipeline when the TV asks for a page, before go2rtc connects, so the cameras
// connect while the TV's player is still setting up, and keeps it MOSAIC_LINGER_S after the last
// viewer left (a page turn, a look at one camera and back) - then it stops by itself, so the GPU
// encoder is never left running for nobody.
//
// Timing (ms after the TV's request) goes to the hub log as "RemoteHub: mosaic +<ms> ...": no
// URLs there, they carry printer addresses and access codes.
static const int MOSAIC_LINGER_S = 30;

class MosaicPipeline
{
public:
    using Clock = std::chrono::steady_clock;

    // One reader of the encoded stream (a /relay/mosaic connection).
    struct Sub
    {
        std::mutex              m;
        std::condition_variable cv;
        std::string             q;
        bool                    closed = false;
    };

    MosaicPipeline(std::string ff, void* job, const HubMosaic::Spec& spec, Clock::time_point asked)
        : m_ff(std::move(ff)), m_job(job), m_spec(spec), m_asked(asked), m_last_active(Clock::now())
    {}
    MosaicPipeline(const MosaicPipeline&)            = delete;
    MosaicPipeline& operator=(const MosaicPipeline&) = delete;
    ~MosaicPipeline() { stop(); }

    // The encoder and every thread; false when the encoder did not even start.
    bool start()
    {
        const HubMosaic::Spec spec = page();
        if (!m_enc.start(HubMosaic::encoder_args_raw(m_ff, spec), m_job, true)) {
            m_halted = true;
            return false;
        }
        m_started = Clock::now();
        log_at("encoder " + std::string(HubMosaic::encoder_name(spec.encoder)) + " started");
        m_reader     = std::thread([this]() { read_encoder(); });
        m_compositor = std::thread([this]() { composite(); });
        std::lock_guard<std::mutex> lock(m_page_mutex);
        start_page_locked();
        return true;
    }

    // Idempotent; never from one of this pipeline's own threads.
    void stop()
    {
        halt(false);
        std::vector<std::unique_ptr<Feed>> feeds;
        std::vector<std::thread>           aux;
        {
            std::lock_guard<std::mutex> lock(m_page_mutex);
            feeds.swap(m_feeds);
            aux.swap(m_aux);
        }
        for (auto& f : feeds) f->halt();
        for (auto& f : feeds) if (f->th.joinable()) f->th.join();
        for (auto& t : aux) if (t.joinable()) t.join();
        if (m_compositor.joinable()) m_compositor.join();
        if (m_reader.joinable()) m_reader.join();
    }

    bool running() const { return !m_halted; }
    // The encoder ended by itself (not stopped): a GPU encoder that refused, say.
    bool encoder_failed() const { return m_enc_failed; }
    // ... and did so within a few seconds or before its first keyframe.
    bool failed_early() const { return m_enc_failed && (!m_keyframe || m_ran_ms < 5000); }
    std::string encoder_errors() { return m_enc.err_tail(); }

    // Whether `s` can be shown by this encoder as it is (only the cells differ).
    bool same_output(const HubMosaic::Spec& s) const
    {
        std::lock_guard<std::mutex> lock(m_page_mutex);
        return s.size.w == m_spec.size.w && s.size.h == m_spec.size.h && HubMosaic::clamp_fps(s.fps) == HubMosaic::clamp_fps(m_spec.fps) &&
               s.kbps == m_spec.kbps && s.encoder == m_spec.encoder;
    }

    // A new page on the running encoder: the old feeders go, the new ones start; the stream (and
    // the TV's player) carries on.
    void set_page(const HubMosaic::Spec& spec, Clock::time_point asked)
    {
        std::vector<std::unique_ptr<Feed>> old;
        {
            std::lock_guard<std::mutex> lock(m_page_mutex);
            old.swap(m_feeds);
            m_spec  = spec;
            m_asked = asked;
            start_page_locked();
        }
        for (auto& f : old) f->halt();
        for (auto& f : old) if (f->th.joinable()) f->th.join();
        touch();
    }

    void touch()
    {
        std::lock_guard<std::mutex> lock(m_sub_mutex);
        m_last_active = Clock::now();
    }

    std::shared_ptr<Sub> subscribe()
    {
        auto s = std::make_shared<Sub>();
        std::lock_guard<std::mutex> lock(m_sub_mutex);
        s->q = m_cache.data(); // the latest keyframe on: a picture at once
        s->closed = m_halted;
        m_subs.push_back(s);
        m_last_active = Clock::now();
        return s;
    }

    void unsubscribe(const std::shared_ptr<Sub>& s)
    {
        std::lock_guard<std::mutex> lock(m_sub_mutex);
        m_subs.erase(std::remove(m_subs.begin(), m_subs.end(), s), m_subs.end());
        m_last_active = Clock::now();
    }

    long long ms_since_asked() const
    {
        std::lock_guard<std::mutex> lock(m_page_mutex);
        return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - m_asked).count();
    }

    void log_at(const std::string& what) const
    {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: mosaic +" << ms_since_asked() << " ms: " << what;
    }

private:
    // One live cell's camera: its ffmpeg, retried with backoff while the page is up.
    struct Feed
    {
        HubMosaic::Cell         cell;
        HubMosaic::Rect         rect;
        int                     index = 0;
        std::mutex              m; // guards proc, frame, live, offline
        std::condition_variable cv;
        std::unique_ptr<StreamProc> proc;
        std::vector<unsigned char> frame; // the latest whole frame (rect-sized yuv420p)
        bool                    live    = false;
        bool                    offline = false;
        bool                    stop    = false;
        std::thread             th;

        void halt()
        {
            std::lock_guard<std::mutex> lock(m);
            stop = true;
            if (proc) proc->kill();
            cv.notify_all();
        }
    };

    static const char* kind_name(const HubMosaic::Cell& c) { return c.kind == HubMosaic::CellKind::Rtsp ? "rtsp" : "mjpeg"; }

    HubMosaic::Spec page() const
    {
        std::lock_guard<std::mutex> lock(m_page_mutex);
        return m_spec;
    }

    // m_page_mutex held: feeders for the live cells of m_spec, and the cards rendered.
    void start_page_locked()
    {
        ++m_page_gen;
        m_card_connecting.reset();
        m_card_offline.reset();
        for (int i = 0; i < m_spec.layout.cells() && i < (int) m_spec.cells.size(); ++i) {
            const HubMosaic::Cell& c = m_spec.cells[i];
            if (c.kind != HubMosaic::CellKind::Rtsp && c.kind != HubMosaic::CellKind::Mjpeg) continue;
            auto f   = std::make_unique<Feed>();
            f->cell  = c;
            f->rect  = HubMosaic::cell_rect(m_spec.layout, m_spec.size, i);
            f->index = i;
            Feed* raw = f.get();
            f->th     = std::thread([this, raw]() { feed(*raw); });
            m_feeds.push_back(std::move(f));
        }
        const HubMosaic::Spec spec = m_spec;
        const unsigned        gen  = m_page_gen;
        m_aux.emplace_back([this, spec, gen]() { render_cards(spec, gen); });
    }

    // The "Connecting..." and "Offline" canvases of this page (one ffmpeg frame each).
    void render_cards(const HubMosaic::Spec spec, unsigned gen)
    {
        const size_t n = HubMosaic::i420_size(spec.size.w, spec.size.h);
        auto render = [&](const char* note) -> std::shared_ptr<std::vector<unsigned char>> {
            StreamProc p;
            if (!p.start(HubMosaic::card_args(m_ff, spec, note), m_job)) return nullptr;
            auto   buf = std::make_shared<std::vector<unsigned char>>(n);
            size_t got = 0;
            while (got < n && !m_halted) {
                const size_t r = p.read((char*) buf->data() + got, n - got);
                if (r == 0) break;
                got += r;
            }
            return got == n ? buf : nullptr;
        };
        auto connecting = render(HubMosaic::NOTE_CONNECTING);
        {
            std::lock_guard<std::mutex> lock(m_page_mutex);
            if (m_page_gen != gen) return;
            m_card_connecting = connecting;
        }
        auto offline = render(HubMosaic::NOTE_OFFLINE);
        std::lock_guard<std::mutex> lock(m_page_mutex);
        if (m_page_gen == gen) m_card_offline = offline;
    }

    void feed(Feed& f)
    {
        const size_t n        = HubMosaic::i420_size(f.rect.w, f.rect.h);
        // An Elegoo CC1 has a viewer limit: the relay said it was free when the page was set; a
        // failure is not retried in a loop (D12), the next page request asks again.
        const bool   retry    = f.cell.url.find("/elegoo") == std::string::npos;
        int          failures = 0;
        bool         first    = true;
        std::vector<unsigned char> buf(n);
        // Lock order is m_page_mutex, then Feed::m (the compositor's): nothing below takes the
        // page lock (log_at does) while holding f.m.
        const std::vector<std::string> args = HubMosaic::feeder_args(m_ff, f.cell, f.rect, m_spec_font());
        while (!m_halted) {
            auto proc = std::make_unique<StreamProc>();
            const auto t_spawn = Clock::now();
            {
                std::lock_guard<std::mutex> lock(f.m);
                if (f.stop) return;
                if (!proc->start(args, m_job)) {
                    f.offline = true;
                    return;
                }
                f.proc = std::move(proc);
            }
            StreamProc* p   = f.proc.get();
            size_t      got = 0;
            for (;;) {
                const size_t r = p->read((char*) buf.data() + got, n - got);
                if (r == 0) break;
                got += r;
                if (got < n) continue;
                got = 0;
                {
                    std::lock_guard<std::mutex> lock(f.m);
                    f.frame.swap(buf);
                    if (buf.size() != n) buf.resize(n);
                    f.live    = true;
                    f.offline = false;
                }
                if (first) {
                    first = false;
                    log_at("cell " + std::to_string(f.index) + " (" + kind_name(f.cell) + ") first frame, " +
                           std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_spawn).count()) +
                           " ms after its ffmpeg started");
                }
            }
            const long long ran = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t_spawn).count();
            {
                std::lock_guard<std::mutex> lock(f.m);
                f.live    = false;
                f.offline = true;
                if (f.stop || m_halted) return;
            }
            failures = ran > 30000 ? 1 : failures + 1;
            const int wait = HubMosaic::retry_delay_ms(failures);
            // The ffmpeg's own words may hold the camera URL (address, access code): not logged.
            log_at("cell " + std::to_string(f.index) + " (" + kind_name(f.cell) + ") ended after " + std::to_string(ran) + " ms" +
                   (retry ? ", again in " + std::to_string(wait) + " ms" : ", not retried"));
            if (!retry) return;
            std::unique_lock<std::mutex> lock(f.m);
            f.cv.wait_for(lock, std::chrono::milliseconds(wait), [&]() { return f.stop || m_halted.load(); });
            if (f.stop || m_halted) return;
        }
    }

    std::string m_spec_font() const
    {
        std::lock_guard<std::mutex> lock(m_page_mutex);
        return m_spec.font;
    }

    void composite()
    {
        HubMosaic::Spec spec   = page();
        const size_t    n      = HubMosaic::i420_size(spec.size.w, spec.size.h);
        std::vector<unsigned char> frame(n);
        auto blank = [&]() {
            std::fill(frame.begin(), frame.begin() + (size_t) spec.size.w * spec.size.h, (unsigned char) 0x22);
            std::fill(frame.begin() + (size_t) spec.size.w * spec.size.h, frame.end(), (unsigned char) 0x80);
        };
        blank();
        const auto period = std::chrono::microseconds(1000000 / HubMosaic::clamp_fps(spec.fps));
        auto       next   = Clock::now();
        unsigned   shown_gen = 0;
        while (!m_halted) {
            std::shared_ptr<std::vector<unsigned char>> connecting, offline;
            std::vector<Feed*>                          feeds;
            unsigned                                    gen = 0;
            {
                std::lock_guard<std::mutex> lock(m_page_mutex);
                spec       = m_spec;
                connecting = m_card_connecting;
                offline    = m_card_offline;
                gen        = m_page_gen;
                for (auto& f : m_feeds) feeds.push_back(f.get());
                // Feeds are only destroyed after set_page()/stop() swapped them out and joined
                // their threads; holding m_page_mutex while reading them keeps them alive.
                if (gen != shown_gen && !connecting) blank();
                if (connecting) {
                    std::vector<bool> drawn(spec.layout.cells(), false);
                    for (Feed* f : feeds) {
                        std::lock_guard<std::mutex> fl(f->m);
                        if (f->live && f->frame.size() == HubMosaic::i420_size(f->rect.w, f->rect.h)) {
                            HubMosaic::blit_i420(frame.data(), spec.size, f->rect, f->frame.data());
                        } else {
                            const auto& card = (f->offline && offline) ? offline : connecting;
                            HubMosaic::copy_cell_i420(frame.data(), card->data(), spec.size, f->rect);
                        }
                        drawn[f->index] = true;
                    }
                    for (int i = 0; i < spec.layout.cells(); ++i)
                        if (!drawn[i])
                            HubMosaic::copy_cell_i420(frame.data(), connecting->data(), spec.size,
                                                      HubMosaic::cell_rect(spec.layout, spec.size, i));
                    shown_gen = gen;
                } else {
                    for (Feed* f : feeds) {
                        std::lock_guard<std::mutex> fl(f->m);
                        if (f->live && f->frame.size() == HubMosaic::i420_size(f->rect.w, f->rect.h))
                            HubMosaic::blit_i420(frame.data(), spec.size, f->rect, f->frame.data());
                    }
                    shown_gen = gen;
                }
            }
            // The encoder is gone: read_encoder() sees it end and says why (halt(true)).
            if (!m_enc.write((const char*) frame.data(), frame.size())) break;
            // Nobody has read the stream (nor asked for a page) for a while: stop.
            {
                std::lock_guard<std::mutex> lock(m_sub_mutex);
                if (m_subs.empty() && Clock::now() - m_last_active > std::chrono::seconds(MOSAIC_LINGER_S)) {
                    log_at("no viewer for " + std::to_string(MOSAIC_LINGER_S) + " s, stopped");
                    m_idle = true;
                }
            }
            if (m_idle) break;
            next += period;
            const auto now = Clock::now();
            if (next < now - period * 2) next = now; // fell behind (a stalled pipe): no burst after
            std::this_thread::sleep_until(next);
        }
        if (m_idle) halt(false);
    }

    void read_encoder()
    {
        std::vector<char> buf(64 * 1024);
        for (;;) {
            const size_t r = m_enc.read(buf.data(), buf.size());
            if (r == 0) break;
            std::lock_guard<std::mutex> lock(m_sub_mutex);
            const bool had = m_cache.keyframes_seen();
            m_cache.feed(buf.data(), r);
            if (!had && m_cache.keyframes_seen()) {
                m_keyframe = true;
                log_at("first keyframe");
            }
            if (!m_cache.keyframes_seen()) continue; // nothing a decoder can start on yet
            for (auto& s : m_subs) {
                std::lock_guard<std::mutex> sl(s->m);
                if (s->closed) continue;
                if (s->q.size() > (16u << 20)) {
                    s->closed = true; // a reader that stopped reading: let it go
                } else {
                    s->q.append(buf.data(), r);
                }
                s->cv.notify_all();
            }
        }
        m_ran_ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - m_started).count();
        halt(!m_halted && !m_idle);
    }

    // Ends every process (no joins: stop() does those) and closes every reader.
    void halt(bool encoder_failed)
    {
        if (encoder_failed) m_enc_failed = true;
        const bool was = m_halted.exchange(true);
        if (!was && encoder_failed) log_at("encoder ended by itself");
        m_enc.kill();
        {
            std::lock_guard<std::mutex> lock(m_page_mutex);
            for (auto& f : m_feeds) f->halt();
        }
        std::lock_guard<std::mutex> lock(m_sub_mutex);
        for (auto& s : m_subs) {
            std::lock_guard<std::mutex> sl(s->m);
            s->closed = true;
            s->cv.notify_all();
        }
    }

    const std::string  m_ff;
    void* const        m_job;
    mutable std::mutex m_page_mutex; // guards the page: m_spec, m_asked, m_page_gen, cards, m_feeds, m_aux
    HubMosaic::Spec    m_spec;
    Clock::time_point  m_asked;
    unsigned           m_page_gen = 0;
    std::shared_ptr<std::vector<unsigned char>> m_card_connecting, m_card_offline;
    std::vector<std::unique_ptr<Feed>>          m_feeds;
    std::vector<std::thread>                    m_aux;

    std::mutex                        m_sub_mutex; // guards m_subs, m_cache, m_last_active
    std::vector<std::shared_ptr<Sub>> m_subs;
    HubMosaic::GopCache               m_cache;
    Clock::time_point                 m_last_active;

    StreamProc         m_enc;
    Clock::time_point  m_started;
    std::thread        m_reader, m_compositor;
    std::atomic<bool>  m_halted { false };
    std::atomic<bool>  m_idle { false };
    std::atomic<bool>  m_enc_failed { false };
    std::atomic<bool>  m_keyframe { false };
    std::atomic<long long> m_ran_ms { 0 };
};

// ---- Tailscale (remote access): the user's own Tailscale install publishes the hub inside their
// tailnet with `tailscale serve`; the phone runs the Tailscale app signed in to the same account.
static std::string tailscale_exe()
{
    // SNORCA_TAILSCALE_EXE lets a gate point the hub at a stand-in CLI (test_hub_persist.py) so
    // that the remote-access paths can be exercised without a tailnet - and without this PC's
    // real Serve configuration being touched. Unset or empty falls through to the real locations.
    if (const char* over = std::getenv("SNORCA_TAILSCALE_EXE"); over && *over) return over;
    // The platform's known install locations (a GUI app on macOS gets a minimal PATH, so
    // /Applications/Tailscale.app and Homebrew are named outright), then whatever PATH has.
    const char* pf = std::getenv("ProgramFiles"); // Windows only; unset elsewhere
    return TailscaleCli::pick_exe(TailscaleCli::current_platform(), pf ? pf : "", [](const std::string& p) {
        boost::system::error_code ec;
        return fs::exists(p, ec);
    });
}

struct TailscaleState
{
    bool        installed { false };
    std::string backend;       // Running, NeedsLogin, Stopped, ...
    std::string dns_name;      // <machine>.<tailnet>.ts.net
    std::string login;         // the node owner's login
    bool        https { false }; // the tailnet issues certificates (admin console > DNS > HTTPS)
    bool        serving { false };
    int         serving_port { 0 }; // the loopback port the Serve proxy points at
    std::string error;
    long long   checked_at { 0 };
};

static const int TAILSCALE_STATUS_TIMEOUT_S = 15;

static TailscaleState tailscale_query()
{
    TailscaleState t;
    std::string    out;
    int            code = 0;
    bool           timed_out = false;
    t.checked_at = (long long) std::time(nullptr);
    if (!run_capture({ tailscale_exe(), "status", "--json" }, out, code, TAILSCALE_STATUS_TIMEOUT_S * 1000, &timed_out)) {
        if (HubPlatform::classify_cli_run(false, timed_out) == HubPlatform::CliRun::TimedOut) {
            // It started - it is installed - but did not answer in time (tailscaled wedged, the
            // macOS app still launching). Not the same thing as missing, and not worth a download link.
            t.installed = true;
            t.backend   = TailscaleCli::BACKEND_NO_ANSWER;
            t.error     = HubPlatform::cli_no_answer_message(TAILSCALE_STATUS_TIMEOUT_S);
            return t;
        }
        t.error = std::string("Tailscale is not installed on ") + TailscaleCli::this_computer(TailscaleCli::current_platform());
        return t;
    }
    t.installed = true;
    try {
        json j    = json::parse(out);
        t.backend = j.value("BackendState", "");
        json self = j.value("Self", json::object());
        t.dns_name = self.value("DNSName", "");
        while (!t.dns_name.empty() && t.dns_name.back() == '.') t.dns_name.pop_back();
        if (self.contains("UserID")) {
            const std::string uid   = std::to_string(self["UserID"].get<long long>());
            json              users = j.value("User", json::object());
            if (users.contains(uid)) t.login = lower(users[uid].value("LoginName", ""));
        }
        t.https = !j.value("CertDomains", json::array()).empty();
    } catch (...) {
        t.error = code == 0 ? "unexpected output from tailscale status" : out.substr(0, 200);
        return t;
    }
    if (t.backend != "Running") {
        t.error = t.backend == "NeedsLogin" ?
                      std::string("Tailscale is installed but not signed in on ") + TailscaleCli::this_computer(TailscaleCli::current_platform()) :
                      "Tailscale is not running (" + t.backend + ")";
        return t;
    }
    if (run_capture({ tailscale_exe(), "serve", "status", "--json" }, out, code, 15000) && code == 0) {
        t.serving_port = Testing::serve_status_target_port(out);
        t.serving      = t.serving_port > 0;
    }
    return t;
}

// Pulled out of tailscale_query() so the parsing rule can be driven from a test with captured
// `tailscale serve status --json` text and no real tailnet (RemoteHub::Testing, remote_hub_tests.cpp).
// `tailscale serve status --json` nests the forwarded port under Web -> "<domain>:443" ->
// Handlers -> "/" -> Proxy = "http://127.0.0.1:<port>". Only the root path ("/") is ours - the
// hub never registers anything else with Serve - and only a loopback proxy counts as "serving".
// ---- remote access, as one state the page can draw --------------------------------------------
// Six strings and one link, in one place. Before this the hub page re-derived "installed but not
// signed in" from three separate booleans and carried its own copy of every sentence, so the two
// could (and did) drift. classify_remote_access() is pure, so the whole table is a unit test.
const char* Testing::remote_access_state_name(Testing::RemoteAccessState st)
{
    switch (st) {
    case RemoteAccessState::NotInstalled: return "not_installed";
    case RemoteAccessState::NotSignedIn:  return "not_signed_in";
    case RemoteAccessState::NotRunning:   return "not_running";
    case RemoteAccessState::NoAnswer:     return "no_answer";
    case RemoteAccessState::HttpsOff:     return "https_off";
    case RemoteAccessState::Serving:      return "serving";
    case RemoteAccessState::Ready:        return "ready";
    default:                              return "error";
    }
}

Testing::RemoteAccessInfo Testing::classify_remote_access(bool installed, const std::string& backend, bool https,
                                                          bool serving, bool on, const std::string& error)
{
    return classify_remote_access(TailscaleCli::current_platform(), installed, backend, https, serving, on, error);
}

Testing::RemoteAccessInfo Testing::classify_remote_access(TailscaleCli::Platform platform, bool installed, const std::string& backend,
                                                          bool https, bool serving, bool on, const std::string& error)
{
    RemoteAccessInfo r;
    if (!installed) {
        r.state      = RemoteAccessState::NotInstalled;
        r.message    = std::string("Remote access uses Tailscale, a free private network between ") + TailscaleCli::your_computer(platform) +
                       " and your phone. Install it on both and sign in with the same account.";
        r.action     = "Install Tailscale";
        r.action_url = TailscaleCli::download_url(platform);
        return r;
    }
    if (backend == TailscaleCli::BACKEND_NO_ANSWER) {
        r.state   = RemoteAccessState::NoAnswer;
        r.message = HubPlatform::cli_no_answer_message(TAILSCALE_STATUS_TIMEOUT_S);
        r.action  = "Try again";
        return r;
    }
    if (backend == "NeedsLogin" || backend == "Starting") {
        r.state   = RemoteAccessState::NotSignedIn;
        r.message = std::string("Tailscale is installed but not signed in on ") + TailscaleCli::this_computer(platform) +
                    ". Open Tailscale from " + TailscaleCli::sign_in_place(platform) +
                    " (or run `tailscale login`) and sign in with the same account as your phone, then try again.";
        r.action  = "Try again";
        return r;
    }
    if (backend != "Running") {
        r.state   = RemoteAccessState::NotRunning;
        r.message = backend.empty() ? std::string("Tailscale is not running on ") + TailscaleCli::this_computer(platform) + "." :
                                      "Tailscale is not running (" + backend + ").";
        r.action  = "Try again";
        return r;
    }
    if (!https) {
        // The one error that cannot be fixed from this PC at all: it is a tailnet-wide setting in
        // the admin console, so the card links straight at the page that has the switch.
        r.state      = RemoteAccessState::HttpsOff;
        r.message    = "HTTPS certificates are not enabled for your tailnet: Tailscale admin console > DNS > "
                       "HTTPS Certificates > Enable, then try again.";
        r.action     = "Open DNS settings";
        r.action_url = TAILSCALE_DNS_ADMIN_URL;
        return r;
    }
    if (on && serving) {
        r.state   = RemoteAccessState::Serving;
        r.message = "Remote access is on. Your phone can reach this hub from anywhere through your tailnet.";
        return r;
    }
    if (on && !serving) {
        // remote_on is set but Serve is not pointed here: the reconcile in bind() is the usual cure
        // and it runs by itself, so the button repeats it rather than reporting a dead end.
        r.state   = RemoteAccessState::Error;
        r.message = error.empty() ? "Tailscale is no longer serving this hub; turn remote access off and on again." : error;
        r.action  = "Try again";
        return r;
    }
    if (!error.empty()) {
        r.state   = RemoteAccessState::Error;
        r.message = error;
        r.action  = "Try again";
        return r;
    }
    r.state   = RemoteAccessState::Ready;
    r.message = "Tailscale is ready. Turn remote access on to publish this hub inside your tailnet.";
    return r;
}

// ---- hub identity (design_hosted_relay.md section 2) ------------------------------------------
// hubid = the first 16 hex characters of SHA-256 over the 32 raw bytes of the Ed25519 public key.
// A hash rather than the key itself so that the durable name a relay knows this hub by is short
// enough for a URL label and reveals nothing but the key it was derived from.
std::string Testing::hubid_from_public_key(const std::vector<unsigned char>& public_key)
{
    if (public_key.size() != 32) return std::string();
    unsigned char digest[SHA256_DIGEST_LENGTH];
    SHA256(public_key.data(), public_key.size(), digest);
    static const char* HEX = "0123456789abcdef";
    std::string        out;
    for (int i = 0; i < 8; ++i) { // 8 bytes = 16 hex characters
        out.push_back(HEX[digest[i] >> 4]);
        out.push_back(HEX[digest[i] & 0x0f]);
    }
    return out;
}

std::string Testing::hubid_from_public_key_hex(const std::string& public_key_hex)
{
    if (public_key_hex.size() != 64) return std::string();
    std::vector<unsigned char> raw;
    raw.reserve(32);
    for (size_t i = 0; i < 64; i += 2) {
        const int hi = hex_nibble(public_key_hex[i]), lo = hex_nibble(public_key_hex[i + 1]);
        if (hi < 0 || lo < 0) return std::string();
        raw.push_back((unsigned char) ((hi << 4) | lo));
    }
    return hubid_from_public_key(raw);
}

// What settings.json carries under "identity". The private half is in here and nowhere else - not
// hub.json (which the phone-facing code reads), not /pair, not /hub/info, never a log line.
std::string Testing::identity_settings_dump(const Testing::HubIdentity& id)
{
    json j;
    j["hubid"]   = id.hubid;
    j["public"]  = id.public_hex;
    j["private"] = id.private_hex;
    return j.dump();
}

Testing::HubIdentity Testing::identity_from_settings(const std::string& settings_json_text)
{
    HubIdentity id;
    try {
        json j = json::parse(settings_json_text);
        // Accept either the whole settings file or just the identity object, so a caller that
        // already dug the member out does not have to re-wrap it.
        const json o = j.contains("identity") ? j["identity"] : j;
        if (!o.is_object()) return HubIdentity();
        id.public_hex  = lower(o.value("public", std::string()));
        id.private_hex = lower(o.value("private", std::string()));
        id.hubid       = lower(o.value("hubid", std::string()));
    } catch (...) { return HubIdentity(); }
    // The stored hubid is only ever a cache of the derivation; the key wins if the two disagree,
    // so a hand-edited or truncated settings file cannot make this hub answer to the wrong name.
    const std::string derived = hubid_from_public_key_hex(id.public_hex);
    if (derived.empty()) return HubIdentity();
    id.hubid = derived;
    return id;
}

// ---- signing with the hub identity (the push forwarder's X-Hub-Sig) ---------------------------
// Pure Ed25519 through the same OpenSSL EVP_PKEY_ED25519 the identity is minted with: no new
// dependency, and EVP_DigestSign with a null digest is exactly RFC 8032's one-shot signature.

static bool hex_to_bytes(const std::string& hex, std::vector<unsigned char>& out)
{
    out.clear();
    if (hex.size() % 2) return false;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        const int hi = hex_nibble(hex[i]), lo = hex_nibble(hex[i + 1]);
        if (hi < 0 || lo < 0) { out.clear(); return false; }
        out.push_back((unsigned char) ((hi << 4) | lo));
    }
    return true;
}

static const char* const SIG_B64URL = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

static std::string sig_b64url_encode(const unsigned char* data, size_t len)
{
    std::string out;
    out.reserve((len + 2) / 3 * 4);
    for (size_t i = 0; i < len; i += 3) {
        const unsigned v = (unsigned(data[i]) << 16) | (i + 1 < len ? unsigned(data[i + 1]) << 8 : 0u) |
                           (i + 2 < len ? unsigned(data[i + 2]) : 0u);
        out += SIG_B64URL[(v >> 18) & 63];
        out += SIG_B64URL[(v >> 12) & 63];
        if (i + 1 < len) out += SIG_B64URL[(v >> 6) & 63];
        if (i + 2 < len) out += SIG_B64URL[v & 63];
    }
    return out;
}

// base64url with the padding tolerated (and '+' '/' as well, so a standard-alphabet signature
// still decodes). Anything else is refused rather than skipped.
static bool sig_b64url_decode(const std::string& in, std::vector<unsigned char>& out)
{
    out.clear();
    unsigned acc  = 0;
    int      bits = 0;
    for (char c : in) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-' || c == '+') v = 62;
        else if (c == '_' || c == '/') v = 63;
        else if (c == '=') break;
        else return false;
        acc = ((acc << 6) | (unsigned) v) & 0xffffff;
        bits += 6;
        if (bits >= 8) { bits -= 8; out.push_back((unsigned char) ((acc >> bits) & 0xff)); }
    }
    return true;
}

Testing::HubIdentity Testing::identity_from_seed_hex(const std::string& private_hex)
{
    HubIdentity                id;
    std::vector<unsigned char> seed;
    if (private_hex.size() != 64 || !hex_to_bytes(private_hex, seed)) return id;
    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    OPENSSL_cleanse(seed.data(), seed.size());
    if (!pkey) return id;
    unsigned char pub[32] = {};
    size_t        publen  = sizeof(pub);
    if (EVP_PKEY_get_raw_public_key(pkey, pub, &publen) == 1 && publen == sizeof(pub)) {
        id.public_hex  = to_hex(pub, publen);
        id.private_hex = lower(private_hex);
        id.hubid       = hubid_from_public_key(std::vector<unsigned char>(pub, pub + publen));
    }
    EVP_PKEY_free(pkey);
    return id;
}

bool identity_sign(const Testing::HubIdentity& id, const std::string& message, std::string& out_sig_b64url)
{
    out_sig_b64url.clear();
    std::vector<unsigned char> seed;
    if (id.private_hex.size() != 64 || !hex_to_bytes(id.private_hex, seed)) return false;
    EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    OPENSSL_cleanse(seed.data(), seed.size());
    if (!pkey) return false;
    unsigned char sig[64] = {};
    size_t        siglen  = sizeof(sig);
    EVP_MD_CTX*   md      = EVP_MD_CTX_new();
    const bool    ok      = md && EVP_DigestSignInit(md, nullptr, nullptr, nullptr, pkey) == 1 &&
                   EVP_DigestSign(md, sig, &siglen, (const unsigned char*) message.data(), message.size()) == 1 &&
                   siglen == sizeof(sig);
    if (md) EVP_MD_CTX_free(md);
    EVP_PKEY_free(pkey);
    if (!ok) return false;
    out_sig_b64url = sig_b64url_encode(sig, siglen);
    return true;
}

bool identity_verify(const std::string& public_hex, const std::string& message, const std::string& sig_b64url)
{
    std::vector<unsigned char> pub, sig;
    if (public_hex.size() != 64 || !hex_to_bytes(public_hex, pub)) return false;
    if (!sig_b64url_decode(sig_b64url, sig) || sig.size() != 64) return false;
    EVP_PKEY* pkey = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub.data(), pub.size());
    if (!pkey) return false;
    EVP_MD_CTX* md = EVP_MD_CTX_new();
    const bool  ok = md && EVP_DigestVerifyInit(md, nullptr, nullptr, nullptr, pkey) == 1 &&
                    EVP_DigestVerify(md, sig.data(), sig.size(), (const unsigned char*) message.data(), message.size()) == 1;
    if (md) EVP_MD_CTX_free(md);
    EVP_PKEY_free(pkey);
    return ok;
}

// ---- the loopback trust of Tailscale Serve's headers (design section 6.6) ---------------------
// Tailscale Serve terminates on loopback and sets Tailscale-User-Login / X-Forwarded-Proto,
// stripping whatever a client tried to send. That is the whole basis for trusting them - so they
// are trusted from a loopback peer and from nowhere else. A request that walked in on the LAN
// listener carrying a Tailscale-User-Login header is a client lying about who it is, and clearing
// the field here is what stops it ever reaching login_allowed().
//
// The `via_relay` argument is the hook phase 1 needs: a relayed stream is re-injected as a loopback
// peer (so is_private_v4 is satisfied without being loosened) and would therefore *look* exactly
// like Serve. It is not - nothing upstream of it strips these headers - so it never gets the trust.
bool Testing::trusted_proxy_headers(bool peer_is_loopback, bool via_relay)
{
    return peer_is_loopback && !via_relay;
}

Testing::ServeRequest Testing::classify_serve_request(bool headers_trusted, const std::string& ts_login, bool forwarded, bool funnel)
{
    if (!headers_trusted) return ServeRequest::Local;
    // Serve never names a user on a Funnel request; one that claims both is not believed.
    if (funnel) return ServeRequest::NoLogin;
    if (!ts_login.empty()) return ServeRequest::Tailnet;
    return forwarded ? ServeRequest::NoLogin : ServeRequest::Local;
}

// summary_json's "camera" field: the camera's own id first (a camera someone added *as* this
// printer, id == id), then a LAN camera that sits on the same address - by the camera's recorded
// `ip`, or, failing that, by the host inside its own stream URL. Pure and address-only: it never
// falls back to matching by name (the alias vs. the printer's display name), because that half of
// the join is the app's own and happens on the phone once this has said "no camera by address".
// An empty printer_ip (a row nothing above ever set an address on) or an empty candidate address
// matches nothing, on either side - two blanks are not "the same address".
std::string Testing::camera_for_printer(const std::string& printer_id, const std::string& printer_ip,
                                        const std::vector<CameraCandidate>& cams)
{
    for (const CameraCandidate& c : cams)
        if (!c.id.empty() && c.id == printer_id) return c.id;
    if (printer_ip.empty()) return {};
    for (const CameraCandidate& c : cams) {
        // A camera keyed by address (its `id` is the LAN ip it was auto-added under, streams.json's
        // "auto" kind) as well as one with a separately recorded `ip`, and, last, one only its own
        // stream URL names an address for.
        if (c.id == printer_ip) return c.id;
        if (!c.ip.empty() && c.ip == printer_ip) return c.id;
        if (!c.url_host.empty() && c.url_host == printer_ip) return c.id;
    }
    return {};
}

// ---- the Device tab's own live view (spike) ------------------------------------------------
// See RemoteHub.hpp. These mirror stream_center.html exactly, because sharing one go2rtc stream
// with the phone depends on both sides arriving at the same name for the same camera.
std::string Testing::js_encode_uri_component(const std::string& s)
{
    static const char* hx = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        // encodeURIComponent leaves A-Z a-z 0-9 - _ . ! ~ * ' ( ) as they are.
        if (Slic3r::is_ascii_alnum(c) || (c != 0 && std::strchr("-_.!~*'()", (char) c) != nullptr)) out += (char) c;
        else { out += '%'; out += hx[c >> 4]; out += hx[c & 15]; }
    }
    return out;
}

std::string Testing::js_hash_str(const std::string& s)
{
    // FNV-1a 32 as hashStr() computes it (charCodeAt == the byte for ASCII), printed like
    // Number.prototype.toString(16): lower case, no leading zeros.
    uint32_t h = 0x811c9dc5u;
    for (unsigned char c : s) { h ^= c; h *= 0x01000193u; }
    std::ostringstream os;
    os << std::hex << h;
    return os.str();
}

Testing::OwnCameraStream Testing::own_camera_stream(const std::string& kind, const std::string& ip, const std::string& code, int relay_port)
{
    OwnCameraStream out;
    // The same address and code rules BambuCamRelay applies, so nothing reaches go2rtc's config (it
    // writes registered streams back into go2rtc.yaml) or a URL that the relay would refuse anyway.
    if (ip.empty() || ip.size() > 253 ||
        ip.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.:-_") != std::string::npos)
        return out;
    if (code.empty() || code.size() > 32) return out;
    for (unsigned char c : code)
        if (c < 0x21 || c > 0x7e) return out;
    if (kind == "rtsps" || kind == "rtsp") {
        out.src  = kind == "rtsps" ? "rtspx://bblp:" + js_encode_uri_component(code) + "@" + ip + ":322/streaming/live/1"
                                   : "rtsp://bblp:" + js_encode_uri_component(code) + "@" + ip + "/streaming/live/1";
        out.name = "s" + js_hash_str(out.src);
        out.mode = "mse";
    } else if (kind == "local") {
        if (relay_port <= 0 || relay_port > 65535) return out;
        out.src  = "http://127.0.0.1:" + std::to_string(relay_port) + "/bambu?ip=" + js_encode_uri_component(ip) + "&code=" + js_encode_uri_component(code);
        // Named by the camera, not by the relay's port: the port changes with every hub run.
        out.name = "b" + js_hash_str("bambu6000|" + ip + "|" + code);
        out.mode = "mjpeg";
    }
    return out;
}

// ---- go2rtc stream registration (see RemoteHub.hpp) ------------------------------------------
bool Testing::parse_go2rtc_streams(const std::string& body, std::map<std::string, Go2rtcLiveStream>& out)
{
    json j;
    try { j = json::parse(body); } catch (...) { return false; }
    if (!j.is_object()) return false;
    std::map<std::string, Go2rtcLiveStream> res;
    for (auto it = j.begin(); it != j.end(); ++it) {
        Go2rtcLiveStream s;
        const json& v = it.value();
        if (v.is_object() && v.contains("producers") && v["producers"].is_array() && !v["producers"].empty()) {
            const json& p = v["producers"][0];
            if (p.is_object()) {
                if (p.contains("url") && p["url"].is_string()) s.url = p["url"].get<std::string>();
                // An idle producer is just {"url": ...}; a connected one carries its connection's
                // id, format, addresses and byte counters as well.
                s.active = p.contains("id") || p.contains("remote_addr") || p.contains("format_name");
            }
        }
        if (v.is_object() && v.contains("consumers") && v["consumers"].is_array()) s.consumers = (int) v["consumers"].size();
        res[it.key()] = s;
    }
    out.swap(res);
    return true;
}

Testing::StreamSyncPlan Testing::plan_stream_sync(const std::map<std::string, std::string>& desired,
                                                  const std::map<std::string, std::string>& registered,
                                                  const std::map<std::string, Go2rtcLiveStream>* live)
{
    StreamSyncPlan        plan;
    std::set<std::string> replaced;
    std::vector<std::pair<std::string, std::string>> unchanged; // looked at again for the variant rule
    for (const auto& d : desired) {
        const std::string& name = d.first;
        const std::string& src  = d.second;
        if (name.empty() || src.empty()) continue;
        const auto r = registered.find(name);
        if (live != nullptr && live->find(name) == live->end()) {
            plan.add.emplace_back(name, src); // go2rtc does not have it (never sent, or a PUT that failed)
        } else if (r != registered.end()) {
            if (r->second == src) unchanged.emplace_back(name, src);
            else { plan.replace.emplace_back(name, src); replaced.insert(name); }
        } else if (live == nullptr) {
            plan.add.emplace_back(name, src); // nothing known either way
        } else {
            const Go2rtcLiveStream& l = live->at(name);
            if (l.active || l.url == src) plan.adopt.emplace_back(name, src);
            else { plan.replace.emplace_back(name, src); replaced.insert(name); }
        }
    }
    // A quality variant is go2rtc's ffmpeg reading the base stream through go2rtc itself, i.e. a
    // viewer of the base stream object. Left alone it would keep the replaced object - and its
    // connection to the camera - running.
    for (const auto& u : unchanged) {
        const std::string& src = u.second;
        if (src.compare(0, 7, "ffmpeg:") != 0) continue;
        const std::string base = src.substr(7, src.find('#') == std::string::npos ? std::string::npos : src.find('#') - 7);
        if (replaced.count(base)) plan.replace.push_back(u);
    }
    for (const auto& r : registered)
        if (desired.find(r.first) == desired.end()) plan.remove.push_back(r.first);
    return plan;
}

std::map<std::string, std::string> Testing::merge_desired_streams(const std::map<std::string, std::string>& stream_tab,
                                                                  const std::map<std::string, std::string>& live_view)
{
    std::map<std::string, std::string> out = stream_tab;
    for (const auto& e : live_view) out.emplace(e.first, e.second); // never overrides a Stream-tab entry
    return out;
}

static bool row_has_filament(const json& row)
{
    if (row.contains("ams") && row["ams"].is_array())
        for (const json& u : row["ams"])
            if (u.is_object() && u.contains("trays") && u["trays"].is_array() && !u["trays"].empty()) return true;
    if (row.contains("ext_spools") && row["ext_spools"].is_array())
        for (const json& t : row["ext_spools"])
            if (t.is_object() && t.value("exists", false)) return true;
    return false;
}

static void last_reading_only(json& slot)
{
    slot["can_load"]     = false;
    slot["can_unload"]   = false;
    slot["filament_why"] = "The last reading: the PC is not connected to this printer right now.";
}

Testing::LinkRevocation Testing::revoke_push_for_old_link()
{
    LinkRevocation r;
    r.app_devices       = AppPush::forget_all_devices();
    r.web_subscriptions = WebPush::forget_all_subscriptions();
    return r;
}

static std::string job_name_stem(const std::string& s)
{
    size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
    std::string lower = s.substr(b, e - b);
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return (char) Slic3r::ascii_tolower(c); });
    for (const char* ext : { ".gcode.3mf", ".3mf", ".gcode" }) {
        const size_t n = std::strlen(ext);
        if (lower.size() > n && lower.compare(lower.size() - n, n, ext) == 0) {
            lower.resize(lower.size() - n);
            break;
        }
    }
    // What a send does to a job name: Bambu Studio / the cloud turn '%' and other characters into
    // '_' ("Dragon-Egg_120%(X1C)" runs as "Dragon-Egg_120_(X1C)"), and spaces become '_' too. Bytes
    // >= 0x80 (UTF-8) are kept as they are.
    for (char& c : lower) {
        const unsigned char u = (unsigned char) c;
        if (u >= 0x80 || Slic3r::is_ascii_alnum(u) || c == '-' || c == '(' || c == ')' || c == '+' || c == '.') continue;
        c = '_';
    }
    return lower;
}

bool Testing::same_job_name(const std::string& reported, const std::string& archived)
{
    const std::string a = job_name_stem(reported);
    return !a.empty() && a == job_name_stem(archived);
}

bool Testing::same_project_plate(const std::string& reported, const ArchiveRecord& r)
{
    const std::string job     = job_name_stem(reported);
    const std::string project = job_name_stem(r.title);
    if (job.empty() || project.empty()) return false;
    if (r.plate >= 0 && job == project + "_plate_" + std::to_string(r.plate + 1)) return true;
    if (!r.plate_name.empty() && job == project + "_" + job_name_stem(r.plate_name)) return true;
    return r.plate == 0 && r.plate_name.empty() && job == project;
}

std::map<std::string, std::string> Testing::pick_job_thumbnails(const std::vector<ArchiveRecord>& records,
                                                                const std::map<std::string, std::string>& jobs)
{
    std::map<std::string, std::string> out;
    for (const auto& job : jobs) {
        if (job.first.empty() || job.second.empty()) continue;
        // Steps 1-3 in order; within a step the newest record wins.
        for (int step = 1; step <= 3; ++step) {
            const ArchiveRecord* best = nullptr;
            for (const ArchiveRecord& r : records) {
                if (r.printer.empty() || r.id.empty()) continue;
                const bool same_printer = r.printer == job.first;
                bool       hit          = false;
                if (step == 1) hit = same_printer && (same_job_name(job.second, r.sent_name) || same_job_name(job.second, r.file));
                else if (step == 2) hit = same_printer && same_project_plate(job.second, r);
                else hit = !same_printer && (same_job_name(job.second, r.sent_name) || same_job_name(job.second, r.file) ||
                                             same_project_plate(job.second, r));
                if (hit && (!best || r.time > best->time)) best = &r;
            }
            if (best) {
                out[job.first] = best->id;
                break;
            }
        }
    }
    return out;
}

std::string Testing::thumbnail_version(const std::string& job, const std::string& record_id)
{
    // FNV-1a over "<job>\n<record>": stable across runs and platforms, which std::hash is not.
    uint64_t h = 1469598103934665603ull;
    auto feed = [&h](const std::string& s) { for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; } };
    feed(job);
    feed("\n");
    feed(record_id);
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long) h);
    return std::string(buf, 12);
}

bool Testing::wants_own_thumbnail(const std::string& kind, const std::string& id, bool online, bool printing, bool stale,
                                  const std::string& job)
{
    return kind == "snapmaker" && id.size() > 3 && id.compare(0, 3, "sm:") == 0 && online && printing && !stale && !job.empty();
}

Testing::RowThumbnail Testing::pick_row_thumbnail(const std::string& printer, const std::string& job,
                                                  const std::string& archive_record_id, const std::function<bool()>& own_ready)
{
    RowThumbnail out;
    if (!archive_record_id.empty()) {
        out.version = thumbnail_version(job, archive_record_id);
        return out;
    }
    if (!job.empty() && own_ready && own_ready()) {
        out.version = thumbnail_version(job, "printer:" + printer);
        out.own     = true;
    }
    return out;
}

Testing::MergedPrinterRow Testing::merge_printer_row(const std::string& cached_row_json, long cached_instance, bool cached_fresh,
                                                     const std::string& incoming_row_json, long incoming_instance)
{
    MergedPrinterRow out;
    out.row = incoming_row_json;
    try {
        json incoming = json::parse(incoming_row_json);
        if (cached_row_json.empty()) return out;
        const json cached = json::parse(cached_row_json);
        if (!cached.is_object() || !incoming.is_object()) return out;
        const bool bambu = incoming.value("kind", std::string()) == "bambu";
        if (bambu && cached_fresh && cached_instance != incoming_instance && cached.value("connected", false) &&
            !incoming.value("connected", false)) {
            out.keep_cached = true;
            return out;
        }
        // An Elegoo SDCP printer has one connection per PC, held by one window (ElegooSdcpMonitor's
        // lock); another window's row for it says it has nothing, and the holder's row is kept.
        if (incoming.contains("sdcp_connected") && cached_fresh && cached_instance != incoming_instance &&
            cached.value("sdcp_connected", false) && !incoming.value("sdcp_connected", false)) {
            out.keep_cached = true;
            return out;
        }
        // The same for a Centauri Carbon 2's MQTT connection (ElegooCc2Monitor's lock).
        if (incoming.contains("cc2_connected") && cached_fresh && cached_instance != incoming_instance &&
            cached.value("cc2_connected", false) && !incoming.value("cc2_connected", false)) {
            out.keep_cached = true;
            return out;
        }
        // A Snapmaker with an address is read there, whatever a window that has not heard of it yet says.
        if (cached_fresh && cached_instance != incoming_instance && cached.value("via", std::string()) == "lan" &&
            incoming.value("route", std::string()) == "cloud") {
            out.keep_cached = true;
            return out;
        }
        // The card of a U1 that is silent on the network carries the cloud session of the window that has one.
        if (cached_fresh && cached_instance != incoming_instance && cached.contains("cloud_connect") &&
            !incoming.contains("cloud_connect") && !incoming.value("online", false)) {
            out.keep_cached = true;
            return out;
        }
        // A Bambu printer's camera (derived cameras, PR 2): only the window holding the printer's
        // MQTT session knows its LAN liveview, and the address the printer reports itself. Another
        // window's row has neither, so the last known ones are carried, as the last AMS reading is.
        // A row that does report the liveview (turned off since, say) always replaces it.
        bool changed = false;
        if (bambu) {
            const json ih = incoming.contains("camera_hint") && incoming["camera_hint"].is_object() ? incoming["camera_hint"] : json::object();
            const json ch = cached.contains("camera_hint") && cached["camera_hint"].is_object() ? cached["camera_hint"] : json::object();
            if (!ih.contains("liveview") && ch.contains("liveview") && ch.value("vendor", std::string()) == "bambu") {
                incoming["camera_hint"] = ch;
                changed                 = true;
            }
            if (incoming.value("ip", std::string()).empty() && !cached.value("ip", std::string()).empty()) {
                incoming["ip"] = cached["ip"];
                changed        = true;
            }
        }
        if (changed) out.row = incoming.dump();
        if (!row_has_filament(incoming) && row_has_filament(cached)) {
            for (const char* k : { "ams", "ext_spools" }) {
                if (!cached.contains(k)) continue;
                json v = cached[k];
                if (v.is_array())
                    for (json& e : v) {
                        if (!e.is_object()) continue;
                        if (std::string(k) == "ams" && e.contains("trays") && e["trays"].is_array())
                            for (json& t : e["trays"]) if (t.is_object()) last_reading_only(t);
                        if (std::string(k) == "ext_spools") last_reading_only(e);
                    }
                incoming[k] = v;
            }
            out.row = incoming.dump();
        }
    } catch (...) {}
    return out;
}

long long Testing::configured_row_fate(const std::string& id, const std::string& kind, const std::set<std::string>& configured,
                                       const std::set<std::string>& unsure_kinds, long long unconfigured_since, long long now_ms,
                                       long long grace_ms)
{
    if (configured.count(id) || unsure_kinds.count(kind)) return 0;
    const long long since = unconfigured_since > 0 ? unconfigured_since : now_ms;
    return now_ms - since >= grace_ms ? -1 : since;
}

std::string Testing::configured_judge_kind(const std::string& row_json)
{
    try {
        const json row = json::parse(row_json);
        if (!row.is_object()) return "";
        const std::string kind = row.value("kind", std::string());
        if (kind == "bambu" && !(row.contains("lan_mode") && row["lan_mode"].is_boolean() && row["lan_mode"].get<bool>()))
            return "bambu_cloud";
        return kind;
    } catch (...) {}
    return "";
}

int Testing::forget_printer_status(const std::string& id, bool row_exists, const std::set<std::string>& configured, bool configured_known)
{
    if (!row_exists) return 404;
    if (configured_known && configured.count(id)) return 409;
    return 200;
}

// The pairing document's origins and identity, pure so the shape can be tested without a hub.
// Three named origins, one of them always empty today, and the public half of the hub identity.
// "slice_v1" (+ "slice_result", "slice_cancel"): the companion app's native Slice tab
// (EdgeSlicerApp docs/design_native_slice.md); the app shows it only on a hub that lists slice_v1.
std::vector<std::string> Testing::pair_features()
{
    std::vector<std::string> f = { "events", "control", "send", "summary", "thumbnail", "webrtc", "quality", "apppush", "hubid", "push_levels", "live_activity",
                                   // POST /printers/<id>/forget, and `configured` on the /summary rows
                                   "forget_printer",
                                   // the same route removes the printer at its source; /summary rows carry `remove`
                                   "remove_printer",
                                   // GET /discover/v1/id, the mDNS announcement and the /discover/v1/pair* routes
                                   // (docs/hub_lan_discovery.md): a paired app may store hubid and heal by LAN scan
                                   "lan_discovery",
                                   // POST/DELETE /r/<token>/known-device: the reconnect key without a push registration
                                   "known_device",
                                   // POST /r/<token>/printers/<id>/camera: the hub derives a printer's camera on request
                                   // (U1, Elegoo CC1; tests/design_app_add_camera.md)
                                   "printer_camera",
                                   // ... Bambu printers too, with the refusals needs_slicer, lan_liveview_off and
                                   // no_access_code (PR 2): an app can tell an older hub's no_camera for a Bambu
                                   "printer_camera_bambu",
                                   // skip objects v1 (SkipObjects.hpp): skip_objects on the printer rows, GET
                                   // /api/printers/<id>/objects and action=skip_objects on /control
                                   SkipObjects::PAIR_FEATURE,
                                   // GET/POST /r/<token>/worklist...: the Work List for the app (WorkListPhone.hpp,
                                   // tests/design_work_list_queue.md section 8; D13: no auto-start switch, no lane resume)
                                   WorkList::Phone::FEATURE };
    for (const std::string& s : SliceV1::pair_features())
        f.push_back(s);
    for (const std::string& s : PaintV1::pair_features())
        f.push_back(s);
    return f;
}

std::string Testing::pair_identity_json(const std::string& lan_url, const std::string& remote_url,
                                        const std::string& relay_url, const std::string& hubid,
                                        const std::string& public_key_hex)
{
    json j;
    j["urls"]       = json{ { "lan", lan_url }, { "remote", remote_url }, { "relay", relay_url } };
    j["hubid"]      = hubid;
    j["public_key"] = public_key_hex; // the public half only, always
    return j.dump();
}

int Testing::serve_status_target_port(const std::string& serve_status_json_text)
{
    try {
        const json s        = json::parse(serve_status_json_text);
        const json web_all  = s.value("Web", json::object());
        for (const auto& web : web_all) {
            const json handlers = web.value("Handlers", json::object());
            for (const auto& [path, h] : handlers.items()) {
                const std::string proxy = h.value("Proxy", ""), want = "http://127.0.0.1:";
                if (path == "/" && proxy.compare(0, want.size(), want) == 0)
                    return std::atoi(proxy.c_str() + want.size());
            }
        }
    } catch (...) {}
    return 0;
}

// The hub's durable identity: one Ed25519 key pair per data dir, minted the first time
// settings.json is written and never again (design_hosted_relay.md section 2 - a relay will know
// this hub by the hubid derived from the public half, and a hub that re-minted would lose its
// registration on every start). OpenSSL's EVP_PKEY_ED25519, the same library WebPush's VAPID keys
// and AppPush's APNs signing already use, so nothing new is linked.
//
// `private_hex` is the 32-byte Ed25519 seed - the whole secret. It is written to settings.json and
// to nothing else: not hub.json, not /pair, not /hub/info, and never a log line.
static Testing::HubIdentity mint_hub_identity()
{
    Testing::HubIdentity id;
    EVP_PKEY*            pkey = nullptr;
    EVP_PKEY_CTX*        ctx  = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    if (!ctx) return id;
    if (EVP_PKEY_keygen_init(ctx) == 1) EVP_PKEY_keygen(ctx, &pkey);
    EVP_PKEY_CTX_free(ctx);
    if (!pkey) return id;
    unsigned char pub[32] = {}, priv[32] = {};
    size_t        publen = sizeof(pub), privlen = sizeof(priv);
    if (EVP_PKEY_get_raw_public_key(pkey, pub, &publen) == 1 && publen == sizeof(pub) &&
        EVP_PKEY_get_raw_private_key(pkey, priv, &privlen) == 1 && privlen == sizeof(priv)) {
        id.public_hex  = to_hex(pub, publen);
        id.private_hex = to_hex(priv, privlen);
        id.hubid       = Testing::hubid_from_public_key(std::vector<unsigned char>(pub, pub + publen));
    }
    OPENSSL_cleanse(priv, sizeof(priv));
    EVP_PKEY_free(pkey);
    return id;
}

// Per-run secrets (std::random_device is the OS CSPRNG on every platform we build).
static std::string random_hex(int bytes)
{
    static const char* hx = "0123456789abcdef";
    std::random_device rd;
    std::string        s;
    for (int i = 0; i < bytes; ++i) { const unsigned v = rd() & 0xffu; s += hx[v >> 4]; s += hx[v & 15]; }
    return s;
}

static std::string basic_auth(const std::string& user, const std::string& pass)
{
    const std::string raw = user + ":" + pass;
    std::string       out(boost::beast::detail::base64::encoded_size(raw.size()), '\0');
    out.resize(boost::beast::detail::base64::encode(out.data(), raw.data(), raw.size()));
    return "Basic " + out;
}

// A free loopback port for go2rtc (bound and released; the race with another process is
// theoretical on a PC and go2rtc simply fails to start, which the log shows).
static int free_loopback_port()
{
    try {
        asio::io_context ioc;
        tcp::acceptor    a(ioc);
        a.open(tcp::v4());
        a.bind(tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), 0));
        return (int) a.local_endpoint().port();
    } catch (...) { return 0; }
}

[[maybe_unused]] static bool path_exists(const std::string& p)
{
    boost::system::error_code ec;
    return fs::exists(p, ec);
}

// Native separators: this path is shown to the user to paste into the firewall dialog.
// Windows: the bundled go2rtc.exe, as ever. macOS / Linux: the bundled `go2rtc` if the package has
// one (CI / build_release_macos.sh / CMake, GO2RTC_BIN_DIR), else a go2rtc in /opt/homebrew/bin,
// /usr/local/bin or /usr/bin (nothing packages it for macOS, but a hand-installed one works), else PATH; with none of them the bundled path is returned so the "missing"
// log line names where it was expected.
static std::string go2rtc_exe_path()
{
#ifdef _WIN32
    return fs::path(resources_dir() + "/tools/go2rtc/go2rtc.exe").make_preferred().string();
#else
    const std::vector<std::string> cands = HubPlatform::go2rtc_candidates(TailscaleCli::current_platform(), resources_dir());
    std::string                    found = HubPlatform::pick_first_existing(cands, path_exists);
    if (found.empty()) {
        const char* path_env = std::getenv("PATH");
        found = TailscaleCli::resolve_executable("go2rtc", path_env ? path_env : "");
    }
    return found.empty() ? cands.front() : found;
#endif
}

// ---- Stream quality variants -------------------------------------------------------------
// The phone's Quality setting picks a *stream name*: "<name>" as the camera sends it, or a
// "<name>_med" / "<name>_low" variant registered beside it. Registering those variants means
// re-encoding, and go2rtc re-encodes by shelling out to an ffmpeg binary (its `ffmpeg:` source
// scheme) - it does not carry a codec of its own. We now **bundle** one: an LGPL-3.0 ffmpeg build
// installs beside go2rtc.exe (CMake's FFMPEG_BIN_DIR, see docs/superpowers/specs/2026-09-12-bundled-ffmpeg.md),
// so the transcoded variants are available in a stock install rather than only on a PC where the
// user happened to put an ffmpeg on PATH.
//
// The bundled build is LGPL, which means it carries **no libx264** (that is GPL): its software
// H.264 encoder is libopenh264. That matters here because go2rtc's built-in `h264` template is
// `-codec:v libx264 ... -preset:v superfast -tune:v zerolatency`, which this ffmpeg would reject
// outright - so start_go2rtc() writes its own `ffmpeg: h264:` template in the config. See
// ffmpeg_h264_template() below for the encoder settings and why each one is what it is.
//
// Quality still degrades gracefully: a PC whose install lost the bundled exe (or a platform we do
// not ship one for) falls back to PATH, and with neither the variants are simply not registered -
// a stream go2rtc cannot start is worse than an absent one, because the tile goes black instead of
// falling back to the source. Independently of any of this, the Bambu MJPEG relay's frame-rate
// knob (BambuCamRelay, ?fps=) needs no decoder at all and honours Medium/Low on its own.
#ifndef _WIN32
// macOS / Linux: the bundled ffmpeg (an LGPL build with libopenh264, the one the encoder template
// below is written for), else a system one - Homebrew, /usr/local, /usr/bin, PATH - but only if it
// can encode H.264: `ffmpeg -encoders` is asked once. On a Mac h264_videotoolbox (hardware) wins; a
// system build otherwise normally has libx264 and not libopenh264, and then go2rtc's own built-in
// template is the right one (see ffmpeg_h264_template_for_config()). An ffmpeg with none of them is
// treated as no ffmpeg. Only the bundled build is ever shipped; a system ffmpeg is a fallback.
struct FfmpegInfo
{
    std::string                path;
    HubPlatform::H264Encoder   encoder { HubPlatform::H264Encoder::None };
};
static const FfmpegInfo& ffmpeg_info_posix()
{
    static const FfmpegInfo info = [] {
        FfmpegInfo r;
        const std::vector<std::string> cands = HubPlatform::ffmpeg_candidates(TailscaleCli::current_platform(), resources_dir());
        if (path_exists(cands.front())) {
            r.path    = cands.front();
            r.encoder = HubPlatform::H264Encoder::OpenH264; // the bundled build; not probed
            return r;
        }
        std::string found = HubPlatform::pick_first_existing(cands, path_exists);
        if (found.empty()) {
            const char* path_env = std::getenv("PATH");
            found = TailscaleCli::resolve_executable("ffmpeg", path_env ? path_env : "");
        }
        if (found.empty()) return r;
        std::string out; int code = 0;
        if (run_capture({ found, "-hide_banner", "-encoders" }, out, code, 8000) && code == 0) {
            const HubPlatform::H264Encoder enc = HubPlatform::choose_h264_encoder(out);
            if (enc != HubPlatform::H264Encoder::None) { r.path = found; r.encoder = enc; }
        }
        return r;
    }();
    return info;
}
#endif

static std::string ffmpeg_path()
{
#ifndef _WIN32
    return ffmpeg_info_posix().path;
#else
    // The bundled build first (installed by CMake beside go2rtc.exe), then PATH as the fallback
    // for a tree or platform that has none.
    const std::string beside = fs::path(resources_dir() + "/tools/go2rtc/ffmpeg.exe").make_preferred().string();
    boost::system::error_code ec;
    if (fs::exists(beside, ec)) return beside;
    std::string out; int code = 0;
    if (run_capture({ "where", "ffmpeg" }, out, code, 8000) && code == 0) {
        std::istringstream is(out); std::string line;
        if (std::getline(is, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) return line;
        }
    }
    return "";
#endif
}

// The `h264` template to write into go2rtc's config for the ffmpeg in use, "" to leave go2rtc's own
// (libx264's) alone. The bundled / libopenh264 case, and all of Windows, is ffmpeg_h264_template()
// below as ever; a system ffmpeg with VideoToolbox gets that explicit template; libx264 gets none.
static std::string ffmpeg_h264_template();
static std::string ffmpeg_h264_template_for_config()
{
#ifdef _WIN32
    return ffmpeg_h264_template();
#else
    switch (ffmpeg_info_posix().encoder) {
    case HubPlatform::H264Encoder::X264:         return std::string();
    case HubPlatform::H264Encoder::VideoToolbox: return HubPlatform::h264_template_override(HubPlatform::H264Encoder::VideoToolbox);
    default:                                     return ffmpeg_h264_template();
    }
#endif
}
// The variant suffixes the hub can actually register, in descending quality. Empty without an
// ffmpeg: a stream go2rtc cannot start is worse than an absent one, because the tile would go
// black instead of falling back. Computed once - an ffmpeg appearing mid-run is not worth a
// PATH lookup per request - and the hub logs which case it is at startup.
static const std::vector<std::string>& quality_variants()
{
    static const std::vector<std::string> v = [] {
        std::vector<std::string> out;
        if (!ffmpeg_path().empty()) out = { "med", "low" };
        return out;
    }();
    return v;
}

// The `h264` encoder template go2rtc uses for our variants, replacing its built-in one.
//
// go2rtc 1.9.14 ships `-codec:v libx264 -g:v 30 -preset:v superfast -tune:v zerolatency
// -profile:v main -level:v 4.1`. Every one of those three x264-only flags is fatal with the
// bundled LGPL build, which has no libx264 at all, so the template is ours:
//
//   libopenh264            the LGPL build's software H.264 encoder (Cisco, BSD-2-Clause). It has
//                          no -preset/-tune knobs; the equivalents are spelled out below.
//   constrained_baseline   no B-frames by construction, which is what "zerolatency" buys with
//                          x264: a frame is emitted as soon as it is encoded, nothing is held to
//                          reorder. Also the profile every phone decoder handles, and what
//                          WebRTC/MSE want.
//   -bf 0                  belt and braces on the same point.
//   -rc_mode bitrate       track -b:v. The default ("quality") lets the bitrate wander, which is
//                          the opposite of what a Quality step is for.
//   -g:v                   keyframe interval. Set per variant to ~2 s of that variant's frame
//                          rate (30 @15 fps, 20 @10 fps) so a joining viewer waits at most 2 s
//                          for its first picture without spending the bitrate on more IDRs.
//
// -b:v and -g:v are appended per variant by variant_src()'s #raw, so one template serves both.
static std::string ffmpeg_h264_template()
{
    return "-codec:v libopenh264 -profile:v constrained_baseline -rc_mode bitrate -bf 0";
}

// go2rtc's `ffmpeg:` source, pointed back at the stream the hub already registered, so a variant
// is a re-encode of our own stream rather than a second connection to the printer - the camera
// still sees exactly one consumer. go2rtc starts the ffmpeg process lazily - only when a viewer
// actually opens the variant - and kills it when the last consumer goes, so an unwatched
// _med/_low costs nothing at all. The gate asserts both halves of that.
//
//   Medium  1280x720 @ 15 fps, 1.5 Mbps, keyframe every 2 s
//   Low      854x480 @ 10 fps, 0.6 Mbps, keyframe every 2 s
//
// 854 rather than 640 so Low is a real 16:9 480p: the phone's Low step is meant to be watchable,
// and at 0.6 Mbps the extra width costs little. #width alone keeps the aspect ratio.
//
// Hardware encoding is **off by default**. go2rtc's #hardware would pick a GPU encoder, and on a
// PC with a working one that is cheaper - but it fails in ways software encoding does not (a
// headless/RDP session with no GPU, a driver that refuses a second session, an encoder that is
// already busy with a game), and it fails as a black tile rather than an error the user sees.
// Software libopenh264 costs ~5% of one core for a 720p Medium on this PC (see the spec), which is
// not worth that risk by default. To turn it on, add `#hardware` to the strings below and
// rebuild; go2rtc then tries dxva2/cuda/qsv and falls back to software by itself.
// Each extra ffmpeg argument is its own #raw= segment, one token per segment and never a space
// inside one. That is not a style choice: go2rtc rejects a registration whose source contains a
// space outright, with `400 streams: source with spaces may be insecure`, so the natural
// `#raw=-r 10 -b:v 600k` form registers as nothing at all and the variant silently does not
// exist. (Found by gating it - see the spec. The hub's PUT is fire-and-forget on a detached
// thread, so the 400 would never have surfaced anywhere a user or a log would show it.)
static std::string variant_raw(std::initializer_list<const char*> toks)
{
    std::string s;
    for (const char* t : toks) s += "#raw=" + std::string(t);
    return s;
}

static std::string variant_src(const std::string& base_name, const std::string& q)
{
    const bool low = (q == "low");
    // -r caps the frame rate, -b:v/-maxrate the bitrate, -g:v the keyframe interval (~2 s at
    // that rate). #width alone scales and keeps the aspect ratio.
    if (low)
        return "ffmpeg:" + base_name + "#video=h264#width=854" +
               variant_raw({ "-r", "10", "-b:v", "600k", "-maxrate", "600k", "-g:v", "20" });
    return "ffmpeg:" + base_name + "#video=h264#width=1280" +
           variant_raw({ "-r", "15", "-b:v", "1500k", "-maxrate", "1500k", "-g:v", "30" });
}
// ---- WebRTC (Phase 2): go2rtc's media port ------------------------------------------------
// Everything else the hub runs is loopback-only, but WebRTC media goes straight from go2rtc to
// the phone, so this one port has to be reachable on the LAN and on the tailnet. A predictable
// port keeps a Windows Firewall rule the user allows once valid across restarts; 8555 is
// go2rtc's own documented default, and if something else on the PC already holds it (another
// go2rtc, say) we take the next free one and say which on the hub page.
static const int WEBRTC_PORT_FIRST = 8555;
static const int WEBRTC_PORT_LAST  = 8574;

// Free for both protocols on every interface. A dual-stack listener elsewhere on the PC makes
// the v4 bind fail too, which is what we want: go2rtc would not get the port either.
static bool port_free_any(int port)
{
    try {
        asio::io_context ioc;
        tcp::acceptor    a(ioc);
        a.open(tcp::v4());
        a.bind(tcp::endpoint(tcp::v4(), (unsigned short) port));
        asio::ip::udp::socket u(ioc);
        u.open(asio::ip::udp::v4());
        u.bind(asio::ip::udp::endpoint(asio::ip::udp::v4(), (unsigned short) port));
        return true;
    } catch (...) { return false; }
}

static int free_webrtc_port()
{
    if (Slic3r::AgentTestMode::refuse("listening on the network for WebRTC")) return 0;
    for (int p = WEBRTC_PORT_FIRST; p <= WEBRTC_PORT_LAST; ++p)
        if (port_free_any(p)) return p;
    return 0;
}

// ---- who holds HUB_PORT when bind() had to step past it ---------------------------------
// bind() below tries 13640..13659 in order and takes the first free one; when that is not 13640
// the phone link the hub prints carries whatever port it landed on, and unless the firewall rule
// covers the whole range (cmake/nsis/SnapmakerURLProtocols_install.nsh) or the user is told what
// happened, "No hub answered on that link" is all they see. This answers "what is on 13640" by
// shelling out to the same two tools a person would reach for themselves: `netstat -ano` for the
// pid listening on the port, then `tasklist` for that pid's image name. Both run through
// run_capture(), same as the tailscale and firewall queries above.

// Pulled out for testing (RemoteHub::Testing, remote_hub_tests.cpp): given `netstat -ano` text,
// the pid of whatever is LISTENING on `port`, or 0. netstat's columns are whitespace-separated
// and its local-address column is "<addr>:<port>", so this looks for a line whose Proto is TCP,
// whose State is LISTENING, and whose local address ends in ":<port>" (a raw suffix match would
// also hit port 1364 0 style false positives, so the match requires ':' immediately before it and
// nothing but the line's own whitespace after).
long Testing::netstat_holder_pid(const std::string& netstat_text, int port)
{
    const std::string suffix = ":" + std::to_string(port);
    std::istringstream is(netstat_text);
    std::string        line;
    while (std::getline(is, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        std::istringstream ls(line);
        std::string        proto, local, remote, state, pid_s;
        if (!(ls >> proto >> local >> remote >> state >> pid_s)) continue;
        if (proto != "TCP" || state != "LISTENING") continue;
        if (local.size() < suffix.size() || local.compare(local.size() - suffix.size(), suffix.size(), suffix) != 0) continue;
        try {
            return std::stol(pid_s);
        } catch (...) { continue; }
    }
    return 0;
}

// Pulled out for testing, same reasons: `tasklist /fi "PID eq <n>" /fo csv /nh` prints one CSV
// row, `"image.exe","1234","Console","1","12,345 K"`, or the literal
// "INFO: No tasks are running which match the specified criteria." when the pid is gone. The
// image name is the first quoted field.
std::string Testing::tasklist_image_name(const std::string& tasklist_csv_text)
{
    const size_t open = tasklist_csv_text.find('"');
    if (open == std::string::npos) return "";
    const size_t close = tasklist_csv_text.find('"', open + 1);
    if (close == std::string::npos || close <= open + 1) return "";
    return tasklist_csv_text.substr(open + 1, close - open - 1);
}

// What (if anything) is listening on `port` right now, as a short "<exe> (pid N)" string for the
// log and the status JSON, or "" if nothing answers (the port freed up between the failed bind
// and this call - reported as such rather than guessed at).
static std::string port_holder_description(int port)
{
#ifdef _WIN32
    std::string out;
    int         code = 0;
    if (!run_capture({ "netstat", "-ano", "-p", "TCP" }, out, code, 8000)) return "";
    const long pid = Testing::netstat_holder_pid(out, port);
    if (pid <= 0) return "";
    std::string tout;
    if (run_capture({ "tasklist", "/fi", "PID eq " + std::to_string(pid), "/fo", "csv", "/nh" }, tout, code, 8000)) {
        const std::string image = Testing::tasklist_image_name(tout);
        if (!image.empty()) return image + " (pid " + std::to_string(pid) + ")";
    }
    return "pid " + std::to_string(pid);
#else
    // lsof (macOS has it; Linux often does), else on Linux the socket table in /proc.
    HubPlatform::Listener l;
    const std::string     lsof = HubPlatform::pick_first_existing({ "/usr/sbin/lsof", "/usr/bin/lsof", "/usr/local/bin/lsof" }, path_exists);
    if (!lsof.empty()) {
        std::string out; int code = 0;
        if (run_capture({ lsof, "-nP", "-iTCP:" + std::to_string(port), "-sTCP:LISTEN", "-Fpc", "+c0" }, out, code, 8000))
            l = HubPlatform::parse_lsof_listener(out);
    }
#  ifdef __linux__
    if (l.pid <= 0) l = HubPlatform::find_listener_via_proc(port);
#  endif
    if (l.pid <= 0) return "";
    return l.command.empty() ? "pid " + std::to_string(l.pid) : l.command + " (pid " + std::to_string(l.pid) + ")";
#endif
}

#ifdef _WIN32
static const char* const FIREWALL_NAME = "Windows Firewall";
static const char* const GO2RTC_LABEL  = "go2rtc.exe";
// How long a firewall answer is reused before the next page poll refreshes it. Unchanged on Windows.
static const long long   FIREWALL_CACHE_S = 300;
#else
static const char* const GO2RTC_LABEL  = "go2rtc";
// The page should notice a firewall switched on or an Allow clicked within seconds, and the macOS /
// Linux reads are a few cheap commands, so the answer is reused for 30 s only.
static const long long   FIREWALL_CACHE_S = 30;
#  ifdef __APPLE__
static const char* const FIREWALL_NAME = "macOS firewall";
#  else
static const char* const FIREWALL_NAME = "Firewall";
#  endif
#endif

// What Windows Firewall thinks of go2rtc.exe. WebRTC media arrives inbound on the port above, so
// without an allow rule for the profile the phone's network is on, the peer connection never
// completes and the page silently stays on MSE through the hub. We only *look*: adding a rule
// needs administrator rights and doing it silently would be wrong, so the answer is shown to the
// user as a note with the two things they can allow.
struct FirewallState
{
    std::string state { "unknown" }; // allowed | partial | missing | blocked | unknown
    std::string note;                // one short sentence, shown on the hub page (and on the phone)
    std::string command;             // the exact netsh line, shown only behind "Show command"
    std::string networks;            // profiles the PC's live networks are in ("Public, Private")
    long long   checked_at { 0 };
};

// Joined for a sentence, each value once (two rules for the same profile, two networks in the
// same profile - the user only wants to read "Private" once).
static std::string join_words(const std::vector<std::string>& v, const char* sep)
{
    std::string              out;
    std::vector<std::string> seen;
    for (const std::string& s : v) {
        if (std::find(seen.begin(), seen.end(), s) != seen.end()) continue;
        seen.push_back(s);
        if (!out.empty()) out += sep;
        out += s;
    }
    return out;
}

#ifndef _WIN32
// macOS: the Application Firewall, read with socketfilterfw (read-only: --getglobalstate,
// --getblockall, --getappblocked). Linux: ufw (/etc/ufw/ufw.conf) and firewalld (`firewall-cmd
// --state`), neither of which needs root to read. Nothing here ever changes a firewall; the
// instructions go to the user in the note (and, on Linux, the line they can run in `command`).
static FirewallState firewall_query_posix(const std::string& exe, int port_lo, int port_hi, const std::string& label, bool udp)
{
    FirewallState fw;
    fw.checked_at = (long long) std::time(nullptr);
    HubPlatform::FirewallVerdict v;
#  ifdef __APPLE__
    // The macOS firewall lists applications by bundle, and go2rtc inside EdgeSlicer.app has no entry of
    // its own (it inherits the app's), so a go2rtc in the bundle is judged, and named, as EdgeSlicer.
    const std::string app        = HubPlatform::mac_app_bundle_of(exe);
    const std::string shown_name = app != exe ? std::string("EdgeSlicer") : label;
    const std::string sfw        = "/usr/libexec/ApplicationFirewall/socketfilterfw";
    std::string       state_text, block_text, app_text, list_text, signed_text, sign_text;
    int               code = 0;
    const bool        ok   = path_exists(sfw) && run_capture({ sfw, "--getglobalstate" }, state_text, code, 5000) && code == 0;
    HubPlatform::Tri  enabled = ok ? HubPlatform::parse_mac_fw_enabled(state_text) : HubPlatform::Tri::Unknown;
    HubPlatform::Tri  block_all = HubPlatform::Tri::Unknown, app_blocked = HubPlatform::Tri::Unknown, signed_covered = HubPlatform::Tri::Unknown;
    HubPlatform::AppListing listing = HubPlatform::AppListing::Unknown;
    if (enabled == HubPlatform::Tri::Yes) {
        run_capture({ sfw, "--getblockall" }, block_text, code, 5000); // State = 2 in --getglobalstate says the same
        block_all = HubPlatform::parse_mac_fw_block_all(block_text, state_text);
        if (run_capture({ sfw, "--getappblocked", app }, app_text, code, 5000) && code == 0)
            app_blocked = HubPlatform::parse_mac_fw_app_blocked(app_text);
        // "permitted" from --getappblocked is also what an app the firewall has never heard of gets, so
        // the list itself is read; an app that is not on it is let in only by the signed-software rule.
        if (run_capture({ sfw, "--listapps" }, list_text, code, 5000) && code == 0)
            listing = HubPlatform::parse_mac_fw_listapps(list_text, app);
        if (listing == HubPlatform::AppListing::NotListed) {
            HubPlatform::Tri downloaded = HubPlatform::Tri::Unknown, dev_id = HubPlatform::Tri::Unknown;
            if (run_capture({ sfw, "--getallowsigned" }, signed_text, code, 5000) && code == 0)
                downloaded = HubPlatform::parse_mac_fw_allow_downloaded_signed(signed_text);
            if (path_exists("/usr/bin/codesign") && run_capture({ "/usr/bin/codesign", "-dv", "--verbose=2", app }, sign_text, code, 5000))
                dev_id = HubPlatform::parse_codesign_developer_id(sign_text);
            signed_covered = (downloaded == HubPlatform::Tri::Yes && dev_id == HubPlatform::Tri::Yes) ? HubPlatform::Tri::Yes : HubPlatform::Tri::No;
        }
    }
    v = HubPlatform::classify_mac_firewall(enabled, block_all, app_blocked, listing, signed_covered, shown_name);
#  else
    bool ufw_on = HubPlatform::ufw_conf_enabled(HubPlatform::read_file_posix("/etc/ufw/ufw.conf", 16384));
    bool fwd_on = false;
    {
        const char* path_env = std::getenv("PATH");
        std::string cmd = TailscaleCli::resolve_executable("firewall-cmd", (std::string(path_env ? path_env : "") + ":/usr/bin:/usr/sbin:/bin").c_str());
        if (!cmd.empty()) {
            std::string out; int code = 0;
            if (run_capture({ cmd, "--state" }, out, code, 4000) && code == 0) fwd_on = HubPlatform::firewalld_running(out);
        }
    }
    (void) exe;
    v = HubPlatform::classify_linux_firewall(ufw_on, fwd_on, label, port_lo, port_hi, udp);
#  endif
    (void) port_lo; (void) port_hi; (void) udp; (void) exe;
    fw.state   = v.state;
    fw.note    = v.note;
    fw.command = v.command;
    return fw;
}
#endif

// Windows Firewall through its COM API (slic3r/Utils/WinFirewall, shared with Help > Check
// Windows Firewall) rather than netsh: property values are the same in every Windows display
// language, while netsh's verbose output is localised and would have to be parsed by label. It
// used to be a PowerShell Get-NetFirewallRule run; same answers, without a 30 s process launch.
//
// `label` is the program name used in the sentences shown to the user ("go2rtc.exe", "EdgeSlicer.exe");
// `netsh_hint` is the exact command they can paste into an elevated prompt to fix a "missing" or
// "partial" state themselves - the hub only ever *looks* (the elevated fix is the dialog's job).
static FirewallState firewall_query(const std::string& exe, int port, const std::string& label, const std::string& netsh_hint,
                                    int port_hi = 0, bool udp = false)
{
    FirewallState fw;
    fw.checked_at = (long long) std::time(nullptr);
#ifdef _WIN32
    (void) port;
    const WinFirewall::Snapshot snap = WinFirewall::read_system_snapshot();
    if (!snap.ok) {
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Windows Firewall could not be read: " << snap.error;
        fw.note    = "Windows Firewall could not be checked for " + label + ".";
        fw.command = netsh_hint;
        return fw;
    }
    std::vector<std::string> rules, blocks, nets;
    for (const WinFirewall::Rule& r : snap.rules) {
        if (!r.inbound || !r.enabled || !WinFirewall::same_program(r.program, exe)) continue;
        const std::string profiles = (r.profiles & WinFirewall::ProfileAll) == WinFirewall::ProfileAll ? std::string("Any") :
                                                                                                       WinFirewall::profiles_text(r.profiles);
        (r.allow ? rules : blocks).push_back(profiles);
    }
    for (int bit : { WinFirewall::ProfileDomain, WinFirewall::ProfilePrivate, WinFirewall::ProfilePublic })
        if (snap.current_profiles & bit) nets.push_back(WinFirewall::profiles_text(bit));
    // Only the profiles the PC's live networks are in matter: a rule that covers Public does
    // nothing for a phone on a network Windows filed as Private.
    auto covers = [](const std::vector<std::string>& rs, const std::string& n) {
        for (const std::string& r : rs)
            if (r == "Any" || lower(r).find(lower(n)) != std::string::npos) return true;
        return false;
    };
    std::vector<std::string> uncovered, denied;
    for (const std::string& n : nets) {
        if (covers(blocks, n) && std::find(denied.begin(), denied.end(), n) == denied.end()) denied.push_back(n);
        else if (!covers(rules, n) && std::find(uncovered.begin(), uncovered.end(), n) == uncovered.end()) uncovered.push_back(n);
    }
    fw.networks = join_words(nets, ", ");
    // One short sentence for the page; the exact netsh line goes in `command`, shown only behind
    // "Show command" (hub.html). `note` used to carry both - callers that still want the full
    // wording (older readers, logging) can concatenate note + " " + command themselves.
    if (!denied.empty()) {
        // Windows writes one of these when the user dismisses its "allow access?" prompt, and a
        // block rule wins over any allow rule, so this has to be reported ahead of them.
        fw.state   = "blocked";
        fw.note    = "Windows Firewall has a rule that blocks " + label + " on this " +
                     join_words(denied, " and ") + " network.";
        fw.command = netsh_hint;
    } else if (rules.empty()) {
        fw.state   = "missing";
        fw.note    = "Windows Firewall has no rule for " + label + " on this network.";
        fw.command = netsh_hint;
    } else if (!uncovered.empty()) {
        fw.state   = "partial";
        fw.note    = "Windows Firewall allows " + label + " on " + join_words(rules, " / ") +
                     " networks, but this PC is on " + join_words(uncovered, " and ") + ".";
        fw.command = netsh_hint;
    } else {
        fw.state = "allowed";
        fw.note  = "";
    }
#else
    (void) netsh_hint; // a Windows command: never shown here
    fw = firewall_query_posix(exe, port, port_hi > port ? port_hi : port, label, udp);
#endif
    return fw;
}

// go2rtc's call site: the hub page appends its own "video still works without it" sentence
// (resources/web/orca/hub.html, videoLine()), so the note here stays generic.
static FirewallState firewall_query_go2rtc(const std::string& exe, int port)
{
    return firewall_query(exe, port, "go2rtc.exe",
        "netsh advfirewall firewall add rule name=\"go2rtc\" dir=in action=allow program=\"" + exe +
        "\" protocol=TCP localport=" + std::to_string(port) + " profile=private,domain",
        0, /*udp*/ true);
}

// The Host header must name this PC's loopback (a DNS-rebound name is not accepted).
static bool loopback_host(const std::string& host)
{
    if (host.empty()) return false;
    std::string h = host;
    if (h[0] == '[') { const size_t e = h.find(']'); if (e != std::string::npos) h = h.substr(0, e + 1); }
    else { const size_t c = h.find(':'); if (c != std::string::npos) h = h.substr(0, c); }
    return h == "127.0.0.1" || h == "localhost" || h == "[::1]";
}

// Rewrite a request head for go2rtc: drop the client's Cookie and Authorization, drop the hub's
// own `lt` query parameter, attach the hub's go2rtc credentials.
static std::string go2rtc_head(const std::string& head, const std::string& auth)
{
    std::string out;
    size_t      pos   = 0;
    bool        first = true;
    while (pos < head.size()) {
        size_t nl = head.find("\r\n", pos);
        if (nl == std::string::npos) nl = head.size();
        const std::string line = head.substr(pos, nl - pos);
        pos = nl + 2;
        if (first) {
            first = false;
            std::istringstream is(line);
            std::string        m, t, v;
            is >> m >> t >> v;
            const size_t q = t.find('?');
            if (q != std::string::npos) {
                const std::string  path = t.substr(0, q);
                std::istringstream qs(t.substr(q + 1));
                std::string        kv, kept;
                while (std::getline(qs, kv, '&')) {
                    if (kv.compare(0, 3, "lt=") == 0) continue;
                    if (!kept.empty()) kept += '&';
                    kept += kv;
                }
                t = kept.empty() ? path : path + "?" + kept;
            }
            out += m + " " + t + " " + v + "\r\n";
            continue;
        }
        if (line.empty()) break;
        const std::string key = lower(line.substr(0, line.find(':')));
        if (key == "cookie" || key == "authorization") continue;
        out += line + "\r\n";
    }
    out += "Authorization: " + auth + "\r\n\r\n";
    return out;
}

// Snapmaker U1 (camera-streamer behind nginx): the Stream tab embeds http://<ip>/webcam/webrtc,
// which only a browser on the LAN can reach. The same server offers raw H.264 at
// /webcam/stream.h264, which go2rtc can carry to a phone anywhere - via the relay below.
static std::string u1_h264_url(const json& host)
{
    const std::string rurl = host.value("rurl", "");
    const std::string tail = "/webcam/webrtc";
    if (rurl.compare(0, 7, "http://") != 0) return "";
    std::string u = rurl;
    while (!u.empty() && u.back() == '/') u.pop_back();
    if (u.size() <= tail.size() || u.compare(u.size() - tail.size(), tail.size(), tail) != 0) return "";
    const std::string hostport = u.substr(7, u.size() - 7 - tail.size());
    if (hostport.empty() || hostport.find('/') != std::string::npos) return "";
    return "http://" + hostport + "/webcam/stream.h264";
}

static std::string u1_stream_name(const std::string& id)
{
    std::string n = "u1_";
    for (unsigned char c : id) n += Slic3r::is_ascii_alnum(c) ? (char) c : '_';
    return n;
}

static std::string encode_component(const std::string& s)
{
    static const char* hx = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (Slic3r::is_ascii_alnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += (char) c;
        else { out += '%'; out += hx[c >> 4]; out += hx[c & 15]; }
    }
    return out;
}

// ---- derived cameras (see RemoteHub.hpp, tests/design_app_add_camera.md) ----------------------
// A LAN host as a derived camera may use it: a bare host name or IPv4 address, nothing that could
// carry a port, a path, credentials or a second URL into go2rtc's config or a relay query.
static bool derived_host_ok(const std::string& host)
{
    return !host.empty() && host.size() <= 253 &&
           host.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-_") == std::string::npos;
}

// The Stream tab's hosts as camera_for_printer candidates (the same join summary_json makes).
static std::vector<Testing::CameraCandidate> stream_tab_candidates(const json& state)
{
    std::vector<Testing::CameraCandidate> out;
    if (!state.is_object()) return out;
    const json hosts = state.value("hosts", json::array());
    if (!hosts.is_array()) return out;
    for (const auto& h : hosts) {
        if (!h.is_object()) continue;
        std::string url_host = SnapmakerLan::host_of(h.value("rurl", ""));
        if (url_host.empty()) url_host = SnapmakerLan::host_of(h.value("rsrc", ""));
        out.push_back({ h.value("id", std::string()), h.value("alias", std::string()), h.value("ip", std::string()), url_host });
    }
    return out;
}

static json parse_state_or_empty(const std::string& state)
{
    try {
        json j = json::parse(state.empty() ? std::string("{}") : state);
        if (j.is_object()) return j;
    } catch (...) {}
    return json::object();
}

Testing::SavedAccessCode Testing::saved_access_code(const std::string& appconfig_text, const std::string& serial)
{
    SavedAccessCode out;
    // The JSON object, without the "# MD5 checksum ..." line AppConfig::save appends after it.
    const size_t end = appconfig_text.rfind('}');
    if (end == std::string::npos) return out;
    json j;
    try { j = json::parse(appconfig_text.substr(0, end + 1)); } catch (...) { return out; }
    if (!j.is_object()) return out;
    out.readable = true;
    if (serial.empty()) return out;
    for (const char* section : { "user_access_code", "access_code" }) {
        const auto s = j.find(section);
        if (s == j.end() || !s->is_object()) continue;
        const auto v = s->find(serial);
        if (v != s->end() && v->is_string() && !v->get<std::string>().empty()) {
            out.code = v->get<std::string>();
            return out;
        }
    }
    return out;
}

// The refusal sentences the apps show (tests/design_app_add_camera.md; PR text of #1411).
static const char* const MSG_NEEDS_SLICER   = "Open EdgeSlicer on the PC and select this printer once, so the PC can share its camera.";
static const char* const MSG_LIVEVIEW_OFF   = "LAN Only Liveview is off on this printer. Turn it on in the printer's settings.";
static const char* const MSG_NO_LAN_STREAM  = "This printer offers no camera stream on the local network.";
static const char* const MSG_NO_CAMERA      = "This printer reports no camera.";
static const char* const MSG_NO_LAN_ADDRESS = "The PC does not know this printer's address on the network.";
static const char* const MSG_NO_CODE        = "The PC has no access code saved for this printer. Connect to it once in EdgeSlicer on the PC.";
static const char* const MSG_UNREADABLE     = "The PC could not read EdgeSlicer's settings. Try again in a moment.";

void Testing::apply_saved_code(DeriveResult& res, const SavedAccessCode& saved)
{
    res.needs_code = false;
    auto refuse = [&res](int status, const char* code, const char* message) {
        res.status  = status;
        res.code    = code;
        res.message = message;
        res.cam     = DerivedCamera();
    };
    if (!saved.readable) return refuse(503, "settings_unreadable", MSG_UNREADABLE);
    // The same rule own_camera_stream / BambuCamRelay apply to a code.
    bool code_ok = !saved.code.empty() && saved.code.size() <= 32;
    for (unsigned char ch : saved.code)
        if (ch < 0x21 || ch > 0x7e) code_ok = false;
    if (!code_ok) return refuse(409, "no_access_code", MSG_NO_CODE);
    res.cam.code = saved.code;
}

static bool parse_ipv4(const std::string& s, uint32_t& out)
{
    uint32_t v = 0;
    int      parts = 0;
    size_t   i     = 0;
    while (parts < 4) {
        if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
        unsigned n = 0, digits = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') {
            n = n * 10 + unsigned(s[i] - '0');
            if (++digits > 3 || n > 255) return false;
            ++i;
        }
        v = (v << 8) | n;
        ++parts;
        if (parts < 4) {
            if (i >= s.size() || s[i] != '.') return false;
            ++i;
        }
    }
    if (i != s.size()) return false;
    out = v;
    return true;
}

bool Testing::lan_camera_address_ok(const std::string& ip, const std::vector<Ipv4Subnet>& own)
{
    uint32_t a = 0;
    if (!parse_ipv4(ip, a)) return false;
    const bool private_or_link_local = (a >> 24) == 10 || (a >> 20) == ((172u << 4) | 1u) || (a >> 16) == ((192u << 8) | 168u) ||
                                       (a >> 16) == ((169u << 8) | 254u);
    if (!private_or_link_local) return false;
    for (const Ipv4Subnet& s : own) {
        uint32_t n = 0;
        if (s.prefix < 8 || s.prefix > 32 || !parse_ipv4(s.addr, n)) continue;
        const uint32_t mask = s.prefix == 32 ? 0xffffffffu : ~(0xffffffffu >> s.prefix);
        if ((a & mask) == (n & mask) && a != n) return true; // the PC's own address is not a printer
    }
    return false;
}

Testing::BambuCameraRow Testing::bambu_camera_row(const std::string& dev_ip, const std::string& net_reported_ip,
                                                  const std::string& liveview_word, bool has_camera)
{
    BambuCameraRow out;
    out.ip = BambuNetInfo::camera_address(dev_ip, net_reported_ip);
    json h;
    h["vendor"] = "bambu";
    if (liveview_word == "rtsps" || liveview_word == "rtsp" || liveview_word == "local" || liveview_word == "off" || liveview_word == "none") {
        h["liveview"]   = liveview_word;
        const bool off  = liveview_word == "off";
        const bool none = liveview_word == "none";
        if (!off && !none) h["rkind"] = liveview_word == "local" ? "p1" : "go2rtc";
        h["available"] = has_camera && !off && !none;
        if (!has_camera || none) h["why"] = "no_camera";
        else if (off)            h["why"] = "lan_liveview_off";
    }
    out.camera_hint = h.dump();
    return out;
}

bool Testing::camera_inputs_changed(const std::string& old_row_json, const std::string& new_row_json)
{
    json a, b;
    try { a = json::parse(old_row_json.empty() ? std::string("{}") : old_row_json); } catch (...) { a = json::object(); }
    try { b = json::parse(new_row_json.empty() ? std::string("{}") : new_row_json); } catch (...) { b = json::object(); }
    if (!a.is_object()) a = json::object();
    if (!b.is_object()) b = json::object();
    const json none = nullptr;
    auto field = [&none](const json& r, const char* k) -> const json& { const auto it = r.find(k); return it == r.end() ? none : *it; };
    return field(a, "camera_hint") != field(b, "camera_hint") || field(a, "ip") != field(b, "ip");
}

std::string Testing::derived_stream_name(const DerivedCamera& c)
{
    if (c.kind == "u1" || (c.kind == "moonraker" && c.rkind == "url")) return u1_stream_name(c.id);
    if ((c.kind == "bambu" || c.kind == "moonraker" || c.kind == "flashforge") && c.rkind == "go2rtc") {
        std::string n = "d_";
        for (unsigned char ch : c.id) n += Slic3r::is_ascii_alnum(ch) ? (char) ch : '_';
        return n;
    }
    return {};
}

std::set<std::string> Testing::derived_watched_in_go2rtc(const std::map<std::string, DerivedCamera>& derived,
                                                         const std::map<std::string, Go2rtcLiveStream>& live)
{
    std::set<std::string> out;
    for (const auto& kv : derived) {
        const std::string name = derived_stream_name(kv.second);
        if (name.empty()) continue;
        for (auto it = live.lower_bound(name); it != live.end() && it->first.compare(0, name.size(), name) == 0; ++it) {
            const bool same_or_variant = it->first.size() == name.size() || it->first[name.size()] == '_';
            if (same_or_variant && it->second.consumers > 0) {
                out.insert(kv.first);
                break;
            }
        }
    }
    return out;
}

// hub.log names a printer by a short prefix of its id only (never its address).
static std::string log_id(const std::string& id) { return id.substr(0, std::min<size_t>(id.size(), 6)) + (id.size() > 6 ? "..." : ""); }
// The same for a request path: ".../printers/<id>/rule".
static std::string log_path(const std::string& path)
{
    const size_t at = path.find("/printers/");
    if (at == std::string::npos) return path;
    const size_t id  = at + 10;
    const size_t end = std::min(path.find('/', id), path.size());
    return path.substr(0, id) + log_id(path.substr(id, end - id)) + path.substr(end);
}

std::string Testing::derived_camera_log(const DerivedCamera& c, const std::string& outcome)
{
    std::string kind = c.kind;
    if (!c.proto.empty()) kind += "/" + c.proto;
    return "RemoteHub: camera for printer " + log_id(c.id) + " (" + kind + ") " + outcome;
}

std::string Testing::derive_refusal_json(const DeriveResult& r)
{
    return json{ { "error", r.message }, { "code", r.code } }.dump();
}

std::string Testing::derived_cameras_json(const std::map<std::string, DerivedCamera>& derived, long long now_ms, long long idle_ms)
{
    json out = json::array();
    for (const auto& kv : derived) {
        const DerivedCamera& c = kv.second;
        out.push_back(json{ { "id", c.id }, { "alias", c.alias }, { "kind", c.kind },
                            { "kind_label", derived_kind_label(c.kind, c.proto) }, { "derived_at", c.derived_at },
                            { "idle_s", now_ms > c.last_used ? (now_ms - c.last_used) / 1000 : 0 },
                            { "expires_in_s", std::max<long long>(0, (c.last_used + idle_ms - now_ms) / 1000) } });
    }
    return out.dump();
}

std::vector<Testing::CameraCandidate> Testing::camera_candidates(const std::string& state)
{
    return stream_tab_candidates(parse_state_or_empty(state));
}

bool Testing::DeriveFailureCache::cacheable(const std::string& code)
{
    return code == "lan_liveview_off" || code == "no_access_code" || code == "no_camera";
}

void Testing::DeriveFailureCache::put(const std::string& id, const DeriveResult& r, long long now_ms, long long ttl_ms, size_t cap)
{
    if (!cacheable(r.code) || ttl_ms <= 0 || cap == 0) return;
    for (auto it = m.begin(); it != m.end();)
        it = it->second.until <= now_ms ? m.erase(it) : std::next(it);
    // Bounded: at the cap, the entry closest to expiring makes room (any printer id can be asked).
    while (m.size() >= cap && !m.count(id)) {
        auto soonest = m.begin();
        for (auto it = m.begin(); it != m.end(); ++it)
            if (it->second.until < soonest->second.until) soonest = it;
        m.erase(soonest);
    }
    Entry e;
    e.until   = now_ms + ttl_ms;
    e.status  = r.status;
    e.code    = r.code;
    e.message = r.message;
    m[id]     = e;
}

bool Testing::DeriveFailureCache::get(const std::string& id, long long now_ms, DeriveResult& out)
{
    const auto it = m.find(id);
    if (it == m.end()) return false;
    if (it->second.until <= now_ms) {
        m.erase(it);
        return false;
    }
    out         = DeriveResult();
    out.status  = it->second.status;
    out.code    = it->second.code;
    out.message = it->second.message;
    return true;
}

// ---- derived cameras, PR 4: Moonraker print hosts and FlashForge (see RemoteHub.hpp) ----
static std::string lower_ascii(std::string s)
{
    for (char& ch : s) ch = Slic3r::ascii_tolower(ch);
    return s;
}

Testing::CameraProbeTarget Testing::camera_probe_target(const std::string& row_json)
{
    CameraProbeTarget t;
    json row;
    try { row = json::parse(row_json.empty() ? std::string("null") : row_json); } catch (...) { return t; }
    if (!row.is_object()) return t;
    const std::string id = row.value("id", std::string());
    if (id.compare(0, 3, "ph:") != 0 || id.size() <= 3) return t;
    const std::string host_type = row.value("host_type", std::string());
    if (PrintHostDevices::speaks_moonraker(host_type)) t.family = "moonraker";
    else if (host_type == "flashforge") t.family = "flashforge";
    else return t;
    std::string addr = row.value("url", std::string());
    if (addr.empty()) addr = row.value("ip", std::string());
    while (!addr.empty() && (addr.front() == ' ' || addr.front() == '\t')) addr.erase(addr.begin());
    while (!addr.empty() && (addr.back() == ' ' || addr.back() == '\t')) addr.pop_back();
    std::string scheme = "http", rest = addr;
    const std::string low = lower_ascii(addr);
    if (low.compare(0, 7, "http://") == 0) rest = addr.substr(7);
    else if (low.compare(0, 8, "https://") == 0) { scheme = "https"; rest = addr.substr(8); }
    else if (low.find("://") != std::string::npos) return t; // another scheme: no address the hub can use
    const size_t cut = rest.find_first_of("/?#");
    const std::string hostport = rest.substr(0, cut);
    std::string       path     = cut == std::string::npos ? std::string() : rest.substr(cut);
    const size_t      q        = path.find_first_of("?#");
    if (q != std::string::npos) path = path.substr(0, q);
    while (!path.empty() && path.back() == '/') path.pop_back();
    if (hostport.empty() || hostport.find('@') != std::string::npos) return t;
    std::string host = hostport, port;
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) {
        host = hostport.substr(0, colon);
        port = hostport.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos || std::stoi(port) < 1 ||
            std::stoi(port) > 65535)
            return t;
    }
    if (!derived_host_ok(host)) return t;
    if (path.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ/._-~") != std::string::npos) path.clear();
    t.host = host;
    if (t.family == "moonraker") {
        t.api_base = scheme + "://" + hostport + path;
        t.web_base = scheme + "://" + host + (port.empty() || port == "7125" ? std::string() : ":" + port);
    } else {
        t.api_base = "http://" + host + ":8898";
    }
    return t;
}

bool Testing::camera_url_ok(const std::string& url, const std::vector<std::string>& schemes, std::string& host_out)
{
    host_out.clear();
    if (url.empty() || url.size() > 1024) return false;
    for (unsigned char ch : url)
        if (ch <= 0x20 || ch >= 0x7f || std::strchr("#\"'\\<>`|{}^", (char) ch) != nullptr) return false;
    const size_t sep = url.find("://");
    if (sep == std::string::npos || sep == 0) return false;
    const std::string scheme = lower_ascii(url.substr(0, sep));
    if (std::find(schemes.begin(), schemes.end(), scheme) == schemes.end()) return false;
    const std::string rest      = url.substr(sep + 3);
    std::string       authority = rest.substr(0, rest.find_first_of("/?"));
    const size_t      at        = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    std::string  host  = authority;
    const size_t colon = authority.rfind(':');
    if (colon != std::string::npos) {
        host                   = authority.substr(0, colon);
        const std::string port = authority.substr(colon + 1);
        if (port.empty() || port.size() > 5 || port.find_first_not_of("0123456789") != std::string::npos) return false;
        const int p = std::stoi(port);
        if (p < 1 || p > 65535) return false;
    }
    if (!derived_host_ok(host)) return false;
    host_out = host;
    return true;
}

bool Testing::camera_host_allowed(const std::string& camera_host, const std::string& printer_host, const std::vector<Ipv4Subnet>& own)
{
    if (camera_host.empty()) return false;
    if (!printer_host.empty() && lower_ascii(camera_host) == lower_ascii(printer_host)) return true;
    return lan_camera_address_ok(camera_host, own);
}

static const char* const MSG_MR_NO_WEBCAM  = "This printer has no webcam set up in its web interface (Mainsail / Fluidd).";
static const char* const MSG_MR_ALL_OFF    = "This printer's webcams are all switched off in its web interface.";
static const char* const MSG_MR_UNPLAYABLE = "This printer's webcam type cannot be played through the PC; only MJPEG and camera-streamer WebRTC webcams can.";
static const char* const MSG_FF_REFUSED    = "The FlashForge printer refused the PC's request for its camera. Check the serial number and check code saved for it in EdgeSlicer.";
static const char* const MSG_FF_NO_STREAM  = "This FlashForge printer reports no camera stream.";

// A webcam's stream_url as Mainsail / Fluidd resolve it: relative to the web interface's origin.
static std::string resolve_webcam_url(const std::string& url, const std::string& web_base)
{
    if (url.find("://") != std::string::npos) return url;
    // "scheme:..." (echo:, exec:, ffmpeg:...) is an absolute URL, not a path: camera_url_ok refuses it.
    const size_t colon = url.find(':');
    if (colon != std::string::npos && colon > 0 && Slic3r::is_ascii_alpha((unsigned char) url[0]) &&
        url.find_first_of("/?") > colon)
        return url;
    if (url.compare(0, 2, "//") == 0) {
        const size_t sep = web_base.find("://");
        return (sep == std::string::npos ? std::string("http") : web_base.substr(0, sep)) + ":" + url;
    }
    if (web_base.empty()) return "";
    return web_base + (url.compare(0, 1, "/") == 0 ? url : "/" + url);
}

Testing::CameraPlan Testing::moonraker_webcam_plan(const std::string& body, const std::string& web_base, const std::string& printer_host,
                                                   const std::vector<Ipv4Subnet>& own)
{
    CameraPlan out;
    auto no = [&out](const char* message) {
        out         = CameraPlan();
        out.code    = "no_camera";
        out.message = message;
        return out;
    };
    json j;
    try { j = json::parse(body); } catch (...) { return no(MSG_MR_NO_WEBCAM); }
    json cams;
    if (j.is_object() && j.contains("result") && j["result"].is_object() && j["result"].contains("webcams")) cams = j["result"]["webcams"];
    else if (j.is_object() && j.contains("webcams")) cams = j["webcams"];
    if (!cams.is_array() || cams.empty()) return no(MSG_MR_NO_WEBCAM);
    std::vector<const json*> order;
    for (const json& w : cams) // the one flagged default first, then the list's own order
        if (w.is_object() && w.contains("default") && w["default"].is_boolean() && w["default"].get<bool>()) order.push_back(&w);
    for (const json& w : cams)
        if (w.is_object() && std::find(order.begin(), order.end(), &w) == order.end()) order.push_back(&w);
    bool any_enabled = false;
    for (const json* wp : order) {
        const json& w = *wp;
        if (w.contains("enabled") && !(w["enabled"].is_boolean() && w["enabled"].get<bool>())) continue;
        any_enabled = true;
        const std::string service = lower_ascii(w.contains("service") && w["service"].is_string() ? w["service"].get<std::string>() : std::string());
        const std::string stream  = w.contains("stream_url") && w["stream_url"].is_string() ? w["stream_url"].get<std::string>() : std::string();
        if (stream.empty()) continue; // a snapshot-only webcam
        std::string url = resolve_webcam_url(stream, web_base), host;
        if (service == "mjpegstreamer" || service == "mjpegstreamer-adaptive") {
            if (!camera_url_ok(url, { "http", "https" }, host) || !camera_host_allowed(host, printer_host, own)) continue;
            out.proto = "mjpeg";
        } else if (service == "webrtc-camerastreamer") {
            // Only camera-streamer at /webcam/webrtc: the U1 relay reads /webcam/stream.h264 beside it.
            while (!url.empty() && url.back() == '/') url.pop_back();
            const std::string tail = "/webcam/webrtc";
            if (lower_ascii(url).compare(0, 7, "http://") != 0 || url.size() <= 7 + tail.size() ||
                url.compare(url.size() - tail.size(), tail.size(), tail) != 0)
                continue;
            const std::string hostport = url.substr(7, url.size() - 7 - tail.size());
            if (hostport.find_first_of("/?@") != std::string::npos) continue;
            url = "http://" + hostport + tail;
            if (!camera_url_ok(url, { "http" }, host) || !camera_host_allowed(host, printer_host, own)) continue;
            out.proto = "webrtc";
        } else {
            continue; // hlsstream, iframe, a service this hub does not know
        }
        out.ok      = true;
        out.service = service;
        out.url     = url;
        out.host    = host;
        return out;
    }
    return no(any_enabled ? MSG_MR_UNPLAYABLE : MSG_MR_ALL_OFF);
}

Testing::CameraPlan Testing::flashforge_camera_plan(const std::string& body, const std::string& printer_host, const std::vector<Ipv4Subnet>& own)
{
    CameraPlan out;
    auto no = [&out](const char* message) {
        out         = CameraPlan();
        out.code    = "no_camera";
        out.message = message;
        return out;
    };
    json j;
    try { j = json::parse(body); } catch (...) { return no(MSG_FF_NO_STREAM); }
    if (!j.is_object()) return no(MSG_FF_NO_STREAM);
    if (j.contains("code") && j["code"].is_number_integer() && j["code"].get<long long>() != 0) return no(MSG_FF_REFUSED);
    std::string url;
    if (j.contains("detail") && j["detail"].is_object() && j["detail"].contains("cameraStreamUrl") && j["detail"]["cameraStreamUrl"].is_string())
        url = j["detail"]["cameraStreamUrl"].get<std::string>();
    else if (j.contains("cameraStreamUrl") && j["cameraStreamUrl"].is_string())
        url = j["cameraStreamUrl"].get<std::string>();
    if (url.empty()) return no(MSG_FF_NO_STREAM);
    std::string host;
    if (camera_url_ok(url, { "rtsp", "rtsps" }, host)) out.proto = "rtsp";
    else if (camera_url_ok(url, { "http", "https" }, host)) out.proto = "mjpeg";
    else return no(MSG_FF_NO_STREAM);
    if (!camera_host_allowed(host, printer_host, own)) return no(MSG_FF_NO_STREAM);
    out.ok      = true;
    out.service = "flashforge";
    out.url     = url;
    out.host    = host;
    return out;
}

void Testing::apply_camera_plan(DeriveResult& res, const CameraPlan& plan, bool have_ffmpeg)
{
    res.needs_probe = false;
    auto refuse = [&res](int status, const std::string& code, const std::string& message) {
        res.status  = status;
        res.code    = code;
        res.message = message;
        res.cam     = DerivedCamera();
    };
    if (!plan.ok) {
        const std::string code = plan.code.empty() ? std::string("no_camera") : plan.code;
        return refuse(code == "printer_unreachable" ? 503 : 409, code,
                      plan.message.empty() ? std::string("This printer's camera cannot be played through the PC yet.") : plan.message);
    }
    if (plan.proto == "mjpeg" && !have_ffmpeg)
        return refuse(409, "no_camera",
                      "This printer's camera sends MJPEG, which the PC can only relay with EdgeSlicer's video converter (ffmpeg), and it is missing. Reinstall EdgeSlicer on the PC.");
    res.cam.proto       = plan.proto;
    res.cam.src         = plan.url;
    res.cam.ip          = plan.host;
    res.cam.rkind       = plan.proto == "webrtc" ? "url" : "go2rtc";
    res.cam.probed_from = res.probe.api_base;
}

Testing::DeriveResult Testing::derive_camera(const std::string& printer_id, const std::string& row_json, const std::string& stream_tab_state,
                                             long long now_ms, const std::function<SavedAccessCode(const std::string& serial)>& saved_code,
                                             const std::vector<Ipv4Subnet>& own_subnets)
{
    DeriveResult res;
    auto refuse = [&res](int status, const char* code, const char* message) {
        res.status  = status;
        res.code    = code;
        res.message = message;
        return res;
    };
    json row;
    try { row = json::parse(row_json.empty() ? std::string("null") : row_json); } catch (...) { row = nullptr; }
    if (printer_id.empty() || !row.is_object())
        return refuse(404, "no_printer", "The PC does not know this printer.");
    if (!(row.contains("configured") && row["configured"].is_boolean() && row["configured"].get<bool>()))
        return refuse(409, "not_configured", "This printer is no longer set up in EdgeSlicer on the PC.");

    const std::string row_ip = row.value("ip", std::string());
    // A camera the owner put on the Stream tab for this printer always wins.
    const std::string have = camera_for_printer(printer_id, row_ip, stream_tab_candidates(parse_state_or_empty(stream_tab_state)));
    if (!have.empty()) {
        res.existing = have;
        return res;
    }

    const std::string kind = row.value("kind", std::string());
    std::string       name = row.value("name", std::string());
    if (name.empty()) name = printer_id;
    DerivedCamera c;
    c.id         = printer_id;
    c.alias      = name;
    c.derived_at = now_ms;
    c.last_used  = now_ms;

    const json hint = row.contains("camera_hint") && row["camera_hint"].is_object() ? row["camera_hint"] : json::object();
    if (kind == "snapmaker" && printer_id.compare(0, 3, "sm:") == 0) {
        // A LAN Snapmaker U1: camera-streamer behind the printer's nginx, the Stream tab's "auto"
        // kind. The hub relays its raw H.264 into go2rtc (u1_h264_url), so it plays anywhere.
        const std::string model = row.value("model", std::string());
        if (!model.empty() && model.find("U1") == std::string::npos)
            return refuse(409, "no_camera", "This printer's camera cannot be played through the PC yet.");
        if (!derived_host_ok(row_ip)) return refuse(409, "no_lan_address", MSG_NO_LAN_ADDRESS);
        c.kind  = "u1";
        c.rkind = "url";
        c.ip    = row_ip;
    } else if (hint.value("vendor", std::string()) == "elegoo" && hint.value("rkind", std::string()) == "elegoo" && !row.contains("cc2")) {
        // An Elegoo Centauri Carbon: the hub's one relay connection to the printer's camera.
        if (hint.contains("available") && hint["available"].is_boolean() && !hint["available"].get<bool>())
            return refuse(409, "no_camera", MSG_NO_CAMERA);
        std::string host = ElegooCam::host_from_address(hint.value("ip", std::string()));
        if (host.empty()) host = ElegooCam::host_from_address(row_ip);
        if (!derived_host_ok(host)) return refuse(409, "no_lan_address", MSG_NO_LAN_ADDRESS);
        c.kind  = "elegoo";
        c.rkind = "elegoo";
        c.ip    = host;
    } else if (kind == "bambu") {
        // A Bambu printer, LAN mode or cloud-bound: its LAN liveview, as the Device tab's own live
        // view plays it (MediaPlayCtrl::try_play_own - which does not look at lan_mode either). The
        // protocol is the one the printer reported to the window holding its MQTT session, carried
        // on the row (bambu_camera_row) and remembered by the hub across other windows' rows.
        const std::string lv = hint.value("vendor", std::string()) == "bambu" ? hint.value("liveview", std::string()) : std::string();
        if (lv != "rtsps" && lv != "rtsp" && lv != "local" && lv != "off" && lv != "none")
            return refuse(409, "needs_slicer", MSG_NEEDS_SLICER);
        if (lv == "off") return refuse(409, "lan_liveview_off", MSG_LIVEVIEW_OFF);
        if (lv == "none") return refuse(409, "no_camera", MSG_NO_LAN_STREAM);
        if (hint.contains("available") && hint["available"].is_boolean() && !hint["available"].get<bool>())
            return refuse(409, "no_camera", MSG_NO_CAMERA);
        // The access code goes to this address: only a private / link-local one on a network this
        // PC is on, never a public address or a host name a row might carry.
        if (!lan_camera_address_ok(row_ip, own_subnets)) return refuse(409, "no_lan_address", MSG_NO_LAN_ADDRESS);
        c.kind  = "bambu";
        c.proto = lv;
        c.rkind = lv == "local" ? "p1" : "go2rtc";
        c.ip    = row_ip;
    } else if (const CameraProbeTarget t = camera_probe_target(row_json); !t.family.empty()) {
        // A Moonraker / Klipper print host or a FlashForge printer (PR 4): only the printer knows its
        // camera (Moonraker's webcam list, FlashForge's LAN detail), so the caller asks it - after its
        // own checks (rate) - and applies the answer (apply_camera_plan).
        if (t.host.empty()) return refuse(409, "no_lan_address", MSG_NO_LAN_ADDRESS);
        c.kind          = t.family;
        c.ip            = t.host;
        res.cam         = c;
        res.needs_probe = true;
        res.probe       = t;
        return res;
    } else {
        // The Centauri Carbon 2, Creality, Prusa and the rest: not derived yet.
        return refuse(409, "no_camera", "This printer's camera cannot be played through the PC yet.");
    }
    // The address the camera would play from can differ from the row's (a CC1's camera_hint ip):
    // a Stream-tab camera on that address covers it too, and state_with_derived() would hide the
    // derived one - so answer with the Stream-tab camera instead of an empty host.
    if (c.ip != row_ip) {
        const std::string covered = camera_for_printer(printer_id, c.ip, stream_tab_candidates(parse_state_or_empty(stream_tab_state)));
        if (!covered.empty()) {
            res.existing = covered;
            return res;
        }
    }
    res.cam = c;
    // A Bambu camera's last step, the saved access code (D3): here when the caller gave a reader,
    // else after the caller's own checks (relay, rate), so the settings file is read last of all.
    if (c.kind == "bambu") {
        if (saved_code) apply_saved_code(res, saved_code(printer_id));
        else            res.needs_code = true;
    }
    return res;
}

// A derived camera as a Stream-tab host, with what each reader looks at.
static json derived_host(const Testing::DerivedCamera& c)
{
    json h;
    h["id"]      = c.id;
    h["alias"]   = c.alias;
    h["rkind"]   = c.rkind;
    h["rcam"]    = c.rkind == "url" ? "url" : c.rkind;
    h["ip"]      = c.ip;
    h["derived"] = true;
    // A U1's rurl is what u1_h264_url() recognises - the camera-streamer page - so the go2rtc
    // relay, the mosaic and /relay/h264 treat it exactly like a Stream-tab U1.
    if (c.kind == "u1") h["rurl"] = "http://" + c.ip + "/webcam/webrtc";
    if (c.kind == "moonraker" || c.kind == "flashforge") {
        // PR 4. Camera-streamer (WebRTC) as a U1: its page as rurl, which u1_h264_url() relays into
        // go2rtc. MJPEG through go2rtc's ffmpeg source, re-encoded to H.264 (the phones' players take
        // fMP4 over /api/ws, which MJPEG is not); RTSP as it is. phone_host_json drops rsrc / ip.
        h["rcam"] = c.kind;
        if (c.rkind == "url") {
            h["rurl"] = c.src;
        } else {
            h["rname"] = Testing::derived_stream_name(c);
            h["rsrc"]  = c.proto == "mjpeg" ? "ffmpeg:" + c.src + "#video=h264" : c.src;
        }
    }
    if (c.kind == "bambu") {
        // What a Stream-tab Bambu tile carries for the hub-side readers: the code for lookup_host
        // (/bambu) and the mosaic, and for RTSPS/RTSP the go2rtc stream under a printer-id name.
        // phone_host_json whitelists its fields, so none of ip / code / rsrc reaches a phone.
        h["code"] = c.code;
        h["rcam"] = c.proto == "local" ? "p1" : c.proto;
        if (c.rkind == "go2rtc") {
            h["rname"] = Testing::derived_stream_name(c);
            h["rsrc"]  = c.proto == "rtsps" ? "rtspx://bblp:" + Testing::js_encode_uri_component(c.code) + "@" + c.ip + ":322/streaming/live/1"
                                            : "rtsp://bblp:" + Testing::js_encode_uri_component(c.code) + "@" + c.ip + "/streaming/live/1";
        }
    }
    return h;
}

static bool derived_covered(const Testing::DerivedCamera& c, const std::vector<Testing::CameraCandidate>& tab)
{
    return !Testing::camera_for_printer(c.id, c.ip, tab).empty();
}

std::string Testing::state_with_derived(const std::string& stream_tab_state, const std::map<std::string, DerivedCamera>& derived)
{
    if (derived.empty()) return stream_tab_state;
    json j = parse_state_or_empty(stream_tab_state);
    if (!j.contains("hosts") || !j["hosts"].is_array()) j["hosts"] = json::array();
    const std::vector<CameraCandidate> tab = stream_tab_candidates(j);
    for (const auto& kv : derived)
        if (!derived_covered(kv.second, tab)) j["hosts"].push_back(derived_host(kv.second));
    return j.dump();
}

bool Testing::mosaic_cell_for_host(const std::string& host_json, int relay_port, int rtsp_port, int fps, HubMosaic::Cell& c)
{
    json h;
    try { h = json::parse(host_json); } catch (...) { return false; }
    if (!h.is_object()) return false;
    const std::string id    = h.value("id", std::string());
    const std::string rkind = h.value("rkind", std::string());
    std::string       rname = h.value("rname", std::string());
    if (!u1_h264_url(h).empty()) rname = u1_stream_name(id);
    HubMosaic::Cell cell;
    cell.id    = id;
    cell.label = h.value("alias", std::string()).empty() ? id : h.value("alias", std::string());
    if (!rname.empty() && (rkind == "go2rtc" || !u1_h264_url(h).empty())) {
        if (rtsp_port > 0) {
            cell.kind = HubMosaic::CellKind::Rtsp;
            cell.url  = "rtsp://127.0.0.1:" + std::to_string(rtsp_port) + "/" + rname;
        } else {
            cell.kind = HubMosaic::CellKind::Placeholder;
            cell.note = "Not available";
        }
    } else if (rkind == "p1") {
        const std::string ip = h.value("ip", std::string()), code = h.value("code", std::string());
        if (relay_port > 0 && !ip.empty() && !code.empty()) {
            cell.kind = HubMosaic::CellKind::Mjpeg;
            cell.url  = "http://127.0.0.1:" + std::to_string(relay_port) + "/bambu?ip=" + percent_encode(ip) + "&code=" + percent_encode(code) +
                       "&fps=" + std::to_string(HubMosaic::clamp_fps(fps));
        } else {
            cell.kind = HubMosaic::CellKind::Placeholder;
            cell.note = "Offline";
        }
    } else {
        return false;
    }
    c = cell;
    return true;
}

std::string Testing::phone_host_json(const std::string& host_json, const std::vector<std::string>& variants)
{
    json h;
    try { h = json::parse(host_json); } catch (...) { return "{}"; }
    if (!h.is_object()) return "{}";
    json p;
    p["id"]    = h.value("id", "");
    p["alias"] = h.value("alias", "");
    p["rkind"] = h.value("rkind", "");
    p["rcam"]  = h.value("rcam", ""); // the camera type picked on the PC (no address): words the phone's "No video" hint
    p["rname"] = h.value("rname", "");
    p["rurl"]  = h.value("rurl", "");
    if (!u1_h264_url(h).empty()) {
        p["rname"] = u1_stream_name(h.value("id", "")); // the go2rtc stream fed by /relay/h264
        p["relay"] = true;                               // rurl still works on the LAN
    }
    if (h.value("derived", false)) {
        // The printer's own page would name its address; a derived camera only plays relayed.
        p["rurl"]    = "";
        p["derived"] = true;
    }
    // The variant stream names this host actually has, so the page asks for a name that
    // exists rather than guessing "<name>_low" and getting a 404 from go2rtc.
    if (!p["rname"].get<std::string>().empty()) {
        json qn = json::object();
        for (const std::string& q : variants)
            qn[q] = p["rname"].get<std::string>() + "_" + q;
        p["qnames"] = qn;
    }
    return p.dump();
}

std::vector<std::string> Testing::derived_to_drop(std::map<std::string, DerivedCamera>& derived, const std::set<std::string>& configured_rows,
                                                  const std::set<std::string>& in_use, const std::string& stream_tab_state, long long now_ms,
                                                  long long ttl_ms, long long grace_ms)
{
    std::vector<std::string> out;
    const std::vector<CameraCandidate> tab = stream_tab_candidates(parse_state_or_empty(stream_tab_state));
    for (auto& kv : derived) {
        DerivedCamera& c = kv.second;
        if (configured_rows.count(kv.first)) c.unconfigured_since = 0;
        else if (c.unconfigured_since == 0) c.unconfigured_since = now_ms;
        const bool idle    = !in_use.count(kv.first) && now_ms - c.last_used >= ttl_ms;
        const bool missing = c.unconfigured_since != 0 && now_ms - c.unconfigured_since >= grace_ms;
        if (idle || missing || derived_covered(c, tab)) out.push_back(kv.first);
    }
    return out;
}

std::set<std::string> Testing::DerivedViewers::in_use() const
{
    std::set<std::string> out;
    for (const auto& kv : n)
        if (kv.second > 0) out.insert(kv.first);
    return out;
}

bool Testing::poll_until(const std::function<bool()>& probe, long long budget_ms, long long step_ms, const std::function<bool()>& stopping)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
    bool       ok       = probe();
    while (!ok && (!stopping || !stopping())) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) break;
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        std::this_thread::sleep_for(std::chrono::milliseconds(std::max<long long>(1, std::min<long long>(step_ms, left))));
        ok = probe();
    }
    return ok;
}

std::string Testing::keep_derived(std::map<std::string, DerivedCamera>& derived, const DerivedCamera& cam, size_t cap)
{
    std::string dropped;
    if (!derived.count(cam.id) && cap > 0 && derived.size() >= cap) {
        auto oldest = derived.begin();
        for (auto it = derived.begin(); it != derived.end(); ++it)
            if (it->second.last_used < oldest->second.last_used) oldest = it;
        dropped = oldest->first;
        derived.erase(oldest);
    }
    derived[cam.id] = cam;
    return dropped;
}

long long Testing::DeriveRateLimit::take(long long now_ms, size_t per_minute)
{
    at.erase(std::remove_if(at.begin(), at.end(), [now_ms](long long t) { return now_ms - t >= 60000 || t > now_ms; }), at.end());
    if (per_minute == 0) return 60000;
    if (at.size() >= per_minute) {
        const long long first = *std::min_element(at.begin(), at.end());
        return std::max<long long>(1, first + 60000 - now_ms);
    }
    at.push_back(now_ms);
    return 0;
}

// ---- the Stream tab's list revision ----
std::string Testing::state_with_rev(const std::string& state, long long rev)
{
    json j = json::object();
    if (!state.empty()) {
        try { j = json::parse(state); } catch (...) { return state; }
        if (!j.is_object()) return state;
    }
    j["rev"] = rev;
    return j.dump();
}

std::string Testing::state_without_rev(const std::string& state)
{
    json j;
    try { j = json::parse(state); } catch (...) { return state; }
    if (!j.is_object() || !j.contains("rev")) return state;
    j.erase("rev");
    return j.dump();
}

Testing::StatePost Testing::state_post(const std::string& body, long long current_rev)
{
    StatePost out;
    out.state = body;
    json j;
    try { j = json::parse(body); } catch (...) { return out; }
    if (!j.is_object() || !j.contains("rev")) return out;
    const json& r = j["rev"];
    if (!r.is_number_integer() || r.get<long long>() != current_rev) {
        out.ok = false;
        out.state.clear();
        return out;
    }
    j.erase("rev");
    out.state = j.dump();
    return out;
}

// ---- derived cameras, PR 3 ----
std::string Testing::derived_kind_label(const std::string& kind, const std::string& proto)
{
    if (kind == "u1") return "U1";
    if (kind == "elegoo") return "CC1";
    if (kind == "bambu") {
        if (proto == "rtsp") return "Bambu RTSP";
        if (proto == "rtsps" || proto == "go2rtc") return "Bambu RTSPS";
        if (proto == "local" || proto == "p1") return "Bambu P1";
        return "Bambu";
    }
    if (kind == "moonraker") {
        if (proto == "mjpeg") return "Moonraker MJPEG";
        if (proto == "webrtc") return "Moonraker WebRTC";
        return "Moonraker";
    }
    if (kind == "flashforge") {
        if (proto == "rtsp") return "FlashForge RTSP";
        if (proto == "mjpeg") return "FlashForge MJPEG";
        return "FlashForge";
    }
    return kind;
}

std::string Testing::stream_tab_host_json(const DerivedCamera& c, const std::string& new_id)
{
    if (new_id.empty() || c.ip.empty()) return {};
    // applyDialog's fields, as the "+ Add" dialog fills them (every field it has, blank when hidden).
    json h;
    h["id"]      = new_id;
    h["ip"]      = c.ip;
    h["alias"]   = c.alias;
    h["code"]    = "";
    h["user"]    = "";
    h["pass"]    = "";
    h["profile"] = "main";
    h["name"]    = "";
    // remoteDescriptor(): what the page hands the hub with every save.
    if (c.kind == "u1") {
        h["kind"]  = "auto";
        h["rkind"] = "url";
        h["rurl"]  = "http://" + c.ip + "/webcam/webrtc"; // streamSrc() of a bare address
        h["rcam"]  = "url";
    } else if (c.kind == "elegoo") {
        h["kind"]  = "elegoo";
        h["rkind"] = "elegoo";
        h["rcam"]  = "elegoo";
    } else if (c.kind == "bambu" && !c.code.empty() && c.proto == "local") {
        h["kind"]  = "p1";
        h["code"]  = c.code;
        h["rkind"] = "p1";
        h["rcam"]  = "p1";
    } else if (c.kind == "bambu" && !c.code.empty() && c.proto == "rtsps") {
        // go2rtcSrc() for kind rtsps, and the page's own stream name 's' + hashStr(src).
        const std::string src = "rtspx://bblp:" + js_encode_uri_component(c.code) + "@" + c.ip + ":322/streaming/live/1";
        h["kind"]  = "rtsps";
        h["code"]  = c.code;
        h["rkind"] = "go2rtc";
        h["rname"] = "s" + js_hash_str(src);
        h["rsrc"]  = src;
        h["rcam"]  = "rtsps";
    } else if ((c.kind == "moonraker" || c.kind == "flashforge") && c.proto == "webrtc" && !c.src.empty()) {
        // Camera-streamer: the "direct stream URL" kind with its page, as typed into "+ Add".
        h["ip"]    = c.src;
        h["kind"]  = "auto";
        h["rkind"] = "url";
        h["rurl"]  = c.src;
        h["rcam"]  = "url";
    } else if ((c.kind == "moonraker" || c.kind == "flashforge") && c.proto == "rtsp" && !c.src.empty()) {
        // A pasted rtsp:// URL: kindOf() makes it 'rtsp-url', go2rtcSrc() the URL itself.
        h["ip"]    = c.src;
        h["kind"]  = "auto";
        h["rkind"] = "go2rtc";
        h["rname"] = "s" + js_hash_str(c.src);
        h["rsrc"]  = c.src;
        h["rcam"]  = "rtsp-url";
    } else {
        // A Bambu printer on plain RTSP, an MJPEG webcam (the Stream tab would play it on the LAN
        // only, where the derived camera plays anywhere): no Stream-tab kind for it.
        return {};
    }
    return h.dump();
}

Testing::KeepResult Testing::keep_in_stream_tab(const std::string& stream_tab_state, const DerivedCamera& c, const std::string& new_id)
{
    KeepResult res;
    // A saved list that is there but not a JSON object is never rebuilt from nothing: that would
    // drop every camera on it.
    if (!stream_tab_state.empty()) {
        bool object = false;
        try { object = json::parse(stream_tab_state).is_object(); } catch (...) {}
        if (!object) {
            res.status  = 409;
            res.code    = "state_unreadable";
            res.message = "The Stream tab's saved camera list could not be read, so the camera was not added. Open the Stream tab once and try again.";
            return res;
        }
    }
    json j = parse_state_or_empty(stream_tab_state);
    const std::string have = camera_for_printer(c.id, c.ip, stream_tab_candidates(j));
    if (!have.empty()) {
        res.camera = have;
        return res;
    }
    const std::string host = stream_tab_host_json(c, new_id);
    if (host.empty()) {
        res.status  = 409;
        res.code    = "cannot_keep";
        res.message = "This printer's camera type can't be added to the Stream tab yet. It still plays in the app.";
        return res;
    }
    if (!j.contains("hosts") || !j["hosts"].is_array()) j["hosts"] = json::array();
    if (!j.contains("active") || !j["active"].is_array()) j["active"] = json::array();
    j["hosts"].push_back(json::parse(host));
    j["active"].push_back(new_id);
    res.camera = new_id;
    res.added  = true;
    res.state  = j.dump();
    return res;
}

std::string Testing::discoverable_cameras_json(const std::string& rows_json, const std::string& stream_tab_state,
                                               const std::map<std::string, DerivedCamera>& derived, long long now_ms,
                                               const std::function<SavedAccessCode(const std::string& serial)>& saved_code,
                                               const std::vector<Ipv4Subnet>& own_subnets)
{
    json rows;
    try { rows = json::parse(rows_json.empty() ? std::string("[]") : rows_json); } catch (...) { rows = json::array(); }
    if (!rows.is_array()) rows = json::array();
    const std::vector<CameraCandidate> tab = stream_tab_candidates(parse_state_or_empty(stream_tab_state));
    json                  out = json::array();
    std::set<std::string> listed;
    auto entry = [](const std::string& id, const std::string& name, const std::string& model, const std::string& kind,
                    const std::string& label) {
        json e;
        e["id"]            = id;
        e["name"]          = name.empty() ? id : name;
        e["model"]         = model;
        e["kind"]          = kind;
        e["kind_label"]    = label;
        e["available"]     = true;
        e["derived"]       = false;
        e["in_stream_tab"] = false;
        e["why"]           = "";
        e["reason"]        = "";
        return e;
    };
    auto unavailable = [](json& e, const std::string& why, const std::string& reason) {
        e["available"] = false;
        e["why"]       = why;
        e["reason"]    = reason;
    };
    for (const json& row : rows) {
        if (!row.is_object()) continue;
        const std::string id = row.value("id", std::string());
        if (id.empty() || listed.count(id)) continue;
        if (!(row.contains("configured") && row["configured"].is_boolean() && row["configured"].get<bool>())) continue;
        // Only the kinds derive_camera() has an arm for; the rest would all say "not yet".
        const std::string kind = row.value("kind", std::string());
        const json hint = row.contains("camera_hint") && row["camera_hint"].is_object() ? row["camera_hint"] : json::object();
        std::string family;
        if (kind == "snapmaker" && id.compare(0, 3, "sm:") == 0) family = "u1";
        else if (hint.value("vendor", std::string()) == "elegoo" && hint.value("rkind", std::string()) == "elegoo" && !row.contains("cc2"))
            family = "elegoo";
        else if (kind == "bambu") family = "bambu";
        else if (derived.count(id) && (derived.at(id).kind == "moonraker" || derived.at(id).kind == "flashforge"))
            family = derived.at(id).kind; // PR 4: listed once derived - finding out means asking the printer
        if (family.empty()) continue;
        std::string model = row.value("model_name", std::string());
        if (model.empty()) model = row.value("model", std::string());
        const std::string hint_proto = family == "bambu" ? hint.value("liveview", std::string()) : std::string();
        json e = entry(id, row.value("name", std::string()), model, family,
                       derived_kind_label(family, hint_proto.empty() ? hint.value("rkind", std::string()) : hint_proto));
        listed.insert(id);
        // A camera already derived for it: that one is what "Keep" puts on the Stream tab.
        const auto d = derived.find(id);
        if (d != derived.end() && camera_for_printer(id, d->second.ip, tab).empty()) {
            e["derived"]    = true;
            e["kind_label"] = derived_kind_label(d->second.kind, d->second.proto);
            if (stream_tab_host_json(d->second, "probe").empty())
                unavailable(e, "cannot_keep", "This printer's camera type can't be added to the Stream tab yet. It still plays in the app.");
            out.push_back(e);
            continue;
        }
        // What the app's ask would answer, without keeping anything. The reader only says whether a
        // code is saved; the derived camera (and its code) is dropped here.
        const DeriveResult r = derive_camera(id, row.dump(), stream_tab_state, now_ms, saved_code, own_subnets);
        if (!r.existing.empty()) {
            e["in_stream_tab"] = true;
            unavailable(e, "in_stream_tab", "Already in the Stream tab.");
        } else if (!r.code.empty()) {
            unavailable(e, r.code, r.message);
        } else if (r.needs_probe) {
            // Read-only: the printer is not asked here; "+ Add" asks it.
        } else {
            e["kind_label"] = derived_kind_label(r.cam.kind, r.cam.proto);
            if (stream_tab_host_json(r.cam, "probe").empty() && !(r.cam.kind == "bambu" && r.cam.code.empty() && r.needs_code))
                unavailable(e, "cannot_keep", "This printer's camera type can't be added to the Stream tab yet. It still plays in the app.");
        }
        out.push_back(e);
    }
    // Cameras derived for a printer whose row has gone from the list (inside the hub's grace).
    for (const auto& kv : derived) {
        if (listed.count(kv.first) || !camera_for_printer(kv.first, kv.second.ip, tab).empty()) continue;
        json e = entry(kv.first, kv.second.alias, std::string(), kv.second.kind, derived_kind_label(kv.second.kind, kv.second.proto));
        e["derived"] = true;
        if (stream_tab_host_json(kv.second, "probe").empty())
            unavailable(e, "cannot_keep", "This printer's camera type can't be added to the Stream tab yet. It still plays in the app.");
        out.push_back(e);
    }
    return out.dump();
}

// GET a raw H.264 stream from a camera server and re-serve it from the first SPS onward (a
// stream that starts mid-GOP begins with a slice byte that also reads as an HEVC header, and
// go2rtc then decodes nothing). Chunked transfer is undone; the client gets a plain body.
static void relay_h264(tcp::socket& client, const std::string& url)
{
    std::string rest  = url.substr(7);
    const size_t sl   = rest.find('/');
    std::string hostport = rest.substr(0, sl), path = sl == std::string::npos ? "/" : rest.substr(sl);
    std::string host = hostport, port = "80";
    const size_t colon = hostport.rfind(':');
    if (colon != std::string::npos) { host = hostport.substr(0, colon); port = hostport.substr(colon + 1); }
    if (Slic3r::AgentTestMode::refuse_host(host, "camera stream relay")) { respond(client, 403, "text/plain", "refused in agent test mode"); return; }
    asio::io_context          ioc;
    tcp::resolver             resolver(ioc);
    boost::system::error_code ec;
    auto endpoints = resolver.resolve(host, port, ec);
    if (ec) { respond(client, 502, "text/plain", "camera address did not resolve"); return; }
    tcp::socket up(ioc);
    asio::connect(up, endpoints, ec);
    if (ec) { respond(client, 502, "text/plain", "camera did not answer"); return; }
    up.set_option(tcp::no_delay(true));
    // Long-lived from here: no read deadline on the consumer (go2rtc), but a camera that stops
    // sending must not hold this thread, and keep-alive probes end it if go2rtc disappears.
    set_read_timeout(up, 30);
    set_read_timeout(client, 0);
    set_write_timeout(client, TUNNEL_WRITE_S);
    set_keepalive(client, 30);
    write_all(up, "GET " + path + " HTTP/1.1\r\nHost: " + hostport + "\r\nConnection: close\r\n\r\n");
    std::string buf;
    char        tmp[16384];
    while (buf.find("\r\n\r\n") == std::string::npos) {
        const size_t n = up.read_some(asio::buffer(tmp), ec);
        if (ec || buf.size() > 65536) { respond(client, 502, "text/plain", "bad answer from the camera"); return; }
        buf.append(tmp, n);
    }
    const size_t      he   = buf.find("\r\n\r\n") + 4;
    const std::string head = lower(buf.substr(0, he));
    if (head.compare(0, 12, "http/1.1 200") != 0 && head.compare(0, 12, "http/1.0 200") != 0) {
        respond(client, 502, "text/plain", "camera answered " + buf.substr(0, buf.find("\r\n")));
        return;
    }
    const bool chunked = head.find("transfer-encoding: chunked") != std::string::npos;
    write_all(client, "HTTP/1.1 200 OK\r\nContent-Type: video/h264\r\nCache-Control: no-store\r\n"
                      "X-Content-Type-Options: nosniff\r\nReferrer-Policy: no-referrer\r\nConnection: close\r\n\r\n");

    bool        started = false;
    std::string pend; // unforwarded bytes while waiting for the first SPS
    auto emit = [&](const char* p, size_t n) -> bool {
        boost::system::error_code e;
        if (started) { asio::write(client, asio::buffer(p, n), e); return !e; }
        pend.append(p, n);
        size_t at = std::string::npos;
        for (size_t k = 0; k + 3 < pend.size(); ++k)
            if (pend[k] == 0 && pend[k + 1] == 0 && pend[k + 2] == 1 && ((unsigned char) pend[k + 3] & 0x1f) == 7) {
                at = (k > 0 && pend[k - 1] == 0) ? k - 1 : k;
                break;
            }
        if (at == std::string::npos) { if (pend.size() > 4) pend.erase(0, pend.size() - 4); return true; }
        started = true;
        asio::write(client, asio::buffer(pend.data() + at, pend.size() - at), e);
        pend.clear();
        return !e;
    };
    std::string acc = buf.substr(he);
    auto more = [&]() -> bool {
        const size_t n = up.read_some(asio::buffer(tmp), ec);
        if (ec) return false;
        acc.append(tmp, n);
        return true;
    };
    if (!chunked) {
        for (;;) {
            if (!acc.empty() && !emit(acc.data(), acc.size())) break;
            acc.clear();
            if (!more()) break;
        }
    } else {
        size_t need = 0;
        bool   alive = true;
        while (alive) {
            if (need == 0) {
                const size_t nl = acc.find("\r\n");
                if (nl == std::string::npos) { if (!more()) break; continue; }
                std::string line = acc.substr(0, nl);
                acc.erase(0, nl + 2);
                const size_t semi = line.find(';');
                if (semi != std::string::npos) line.resize(semi);
                need = (size_t) std::strtoul(line.c_str(), nullptr, 16);
                if (need == 0) break; // last chunk
                continue;
            }
            if (acc.empty()) { if (!more()) break; continue; }
            const size_t take = std::min(need, acc.size());
            if (!emit(acc.data(), take)) { alive = false; break; }
            acc.erase(0, take);
            need -= take;
            if (need == 0) {
                while (acc.size() < 2 && alive) alive = more();
                if (alive) acc.erase(0, 2); // CRLF after the chunk data
            }
        }
    }
    boost::system::error_code ig;
    up.shutdown(tcp::socket::shutdown_both, ig);
    client.shutdown(tcp::socket::shutdown_both, ig);
}

static void tunnel(tcp::socket& client, int port, const std::string& head, const std::string& pending)
{
    asio::io_context ioc;
    tcp::socket      up(ioc);
    up.connect(tcp::endpoint(asio::ip::make_address_v4("127.0.0.1"), (unsigned short) port));
    up.set_option(tcp::no_delay(true));
    // A tunnel is long-lived (a camera WebSocket, an MJPEG stream): drop the head deadline, and
    // let TCP keep-alive - not a timeout - be what notices a phone that walked out of range.
    set_read_timeout(client, 0);
    set_write_timeout(client, TUNNEL_WRITE_S);
    set_keepalive(client, 30);
    set_keepalive(up, 30);
    write_all(up, head);
    if (!pending.empty()) write_all(up, pending);
    std::thread t([&]() { pump(client, up); });
    pump(up, client);
    t.join();
}

// Read a small request body (form parameters, JSON).
static bool read_small_body(tcp::socket& client, Request& r, std::string& body, size_t limit)
{
    if (r.content_length > limit) return false;
    body = r.pending;
    set_read_timeout(client, BODY_TIMEOUT_S); // a body that stops arriving must not hold the thread
    boost::system::error_code ec;
    while (body.size() < r.content_length) {
        char   buf[8192];
        size_t n = client.read_some(asio::buffer(buf, std::min(sizeof(buf), r.content_length - body.size())), ec);
        if (ec) return false;
        body.append(buf, n);
    }
    return true;
}

static std::string ff_camera_url_from_detail(const std::string& body)
{
    try {
        json j = json::parse(body);
        if (j.contains("detail") && j["detail"].is_object() && j["detail"].contains("cameraStreamUrl"))
            return j["detail"]["cameraStreamUrl"].get<std::string>();
        if (j.contains("cameraStreamUrl")) return j["cameraStreamUrl"].get<std::string>();
    } catch (...) {}
    return "";
}

static bool spool_body(tcp::socket& client, Request& r, const std::string& name, size_t max_bytes, std::string& out_path,
                       std::string& error);

// A phone upload: stream the body to <uploads>/<stamp>_<name>. Only model files, only
// a bare file name (X-File-Name, percent-encoded UTF-8), Content-Length required.
static bool spool_upload(tcp::socket& client, Request& r, std::string& out_path, std::string& error)
{
    std::string name = percent_decode(r.file_name);
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    std::string clean;
    for (unsigned char c : name)
        if (c >= 32 && std::string("<>:\"|?*").find((char) c) == std::string::npos) clean += (char) c;
    while (!clean.empty() && (clean.back() == ' ' || clean.back() == '.')) clean.pop_back();
    if (clean.size() > 100) clean = clean.substr(clean.size() - 100);
    if (clean.empty()) { error = "X-File-Name header with the file name is required"; return false; }
    const std::string ext = lower(fs::path(clean).extension().string());
    if (ext != ".3mf" && ext != ".stl" && ext != ".obj" && ext != ".step" && ext != ".stp" &&
        ext != ".glb" && ext != ".gltf") {
        error = "only .3mf, .stl, .obj, .step and .glb files can be opened";
        return false;
    }
    return spool_body(client, r, clean, MAX_UPLOAD, out_path, error);
}

// The body of a request to <uploads>/<stamp>_<random>/<name> (one folder each, so a file keeps its own
// name), Content-Length required and at most `max_bytes`. A stalled or broken body leaves nothing.
static bool spool_body(tcp::socket& client, Request& r, const std::string& name, size_t max_bytes, std::string& out_path,
                       std::string& error)
{
    if (r.content_length == 0) { error = "empty upload (Content-Length required)"; return false; }
    if (r.content_length > max_bytes) { error = "file too large"; return false; }
    ensure_dirs();
    // One folder per upload so the file keeps its own name (it becomes the object / project name).
    // The stamp is only one-second precise, so a random suffix keeps two uploads in the same
    // second from sharing a folder (the second used to overwrite the first).
    const fs::path folder = fs::path(uploads_dir()) / (timestamp_compact() + "_" + random_hex(4));
    boost::system::error_code ec;
    fs::create_directories(folder, ec);
    out_path = (folder / name).string();
    boost::nowide::ofstream f(out_path, std::ios::binary | std::ios::trunc);
    if (!f) { error = "cannot write to " + uploads_dir(); return false; }
    set_read_timeout(client, UPLOAD_TIMEOUT_S); // a stalled upload frees its thread and its file
    size_t received = std::min(r.pending.size(), r.content_length);
    f.write(r.pending.data(), (std::streamsize) received);
    char buf[65536];
    while (received < r.content_length) {
        size_t n = client.read_some(asio::buffer(buf, std::min(sizeof(buf), r.content_length - received)), ec);
        if (ec) {
            error = "upload interrupted";
            f.close();
            boost::system::error_code ig;
            fs::remove_all(folder, ig); // no half-file and no empty folder left behind
            out_path.clear();
            return false;
        }
        f.write(buf, (std::streamsize) n);
        received += n;
    }
    f.close();
    return true;
}

// Uploads are scratch space: keep <datadir>/hub/uploads under UPLOAD_QUOTA by deleting whole
// upload folders, oldest first, but never one younger than an hour - a slicer may still be
// opening it. Runs at hub start and after every upload. <datadir>/hub/saves holds the user's own
// projects and is never touched here.
static void gc_uploads()
{
    struct Entry { fs::path dir; long long age_key; uint64_t bytes; };
    std::vector<Entry>        entries;
    uint64_t                  total = 0;
    boost::system::error_code ec;
    if (!fs::is_directory(uploads_dir(), ec)) return;
    for (fs::directory_iterator it(uploads_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        boost::system::error_code ig;
        if (!fs::is_directory(it->path(), ig)) continue;
        Entry e;
        e.dir      = it->path();
        e.bytes    = 0;
        e.age_key  = (long long) fs::last_write_time(it->path(), ig);
        for (fs::recursive_directory_iterator f(it->path(), ig), fend; !ig && f != fend; f.increment(ig)) {
            boost::system::error_code i2;
            if (fs::is_regular_file(f->path(), i2)) {
                e.bytes += (uint64_t) fs::file_size(f->path(), i2);
                const long long t = (long long) fs::last_write_time(f->path(), i2);
                if (t > e.age_key) e.age_key = t; // a folder is as young as its newest file
            }
        }
        total += e.bytes;
        entries.push_back(e);
    }
    if (total <= UPLOAD_QUOTA) return;
    std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.age_key < b.age_key; });
    const long long now = now_unix();
    uint64_t        freed = 0;
    for (const Entry& e : entries) {
        if (total - freed <= UPLOAD_QUOTA) break;
        if (now - e.age_key < UPLOAD_MIN_AGE_S) continue; // still in use, or about to be
        boost::system::error_code ig;
        fs::remove_all(e.dir, ig);
        if (!ig) freed += e.bytes;
    }
    if (freed > 0)
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: uploads over quota (" << total / (1024 * 1024) << " MiB), freed "
                                << freed / (1024 * 1024) << " MiB";
    else
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: uploads over quota (" << total / (1024 * 1024)
                                   << " MiB) but every upload is younger than an hour";
}

// --------------------------------------------------------------- server ----

struct Instance
{
    long        pid { 0 };
    int         port { 0 };
    long long   started { 0 };
    std::string title, path;
    bool        slicing { false };
    int         slicing_plate { -1 };   // slice_v1: the plate being sliced, -1 while idle
    int         slicing_percent { 0 };  // and how far
    int         current_plate { 0 };    // slice_v1: the plate the PC shows
    bool        hidden { false };
    bool        needs_attention { false };
    std::string attention_reason;
    bool        alive { false };
    bool        dispatcher { false };            // Work List PR 10: a hidden dispatcher a hub started
    bool        settled { true };                // a dispatcher: its start-up (the first-run check) has run
};

class HubServer
{
public:
    HubServer(std::string token, bool phone) : m_token(std::move(token)), m_phone(phone) {}

    bool start();                 // state, go2rtc, relay, listener, hub.json
    void loop(bool idle_exit);    // until request_quit(); with idle_exit also once nobody needs us
    // Closes the listeners, ends every connection and waits (bounded) for every thread this
    // server started. False when some are still running: the caller must then not destroy the
    // server, because those threads still use it.
    bool shutdown();
    // A detached helper thread that shutdown() knows about and waits for. False once shutting down.
    bool spawn(std::function<void()> fn) { return m_life.spawn(std::move(fn)); }
    // `reason` ends up in last_exit.json ("tray", "request", "idle", "signal", "session_end",
    // "close"); the first one given wins, so the OnExit() that follows a tray quit does not
    // overwrite it. Every way the hub is asked to stop ends here, and it wakes loop() at once.
    // Any thread, but never a signal handler (HubQuit hands a signal to a thread first).
    void request_quit(const char* reason = nullptr)
    {
        const char* none = nullptr;
        if (reason != nullptr) m_quit_reason.compare_exchange_strong(none, reason);
        {
            std::lock_guard<std::mutex> lock(m_quit_mutex);
            m_quit = true;
        }
        m_quit_cv.notify_all();
    }

    struct Snapshot
    {
        bool        phone { false };
        int         port { 0 };
        int         admin_port { 0 };
        std::string token, url;
        int         instances { 0 };
        int         hidden { 0 };
        int         attention { 0 };
    };
    Snapshot snapshot();
    // The two ways a phone can reach this hub. They are different origins - scheme, host and port
    // all differ - so nothing a browser keeps on one (cookie, localStorage, service worker, push
    // subscription) is visible on the other; the page has to be told both and switch deliberately.
    struct PhoneLinks
    {
        std::string lan;                 // http://<lan ip>:<port>/r/<token>/  ("" while phone access is off)
        std::string remote;              // https://<machine>.<tailnet>.ts.net/r/<token>/  ("" while remote is off)
        // The hosted relay from design_hosted_relay.md: a third origin, on the same footing as the
        // other two, that a phone can be handed when neither the LAN nor the tailnet reaches this
        // PC. Nothing hosts it yet - phase 0 only wires the slot so the page, /pair, the app and
        // update_notify_link() below already carry it and phase 1 is purely additive. Always "".
        std::string relay;
        std::vector<std::string> ips;    // the LAN addresses the lan link was picked from
    };
    PhoneLinks phone_links();
    // Off and on again keeps the same link. The token is the hub's, remembered in settings.json,
    // and `token` is only taken up by a hub that has none of its own yet (a fresh data dir):
    // a phone's saved link, QR code or home-screen icon must not die because somebody used the
    // toggle. new_link() is the one thing that replaces it.
    bool        set_phone(bool on, const std::string& token); // rebinds the listener, persists
    std::string new_link(); // rotate the phone token (explicit only); returns the new one
    long     spawn_slicer(const std::string& file, bool hidden = false); // "" = an empty window
    // One request to an instance's loopback API (HTTP: never on the tray's GUI thread).
    // `form` is added to the POST body ("via=hub&<form>"), already url-encoded.
    std::pair<int, std::string> instance_post(long pid, const std::string& sub, const std::string& form = std::string());
    // Work List PR 5: hand a Start's ticket to a slicer window (the one that asked, else any live one).
    // `only`: hand it to prefer_pid and to no other window (PR 8b, a Bambu automatic start).
    // PR 10: `exclude_dispatchers` keeps the hidden dispatcher out (a person's Start); `taken_by` gets
    // the pid that took the ticket.
    bool worklist_dispatch(long prefer_pid, const std::string& ticket, std::string& why, bool only = false, bool exclude_dispatchers = false,
                           long* taken_by = nullptr);
    bool worklist_executor_available(long prefer_pid, bool exclude_dispatchers = false);
    // Work List PR 10: the hidden dispatcher (WorkListDispatcher.hpp). `full` after a printer poll
    // (spawn / keep / quit decisions); otherwise only whether it is still running (every loop round).
    void worklist_dispatcher_tick(bool full);
    void worklist_dispatcher_ended_locked(long long now, const std::string& how);
    // A job is being sent or printing: the printer rows are asked for watched status.
    bool worklist_watching();
    // Work List PR 7: one scheduler tick after the printer poll (automatic starts, notifications).
    void worklist_auto_tick();
    bool     instance_window(long pid, bool show);
    bool     instance_quit(long pid, bool discard);
    std::vector<Instance> instances(bool probe);
    int      instances_in_flight(); // live instances plus spawns that have not registered yet

    // The single point where a printer event enters the hub, whoever sent it: it assigns the id
    // and the time, stores it in the ring, mirrors the ring to <datadir>/hub/events.json and shows
    // the tray balloon. Everything that delivers an event onwards hangs off this one function.
    void accept_event(nlohmann::json& event);
    json events_json(int since); // {events: [...], last_id: n} for /hub/events and /r/<token>/events

    // ---- what the native app asks for (EdgeSlicer app phase 3 follow-ups) ----
    // One answer with everything the app's Devices screen draws, built from what THIS process
    // knows: the printer rows it polled off the instances and remembered, the camera wall, the
    // event high-water mark and this hub's own identity. It never needs an open slicer window -
    // that was the whole complaint: with the slicer closed the app could say nothing at all.
    json summary_json();
    json pair_json(bool via_serve_https = false); // the pairing document: names, both URLs, capabilities
    // The last-known status of every printer any instance has reported, newest value per id, each
    // row carrying `age_s` and `stale`. `instance` is the pid that last reported it, or 0 when no
    // window is open any more.
    json printers_json();
    // The running job's picture per printer, from the G-code archive's sidecars. The map form is
    // what /summary uses: the archive is one folder of small JSON files, so it is read ONCE for
    // every printer rather than once per printer. `jobs` says which job each printer is running,
    // so the record whose name matches wins over the merely newest one.
    std::map<std::string, std::string> printer_thumbnail_paths(const std::map<std::string, std::string>& jobs);
    std::string printer_thumbnail_path(const std::string& printer_id); // one printer, same rules
    std::string printer_thumbnail(const std::string& printer_id);      // ... and its bytes
    // No archive record for the running job: the picture the printer itself keeps with the file,
    // for a Moonraker printer the hub can reach (a Snapmaker U1's LAN card). Never waits on the
    // printer: "" until the one background fetch for this job has landed (HubMoonrakerThumb::Cache).
    std::string printer_own_thumbnail(const json& row);
    // This hub's identity: a uuid minted once, when this data dir's hub settings are created, and
    // never again. A client that sees it change knows the event ids restarted - which it otherwise
    // has to infer from an id going backwards (the app's follow-up 6).
    std::string hub_instance();
    void poll_printers();                   // one round: ask every live instance, merge, remember
    // POST .../printers/<id>/forget: drop one leftover row and save (Testing::forget_printer_status
    // says which status). {http status, JSON body}.
    // `removed` (control plane only, ?removed=1): the printer was just removed at its source, so
    // the last configured list no longer counts for it - it is taken off and the row goes.
    std::pair<int, std::string> forget_printer(const std::string& id, bool removed = false);
    // The phone's Forget (POST /r/<token>/printers/<id>/forget): the Printers tab's Remove printer,
    // so any card but a cloud-bound Bambu one can go - at its source (a live slicer window does it,
    // AppConfig included; with none open the hub deletes the files itself), then the row.
    std::pair<int, std::string> phone_remove_printer(const std::string& id);

private:
    void load_events();          // start(): the ring from the last run
    void save_events_locked();   // m_mutex held
    void load_printers();        // start(): the last-known printer status from the last run
    void save_printers_locked(); // m_mutex held
    // m_mutex held: drop the rows the slicer no longer lists (Testing::configured_row_fate); true
    // when a row went or a row's unconfigured_since changed (the caller saves).
    bool prune_unconfigured_locked(long long now_ms, long long grace_ms);
    std::string archive_dir();  // where the G-code archive keeps its sidecars (see m_archive_dir)
public:
    // The G-code archive as the Reprint tab lists it, read by the hub itself: one page of records,
    // newest first, from a cached pass over the sidecars. No slicer window is involved, so the
    // list answers with every window closed and does not wait on a window that is busy.
    json        archive_page_json(const std::string& printer, int offset, int limit, const std::string& model = "");
    // One record's preview, by the record's own id; "" = none.
    std::string archive_thumbnail(const std::string& id);
private:
    std::vector<json> archive_records(); // every record, newest first; cached (see m_archive_cache)
    json  info_json();
    json  instances_json();
    void  forget_saved_access(json& notify, json& webpush, json& apppush); // PrivateHub, from start()
    void  write_hub_json();
    void  update_notify_link(); // tell RemoteNotify which link a notification should open
    bool  bind(bool lan);
    bool  bind_admin();
    // ---- PrivateHub (the end of this file) ----
    bool  bind_private();
    std::vector<json> m_made_up;                  // its made-up printers; m_mutex held
    std::atomic<bool> m_poll_now { false };       // poll the printers in the next round of loop()
public:
    struct Ends { int port { 0 }; int admin_port { 0 }; std::string secret, token; };
    Ends  ends() { std::lock_guard<std::mutex> lock(m_mutex); return { m_port, m_admin_port, m_secret, m_token }; }
    void  set_made_up(std::vector<json> printers);
    bool  shows_made_up();                        // every one of them has its row
private:
    void  accept_loop(std::shared_ptr<tcp::acceptor> acceptor, bool admin);
    void  serve(std::unique_ptr<tcp::socket> sock, bool admin);
    void  handle_hub(tcp::socket& client, Request& r);
    // /hub/worklist*: the Work List's store (WorkListStore.hpp). No dispatch yet (design PR 5+).
    void  handle_worklist(tcp::socket& client, Request& r);
    // PR 9: the same store through the token plane (/r/<token>/worklist...), limited to what the
    // app may do (WorkList::Phone); `rest` is the path after "/worklist".
    void  handle_worklist_phone(tcp::socket& client, Request& r, const std::string& rest);
    // A person's Start (the PC's tab or the app): decide, write Sending, hand the ticket to a window.
    WorkList::Reply worklist_start(const std::string& job_id, const json& b, long prefer_pid);
    json  printer_row(const std::string& id); // one row of printers_json(), or null
    void  handle_phone(tcp::socket& client, Request& r, const std::string& rest);
    void  start_go2rtc();
    void  reap_go2rtc(); // macOS/Linux: collect an ended go2rtc (no-op on Windows)
    void  register_streams();   // schedule a sync of go2rtc's streams with the Stream-tab list (one worker)
    void  sync_streams_once();  // the worker's pass: Testing::plan_stream_sync() applied to go2rtc
    std::map<std::string, std::string> desired_streams(); // name -> source for every Stream-tab camera + variants
    bool  sleep_unless_stopping(int ms);
    std::string go2rtc_base_locked() const; // http://user:pass@127.0.0.1:port ("" while go2rtc is down); m_mutex held
    std::pair<int, std::string> onvif_discover(); // GET /api/onvif on go2rtc: {status, body}
    std::pair<int, std::string> register_own_camera(const std::string& kind, const std::string& ip, const std::string& code); // spike: POST /hub/camera
    std::string state_for_phone();
    bool  lookup_host(const std::string& id, std::string& ip, std::string& code);
    std::string relay_h264_url(const std::string& id); // the U1 raw stream behind /relay/h264?id=, or ""
    // Derived cameras (Testing::derive_camera): the Stream tab's state plus them, for every camera
    // reader; the app's POST .../printers/<id>/camera; the expiry sweep; the hub page's list.
    std::string state_with_derived_locked() const { return Testing::state_with_derived(m_state, m_derived); }
    std::string state_with_derived() { std::lock_guard<std::mutex> lock(m_mutex); return state_with_derived_locked(); }
    void        touch_derived(const std::string& id); // a viewer or an ask: restart its idle clock
    // The derived camera whose go2rtc stream (or one of its quality variants) is `src`; "" if none.
    std::string derived_id_for_stream(const std::string& src);
    // While alive, `id` counts as being streamed (sweep_derived never expires it); touched at both ends.
    struct DerivedViewGuard
    {
        HubServer&  hub;
        std::string id;
        DerivedViewGuard(HubServer& h, std::string i) : hub(h), id(std::move(i))
        {
            std::lock_guard<std::mutex> lock(hub.m_mutex);
            hub.m_derived_viewers.enter(id);
        }
        ~DerivedViewGuard()
        {
            {
                std::lock_guard<std::mutex> lock(hub.m_mutex);
                hub.m_derived_viewers.leave(id);
            }
            hub.touch_derived(id); // its idle clock starts when its viewers leave
        }
    };
    std::pair<int, std::string> phone_derive_camera(const std::string& printer_id);
    void        sweep_derived();
    json        derived_json();
    bool        remove_derived(const std::string& id);
    json        discover_cameras_json();                                // GET /hub/cameras/discover
    json        keep_camera(const std::string& printer_id);              // one id of POST /hub/cameras/keep
    void        save_streams_file();                                    // streams.json from m_state, one writer at a time
    // The TV wall's camera mosaic (see the section "Camera mosaic").
    std::string mosaic_request(const std::string& query, int& status); // GET /r/<token>/mosaic
    void        relay_mosaic(tcp::socket& client);                      // GET /relay/mosaic: go2rtc's edge_mosaic source
    void        mosaic_cells(HubMosaic::Spec& spec, const std::vector<std::string>& ids);
    HubMosaic::Encoder mosaic_encoder_locked(const std::string& ff);    // m_mosaic_mutex held
    FirewallState  firewall_state(bool refresh);       // cached; the query runs on a detached thread
    FirewallState  lan_firewall_state(bool refresh);   // same, but for the phone/LAN listener port
    TailscaleState remote_state(bool refresh);         // cached ~15 s; runs the tailscale CLI off the lock
    TailscaleState remote_state_nowait();              // /hub/info's: never waits on the CLI once there is an answer
    bool  set_remote(bool on, std::string& error);     // tailscale serve on/off for this hub
    void  remote_logins(const std::string& add, const std::string& remove);
    bool  login_allowed(const std::string& login);
    void  note_refused_no_login(bool funnel);          // counts and logs (at most once a minute) a Serve request with no login
    json  remote_json_locked() const;                  // m_mutex held
    void  remember_old_token_locked(const std::string& token); // m_mutex held
    static Instance probe_instance(Instance inst);

    std::mutex                     m_mutex;
    std::unique_ptr<WorkList::Store> m_worklist; // <datadir>/hub/worklist, made in start()
    // Work List PR 10: the one hidden dispatcher this hub started (loop thread; m_wl_disp_mutex).
    struct WlDispatcher
    {
        long                          pid { 0 };
        void*                         process { nullptr }; // Windows: its handle, so only that process is ever stopped
        WorkListDispatcher::Life      life;
        std::vector<std::string>      tickets;     // the Work List tickets it took
        std::string                   signature;   // what it was started for
        std::string                   verdict;     // the last life verdict logged
        std::uint64_t                 mem_registered { 0 }, mem_last { 0 }, mem_peak { 0 };
    };
    std::mutex                       m_wl_disp_mutex;
    WlDispatcher                     m_wl_disp;
    long long                        m_wl_disp_last_end { 0 };
    int                              m_wl_disp_idle_runs { 0 };
    std::string                      m_wl_disp_last_sig;
    std::string                      m_wl_disp_last_spawn_verdict; // logged on change only
    void*                            m_wl_disp_job { nullptr };    // Windows: kill-on-close job, so it never outlives the hub
    // Follow-up on #1566: a dispatcher asked for attention (first-run setup, no printer...). No other
    // is started until a window is opened on this PC (a person can fix it there) or the setting goes off.
    std::string                      m_wl_disp_attention;
    std::string                    m_token;
    // The last few links this hub replaced. They authenticate nothing - they exist so a phone
    // that still has one is told what happened instead of getting a bare 404.
    std::vector<std::string>       m_old_tokens;
    bool                           m_phone { false };
    bool                           m_lan { false };
    int                            m_port { 0 };
    // The io_context every listener and connection socket belongs to, shared with the threads
    // that use them, and the count of those threads - so shutdown() can end them and wait, and a
    // socket can never outlive its io_context (crash a2375b06). Declared before the acceptors so
    // they are destroyed first.
    ServerLifetime                 m_life;
    std::shared_ptr<tcp::acceptor> m_acceptor;
    // The control plane has its own acceptor on an ephemeral loopback port, recorded in hub.json
    // as admin_port. Nothing else binds it, so no tunnel (Tailscale Serve, zrok, anything a user
    // starts by hand) can ever front /hub/* or the U1 relay, whatever the peer address says.
    std::shared_ptr<tcp::acceptor> m_admin_acceptor;
    int                            m_admin_port { 0 };
    // Spawns that have not dropped their <pid>.json yet, so a burst of phone uploads cannot get
    // past the instance cap while the first process is still starting.
    std::vector<std::pair<long, long long>> m_recent_spawns;
    std::string                    m_state; // full Stream-tab state JSON (with credentials)
    // The Stream-tab list's revision: GET /hub/state hands it out, a POST /hub/state naming another
    // one is refused as stale (409), and every change (a save, a "Keep in Stream tab") moves it on.
    // Starts at this run's start time, so a revision from an earlier hub run never matches.
    long long                      m_state_rev { 0 };
    std::mutex                     m_streams_file_mutex; // one writer of streams.json at a time (save_streams_file)
    std::string                    m_secret;      // per run; in hub.json and the hub page, required as X-Hub-Secret on /hub/*
    // This data dir's durable relay identity (design_hosted_relay.md section 2): an Ed25519 key
    // pair minted once and kept in settings.json, plus the hubid derived from the public half.
    // m_identity.private_hex is the only secret in this process that must never be serialised
    // anywhere a phone, a page or a log can see - write_hub_json() is the single writer.
    Testing::HubIdentity           m_identity;
    std::string                    m_go2rtc_user, m_go2rtc_pass, m_go2rtc_auth; // go2rtc credentials, this process only
    bool                           m_remote_on { false };        // publish through Tailscale Serve (persisted)
    std::vector<std::string>       m_allowed_logins;             // tailnet logins that may connect (lower-case, persisted)
    TailscaleState                 m_ts;                         // last tailscale_query()
    std::string                    m_last_login;                 // most recent remote visitor
    long long                      m_last_login_at { 0 };
    long long                      m_refused_no_login { 0 };      // Serve requests with no tailnet login refused this run
    long long                      m_refused_no_login_at { 0 };   // ... the latest one (unix seconds)
    long long                      m_refused_no_login_logged { 0 }; // when the log last said so
    int                            m_go2rtc_port { 0 };
    int                            m_rtsp_port { 0 };            // go2rtc's loopback RTSP listener (0 = none: no ffmpeg)
    std::mutex                     m_mosaic_mutex;               // guards the six below
    HubMosaic::Spec                m_mosaic_spec;                // the page the mosaic shows
    bool                           m_mosaic_set { false };
    bool                           m_mosaic_listed { false };    // `ffmpeg -encoders` was read
    std::vector<HubMosaic::Encoder> m_mosaic_untested;           // listed, not test-encoded yet, best first
    std::vector<HubMosaic::Encoder> m_mosaic_encoders;           // test-encoded fine here, best first
    std::shared_ptr<MosaicPipeline> m_mosaic_pipe;               // running (or lingering) for the page
    std::atomic<unsigned>          m_mosaic_gen { 0 };           // bumped by a new page
    std::atomic<unsigned>          m_mosaic_owner { 0 };         // the /relay/mosaic connection that runs it
    // What register_streams() has put into this go2rtc (name -> source). Only its single worker
    // touches it; go2rtc lives exactly as long as this server, so it never goes stale.
    std::map<std::string, std::string> m_registered_streams;
    // Cameras the Device tab's live view asked for (POST /hub/camera), name -> source, for this
    // go2rtc run. Part of what the sync wants (desired_streams), so a Stream-tab save never deletes
    // or replaces one. Guarded by m_mutex. Idle streams cost nothing: go2rtc only connects to the
    // printer while somebody watches.
    std::map<std::string, std::string> m_own_streams;
    // Cameras the app asked for (POST /r/<token>/printers/<id>/camera), printer id -> camera. Memory
    // only, never in m_state / streams.json / GET /hub/state; every camera reader sees them through
    // state_with_derived_locked(). Dropped after DERIVED_IDLE_MS unused, when the printer's row goes
    // or stops being configured, or when a Stream-tab camera covers the printer. Guarded by m_mutex.
    std::map<std::string, Testing::DerivedCamera> m_derived;
    Testing::DeriveRateLimit       m_derive_rate; // guarded by m_mutex
    Testing::DeriveInFlight        m_derive_inflight; // printer ids being derived right now; guarded by m_mutex
    Testing::DeriveFailureCache    m_derive_failures; // refused printers, 30 s; guarded by m_mutex
    Testing::DerivedViewers        m_derived_viewers; // relays streaming a camera right now, by id; guarded by m_mutex
    std::atomic<int>               m_mosaic_running { 0 }; // /relay/mosaic connections running (their cells are in use)
    // When somebody last looked at the printers (/summary, /state, a proxied /api/printers): the
    // background poll tells the instances watching=0 otherwise, so an Elegoo printer's CANVAS is only
    // read while a person can see it (ElegooSdcpMonitor).
    std::atomic<long long>         m_watch_ms { 0 };
    U1AccountRows::Reader          m_account_reader; // poll_printers only
    std::atomic<bool>              m_streams_dirty { false };  // a Stream-tab save not synced yet
    std::atomic<bool>              m_streams_worker { false }; // the sync worker is running
    int                            m_webrtc_port { 0 };          // go2rtc's WebRTC media port (0 = WebRTC off)
    FirewallState                  m_fw;                         // last firewall_query() (go2rtc/WebRTC)
    std::atomic<bool>              m_fw_busy { false };
    FirewallState                  m_lan_fw;                     // last lan_firewall_state() (the phone/LAN listener port)
    std::atomic<bool>              m_lan_fw_busy { false };
    std::atomic<bool>              m_ts_busy { false };          // a remote_state_nowait() refresh is running
    // Set by bind() when it had to step past HUB_PORT: what (if anything) was found holding it,
    // for the status JSON's "port_note" and the hub page's warning. Empty once the hub is on
    // HUB_PORT itself.
    std::string                    m_port_note_holder;    // "<exe> (pid N)" or "" (nothing found / not applicable)
    long                           m_go2rtc_pid { 0 };
    void*                          m_job { nullptr };
    std::atomic<bool>              m_quit { false };
    std::atomic<const char*>       m_quit_reason { nullptr }; // a string literal, see request_quit()
    std::mutex                     m_quit_mutex;              // with m_quit_cv: loop()'s wait between rounds
    std::condition_variable        m_quit_cv;
    // Printer events, newest last. The hub owns the sequence, so ids keep increasing across every
    // instance that reports and across a restart of the hub itself.
    std::deque<json>               m_events;
    int                            m_next_event_id { 0 };
    // The printers, as the instances last reported them: printer id -> the row plus when it
    // arrived and which window sent it. This is what makes the phone app's Devices screen work
    // with the slicer closed; it is refreshed by poll_printers() and persisted to printers.json.
    struct CachedPrinter
    {
        json      row;             // the instance's own /api/printers row, as it sent it
        long long at { 0 };        // unix ms when this value was read
        long      instance { 0 };  // the pid that reported it; 0 once that window is gone
        long long unconfigured_since { 0 }; // unix ms the slicer first stopped listing it (Testing::configured_row_fate)
    };
    std::map<std::string, CachedPrinter> m_printers;
    // Every printer id the live windows say is set up in the slicer (their /api/printers
    // `configured`), as of the last poll round in which every live window answered with one, and
    // the kinds a window could not judge (unsure_kinds). Saved with the rows, so a hub that starts
    // with no window open still knows which remembered rows are leftovers. `known` is false until a
    // window has said, which keeps every row (an older slicer never says).
    std::set<std::string>          m_configured;
    // Printers removed on request (Remove printer / the phone's Forget) and when: unix ms. A poll
    // that asked a window BEFORE that moment carries the printer's last report and must not put
    // its row (or its id on the configured list) back - that race re-created a removed card as a
    // leftover (owner's hand test of #918). Kept ten minutes; later reports count as usual.
    std::map<std::string, long long> m_removed_at;
    std::set<std::string>          m_configured_unsure;
    bool                           m_configured_known { false };
    // Where the archive's sidecars are, as an instance reported it (GET /api/info). Remembered so
    // a thumbnail still resolves after the window that told us closed; empty falls back to
    // <datadir>/gcode_archive, which is the archive's own default.
    std::string                    m_archive_dir;
    // What the instances last said about the archive (/api/info): on (1) or off (0), -1 before any
    // window has said; and how many records it keeps. Read again once a minute.
    int                            m_archive_enabled { -1 };
    int                            m_archive_max { 0 };
    long long                      m_archive_info_at { 0 };
    // The parsed sidecars, and what the folder looked like when they were read (its entry count
    // and its newest write time). A list request reuses them until the folder changes or they
    // are ARCHIVE_CACHE_MS old, so opening the Reprint tab is one small read, not a hundred.
    std::vector<json>              m_archive_cache;
    std::string                    m_archive_cache_sig;
    long long                      m_archive_cache_at { 0 };
    std::mutex                     m_archive_mutex; // the cache only; never held with m_mutex
    // The printers' own job pictures (printer_own_thumbnail): in memory, size-capped, one fetch per
    // job with a backoff. Its fetches run on detached threads that share its state, not `this`.
    std::unique_ptr<HubMoonrakerThumb::Cache> m_own_thumbs;
    std::once_flag                            m_own_thumbs_once;
    std::string                    m_hub_instance; // this data dir's hub uuid (settings.json)
    // How many phone links this data dir has ever had, 1 for the first. It has to be its own
    // counter rather than the number of remembered old tokens, because that list is capped at
    // three: a client comparing versions must see a number that only ever goes up.
    int                            m_token_version { 1 };

public:
    // ---- LAN discovery and pairing (docs/hub_lan_discovery.md) ----
    // What the tray app plugs in so a pairing request can reach the person at the PC. Every hook
    // is called on a server thread and marshals to the GUI thread itself; none may block.
    struct PairHooks
    {
        std::function<void(const HubPairing::PendingView&)>                    show;   // the Allow / Deny prompt
        std::function<void(const std::string& id)>                             close;  // that prompt is moot (timed out, cancelled)
        std::function<void(const std::string& title, const std::string& text)> notice; // "<phone> reconnected"
    };
    void set_pair_hooks(PairHooks hooks);
    // The owner's answer (the prompt, or POST /hub/discover/decide). False when no longer pending.
    bool pair_decide(const std::string& id, bool allow, const char* source);
    bool lan_pairing();
    bool reconnect_known();
    void set_lan_pairing(bool on);
    void set_reconnect_known(bool on);
    int  known_device_count();
    int  forget_known_devices(); // every one; answers how many
    // From loop(): time out requests (closing their prompts) and keep the mDNS announcement in
    // step with the phone switch, the port, the address and the pairing setting.
    void discover_tick();
    void announce_stop();

private:
    void handle_discover(tcp::socket& client, Request& r, const std::string& rest, const std::string& peer_ip, bool peer_loopback,
                         bool peer_private, bool phone);
    json discover_json();
    void remember_known_device(const std::string& key, const std::string& label);
    void forget_known_device(const std::string& key);

    static std::string os_random_bytes(size_t n)
    {
        std::random_device rd;
        std::string        s;
        while (s.size() < n) s += (char) (rd() & 0xffu);
        return s;
    }

    // m_pair_mutex guards everything below it and is never held together with m_mutex.
    std::mutex                     m_pair_mutex;
    HubPairing::Requests           m_pair_requests { &HubServer::os_random_bytes };
    HubPairing::Challenges         m_pair_challenges { &HubServer::os_random_bytes };
    HubPairing::KnownDevices       m_known_devices;
    bool                           m_known_loaded { false }; // settings.json had a "known_devices" list
    PairHooks                      m_pair_hooks;
    bool                           m_lan_pairing { true };
    bool                           m_reconnect_known { true };
    // The announcement (loop thread only, apart from the flags).
    HubAnnounce::Service           m_announced;
    long long                      m_announce_checked_ms { 0 };
    std::atomic<bool>              m_announce_dirty { true };
    std::atomic<bool>              m_announce_active { false };
};

// The tray balloon, set by HubApp once the icon exists (the server itself is wx-free and runs on
// its own thread; the hook marshals to the GUI thread itself). Left empty in a headless hub, and
// then an event simply is not shown on the PC. Its own lock: the listener is already accepting by
// the time the icon is made, so setting and calling it really can race.
using BalloonFn = std::function<void(const std::string& title, const std::string& text, const std::string& severity)>;
static std::mutex s_balloon_mutex;
static BalloonFn  s_balloon;

static void set_balloon(BalloonFn fn)
{
    std::lock_guard<std::mutex> lock(s_balloon_mutex);
    s_balloon = std::move(fn);
}

static BalloonFn balloon_fn()
{
    std::lock_guard<std::mutex> lock(s_balloon_mutex);
    return s_balloon;
}

json HubServer::info_json()
{
    const FirewallState fw     = firewall_state(false);     // takes m_mutex itself: before the lock below
    const FirewallState lan_fw = lan_firewall_state(false); // ditto
    json j;
    {
        // LAN discovery's switches (m_pair_mutex is never held with m_mutex, so before it).
        std::lock_guard<std::mutex> plock(m_pair_mutex);
        j["lan_pairing"]     = m_lan_pairing;
        j["reconnect_known"] = m_reconnect_known;
        j["known_devices"]   = (int) m_known_devices.entries().size();
    }
    j["lan_announced"] = m_announce_active.load();
    std::lock_guard<std::mutex> lock(m_mutex);
    json v;
    v["webrtc_port"]  = m_webrtc_port;
    v["firewall"]     = m_webrtc_port ? fw.state : std::string("off");
    v["note"]         = m_webrtc_port ? fw.note : std::string("No free port for WebRTC video; the phone uses relayed video.");
    v["command"]      = m_webrtc_port ? fw.command : std::string();
    v["networks"]     = fw.networks;
    v["go2rtc_exe"]   = go2rtc_exe_path();
    j["video"]       = v;
    j["alive"]       = true;
    j["platform"]    = TailscaleCli::current_platform() == TailscaleCli::Platform::Windows ? "windows" :
                       TailscaleCli::current_platform() == TailscaleCli::Platform::MacOS   ? "macos" : "linux";
    j["pid"]         = current_pid();
    j["port"]        = m_port;
    j["admin_port"]  = m_admin_port;
    j["phone"]       = m_phone;
    j["token"]       = s_private_hub ? std::string() : m_token; // a test copy has no use for a phone link
    j["go2rtc_port"] = m_go2rtc_port;
    j["relay_port"]  = s_private_hub ? 0 : BambuCamRelay::get().port();
    j["version"]     = std::string(SLIC3R_VERSION);
    j["exe"]         = own_exe_identity();
    j["remote"]      = remote_json_locked();
    j["ips"]         = json::array();
    j["url"]         = "";
    if (m_phone) {
        const std::vector<std::string> ips = lan_ips();
        j["ips"] = ips;
        if (!ips.empty()) j["url"] = "http://" + ips.front() + ":" + std::to_string(m_port) + "/r/" + m_token + "/";
    }
    // Named for what the phone page does with them. `url` is kept as it was (the hub page and the
    // tray read it); lan_url is the same string, remote_url is the Tailscale one or empty.
    j["lan_url"]    = j["url"];
    j["remote_url"] = j["remote"].is_object() ? j["remote"].value("url", std::string()) : std::string();
    // The third origin and this hub's durable name for it. Empty and inert in phase 0; here now so
    // the hub page, the tray and the app all learn the shape before anything fills it in.
    j["relay_url"]  = std::string();
    j["hubid"]      = m_identity.hubid;
    j["public_key"] = m_identity.public_hex; // the public half only - see write_hub_json()
    // Set only when bind() had to step past HUB_PORT, so a hub sitting on 13640 as usual sends no
    // port_note at all. `held_by` is "" when the probe could not tell what has it (gone by the
    // time we looked, or a non-Windows build).
    if (m_port != HUB_PORT && !s_private_hub) {
        json note;
        note["default_port"] = HUB_PORT;
        note["port"]         = m_port;
        note["held_by"]      = m_port_note_holder;
        // The netsh line hub.html shows behind "Show command" if the user wants to allow this
        // build through the firewall rather than stop the other program - same port-range
        // convention as lan_firewall_state()'s hint below.
#ifdef _WIN32
        note["command"] = "netsh advfirewall firewall add rule name=\"EdgeSlicer\" dir=in action=allow program=\"" +
                           current_exe() + "\" protocol=TCP localport=" + std::to_string(HUB_PORT) + "-" +
                           std::to_string(HUB_PORT + 19) + " profile=private,domain";
#else
        note["command"] = ""; // a Windows command; the page words the macOS / Linux advice itself
#endif
        j["port_note"] = note;
    }
    // The phone/LAN listener's own firewall reachability, same shape as video.firewall/note above
    // (state values: allowed | partial | missing | blocked | unknown), plus the exact netsh command
    // an administrator can run - the hub only ever looks, never runs `netsh ... add` itself.
    json lv;
    lv["port"]     = m_port;
    lv["firewall"] = (m_phone && m_lan) ? lan_fw.state : std::string("off");
    lv["note"]     = (m_phone && m_lan) ? lan_fw.note : std::string();
    lv["command"]  = (m_phone && m_lan) ? lan_fw.command : std::string();
    lv["networks"] = lan_fw.networks;
    j["lan_firewall"] = lv;
    return j;
}

void HubServer::write_hub_json()
{
    // hub.json is how other processes find a hub and what they need to command it, so a private hub leaves none; its
    // token and settings live as long as its process.
    if (s_private_hub) return;
    json j;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        j["pid"]         = current_pid();
        j["port"]        = m_port;
        j["admin_port"]  = m_admin_port; // loopback-only control plane; this is what /hub/* answers on
        j["phone"]       = m_phone;
        j["token"]       = m_token;
        j["secret"]      = m_secret;
        j["go2rtc_port"] = m_go2rtc_port;
        j["webrtc_port"] = m_webrtc_port;
        j["version"]     = std::string(SLIC3R_VERSION);
        j["exe"]         = own_exe_identity(); // which install this hub runs from (slicers compare it; see HubHandover.hpp)
        j["remote_on"]      = m_remote_on;
        j["allowed_logins"] = m_allowed_logins;
    }
    write_file(hub_json_path(), j.dump(2));
    json st;
    st["remote_on"]      = j["remote_on"];
    st["allowed_logins"] = j["allowed_logins"];
    // The phone switch too. It used to live only in hub.json, which a clean quit deletes, so
    // the next slicer start re-spawned the hub from ITS remembered copy of the switch - stale
    // whenever the last change was made from the hub page - and "home mode off" never stuck.
    st["phone"]          = j["phone"];
    {
        // hub.json is deleted on a clean quit; the phones' link has to outlive it, or every hub
        // restart would hand out a new one and kill every saved link and home-screen icon.
        std::lock_guard<std::mutex> lock(m_mutex);
        st["token"]      = m_token;
        st["old_tokens"] = m_old_tokens;
        st["hub_instance"] = m_hub_instance; // written once, then carried forward unchanged
        st["token_version"] = m_token_version;
        // The relay identity, private half included. settings.json is this hub's own file on its
        // own data dir, and it already holds the phone token and the VAPID private key for exactly
        // the same reason: losing it would silently break every client that ever trusted this hub.
        // hub.json deliberately does NOT get a copy - that file is the one instances and the page
        // read, and the private key has no business being anywhere they can see it.
        if (m_identity.valid()) st["identity"] = json::parse(Testing::identity_settings_dump(m_identity));
    }
    {
        // LAN discovery (docs/hub_lan_discovery.md): the two switches and the phones that may
        // reconnect by themselves. Public keys and labels only; never a request, a secret or a nonce.
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        st["lan_pairing"]     = m_lan_pairing;
        st["reconnect_known"] = m_reconnect_known;
        json known            = json::array();
        for (const auto& e : m_known_devices.entries())
            known.push_back(json{ { "key", e.key }, { "label", e.label }, { "added", e.added_ms }, { "seen", e.seen_ms } });
        st["known_devices"] = known;
    }
    // The notification destinations live here too, and for the same reason: a hub restart must
    // not lose the relay somebody set up. RemoteNotify owns them; this is the only writer of the
    // file, so it asks for them rather than keeping a second copy.
    st["notify"] = RemoteNotify::settings_json();
    // Web Push lives here for the same reason and one more: the VAPID key pair *is* this hub's
    // identity to every phone that ever subscribed, so losing it would silently break all of them.
    st["webpush"] = WebPush::settings_json();
    // The native app's device rows and the two providers' settings, for the same reason again: a
    // hub restart must not make every paired phone re-register, and the .p8 path and the service
    // account path are the person's configuration, not ours to forget.
    st["apppush"] = AppPush::settings_json();
    write_file(settings_json_path(), st.dump(2));
    update_notify_link();
}

// Both links, whenever anything that decides them changes. lan_ips() opens a socket and resolves
// this PC's own name, so it is never called under the lock.
HubServer::PhoneLinks HubServer::phone_links()
{
    bool phone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        phone = m_phone;
    }
    PhoneLinks l;
    if (phone) l.ips = lan_ips();
    std::lock_guard<std::mutex> lock(m_mutex);
    if (phone && !l.ips.empty()) l.lan = "http://" + l.ips.front() + ":" + std::to_string(m_port) + "/r/" + m_token + "/";
    if (m_remote_on && m_ts.serving && !m_ts.dns_name.empty()) l.remote = "https://" + m_ts.dns_name + "/r/" + m_token + "/";
    // With Serve publishing the hub, the phone reaches it by the ts.net name; a raw tailnet address
    // would only ever be tried over https and fail TLS. (lan_ips() already puts it last, so the
    // LAN link above is only ever built from it when it is the sole address - and then it goes.)
    if (!l.remote.empty()) {
        l.ips = HubAddresses::advertised_ips(std::move(l.ips), true);
        if (l.ips.empty()) l.lan.clear();
    }
    // l.relay stays empty in phase 0: there is no relay to name one against yet. Everything
    // downstream already treats an empty link as "this path does not exist", so nothing shows.
    return l;
}

// The link a notification should open on the phone. The Tailscale one first, because it works
// from anywhere; the Wi-Fi one otherwise; nothing at all while phone access is off, and then the
// notifier simply gets no link rather than one that cannot resolve. Both are handed over now: a
// notification carries the pair, and the phone opens whichever one its owner prefers.
//
// The order design_hosted_relay.md section 2 settles on is tailnet -> relay -> LAN: the tailnet
// wins on merit (free, and WireGuard-encrypted end to end), the relay is the paid fallback, the
// LAN is only reachable from the house. l.relay is empty in phase 0, so the middle rung is a
// no-op today and slotting it in later changes nothing else.
void HubServer::update_notify_link()
{
    const PhoneLinks l = phone_links();
    RemoteNotify::set_phone_links(l.remote, l.lan);
    WebPush::set_phone_links(l.remote, l.lan);
}

// ------------------------------------------------------- printer events ----

// A short string a phone or a balloon can show, and nothing longer: an event comes from a printer
// (an HMS message, a Klipper error, a file name) and none of that may become a way to push a wall
// of text into the hub's memory, its state file or a notification.
static std::string clip(const json& j, const char* key, size_t limit)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return std::string();
    std::string s = j[key].get<std::string>();
    if (s.size() > limit) s.resize(limit);
    // Control characters would break the balloon and are never meaningful here.
    for (char& c : s)
        if ((unsigned char) c < 0x20) c = ' ';
    return s;
}

static bool one_of(const std::string& v, std::initializer_list<const char*> allowed)
{
    for (const char* a : allowed)
        if (v == a) return true;
    return false;
}

// This process's claims on the printers whose notifications it sends (HubPushOwner). One per
// process: there is one hub per process, and the claims live exactly as long as it does.
static HubPushOwner& push_owner()
{
    static HubPushOwner owner;
    return owner;
}

void HubServer::accept_event(json& event)
{
    // Normalise before anything else: the kinds and severities are a closed set (the P4/P5
    // contract), and everything else is text with a length. An event that names a kind nobody
    // knows becomes "error"/"warning" rather than being passed through as written.
    json e;
    const std::string kind     = clip(event, "kind", 24);
    const std::string severity = clip(event, "severity", 12);
    e["kind"]     = one_of(kind, { "started", "finished", "failed", "cancelled", "paused", "resumed", "runout", "error" }) ? kind : "error";
    e["severity"] = one_of(severity, { "info", "warning", "error" }) ? severity : "warning";
    e["title"]    = clip(event, "title", 200);
    e["text"]     = clip(event, "text", 500);
    const std::string code = clip(event, "code", 64), job = clip(event, "job", 200);
    if (!code.empty()) e["code"] = code;
    if (!job.empty()) e["job"] = job;
    // The printer's own job id, when the watcher had one: it is what tells "the same print, seen
    // again" from "the same file, printed again" (HubEventDedupe), and the app keeps it.
    {
        const std::string job_id = clip(event, "job_id", 64);
        if (!job_id.empty() && job_id != "0") e["job_id"] = job_id;
    }
    e["instance"] = event.is_object() && event.contains("instance") && event["instance"].is_number_integer()
                        ? event["instance"].get<long long>() : 0LL;
    json p = json::object();
    if (event.is_object() && event.contains("printer") && event["printer"].is_object()) {
        const json& in = event["printer"];
        p["id"]   = clip(in, "id", 128);
        p["name"] = clip(in, "name", 128);
        const std::string k = clip(in, "kind", 24);
        p["kind"] = one_of(k, { "bambu", "snapmaker", "printhost", "connect" }) ? k : "printhost";
    } else {
        p = json { { "id", "" }, { "name", "" }, { "kind", "printhost" } };
    }
    e["printer"] = p;

    std::string title, text, sev;
    int         id = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const long long now_ms = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch()).count();
        // Every slicer window watches the same printers and each one reports what it sees, so a
        // print start arrived once per open window ("started" twice, 10 s apart, 2026-09-06), and
        // an HMS code once per window that had a LAN session at the time. HubEventDedupe says
        // whether this is one the ring already holds - one start per job until the job ends, one
        // error per code for half an hour, the rest inside two minutes, and only across windows:
        // a window's own watcher reports edges, so a repeat from the same window is real. The
        // answer is the stored event, and nothing is sent again.
        const std::string pid = p.value("id", std::string());
        const int         dup = HubEventDedupe::find_duplicate(m_events, e, now_ms);
        if (dup >= 0) {
            event = m_events[(size_t) dup];
            if (!event.contains("uid") && event.contains("id") && event["id"].is_number_integer())
                event["uid"] = HubEventDedupe::uid(m_hub_instance, event["id"].get<long long>());
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: event " << e["kind"].get<std::string>() << " on " << pid
                                    << " repeats stored event " << event.value("id", 0) << " from another window - not stored or sent again";
            return;
        }
        e["id"]   = ++m_next_event_id;
        e["time"] = now_ms;
        e["uid"]  = HubEventDedupe::uid(m_hub_instance, e["id"].get<long long>());
        m_events.push_back(e);
        while (m_events.size() > MAX_EVENTS) m_events.pop_front();
        save_events_locked();
        id    = e["id"].get<int>();
        title = e["title"].get<std::string>();
        text  = e["text"].get<std::string>();
        sev   = e["severity"].get<std::string>();
    }
    event = e; // the caller answers with what was really stored

    // P5 (relay notifications) sends from here: one call with `e`, off this thread - unless another
    // hub on this PC already sends this printer's notifications (HubPushOwner). The event stays in
    // this hub's ring either way; only the delivery is skipped, so one printer is one notification
    // however many EdgeSlicer data dirs are running.
    update_notify_link();
    // Never from a test copy, and it never takes a printer's claim: that lock is one per PC, not per data folder.
    bool              deliver_it = !Slic3r::AgentTestMode::enabled();
    const std::string printer_id = p.value("id", std::string());
    if (deliver_it && HubPushOwner::claimable_kind(p.value("kind", std::string())) && !printer_id.empty() && RemoteNotify::has_destinations()) {
        deliver_it = push_owner().claim(printer_id);
        if (!deliver_it)
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: event " << id << " on " << log_id(printer_id)
                                    << " stored, not sent: another EdgeSlicer hub on this PC sends that printer's notifications";
    }
    if (deliver_it) RemoteNotify::deliver(e); // queued; this thread never waits on a relay

    // On the PC: anything that went wrong, and the one piece of good news worth interrupting for.
    if (deliver_it && (sev == "warning" || sev == "error" || e["kind"] == "finished"))
        if (BalloonFn show = balloon_fn()) show(title, text, sev);
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: event " << id << " " << e["kind"].get<std::string>() << " on "
                            << log_id(p.value("id", std::string())) << ": " << title;
}

json HubServer::events_json(int since)
{
    json out;
    out["events"] = json::array();
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const json& e : m_events)
        if (e.value("id", 0) > since) {
            json row = e;
            // Stored before events carried one: the same value the hub would have given it.
            if (!row.contains("uid") && row.contains("id") && row["id"].is_number_integer())
                row["uid"] = HubEventDedupe::uid(m_hub_instance, row["id"].get<long long>());
            out["events"].push_back(row);
        }
    out["last_id"] = m_next_event_id;
    // Which hub these ids belong to. A data dir's hub keeps this for ever; a fresh one mints a new
    // value, and that - not an id that went backwards - is how a client detects the reset.
    out["hub_instance"] = m_hub_instance;
    return out;
}

void HubServer::save_events_locked()
{
    json j;
    j["last_id"] = m_next_event_id;
    j["events"]  = json::array();
    for (const json& e : m_events) j["events"].push_back(e);
    write_file(events_json_path(), j.dump());
}

// ------------------------------------------------ the printers the hub remembers ----
//
// Everything below exists for one reason: with no slicer window open the phone app could say
// nothing about the printers at all, because /i/<pid>/api/printers needs a live instance. The hub
// already hears about the printers (it is where the instances' events land), so it now also keeps
// what they last reported: one row per printer id, the time it arrived and the window that sent
// it. /summary and /state serve those rows whether or not a window is open, and a row nobody has
// refreshed lately is handed over with its age and a `stale` flag rather than withheld - "this is
// what it was last doing, 40 minutes ago" is exactly the answer a person wants.

// The PC's own name, as a person recognises it in a list of hubs. Cached: the resolver call is
// not free and this never changes while we run.
static std::string pc_host_name()
{
    static std::string cached;
    static std::once_flag once;
    std::call_once(once, []() {
        try { cached = asio::ip::host_name(); } catch (...) {}
#ifdef _WIN32
        if (cached.empty()) { const char* c = std::getenv("COMPUTERNAME"); if (c) cached = c; }
#endif
        if (cached.empty()) cached = "this PC";
    });
    return cached;
}

// What this hub goes by on the phone. The product name plus the PC, which is what distinguishes
// two hubs in the app's list; the hub has no name a person can set (yet), so it is derived.
static std::string hub_name()
{
    return std::string(SLIC3R_APP_NAME) + " on " + pc_host_name();
}

// The job a printer row says it is running. Which field that is depends on the printer: a Bambu
// row has `task` (MachineObject::subtask_name), while a print host - Klipper, Moonraker, PrusaLink -
// has it in `stage`, where fill_from_print_stats puts print_stats.filename. A summary that only
// looked at `task` would show no job for every print host, which is most of them.
static std::string row_job(const nlohmann::json& row)
{
    if (!row.is_object()) return "";
    std::string job = row.value("task", std::string());
    if (job.empty()) job = row.value("subtask_name", std::string());
    if (job.empty()) job = row.value("stage", std::string());
    return job;
}

static long long now_millis()
{
    return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch()).count();
}

static json worklist_rows(json rows); // below

// One round of the poll: ask each live instance for its printers, merge what comes back into the
// cache and write it down. Runs on the hub's own loop thread, never on a request; an instance that
// is slicing may take a moment to answer and nothing here may hold m_mutex across that.
void HubServer::poll_printers()
{
    const std::vector<Instance> live = instances(false);
    const long long             seen = m_watch_ms.load();
    // Work List PR 5: a job being sent or printing keeps the rows watched, so its end is seen.
    const bool                  looked  = seen != 0 && now_millis() - seen < 45000;
    const bool                  watched = looked || worklist_watching();
    // Whether a notification would go anywhere (a destination, a browser, the app): an Elegoo printer's
    // print is then watched to its end even with nobody looking (ElegooSdcpMonitor).
    bool notify = false;
    try { notify = RemoteNotify::has_destinations(); } catch (...) {}
    // What the live windows say is set up in the slicer, this round (see m_configured). Judged only
    // when every live window answered with its list: one that is still starting, busy past the
    // timeout or too old to send `configured` could be the one that knows a printer.
    // The printers of the Snapmaker account are read through the internet: for somebody who looks, and, if a phone is to be
    // told or the Work List waits for its end, while a print is known to run. An armed automatic job is no reason: those
    // never start that way.
    bool follow = notify;
    if (!looked && !follow && m_worklist) follow = m_worklist->follows_through_cloud(worklist_rows(printers_json()));
    std::vector<long> pids;
    for (const Instance& inst : live)
        if (inst.port > 0) pids.push_back(inst.pid);
    m_account_reader.begin(pids);
    std::set<std::string> round_configured, round_unsure;
    bool                  round_complete = !live.empty();
    const long long       round_started  = now_millis();
    for (const Instance& inst : live) {
        if (inst.port <= 0) { round_complete = false; continue; }
        const long long asked = now_millis(); // what this answer can know about (m_removed_at)
        std::string body;
        int         status = 0;
        Http::get("http://127.0.0.1:" + std::to_string(inst.port) + "/api/printers?watching=" + (watched ? "1" : "0") +
                  "&notify=" + (notify ? "1" : "0") + "&account=" + m_account_reader.word(inst.pid, inst.dispatcher, looked, follow))
            .timeout_connect(1).timeout_max(10)
            .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
            .on_error([&](std::string, std::string, unsigned) {})
            .perform_sync();
        if (status != 200) { round_complete = false; continue; }
        json rows;
        try { rows = json::parse(body); } catch (...) { round_complete = false; continue; }
        if (!rows.is_object() || !rows.contains("printers") || !rows["printers"].is_array()) { round_complete = false; continue; }
        if (rows.contains("account") && rows["account"].is_boolean()) m_account_reader.said(inst.pid, rows["account"].get<bool>());
        if (s_private_hub) {
            std::lock_guard<std::mutex> lock(m_mutex);
            PrivateHubRules::add_rows(rows, m_made_up, now_millis() / 1000);
        }
        if (rows.contains("configured") && rows["configured"].is_array()) {
            for (const json& id : rows["configured"])
                if (id.is_string() && !id.get<std::string>().empty()) round_configured.insert(id.get<std::string>());
            if (rows.contains("configured_unsure_kinds") && rows["configured_unsure_kinds"].is_array())
                for (const json& k : rows["configured_unsure_kinds"])
                    if (k.is_string()) round_unsure.insert(k.get<std::string>());
            // A row the window reports is set up there by definition (the print host, "connect").
            for (const json& row : rows["printers"])
                if (row.is_object() && row.contains("id") && row["id"].is_string()) round_configured.insert(row["id"].get<std::string>());
        } else
            round_complete = false;
        const long long at = now_millis();
        std::lock_guard<std::mutex> lock(m_mutex);
        std::set<std::string> reported;
        for (const json& row : rows["printers"]) {
            if (!row.is_object()) continue;
            const std::string id = row.value("id", std::string());
            if (id.empty() || id.size() > 200) continue;
            // Removed while this window was answering: its report predates the removal.
            if (const auto rm = m_removed_at.find(id); rm != m_removed_at.end() && rm->second >= asked) continue;
            CachedPrinter& c = m_printers[id];
            reported.insert(id);
            // Several windows report the same printer; keep the one that is connected to it
            // (Testing::merge_printer_row).
            const bool fresh = c.at > 0 && at - c.at <= PRINTERS_STALE_MS;
            const std::string old_row = c.row.is_object() ? c.row.dump() : std::string();
            const Testing::MergedPrinterRow m = Testing::merge_printer_row(old_row, c.instance, fresh, row.dump(), inst.pid);
            if (m.keep_cached) continue;
            try { c.row = json::parse(m.row); } catch (...) { c.row = row; }
            // LAN Liveview switched on, a new address: a camera refused for the old ones is asked afresh.
            if (Testing::camera_inputs_changed(old_row, c.row.dump())) m_derive_failures.forget(id);
            c.at       = at;
            c.instance = inst.pid;
        }
        // A Snapmaker row this window (or the hub's previous run) reported and no longer does is
        // gone, not stale: the Device tab's connect card after a disconnect, or one that now gives
        // way to the printer's LAN card, or a LAN entry that was a duplicate. Kept, it sat in the
        // app for hours as a stale "Snapmaker a1pr8y...amazonaws.com" card. Bambu and print-host
        // rows keep the old rule (shown as stale) - a Bambu printer can drop out of the device list
        // for a moment.
        for (auto it = m_printers.begin(); it != m_printers.end();) {
            const std::string kind = it->second.row.value("kind", std::string());
            if ((kind == "connect" || kind == "snapmaker") && !reported.count(it->first) &&
                (it->second.instance == inst.pid || it->second.instance == 0))
                it = m_printers.erase(it);
            else
                ++it;
        }
        // A hub that ran for weeks with a changing fleet must not grow without bound: keep the
        // most recently seen rows and drop the oldest.
        while (m_printers.size() > MAX_CACHED_PRINTERS) {
            auto oldest = m_printers.begin();
            for (auto it = m_printers.begin(); it != m_printers.end(); ++it)
                if (it->second.at < oldest->second.at) oldest = it;
            m_printers.erase(oldest);
        }
        save_printers_locked();
    }
    // The rows of printers the slicer no longer has: a removed printer, or a test printer a test
    // copy reported. Offline printers that are still set up stay (they are in `configured`).
    if (round_complete) {
        std::lock_guard<std::mutex> lock(m_mutex);
        // Same race for the list: a printer removed after this round began is not configured.
        const long long now = now_millis();
        for (auto it = m_removed_at.begin(); it != m_removed_at.end();) {
            if (it->second >= round_started) round_configured.erase(it->first);
            if (now - it->second > 10 * 60 * 1000) it = m_removed_at.erase(it);
            else ++it;
        }
        const bool changed = !m_configured_known || m_configured != round_configured || m_configured_unsure != round_unsure;
        m_configured        = std::move(round_configured);
        m_configured_unsure = std::move(round_unsure);
        m_configured_known  = true;
        if (prune_unconfigured_locked(now_millis(), PRINTERS_PRUNE_GRACE_MS) || changed) save_printers_locked();
    }
    // Where the archive keeps its sidecars, so a thumbnail still resolves once every window is
    // closed. Asked once per round off the same instances, and only while we do not have it.
    bool need_dir;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        need_dir = m_archive_dir.empty() || now_millis() - m_archive_info_at > 60000;
    }
    if (need_dir) {
        for (const Instance& inst : live) {
            if (inst.port <= 0) continue;
            std::string body;
            Http::get("http://127.0.0.1:" + std::to_string(inst.port) + "/api/info")
                .timeout_connect(1).timeout_max(5)
                .on_complete([&](std::string b, unsigned s) { if (s == 200) body = b; })
                .on_error([&](std::string, std::string, unsigned) {})
                .perform_sync();
            std::string dir;
            int         enabled = -1, max = 0;
            try {
                const json info = json::parse(body);
                dir             = info.value("archive_dir", std::string());
                if (info.contains("archive_enabled") && info["archive_enabled"].is_boolean())
                    enabled = info["archive_enabled"].get<bool>() ? 1 : 0;
                max = info.value("archive_max", 0);
            } catch (...) {}
            if (dir.empty()) continue;
            std::lock_guard<std::mutex> lock(m_mutex);
            const bool moved  = m_archive_dir != dir;
            m_archive_dir     = dir;
            m_archive_enabled = enabled;
            m_archive_max     = max;
            m_archive_info_at = now_millis();
            if (moved) save_printers_locked();
            break;
        }
    }
}

// The rows, as the phone and the app get them. `age_s` is how long ago the value was read and
// `stale` says whether that is longer than the poll can explain; `instance` is the window that can
// still be asked to act on this printer (0 = none open, and then the app knows not to offer the
// control buttons rather than offering ones that would 404).
json HubServer::printers_json()
{
    const std::vector<Instance> live = instances(false);
    const long long             now  = now_millis();
    std::lock_guard<std::mutex> lock(m_mutex);
    json out = json::array();
    for (const auto& kv : m_printers) {
        json row = kv.second.row;
        row["id"] = kv.first;
        const long long age_ms = now > kv.second.at ? now - kv.second.at : 0;
        // A Bambu row also carries how old the printer's own report was when it was polled: a
        // cloud printer nobody subscribed to was polled every ten seconds and served as fresh
        // while it had never reported at all (BambuCloudWatch::row_freshness).
        const bool has_report_age = row.contains("report_age_s") && row["report_age_s"].is_number_integer();
        const BambuCloudWatch::Freshness fr = BambuCloudWatch::row_freshness(
            age_ms, PRINTERS_STALE_MS, has_report_age, has_report_age ? row["report_age_s"].get<long long>() : 0,
            row.value("printing", false));
        row["age_s"]  = (long long) (fr.age_ms / 1000);
        row["stale"]  = fr.stale;
        row["seen_at"] = kv.second.at;
        // Whether the printer is still set up in the slicer, once a window has said: false marks a
        // leftover the app and the Printers tab offer to Forget (it also goes by itself after
        // PRINTERS_PRUNE_GRACE_MS). Absent while no window has reported its list.
        if (m_configured_known)
            row["configured"] = m_configured.count(kv.first) > 0 ||
                                m_configured_unsure.count(Testing::configured_judge_kind(kv.second.row.dump())) > 0;
        // What the app's Remove does with this card (PrintersMonitor::removal_plan): remove |
        // logout | explain, with the kind for its wording. A leftover is the hub row alone.
        {
            json judged = row;
            if (row.contains("configured") && row["configured"].is_boolean() && !row["configured"].get<bool>()) judged["leftover"] = true;
            row["remove"] = PrintersMonitor::removal_json(judged);
        }
        // The pid only stays in the row while that window is still there: the app addresses the
        // control route as /i/<pid>/..., so a pid that has gone would be worse than none.
        long pid = 0;
        for (const Instance& i : live)
            if (i.pid == kv.second.instance) pid = i.pid;
        row["instance"] = pid;
        out.push_back(row);
    }
    return out;
}

void HubServer::save_printers_locked()
{
    json j;
    j["printers"] = json::array();
    for (const auto& kv : m_printers) {
        json e;
        e["id"]       = kv.first;
        e["row"]      = kv.second.row;
        e["at"]       = kv.second.at;
        e["instance"] = (long long) kv.second.instance;
        if (kv.second.unconfigured_since > 0) e["unconfigured_since"] = kv.second.unconfigured_since;
        j["printers"].push_back(e);
    }
    if (m_configured_known) {
        j["configured"]              = m_configured;
        j["configured_unsure_kinds"] = m_configured_unsure;
    }
    if (!m_archive_dir.empty()) j["archive_dir"] = m_archive_dir;
    write_file(printers_json_path(), j.dump());
}

bool HubServer::prune_unconfigured_locked(long long now_ms, long long grace_ms)
{
    if (!m_configured_known) return false;
    bool changed = false;
    for (auto it = m_printers.begin(); it != m_printers.end();) {
        const long long fate = Testing::configured_row_fate(it->first, Testing::configured_judge_kind(it->second.row.dump()), m_configured,
                                                            m_configured_unsure, it->second.unconfigured_since, now_ms, grace_ms);
        if (fate < 0) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: forgetting printer row " << it->first.substr(0, 6)
                                    << "... (no longer set up in the slicer)";
            it      = m_printers.erase(it);
            changed = true;
            continue;
        }
        if (fate != it->second.unconfigured_since) {
            it->second.unconfigured_since = fate;
            changed                       = true;
        }
        ++it;
    }
    return changed;
}

std::pair<int, std::string> HubServer::forget_printer(const std::string& id, bool removed)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (removed) {
        m_removed_at[id] = now_millis(); // a poll already in flight must not bring it back
        if (m_configured.erase(id) > 0) save_printers_locked();
    }
    const auto it     = m_printers.find(id);
    const int  status = Testing::forget_printer_status(id, it != m_printers.end(), m_configured, m_configured_known);
    if (status == 404) return { 404, json_error("no such printer") };
    if (status == 409)
        return { 409, json_error("this printer is still set up in EdgeSlicer; remove it there first (Device tab, or the saved "
                                 "printer list) and it disappears here by itself") };
    m_printers.erase(it);
    save_printers_locked();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: printer row " << id.substr(0, 6) << "... forgotten on request";
    json j;
    j["ok"]        = true;
    j["id"]        = id;
    j["forgotten"] = true;
    return { 200, j.dump() };
}

std::pair<int, std::string> HubServer::phone_remove_printer(const std::string& id)
{
    json row;
    bool leftover = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_printers.find(id);
        if (it == m_printers.end()) return { 404, json_error("no such printer") };
        row       = it->second.row.is_object() ? it->second.row : json::object();
        row["id"] = id;
        leftover  = m_configured_known && !m_configured.count(id) &&
                   !m_configured_unsure.count(Testing::configured_judge_kind(it->second.row.dump()));
    }
    if (leftover) return forget_printer(id); // nothing of it is left in the slicer
    const PrintersMonitor::RemovalPlan plan = PrintersMonitor::removal_plan(row);
    if (plan.mode == PrintersMonitor::RemovalPlan::Mode::Explain) {
        json e;
        e["error"]       = plan.reason;
        e["reason_kind"] = plan.reason_kind;
        return { 409, e.dump() };
    }
    // A live window removes it the way the Printers tab does (AppConfig and the device manager
    // included). The window lists the row itself; one that does not know it answers 404.
    bool                     done_by_window = false;
    std::vector<std::string> done;
    for (const Instance& inst : instances(false)) {
        if (inst.port <= 0) continue;
        int         status = 0;
        std::string body;
        Http::post("http://127.0.0.1:" + std::to_string(inst.port) + "/api/printers/" + percent_encode(id) + "/remove")
            .timeout_connect(1).timeout_max(30)
            .header("Content-Type", "application/json")
            .set_post_body(std::string("{}")) // a bodyless POST hangs the fork's Http
            .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
            .on_error([&](std::string b, std::string, unsigned s) { status = (int) s; body = b; })
            .perform_sync();
        if (status == 0 || status == 404) continue; // gone, or not this window's printer
        if (status != 200) return { status, body.empty() ? json_error("the slicer could not remove it") : body };
        try {
            const json j = json::parse(body);
            for (const json& d : j.value("done", json::array()))
                if (d.is_string()) done.push_back(d.get<std::string>());
        } catch (...) {}
        done_by_window = true;
        break;
    }
    if (!done_by_window) {
        // No slicer window: the files the hub can reach itself. The Device tab's saved devices
        // stay in AppConfig, but the tombstone keeps them from bringing the printer back; a Bambu
        // LAN printer's access code lives in AppConfig only, so that one needs the slicer.
        if (plan.mode == PrintersMonitor::RemovalPlan::Mode::Logout) {
            json e;
            e["error"]       = "Open EdgeSlicer on the PC to log out of this printer (its access code is kept by the slicer).";
            e["reason_kind"] = "needs_slicer";
            return { 409, e.dump() };
        }
        try { PrinterRowsBridge::remove_files(plan, id, done); } catch (...) {}
    }
    forget_printer(id, /* removed */ true);
    done.push_back("hub_printers");
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: printer " << id.substr(0, 6) << "... removed from the phone ("
                            << (done_by_window ? "by a slicer window" : "by the hub") << ")";
    json j;
    j["ok"]          = true;
    j["id"]          = id;
    j["forgotten"]   = true;
    j["removed"]     = true;
    j["done"]        = done;
    j["reason_kind"] = plan.reason_kind;
    return { 200, j.dump() };
}

// What the printers were doing when this hub last ran. Served straight away (with an age that says
// how old it is), so the app's first refresh after a PC reboot is not blank.
void HubServer::load_printers()
{
    try {
        json j = json::parse(read_file(printers_json_path()));
        for (const auto& e : j.value("printers", json::array())) {
            if (!e.is_object()) continue;
            const std::string id = e.value("id", std::string());
            if (id.empty() || !e.contains("row") || !e["row"].is_object()) continue;
            CachedPrinter c;
            c.row      = e["row"];
            c.at       = e.value("at", (long long) 0);
            c.instance = 0; // whatever window reported it last time is certainly gone
            c.unconfigured_since = e.value("unconfigured_since", (long long) 0);
            m_printers[id] = c;
        }
        m_archive_dir = j.value("archive_dir", std::string());
        // The list of printers set up in the slicer, as the last run knew it: a row that was not
        // on it is a leftover and goes now (no grace - the list is not a window still starting).
        if (j.contains("configured") && j["configured"].is_array()) {
            for (const json& id : j["configured"])
                if (id.is_string()) m_configured.insert(id.get<std::string>());
            for (const json& k : j.value("configured_unsure_kinds", json::array()))
                if (k.is_string()) m_configured_unsure.insert(k.get<std::string>());
            m_configured_known = true;
            if (prune_unconfigured_locked(now_millis(), 0)) save_printers_locked();
        }
    } catch (...) {}
}

std::string HubServer::archive_dir()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_archive_dir.empty()) return m_archive_dir;
    }
    return (fs::path(data_dir()) / "gcode_archive").string();
}

// ---------------------------------------------- the G-code archive, for the Reprint tab ----
//
// The Reprint tab used to list the archive through a slicer window: the page asked the hub for
// the windows (/api/instances, which probes every one of them), then asked the first one for
// /api/archive, then fetched every preview through the same window. With no window open it said
// so and listed nothing; with a busy one it waited on it; and it drew nothing at all until every
// step had answered. The sidecars are plain JSON files in a folder the hub already knows
// (archive_dir(), the same one the printer thumbnails read), so the hub lists them itself.

static const long long ARCHIVE_CACHE_MS = 30000;

// An archive record id: what GcodeArchive::sanitize() produces. Checked before it goes near a
// file name, the same alphabet the instance's own routes accept.
static bool archive_id_ok(const std::string& id)
{
    if (id.empty() || id.size() > 200 || id[0] == '.') return false;
    for (char c : id)
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_'))
            return false;
    return true;
}

std::vector<json> HubServer::archive_records()
{
    const fs::path            root(archive_dir());
    boost::system::error_code ec;
    // What the folder looks like right now, cheaply: how many entries and the newest write time.
    // A new record, a deleted one or a rewritten sidecar all move one of the two.
    std::string sig = root.string();
    {
        size_t      n      = 0;
        std::time_t newest = fs::is_directory(root, ec) ? fs::last_write_time(root, ec) : 0;
        if (fs::is_directory(root, ec))
            for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
                ++n;
                boost::system::error_code ig;
                const std::time_t t = fs::last_write_time(it->path(), ig);
                if (!ig && t > newest) newest = t;
            }
        sig += "|" + std::to_string(n) + "|" + std::to_string((long long) newest);
    }
    {
        std::lock_guard<std::mutex> lock(m_archive_mutex);
        if (sig == m_archive_cache_sig && now_millis() - m_archive_cache_at < ARCHIVE_CACHE_MS) return m_archive_cache;
    }
    std::vector<json> out;
    if (fs::is_directory(root, ec)) {
        // A record's printer as the phone should see it (GcodeArchive::normalize_printer): a U1 send
        // filed under the Snapmaker cloud's broker is listed under its LAN card when its serial names
        // one, and no printer is ever called by an address. The chips below are built from the same.
        const std::vector<SnapmakerLan::Device> lan = SnapmakerLan::devices();
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            boost::system::error_code ig;
            if (it->path().extension() != ".json" || !fs::is_regular_file(it->path(), ig)) continue;
            json j;
            try { j = json::parse(read_file(it->path().string())); } catch (...) { continue; }
            if (!j.is_object() || !j.contains("id") || !j["id"].is_string()) continue;
            const std::string id = j["id"].get<std::string>();
            if (!archive_id_ok(id)) continue;
            GcodeArchive::normalize_printer(j, lan);
            // Never a path on the PC, exactly as the instance's /api/archive hands them out.
            j.erase("path");
            j.erase("project_path");
            const std::string file = j.value("file", std::string());
            j["has_thumbnail"] = fs::is_regular_file(root / (id + ".png"), ig);
            j["exists"]        = !file.empty() && file.find_first_of("/\\") == std::string::npos &&
                          fs::is_regular_file(root / file, ig);
            out.push_back(std::move(j));
        }
    }
    std::sort(out.begin(), out.end(), [](const json& a, const json& b) {
        const long long ta = a.value("time", (long long) 0), tb = b.value("time", (long long) 0);
        return ta != tb ? ta > tb : a.value("id", std::string()) > b.value("id", std::string());
    });
    // A record that lacks its printer's model (or names the printer by its serial) takes them from
    // the printer's other records, then every record says which model it was sliced for: the phone
    // groups and filters by that, and offers every printer of the model as a target.
    GcodeArchive::annotate_models(out, GcodeArchive::model_names());
    std::lock_guard<std::mutex> lock(m_archive_mutex);
    m_archive_cache     = out;
    m_archive_cache_sig = sig;
    m_archive_cache_at  = now_millis();
    return out;
}

json HubServer::archive_page_json(const std::string& printer, int offset, int limit, const std::string& model)
{
    const std::vector<json> all = archive_records();
    json                    j;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_archive_enabled >= 0) j["enabled"] = m_archive_enabled == 1;
        if (m_archive_max > 0) j["max"] = m_archive_max;
    }
    // Every printer the records went to, in list order: the page's filter chips, which have to
    // know about printers whose records are not on the page it has loaded yet.
    json                  printers = json::array();
    std::set<std::string> seen;
    std::vector<const json*> rows;
    for (const json& r : all) {
        const json        p  = r.contains("printer") && r["printer"].is_object() ? r["printer"] : json::object();
        const std::string id = p.value("id", std::string());
        if (!id.empty() && seen.insert(id).second)
            printers.push_back({ { "id", id }, { "name", p.value("name", std::string()) }, { "kind", p.value("kind", std::string()) } });
        const std::string mk = r.value("model_key", std::string("other"));
        if ((printer.empty() || id == printer) && (model.empty() || mk == model)) rows.push_back(&r);
    }
    // And every model the records were sliced for (the app's chips), "Other" last, each with the
    // printers this hub knows of that model: where a record of it may be reprinted.
    j["models"] = GcodeArchive::archive_models(all, printers_json(), GcodeArchive::model_names());
    offset = std::max(0, offset);
    limit  = std::max(1, std::min(200, limit));
    j["records"] = json::array();
    for (size_t i = (size_t) offset; i < rows.size() && i < (size_t) offset + (size_t) limit; ++i) j["records"].push_back(*rows[i]);
    j["total"]       = (long long) rows.size();
    j["offset"]      = offset;
    j["limit"]       = limit;
    j["next_offset"] = (size_t) offset + (size_t) limit < rows.size() ? json((long long) offset + limit) : json(nullptr);
    j["printers"]    = printers;
    j["source"]      = "hub";
    return j;
}

std::string HubServer::archive_thumbnail(const std::string& id)
{
    if (!archive_id_ok(id)) return "";
    const fs::path            png = fs::path(archive_dir()) / (id + ".png");
    boost::system::error_code ec;
    if (!fs::is_regular_file(png, ec)) return "";
    if (fs::file_size(png, ec) > 8u * 1024 * 1024) return ""; // a preview, not an arbitrary file
    return read_file(png.string());
}

// The running job's picture, from the G-code archive: the hub reads the sidecars itself (they are
// plain JSON next to a <id>.png), so this works with every slicer window closed - which is the
// case the app asked about. Only a record of the job the printer says it is running - by name,
// then by project and plate, then the same on another printer (Testing::pick_job_thumbnails has
// the order): the "newest record for that printer" fallback served the
// previous job's picture for any job this PC did not send, and - because a Bambu printer reports
// its subtask_name without the ".gcode.3mf" the archive recorded - for every Bambu job, so the
// picture never changed. Absent when there is nothing to show, and the route answers 404.
std::map<std::string, std::string> HubServer::printer_thumbnail_paths(const std::map<std::string, std::string>& jobs)
{
    std::vector<Testing::ArchiveRecord> records;
    std::map<std::string, std::string>  out;

    const fs::path            root(archive_dir());
    boost::system::error_code ec;
    if (!fs::is_directory(root, ec)) return out;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        boost::system::error_code ig;
        if (!fs::is_regular_file(it->path(), ig) || it->path().extension() != ".json") continue;
        json j;
        try { j = json::parse(read_file(it->path().string())); } catch (...) { continue; }
        if (!j.is_object() || !j.contains("printer") || !j["printer"].is_object()) continue;
        const std::string printer = j["printer"].value("id", std::string());
        const std::string id      = j.value("id", std::string());
        if (printer.empty() || id.empty()) continue;
        // The picture is a sibling of the sidecar, named after the record. Nothing from a request
        // is involved in building this path.
        const fs::path png = root / (id + ".png");
        if (!fs::is_regular_file(png, ig)) continue;
        Testing::ArchiveRecord r;
        r.printer   = printer;
        r.id        = id;
        r.sent_name = j.value("sent_name", std::string());
        r.file      = j.value("file", std::string());
        r.time      = j.value("time", (long long) 0);
        r.title     = j.value("project_title", std::string());
        if (j.contains("plate") && j["plate"].is_number_integer()) r.plate = j["plate"].get<int>();
        r.plate_name = j.value("plate_name", std::string());
        records.push_back(std::move(r));
    }
    // The job the printer says it is running, matched against the name the printer was really
    // given and against the archived file name: either can be what it reports.
    for (const auto& kv : Testing::pick_job_thumbnails(records, jobs))
        out[kv.first] = (root / (kv.second + ".png")).string();
    return out;
}

std::string HubServer::printer_thumbnail_path(const std::string& printer_id)
{
    if (printer_id.empty()) return "";
    std::map<std::string, std::string> jobs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_printers.find(printer_id);
        if (it != m_printers.end()) jobs[printer_id] = row_job(it->second.row);
    }
    const std::map<std::string, std::string> all = printer_thumbnail_paths(jobs);
    const auto hit = all.find(printer_id);
    return hit == all.end() ? std::string() : hit->second;
}

// The bytes, for the route. "" both when there is no such picture and when the file went away
// between the two calls, and the route answers 404 either way.
std::string HubServer::printer_thumbnail(const std::string& printer_id)
{
    const std::string path = printer_thumbnail_path(printer_id);
    if (!path.empty()) return read_file(path);
    // No archive record of the job: the printer's own picture, when one has been fetched.
    json row;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_printers.find(printer_id);
        if (it == m_printers.end()) return "";
        row = it->second.row;
    }
    return printer_own_thumbnail(row);
}

// The printer's own picture of the job it is running, for a row with no archive record of it. The
// LAN card's address (SnapmakerLan's device list, which is the hub's own file), else the row's: the
// same plain HTTP the hub's U1 status probes use - those routes take no credential.
std::string HubServer::printer_own_thumbnail(const json& row)
{
    if (!row.is_object()) return "";
    const std::string id  = row.value("id", std::string());
    const std::string job = row_job(row);
    if (!Testing::wants_own_thumbnail(row.value("kind", std::string()), id, row.value("online", false), row.value("printing", false),
                                      row.value("stale", false), job))
        return "";
    std::string          base;
    SnapmakerLan::Device d;
    if (SnapmakerLan::find(id.substr(3), d) && SnapmakerLan::is_lan_host(d.ip)) {
        base = SnapmakerLan::base_url(d);
    } else {
        d.ip = row.value("ip", std::string());
        if (row.contains("port") && row["port"].is_number_integer()) d.port = row["port"].get<int>();
        if (SnapmakerLan::is_lan_host(d.ip)) base = SnapmakerLan::base_url(d);
    }
    if (base.empty()) return "";
    std::call_once(m_own_thumbs_once, [this]() {
        auto get = [](const std::string& url, size_t max_bytes, std::string& body) {
            bool ok = false;
            Http::get(url)
                .tls_policy(Http::TlsPolicy::PrintHost) // a printer: self-signed certificates stay accepted
                .timeout_connect(4)
                .timeout_max(15)
                .size_limit(max_bytes)
                .on_complete([&](std::string b, unsigned status) {
                    if (status >= 200 && status < 300) {
                        body = std::move(b);
                        ok   = true;
                    }
                })
                .on_error([&](std::string, std::string, unsigned) { ok = false; })
                .perform_sync();
            return ok;
        };
        auto spawn = [](std::function<void()> fn) { std::thread(std::move(fn)).detach(); };
        m_own_thumbs.reset(new HubMoonrakerThumb::Cache(get, spawn));
    });
    return m_own_thumbs->get(id, base, job, now_millis());
}

// This hub's identity, minted when this data dir's hub settings are created and never again.
// Everything a client can use to spot an event-id reset in one step hangs off this value, so it
// must not change for any other reason - not a hub restart, not a new phone link, not an upgrade.
std::string HubServer::hub_instance()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hub_instance;
}

// One JSON with everything the app's Devices screen draws. Deliberately built here rather than
// proxied: the point is that it answers with no slicer window open.
json HubServer::summary_json()
{
    const PhoneLinks links = phone_links();   // opens sockets: never under m_mutex
    const json       rows  = printers_json(); // takes m_mutex itself
    json cams = json::array();
    std::string state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state = state_with_derived_locked();
    }
    // The camera wall, so a printer row can name the camera that watches it. Joined by id and, for
    // a LAN printer, by the address the camera sits on - which is the join the app was doing by
    // hand out of /state, and the one that is easy to get wrong. `url_host` is the fallback address:
    // the host inside the camera's own stream URL (rurl for a browser source, rsrc for a go2rtc
    // one), for the rare camera whose recorded `ip` is blank but whose URL still names an address.
    for (const Testing::CameraCandidate& c : Testing::camera_candidates(state))
        cams.push_back(json{ { "id", c.id }, { "alias", c.alias }, { "ip", c.ip }, { "url_host", c.url_host } });

    json out;
    // `name` is the PC, because that is what a person picks a hub by in the app's list (and what
    // the app labels its card with); `hub` is this hub's own longer label. Both are sent so a
    // client can show either without inventing one out of the URL.
    out["name"]         = pc_host_name();
    out["hub"]          = hub_name();
    out["host"]         = pc_host_name();
    out["version"]      = std::string(SLIC3R_VERSION);
    out["hub_instance"] = hub_instance();
    out["lan_url"]      = links.lan;
    out["remote_url"]   = links.remote;
    out["urls"]         = json{ { "lan", links.lan }, { "remote", links.remote }, { "relay", links.relay } };
    out["printers"]     = json::array();
    std::string token;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        out["last_id"] = m_next_event_id; // the same high-water mark /events reports
        token          = m_token;         // for the thumbnail URLs built below
    }
    // One pass over the archive for every row, rather than one per printer: which job each is
    // running first, then the pictures.
    std::map<std::string, std::string> jobs;
    for (const json& row : rows)
        jobs[row.value("id", std::string())] = row_job(row);
    const std::map<std::string, std::string> thumbs = printer_thumbnail_paths(jobs);

    for (const json& row : rows) {
        const std::string id = row.value("id", std::string());
        json p;
        p["id"]       = id;
        p["name"]     = row.value("name", std::string());
        p["model"]    = row.value("model", std::string());
        p["vendor"]   = row.value("kind", std::string()); // bambu | snapmaker | printhost | connect
        p["kind"]     = row.value("kind", std::string());
        // A row here is deliberately ALSO a valid /api/printers row: the app's existing mapper
        // reads print_status first and falls back to status, so both are carried under their own
        // names, and `state` is the plain-language name /summary documents.
        p["state"]        = row.contains("print_status") ? row.value("print_status", std::string()) : row.value("status", std::string());
        p["status"]       = p["state"];
        p["print_status"] = p["state"];
        p["online"]   = row.value("online", false);
        p["printing"] = row.value("printing", false);
        p["percent"]     = row.value("percent", 0);
        p["left_time_s"] = row.value("left_time_s", 0);
        // `job` is the plain-language name; `task` is kept as well, because that is the name the
        // app's existing mapper reads off an /api/printers row.
        p["job"]      = row_job(row);
        p["task"]     = p["job"];
        p["layer"]        = row.value("layer", 0);
        p["total_layers"] = row.value("total_layers", 0);
        // Temperatures only when the printer really reported them: a card that shows 0 C where
        // nothing is known reads as "cold", which is a different statement from "not known".
        if (row.contains("bed_temp"))   p["bed_temp"]   = row["bed_temp"];
        if (row.contains("bed_target")) p["bed_target"] = row["bed_target"];
        if (row.contains("nozzles"))    p["nozzles"]    = row["nozzles"];
        // What the app's buttons need, carried through unchanged.
        for (const char* k : { "can_pause", "can_resume", "can_stop", "can_print", "can_upload" })
            if (row.contains(k)) p[k] = row[k];
        // The address, for a client that joins a camera to a printer by it (and for a card that
        // shows where a LAN printer is), and why the printer stopped, in its own words.
        if (row.contains("ip"))          p["ip"]          = row["ip"];
        if (row.contains("print_error")) p["print_error"] = row["print_error"];
        if (row.contains("stage"))       p["stage"]       = row["stage"];
        // A Bambu row's provenance: "report" (the printer's own push, with progress behind it),
        // "cloud_list" (the account's printer list - a status word and nothing more) or "none",
        // and how old the printer's last report was when the window was polled (-1: none yet).
        if (row.contains("status_source")) p["status_source"] = row["status_source"];
        if (row.contains("report_age_s"))  p["report_age_s"]  = row["report_age_s"];
        // How the job ended ("cancelled" for a stop the person asked for): the instance's watcher
        // keeps it after the printer drops print_error. Absent when there is nothing to say.
        if (row.contains("ended") && row["ended"].is_string() && !row["ended"].get<std::string>().empty()) p["ended"] = row["ended"];
        // The phone's native printer screen: what may be set (heaters with limits, speed, light,
        // fans), the U1's toolhead filaments and a Bambu printer's AMS units - as the instance's
        // row carried them. A stale row keeps them for display; the app offers no control on one.
        // skip_objects (skip objects v1): whether the app's Skip objects button is enabled, and why not.
        for (const char* k : { "controls", "toolheads", "ams", "ext_spools", "hms", "skip_objects" })
            if (row.contains(k)) p[k] = row[k];
        // An Elegoo SDCP printer's chamber reading, where its camera is found, and what the printer
        // itself says it is doing (ElegooSdcp::fill_row).
        for (const char* k : { "chamber_temp", "chamber_target", "camera_hint", "sdcp", "cc2" })
            if (row.contains(k)) p[k] = row[k];
        p["stale"]    = row.value("stale", false);
        p["age_s"]    = row.value("age_s", 0);
        p["instance"] = row.value("instance", 0);
        // false: a leftover the slicer no longer has - the app offers Forget (POST
        // /printers/<id>/forget). Absent while no window has listed its printers.
        if (row.contains("configured")) p["configured"] = row["configured"];
        // What Remove does with it: {mode remove|logout|explain, kind, reason?} (removal_json).
        if (row.contains("remove")) p["remove"] = row["remove"];
        // The opaque per-hub id a Live Activity push carries instead of the printer id (the alerts'
        // thread-id), so the app can put a name to an activity the hub started by push.
        p["push_id"]  = AppPush::push_id(id);
        // The camera that watches this printer, if any: its own id first, then a LAN camera on the
        // same address (Testing::camera_for_printer - see there for the fallback order).
        std::vector<Testing::CameraCandidate> cam_candidates;
        cam_candidates.reserve(cams.size());
        for (const json& c : cams)
            cam_candidates.push_back({ c.value("id", std::string()), c.value("alias", std::string()),
                                       c.value("ip", std::string()), c.value("url_host", std::string()) });
        const std::string cam = Testing::camera_for_printer(id, row.value("ip", std::string()), cam_candidates);
        if (!cam.empty()) p["camera"] = cam;
        // The thumbnail URL is offered whenever there is a picture to serve, so the app can draw
        // it without a probe that would 404 most of the time.
        // `?job=` changes with the job and the picture behind it, so a client caching by URL fetches
        // the new job's picture (the route itself ignores the query). No picture: no field.
        // The archive's record of the job wins; without one, a U1's own picture of the file, which
        // is fetched in the background - the field appears on a later /summary once it is there.
        const auto              th  = thumbs.find(id);
        const std::string       rec = th == thumbs.end() ? std::string() : fs::path(th->second).stem().string();
        const Testing::RowThumbnail pick = Testing::pick_row_thumbnail(id, p["job"].get<std::string>(), rec,
                                                                       [&]() { return !printer_own_thumbnail(row).empty(); });
        if (!pick.version.empty())
            p["thumbnail"] = "/r/" + token + "/printers/" + percent_encode(id) + "/thumbnail.png?job=" + pick.version;
        out["printers"].push_back(p);
    }
    return out;
}

// The pairing document, in the shape the app already reads (tools/mock_hub.py --with-pair).
json HubServer::pair_json(bool via_serve_https)
{
    const PhoneLinks links = phone_links();
    json j;
    j["name"]    = pc_host_name();  // the PC, which is what the app labels the card with
    j["hub"]     = hub_name();      // the name this hub goes by
    j["host"]    = pc_host_name();
    j["version"] = std::string(SLIC3R_VERSION);
    j["hub_instance"] = hub_instance();
    // Three named origins, one of which is always empty in phase 0. The apps read this object
    // generically (HubUrl accepts any https origin with a /r/<token>/ path), so the relay needs no
    // app change to become usable the day something fills it in.
    {
        std::string hubid, pubkey;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hubid  = m_identity.hubid;
            pubkey = m_identity.public_hex;
        }
        // One helper builds `urls`, `hubid` and `public_key` so the document the apps read and the
        // shape the tests pin can never drift apart.
        j.update(json::parse(Testing::pair_identity_json(links.lan, links.remote, links.relay, hubid, pubkey)));
    }
    // `ips` are bare hosts the app joins to the *scanned* URL's scheme and port. A scan of the
    // Serve origin (https, 443) turns every one of them into https://<ip>:443, which nothing
    // answers, so a request that came through Serve gets none; urls.lan carries the LAN origin whole.
    j["ips"]     = HubAddresses::ips_for_pair(links.ips, via_serve_https);
    // What this build and this configuration can actually push with, so the app does not register
    // for a provider that will never deliver (APNs needs the .p8 AND HTTP/2 in our libcurl).
    const json prov = AppPush::providers_json();
    j["push"]    = json{ { "webpush", true },
                         { "apns", prov.value("apns", false) },
                         { "fcm", prov.value("fcm", false) },
                         { "unified", false } };
    // The token's generation, so a client can tell "the link was replaced" from "the same link
    // again" without comparing the tokens themselves. 1 for a data dir's first link, +1 for every
    // "New link" since; persisted, because it must never go backwards.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        j["token_version"] = m_token_version;
    }
    // "push_levels": /push/device takes priority_kinds / all_events / level_hint, and /push/test exists.
    // "live_activity": /push/activity and the live_activity field on /push/device (hub-driven updates).
    j["features"] = Testing::pair_features();
    j["capabilities"] = j["features"];
    return j;
}

void HubServer::load_events()
{
    try {
        json j = json::parse(read_file(events_json_path()));
        for (const auto& e : j.value("events", json::array()))
            if (e.is_object()) m_events.push_back(e);
        while (m_events.size() > MAX_EVENTS) m_events.pop_front();
        // Never go backwards, whatever the file says: the phone asks for everything after the last
        // id it saw, and a reused id would hide an event from it for good.
        m_next_event_id = std::max(j.value("last_id", 0), m_events.empty() ? 0 : m_events.back().value("id", 0));
    } catch (...) {}
}

// Opens, sets SO_EXCLUSIVEADDRUSE (Windows) / SO_REUSEADDR (elsewhere), and tries HUB_PORT..
// HUB_PORT+19 on `addr`, taking the first that binds. Pulled out of bind() so the fallback path
// below can retry with the previous mode's address after a failed rebind, without duplicating the
// loop. Returns the bound acceptor (listening) or nullptr, and always sets *out_port to whichever
// port the last attempt used (for the caller's log line on total failure).
static std::shared_ptr<tcp::acceptor> try_bind_range(asio::io_context& ioc, const asio::ip::address_v4& addr, int* out_port)
{
    // The range belongs to the PC's hub: no test copy may listen there, whatever led here.
    if (Slic3r::AgentTestMode::refuse("listening on the phone hub's ports")) return nullptr;
    auto acceptor = std::make_shared<tcp::acceptor>(ioc);
    boost::system::error_code ec;
    acceptor->open(tcp::v4(), ec);
    if (ec) return nullptr;
#ifndef _WIN32
    acceptor->set_option(tcp::acceptor::reuse_address(true), ec); // on Windows this would let two hubs share the port
#else
    // Otherwise a second hub (another data dir) could bind 127.0.0.1:<port> underneath our
    // 0.0.0.0:<port> and silently take the loopback traffic.
    acceptor->set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
#endif
    int port = HUB_PORT;
    for (; port < HUB_PORT + 20; ++port) {
        acceptor->bind(tcp::endpoint(addr, (unsigned short) port), ec);
        if (!ec) break;
    }
    if (out_port) *out_port = port;
    if (ec) return nullptr;
    acceptor->listen(64, ec);
    if (ec) return nullptr;
    return acceptor;
}

bool HubServer::bind(bool lan)
{
    if (s_private_hub) return bind_private();
    // Close the OLD acceptor before trying to bind the new one. This used to run the other way
    // round (bind first, close on success) and that was the actual bug behind "the phone link
    // came back on 13641 for no reason": on a fresh start the hub binds 127.0.0.1:13640
    // (phone off); switching phone access on calls bind(true), which - with the old ordering -
    // tried a NEW SO_EXCLUSIVEADDRUSE 0.0.0.0:13640 while the OLD 127.0.0.1:13640 acceptor was
    // still open in this same process. Windows treats that as a conflict (exclusive access can't
    // be granted over an existing bind, even a narrower one, even in the same process), so the
    // loop below stepped to 13641 every single time home mode was turned on - nothing else on the
    // PC needed to be running at all. Freeing the port first removes that self-conflict; the
    // holder diagnostics further down remain for when something genuinely external holds
    // HUB_PORT.
    //
    // A few hundred ms with no listener while the rebind happens is acceptable (nothing else in
    // the hub depends on this socket being continuously open); if the rebind then fails, the old
    // acceptor's mode and port are restored below rather than leaving the hub deaf.
    std::shared_ptr<tcp::acceptor> old;
    bool                           had_old = false;
    bool                           old_lan = false;
    int                            old_port = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        old      = m_acceptor;
        had_old  = (bool) old;
        old_lan  = m_lan;
        old_port = m_port;
    }
    if (old) { boost::system::error_code ig; old->close(ig); } // releases the port; its accept loop exits

    int  port = HUB_PORT;
    auto acceptor = try_bind_range(m_life.io(), lan ? asio::ip::address_v4::any() : asio::ip::address_v4::loopback(), &port);
    if (!acceptor) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: no free port in " << HUB_PORT << "-" << (HUB_PORT + 19)
                                 << " for " << (lan ? "0.0.0.0" : "127.0.0.1") << " (another hub is probably already running)";
        // Never leave the hub with no listener at all: put back what was working before, on its
        // own address and port, if there was one.
        if (had_old) {
            int fallback_port = old_port;
            auto fallback = try_bind_range(m_life.io(), old_lan ? asio::ip::address_v4::any() : asio::ip::address_v4::loopback(), &fallback_port);
            if (fallback) {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_acceptor = fallback;
                m_lan      = old_lan;
                m_port     = fallback_port;
                m_life.spawn([this, fallback]() { accept_loop(fallback, false); });
                BOOST_LOG_TRIVIAL(warning) << "RemoteHub: could not switch listener mode; restored "
                                           << (old_lan ? "0.0.0.0" : "127.0.0.1") << ":" << fallback_port;
            } else {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_acceptor = nullptr;
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: lost the listener entirely trying to rebind";
            }
        }
        return false;
    }

    // Something else on the PC already holds HUB_PORT - find out what, so the log and the status
    // JSON can say so instead of just handing out a link on a port nothing is allowed to reach yet
    // (a tester's report, 2026-09-17: their phone link came back on 13641 with no explanation).
    // With the old acceptor now closed above, this only fires for a genuine external holder -
    // this hub's own previous-mode acceptor can no longer be mistaken for one.
    // The holder lookup (netstat + tasklist) takes several seconds on a busy PC. It used to run
    // right here, before the listener was published and hub.json written, and that delay was
    // enough for a slicer that had just spawned this hub to give up waiting for it
    // (ensure_running then polled for ~6 s), so its phone-access request never arrived and the
    // hub stayed loopback-only. The lookup is only a diagnostic, so it now runs on its own
    // thread after the listener is up and fills in the note when it is done.
    const bool fell_back = port != HUB_PORT;
    if (fell_back)
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: port " << HUB_PORT << " is in use; the phone link uses " << port << " instead";
    bool was_remote_on;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_acceptor         = acceptor;
        m_lan              = lan;
        m_port             = port;
        m_port_note_holder.clear();
        was_remote_on      = m_remote_on;
    }
    m_life.spawn([this, acceptor]() { accept_loop(acceptor, false); });
    if (fell_back)
        m_life.spawn([this]() {
            const std::string holder = port_holder_description(HUB_PORT);
            if (!holder.empty()) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: port " << HUB_PORT << " is held by " << holder;
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_port != HUB_PORT) m_port_note_holder = holder;
        });
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: listening on " << (lan ? "0.0.0.0" : "127.0.0.1") << ":" << port;
    // Tailscale Serve's forwarding target is Tailscale's own persisted config, not ours: if remote
    // access was already on and the listener just moved port (this bind, or the very first one),
    // Serve is still pointed at wherever it was told last and has to be re-pointed here too, or the
    // tailnet URL keeps forwarding to a dead port. set_remote(true, ...) below re-runs the same
    // `tailscale serve` command with the port current right now, which is exactly what re-pointing
    // it means; it is a no-op for the tailnet config itself when the target already matches.
    if (was_remote_on) {
        m_life.spawn([this]() {
            TailscaleState t = remote_state(true);
            int            p;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                p = m_port;
            }
            if (t.installed && t.backend == "Running" && (!t.serving || t.serving_port != p)) {
                std::string err;
                set_remote(true, err);
                if (!err.empty()) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: could not re-point Tailscale Serve at the new port: " << err;
                else BOOST_LOG_TRIVIAL(info) << "RemoteHub: re-pointed Tailscale Serve at 127.0.0.1:" << p;
            }
        });
    }
    return true;
}

// The control plane: 127.0.0.1 on whatever ephemeral port the OS hands out, written to hub.json
// so the slicer instances, the tray and the hub page can find it. It is never rebound, so the
// /relay/h264 URLs registered in go2rtc stay valid when phone access flips the main listener.
static std::shared_ptr<tcp::acceptor> private_acceptor(asio::io_context& ioc); // PrivateHub, the end of this file

bool HubServer::bind_admin()
{
    if (s_private_hub) {
        auto acceptor = private_acceptor(m_life.io());
        if (!acceptor) return false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_admin_acceptor = acceptor;
            m_admin_port     = (int) acceptor->local_endpoint().port();
        }
        m_life.spawn([this, acceptor]() { accept_loop(acceptor, true); });
        return true;
    }
    auto acceptor = std::make_shared<tcp::acceptor>(m_life.io());
    boost::system::error_code ec;
    acceptor->open(tcp::v4(), ec);
    if (ec) return false;
#ifdef _WIN32
    // Same reason as the main listener: an ephemeral port is still a port another process could
    // bind underneath us, and this one carries the control plane.
    acceptor->set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
#endif
    acceptor->bind(tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
    if (ec) { BOOST_LOG_TRIVIAL(error) << "RemoteHub: no loopback port for the control plane: " << ec.message(); return false; }
    acceptor->listen(32, ec);
    if (ec) return false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_admin_acceptor = acceptor;
        m_admin_port     = (int) acceptor->local_endpoint().port();
    }
    m_life.spawn([this, acceptor]() { accept_loop(acceptor, true); });
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: control plane on 127.0.0.1:" << m_admin_port;
    return true;
}

void HubServer::accept_loop(std::shared_ptr<tcp::acceptor> acceptor, bool admin)
{
    for (;;) {
        auto sock = std::make_unique<tcp::socket>(m_life.io());
        boost::system::error_code ec;
        acceptor->accept(*sock, ec);
        if (ec) break; // closed by a rebind or at shutdown
        tcp::socket* raw = sock.release();
        if (!m_life.spawn([this, raw, admin]() { serve(std::unique_ptr<tcp::socket>(raw), admin); })) {
            delete raw; // shutting down: never started, so still ours (this thread keeps the io_context alive)
            break;
        }
    }
}

void HubServer::start_go2rtc()
{
    const std::string exe = go2rtc_exe_path();
    if (!fs::exists(exe)) {
#ifdef _WIN32
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: missing " << exe;
#else
        // Not a fault on macOS / Linux: the package may not bundle go2rtc and the machine may not
        // have one. Camera video then goes through the hub's relayed stream only.
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: no go2rtc found (expected " << exe << ", /opt/homebrew/bin, /usr/local/bin, /usr/bin or PATH); camera video stays on the relayed stream";
#endif
        return;
    }
#ifndef _WIN32
    // A hub that was killed outright leaves its go2rtc running (Windows has the kill-on-close job for
    // that), holding the WebRTC port. go2rtc.pid names it; it is stopped only if that pid's
    // executable really is this go2rtc (never a recycled pid) - and waited for, so the port pick
    // below sees 8555 free again instead of drifting to 8556.
    {
        const std::string pid_file = (fs::path(hub_dir()) / "go2rtc.pid").string();
        const long        stale    = std::atol(HubPlatform::read_file_posix(pid_file, 64).c_str());
        boost::system::error_code cec;
        const fs::path            real_exe    = fs::canonical(fs::path(exe), cec); // the image path the OS reports is the real one
        const std::string         stale_image = stale > 1 ? HubPlatform::process_image_path_posix(stale) : std::string();
        if (stale > 1 && stale != current_pid() && !cec && !stale_image.empty() && stale_image == real_exe.string()) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: stopping a go2rtc (pid " << stale << ") left by an earlier hub";
            ::kill((pid_t) stale, SIGTERM);
            for (int waited = 0; waited < 2000 && pid_alive(stale); waited += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            if (pid_alive(stale)) {
                ::kill((pid_t) stale, SIGKILL);
                for (int waited = 0; waited < 500 && pid_alive(stale); waited += 50) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        }
        boost::system::error_code ig;
        fs::remove(pid_file, ig);
    }
#endif
    // A random loopback port and per-run credentials: nothing on this PC reaches go2rtc's API
    // except through the hub. local_auth makes go2rtc check them for loopback peers too, and
    // allow_paths leaves only the three routes the hub uses registered (go2rtc 1.9.14 then also
    // drops its built-in player pages, which the hub serves itself), so even a leaked credential
    // cannot reach /api/config, /api/restart or /api/exit. An orphan go2rtc cannot exist: it is
    // in a kill-on-close job object.
    const int port = free_loopback_port();
    if (port == 0) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: no free loopback port for go2rtc";
        return;
    }
    m_go2rtc_user = random_hex(8);
    m_go2rtc_pass = random_hex(16);
    m_go2rtc_auth = basic_auth(m_go2rtc_user, m_go2rtc_pass);
    // WebRTC media goes straight from go2rtc to the phone (Phase 2). The signalling still rides
    // the hub's /api/ws tunnel - go2rtc 1.9.14 answers webrtc/offer on the WebSocket, so
    // allow_paths does not need go2rtc's /api/webrtc (WHEP) route and stays as it is. The public
    // STUN server only matters off the tailnet: it lets go2rtc learn its own public address so a
    // phone on mobile data can try a direct path. On the tailnet and on the LAN the host
    // candidates (100.x, 192.168.x/10.x) are what actually connect.
    const int webrtc_port = free_webrtc_port();
    if (webrtc_port == 0) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: no free WebRTC port; video stays on MSE";
    const std::string cfg_path = (fs::path(hub_dir()) / "go2rtc.yaml").string();
    {
        boost::nowide::ofstream cfg(cfg_path);
        cfg << "api:\n  listen: \"127.0.0.1:" << port << "\"\n"
            << "  username: \"" << m_go2rtc_user << "\"\n  password: \"" << m_go2rtc_pass << "\"\n"
            << "  local_auth: true\n"
            << "  allow_paths: [\"/api/ws\", \"/api/streams\", \"/api/onvif\"]\n";
        // RTSP. This listener used to be off unconditionally, and it has to stay off when we have
        // no ffmpeg - nothing the hub does needs it and an open RTSP port is surface we do not
        // want. But go2rtc's `ffmpeg:` sources are **piped back through go2rtc's own RTSP
        // listener**: with `rtsp: listen: ""` every variant fails at the moment a viewer opens it
        // with `streams: exec: rtsp module disabled`, which reaches the phone as a black tile.
        // (Found exactly that way while gating this branch - the config looked right and the
        // variants registered fine; only requesting one showed it.)
        //
        // So: a loopback-only port, and only when there is an ffmpeg to need it. 127.0.0.1 means
        // it is not reachable from the LAN or the tailnet, and it is a random free port rather
        // than 8554 so two hubs on one PC cannot collide.
        const bool want_ffmpeg = !ffmpeg_path().empty();
        int rtsp_port = want_ffmpeg ? free_loopback_port() : 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_rtsp_port = rtsp_port; // the mosaic reads go2rtc streams from here
        }
        if (want_ffmpeg && rtsp_port == 0)
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: no free loopback port for go2rtc's RTSP; quality variants will not start";
        if (rtsp_port > 0) cfg << "rtsp:\n  listen: \"127.0.0.1:" << rtsp_port << "\"\n";
        else               cfg << "rtsp:\n  listen: \"\"\n";
        // WebRTC media (Phase 2). Everything else the hub runs is loopback-only; this is the one
        // port that has to be reachable from the phone, because the media goes straight from
        // go2rtc to the phone rather than through the hub. The earlier note here said "no WebRTC
        // listener, deliberately" - that was true while nothing opened the port or asked the
        // firewall about it. Both now exist (free_webrtc_port() above, firewall_query()), so the
        // listener goes on and the page decides per tile whether to use it. What has not changed:
        // Tailscale Serve is an HTTPS reverse proxy and cannot forward UDP, so a phone arriving
        // through a Serve origin still cannot use WebRTC - stream_center.html detects that origin
        // and stays on MSE (see docs/superpowers/specs/2026-09-12-webrtc-video.md). The public
        // STUN server only matters off the tailnet; on the tailnet and the LAN the host
        // candidates (100.x, 192.168.x/10.x) are what actually connect.
        if (webrtc_port > 0)
            cfg << "webrtc:\n  listen: \":" << webrtc_port << "\"\n"
                << "  ice_servers:\n    - urls: [\"stun:stun.cloudflare.com:3478\"]\n";
        else
            cfg << "webrtc:\n  listen: \"\"\n";
        cfg << "srtp:\n  listen: \"\"\n";
        // ffmpeg for the Quality variants. Two things have to be said explicitly.
        //
        // `bin:` - go2rtc otherwise looks for "ffmpeg" on PATH, and the whole point of bundling
        // one is not to depend on what happens to be installed on the user's PC. An ffmpeg on
        // PATH could also be any build at all, including one whose flags differ; naming our own
        // exe makes the template below a statement about a known binary.
        //
        // `h264:` - go2rtc's built-in template is libx264, which the bundled LGPL build does not
        // have (see ffmpeg_h264_template()). Without this override every variant would die at
        // startup with "Unknown encoder 'libx264'" and the tile would go black.
        const std::string ff = ffmpeg_path();
        if (!ff.empty()) {
            std::string ffy = ff;
            for (auto& c : ffy) if (c == '\\') c = '/'; // YAML-safe, and ffmpeg accepts forward slashes
            cfg << "ffmpeg:\n  bin: \"" << ffy << "\"\n";
            const std::string h264_tmpl = ffmpeg_h264_template_for_config();
            if (!h264_tmpl.empty()) cfg << "  h264: \"" << h264_tmpl << "\"\n";
        }
    }
#ifdef _WIN32
    if (!m_job) {
        HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE; // go2rtc dies with the hub
            ::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
            m_job = job;
        }
    }
    m_go2rtc_pid = spawn_process({ exe, "-config", cfg_path }, {}, true, m_job);
#else
    // macOS / Linux: a child we own (fork + exec, no shell), stopped and reaped by shutdown() and
    // loop(). A leftover from an earlier hub was already stopped at the top of this function.
    const std::string pid_file = (fs::path(hub_dir()) / "go2rtc.pid").string();
    const std::string log_path = (fs::path(hub_dir()) / "go2rtc.log").string();
    {
        boost::system::error_code ig;
        fs::remove(log_path, ig); // one run's output, not an ever-growing file
    }
    m_go2rtc_pid = HubPlatform::spawn_child_posix({ exe, "-config", cfg_path }, log_path);
    if (m_go2rtc_pid > 0) {
        boost::nowide::ofstream pf(pid_file, std::ios::trunc);
        pf << m_go2rtc_pid << "\n";
        // go2rtc leads its own process group (with any ffmpeg it starts): the group a forced exit
        // (a second signal, or the shutdown deadline) kills before the process goes.
        HubQuit::set_forced_exit_group(m_go2rtc_pid);
    }
#endif
    if (m_go2rtc_pid <= 0) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: failed to start go2rtc";
        return;
    }
    m_go2rtc_port = port;
    m_webrtc_port = webrtc_port;
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: go2rtc pid " << m_go2rtc_pid << " on 127.0.0.1:" << port
                            << " (credential-only), WebRTC media on " << (webrtc_port ? std::to_string(webrtc_port) : std::string("off"));
    {
        const std::string ff = ffmpeg_path();
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: quality variants "
                                << (ff.empty() ? "off (no ffmpeg found; MJPEG fps knob only)"
                                               : "on via " + ff);
    }
    if (webrtc_port > 0) firewall_state(true); // one firewall read on a detached thread; result cached
}

// macOS / Linux: collect go2rtc if it has ended (crashed, or killed from outside) so it does not
// sit as a zombie, and forget its pid so shutdown() never signals a number the OS has since reused.
void HubServer::reap_go2rtc()
{
#ifndef _WIN32
    long pid;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pid = m_go2rtc_pid;
    }
    if (pid <= 0) return;
    int code = 0;
    if (!HubPlatform::reap_child_posix(pid, &code)) return;
    BOOST_LOG_TRIVIAL(warning) << "RemoteHub: go2rtc (pid " << pid << ") ended with status " << code << "; camera video through the hub is off until the hub restarts";
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_go2rtc_pid == pid) {
        m_go2rtc_pid = 0;
        HubQuit::set_forced_exit_group(0); // reaped, so its pid may be reused
    }
#endif
}

// Cached; a refresh runs the firewall query on a detached thread and never blocks a
// request, so the hub page's 3 s poll always gets the last answer straight away.
FirewallState HubServer::firewall_state(bool refresh)
{
    int port = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        port = m_webrtc_port;
        // Re-checked every few minutes so the hub page notices by itself once the user has
        // allowed go2rtc in the firewall (or removed the rule again).
        if (!refresh && m_fw.checked_at && (long long) std::time(nullptr) - m_fw.checked_at < FIREWALL_CACHE_S) return m_fw;
    }
    if (port > 0 && !m_fw_busy.exchange(true)) {
        const bool started = m_life.spawn([this, port]() {
            FirewallState fw = firewall_query_go2rtc(go2rtc_exe_path(), port);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_fw = fw;
            }
            if (fw.state != "allowed")
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: " << FIREWALL_NAME << " for " << GO2RTC_LABEL << ": " << fw.state << " (" << fw.note
                                         << (fw.command.empty() ? "" : " " + fw.command) << ")";
            m_fw_busy = false;
        });
        if (!started) m_fw_busy = false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_fw;
}

// Same idea as firewall_state() above, but for the LAN listener itself: does Windows Firewall let
// a phone reach this PC's own port, not just go2rtc's WebRTC one? Checked only while phone access
// is actually on and bound to a LAN address - point is moot on loopback-only or before the first
// bind. current_exe() rather than go2rtc_exe_path(): the phone talks to this process directly.
FirewallState HubServer::lan_firewall_state(bool refresh)
{
    bool on = false;
    int  port = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        on   = m_phone && m_lan && m_port > 0;
        port = m_port;
        if (!refresh && m_lan_fw.checked_at && (long long) std::time(nullptr) - m_lan_fw.checked_at < FIREWALL_CACHE_S) return m_lan_fw;
    }
    if (on && !m_lan_fw_busy.exchange(true)) {
        const bool started = m_life.spawn([this, port]() {
            const std::string exe = current_exe();
            FirewallState      fw = firewall_query(exe, HUB_PORT, "EdgeSlicer.exe",
                "netsh advfirewall firewall add rule name=\"EdgeSlicer\" dir=in action=allow program=\"" + exe +
                "\" protocol=TCP localport=" + std::to_string(HUB_PORT) + "-" + std::to_string(HUB_PORT + 19) +
                " profile=private,domain", HUB_PORT + 19);
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_lan_fw = fw;
            }
            if (fw.state != "allowed")
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: " << FIREWALL_NAME << " for the phone/LAN port " << port << ": " << fw.state << " (" << fw.note
                                         << (fw.command.empty() ? "" : " " + fw.command) << ")";
            m_lan_fw_busy = false;
        });
        if (!started) m_lan_fw_busy = false;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_lan_fw;
}

// Bring go2rtc's streams in line with the Stream-tab list. Called on start-up and on every
// /hub/state post (every Stream-tab save, from any window), so it has to be a no-op for cameras
// that did not change: go2rtc 1.9.14 turns a PUT of an existing name into a fresh stream object,
// and the next viewer then opens a SECOND connection to the camera while the phone's is still
// running - two RTSP sessions on a Bambu printer that allows very few (tests/plan_own_camera_view.md
// finding 4). The work itself is Testing::plan_stream_sync(); this only schedules it.
//
// One worker at a time, on the hub's own lifetime: saves that arrive while it runs set the dirty
// flag and are folded into one more pass, so two quick saves can never race each other into a
// double PUT of the same name.
void HubServer::register_streams()
{
    m_streams_dirty = true;
    if (m_streams_worker.exchange(true)) return; // the running worker picks it up
    const bool started = m_life.spawn([this]() {
        for (;;) {
            while (m_streams_dirty.exchange(false) && !m_life.stopping()) sync_streams_once();
            m_streams_worker = false;
            // A save that landed between the last pass and the flag going down: take it, unless
            // another worker already has.
            if (!m_streams_dirty.load() || m_streams_worker.exchange(true)) return;
        }
    });
    if (!started) m_streams_worker = false;
}

// The name -> source map register_streams() wants go2rtc to have, from the saved Stream-tab state.
// Names are the ones the phone app, the Stream tab and the own live view (#448) already use:
// rname (stream_center.html's 's' + hashStr(src)) for go2rtc cameras, u1_<id> for a U1 through
// /relay/h264, and <name>_<q> for the quality variants.
std::map<std::string, std::string> HubServer::desired_streams()
{
    std::string state, secret;
    int         port = 0;
    std::map<std::string, std::string> own;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state  = state_with_derived_locked();
        secret = m_secret;
        port   = m_admin_port; // /relay/h264 lives on the control plane, never on the tunnelled listener
        own    = m_own_streams;
    }
    std::map<std::string, std::string> want;
    // The TV wall's mosaic: one fixed stream, fed by /relay/mosaic on the control plane like the
    // U1 relay. go2rtc pulls it only while somebody watches, so the ffmpeg behind it runs only then.
    if (port > 0 && !ffmpeg_path().empty())
        want[HubMosaic::STREAM_NAME] = "http://127.0.0.1:" + std::to_string(port) + "/relay/mosaic?lt=" + secret;
    if (state.empty()) return Testing::merge_desired_streams(want, own);
    try {
        json j = json::parse(state);
        for (const auto& h : j.value("hosts", json::array())) {
            std::string name = h.value("rname", ""), src = h.value("rsrc", "");
            if (!u1_h264_url(h).empty() && port > 0) {
                // The U1 raw stream, fetched by go2rtc from this hub (SPS-first), never from the
                // printer directly. Port and secret are fixed for this hub run - and so for this
                // go2rtc, which lives exactly as long - so the source is stable across saves.
                name = u1_stream_name(h.value("id", ""));
                src  = "http://127.0.0.1:" + std::to_string(port) + "/relay/h264?id=" + encode_component(h.value("id", "")) + "&lt=" + secret;
            }
            if (name.empty() || src.empty()) continue;
            want[name] = src;
            // Quality variants beside the source stream, when an ffmpeg exists to make them (see
            // quality_variants()). Each is a re-encode of the stream registered above, not a second
            // connection to the printer, so the camera still sees one consumer. Started lazily by
            // go2rtc - the ffmpeg process only runs while a viewer has the variant open.
            for (const std::string& q : quality_variants()) want[name + "_" + q] = variant_src(name, q);
        }
    } catch (...) {}
    // P1/A1 (rkind "p1") cameras are not go2rtc streams here: the phone plays them through
    // /r/<token>/bambu (BambuCamRelay) directly, so there is nothing to register for them.
    // The Device tab's live view cameras (s<hash> RTSPS, b<hash> P1/A1 MJPEG) are wanted too, so a
    // Stream-tab save never deletes or replaces one that is playing.
    return Testing::merge_desired_streams(want, own);
}

void HubServer::sync_streams_once()
{
    std::string base;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        base = go2rtc_base_locked();
    }
    if (base.empty()) return;
    const std::map<std::string, std::string> want = desired_streams();

    // go2rtc's own list. It answers its API within a second or two of starting; until then keep
    // asking (this is the start-up registration), and give up quietly if it never does - the next
    // save tries again, and nothing was sent that could double a connection.
    std::map<std::string, Testing::Go2rtcLiveStream> live;
    bool have_live = false;
    for (int attempt = 0; attempt < 12 && !have_live; ++attempt) {
        if (attempt > 0 && !sleep_unless_stopping(1500)) return;
        std::string body;
        bool        ok = false;
        Http::get(base + "/api/streams")
            .timeout_connect(2).timeout_max(5)
            .on_complete([&](std::string b, unsigned) { body = std::move(b); ok = true; })
            .on_error([](std::string, std::string, unsigned) {})
            .perform_sync();
        have_live = ok && Testing::parse_go2rtc_streams(body, live);
    }
    if (!have_live) {
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: go2rtc did not list its streams; camera registration waits for the next Stream-tab save";
        return;
    }

    const Testing::StreamSyncPlan plan = Testing::plan_stream_sync(want, m_registered_streams, &live);
    if (plan.add.empty() && plan.replace.empty() && plan.remove.empty() && plan.adopt.empty()) return; // the common case: a save that changed no camera

    for (const auto& a : plan.adopt) m_registered_streams[a.first] = a.second;

    // Names whose viewers are moved off an old stream object once the new one is in place.
    std::set<std::string> kick;
    auto del = [&base](const std::string& name) {
        unsigned status = 0;
        Http::del(base + "/api/streams?src=" + encode_component(name))
            .timeout_connect(2).timeout_max(5)
            .on_complete([&status](std::string, unsigned s) { status = s ? s : 200; })
            .on_error([&status](std::string, std::string, unsigned s) { status = s; })
            .perform_sync();
        return status == 200 || status == 404; // 404: go2rtc no longer has it, which is the goal
    };
    for (const std::string& name : plan.remove) {
        if (del(name)) m_registered_streams.erase(name);
        kick.insert(name);
    }

    // PUTs (new and replaced), retried together in rounds. A freshly started go2rtc answers its
    // API before it will accept an *exec* source: for the first ~5 s a PUT of an `ffmpeg:` stream
    // comes back `400 streams: source not supported`, while `rtsp:`/`http:` is taken at once.
    // Twelve rounds at 1.5 s cover ~18 s, past that window. A 400 lands in on_error, not
    // on_complete, so it is retried; a PUT that never succeeds is not recorded as registered, so
    // the next save tries it again.
    std::vector<std::pair<std::string, std::string>> pending = plan.add;
    for (const auto& r : plan.replace) {
        // DELETE first: a PUT over an existing name leaves the old object (and its upstream
        // connection) running for whoever is on it - exactly the doubled connection this avoids.
        del(r.first);
        m_registered_streams.erase(r.first);
        kick.insert(r.first);
        pending.push_back(r);
    }
    for (int round = 0; round < 12 && !pending.empty(); ++round) {
        if (round > 0 && !sleep_unless_stopping(1500)) return;
        if (m_streams_dirty.load()) break; // a newer save: start over from it rather than finish this one
        std::vector<std::pair<std::string, std::string>> failed;
        for (const auto& p : pending) {
            // Http::put() is a file-upload PUT (its read callback dereferences the missing file
            // and crashes); put2() is a plain PUT with no body, which is what go2rtc wants.
            bool ok = false;
            Http::put2(base + "/api/streams?name=" + p.first + "&src=" + percent_encode(p.second))
                .timeout_connect(2).timeout_max(5)
                .on_complete([&ok](std::string, unsigned) { ok = true; })
                .on_error([](std::string, std::string, unsigned) {})
                .perform_sync();
            if (ok) m_registered_streams[p.first] = p.second;
            else failed.push_back(p);
        }
        pending.swap(failed);
    }
    if (!pending.empty() && !m_streams_dirty.load())
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: go2rtc refused " << pending.size() << " camera stream(s) ("
                                   // a prefix only: a derived U1's name carries the printer's id (its serial)
                                   << pending.front().first.substr(0, std::min<size_t>(pending.front().first.size(), 6))
                                   << (pending.front().first.size() > 6 || pending.size() > 1 ? "..." : "")
                                   << "); a quality variant falls back to the source stream";

    // End the hub's viewer tunnels (/api/ws) on the replaced and removed streams. That is what
    // makes go2rtc close the old producer - and the old connection to the camera - instead of
    // keeping it for as long as a phone stays on the page. The players reconnect by themselves
    // and land on the new stream. Never logs a source: they carry access codes.
    int ended = 0;
    if (!kick.empty())
        ended = m_life.shut_tagged([&kick](const std::string& tag) {
            return tag.compare(0, sizeof(GO2RTC_VIEWER_TAG) - 1, GO2RTC_VIEWER_TAG) == 0 && kick.count(tag.substr(sizeof(GO2RTC_VIEWER_TAG) - 1)) > 0;
        });
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: camera streams: " << plan.add.size() << " added, " << plan.replace.size() << " replaced, "
                            << plan.remove.size() << " removed, " << plan.adopt.size() << " already in go2rtc; "
                            << (want.size() - plan.add.size() - plan.replace.size() - plan.adopt.size()) << " unchanged left alone"
                            << (ended ? ", " + std::to_string(ended) + " viewer tunnel(s) on replaced/removed streams ended" : std::string());
}

// Sleep in short slices so a hub that is shutting down does not wait out a retry delay. False
// when the hub is stopping.
bool HubServer::sleep_unless_stopping(int ms)
{
    for (int waited = 0; waited < ms; waited += 100) {
        if (m_life.stopping()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return !m_life.stopping();
}

std::string HubServer::go2rtc_base_locked() const
{
    if (m_go2rtc_port == 0) return "";
    return "http://" + m_go2rtc_user + ":" + m_go2rtc_pass + "@127.0.0.1:" + std::to_string(m_go2rtc_port);
}

// ONVIF WS-Discovery, run by go2rtc for the PC's Stream tab (through /hub/onvif). go2rtc answers
// 404 "no sources" when nothing is found; that is passed through as it is.
std::pair<int, std::string> HubServer::onvif_discover()
{
    std::string base;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        base = go2rtc_base_locked();
    }
    if (base.empty()) return { 503, json_error("stream relay is not running") };
    int         status = 0;
    std::string body;
    Http::get(base + "/api/onvif")
        .timeout_connect(2).timeout_max(15)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? err : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

// "New Bambu LiveView": the Device tab's camera panel asks for a go2rtc stream for one Bambu
// camera. The Stream tab's list (m_state, streams.json) is not touched, so the phone's wall and the
// hub page stay exactly as they were.
//
// The stream goes through the same sync as the Stream tab's cameras (register_streams ->
// plan_stream_sync), never a PUT of its own: the camera is added to m_own_streams, which
// desired_streams() merges into what the sync wants. So a camera the Stream tab / phone already has
// under the same s<hash> name is "unchanged" - nothing is sent and its viewers stay on their one
// printer connection (a re-PUT would make go2rtc open a second one: tests/plan_own_camera_view.md
// finding 4) - and a later Stream-tab save that drops that camera does not delete the stream the
// Device tab is playing.
std::pair<int, std::string> HubServer::register_own_camera(const std::string& kind, const std::string& ip, const std::string& code)
{
    std::string base;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        base = go2rtc_base_locked();
    }
    if (base.empty()) return { 503, json_error("the stream relay (go2rtc) is not running; see hub.log") };
    const int relay = kind == "local" ? BambuCamRelay::get().port() : 0;
    if (kind == "local" && relay == 0) return { 503, json_error("the Bambu camera relay is not running") };
    const Testing::OwnCameraStream s = Testing::own_camera_stream(kind, ip, code, relay);
    if (s.name.empty()) return { 400, json_error("unsupported camera type, address or access code") };

    auto in_go2rtc = [&base, &s]() {
        bool yes = false;
        Http::get(base + "/api/streams?src=" + s.name)
            .timeout_connect(2).timeout_max(5)
            .on_complete([&yes](std::string, unsigned status) { yes = status == 200; })
            .on_error([](std::string, std::string, unsigned) {})
            .perform_sync();
        return yes;
    };
    const bool existed = in_go2rtc();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_own_streams[s.name] = s.src;
    }
    register_streams(); // the sync worker: unchanged -> nothing sent; missing -> PUT once
    bool ok = existed;
    // Wait for the worker to have it in go2rtc (a cold go2rtc can take several seconds, and the
    // worker retries a refused PUT in rounds). The client waits up to 20 s for this answer.
    for (int waited = 0; !ok && waited < 15000 && !m_life.stopping(); waited += 250) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        ok = in_go2rtc();
    }
    // Never log the source: it carries the access code.
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: own live view stream " << s.name << " (" << kind << ", " << s.mode << ") "
                            << (existed ? "already registered, reused" : ok ? "registered" : "could not be registered");
    if (!ok) return { 502, json_error("go2rtc did not take the camera stream") };
    json j;
    j["name"]   = s.name;
    j["mode"]   = s.mode;
    j["reused"] = existed;
    return { 200, j.dump() };
}

// The phone only sees ids, aliases, the source kind, go2rtc stream names and direct
// printer-page URLs. Addresses, access codes and camera credentials stay here.
std::string HubServer::state_for_phone()
{
    const FirewallState fw = firewall_state(false); // takes m_mutex itself
    std::string state;
    int         webrtc_port = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state       = state_with_derived_locked();
        webrtc_port = m_webrtc_port;
    }
    json out;
    out["hosts"]  = json::array();
    out["active"] = json::array();
    // Whether the phone should try WebRTC at all, and - when the PC's firewall would very likely
    // block it - one sentence the viewer can act on. The player falls back to MSE either way.
    out["webrtc"]     = webrtc_port > 0;
    out["video_note"] = (webrtc_port > 0 && fw.state != "allowed") ? fw.note : "";
    // Quality: which downscaled variants the hub was able to register. Empty means "source only",
    // and the page then shows Quality as High-only rather than offering settings that do nothing.
    // See ffmpeg_path(): transcoded variants need an ffmpeg we do not bundle. The Bambu MJPEG
    // relay's frame-drop knob needs no encoder, so it is reported separately and is always on.
    out["quality"]      = json::array();
    for (const std::string& q : quality_variants()) out["quality"].push_back(q);
    out["quality_mjpeg"] = true; // ?fps= on the Bambu relay, decoder-free
    out["mosaic"]        = !ffmpeg_path().empty(); // /r/<token>/mosaic (the TV wall), needs the bundled ffmpeg
    try {
        json j = json::parse(state);
        // Stream-tab cameras and the derived ones, each reduced to ids, kinds and stream names
        // (Testing::phone_host_json - the same shape POST .../printers/<id>/camera answers with).
        for (const auto& h : j.value("hosts", json::array()))
            out["hosts"].push_back(json::parse(Testing::phone_host_json(h.dump(), quality_variants())));
        out["active"] = j.value("active", json::array());
    } catch (...) {}
    // The phone's own "where am I, and where else could I be" - the Connection control in the page
    // header reads these. A visitor here already holds the token (and, through Tailscale Serve, an
    // allow-listed tailnet login), so the PC's LAN address tells them nothing they could not have
    // learned by looking at the link they used.
    const PhoneLinks links = phone_links();
    out["lan_url"]    = links.lan;
    out["remote_url"] = links.remote;
    out["relay_url"]  = links.relay; // always "" in phase 0; the control ignores an empty origin
    out["ips"]        = links.ips;
    // Added for the native app (phase 3 follow-ups 2 and 6), and additive on purpose: every field
    // the page already reads is untouched.
    //   printers      the last-known status of every printer, each row with age_s / stale /
    //                 instance - so the Devices screen works with no slicer window open;
    //   hub_instance  this hub's identity, the same value /events and /summary carry.
    out["printers"]     = printers_json();
    out["hub_instance"] = hub_instance();
    return out.dump();
}

bool HubServer::lookup_host(const std::string& id, std::string& ip, std::string& code)
{
    std::string state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state = state_with_derived_locked();
    }
    try {
        json j = json::parse(state);
        for (const auto& h : j.value("hosts", json::array()))
            if (h.value("id", "") == id) {
                ip   = h.value("ip", "");
                code = h.value("code", "");
                if (h.value("derived", false)) touch_derived(id); // somebody is about to watch it
                return !ip.empty();
            }
    } catch (...) {}
    return false;
}

std::string HubServer::derived_id_for_stream(const std::string& src)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const auto& kv : m_derived) {
        const std::string name = Testing::derived_stream_name(kv.second);
        if (name.empty() || src.compare(0, name.size(), name) != 0) continue;
        if (src.size() == name.size() || src[name.size()] == '_') return kv.first;
    }
    return {};
}

void HubServer::touch_derived(const std::string& id)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_derived.find(id);
    if (it != m_derived.end()) it->second.last_used = (long long) now_millis();
}

// D3: a Bambu printer's saved LAN access code, read from the slicer's settings file
// (<datadir>/EdgeSlicer.conf) - read-only, no AppConfig object, no lock, nothing written. The hub
// never logs it and keeps it only in m_derived. Opened with full sharing, so a slicer saving
// (write a temp file, rename over this one) is never blocked by the hub, and tried twice: a read
// that lands mid-replace answers readable false, and the route answers settings_unreadable (503,
// never cached) - try again.
static bool read_whole_file_shared(const std::string& path, std::string& out)
{
    out.clear();
#ifdef _WIN32
    const std::wstring wpath = boost::nowide::widen(path);
    HANDLE h = ::CreateFileW(wpath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    char buf[64 * 1024];
    for (;;) {
        DWORD got = 0;
        if (!::ReadFile(h, buf, sizeof(buf), &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        out.append(buf, got);
        if (out.size() > 64u * 1024 * 1024) { ok = false; break; } // not a settings file
    }
    ::CloseHandle(h);
    return ok;
#else
    boost::nowide::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
#endif
}

static Testing::SavedAccessCode read_saved_access_code(const std::string& serial)
{
    const std::string path = (fs::path(data_dir()) / (SLIC3R_APP_KEY ".conf")).string();
    Testing::SavedAccessCode res;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(150));
        std::string text;
        if (!read_whole_file_shared(path, text)) continue;
        res = Testing::saved_access_code(text, serial);
        if (res.readable) break;
    }
    return res;
}

// Ask a Moonraker print host or a FlashForge printer for its camera (derived cameras, PR 4): one
// short request to the address the slicer saved for the device, with the device's saved Moonraker
// API key (X-Api-Key) or FlashForge serial + check code - read from <datadir>/hub/
// print_host_devices.json here, hub-side, never put on a row, in an answer or in a log line. No
// answer at all (or a server error): printer_unreachable (503, never cached, a derived camera stays).
static Testing::CameraPlan probe_print_host_camera(const std::string& printer_id, const Testing::CameraProbeTarget& t,
                                                   const std::vector<Testing::Ipv4Subnet>& own)
{
    Testing::CameraPlan plan;
    PrintHostDevices::Device dev;
    bool                     have_dev = false;
    try {
        for (const auto& kv : PrintHostDevices::all_devices())
            for (const PrintHostDevices::Device& d : kv.second)
                if (!have_dev && "ph:" + d.id == printer_id) { dev = d; have_dev = true; }
    } catch (...) {}
    std::string body;
    unsigned    status   = 0;
    bool        answered = false;
    auto        done     = [&](std::string b, unsigned s) { body = std::move(b); status = s; answered = true; };
    auto        failed   = [&](std::string, std::string, unsigned s) { status = s; answered = s != 0; };
    if (t.family == "moonraker") {
        auto http = Http::get(t.api_base + "/server/webcams/list");
        http.tls_policy(Http::TlsPolicy::PrintHost).timeout_connect(3).timeout_max(5).size_limit(256 * 1024);
        if (have_dev && dev.auth_type != "user" && !dev.apikey.empty()) http.header("X-Api-Key", dev.apikey);
        http.on_complete(done).on_error(failed).perform_sync();
    } else if (t.family == "flashforge") {
        const std::string req = json{ { "serialNumber", have_dev ? dev.serial : std::string() },
                                      { "checkCode", have_dev ? dev.apikey : std::string() } }.dump();
        auto http = Http::post(t.api_base + "/detail");
        http.timeout_connect(3).timeout_max(6).size_limit(256 * 1024).header("Content-Type", "application/json").set_post_body(req);
        http.on_complete(done).on_error(failed).perform_sync();
    }
    if (answered && status >= 200 && status < 300)
        return t.family == "moonraker" ? Testing::moonraker_webcam_plan(body, t.web_base, t.host, own)
                                       : Testing::flashforge_camera_plan(body, t.host, own);
    if (answered && status >= 400 && status < 500) {
        plan.code    = "no_camera";
        plan.message = t.family == "flashforge"
                           ? "The FlashForge printer refused the PC's request for its camera. Check the serial number and check code saved for it in EdgeSlicer."
                       : status == 401 || status == 403
                           ? "The printer refused the PC's request for its webcam list. Check the API key saved for it in EdgeSlicer."
                           : "This print host has no Moonraker webcam list (an OctoPrint server, or an older Moonraker).";
        return plan;
    }
    plan.code    = "printer_unreachable";
    plan.message = "The PC could not reach this printer to ask for its camera. Try again when the printer is on.";
    return plan;
}

// POST /r/<token>/printers/<id>/camera (see handle_phone). {status, JSON body}:
//   200 {ok, camera, derived, ready, host}  host is the /state host shape (Testing::phone_host_json);
//       derived false: a Stream-tab camera already watches the printer, nothing was added;
//       ready false: go2rtc has not taken the U1 stream yet - play it a moment later.
//   404/409/503 {error, code}  code no_printer | not_configured | no_camera | no_lan_address |
//                              needs_slicer | lan_liveview_off | no_access_code | relay_down |
//                              settings_unreadable (503: the settings file could not be read; retry)
//   429 {error, code: rate_limited, retry_after}  (6 new cameras a minute; 1 ask per printer at a time)
// A setting refusal (lan_liveview_off, no_access_code, no_camera) is answered from a 30 s cache
// (DERIVE_FAILURE_TTL_MS), forgotten when the printer's row changes its camera inputs.
// Opens no connection to the printer: go2rtc and the MJPEG relays connect only while somebody watches.
std::pair<int, std::string> HubServer::phone_derive_camera(const std::string& printer_id)
{
    auto refuse = [&printer_id](int status, const std::string& code, const std::string& message) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: camera for printer " << log_id(printer_id) << " refused: " << code;
        Testing::DeriveResult r;
        r.status  = status;
        r.code    = code;
        r.message = message;
        return std::make_pair(status, Testing::derive_refusal_json(r));
    };
    const long long now = (long long) now_millis();
    // One ask per printer at a time (a Bambu ask reads the settings file, a go2rtc camera waits for
    // the stream), and a refused printer is answered from the failure cache for 30 s.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        Testing::DeriveResult cached;
        if (m_derive_failures.get(printer_id, now, cached)) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: camera for printer " << log_id(printer_id) << " refused (cached): " << cached.code;
            return std::make_pair(cached.status, Testing::derive_refusal_json(cached));
        }
        if (!m_derive_inflight.begin(printer_id))
            return std::make_pair(429, json{ { "error", "This printer's camera is already being set up; try again in a moment." },
                                             { "code", "rate_limited" }, { "retry_after", 1 } }.dump());
    }
    struct InFlightEnd
    {
        HubServer&         hub;
        const std::string& id;
        ~InFlightEnd()
        {
            std::lock_guard<std::mutex> lock(hub.m_mutex);
            hub.m_derive_inflight.end(id);
        }
    } in_flight_end{ *this, printer_id };
    std::string row;
    for (const json& r : printers_json()) // takes m_mutex itself
        if (r.is_object() && r.value("id", std::string()) == printer_id) { row = r.dump(); break; }
    std::string     tab_state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tab_state = m_state;
    }
    // The camera, from the hub's own row. A Bambu camera's access code (D3) is not read here: it is
    // the very last step, after the relay and rate checks below.
    Testing::DeriveResult res = Testing::derive_camera(printer_id, row, tab_state, now, nullptr, host_ipv4_subnets());
    // A refusal: remembered for 30 s when it is a setting (Testing::DeriveFailureCache::cacheable),
    // and a camera derived for the printer earlier goes - it can no longer play as it was (LAN
    // Liveview switched off, the code removed), or the hub has no row for the printer at all. One
    // that is only missing from the configured list keeps it through the sweep's grace
    // (sweep_derived), so a poll round that missed a window does not cut a viewer off.
    auto refused = [&](const Testing::DeriveResult& r) {
        bool dropped = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_derive_failures.put(printer_id, r, now, DERIVE_FAILURE_TTL_MS, MAX_CACHED_PRINTERS);
            if (r.code == "no_printer" || Testing::DeriveFailureCache::cacheable(r.code)) dropped = m_derived.erase(printer_id) > 0;
        }
        if (dropped) register_streams();
        return refuse(r.status, r.code, r.message);
    };
    if (!res.code.empty()) return refused(res);
    auto answer = [this](const std::string& cam_id, bool derived, bool ready) {
        json host = json::object();
        try {
            const json st = json::parse(state_with_derived());
            for (const auto& h : st.value("hosts", json::array()))
                if (h.value("id", std::string()) == cam_id) { host = json::parse(Testing::phone_host_json(h.dump(), quality_variants())); break; }
        } catch (...) {}
        return std::make_pair(200, json{ { "ok", true }, { "camera", cam_id }, { "derived", derived }, { "ready", ready }, { "host", host } }.dump());
    };
    if (!res.existing.empty()) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: camera for printer " << log_id(printer_id) << ": the Stream tab already has one";
        return answer(res.existing, false, true);
    }
    // A print host asked again for the camera it already has (PR 4): that camera, without asking
    // the printer again - so a repeat ask (free of the rate limit) never contacts the printer.
    if (res.needs_probe) {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_derived.find(printer_id);
        if (it != m_derived.end() && it->second.kind == res.cam.kind && it->second.probed_from == res.probe.api_base) {
            const std::string alias = res.cam.alias;
            res.cam             = it->second;
            res.cam.alias       = alias;
            res.cam.last_used   = now;
            res.needs_probe     = false;
        }
    }
    std::string base;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        base = go2rtc_base_locked();
    }
    // The relay this camera plays through must be running, or the app would get a camera that
    // can never show a picture.
    std::string stream = Testing::derived_stream_name(res.cam); // "" for one not played through go2rtc
    if (!stream.empty() && base.empty()) return refuse(503, "relay_down", "The PC's video relay is not running. Restart EdgeSlicer on the PC.");
    if ((res.cam.kind == "elegoo" || res.cam.rkind == "p1") && BambuCamRelay::get().port() == 0)
        return refuse(503, "relay_down", "The PC's camera relay is not running. Restart EdgeSlicer on the PC.");
    // The rate limit, before the settings file is read: a camera already derived on the same
    // address and protocol is a repeat and free (its code is compared once it is read); a new one
    // takes a token now. Two first asks for one printer cannot both get here (the in-flight limit).
    bool known = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_derived.find(printer_id);
        known = it != m_derived.end() && it->second.kind == res.cam.kind && it->second.ip == res.cam.ip && it->second.proto == res.cam.proto;
        if (!known) {
            const long long wait = m_derive_rate.take(now, DERIVE_PER_MINUTE);
            if (wait > 0) {
                const long long s = (wait + 999) / 1000;
                return std::make_pair(429, json{ { "error", "Too many camera requests; try again shortly." }, { "code", "rate_limited" }, { "retry_after", s } }.dump());
            }
        }
    }
    // Last of all: the access code, read from the slicer's settings file (D3).
    if (res.needs_code) {
        Testing::apply_saved_code(res, read_saved_access_code(printer_id));
        if (!res.code.empty()) return refused(res);
    }
    // A Moonraker / FlashForge print host (PR 4): ask the printer, after the in-flight and rate
    // limits, so a retry loop cannot make the hub hammer it.
    if (res.needs_probe) {
        const std::vector<Testing::Ipv4Subnet> own = host_ipv4_subnets();
        Testing::apply_camera_plan(res, probe_print_host_camera(printer_id, res.probe, own), !ffmpeg_path().empty());
        if (!res.code.empty()) return refused(res);
        // The camera's own address can differ from the printer's: a Stream-tab camera on it wins.
        const std::string covered = Testing::camera_for_printer(printer_id, res.cam.ip, Testing::camera_candidates(tab_state));
        if (!covered.empty()) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: camera for printer " << log_id(printer_id) << ": the Stream tab already has one";
            return answer(covered, false, true);
        }
        stream = Testing::derived_stream_name(res.cam);
        if (!stream.empty() && base.empty()) return refuse(503, "relay_down", "The PC's video relay is not running. Restart EdgeSlicer on the PC.");
    }
    const Testing::DerivedCamera& cam = res.cam;
    // Repeat or new, decided under the lock that keeps the camera. A changed saved code is a new
    // camera (a stale code would fail for 12 h), but not a new rate token: it replaces its own entry.
    bool        repeat = false;
    std::string evicted;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_derived.find(printer_id);
        repeat        = known && it != m_derived.end() && it->second.kind == cam.kind && it->second.ip == cam.ip &&
                 it->second.proto == cam.proto && it->second.code == cam.code && it->second.src == cam.src;
        if (repeat) {
            it->second.last_used = now;
            it->second.alias     = cam.alias;
        } else {
            evicted = Testing::keep_derived(m_derived, cam, MAX_CACHED_PRINTERS);
        }
    }
    if (!evicted.empty()) BOOST_LOG_TRIVIAL(info) << "RemoteHub: derived camera for printer " << log_id(evicted) << " dropped (limit)";
    BOOST_LOG_TRIVIAL(info) << Testing::derived_camera_log(cam, repeat ? "already derived" : "derived");
    // A new U1 or Bambu RTSPS camera is a new go2rtc stream; an evicted camera (any kind may evict
    // one) is one less. The sync worker PUTs / DELETEs; nothing connects to the printer.
    bool synced = false;
    if (!repeat && (!stream.empty() || !evicted.empty())) {
        register_streams();
        synced = true;
    }
    bool ready = true;
    if (!stream.empty()) {
        // Wait briefly for go2rtc to list the stream, so the app can play it as soon as this answers.
        const std::string& name = stream;
        auto in_go2rtc = [&base, &name]() {
            bool yes = false;
            Http::get(base + "/api/streams?src=" + encode_component(name))
                .timeout_connect(1).timeout_max(1)
                .on_complete([&yes](std::string, unsigned status) { yes = status == 200; })
                .on_error([](std::string, std::string, unsigned) {})
                .perform_sync();
            return yes;
        };
        ready = in_go2rtc();
        // A repeat ask that finds the stream missing (an earlier PUT go2rtc refused, or a go2rtc
        // that restarted) asks the sync worker once more before waiting.
        if (!ready && !synced) register_streams();
        if (!ready) ready = Testing::poll_until(in_go2rtc, 8000, 250, [this]() { return m_life.stopping(); });
    }
    return answer(printer_id, true, ready);
}

// Drop the derived cameras that have expired, whose printer went or stopped being set up, or that
// a Stream-tab camera now covers (Testing::derived_to_drop). Runs after each printer poll.
void HubServer::sweep_derived()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_derived.empty()) return;
    }
    std::set<std::string> configured;
    for (const json& r : printers_json()) // takes m_mutex itself
        if (r.is_object() && r.contains("configured") && r["configured"].is_boolean() && r["configured"].get<bool>())
            configured.insert(r.value("id", std::string()));
    // A camera a relay is streaming right now never idles out, however long it has been watched:
    // the U1 relay (go2rtc pulls it while anybody watches), the CC1 tunnel, and the TV wall's
    // mosaic while it runs (its CC1 cells read the Elegoo relay directly).
    std::set<std::string> in_use;
    if (m_mosaic_running.load() > 0) {
        std::lock_guard<std::mutex> lock(m_mosaic_mutex);
        for (const HubMosaic::Cell& c : m_mosaic_spec.cells)
            if (!c.id.empty()) in_use.insert(c.id);
    }
    // A derived go2rtc stream (a Bambu RTSPS camera, a U1) with a viewer on it in go2rtc right now:
    // a WebRTC viewer keeps playing after its signalling WebSocket (the /api/ws guard) has closed,
    // so go2rtc's own consumer count decides. One loopback GET, only while such a camera exists.
    {
        std::map<std::string, Testing::DerivedCamera> snapshot;
        std::string                                   base;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (const auto& kv : m_derived)
                if (!Testing::derived_stream_name(kv.second).empty()) snapshot.insert(kv);
            if (!snapshot.empty()) base = go2rtc_base_locked();
        }
        if (!snapshot.empty() && !base.empty()) {
            std::string body;
            bool        ok = false;
            Http::get(base + "/api/streams")
                .timeout_connect(1).timeout_max(3)
                .on_complete([&](std::string b, unsigned) { body = std::move(b); ok = true; })
                .on_error([](std::string, std::string, unsigned) {})
                .perform_sync();
            std::map<std::string, Testing::Go2rtcLiveStream> live;
            if (ok && Testing::parse_go2rtc_streams(body, live))
                for (const std::string& id : Testing::derived_watched_in_go2rtc(snapshot, live)) in_use.insert(id);
        }
    }
    std::vector<std::string> gone;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const std::string& id : m_derived_viewers.in_use()) in_use.insert(id);
        gone = Testing::derived_to_drop(m_derived, configured, in_use, m_state, (long long) now_millis(), DERIVED_IDLE_MS,
                                        PRINTERS_PRUNE_GRACE_MS);
        for (const std::string& id : gone) m_derived.erase(id);
    }
    for (const std::string& id : gone) BOOST_LOG_TRIVIAL(info) << "RemoteHub: derived camera for printer " << log_id(id) << " dropped";
    if (!gone.empty()) register_streams();
}

// GET /hub/cameras: the cameras the app added, for the hub page (no addresses).
json HubServer::derived_json()
{
    const long long now = (long long) now_millis();
    std::lock_guard<std::mutex> lock(m_mutex);
    return json::parse(Testing::derived_cameras_json(m_derived, now, DERIVED_IDLE_MS));
}

bool HubServer::remove_derived(const std::string& id)
{
    bool gone = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        gone = m_derived.erase(id) > 0;
    }
    if (gone) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: derived camera for printer " << log_id(id) << " removed on the hub page";
        register_streams();
    }
    return gone;
}

// GET /hub/cameras/discover: the Stream tab's "+ Discovered" list. Read-only: no derive is kept,
// no rate token or failure-cache entry, nothing touched, no printer contacted. The settings file is
// read at most once per list, and only to tell whether a Bambu printer has a saved code.
json HubServer::discover_cameras_json()
{
    const std::string rows = printers_json().dump(); // takes m_mutex itself
    std::string                                   tab_state;
    std::map<std::string, Testing::DerivedCamera> derived;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        tab_state = m_state;
        derived   = m_derived;
    }
    // Read once per list, tried twice as read_saved_access_code does (a read that lands while the
    // slicer replaces the file is not a settings file).
    bool        read_done = false;
    std::string conf;
    auto saved = [&](const std::string& serial) {
        if (!read_done) {
            read_done = true;
            const std::string path = (fs::path(data_dir()) / (SLIC3R_APP_KEY ".conf")).string();
            for (int attempt = 0; attempt < 2; ++attempt) {
                if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(150));
                std::string text;
                if (read_whole_file_shared(path, text) && Testing::saved_access_code(text, serial).readable) {
                    conf = std::move(text);
                    break;
                }
            }
        }
        return Testing::saved_access_code(conf, serial); // readable false when both tries failed
    };
    json out = json::object();
    out["printers"] = json::parse(Testing::discoverable_cameras_json(rows, tab_state, derived, (long long) now_millis(), saved,
                                                                     host_ipv4_subnets()));
    return out;
}

// A new Stream-tab camera id, as the page's newId() makes them: 'c' + base-36 time + 5 random.
static std::string new_stream_tab_id()
{
    static const char* digits = "0123456789abcdefghijklmnopqrstuvwxyz";
    unsigned long long t = (unsigned long long) now_millis();
    std::string        ts;
    do { ts.insert(ts.begin(), digits[t % 36]); t /= 36; } while (t > 0);
    std::random_device rd;
    std::string        rnd;
    for (int i = 0; i < 5; ++i) rnd += digits[rd() % 36];
    return "c" + ts + rnd;
}

// One printer of POST /hub/cameras/keep: its camera becomes a Stream-tab camera, as if added with
// "+ Add" (Testing::keep_in_stream_tab), and the derived one goes. A printer with no derived camera
// is derived first, exactly as the app's ask (the saved access code last), but nothing is kept in
// m_derived. The answer never carries the address or the code: {id, ok, camera, added} or
// {id, ok: false, code, error}.
json HubServer::keep_camera(const std::string& printer_id)
{
    json res = json{ { "id", printer_id }, { "ok", false } };
    auto refuse = [&](const std::string& code, const std::string& message) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: keeping the camera of printer " << log_id(printer_id) << " refused: " << code;
        res["code"]  = code;
        res["error"] = message;
        return res;
    };
    const long long        now = (long long) now_millis();
    Testing::DerivedCamera cam;
    bool                   have = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_derived.find(printer_id);
        if (it != m_derived.end()) { cam = it->second; have = true; }
    }
    if (!have) {
        std::string row;
        for (const json& r : printers_json()) // takes m_mutex itself
            if (r.is_object() && r.value("id", std::string()) == printer_id) { row = r.dump(); break; }
        std::string tab_state;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            tab_state = m_state;
        }
        Testing::DeriveResult d = Testing::derive_camera(printer_id, row, tab_state, now, nullptr, host_ipv4_subnets());
        if (d.code.empty() && d.existing.empty() && d.needs_code) Testing::apply_saved_code(d, read_saved_access_code(printer_id));
        if (d.code.empty() && d.existing.empty() && d.needs_probe)
            Testing::apply_camera_plan(d, probe_print_host_camera(printer_id, d.probe, host_ipv4_subnets()), !ffmpeg_path().empty());
        if (!d.code.empty()) return refuse(d.code, d.message);
        if (!d.existing.empty()) {
            res["ok"]     = true;
            res["camera"] = d.existing;
            res["added"]  = false;
            return res;
        }
        cam = d.cam;
    } else if (cam.kind == "bambu") {
        // A derived camera holds the code read when the app asked, maybe hours ago: the tile gets
        // the one saved now (changed or removed in the slicer since), read the same way.
        Testing::DeriveResult fresh;
        fresh.cam        = cam;
        fresh.needs_code = true;
        Testing::apply_saved_code(fresh, read_saved_access_code(printer_id));
        if (!fresh.code.empty()) return refuse(fresh.code, fresh.message);
        cam = fresh.cam;
    }
    Testing::KeepResult k;
    bool                dropped = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        k = Testing::keep_in_stream_tab(m_state, cam, new_stream_tab_id());
        if (k.status == 200) {
            if (k.added) {
                m_state = k.state;
                ++m_state_rev; // an open Stream tab's next save is refused as stale and re-applied
                m_derive_failures.clear();
            }
            dropped = m_derived.erase(printer_id) > 0; // covered now: the Stream-tab camera plays it
        }
    }
    if (k.status != 200) return refuse(k.code, k.message);
    if (k.added) save_streams_file();
    if (k.added || dropped) register_streams();
    BOOST_LOG_TRIVIAL(info) << Testing::derived_camera_log(cam, k.added ? "kept in the Stream tab" : "already in the Stream tab");
    res["ok"]     = true;
    res["camera"] = k.camera;
    res["added"]  = k.added;
    return res;
}

// streams.json, one writer at a time, with the list as it is when this writer's turn comes - so
// two saves racing (a Stream-tab save and a keep) can never leave the older list on disk.
void HubServer::save_streams_file()
{
    std::lock_guard<std::mutex> file_lock(m_streams_file_mutex);
    std::string                 state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state = m_state;
    }
    write_file(streams_json_path(), state);
}

// ---- Camera mosaic (the TV wall) --------------------------------------------------------------
// One H.264 stream with a whole page of cameras in it, so a TV with a couple of hardware decoders
// plays a 2x2 or 3x3 wall with ONE (HubMosaic.hpp has the why). The TV asks for a page with
// /r/<token>/mosaic, then plays the go2rtc stream "edge_mosaic" through the ordinary player. go2rtc
// pulls that stream from /relay/mosaic here only while somebody watches; this runs one ffmpeg for
// it and passes its raw H.264 on. A new page restarts the ffmpeg on the same connection (a short
// gap), and when go2rtc drops the connection - the last viewer left - the ffmpeg is killed.
//
// Inputs are the sources the hub already serves, never a new connection to a printer: go2rtc
// streams through go2rtc's own loopback RTSP (one camera connection however many watch), Bambu
// P1/A1 and Elegoo CC1 cameras through the hub's MJPEG relay (one printer connection however many
// watch). A CC1 the relay reports busy (its viewer limit) is not connected at all; its cell says
// so, as does a camera that does not answer.

static std::string mosaic_font()
{
    std::vector<std::string> cands;
#ifdef _WIN32
    const char* windir = std::getenv("WINDIR");
    const std::string w = windir && *windir ? std::string(windir) : std::string("C:/Windows");
    cands = { w + "/Fonts/arial.ttf", w + "/Fonts/segoeui.ttf" };
#elif defined(__APPLE__)
    cands = { "/System/Library/Fonts/Supplemental/Arial.ttf", "/Library/Fonts/Arial.ttf", "/System/Library/Fonts/Helvetica.ttc" };
#else
    cands = { "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf", "/usr/share/fonts/dejavu/DejaVuSans.ttf",
              "/usr/share/fonts/TTF/DejaVuSans.ttf" };
#endif
    for (const std::string& c : cands) {
        boost::system::error_code ec;
        if (fs::exists(c, ec)) return c;
    }
    return "";
}

// The best H.264 encoder that works on this PC: listed by `ffmpeg -encoders` (once), then
// test-encoded for a moment in order of preference (a listed NVENC on a PC without an NVIDIA GPU
// fails here, not on the TV) until one works. The rest are only tried when that one fails later
// (relay_mosaic drops it from m_mosaic_encoders): testing all of them up front cost the first
// request ~2 s. m_mosaic_mutex held.
HubMosaic::Encoder HubServer::mosaic_encoder_locked(const std::string& ff)
{
    if (!m_mosaic_listed) {
        m_mosaic_listed = true;
        std::string out;
        int         code = 0;
        if (run_capture({ ff, "-hide_banner", "-encoders" }, out, code, 10000) && code == 0)
            m_mosaic_untested = HubMosaic::encoder_preference(out);
    }
    while (m_mosaic_encoders.empty() && !m_mosaic_untested.empty()) {
        const HubMosaic::Encoder e = m_mosaic_untested.front();
        m_mosaic_untested.erase(m_mosaic_untested.begin());
        std::vector<std::string> args = { ff, "-hide_banner", "-nostdin", "-loglevel", "error", "-f", "lavfi", "-i",
                                          "color=c=black:s=1280x720:r=15", "-frames:v", "10", "-pix_fmt", "yuv420p" };
        const std::vector<std::string> enc = HubMosaic::encoder_args(e, 2000);
        args.insert(args.end(), enc.begin(), enc.end());
        args.insert(args.end(), { "-f", "null", "-" });
        std::string o;
        int         c  = 0;
        const auto  t0 = std::chrono::steady_clock::now();
        const bool  ok = run_capture(args, o, c, 15000) && c == 0;
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: mosaic encoder " << HubMosaic::encoder_name(e) << (ok ? " works" : " does not work here")
                                << " (tested in "
                                << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()
                                << " ms)";
        if (ok) m_mosaic_encoders.push_back(e);
    }
    return m_mosaic_encoders.empty() ? HubMosaic::Encoder::NoEncoder : m_mosaic_encoders.front();
}

// The cells for `ids`, in order, each with what to play or what to say.
void HubServer::mosaic_cells(HubMosaic::Spec& spec, const std::vector<std::string>& ids)
{
    std::string state;
    int         rtsp = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state = state_with_derived_locked();
        rtsp  = m_rtsp_port;
    }
    std::map<std::string, json> hosts;
    try {
        json j = json::parse(state);
        for (const auto& h : j.value("hosts", json::array()))
            if (!h.value("id", "").empty()) hosts[h.value("id", "")] = h;
    } catch (...) {}
    const int relay = BambuCamRelay::get().port();
    const int fps   = HubMosaic::clamp_fps(spec.fps);
    spec.cells.assign(spec.layout.cells(), HubMosaic::Cell{});
    for (size_t i = 0; i < ids.size() && i < spec.cells.size(); ++i) {
        HubMosaic::Cell& c = spec.cells[i];
        c.id               = ids[i];
        touch_derived(ids[i]); // a derived camera on the wall is in use
        auto it            = hosts.find(ids[i]);
        if (it == hosts.end()) {
            c.kind = HubMosaic::CellKind::Placeholder;
            c.note = "Not on the hub";
            continue;
        }
        const json&       h     = it->second;
        const std::string rkind = h.value("rkind", "");
        c.label                 = h.value("alias", "").empty() ? ids[i] : h.value("alias", "");
        // go2rtc streams, relayed U1s and Bambu P1/A1 (Testing::mosaic_cell_for_host).
        if (Testing::mosaic_cell_for_host(h.dump(), relay, rtsp, fps, c)) {
            c.id = ids[i];
        } else if (rkind == "elegoo") {
            const std::string ip = ElegooCam::host_from_address(h.value("ip", ""));
            if (relay <= 0 || ip.empty()) {
                c.kind = HubMosaic::CellKind::Placeholder;
                c.note = "Offline";
                continue;
            }
            // The relay's own word on the printer first: at its viewer limit, connecting would only
            // be refused (and would never take a slot from anybody, but would cost a try).
            std::string st;
            Http::get("http://127.0.0.1:" + std::to_string(relay) + "/elegoo/status?ip=" + percent_encode(ip))
                .timeout_connect(2)
                .timeout_max(4)
                .on_complete([&st](std::string body, unsigned) {
                    try { st = json::parse(body).value("state", ""); } catch (...) {}
                })
                .perform_sync();
            const std::string note = HubMosaic::elegoo_note(st);
            if (!note.empty()) {
                c.kind = HubMosaic::CellKind::Placeholder;
                c.note = note;
            } else {
                c.kind = HubMosaic::CellKind::Mjpeg;
                c.url  = "http://127.0.0.1:" + std::to_string(relay) + "/elegoo?ip=" + percent_encode(ip) + "&fps=" + std::to_string(fps);
            }
        } else {
            c.kind = HubMosaic::CellKind::Placeholder;
            c.note = "Plays only on the PC";
        }
    }
    // No camera is tried here (that cost the TV up to 9 s before the first picture): each live
    // cell gets its own feeder in MosaicPipeline, and one that does not answer turns into an
    // "Offline" card there without holding up the others.
}

static const char* mosaic_cell_state(const HubMosaic::Cell& c)
{
    switch (c.kind) {
    case HubMosaic::CellKind::Rtsp:
    case HubMosaic::CellKind::Mjpeg: return "live";
    case HubMosaic::CellKind::Placeholder: return "placeholder";
    default: return "empty";
    }
}

// GET /r/<token>/mosaic?ids=a,b,c,d&layout=2x2[&fps=15][&h=1080][&q=low|med|high]
// Sets the page the mosaic shows (the one mosaic of this hub: a new page replaces the last) and
// says what each cell shows. The TV then plays the go2rtc stream named in "stream".
std::string HubServer::mosaic_request(const std::string& query, int& status)
{
    const auto  t_asked = std::chrono::steady_clock::now();
    json        out;
    const std::string ff = ffmpeg_path();
    int         go2rtc   = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        go2rtc = m_go2rtc_port;
    }
    out["ok"] = false;
    if (ff.empty() || go2rtc == 0) {
        status        = 503;
        out["reason"] = ff.empty() ? "no_ffmpeg" : "no_go2rtc";
        return out.dump();
    }
    HubMosaic::Layout layout;
    const std::string lname = query_param(query, "layout");
    if (!HubMosaic::parse_layout(lname.empty() ? "2x2" : lname, layout)) {
        status        = 400;
        out["reason"] = "bad_layout";
        return out.dump();
    }
    const std::vector<std::string> ids = HubMosaic::parse_ids(query_param(query, "ids"), (size_t) layout.cells());
    if (ids.empty()) {
        status        = 400;
        out["reason"] = "no_ids";
        return out.dump();
    }
    HubMosaic::Spec spec;
    spec.layout = layout;
    spec.size   = HubMosaic::output_size(std::atoi(query_param(query, "h").c_str()));
    spec.fps    = HubMosaic::clamp_fps(std::atoi(query_param(query, "fps").c_str()));
    spec.kbps   = HubMosaic::default_kbps(spec.size, spec.fps, query_param(query, "q"));
    spec.font   = mosaic_font();
    {
        std::lock_guard<std::mutex> lock(m_mosaic_mutex);
        spec.encoder = mosaic_encoder_locked(ff);
    }
    if (spec.encoder == HubMosaic::Encoder::NoEncoder) {
        status        = 503;
        out["reason"] = "no_encoder";
        return out.dump();
    }
    const long long enc_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_asked).count();
    mosaic_cells(spec, ids);
    bool     restarted = false;
    unsigned gen       = 0;
    // Start (or re-page) the pipeline now, before go2rtc connects: the cameras connect while the
    // TV is still setting its player up. It stops by itself MOSAIC_LINGER_S after the last viewer.
    std::shared_ptr<MosaicPipeline> old;
    const char*                     how = "kept";
    {
        std::lock_guard<std::mutex> lock(m_mosaic_mutex);
        restarted = !m_mosaic_set || !spec.same_page(m_mosaic_spec);
        m_mosaic_spec = spec;
        m_mosaic_set  = true;
        if (restarted) ++m_mosaic_gen;
        gen = m_mosaic_gen;
        auto& pipe = m_mosaic_pipe;
        if (pipe && pipe->running() && pipe->same_output(spec)) {
            if (restarted) {
                pipe->set_page(spec, t_asked);
                how = "new page on the running encoder";
            }
            pipe->touch();
        } else {
            old = std::move(pipe);
            void* job = nullptr;
            {
                std::lock_guard<std::mutex> l2(m_mutex);
                job = m_job;
            }
            pipe = std::make_shared<MosaicPipeline>(ff, job, spec, t_asked);
            how  = "started";
            if (!pipe->start()) {
                pipe.reset();
                how = "encoder did not start";
            }
        }
    }
    if (old) old->stop(); // its reader (a /relay/mosaic connection) moves to the new one
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: mosaic page " << layout.name() << " asked: answered in "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_asked).count()
                            << " ms (encoder choice " << enc_ms << " ms), pipeline " << how;
    out["ok"]         = true;
    out["stream"]     = HubMosaic::STREAM_NAME;
    out["generation"] = gen;
    out["restarted"]  = restarted;
    out["layout"]     = layout.name();
    out["width"]      = spec.size.w;
    out["height"]     = spec.size.h;
    out["fps"]        = spec.fps;
    out["encoder"]    = HubMosaic::encoder_name(spec.encoder);
    json cells        = json::array();
    for (int i = 0; i < layout.cells(); ++i) {
        const HubMosaic::Cell& c = spec.cells[i];
        const HubMosaic::Rect  r = HubMosaic::cell_rect(layout, spec.size, i);
        cells.push_back({ { "id", c.id }, { "state", mosaic_cell_state(c) }, { "note", c.note }, { "label", c.label },
                          { "x", r.x }, { "y", r.y }, { "w", r.w }, { "h", r.h } });
    }
    out["cells"] = cells;
    status       = 200;
    return out.dump();
}

// go2rtc's source for "edge_mosaic" (loopback + hub secret, like /relay/h264): the mosaic
// pipeline's raw H.264 for as long as go2rtc holds the connection, starting at the latest keyframe
// it already has. The pipeline normally runs already (mosaic_request started it); after it went
// idle this starts it again.
void HubServer::relay_mosaic(tcp::socket& client)
{
    const std::string ff = ffmpeg_path();
    const unsigned    me = ++m_mosaic_owner; // one mosaic at a time: a newer connection ends this one
    // While this runs, the page's cameras are in use (sweep_derived never expires them).
    struct Running
    {
        std::atomic<int>& n;
        explicit Running(std::atomic<int>& c) : n(c) { ++n; }
        ~Running() { --n; }
    } running(m_mosaic_running);
    set_read_timeout(client, 0);
    set_write_timeout(client, TUNNEL_WRITE_S);
    set_keepalive(client, 30);
    void* job = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job = m_job;
    }
    bool headed = false;
    int  quick  = 0;
    while (m_mosaic_owner == me && !m_life.stopping()) {
        std::shared_ptr<MosaicPipeline> pipe;
        {
            std::lock_guard<std::mutex> lock(m_mosaic_mutex);
            if (!m_mosaic_set || ff.empty() || m_mosaic_spec.encoder == HubMosaic::Encoder::NoEncoder) {
                if (!headed) respond(client, 404, "text/plain", "no mosaic requested");
                return;
            }
            pipe = m_mosaic_pipe;
            if (!pipe || !pipe->running()) {
                pipe = std::make_shared<MosaicPipeline>(ff, job, m_mosaic_spec, std::chrono::steady_clock::now());
                if (!pipe->start()) pipe.reset();
                m_mosaic_pipe = pipe;
            }
        }
        if (!pipe) {
            if (!headed) respond(client, 503, "text/plain", "mosaic encoder did not start");
            return;
        }
        if (!headed) {
            write_all(client, "HTTP/1.1 200 OK\r\nContent-Type: video/h264\r\nCache-Control: no-store\r\n"
                              "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n");
            headed = true;
        }
        auto   sub     = pipe->subscribe();
        size_t waiting = 0;
        {
            std::lock_guard<std::mutex> lock(sub->m);
            waiting = sub->q.size();
        }
        pipe->log_at("go2rtc connected, " + std::to_string(waiting) + " bytes from the latest keyframe ready");
        size_t sent      = 0;
        bool   client_ok = true;
        for (;;) {
            std::string chunk;
            bool        closed = false;
            {
                std::unique_lock<std::mutex> lock(sub->m);
                sub->cv.wait_for(lock, std::chrono::milliseconds(200), [&]() { return !sub->q.empty() || sub->closed; });
                chunk.swap(sub->q);
                closed = sub->closed;
            }
            if (!chunk.empty()) {
                boost::system::error_code e;
                asio::write(client, asio::buffer(chunk), e);
                if (e) {
                    client_ok = false; // go2rtc let go: nobody is watching any more
                    break;
                }
                if (sent == 0) pipe->log_at("first bytes to go2rtc");
                sent += chunk.size();
            } else if (closed) {
                break;
            }
            if (m_mosaic_owner != me || m_life.stopping()) break;
        }
        pipe->unsubscribe(sub);
        if (!client_ok || m_mosaic_owner != me || m_life.stopping()) break;
        if (!pipe->encoder_failed()) {
            quick = 0;
            continue; // replaced by a pipeline for another size, rate or encoder: read that one
        }
        std::string tail = pipe->encoder_errors();
        if (tail.size() > 300) tail = tail.substr(tail.size() - 300);
        HubMosaic::Encoder failed = HubMosaic::Encoder::NoEncoder;
        {
            std::lock_guard<std::mutex> lock(m_mosaic_mutex);
            failed = m_mosaic_spec.encoder;
        }
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: mosaic encoder ended (" << HubMosaic::encoder_name(failed) << "): " << tail;
        quick = pipe->failed_early() ? quick + 1 : 0;
        if (quick >= 2) {
            // Twice in a row at once: give up on this encoder for the next one (a GPU encoder busy
            // elsewhere, say). The cameras are not it: each is its own process now.
            std::lock_guard<std::mutex> lock(m_mosaic_mutex);
            auto& encs = m_mosaic_encoders;
            encs.erase(std::remove(encs.begin(), encs.end(), m_mosaic_spec.encoder), encs.end());
            m_mosaic_spec.encoder = mosaic_encoder_locked(ff);
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: mosaic falls back to " << HubMosaic::encoder_name(m_mosaic_spec.encoder);
            if (m_mosaic_pipe == pipe) m_mosaic_pipe.reset();
            quick = 0;
            if (m_mosaic_spec.encoder == HubMosaic::Encoder::NoEncoder) break;
        } else if (!sleep_unless_stopping(1000)) {
            break;
        }
    }
}

std::string HubServer::relay_h264_url(const std::string& id)
{
    std::string state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        state = state_with_derived_locked();
    }
    try {
        json j = json::parse(state);
        for (const auto& h : j.value("hosts", json::array()))
            if (h.value("id", "") == id) {
                if (h.value("derived", false)) touch_derived(id); // go2rtc pulls it: a viewer is on
                return u1_h264_url(h);
            }
    } catch (...) {}
    return "";
}

Instance HubServer::probe_instance(Instance inst)
{
    Http::get("http://127.0.0.1:" + std::to_string(inst.port) + "/api/info")
        .timeout_connect(1).timeout_max(3)
        .on_complete([&inst](std::string body, unsigned status) {
            if (status != 200) return;
            try {
                json j        = json::parse(body);
                inst.alive    = j.value("pid", 0L) == inst.pid;
                inst.title    = j.value("title", "");
                inst.path     = j.value("path", "");
                inst.slicing  = j.value("slicing", false);
                inst.slicing_plate   = j.value("slicing_plate", -1);
                inst.slicing_percent = j.value("slicing_percent", 0);
                inst.current_plate   = j.value("current_plate", 0);
                inst.hidden   = j.value("hidden", inst.hidden);
                inst.needs_attention  = j.value("needs_attention", false);
                inst.attention_reason = j.value("attention_reason", "");
            } catch (...) {}
        })
        .perform_sync();
    return inst;
}

// Every slicer instance drops <instances>/<pid>.json when its loopback API starts; a dead
// pid means a crash and the file is dropped here.
std::vector<Instance> HubServer::instances(bool probe)
{
    std::vector<Instance> out;
    boost::system::error_code ec;
    if (!fs::is_directory(instances_dir(), ec)) return out;
    for (fs::directory_iterator it(instances_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().extension() != ".json") continue;
        Instance inst;
        try {
            json j       = json::parse(read_file(it->path().string()));
            inst.pid     = j.value("pid", 0L);
            inst.port    = j.value("port", 0);
            inst.started = j.value("started", 0LL);
            inst.hidden  = j.value("hidden", false);
            inst.needs_attention  = j.value("needs_attention", false);
            inst.attention_reason = j.value("attention_reason", "");
            inst.dispatcher       = j.value("dispatcher", false);
            inst.settled          = j.value("settled", !inst.dispatcher); // a dispatcher says so once its start-up ran
            inst.title   = j.value("title", "");
            inst.path    = j.value("path", "");
        } catch (...) {}
        if (s_private_hub && inst.pid != current_pid()) continue; // its own window only
        if (inst.pid <= 0 || inst.port <= 0 || !pid_alive(inst.pid)) {
            boost::system::error_code ig;
            fs::remove(it->path(), ig);
            continue;
        }
        inst.alive = true;
        out.push_back(inst);
    }
    std::sort(out.begin(), out.end(), [](const Instance& a, const Instance& b) { return a.started != b.started ? a.started < b.started : a.pid < b.pid; });
    if (probe) {
        std::vector<std::thread> threads;
        for (Instance& inst : out) threads.emplace_back([&inst]() { inst = probe_instance(inst); });
        for (std::thread& t : threads) t.join();
    }
    return out;
}

// How many slicer processes we are on the hook for: the ones that registered plus the ones that
// were just spawned and have not written their <pid>.json yet (that takes a few seconds, which is
// long enough for a phone to ask for a dozen more).
int HubServer::instances_in_flight()
{
    const std::vector<Instance> live = instances(false);
    const long long             now  = now_unix();
    std::lock_guard<std::mutex> lock(m_mutex);
    m_recent_spawns.erase(std::remove_if(m_recent_spawns.begin(), m_recent_spawns.end(),
                                         [&](const std::pair<long, long long>& s) {
                                             if (now - s.second > 120) return true;  // gave up waiting
                                             if (!pid_alive(s.first)) return true;   // died or never started
                                             for (const Instance& i : live)
                                                 if (i.pid == s.first) return true;  // registered: counted below
                                             return false;
                                         }),
                          m_recent_spawns.end());
    return (int) live.size() + (int) m_recent_spawns.size();
}

json HubServer::instances_json()
{
    json j;
    j["instances"] = json::array();
    int index      = 0;
    for (const Instance& inst : instances(true)) {
        if (!inst.alive) continue;
        json ji;
        ji["id"]      = inst.pid;
        ji["index"]   = ++index;
        ji["pid"]     = inst.pid;
        ji["title"]   = inst.title;
        ji["path"]    = inst.path;
        ji["slicing"] = inst.slicing;
        ji["slicing_plate"]   = inst.slicing ? inst.slicing_plate : -1; // slice_v1
        ji["slicing_percent"] = inst.slicing ? inst.slicing_percent : 0;
        ji["current_plate"]   = inst.current_plate;
        ji["hidden"]  = inst.hidden;
        ji["needs_attention"]  = inst.needs_attention;
        ji["attention_reason"] = inst.attention_reason;
        ji["dispatcher"]       = inst.dispatcher; // PR 10: the Work List's hidden sender, not a window to work in
        j["instances"].push_back(ji);
    }
    return j;
}

HubServer::Snapshot HubServer::snapshot()
{
    Snapshot s;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        s.phone      = m_phone;
        s.port       = m_port;
        s.admin_port = m_admin_port;
        s.token      = m_token;
    }
    if (s.phone) {
        const std::vector<std::string> ips = lan_ips();
        if (!ips.empty()) s.url = "http://" + ips.front() + ":" + std::to_string(s.port) + "/r/" + s.token + "/";
    }
    for (const Instance& inst : instances(false)) {
        ++s.instances;
        if (inst.hidden) ++s.hidden;
        if (inst.needs_attention) ++s.attention;
    }
    return s;
}

// Turning phone access off and on keeps the same link: a QR code somebody scanned, a saved
// bookmark and a home-screen icon all carry the token, and minting a new one on every toggle
// broke all three for no reason anybody asked for. new_link() is the only thing that replaces it.
bool HubServer::set_phone(bool on, const std::string& token)
{
    if (s_private_hub) return false; // loopback only, for its whole life
    bool changed;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        changed = on != m_phone;
        m_phone = on;
        // Only a hub with no link of its own takes up the caller's remembered one (a fresh data
        // dir). A hub that has one keeps it: it is what the phones out there are using.
        if (!valid_token(m_token)) m_token = valid_token(token) ? token : random_token();
    }
    if (!changed) return true;
    const bool ok = bind(on);
    m_announce_dirty = true; // on: announce on the LAN; off: withdraw (discover_tick)
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: phone access " << (on ? "on" : "off");
    return ok;
}

// Remember a link we are replacing, so the phones still holding it get told rather than a 404.
// Three is enough for "I pressed it twice"; an old token is not a credential (nothing compares
// against this list to let anybody in), but there is no reason to keep them forever either.
void HubServer::remember_old_token_locked(const std::string& token)
{
    if (!valid_token(token)) return;
    for (const std::string& t : m_old_tokens)
        if (t == token) return;
    m_old_tokens.push_back(token);
    if (m_old_tokens.size() > 3) m_old_tokens.erase(m_old_tokens.begin(), m_old_tokens.end() - 3);
}

// An explicit "new link", and nothing else, replaces the token: every link, QR code and
// home-screen icon made from the old one stops working, so both callers (the hub page and the
// tray) ask the person first and say that in the question.
std::string HubServer::new_link()
{
    std::string token;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        remember_old_token_locked(m_token);
        m_token = random_token();
        ++m_token_version; // this data dir is on its next link; /pair says which
        token   = m_token;
    }
    // The phones paired under the old token stop getting notifications too, not only the page:
    // their push registrations go with the link. Re-paired phones register again on next launch.
    const Testing::LinkRevocation gone = Testing::revoke_push_for_old_link();
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: a new phone link was made; anything saved from the old one stops working ("
                            << gone.app_devices << " app device(s) and " << gone.web_subscriptions
                            << " browser subscription(s) removed)";
    return token;
}

TailscaleState HubServer::remote_state(bool refresh)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!refresh && m_ts.checked_at && (long long) std::time(nullptr) - m_ts.checked_at < 15) return m_ts;
    }
    TailscaleState t = tailscale_query(); // slow-ish (two CLI runs): never under the lock
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ts = t;
    return m_ts;
}

// Stale-while-revalidate: with an answer already cached, a stale one is returned at once and one
// refresh runs on a detached thread (like firewall_state()); only the very first call, with
// nothing cached yet, waits for the CLI.
TailscaleState HubServer::remote_state_nowait()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_ts.checked_at) {
            if ((long long) std::time(nullptr) - m_ts.checked_at >= 15 && !m_ts_busy.exchange(true)) {
                const bool started = m_life.spawn([this]() {
                    TailscaleState t = tailscale_query();
                    {
                        std::lock_guard<std::mutex> lock(m_mutex);
                        m_ts = t;
                    }
                    m_ts_busy = false;
                });
                if (!started) m_ts_busy = false;
            }
            return m_ts;
        }
    }
    return remote_state(false);
}

// The remote-access card's whole content, in the shape the page draws it. The six states and
// their wording come from Testing::classify_remote_access() so that nothing here and nothing in
// hub.html carries a second copy of a sentence; the older flat booleans stay alongside because the
// tray and the phone page read them.
json HubServer::remote_json_locked() const
{
    json r;
    r["installed"]      = m_ts.installed;
    r["state"]          = m_ts.backend;
    r["dns_name"]       = m_ts.dns_name;
    r["login"]          = m_ts.login;
    r["https"]          = m_ts.https;
    r["serving"]        = m_ts.serving;
    r["on"]             = m_remote_on;
    r["url"]            = (m_remote_on && m_ts.serving && !m_ts.dns_name.empty()) ? "https://" + m_ts.dns_name + "/r/" + m_token + "/" : "";
    r["allowed_logins"] = m_allowed_logins;
    r["last_login"]     = m_last_login;
    r["last_login_at"]  = m_last_login_at;
    r["refused_no_login"]    = m_refused_no_login;
    r["refused_no_login_at"] = m_refused_no_login_at;
    std::string err = m_ts.error;
    if (err.empty() && m_remote_on && m_ts.installed && !m_ts.serving) err = "Tailscale is no longer serving this hub; turn remote access off and on again";
    r["error"] = err;
    const Testing::RemoteAccessInfo st = Testing::classify_remote_access(m_ts.installed, m_ts.backend, m_ts.https,
                                                                        m_ts.serving, m_remote_on, m_ts.error);
    r["access"] = json{ { "state", Testing::remote_access_state_name(st.state) },
                        { "message", st.message },
                        { "action", st.action },
                        { "action_url", st.action_url } };
    // The `tailscale funnel ... off` line the card's advanced note shows verbatim, for somebody who
    // switched Funnel on for an older version: Funnel requests carry no tailnet login and are
    // refused now (classify_serve_request), so the hub no longer documents turning it on.
    // The CLI as it is typed in a terminal: the path that was found when that is not simply
    // "tailscale" on PATH (a Mac without the app's "Install CLI" shim has no `tailscale` command).
    const std::string ts_cli = HubPlatform::cli_for_terminal(TailscaleCli::current_platform(), tailscale_exe());
    r["funnel_off_command"] = ts_cli + " funnel --https=443 off";
    return r;
}

bool HubServer::set_remote(bool on, std::string& error)
{
    if (s_private_hub) { error = "A test copy's private hub has no remote access."; return false; } // Serve is one per PC
    int port;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        port = m_port;
    }
    std::string out;
    int         code = 0;
    if (on) {
        TailscaleState t = remote_state(true);
        // The refusal the caller shows is the classifier's sentence, so the message a failed
        // toggle produces and the message the card was already showing are one and the same
        // string - "not installed", "not signed in" and "HTTPS certificates are off" included.
        if (!t.installed || t.backend != "Running" || !t.https) {
            error = Testing::classify_remote_access(t.installed, t.backend, t.https, t.serving, false, t.error).message;
            return false;
        }
        // The first run also fetches the certificate, which can take half a minute.
        // On a tailnet that never switched Serve (or HTTPS certificates) on, the CLI prints an
        // admin-console link and waits for somebody to click it: stop at the link instead of sitting
        // out the whole timeout, and say what to do.
        HubPlatform::ServeEnable prompt;
        bool                     timed_out = false;
        const bool ran = run_capture({ tailscale_exe(), "serve", "--bg", "--https=443", "http://127.0.0.1:" + std::to_string(port) }, out, code, 90000,
                                     &timed_out, [&prompt](const std::string& so_far) {
                                         prompt = HubPlatform::detect_serve_needs_enabling(so_far);
                                         return prompt.needed;
                                     });
        if (prompt.needed) {
            error = HubPlatform::serve_enable_message(prompt.url);
            return false;
        }
        if (!ran || code != 0) {
            error = timed_out ? "tailscale serve did not finish within 90 seconds; check that Tailscale is running and try again" :
                    out.empty() ? "tailscale serve failed" : out.substr(0, 300);
            return false;
        }
        t = remote_state(true);
        if (!t.serving) { error = "tailscale serve did not take: " + out.substr(0, 200); return false; }
        std::lock_guard<std::mutex> lock(m_mutex);
        m_remote_on = true;
        if (m_allowed_logins.empty() && !t.login.empty()) m_allowed_logins.push_back(t.login);
    } else {
        run_capture({ tailscale_exe(), "serve", "--https=443", "off" }, out, code, 30000);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_remote_on = false;
    }
    write_hub_json();
    if (!on) remote_state(true);
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: remote access (Tailscale) " << (on ? "on" : "off");
    return true;
}

void HubServer::remote_logins(const std::string& add, const std::string& remove)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::string a = lower(add), r = lower(remove);
    if (!a.empty() && a.size() < 200 && a.find_first_of(" \t\r\n\"<>") == std::string::npos &&
        std::find(m_allowed_logins.begin(), m_allowed_logins.end(), a) == m_allowed_logins.end())
        m_allowed_logins.push_back(a);
    if (!r.empty()) m_allowed_logins.erase(std::remove(m_allowed_logins.begin(), m_allowed_logins.end(), r), m_allowed_logins.end());
}

bool HubServer::login_allowed(const std::string& login)
{
    const std::string l = lower(login);
    std::lock_guard<std::mutex> lock(m_mutex);
    const bool ok = std::find(m_allowed_logins.begin(), m_allowed_logins.end(), l) != m_allowed_logins.end();
    if (ok && (m_last_login != l || (long long) std::time(nullptr) - m_last_login_at > 600)) {
        m_last_login    = l;
        m_last_login_at = (long long) std::time(nullptr);
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: remote visit by " << l;
    }
    return ok;
}

void HubServer::note_refused_no_login(bool funnel)
{
    const long long now = (long long) std::time(nullptr);
    long long       count;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        count                 = ++m_refused_no_login;
        m_refused_no_login_at = now;
        // A Funnel URL scanned by the whole internet must not turn into a log line per request.
        if (count > 1 && now - m_refused_no_login_logged < 60) return;
        m_refused_no_login_logged = now;
    }
    BOOST_LOG_TRIVIAL(warning) << "RemoteHub: refused a Tailscale Serve request with no tailnet login ("
                               << (funnel ? "Funnel" : "tagged device or other unsigned-in source") << "; " << count
                               << " refused so far this run)";
}

long HubServer::spawn_slicer(const std::string& file, bool hidden)
{
    // The child must live on this hub's data dir: without --datadir it starts on the default one,
    // registers with (or starts) the hub over there, and this hub never lists it. Only a hub on a
    // custom --datadir (tests, a second profile) ever noticed, since the two coincide otherwise.
    std::vector<std::string> args = { current_exe(), "--datadir", data_dir() };
    if (!file.empty()) args.push_back(file);
    std::vector<std::pair<std::string, std::string>> env { { "SNORCA_NEW_INSTANCE", "1" } };
    env.emplace_back("SNORCA_HIDDEN", hidden ? "1" : "0"); // explicit either way
    env.emplace_back(ENV_HUB_CHILD, "1");                  // this hub is its own: it never asks it to hand over
    const long pid = spawn_process(args, env, false, nullptr);
    if (pid > 0) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_recent_spawns.emplace_back(pid, now_unix()); // counts against the cap until it registers
    }
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: new " << (hidden ? "hidden" : "visible") << " instance pid " << pid
                            << (file.empty() ? std::string() : " for " + file);
    return pid;
}

std::pair<int, std::string> HubServer::instance_post(long pid, const std::string& sub, const std::string& form)
{
    Instance target;
    for (const Instance& inst : instances(false))
        if (inst.pid == pid) target = inst;
    if (!target.alive) return { 404, json_error("no such slicer instance") };
#ifdef _WIN32
    ::AllowSetForegroundWindow((DWORD) pid); // let the instance raise its own window
#endif
    int         status = 502;
    std::string body   = json_error("the slicer did not answer");
    // Http::post only sets the POST fields when a body is present; without one libcurl falls
    // back to its default read callback (stdin) and the hub faults. Always send a body.
    Http::post("http://127.0.0.1:" + std::to_string(target.port) + sub)
        .timeout_connect(2).timeout_max(120)
        .header("Content-Type", "application/x-www-form-urlencoded")
        .set_post_body(std::string("via=hub") + (form.empty() ? std::string() : "&" + form))
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status, body };
}

bool HubServer::worklist_executor_available(long prefer_pid, bool exclude_dispatchers)
{
    for (const Instance& inst : instances(false))
        if (inst.alive && inst.port > 0 && !(exclude_dispatchers && inst.dispatcher) &&
            WorkListDispatcher::takes_tickets(inst.dispatcher, inst.settled, inst.needs_attention) && (prefer_pid <= 0 || inst.pid == prefer_pid))
            return true;
    // The window that asked is gone: any other live window may execute it.
    if (prefer_pid > 0) return worklist_executor_available(0, exclude_dispatchers);
    return false;
}

bool HubServer::worklist_dispatch(long prefer_pid, const std::string& ticket, std::string& why, bool only, bool exclude_dispatchers, long* taken_by)
{
    if (taken_by) *taken_by = 0;
    std::vector<long> order;
    for (const Instance& inst : instances(false))
        if (inst.alive && inst.port > 0) {
            // PR 10: a person's Start never goes to the hidden dispatcher (it runs automatic starts only).
            if (exclude_dispatchers && inst.dispatcher) continue;
            // Follow-up on #1566: never one still starting up, or one that asked for attention.
            if (!WorkListDispatcher::takes_tickets(inst.dispatcher, inst.settled, inst.needs_attention)) continue;
            if (inst.pid == prefer_pid) order.insert(order.begin(), inst.pid);
            else if (!only) order.push_back(inst.pid);
        }
    if (order.empty()) {
        why = only ? "The EdgeSlicer window that has this printer selected is no longer open." : "No EdgeSlicer window is open to send it.";
        return false;
    }
    // One window takes it: the first that accepts. A window that refuses (busy sending, no hub of its
    // own, the safety switch) leaves it to the next.
    for (long pid : order) {
        const auto res = instance_post(pid, "/api/worklist/dispatch", "ticket=" + ticket);
        if (res.first == 202 || res.first == 200) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List dispatch taken by pid " << pid;
            if (taken_by) *taken_by = pid;
            return true;
        }
        const json b = json::parse(res.second, nullptr, false);
        why = b.is_object() && b.contains("error") && b["error"].is_string() ? b["error"].get<std::string>()
                                                                               : "The EdgeSlicer window did not take the job (" + std::to_string(res.first) + ").";
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List dispatch refused by pid " << pid << ": " << res.first;
    }
    return false;
}

bool HubServer::worklist_watching()
{
    if (!m_worklist) return false;
    // PR 7: an armed automatic job (not paused, its printer's switch on) counts as a watcher, or its
    // printer's status would never be fresh enough to start it (design 4.2 rule 3).
    return m_worklist->wants_watching((WorkList::Time) std::time(nullptr));
}

static void worklist_canonical_row(json& row); // below, with printer_row()
// The hub's printer rows as the Work List sees them: models in one spelling, and a U1 that answers only
// through the Device tab's Snapmaker cloud session under its own id (WorkList::apply_cloud_routes).
static json worklist_rows(json rows)
{
    for (json& row : rows) worklist_canonical_row(row);
    WorkList::apply_cloud_routes(rows);
    return rows;
}

static bool worklist_dispatch_off()
{
    const char* off = std::getenv("EDGE_WORKLIST_NO_DISPATCH");
    return off && std::string(off) == "1";
}

// Work List PR 7 (design 4.2, 4.3, 9): the hub's scheduler. Runs on the hub's own loop right after
// the printer poll and observe_printers(), on the same rows. The store decides and writes the start
// down (Sending, the spent plate token, the stagger) before the ticket leaves; then a live slicer
// window executes it exactly like a person's Start, re-checking the printer itself first. With no
// window open, or EDGE_WORKLIST_NO_DISPATCH=1, nothing starts (the jobs wait as needs_slicer).
void HubServer::worklist_auto_tick()
{
    if (!m_worklist) return;
    json rows = worklist_rows(printers_json());
    const WorkList::Time now = (WorkList::Time) std::time(nullptr);
    std::time_t          t   = (std::time_t) now;
    std::tm              lt {};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    const int  minute = lt.tm_hour * 60 + lt.tm_min;
    const bool exec   = !worklist_dispatch_off() && worklist_executor_available(0);
    const WorkList::Store::AutoTick tick = m_worklist->auto_tick(rows, exec, now, minute);
    if (!tick.ticket.empty()) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List automatic start of job " << tick.job_id << " on " << tick.printer;
        std::string why;
        // PR 8b: a Bambu start goes only to the window that has the printer selected and connected.
        if (tick.only_pid > 0) BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List automatic start only for pid " << tick.only_pid;
        long taken_by = 0;
        if (!worklist_dispatch(tick.only_pid, tick.ticket, why, tick.only_pid > 0, false, &taken_by)) {
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List automatic start not delivered: " << why;
            m_worklist->dispatch_undelivered(tick.ticket, why, (WorkList::Time) std::time(nullptr));
        } else {
            // PR 10: the hidden dispatcher took it. Remembered, so that if it ends before it answers,
            // the job is settled at once (Unknown and the lane paused once it had redeemed the ticket).
            std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
            if (m_wl_disp.pid > 0 && taken_by == m_wl_disp.pid) {
                m_wl_disp.tickets.push_back(tick.ticket);
                m_wl_disp.life.last_work = (long long) std::time(nullptr);
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List automatic start of job " << tick.job_id << " is sent by the hidden dispatcher pid "
                                        << taken_by;
            }
        }
    }
    for (json& e : m_worklist->take_notices()) {
        const std::string id  = e.contains("printer") && e["printer"].is_object() ? e["printer"].value("id", std::string()) : std::string();
        const json        row = id.empty() ? json() : printer_row(id);
        std::string       name = row.is_object() ? row.value("alias", std::string()) : std::string();
        if (name.empty() && row.is_object()) name = row.value("name", std::string());
        e["printer"] = { { "id", id }, { "name", name.empty() ? id : name },
                         { "kind", row.is_object() ? row.value("kind", std::string("printhost")) : std::string("printhost") } };
        e["instance"] = 0;
        try { accept_event(e); } catch (...) {}
    }
}

// ---- Work List PR 10: the hidden dispatcher ---------------------------------------------------------------
// With the setting on (WorkList::Settings::hidden_dispatcher, PC only) and no EdgeSlicer window open,
// the hub starts ONE hidden EdgeSlicer of its own for automatic jobs that wait only for a window
// (WorkListDispatcher::jobs_needing_window). It is an ordinary executor: auto_tick still decides each
// start on its fresh rows and writes Sending first; the process runs the executor path in the PR 8b
// deny scope and takes automatic tickets only. It is tracked by its process handle; only that process
// is ever stopped, by /api/quit first and by force only past its limits (WorkListDispatcher::
// life_verdict). Its memory is logged when it comes up and when it ends.

static std::uint64_t wl_process_memory(void* process, std::uint64_t* peak)
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc = {};
    pmc.cb = sizeof(pmc);
    if (process && ::GetProcessMemoryInfo((HANDLE) process, &pmc, sizeof(pmc))) {
        if (peak) *peak = (std::uint64_t) pmc.PeakWorkingSetSize;
        return (std::uint64_t) pmc.WorkingSetSize;
    }
#else
    (void) process; (void) peak;
#endif
    return 0;
}

static std::string wl_mb(std::uint64_t bytes) { return bytes == 0 ? std::string("n/a") : std::to_string(bytes >> 20) + " MB"; }

// Whether the process behind `process` (Windows: the handle we kept) still runs. Elsewhere only the pid.
static bool wl_process_running(void* process, long pid)
{
#ifdef _WIN32
    if (!process) return false;
    return ::WaitForSingleObject((HANDLE) process, 0) == WAIT_TIMEOUT;
#else
    (void) process;
    return pid_alive(pid);
#endif
}

static int wl_local_minute(WorkList::Time now)
{
    std::time_t t = (std::time_t) now;
    std::tm     lt {};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    return lt.tm_hour * 60 + lt.tm_min;
}

// The dispatcher is gone (it exited, was stopped, or crashed): every ticket it took and did not
// answer is settled now - a redeemed one is Unknown and its lane paused (the send may have reached
// the printer), one it never redeemed failed with nothing sent. Never re-sent by itself.
void HubServer::worklist_dispatcher_ended_locked(long long now, const std::string& how)
{
    WlDispatcher& d = m_wl_disp;
    if (d.pid <= 0) return;
    unsigned long code = 0;
#ifdef _WIN32
    if (d.process) {
        DWORD c = 0;
        if (::GetExitCodeProcess((HANDLE) d.process, &c)) code = c;
    }
#endif
    int open = 0;
    for (const std::string& t : d.tickets)
        if (m_worklist && m_worklist->ticket_open(t, (WorkList::Time) now)) {
            ++open;
            m_worklist->dispatch_undelivered(t, "The hidden EdgeSlicer that was sending this job stopped before it answered. Check the printer.",
                                             (WorkList::Time) now);
        }
    const bool delivered = !d.tickets.empty() && open == 0;
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List hidden dispatcher pid " << d.pid << " ended (" << how << ", exit code " << code << ") after "
                            << (now - d.life.spawned) << " s; " << d.tickets.size() << " start(s) handed to it, " << open
                            << " unanswered; memory at start " << wl_mb(d.mem_registered) << ", last " << wl_mb(d.mem_last) << ", peak "
                            << wl_mb(d.mem_peak);
    if (open > 0)
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List: " << open
                                   << " start(s) the hidden dispatcher had not answered are settled (Unknown and the lane paused if it had begun)";
#ifdef _WIN32
    if (d.process) ::CloseHandle((HANDLE) d.process);
#endif
    m_wl_disp_last_end  = now;
    m_wl_disp_idle_runs = WorkListDispatcher::next_idle_runs(m_wl_disp_idle_runs, delivered);
    m_wl_disp_last_sig  = d.signature;
    d                   = WlDispatcher();
}

void HubServer::worklist_dispatcher_tick(bool full)
{
    if (!m_worklist) return;
    const long long now = now_unix();
    {
        std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
        if (m_wl_disp.pid > 0 && !wl_process_running(m_wl_disp.process, m_wl_disp.pid)) worklist_dispatcher_ended_locked(now, "exited");
    }
    if (!full) return;

    // Who is there: our dispatcher (registered yet?), a dispatcher an earlier hub started (its marker),
    // and the windows a person can use, counting slicers that were started and have not registered.
    instances_in_flight(); // prunes the recent spawns
    long   mine = 0;
    {
        std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
        mine = m_wl_disp.pid;
    }
    bool     registered = false, orphan = false, hidden = true, attention = false;
    std::string path, attention_reason;
    int      windows = 0;
    std::vector<Instance> live = instances(false);
    for (const Instance& inst : live) {
        if (inst.pid == mine && mine > 0) {
            registered       = true;
            hidden           = inst.hidden;
            path             = inst.path;
            attention        = inst.needs_attention;
            attention_reason = inst.attention_reason;
        } else if (inst.dispatcher) {
            orphan = true;
        } else {
            ++windows;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto& s : m_recent_spawns)
            if (s.first != mine && std::none_of(live.begin(), live.end(), [&](const Instance& i) { return i.pid == s.first; })) ++windows;
    }

    json rows = worklist_rows(printers_json());
    const WorkList::Time                 wnow = (WorkList::Time) now;
    const WorkList::Store::DispatcherNeed need = m_worklist->dispatcher_need(rows, wnow, wl_local_minute(wnow));
    const bool                           enabled = m_worklist->hidden_dispatcher_on();

    // Follow-up on #1566: can a hidden EdgeSlicer work on this data dir at all? Not before the first-run
    // setup is finished (it would stop at the wizard), and not after one asked for attention, until a
    // window is opened here. The settings file is only read (shared, like the access codes).
    std::string block;
    if (enabled) {
        std::string conf_text;
        const bool  conf_read = read_whole_file_shared((fs::path(data_dir()) / (SLIC3R_APP_KEY ".conf")).string(), conf_text);
        std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
        if (windows > 0) m_wl_disp_attention.clear(); // a person opened EdgeSlicer here: they can see to it
        if (registered && attention && m_wl_disp_attention.empty()) {
            m_wl_disp_attention = attention_reason.empty() ? std::string("it asked for attention") : attention_reason;
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List hidden dispatcher pid " << mine << " asked for attention (" << m_wl_disp_attention
                                       << "); no other is started until an EdgeSlicer window is opened on this PC";
        }
        block = WorkListDispatcher::spawn_block(conf_read, conf_read && WorkListDispatcher::setup_finished(conf_text), m_wl_disp_attention);
    } else {
        std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
        m_wl_disp_attention.clear();
    }
    m_worklist->set_dispatcher_blocked(block);

    std::lock_guard<std::mutex> lock(m_wl_disp_mutex);
    WlDispatcher& d = m_wl_disp;
    if (d.pid > 0) {
        std::uint64_t peak = 0;
        const std::uint64_t mem = wl_process_memory(d.process, &peak);
        if (mem > 0) d.mem_last = mem;
        if (peak > d.mem_peak) d.mem_peak = peak;
        if (registered && d.life.registered <= 0) {
            d.life.registered = now;
            d.mem_registered  = mem;
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List hidden dispatcher pid " << d.pid << " is up after " << (now - d.life.spawned)
                                    << " s, memory " << wl_mb(mem);
        }
        WorkListDispatcher::LifeInput in;
        in.now       = now;
        in.busy      = std::any_of(d.tickets.begin(), d.tickets.end(), [&](const std::string& t) { return m_worklist->ticket_open(t, wnow); });
        in.has_work  = need.transient;
        in.windows   = windows;
        in.attention = attention;
        in.owned     = !registered || (hidden && path.empty());
        in.memory    = d.mem_last;
        in.enabled   = enabled;
        if (in.busy || need.transient) d.life.last_work = now;
        const WorkListDispatcher::Verdict v = WorkListDispatcher::life_verdict(d.life, in);
        const std::string key = std::string(WorkListDispatcher::act_name(v.act)) + ":" + v.reason;
        if (key != d.verdict) {
            d.verdict = key;
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List hidden dispatcher pid " << d.pid << ": " << WorkListDispatcher::act_name(v.act) << " ("
                                    << v.reason << (attention && !attention_reason.empty() ? ": " + attention_reason : std::string()) << ")";
        }
        switch (v.act) {
        case WorkListDispatcher::Act::Keep: break;
        case WorkListDispatcher::Act::Disown:
            // A person showed it or opened a project in it: it is theirs now, never stopped by the hub.
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List hidden dispatcher pid " << d.pid
                                       << " was taken over by a person; the hub no longer manages it";
#ifdef _WIN32
            if (d.process) ::CloseHandle((HANDLE) d.process);
#endif
            m_wl_disp_last_end  = now;
            m_wl_disp_idle_runs = WorkListDispatcher::next_idle_runs(m_wl_disp_idle_runs, false);
            m_wl_disp_last_sig  = d.signature;
            d                   = WlDispatcher();
            break;
        case WorkListDispatcher::Act::Quit: {
            d.life.quit_asked = now;
            const long pid    = d.pid;
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List asks the hidden dispatcher pid " << pid << " to quit (" << v.reason << "), memory "
                                    << wl_mb(d.mem_last) << ", peak " << wl_mb(d.mem_peak);
            // Off this thread: a slicer that does not answer must not hold up the hub's loop. The
            // request goes to that pid's own loopback port only.
            spawn([this, pid]() {
                try { instance_quit(pid, true); } catch (...) {}
            });
            break;
        }
        case WorkListDispatcher::Act::Kill: {
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List stops the hidden dispatcher pid " << d.pid << " (" << v.reason << "), memory "
                                       << wl_mb(d.mem_last) << ", peak " << wl_mb(d.mem_peak);
#ifdef _WIN32
            // Only the process this hub started: its own handle, never a pid looked up again.
            if (d.process) {
                ::TerminateProcess((HANDLE) d.process, 1);
                ::WaitForSingleObject((HANDLE) d.process, 5000);
            }
            if (!wl_process_running(d.process, d.pid)) worklist_dispatcher_ended_locked(now, "stopped: " + v.reason);
#else
            // No handle to trust here: a pid may have been reused. It is asked to quit and its own
            // limit (SELF_LIMIT_S) ends it.
            const long pid = d.pid;
            spawn([this, pid]() {
                try { instance_quit(pid, true); } catch (...) {}
            });
#endif
            break;
        }
        }
        return;
    }

    WorkListDispatcher::SpawnInput in;
    in.now     = now;
    in.enabled = enabled;
#ifdef _WIN32
    in.supported = true;
#else
    in.supported = false;
#endif
    in.dispatch_off     = worklist_dispatch_off();
    in.windows          = windows;
    in.dispatcher_alive = orphan;
    in.wanted           = need.jobs.empty() ? std::string() : need.signature;
    in.last_end         = m_wl_disp_last_end;
    in.idle_runs        = m_wl_disp_idle_runs;
    in.last_signature   = m_wl_disp_last_sig;
    in.blocked          = block;
    const WorkListDispatcher::Spawn verdict = WorkListDispatcher::should_spawn(in);
    if (verdict != WorkListDispatcher::Spawn::Yes) {
        // Logged when it changes, and only once there is something to say (the setting is on).
        const std::string key = enabled ? std::string(WorkListDispatcher::spawn_name(verdict)) + ":" + std::to_string(need.jobs.size()) : std::string();
        if (key != m_wl_disp_last_spawn_verdict) {
            m_wl_disp_last_spawn_verdict = key;
            if (enabled && !need.jobs.empty())
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List hidden dispatcher not started (" << WorkListDispatcher::spawn_name(verdict)
                                        << (verdict == WorkListDispatcher::Spawn::Blocked ? ": " + block : std::string()) << ") for "
                                        << need.jobs.size() << " job(s) that wait for a window";
        }
        return;
    }
    m_wl_disp_last_spawn_verdict.clear();
    std::vector<std::string> args = { current_exe(), "--datadir", data_dir() };
    std::vector<std::pair<std::string, std::string>> env { { "SNORCA_NEW_INSTANCE", "1" }, { "SNORCA_HIDDEN", "1" }, { ENV_HUB_CHILD, "1" },
                                                           { WorkListDispatcher::ENV, "1" } };
    void* process = nullptr;
    void* job     = nullptr;
#ifdef _WIN32
    // Its own kill-on-close job: the dispatcher never outlives this hub (a send cut by that is found
    // in Sending at the next hub start and becomes Unknown).
    if (!m_wl_disp_job) {
        HANDLE hj = ::CreateJobObjectW(nullptr, nullptr);
        if (hj) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli = {};
            jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            ::SetInformationJobObject(hj, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli));
            m_wl_disp_job = hj;
        }
    }
    job = m_wl_disp_job;
#endif
    const long pid = spawn_process(args, env, false, job, &process);
    if (pid <= 0) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: Work List could not start a hidden dispatcher";
        m_wl_disp_last_end  = now; // the gap before trying again
        m_wl_disp_idle_runs = WorkListDispatcher::next_idle_runs(m_wl_disp_idle_runs, false);
        m_wl_disp_last_sig  = in.wanted;
        return;
    }
    d.pid          = pid;
    d.process      = process;
    d.life.spawned = now;
    d.signature    = in.wanted;
    {
        std::lock_guard<std::mutex> l2(m_mutex);
        m_recent_spawns.emplace_back(pid, now); // counts against the instance cap until it registers
    }
    std::string ids;
    for (const std::string& id : need.jobs) ids += (ids.empty() ? "" : ", ") + id;
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List started a hidden dispatcher pid " << pid << " for " << need.jobs.size() << " job(s) ("
                            << ids << "); no EdgeSlicer window was open";
}

bool HubServer::instance_window(long pid, bool show) { return instance_post(pid, std::string("/api/window?show=") + (show ? "1" : "0")).first == 200; }
bool HubServer::instance_quit(long pid, bool discard) { return instance_post(pid, std::string("/api/quit") + (discard ? "?discard=1" : "")).first == 200; }

// One spelling of the model for the Work List's checks, as the Reprint list compares them: a Bambu
// code ("C12", "O1C2-V2") becomes its name ("Bambu Lab P1S").
static void worklist_canonical_row(json& row)
{
    if (!row.is_object()) return;
    const std::string m = row.contains("model_key") && row["model_key"].is_string() && !row["model_key"].get<std::string>().empty()
                              ? row["model_key"].get<std::string>()
                              : (row.contains("model") && row["model"].is_string() ? row["model"].get<std::string>() : std::string());
    row["model_key"] = GcodeArchive::canonical_model(m, GcodeArchive::model_names());
}

// Loopback-only: the slicer instances and the hub's own page (GET /hub/) talk to these.
json HubServer::printer_row(const std::string& id)
{
    for (const json& row : worklist_rows(printers_json()))
        if (row.is_object() && row.contains("id") && row["id"].is_string() && row["id"].get<std::string>() == id) return row;
    return json();
}

// The same spelling for what a job names: the model its file was sliced for and a pool's model.
static void canonical_job_models(json& b)
{
    const auto& names = GcodeArchive::model_names();
    auto canon = [&](json& obj, const char* key) {
        if (obj.is_object() && obj.contains(key) && obj[key].is_string() && !obj[key].get<std::string>().empty())
            obj[key] = GcodeArchive::canonical_model(obj[key].get<std::string>(), names);
    };
    if (b.contains("job") && b["job"].is_object()) {
        json& j = b["job"];
        if (j.contains("sliced_for")) canon(j["sliced_for"], "printer_model");
        if (j.contains("target")) canon(j["target"], "model");
    }
    if (b.contains("target")) canon(b["target"], "model");
}

void HubServer::handle_worklist(tcp::socket& client, Request& r)
{
    const WorkList::Route route = WorkList::parse_route(r.method, r.path.substr(13));
    if (route.kind == WorkList::Route::Kind::None || !m_worklist) { respond_json(client, 404, json_error("not found")); return; }
    const WorkList::Time now = (WorkList::Time) std::time(nullptr);
    WorkList::Reply      out;
    if (route.kind == WorkList::Route::Kind::List) {
        // The tab is open: the printer rows are asked for watched status (Elegoo, Moonraker), so
        // "The plate is clear" and Start can be offered.
        m_watch_ms = now_millis();
        // PR 6: each waiting job checked against the printer rows (model, nozzle, filament; pools).
        const json rows = worklist_rows(printers_json());
        out = m_worklist->list(now, rows);
    } else if (route.kind == WorkList::Route::Kind::History) {
        out = m_worklist->history();
    } else if (route.kind == WorkList::Route::Kind::Payload) {
        out = m_worklist->payload(route.id);
    } else {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 256 * 1024)) { respond_json(client, 413, json_error("request too large")); return; }
        json b = json::parse(body, nullptr, false);
        if (b.is_discarded() || !b.is_object()) { respond_json(client, 400, json_error("bad JSON")); return; }
        canonical_job_models(b);
        // A printer-targeted job is checked against the hub's own row for that printer.
        auto target_row = [&](const json& target) {
            if (!target.is_object() || !target.contains("printer") || !target["printer"].is_string()) return json();
            return printer_row(target["printer"].get<std::string>());
        };
        switch (route.kind) {
        case WorkList::Route::Kind::Add:
            out = m_worklist->add(b, target_row(b.contains("job") && b["job"].is_object() ? b["job"].value("target", json()) : json()), "desktop", now);
            break;
        case WorkList::Route::Kind::Edit: out = m_worklist->edit(route.id, b, target_row(b.value("target", json())), now); break;
        case WorkList::Route::Kind::Move: out = m_worklist->move(route.id, b); break;
        case WorkList::Route::Kind::Remove: out = m_worklist->remove(route.id, b, now); break;
        case WorkList::Route::Kind::Pause: out = m_worklist->set_paused(b); break;
        case WorkList::Route::Kind::PlateClear: {
            const std::string id = percent_decode(route.id);
            out = m_worklist->plate_clear(id, printer_row(id), "desktop", now);
            break;
        }
        case WorkList::Route::Kind::Start: {
            long pid = 0;
            if (b.contains("instance_pid") && b["instance_pid"].is_number_integer()) pid = (long) b["instance_pid"].get<long long>();
            out = worklist_start(route.id, b, pid);
            break;
        }
        // PR 7: the auto-start switch, a paused lane and the schedule. This loopback control plane
        // (X-Hub-Secret) is the PC's own; a token / app route must pass another source and is refused.
        case WorkList::Route::Kind::Rule: {
            const std::string id = percent_decode(route.id);
            out = m_worklist->set_rule(id, b, printer_row(id), "desktop", now);
            if (out.status == 200)
                BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List automatic start " << (out.body.value("auto_start", false) ? "ON" : "off") << " for " << log_id(id);
            break;
        }
        case WorkList::Route::Kind::Resume: out = m_worklist->resume_lane(percent_decode(route.id), b, "desktop"); break;
        case WorkList::Route::Kind::Settings:
#ifndef _WIN32
            // PR 10: the hidden dispatcher is Windows-only in this version (it is tracked and stopped by
            // its process handle).
            if (b.is_object() && b.contains("hidden_dispatcher") && b["hidden_dispatcher"].is_boolean() && b["hidden_dispatcher"].get<bool>()) {
                out = WorkList::Reply{ 409, json{ { "error", "Starting a hidden EdgeSlicer for automatic jobs is not available on this system yet." },
                                                  { "code", "not_available" } } };
                break;
            }
#endif
            out = m_worklist->set_settings(b, "desktop");
            if (out.status == 200 && b.is_object() && b.contains("hidden_dispatcher"))
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List hidden dispatcher setting " << (m_worklist->hidden_dispatcher_on() ? "on" : "off");
            break;
        case WorkList::Route::Kind::Redeem: out = m_worklist->redeem(b, now); break;
        case WorkList::Route::Kind::Outcome: out = m_worklist->outcome(route.id, b, now); break;
        case WorkList::Route::Kind::HandOff: out = m_worklist->hand_off(route.id, b, now); break;
        case WorkList::Route::Kind::Requeue: out = m_worklist->requeue(route.id, b); break;
        case WorkList::Route::Kind::Printed: out = m_worklist->printed(route.id, b, now); break;
        default: respond_json(client, 404, json_error("not found")); return;
        }
        if (out.status == 200) BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List " << log_path(r.path) << " -> rev " << out.body.value("rev", 0LL);
        else BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List " << log_path(r.path) << " refused: " << out.status << " " << out.body.value("code", std::string());
    }
    respond_json(client, out.status, out.body.dump());
}

// Work List PR 5: a person's Start from the confirm sheet (the PC's tab, or since PR 9 the app). The
// hub decides and writes Sending before anything leaves the PC, then hands a single-use ticket to a
// slicer window (`prefer_pid` first, else any live one). The ticket never leaves this function in an
// answer: only the executor ever holds it.
WorkList::Reply HubServer::worklist_start(const std::string& job_id, const json& b, long prefer_pid)
{
    if (worklist_dispatch_off())
        return WorkList::Reply{ 409, json{ { "error", "Starting from the Work List is switched off on this PC (EDGE_WORKLIST_NO_DISPATCH)." },
                                           { "code", "dispatch_off" } } };
    const WorkList::Time now = (WorkList::Time) std::time(nullptr);
    // Which printer: the job's own target, or the one named for a pool job.
    std::string printer = b.value("printer", std::string());
    if (printer.empty())
        for (const WorkList::Job& j : m_worklist->snapshot().jobs)
            if (j.id == job_id) printer = j.target_printer;
    // The row is at most one poll (10 s) old: the open tab (or the app's list) keeps the rows watched.
    const json rows = worklist_rows(printers_json());
    const json row  = printer.empty() ? json() : printer_row(printer);
    // PR 12: a send through the Snapmaker cloud goes to the window whose Device tab has that session, and
    // to no other: another window's session is another printer's, or none.
    bool only = false;
    if (row.is_object() && row.value("route", std::string()) == "cloud") {
        only       = true;
        prefer_pid = row.contains("instance") && row["instance"].is_number_integer() ? (long) row["instance"].get<long long>() : 0;
    }
    // PR 10: a person's Start goes to a window a person can see, never to the hidden dispatcher.
    WorkList::Reply out = m_worklist->start(job_id, b, row, (!only || prefer_pid > 0) && worklist_executor_available(prefer_pid, true), now, rows);
    if (out.status == 200) {
        const std::string ticket = out.body.value("ticket", std::string());
        std::string       why;
        if (!worklist_dispatch(prefer_pid, ticket, why, only, true)) {
            m_worklist->dispatch_undelivered(ticket, why, (WorkList::Time) std::time(nullptr));
            out = WorkList::Reply{ 503, json{ { "error", why }, { "code", "not_delivered" } } };
        } else {
            out.body["delivered"] = true;
        }
    }
    out.body.erase("ticket"); // only the executor ever holds it
    return out;
}

// Work List PR 9 (design section 8, D13): the app's routes, under the token plane. Only what
// WorkList::Phone allows reaches the store, with a body rebuilt from the keys the phone may set;
// the auto-start switch, Resume lane, quiet hours, adding files, Hand off and "It printed" answer
// 403 pc_only, and the executor's routes (ticket, outcome, payload) do not exist here (404).
void HubServer::handle_worklist_phone(tcp::socket& client, Request& r, const std::string& rest)
{
    const WorkList::Phone::Gate gate = WorkList::Phone::route(r.method, rest);
    if (gate.status != 200) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List (phone) " << r.method << " /worklist" << log_path(rest) << " refused: " << gate.status << " " << gate.code;
        respond_json(client, gate.status, json{ { "error", gate.text }, { "code", gate.code } }.dump());
        return;
    }
    if (!m_worklist) { respond_json(client, 404, json{ { "error", "The Work List is not available on this PC." }, { "code", "not_found" } }.dump()); return; }
    const WorkList::Route& route = gate.route;
    const WorkList::Time   now   = (WorkList::Time) std::time(nullptr);
    auto rows_now = [this]() { return worklist_rows(printers_json()); };
    WorkList::Reply out;
    if (route.kind == WorkList::Route::Kind::List) {
        // The app's list is open: the rows are asked for watched status, as for the PC's tab, so
        // "Plate is clear" and Start can be offered from the phone.
        m_watch_ms = now_millis();
        const json rows = rows_now();
        out = m_worklist->list(now, rows);
        if (out.status == 200) out.body = WorkList::Phone::list(out.body, rows, now);
    } else if (route.kind == WorkList::Route::Kind::History) {
        out = m_worklist->history();
    } else {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const json in = json::parse(body.empty() ? std::string("{}") : body, nullptr, false);
        if (in.is_discarded() || !in.is_object()) { respond_json(client, 400, json{ { "error", "bad JSON" }, { "code", "bad_request" } }.dump()); return; }
        json                  b;
        const WorkList::Reply shaped = WorkList::Phone::body(route.kind, in, b);
        if (shaped.status != 200) { respond_json(client, shaped.status, shaped.body.dump()); return; }
        if (!route.id.empty() && route.kind != WorkList::Route::Kind::PlateClear) {
            const WorkList::Document doc = m_worklist->snapshot();
            const WorkList::Job*     job = nullptr;
            for (const WorkList::Job& j : doc.jobs)
                if (j.id == route.id) job = &j;
            const WorkList::Reply g = WorkList::Phone::job_gate(route.kind, job);
            if (g.status != 200) { respond_json(client, g.status, g.body.dump()); return; }
        }
        switch (route.kind) {
        case WorkList::Route::Kind::Edit: out = m_worklist->edit(route.id, b, json(), now); break; // hold only: no target
        case WorkList::Route::Kind::Move: out = m_worklist->move(route.id, b); break;
        case WorkList::Route::Kind::Remove: out = m_worklist->remove(route.id, b, now); break;
        case WorkList::Route::Kind::Requeue: out = m_worklist->requeue(route.id, b); break;
        case WorkList::Route::Kind::Pause: out = m_worklist->set_paused(b); break;
        case WorkList::Route::Kind::PlateClear: {
            const std::string id = percent_decode(route.id);
            if (id.empty() || id.size() > 200 || id.find('/') != std::string::npos) {
                respond_json(client, 404, json{ { "error", "The PC does not know this printer." }, { "code", "unknown_printer" } }.dump());
                return;
            }
            m_watch_ms = now_millis();
            out = m_worklist->plate_clear(id, printer_row(id), "phone", now);
            break;
        }
        case WorkList::Route::Kind::Start:
            m_watch_ms = now_millis();
            out = worklist_start(route.id, b, 0); // any live window; the phone never picks one
            break;
        default: respond_json(client, 404, json{ { "error", "No such Work List route." }, { "code", "not_found" } }.dump()); return;
        }
        if (out.status == 200) BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List (phone) " << log_path(r.path.substr(r.path.find("/worklist"))) << " -> rev " << out.body.value("rev", 0LL);
        else BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List (phone) " << log_path(r.path.substr(r.path.find("/worklist"))) << " refused: " << out.status << " " << out.body.value("code", std::string());
    }
    // A stale rev answers the current list: the phone's view of it.
    if (out.body.is_object() && out.body.contains("list") && out.body["list"].is_object())
        out.body["list"] = WorkList::Phone::list(out.body["list"], rows_now(), now);
    out.body.erase("ticket");
    respond_json(client, out.status, out.body.dump());
}

void HubServer::handle_hub(tcp::socket& client, Request& r)
{
    if (r.path.compare(0, 13, "/hub/worklist") == 0 && (r.path.size() == 13 || r.path[13] == '/')) {
        handle_worklist(client, r);
        return;
    }
    if (r.path == "/hub/info" && r.method == "GET") {
        // Never the blocking remote_state(false) here: every slicer's "is the hub there?" probe
        // lands on this route with a short timeout, and a stale cache used to make it wait for two
        // tailscale CLI runs (up to 15 s each) - long enough for the probe to give up and report
        // a running hub as gone (the Home tab's false "not running", 2026-09-23).
        if (!s_private_hub) remote_state_nowait();
        respond_json(client, 200, info_json().dump());
    } else if (r.path == "/hub/remote" && r.method == "POST") {
        // ?on=1|0 turns Tailscale Serve for this hub on or off; ?add= / ?remove= edit the allow-list.
        const std::string on = query_param(r.query, "on");
        remote_logins(percent_decode(query_param(r.query, "add")), percent_decode(query_param(r.query, "remove")));
        std::string error;
        if (on == "1" || on == "0") set_remote(on == "1", error);
        else write_hub_json();
        remote_state(true);
        json j = info_json();
        // A refused toggle reports the classifier's own sentence (set_remote uses it too), so the
        // card shows the same wording whether it got there by failing a toggle or by simply
        // looking. `access.message` is what hub.html draws; `error` stays for older readers.
        if (!error.empty()) {
            j["remote"]["error"]             = error;
            j["remote"]["access"]["message"] = error;
            if (j["remote"]["access"].value("state", std::string()) == "ready") j["remote"]["access"]["state"] = "error";
            if (j["remote"]["access"].value("action", std::string()).empty()) j["remote"]["access"]["action"] = "Try again";
        }
        respond_json(client, error.empty() ? 200 : 409, j.dump());
    } else if ((r.path == "/hub/" || r.path == "/hub/index.html") && r.method == "GET") {
        // The page gets the per-run secret and sends it back as X-Hub-Secret on every call.
        std::string page, secret;
        if (!serve_web_asset(client, "hub.html", page, "X-Frame-Options: DENY\r\n")) return;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            secret = m_secret;
        }
        const std::string ph = "__HUB_SECRET__";
        for (size_t at = page.find(ph); at != std::string::npos; at = page.find(ph, at + secret.size())) page.replace(at, ph.size(), secret);
        respond(client, 200, "text/html; charset=utf-8", page, "X-Frame-Options: DENY\r\n");
    } else if (r.path == "/hub/onvif" && r.method == "GET") {
        const auto res = onvif_discover();
        respond(client, res.first, res.first == 200 ? "application/json" : "text/plain; charset=utf-8", res.second);
    } else if (r.path == "/hub/camera" && r.method == "POST") {
        // Spike: the Device tab's own live view (see register_own_camera). JSON body
        // {kind, ip, code}; the access code never travels in a URL.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("request too large")); return; }
        std::string kind, ip, code;
        try {
            const json j = json::parse(body);
            kind = j.value("kind", std::string());
            ip   = j.value("ip", std::string());
            code = j.value("code", std::string());
        } catch (...) { respond_json(client, 400, json_error("bad JSON")); return; }
        const auto res = register_own_camera(kind, ip, code);
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/qrcode.js" && r.method == "GET") {
        std::string js;
        if (serve_web_asset(client, "qrcode.js", js)) respond(client, 200, "application/javascript", js);
    } else if (r.path == "/hub/instances" && r.method == "GET") {
        respond_json(client, 200, instances_json().dump());
    } else if (r.path == "/hub/new" && r.method == "POST") {
        const int open = instances_in_flight();
        if (open >= MAX_INSTANCES) {
            respond_json(client, 429, json_error("too many slicer windows are open (" + std::to_string(open) + " of " +
                                                 std::to_string(MAX_INSTANCES) + "); close one first"));
            return;
        }
        const long pid = spawn_slicer("", query_param(r.query, "hidden") == "1");
        json j;
        j["ok"]  = pid > 0;
        j["pid"] = pid;
        respond_json(client, pid > 0 ? 200 : 500, pid > 0 ? j.dump() : json_error("could not start a slicer"));
    } else if (r.path == "/hub/cameras" && r.method == "GET") {
        // The cameras the app added (derived cameras), for the hub page. Never part of /hub/state.
        respond_json(client, 200, json{ { "cameras", derived_json() } }.dump());
    } else if (r.path == "/hub/cameras" && r.method == "DELETE") {
        const bool gone = remove_derived(percent_decode(query_param(r.query, "id")));
        respond_json(client, gone ? 200 : 404, gone ? json{ { "ok", true }, { "cameras", derived_json() } }.dump() : json_error("no such camera"));
    } else if (r.path == "/hub/cameras/discover" && r.method == "GET") {
        // The Stream tab's "+ Discovered" list: printers the hub could add a camera for. No address, no code.
        respond_json(client, 200, discover_cameras_json().dump());
    } else if (r.path == "/hub/cameras/keep" && r.method == "POST") {
        // "Keep in Stream tab" (hub page) and "+ Discovered" (Stream tab): JSON body {ids: [printer id, ...]}.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("request too large")); return; }
        std::vector<std::string> ids;
        try {
            const json j = json::parse(body);
            for (const auto& v : j.value("ids", json::array()))
                if (v.is_string() && !v.get<std::string>().empty() && v.get<std::string>().size() <= 200) ids.push_back(v.get<std::string>());
        } catch (...) { respond_json(client, 400, json_error("bad JSON")); return; }
        if (ids.size() > (size_t) MAX_CACHED_PRINTERS) {
            respond_json(client, 400, json_error("Too many printers in one request (at most " + std::to_string(MAX_CACHED_PRINTERS) + ")."));
            return;
        }
        if (ids.empty()) { respond_json(client, 400, json_error("no printers named")); return; }
        json results = json::array();
        bool any     = false;
        for (const std::string& id : ids) {
            results.push_back(keep_camera(id));
            any = any || results.back().value("ok", false);
        }
        respond_json(client, 200, json{ { "ok", any }, { "results", results } }.dump());
    } else if (r.path == "/hub/state" && r.method == "GET") {
        // The camera list as last saved, for a Stream tab to open with. Each window's page runs
        // on its own port (13618 or the next free one), so its localStorage is its own; the hub
        // is the one copy they all share.
        std::string state;
        long long   rev = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            state = m_state;
            rev   = m_state_rev;
        }
        respond_json(client, 200, Testing::state_with_rev(state, rev));
    } else if (r.path == "/hub/state" && r.method == "POST") {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4 * 1024 * 1024)) { respond_json(client, 413, json_error("state too large")); return; }
        // A save that names the revision it was made from is refused when the list has moved on
        // since (another window saved, or a camera was kept from the hub page): the page reads the
        // list again and re-applies its change. A save with no revision (an older page) is taken.
        Testing::StatePost post;
        long long          rev = 0;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            post = Testing::state_post(body, m_state_rev);
            if (post.ok) {
                m_state = post.state;
                ++m_state_rev;
                m_derive_failures.clear(); // a Stream-tab camera added for a refused printer answers at once
            }
            rev = m_state_rev;
        }
        if (!post.ok) {
            respond_json(client, 409, json{ { "error", "The camera list changed since this window read it." }, { "code", "stale" }, { "rev", rev } }.dump());
            return;
        }
        save_streams_file();
        register_streams();
        respond_json(client, 200, json{ { "ok", true }, { "rev", rev } }.dump());
    } else if (r.path == "/hub/event" && r.method == "POST") {
        // A slicer instance's watcher (RemoteEvents) handing over one printer event. Same shape as
        // /hub/state: loopback, the per-run secret, JSON. The hub assigns the id and the time.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, MAX_API_BODY)) { respond_json(client, 413, json_error("event too large")); return; }
        json e;
        try {
            e = json::parse(body);
        } catch (...) {
            respond_json(client, 400, json_error("the event is not JSON"));
            return;
        }
        if (!e.is_object()) { respond_json(client, 400, json_error("the event must be an object")); return; }
        accept_event(e);
        respond_json(client, 200, e.dump());
    } else if (r.path == "/hub/events" && r.method == "GET") {
        respond_json(client, 200, events_json(std::atoi(query_param(r.query, "since").c_str())).dump());
    } else if (r.path == "/hub/printers" && r.method == "GET") {
        // The remembered rows, as /summary builds on them: the slicer's Printers tab adds the
        // leftovers (configured: false) to its own cards so they can be forgotten there too.
        json j;
        j["printers"] = printers_json();
        respond_json(client, 200, j.dump());
    } else if (r.path.compare(0, 14, "/hub/printers/") == 0 && r.method == "POST" && r.path.size() > 21 &&
               r.path.compare(r.path.size() - 7, 7, "/forget") == 0) {
        // The same forget as the phone plane's POST /r/<token>/printers/<id>/forget.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("request too large")); return; }
        const std::string id = percent_decode(r.path.substr(14, r.path.size() - 21));
        if (id.empty() || id.size() > 200 || id.find('/') != std::string::npos) { respond_json(client, 404, json_error("no such printer")); return; }
        // ?removed=1: the Printers tab's "Remove printer" just deleted it at its source.
        const auto res = forget_printer(id, query_param(r.query, "removed") == "1");
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/phone" && r.method == "POST") {
        set_phone(query_param(r.query, "on") == "1", query_param(r.query, "token") /* only used by a hub with no link yet */);
        respond_json(client, 200, info_json().dump());
    } else if (r.path == "/hub/newlink" && r.method == "POST") {
        // The one route that replaces the phone link. Everything saved from the old one stops
        // working, so the hub page and the tray both ask the person before calling it.
        // ?forget_known=1: also stop every phone that could reconnect by itself on the LAN (the
        // choice to make when the link is replaced because a phone was lost or given away).
        // Forgotten first, so no known phone can reconnect between the two steps.
        if (query_param(r.query, "forget_known") == "1") forget_known_devices();
        new_link();
        respond_json(client, 200, info_json().dump());
    } else if (r.path == "/hub/discover" && r.method == "GET") {
        respond_json(client, 200, discover_json().dump());
    } else if (r.path == "/hub/discover" && r.method == "POST") {
        // {"lan_pairing": bool, "reconnect_known": bool} - either or both.
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("request too large")); return; }
        try {
            const json in = json::parse(body);
            if (in.contains("lan_pairing") && in["lan_pairing"].is_boolean()) set_lan_pairing(in["lan_pairing"].get<bool>());
            if (in.contains("reconnect_known") && in["reconnect_known"].is_boolean()) set_reconnect_known(in["reconnect_known"].get<bool>());
        } catch (...) { respond_json(client, 400, json_error("the body must be JSON")); return; }
        respond_json(client, 200, discover_json().dump());
    } else if (r.path == "/hub/discover/decide" && r.method == "POST") {
        // {"id": "<request id>", "allow": bool} - the same answer as the PC prompt's buttons.
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("request too large")); return; }
        std::string id;
        bool        allow = false;
        try {
            const json in = json::parse(body);
            id    = in.value("id", std::string());
            allow = in.value("allow", false);
        } catch (...) { respond_json(client, 400, json_error("the body must be JSON")); return; }
        if (!pair_decide(id, allow, "the control plane")) { respond_json(client, 404, json_error("no such pending request")); return; }
        respond_json(client, 200, discover_json().dump());
    } else if (r.path == "/hub/discover/forget" && r.method == "POST") {
        // {"key": "<p256dh>"} or {"all": true} - phones that may no longer reconnect by themselves.
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("request too large")); return; }
        try {
            const json in = json::parse(body);
            if (in.value("all", false)) forget_known_devices();
            else forget_known_device(in.value("key", std::string()));
        } catch (...) { respond_json(client, 400, json_error("the body must be JSON")); return; }
        write_hub_json();
        respond_json(client, 200, discover_json().dump());
    } else if (r.path == "/hub/notify" && r.method == "GET") {
        // Every credential here (an ntfy topic, a Pushover key, a webhook's secret path) comes
        // back masked to its last four characters. This route lives on the admin listener, so
        // the phone origin cannot reach it at all.
        respond_json(client, 200, RemoteNotify::masked_json().dump());
    } else if (r.path == "/hub/notify" && r.method == "POST") {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 64 * 1024)) { respond_json(client, 413, json_error("that is too large for a destination")); return; }
        const auto res = RemoteNotify::configure(body);
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/notify" && r.method == "DELETE") {
        const auto res = RemoteNotify::remove(query_param(r.query, "id"));
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/notify/test" && r.method == "POST") {
        update_notify_link();
        const auto res = RemoteNotify::test(query_param(r.query, "id"), "");
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/hms/override" && r.method == "POST") {
        // Record our own description for an error code. This is the capture path behind the
        // eventual "describe this error" button: the phone sees a code with no sentence, the
        // owner types what the printer's screen said, and every surface shows it from then on.
        // Same shape as --hms-add, and it writes the same user overlay.
        // {"code":"0C00010000020015","text":"...","lang":"en","model":"31B","note":"...","force":false}
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 64 * 1024)) { respond_json(client, 413, json_error("that is too large for a description")); return; }
        json in;
        try {
            in = json::parse(body.empty() ? "{}" : body);
        } catch (const std::exception&) {
            respond_json(client, 400, json_error("that is not json"));
            return;
        }
        if (!in.is_object()) { respond_json(client, 400, json_error("expected a json object")); return; }
        HMSQuery* q = wxGetApp().get_hms_query();
        if (!q) { respond_json(client, 503, json_error("the error-code lookup is not ready yet")); return; }
        std::string err;
        const bool  ok = q->add_override(in.value("code", std::string()), in.value("text", std::string()),
                                         in.value("lang", std::string("en")), in.value("model", std::string("*")),
                                         in.value("source", std::string("recorded from the hub")),
                                         in.value("note", std::string()), in.value("force", false), err);
        if (!ok) { respond_json(client, 400, json_error(err)); return; }
        std::string normalized;
        HMSQuery::is_valid_code(in.value("code", std::string()), normalized);
        json out;
        out["ok"]   = true;
        out["code"] = normalized;
        // What the surfaces will show for it now, so the caller can confirm the capture landed.
        out["description"] = std::string(q->describe_error(in.value("model", std::string()), normalized).ToUTF8().data());
        out["file"]        = HMSQuery::user_override_path();
        respond_json(client, 200, out);
    } else if (r.path == "/hub/hms/reload" && r.method == "POST") {
        // Re-read both overlay files now, for an edit made outside the app. The lookup also
        // notices an mtime change by itself, so this is a convenience rather than a requirement.
        if (HMSQuery* q = wxGetApp().get_hms_query()) q->reload_overrides();
        json out;
        out["ok"] = true;
        respond_json(client, 200, out);
    } else if (r.path == "/hub/push" && r.method == "GET") {
        // The phones that subscribed to Web Push, each one masked to the push service it uses and
        // the tail of its endpoint. The VAPID public key is here because it is public by design;
        // the private half of that pair never leaves settings.json.
        respond_json(client, 200, WebPush::masked_json().dump());
    } else if (r.path == "/hub/push" && r.method == "DELETE") {
        const auto res = WebPush::remove(query_param(r.query, "id"));
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/push/options" && r.method == "POST") {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = WebPush::set_options(body);
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/push/test" && r.method == "POST") {
        // Sent on this thread to every subscribed phone, with no retries: somebody is watching
        // the page for the answer, and a dead endpoint should show as itself.
        update_notify_link();
        const auto res = WebPush::test("");
        write_hub_json(); // a test can prune a subscription the push service says is gone
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/push/debug" && r.method == "POST") {
        // Only answers at all with SNORCA_DEBUG_ROUTES=1 (WebPush::debug_op checks): the gate
        // cross-checks this hub's RFC 8291 and VAPID output against Python and the RFC's own
        // test vectors, and there is no reason for a shipped hub to expose its primitives.
        std::string body;
        if (!read_small_body(client, r, body, 64 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = WebPush::debug_op(body);
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush" && r.method == "GET") {
        // The devices the native app registered, each masked to its platform, label and the last
        // four of its token - plus whether each provider could send right now and, when it could
        // not, why in a sentence. The .p8 and the service account appear here only as "has_key".
        respond_json(client, 200, AppPush::masked_json().dump());
    } else if (r.path == "/hub/apppush" && r.method == "DELETE") {
        const std::string removed_key = AppPush::device_key_for_id(query_param(r.query, "id"));
        const auto res = AppPush::remove(query_param(r.query, "id"));
        if (res.first == 200) {
            forget_known_device(removed_key); // removed on the PC: no reconnect without the prompt
            write_hub_json();
        }
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush/options" && r.method == "POST") {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        // Larger than the Web Push options cap because a pasted .p8 or service-account JSON can
        // legitimately be a couple of kilobytes.
        if (!read_small_body(client, r, body, 64 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = AppPush::set_options(body);
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush/test" && r.method == "POST") {
        // Sent on this thread to every registered device, with no retries: somebody is watching
        // the page for the answer, and each result names the host it reached so an APNs
        // environment mismatch is diagnosable from here rather than from a debugger.
        const auto res = AppPush::test();
        write_hub_json(); // a test can prune a device the platform says is gone
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush/hosted/check" && r.method == "POST") {
        // The hub page's "Check": /healthz on the push service and, when asked, /v1/quota (which
        // also registers this hub on first use) - synchronously, somebody is watching for it.
        std::string body;
        if (!read_small_body(client, r, body, 4 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = AppPush::hosted_check(body);
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush/hosted/unregister" && r.method == "POST") {
        // The push service forgets this hub's id, key and counters. It is registered again by the
        // next push, so this is "forget me now", not an off switch (that is the mode).
        const auto res = AppPush::hosted_unregister();
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/apppush/debug" && r.method == "POST") {
        // Only answers at all with SNORCA_DEBUG_ROUTES=1 (AppPush::debug_op checks).
        std::string body;
        if (!read_small_body(client, r, body, 64 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = AppPush::debug_op(body);
        respond_json(client, res.first, res.second);
    } else if (r.path == "/hub/quit" && r.method == "POST") {
        respond_json(client, 200, "{\"ok\":true}");
        request_quit("request");
    } else if (r.path.compare(0, 15, "/hub/instances/") == 0 && r.method == "POST") {
        // /hub/instances/<pid>/window?show=1|0, /hub/instances/<pid>/quit[?discard=1] and
        // /hub/instances/<pid>/attention/clear (the hub page's Dismiss)
        const std::string rest  = r.path.substr(15);
        const size_t      slash = rest.find('/');
        const long        pid   = std::atol(rest.substr(0, slash).c_str());
        const std::string sub   = slash == std::string::npos ? "" : rest.substr(slash);
        if (sub == "/window") {
            auto res = instance_post(pid, std::string("/api/window?show=") + (query_param(r.query, "show") == "0" ? "0" : "1"));
            respond_json(client, res.first, res.second);
        } else if (sub == "/attention/clear") {
            auto res = instance_post(pid, "/api/attention/clear");
            respond_json(client, res.first, res.second);
        } else if (sub == "/quit") {
            auto res = instance_post(pid, std::string("/api/quit") + (query_param(r.query, "discard") == "1" ? "?discard=1" : ""));
            respond_json(client, res.first, res.second);
        } else {
            respond_json(client, 404, json_error("no such hub route"));
        }
    } else {
        respond_json(client, 404, json_error("no such hub route"));
    }
}

// The phone reaches a slicer instance's API through /r/<token>/i/<pid>/api/..., and used to reach
// *all* of it: whatever route the instance grew next was exposed the day it was written. This is
// the explicit list instead, one entry per route of the manifest in RemoteAccess::handle_api, so a
// new instance route is opt-in. /api/debug/* is deliberately not here - it is the PC's own back
// door and is not in the manifest either. test_hardening.py compares the two and fails on drift.
static bool instance_api_allowed(const std::string& method, const std::string& sub)
{
    const bool get = method == "GET", post = method == "POST", del = method == "DELETE";
    // DELETE is only ever the G-code archive's; every other route below answers get/post alone, so
    // a DELETE at one of them still falls through to false.
    if (!get && !post && !del) return false;
    auto is_index = [](const std::string& s) {
        return !s.empty() && s.size() <= 9 && s.find_first_not_of("0123456789") == std::string::npos;
    };
    // PR D (arrange): the instances on no plate. A name, not an index, so it is matched here,
    // before the index check below turns it away.
    if (sub == "/api/plates/loose") return get;
    if (sub == "/api/plates/add") return post; // PR G: the toolbar's Add plate
    // /api/plates/<index>/<what> and /api/jobs/<id>
    if (sub.compare(0, 12, "/api/plates/") == 0) {
        const std::string  rest  = sub.substr(12);
        const size_t       slash = rest.find('/');
        if (slash == std::string::npos || !is_index(rest.substr(0, slash))) return false;
        const std::string what = rest.substr(slash);
        if (what == "/send") return post; // send the sliced plate to a printer (RemoteSend)
        if (what == "/send/preview") return post; // slice_v1: that send's mapping sheet, nothing sent
        if (what == "/arrange" || what == "/orient") return post; // PR D: arrange / orient that plate (or all)
        if (what == "/prime_tower") return post; // slice_prime_tower: move that plate's prime tower
        if (what == "/delete" || what == "/rename" || what == "/bed_type") return post; // PR G: plate edits
        return get && (what == "/thumbnail.png" || what == "/layout" || what == "/preview" ||
                       what == "/preview.png" || what == "/preview/status" ||
                       what == "/preview/legend" || what == "/preview/layers" || // PR E: preview v2
                       what == "/result"); // slice_v1: results detail and warnings
    }
    if (sub.compare(0, 10, "/api/jobs/") == 0) {
        const std::string rest  = sub.substr(10);
        const size_t      slash = rest.find('/');
        if (slash == std::string::npos) return get && is_index(rest);
        // slice_v1: cancel a running slice job
        return post && is_index(rest.substr(0, slash)) && rest.substr(slash) == "/cancel";
    }
    // /api/printers/<id>/control - <id> is a Bambu dev_id, the literal "host" / "connect" or a LAN
    // Snapmaker's sm:<id> (hence the colon and the percent escape the page makes of it), so this
    // segment is a name, not an index; keep it to what a printer id can hold and nothing else. The
    // page sends it through encodeURIComponent, so a percent escape is part of that (the instance
    // decodes it); a slash is not, encoded or otherwise, so this stays one segment.
    // The same id also names whose timelapses: GET /api/printers/<id>/timelapses (the list),
    // .../timelapses/thumbnail?name= and .../timelapses/video?name= (the file name is a query value,
    // checked by the instance, so the path stays this closed set).
    // And GET /api/printers/<id>/objects, the objects of its running print (skip objects v1).
    if (sub.compare(0, 14, "/api/printers/") == 0) {
        const std::string rest  = sub.substr(14);
        const size_t      slash = rest.find('/');
        if (slash == std::string::npos) return false;
        const std::string what = rest.substr(slash);
        const bool        ok   = (what == "/control" && post) ||
                                 ((what == "/timelapses" || what == "/timelapses/thumbnail" || what == "/timelapses/video") && get) ||
                                 (what == "/objects" && get); // skip objects v1: the running print's objects
        if (!ok) return false;
        const std::string id = rest.substr(0, slash);
        if (id.empty() || id.size() > 64) return false;
        if (id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.:%") != std::string::npos) return false;
        return id.find("%2f") == std::string::npos && id.find("%2F") == std::string::npos;
    }

    // /api/archive/<id> (GET the record, DELETE it), /api/archive/<id>/thumbnail.png, the stage 2
    // pair /api/archive/<id>/send and /api/archive/<id>/delete, and a Bambu reprint's mapping
    // sheet /api/archive/<id>/preview. The id is a name the
    // archive itself made: letters, digits, dot, dash and underscore, one segment, nothing to
    // decode - checked here before it reaches a file system, and again by GcodeArchive::find.
    if (sub.compare(0, 13, "/api/archive/") == 0) {
        const std::string rest  = sub.substr(13);
        const size_t      slash = rest.find('/');
        const std::string id    = slash == std::string::npos ? rest : rest.substr(0, slash);
        if (id.empty() || id.size() > 200) return false;
        if (id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos) return false;
        if (id == "." || id == "..") return false;
        if (slash == std::string::npos) return get || del;
        const std::string what = rest.substr(slash);
        if (what == "/thumbnail.png") return get;
        if (what == "/send" || what == "/delete" || what == "/preview") return post;
        return false;
    }

    // paint_v1 (H1, the read side of tablet paint sessions): the object list, opening a session and
    // a session's state, one volume's mesh and its painting (volume= / rev= are query values). The
    // session id is 16 lowercase hex characters the instance made; nothing else reaches it.
    if (sub == "/api/paint/objects")  return get;
    if (sub == "/api/paint/sessions") return post;
    if (sub.compare(0, 20, "/api/paint/sessions/") == 0) {
        const std::string rest  = sub.substr(20);
        const size_t      slash = rest.find('/');
        const std::string id    = slash == std::string::npos ? rest : rest.substr(0, slash);
        if (id.size() != 16 || id.find_first_not_of("0123456789abcdef") != std::string::npos) return false;
        const std::string what = slash == std::string::npos ? std::string() : rest.substr(slash);
        // /spray: paint_v1_spray, the part's Airbrush field (the POST is the hub's own spooled route).
        return get && (what.empty() || what == "/mesh" || what == "/paint" || what == "/spray");
    }

    if (sub == "/api" || sub == "/api/")             return get;
    if (sub == "/api/info")                          return get;
    if (sub == "/api/window")                        return get || post;
    if (sub == "/api/quit")                          return post;
    if (sub == "/api/attention/clear")               return post;
    if (sub == "/api/project/open")                  return post;
    if (sub == "/api/plates")                        return get;
    if (sub == "/api/objects/transform")             return post;
    if (sub == "/api/objects/printable")             return post; // PR D: the object list's Printable toggle
    if (sub == "/api/undo")                          return post; // PR D: one undo step (expect= guards it)
    if (sub == "/api/objects/delete")                return post; // PR G: delete an object or one instance
    if (sub == "/api/objects/duplicate")             return post; // PR G: Clone
    if (sub == "/api/project/save")                  return post; // PR G: Save project
    if (sub == "/api/printers")                      return get;
    if (sub == "/api/snapmaker/devices")             return get;
    if (sub == "/api/snapmaker/add")                 return post;
    if (sub == "/api/snapmaker/remove")              return post;
    if (sub == "/api/snapmaker/connect")             return post;
    if (sub == "/api/snapmaker/disconnect")          return post;
    if (sub == "/api/slice")                         return post;
    if (sub == "/api/events")                        return get;
    if (sub == "/api/jobs")                          return get;
    if (sub == "/api/presets")                       return get;
    if (sub == "/api/presets/select")                return post;
    if (sub == "/api/presets/filament_color")        return post;
    if (sub == "/api/presets/filament_add")          return post;
    if (sub == "/api/settings/process")              return get || post;
    if (sub == "/api/settings/process/revert")       return post;
    if (sub == "/api/settings/process/save")         return post;
    if (sub == "/api/settings/filament")             return get || post; // PR F: index= in the query
    if (sub == "/api/settings/filament/revert")      return post;
    if (sub == "/api/settings/filament/save")        return post;
    if (sub == "/api/presets/filament_remove")       return post;
    if (sub == "/api/archive")                       return get;
    return false;
}

bool Testing::instance_api_allowed(const std::string& method, const std::string& sub)
{
    return RemoteHub::instance_api_allowed(method, sub);
}

void HubServer::handle_phone(tcp::socket& client, Request& r, const std::string& rest)
{
    // ---- what the native app asks for (EdgeSlicer app phase 3 follow-ups 1-4 and 6) ----
    // All three answer from what this process knows, with no live slicer instance involved. That is
    // the requirement: the app's Devices screen used to be able to say nothing at all with the
    // slicer closed, because the printers were only reachable through /i/<pid>/api/printers.
    if (r.method == "GET" && (rest == "/summary" || rest == "/summary/")) {
        m_watch_ms = now_millis();
        respond_json(client, 200, summary_json().dump());
        return;
    }
    // GET/POST /worklist... (PR 9, feature work_list): the Work List for the app (handle_worklist_phone).
    if (rest == "/worklist" || rest.compare(0, 10, "/worklist/") == 0) {
        handle_worklist_phone(client, r, rest.substr(9));
        return;
    }
    if (r.method == "GET" && (rest == "/pair" || rest == "/pair/")) {
        // r.ts_login / r.fwd_proto are only ever set here by a loopback peer (Tailscale Serve);
        // the caller clears them for anybody else.
        respond_json(client, 200, pair_json(!r.ts_login.empty() && r.fwd_proto == "https").dump());
        return;
    }
    // GET /printers/<id>/thumbnail.png - the running job's picture for one printer, out of the
    // G-code archive's sidecars. The id is whatever /api/printers calls the printer, so it is
    // percent-decoded and then only ever compared against what a sidecar says; nothing from the
    // request reaches a file name (printer_thumbnail() builds the path from the sidecar's own id).
    // POST /printers/<id>/forget - drop a remembered printer row the slicer no longer has (a test
    // printer, a printer removed while the hub was not looking). JSON content type like every
    // other POST here (a cross-site form cannot send one without a preflight); the body is ignored.
    // 409 while the printer is still set up in the slicer: it would be back at the next poll.
    if (r.method == "POST" && rest.compare(0, 10, "/printers/") == 0 && rest.size() > 17 &&
        rest.compare(rest.size() - 7, 7, "/forget") == 0) {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("that is too large")); return; }
        const std::string id = percent_decode(rest.substr(10, rest.size() - 17));
        if (id.empty() || id.size() > 200 || id.find('/') != std::string::npos) { respond_json(client, 404, json_error("no such printer")); return; }
        const auto res = phone_remove_printer(id);
        respond_json(client, res.first, res.second);
        return;
    }
    // POST /printers/<id>/camera - the app asks the hub for this printer's camera when no Stream-tab
    // camera watches it (tests/design_app_add_camera.md). Only the printer id comes from the phone;
    // the camera is derived from the hub's own row (Testing::derive_camera), kept in memory and
    // listed in /state like a Stream-tab camera. Same JSON content-type rule as /forget.
    if (r.method == "POST" && rest.compare(0, 10, "/printers/") == 0 && rest.size() > 17 &&
        rest.compare(rest.size() - 7, 7, "/camera") == 0) {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4096)) { respond_json(client, 413, json_error("that is too large")); return; }
        const std::string id = percent_decode(rest.substr(10, rest.size() - 17));
        if (id.empty() || id.size() > 200 || id.find('/') != std::string::npos) {
            respond_json(client, 404, json{ { "error", "The PC does not know this printer." }, { "code", "no_printer" } }.dump());
            return;
        }
        m_watch_ms = now_millis();
        const auto res = phone_derive_camera(id);
        if (res.first == 429) {
            std::string retry = "60";
            try { retry = std::to_string(json::parse(res.second).value("retry_after", 60LL)); } catch (...) {}
            respond(client, 429, "application/json", res.second, "Retry-After: " + retry + "\r\n");
        } else {
            respond_json(client, res.first, res.second);
        }
        return;
    }
    if (r.method == "GET" && rest.compare(0, 10, "/printers/") == 0 && rest.size() > 10) {
        const std::string tail = rest.substr(10);
        const size_t      slash = tail.rfind('/');
        if (slash == std::string::npos || tail.substr(slash) != "/thumbnail.png") {
            respond_json(client, 404, json_error("no such route; see /api"));
            return;
        }
        const std::string id = percent_decode(tail.substr(0, slash));
        if (id.empty() || id.size() > 200) { respond_json(client, 404, json_error("no such printer")); return; }
        const std::string png = printer_thumbnail(id);
        if (png.empty()) { respond_json(client, 404, json_error("no thumbnail for this printer")); return; }
        // Never cached: the next job on the same printer has a different picture at the same URL.
        respond(client, 200, "image/png", png, "Pragma: no-cache\r\nExpires: 0\r\n");
        return;
    }
    // ---- the installable web app: manifest, icons, service worker (P2/P7) ----
    // Everything here is under /r/<token>/, which means three things at once: the token gate the
    // caller already passed is the only gate these need, the manifest's relative start_url and
    // scope resolve to this phone link by construction, and the service worker's scope is exactly
    // this link and nothing wider. A manifest fetch is credentials-omitted by default in every
    // browser - which is fine precisely because the gate is the path and not the cookie. Do not
    // "improve" that into a cookie gate.
    if (r.method == "GET" && rest == "/manifest.webmanifest") {
        std::string token;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            token = m_token;
        }
        json m;
        m["id"]               = "/r/" + token + "/";
        m["name"]             = "Edge Hub";
        m["short_name"]       = "Edge Hub";
        m["description"]      = "The cameras, printers and prints on the PC in your workshop.";
        m["start_url"]        = "./"; // resolved against this manifest's own URL, so it keeps the token
        m["scope"]            = "./";
        m["display"]          = "standalone";
        m["orientation"]      = "any";
        m["theme_color"]      = "#1f1f1f";
        m["background_color"] = "#1f1f1f";
        m["icons"]            = json::array({
            json{ { "src", "icon-192.png" }, { "sizes", "192x192" }, { "type", "image/png" }, { "purpose", "any" } },
            json{ { "src", "icon-512.png" }, { "sizes", "512x512" }, { "type", "image/png" }, { "purpose", "any" } },
            json{ { "src", "icon-512-maskable.png" }, { "sizes", "512x512" }, { "type", "image/png" }, { "purpose", "maskable" } }
        });
        respond(client, 200, "application/manifest+json", m.dump(2));
        return;
    }
    if (r.method == "GET" && (rest == "/icon-192.png" || rest == "/icon-512.png" || rest == "/icon-512-maskable.png" ||
                              rest == "/apple-touch-icon.png")) {
        // A closed set of names mapped to a closed set of files: no part of the request reaches
        // the filesystem, so there is nothing here to traverse out of.
        const char* file = rest == "/icon-192.png"          ? "Snapmaker_Orca_192px.png" :
                           rest == "/icon-512.png"          ? "Snapmaker_Orca_512px.png" :
                           rest == "/icon-512-maskable.png" ? "Snapmaker_Orca_512px_maskable.png" :
                                                              "Snapmaker_Orca_180px.png";
        const std::string png = read_file(resources_dir() + "/images/" + file);
        if (png.empty()) { respond(client, 404, "text/plain", "not found"); return; }
        respond(client, 200, "image/png", png);
        return;
    }
    // ---- the LAN probe target ----
    // 43 bytes of transparent GIF, and the only thing on the hub a page on the *other* origin can
    // ask for. The phone page uses it as an <img> beacon to find out whether the LAN hub is
    // reachable before it navigates there, because on the https (Tailscale) origin a fetch() to
    // http://<lan ip>:13640 is blocked outright as mixed content and never even reports failure.
    // An <img> is passive mixed content and gets further in some browsers - see the note in
    // stream_center.html; the beacon is best-effort and the manual switch is the reliable path.
    if (r.method == "GET" && rest == "/ping.gif") {
        static const unsigned char GIF[] = {
            0x47, 0x49, 0x46, 0x38, 0x39, 0x61, 0x01, 0x00, 0x01, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00,
            0x00, 0xFF, 0xFF, 0xFF, 0x21, 0xF9, 0x04, 0x01, 0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00,
            0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0x02, 0x02, 0x44, 0x01, 0x00, 0x3B
        };
        // Never cached: a cached hit would say "the LAN is reachable" from a train.
        respond(client, 200, "image/gif", std::string((const char*) GIF, sizeof(GIF)),
                "Pragma: no-cache\r\nExpires: 0\r\n");
        return;
    }
    if (r.method == "GET" && rest == "/sw.js") {
        // Served from under the token so its scope is /r/<token>/ - a worker served from the root
        // would claim every phone link this hub ever hands out.
        const std::string js = read_file(resources_dir() + "/web/orca/sw.js");
        if (js.empty()) { respond(client, 404, "text/plain", "not found"); return; }
        respond(client, 200, "application/javascript", js);
        return;
    }
    // ---- Web Push (P7) ----
    if (rest == "/push/key" && r.method == "GET") {
        // The application server key the page hands to PushManager.subscribe(). Public by
        // definition: it is what the push service checks our signature against.
        json j;
        j["key"] = WebPush::public_key_b64u();
        respond_json(client, 200, j.dump());
        return;
    }
    if (rest == "/push/subscription" && r.method == "POST") {
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large for a subscription")); return; }
        const auto res = WebPush::add_subscription(body);
        if (res.first == 200) write_hub_json();
        respond_json(client, res.first, res.second);
        return;
    }
    if (rest == "/push/subscription" && r.method == "DELETE") {
        // The page saying it unsubscribed. It has to name the endpoint in full, which only the
        // phone that owns it knows, and the answer is the same either way so this cannot be used
        // to find out whether some endpoint is subscribed here.
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        std::string endpoint;
        try {
            const json in = json::parse(body);
            if (in.is_object() && in.contains("endpoint") && in["endpoint"].is_string()) endpoint = in["endpoint"].get<std::string>();
        } catch (...) {}
        const auto res = WebPush::remove_subscription(endpoint);
        write_hub_json();
        respond_json(client, res.first, res.second);
        return;
    }
    // ---- native app push (EdgeSlicer app phase 1) ----
    if (rest == "/push/device" && r.method == "POST") {
        // The app registering its APNs or FCM token and the public half of the key pair it made.
        // Same shape and same caps as /push/subscription: this is a subscription, with a device
        // token where a browser would have an endpoint.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large for a device")); return; }
        // The key this (platform, token) row had before, if any: a re-registration with a new key
        // replaces it, and the old key must then stop qualifying for reconnect too.
        std::string old_key;
        try {
            const json in = json::parse(body);
            if (in.is_object() && in.contains("platform") && in["platform"].is_string() && in.contains("token") && in["token"].is_string())
                old_key = AppPush::device_key_for_token(in["platform"].get<std::string>(), in["token"].get<std::string>());
        } catch (...) {}
        const auto res = AppPush::register_device(body);
        if (res.first == 200) {
            // The phone's public key is also what lets it reconnect on the LAN later without the
            // prompt (docs/hub_lan_discovery.md), even after a new link.
            try {
                const json  in    = json::parse(body);
                const auto  sval  = [&in](const char* k) { return (in.contains(k) && in[k].is_string()) ? in[k].get<std::string>() : std::string(); };
                const std::string key = sval("p256dh");
                if (!old_key.empty() && old_key != key) forget_known_device(old_key);
                remember_known_device(key, sval("label"));
            } catch (...) {}
            write_hub_json();
        }
        respond_json(client, res.first, res.second);
        return;
    }
    if (rest == "/push/device" && r.method == "DELETE") {
        // The app unpairing. It has to name the token in full, which only that device knows, and
        // the answer is the same either way so this cannot be used to find out whether some
        // device token is registered here.
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        // An unpaired phone no longer reconnects by itself either.
        try {
            const json in = json::parse(body);
            if (in.is_object())
                forget_known_device(AppPush::device_key_for_token(in.value("platform", std::string()), in.value("token", std::string())));
        } catch (...) {}
        const auto res = AppPush::forget_device(body);
        write_hub_json();
        respond_json(client, res.first, res.second);
        return;
    }
    if (rest == "/known-device" && (r.method == "POST" || r.method == "DELETE")) {
        // The app's reconnect key on its own, for a phone that never registers for push (no APNs
        // or FCM token). Behind the token like everything here; push rows are not touched.
        // docs/hub_lan_discovery.md 4.5.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 4 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const bool                     remove = r.method == "DELETE";
        HubPairing::KnownDeviceReply   rep;
        {
            std::lock_guard<std::mutex> lock(m_pair_mutex);
            rep = HubPairing::known_device_route(m_known_devices, remove, body, now_millis());
        }
        if (rep.changed) write_hub_json();
        // Never the key itself in the log.
        if (rep.status == 200 && !remove)
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: '" << rep.label << "'" << (rep.app_version.empty() ? "" : " (app " + rep.app_version + ")")
                                    << (rep.existed ? " refreshed its" : " registered a") << " reconnect key";
        else if (rep.status == 200 && rep.existed)
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: a phone removed its reconnect key and will get the prompt next time";
        else if (rep.status != 200)
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: known-device " << r.method << " refused (" << rep.body << ")";
        respond_json(client, rep.status, rep.body);
        return;
    }
    if (rest == "/push/activity" && (r.method == "POST" || r.method == "DELETE")) {
        // Hub-driven Live Activity updates (opt-in): the app hands over an activity's push token,
        // or says it ended one (AppPush::register_activity / forget_activity).
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 8 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = r.method == "POST" ? AppPush::register_activity(body) : AppPush::forget_activity(body);
        respond_json(client, res.first, res.second);
        return;
    }
    if (rest == "/push/test" && r.method == "POST") {
        // The app's notification test lab: one test of a chosen kind to this device only, built
        // as a real event of that kind would be for it (AppPush::test_device). May wait up to
        // 30 s first so the phone can be locked; each connection has its own thread.
        if (r.content_type.compare(0, 16, "application/json") != 0) { respond_json(client, 415, json_error("Content-Type must be application/json")); return; }
        std::string body;
        if (!read_small_body(client, r, body, 16 * 1024)) { respond_json(client, 413, json_error("that is too large")); return; }
        const auto res = AppPush::test_device(body);
        respond_json(client, res.first, res.second);
        return;
    }
    // ---- hub-level API (instances, uploads) ----
    if (rest == "/api" || rest == "/api/") {
        json j;
        j["name"]    = "EdgeSlicer hub API";
        j["version"] = 2;
        j["routes"]  = json::array({
            { {"method", "GET"},  {"path", "/api/instances"},       {"description", "running slicer instances: id (pid), index, title, project path, slicing"} },
            { {"method", "GET"},  {"path", "/api/archive[?offset=&limit=&printer={id}&model={key}]"}, {"description", "the G-code archive, read by the hub (no slicer window needed): {enabled?, max?, total, offset, limit, next_offset, printers [{id, name, kind}], models [{key, name, count, printers [{id, name, kind, online}]}], records}, newest first; records are the same rows /i/{id}/api/archive lists plus model_key / model_name (the model the file was sliced for; \"other\" when unknown), and a printer is never named by an address. models[].printers are where a record of that model may be reprinted (send with printer={id}). Sending or deleting one still goes through a slicer window (/i/{id}/api/archive/{id}/send; a Bambu one takes /i/{id}/api/archive/{id}/preview first for its AMS mapping)"} },
            { {"method", "GET"},  {"path", "/api/archive/{id}/thumbnail.png"}, {"description", "one record's preview; cacheable, since a record's preview never changes"} },
            { {"method", "POST"}, {"path", "/api/instances/open"},  {"description", "body = a .3mf/.stl/.obj/.step/.glb file, header X-File-Name = its name; starts a new (hidden) slicer instance with it; ?visible=1 opens a window"} },
            { {"method", "POST"}, {"path", "/i/{id}/open?mode=load|import"}, {"description", "same upload, opened in instance {id}: load = save the current project, then open this project (default for .3mf); import = add the model to the current plate (default otherwise)"} },
            { {"method", "*"},    {"path", "/i/{id}/api/..."},      {"description", "the instance's own API (see GET /i/{id}/api)"} },
            { {"method", "GET"},  {"path", "/state"},               {"description", "camera list for the stream wall, plus lan_url / remote_url / ips (the two origins this hub answers on), the last-known printer rows and hub_instance"} },
            { {"method", "GET"},  {"path", "/summary"},             {"description", "one answer for a phone's device list: hub / host / version / hub_instance, both URLs, last_id, and the printers (id, name, model, vendor, state, percent, left_time_s, job, temps when known, camera, thumbnail, instance pid, plus age_s, stale and configured - false for a leftover the slicer no longer has, absent until a slicer window has listed its printers). Answers with no slicer window open: these are the rows the hub last read off the open windows"} },
            { {"method", "GET"},  {"path", "/pair"},                {"description", "the pairing document: name (this PC), hub, version, hub_instance, urls {lan, remote}, ips, push {webpush, apns, fcm, unified}, token_version and features"} },
            { {"method", "GET"},  {"path", "/printers/{id}/thumbnail.png"}, {"description", "the running job's picture for that printer, from the G-code archive; 404 when there is none"} },
            { {"method", "POST"}, {"path", "/printers/{id}/forget"}, {"description", "Content-Type application/json, body ignored ({}): remove a printer - the Printers tab's Remove printer. A leftover (/summary configured: false) loses its hub row; any other printer is deleted at its source first (a saved print-host device, a LAN Snapmaker with a tombstone so discovery does not re-add it, a Bambu LAN printer's login), by a live slicer window or, with none open, by the hub itself. /summary rows carry remove {mode remove|logout|explain, kind, reason?}. {ok, id, forgotten, removed, done[], reason_kind} on 200; 404 no such row; 409 {error, reason_kind} for what cannot be removed here: bambu_cloud (remove it from the Bambu account), preset_host, device_connection, needs_slicer (a Bambu LAN log out with no slicer open). Rows the slicer stops listing also go by themselves after 5 minutes, and at once when the hub starts. (The loopback control plane's POST /hub/printers/{id}/forget?removed=1 is the Printers tab's Remove printer: the printer was just deleted at its source, so it is taken off the configured list and its row goes.)"} },
            { {"method", "POST"}, {"path", "/printers/{id}/camera"}, {"description", "Content-Type application/json, body ignored ({}): add this printer's camera on the hub when no Stream-tab camera watches it (feature printer_camera). Only the id is taken from the request; the hub derives the camera from its own row - a LAN Snapmaker U1 (relayed into go2rtc as u1_<id>), an Elegoo Centauri Carbon (the hub's MJPEG relay) or a Bambu printer on the PC's LAN, LAN mode or cloud-bound (feature printer_camera_bambu: the LAN liveview the printer reported, RTSPS/RTSP as the go2rtc stream d_<id>, port 6000 as rkind p1 through /bambu?id=, with the access code the slicer saved on this PC - never in any answer) - keeps it in memory (12 h without a viewer) and lists it in /state hosts with id = the printer id and derived: true. Opens no printer connection; the relay connects while somebody watches. {ok, camera, derived, ready, host {id, alias, rkind, rcam, rname, rurl, relay?, qnames?, derived?}} on 200 (derived false: a Stream-tab camera already covers the printer; ready false: the go2rtc stream is not listed yet, play it a moment later); {error, code} otherwise: 404 no_printer, 409 not_configured | no_camera | no_lan_address (a Bambu camera must be on a private or link-local address of one of this PC's own networks) | needs_slicer (open EdgeSlicer on the PC and select the printer once) | lan_liveview_off | no_access_code, 503 relay_down | settings_unreadable (try again), 429 rate_limited with retry_after (6 new cameras a minute; one ask per printer at a time). A refusal is repeated from memory for 30 s."} },
            { {"method", "GET"},  {"path", "/worklist"},            {"description", "feature work_list: the Work List as the app sees it: {rev, paused, jobs [display rows with state, block_reason, compat, auto_wait], rules, plate_tokens, settings (read-only), dispatch_running, caps, printers [{id, name, model, kind, online, watched, state, plate_offered, can_start, auto_start, lane_paused, lane_pause_reason, plate_token {active, age_s, by} | null}], phone {api, actions, pc_only}}. Asking keeps the printers watched while the app shows the list"} },
            { {"method", "GET"},  {"path", "/worklist/history"},    {"description", "finished rows: {rows [{job_id, title, printer, result, created, started_at, finished_at, archive_id}]}"} },
            { {"method", "POST"}, {"path", "/worklist/jobs/{id}"},  {"description", "Content-Type application/json {rev, hold}: Hold / Release; any other key is 403 pc_only. Every edit names the rev it was made against: 409 stale with the current list otherwise"} },
            { {"method", "POST"}, {"path", "/worklist/jobs/{id}/move"}, {"description", "{rev, before: job id | \"\" (last)}"} },
            { {"method", "POST"}, {"path", "/worklist/jobs/{id}/remove"}, {"description", "{rev}: not while sending or printing (409 busy); a job whose send is in doubt (unknown) is settled at the PC (403 pc_only)"} },
            { {"method", "POST"}, {"path", "/worklist/jobs/{id}/requeue"}, {"description", "{rev}: a failed or cancelled job waits again; unknown: 403 pc_only"} },
            { {"method", "POST"}, {"path", "/worklist/jobs/{id}/start"}, {"description", "{rev, confirm: true, plate_clear: true, printer? (a pool job), mapping?, ams_mapping?}: a person's Start; the hub checks the printer and the file, writes Sending and hands the job to a slicer window on the PC ({ok, rev, delivered}); refusals {error, code} in words (printer_busy, plate_not_confirmed, needs_slicer, lane_paused, filament_mismatch, printer_required + suggested, ...). A warning only a person at the PC may accept (another nozzle size) is never accepted here: the job goes back to waiting with the reason in attempt.error and auto_wait.text"} },
            { {"method", "POST"}, {"path", "/worklist/printers/{id}/plate_clear"}, {"description", "{}: the person checked the plate; one print per confirmation, offered only while the printer is idle or finished (409 plate_not_offered / status_unknown otherwise)"} },
            { {"method", "POST"}, {"path", "/worklist/pause"},      {"description", "{paused: bool}: the global Paused / Running switch for automatic starts"} },
            { {"method", "GET"},  {"path", "/ping.gif"},            {"description", "a 43-byte never-cached GIF; the phone page's beacon for \"is the home network reachable from here\""} },
            { {"method", "GET"},  {"path", "/events?since={id}"},   {"description", "printer events the slicer instances reported (started / finished / failed / cancelled / paused / resumed / runout / error), newest last: {events, last_id, hub_instance}. hub_instance changes only when a data dir's hub settings are created, so a client can tell an id reset from an id it has already seen"} },
            { {"method", "GET"},  {"path", "/push/key"},            {"description", "the hub's VAPID public key, for PushManager.subscribe()"} },
            { {"method", "POST"}, {"path", "/push/subscription"},   {"description", "this browser's PushSubscription JSON; re-post it on every launch"} },
            { {"method", "DELETE"}, {"path", "/push/subscription"}, {"description", "body {endpoint} - this browser unsubscribed"} },
            { {"method", "POST"}, {"path", "/push/device"},        {"description", "the native app's APNs/FCM device token plus its own p256dh/auth; re-post it on every cold launch. Optional: priority_kinds [kind...] (sent at high priority), all_events (past the hub's filter; the phone decides), level_hint (APNs interruption-level on the priority kinds)"} },
            { {"method", "DELETE"}, {"path", "/push/device"},      {"description", "body {platform, token} - this device unpaired"} },
            { {"method", "POST"}, {"path", "/known-device"},       {"description", "body {key (p256dh, base64url), label, app_version} - this phone may reconnect on the LAN without the prompt (no push registration needed)"} },
            { {"method", "DELETE"}, {"path", "/known-device"},     {"description", "body {key} - it may not any more"} },
            { {"method", "POST"}, {"path", "/push/test"},          {"description", "body {platform, token, kind, delay_s 0-30} - one test notification of that kind to this device only, sent as a real one would be; answers {ok, status, priority, ttl, interruption_level}"} },
            { {"method", "POST"}, {"path", "/push/activity"},      {"description", "hub-driven Live Activity updates (opt-in with live_activity {enabled, start_token, frequent} on /push/device): body {platform apns, token, printer (id or push_id), job, activity_token, started_at} - the push token of a Live Activity on this phone"} },
            { {"method", "DELETE"}, {"path", "/push/activity"},    {"description", "body {platform, token, printer, dismissed} - that activity ended (dismissed: the person removed it)"} }
        });
        respond_json(client, 200, j.dump());
        return;
    }
    if (rest == "/api/instances" && r.method == "GET") {
        respond_json(client, 200, instances_json().dump());
        return;
    }
    // The Reprint tab's list, from the hub itself (archive_page_json): no slicer window needed.
    if (rest == "/api/archive" && r.method == "GET") {
        const std::string off = query_param(r.query, "offset"), lim = query_param(r.query, "limit");
        respond_json(client, 200,
                     archive_page_json(percent_decode(query_param(r.query, "printer")), off.empty() ? 0 : std::atoi(off.c_str()),
                                       lim.empty() ? 200 : std::atoi(lim.c_str()), percent_decode(query_param(r.query, "model")))
                         .dump());
        return;
    }
    // GET /api/archive/<id>/thumbnail.png - one record's preview. A record's preview never
    // changes (a new send is a new record with a new id), so this one may be cached, which is
    // what makes scrolling back up the list free.
    if (r.method == "GET" && rest.compare(0, 13, "/api/archive/") == 0) {
        const std::string tail  = rest.substr(13);
        const size_t      slash = tail.find('/');
        if (slash != std::string::npos && tail.substr(slash) == "/thumbnail.png") {
            const std::string png = archive_thumbnail(tail.substr(0, slash));
            if (png.empty()) { respond_json(client, 404, json_error("no thumbnail for this record")); return; }
            respond_cacheable(client, "image/png", png);
            return;
        }
    }
    if (rest == "/api/instances/open" && r.method == "POST") {
        // Refuse before reading the upload: there is no point spooling a gigabyte we will not open.
        const int open = instances_in_flight();
        if (open >= MAX_INSTANCES) {
            respond_json(client, 429, json_error("too many slicer windows are open (" + std::to_string(open) + " of " +
                                                 std::to_string(MAX_INSTANCES) + "); close one on the PC, or open this file in one of them"));
            return;
        }
        std::string path, error;
        if (!spool_upload(client, r, path, error)) { respond_json(client, 400, json_error(error)); return; }
        gc_uploads();
        const long pid = spawn_slicer(path, query_param(r.query, "visible") != "1");
        json j;
        j["ok"]      = pid > 0;
        j["file"]    = path;
        j["spawned"] = pid;
        respond_json(client, pid > 0 ? 200 : 500, pid > 0 ? j.dump() : json_error("could not start a new slicer"));
        return;
    }
    // ---- per-instance: /i/<pid>/open, /i/<pid>/api/... ----
    if (rest.compare(0, 3, "/i/") == 0) {
        const size_t slash = rest.find('/', 3);
        const long   pid   = std::atol(rest.substr(3, slash == std::string::npos ? std::string::npos : slash - 3).c_str());
        const std::string sub = slash == std::string::npos ? "" : rest.substr(slash);
        Instance target;
        for (const Instance& inst : instances(false))
            if (inst.pid == pid) target = inst;
        if (!target.alive) { respond_json(client, 404, json_error("no such slicer instance")); return; }
        // Work List PR 10: the hidden dispatcher only sends Work List jobs; nobody works in it from the
        // phone (it would be stopped under them). Its status stays readable.
        if (target.dispatcher && sub != "/api/info") {
            respond_json(client, 409, json_error("this hidden EdgeSlicer only sends Work List jobs; open a window to work"));
            return;
        }
        const std::string base = "http://127.0.0.1:" + std::to_string(target.port);
        // paint_v1 (H2): the tablet's paint for a session (/apply), and its spray (/spray, paint_v1_spray). Spooled like an upload - a painted object's
        // body is MBs and the proxy takes 64 KiB - then handed to the slicer, which reads it once and
        // deletes it. The session id is 16 lowercase hex characters the slicer made.
        if (sub.compare(0, 7, "/paint/") == 0 && r.method == "POST") {
            const std::string tail  = sub.substr(7);
            const size_t      cut   = tail.find('/');
            const std::string sid   = cut == std::string::npos ? tail : tail.substr(0, cut);
            // paint_v1_spray (Airbrush P1): /spray the same way; the slicer bakes before it answers.
            const std::string what  = cut == std::string::npos ? std::string() : tail.substr(cut);
            const bool        spray = what == "/spray";
            if ((what != "/apply" && !spray) || !PaintV1::is_session_id(sid)) {
                respond_json(client, 404, json_error("no such route; see /api"));
                return;
            }
            std::string path, error;
            if (!spool_body(client, r, spray ? "spray.psspray" : "apply.psapply", spray ? PaintV1::MAX_SPRAY_BYTES : PaintV1::MAX_APPLY_BYTES,
                            path, error)) {
                respond_json(client, error == "file too large" ? 413 : 400, json_error(error));
                return;
            }
            gc_uploads();
            int         status = 502;
            std::string body   = json_error("the slicer did not answer");
            Http::post(base + "/api/paint/sessions/" + sid + what)
                .timeout_connect(2).timeout_max(spray ? 900 : 300)
                .header("Content-Type", "application/x-www-form-urlencoded")
                .set_post_body("path=" + percent_encode(path))
                .on_complete([&](std::string b, unsigned st) { status = (int) st; body = b; })
                .on_error([&](std::string b, std::string err, unsigned st) { status = st ? (int) st : 502; body = b.empty() ? json_error(err) : b; })
                .perform_sync();
            boost::system::error_code ig;
            fs::remove_all(fs::path(path).parent_path(), ig); // the slicer deleted it already; never leave it
            respond_json(client, status, body);
            return;
        }
        if (sub == "/open" && r.method == "POST") {
            std::string path, error;
            if (!spool_upload(client, r, path, error)) { respond_json(client, 400, json_error(error)); return; }
            gc_uploads();
            std::string mode = query_param(r.query, "mode");
            if (mode.empty()) mode = lower(fs::path(path).extension().string()) == ".3mf" ? "load" : "import";
            int         status = 502;
            std::string body   = json_error("the slicer did not answer");
            Http::post(base + "/api/project/open")
                .timeout_connect(2).timeout_max(900)
                .header("Content-Type", "application/x-www-form-urlencoded")
                .set_post_body("path=" + percent_encode(path) + "&mode=" + mode)
                .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
                .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
                .perform_sync();
            respond_json(client, status, body);
            return;
        }
        if (sub.compare(0, 4, "/api") == 0 && (sub.size() == 4 || sub[4] == '/')) {
            if (!instance_api_allowed(r.method, sub)) { respond_json(client, 404, json_error("route not proxied; see /api")); return; }
            if (r.method == "GET" && sub == "/api/printers") m_watch_ms = now_millis();
            if (r.content_length > MAX_API_BODY) { respond_json(client, 413, json_error("body too large")); return; }
            // Replay the request against the instance with the prefix stripped; the instance
            // answers with Connection: close, so the splice ends by itself.
            const std::string line = r.method + " " + sub + (r.query.empty() ? "" : "?" + r.query) + " HTTP/1.1\r\n";
            const std::string head = line + r.head.substr(r.head.find("\r\n") + 2);
            try {
                tunnel(client, target.port, force_close(head), r.pending);
            } catch (const std::exception& e) {
                respond_json(client, 502, json_error(std::string("slicer unreachable: ") + e.what()));
            }
            return;
        }
        respond_json(client, 404, json_error("no such route; see /api"));
        return;
    }
    respond_json(client, 404, json_error("no such route; see /api"));
}

// What a phone gets when it opens a link this hub has replaced. It says what happened and where
// to get the new one, and deliberately nothing else: no token, no address, no name of this PC.
static const char* const REPLACED_LINK_PAGE = R"HTML(<!DOCTYPE html>
<html lang="en"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, viewport-fit=cover">
<meta name="robots" content="noindex">
<title>This link was replaced</title>
<style>
body { margin: 0; background: #2b2b2b; color: #ddd; font-family: 'Segoe UI', Roboto, -apple-system, sans-serif; font-size: 15px; line-height: 1.5; }
.wrap { max-width: 26em; margin: 0 auto; padding: 12vh 22px 22px; }
h1 { font-size: 20px; color: #fff; margin: 0 0 14px; }
p { margin: 0 0 12px; }
.note { color: #999; font-size: 13px; }
</style></head>
<body><div class="wrap">
<h1>This link was replaced</h1>
<p>A new phone link was made on the PC, so this one no longer works.</p>
<p>On the PC, open the hub page from the EdgeSlicer icon next to the clock and scan the new code.</p>
<p class="note">Anything saved from the old link - a bookmark, a QR code, a home-screen icon - has to be made again from the new one.</p>
</div></body></html>
)HTML";

void HubServer::serve(std::unique_ptr<tcp::socket> owner, bool admin)
{
    // Each listener has its own budget: a flood on the phone listener must not stop the PC's own
    // page and slicer instances from reaching the control plane.
    static ConnCount s_main, s_admin;
    ConnGuard        guard(admin ? s_admin : s_main, admin ? MAX_ADMIN_CONNECTIONS : MAX_CONNECTIONS);
    tcp::socket&     client = *owner;
    // shutdown() ends this connection through here: a long-lived tunnel (a camera WebSocket on
    // /api/ws) or a stream would otherwise keep this thread - and its socket - past the server.
    ServerLifetime::Tracked tracked(m_life, client);
    try {
        boost::system::error_code ec;
        const auto peer = client.remote_endpoint(ec).address();
        if (ec || !is_private_v4(peer)) return;
        client.set_option(tcp::no_delay(true));
        Request r;
        if (!read_request(client, r)) return;
        // Over the cap: refuse only after the request head has been read, so closing the socket does
        // not reset the connection with the request still unread (the 503 would then be lost).
        if (!guard.ok()) { respond(client, 503, "text/plain; charset=utf-8", "the hub has too many connections open; try again"); return; }

        std::string token, secret, auth;
        std::vector<std::string> old_tokens;
        int         go2rtc_port;
        bool        phone;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            token       = m_token;
            old_tokens  = m_old_tokens;
            secret      = m_secret;
            auth        = m_go2rtc_auth;
            go2rtc_port = m_go2rtc_port;
            phone       = m_phone;
        }

        // The control plane answers only on the admin listener, and the admin listener answers
        // only the control plane. Anything a tunnel can front is on the other socket.
        const bool control_route = r.path.compare(0, 5, "/hub/") == 0 || r.path == "/relay/h264" || r.path == "/relay/mosaic";
        if (admin != control_route) { respond(client, 404, "text/plain", "not found"); return; }
        // A test copy's private hub answers a named few routes (PrivateHubRules); everything else ends here.
        if (s_private_hub && !PrivateHubRules::route_allowed(admin, r.method, admin ? r.path : PrivateHubRules::without_token(r.path))) {
            respond_json(client, 403, json{ { "error", "A test copy's private hub does not answer this route." }, { "code", "not_in_private_hub" } }.dump());
            return;
        }

        // Through Tailscale Serve (a loopback peer carrying Tailscale-User-Login, which Serve sets
        // and strips from clients) only allow-listed tailnet logins get anything at all.
        //
        // Whether those two headers may be believed at all is decided in exactly one place, and
        // this is the call site: Testing::trusted_proxy_headers(). Serve terminates on loopback and
        // overwrites them, which is the entire basis for trusting them, so a request that reached
        // the LAN listener from a real network carrying its own Tailscale-User-Login has them
        // cleared here and can never reach login_allowed() with it. Phase 1's relayed streams are
        // re-injected as loopback peers and will pass `via_relay = true` for the same reason: they
        // look like Serve and are not. `r` is this session's own Request, so clearing is local.
        if (!Testing::trusted_proxy_headers(peer.is_loopback(), r.via_relay)) {
            if (!r.ts_login.empty())
                BOOST_LOG_TRIVIAL(warning) << "RemoteHub: ignoring a Tailscale-User-Login header from a non-loopback peer";
            r.ts_login.clear();
            r.fwd_proto.clear();
            r.forwarded = r.funnel = false;
        }
        // Through Serve with no tailnet login at all - a tagged device, or a Funnel visitor from
        // the public internet. The allow-list cannot check them, so they get nothing; before this
        // they fell through to the token alone. Plain loopback (the PC's own pages and tools)
        // carries none of Serve's marks and is unaffected.
        const Testing::ServeRequest serve_kind =
            Testing::classify_serve_request(Testing::trusted_proxy_headers(peer.is_loopback(), r.via_relay), r.ts_login, r.forwarded, r.funnel);
        if (serve_kind == Testing::ServeRequest::NoLogin) {
            note_refused_no_login(r.funnel);
            respond(client, 403, "text/plain; charset=utf-8",
                    "This printer hub only answers people signed in to its owner's tailnet. Requests through Tailscale Funnel "
                    "or from tagged devices are refused.");
            return;
        }
        const bool via_serve = serve_kind == Testing::ServeRequest::Tailnet;
        if (via_serve && !login_allowed(r.ts_login)) {
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: tailnet login not allowed: " << r.ts_login;
            respond(client, 403, "text/plain; charset=utf-8", "This printer hub is not shared with " + r.ts_login + ". Ask its owner to add you on the hub page.");
            return;
        }
        const std::string cookie_flags = (via_serve && r.fwd_proto == "https") ? "; Secure" : "";

        // The stream player lives at the root so its relative "api/ws" resolves here. Gate: the
        // phone's rt cookie, or - loopback only - the hub secret as `lt`, which is how the PC's own
        // Stream tab embeds it. The two scripts are public (verbatim go2rtc files).
        const bool player_ok = ct_equal(cookie_value(r.cookies, "rt"), token) ||
                               (peer.is_loopback() && ct_equal(query_param(r.query, "lt"), secret));
        if (r.path == PLAYER_PAGE) {
            if (!player_ok) { respond(client, 404, "text/plain", "not found"); return; }
            std::string page;
            if (serve_web_asset(client, "player.html", page)) respond(client, 200, "text/html; charset=utf-8", page);
            return;
        }
        for (const char* p : PLAYER_JS) {
            if (r.path == p) {
                std::string js;
                if (serve_web_asset(client, std::string(p).substr(1), js)) respond(client, 200, "application/javascript", js);
                return;
            }
        }
        if (r.path == GO2RTC_WS) {
            if (!player_ok) { respond(client, 404, "text/plain", "not found"); return; }
            if (go2rtc_port == 0) { respond(client, 503, "text/plain", "stream relay is not running"); return; }
            // Labelled with its stream, so register_streams() can move this viewer off a stream
            // whose source it replaced or removed (and so let go2rtc close the old connection).
            tracked.tag(GO2RTC_VIEWER_TAG + query_param(r.query, "src"));
            // A derived Bambu RTSPS camera is pulled by go2rtc straight from the printer, so this
            // tunnel is the one sign somebody watches it: never expired mid-view. (A U1's
            // /relay/h264 already counts; a Stream-tab stream maps to no derived camera.)
            const std::string derived_id = derived_id_for_stream(query_param(r.query, "src"));
            std::unique_ptr<DerivedViewGuard> viewing;
            if (!derived_id.empty()) viewing.reset(new DerivedViewGuard(*this, derived_id));
            tunnel(client, go2rtc_port, force_close(go2rtc_head(r.head, auth)), r.pending);
            return;
        }
        // go2rtc pulls a printer's raw H.264 through here (loopback + hub secret; see relay_h264).
        if (r.path == "/relay/h264") {
            if (!(peer.is_loopback() && ct_equal(query_param(r.query, "lt"), secret))) { respond(client, 404, "text/plain", "not found"); return; }
            const std::string url = relay_h264_url(query_param(r.query, "id"));
            if (url.empty()) { respond(client, 404, "text/plain", "unknown camera"); return; }
            DerivedViewGuard viewing(*this, query_param(r.query, "id")); // never expired while go2rtc pulls it
            relay_h264(client, url);
            return;
        }
        // go2rtc pulls the TV wall's camera mosaic through here (loopback + hub secret; see relay_mosaic).
        if (r.path == "/relay/mosaic") {
            if (!(peer.is_loopback() && ct_equal(query_param(r.query, "lt"), secret))) { respond(client, 404, "text/plain", "not found"); return; }
            relay_mosaic(client);
            return;
        }
        // Control routes for the slicer instances and the hub page on this PC. They only exist on
        // the loopback-only admin listener (checked above), and on top of that: loopback peer,
        // loopback Host (no DNS rebinding), never cross-site, and the per-run secret as a custom
        // header - a cross-origin page cannot send one without a preflight we never answer. The
        // page and its script are the only unauthenticated GETs; the page carries the secret.
        if (r.path.compare(0, 5, "/hub/") == 0) {
            if (!peer.is_loopback() || !loopback_host(r.host) || r.sec_fetch_site == "cross-site") { respond(client, 404, "text/plain", "not found"); return; }
            const bool page = r.method == "GET" && (r.path == "/hub/" || r.path == "/hub/index.html" || r.path == "/hub/qrcode.js");
            if (!page && !ct_equal(r.secret, secret)) { respond_json(client, 403, json_error("missing or wrong X-Hub-Secret")); return; }
            handle_hub(client, r);
            return;
        }
        // LAN discovery (docs/hub_lan_discovery.md): GET /discover/v1/id answers anybody who got
        // this far; the pairing routes answer only a LAN peer (never a loopback peer - that is
        // Tailscale Serve, the relay or a tunnel - nor a relayed stream), with phone access on.
        if (r.path.compare(0, 13, "/discover/v1/") == 0) {
            handle_discover(client, r, r.path.substr(13), peer.to_string(), peer.is_loopback(), is_private_v4(peer), phone);
            return;
        }
        // /r/<token>/... - the token pulled out of the path first, so it can be compared in
        // constant time instead of as a path prefix.
        const std::string prefix = "/r/" + token;
        std::string       rest;
        const auto        gate = HubPairing::phone_route_gate(r.path, token, old_tokens, phone, peer.is_loopback(), rest);
        if (gate != HubPairing::PhoneGate::Ok) {
            // A link we replaced ourselves gets a page saying so - an installed icon or a saved QR
            // would otherwise open a blank 404 and nobody could tell it from a typo. Same reach as
            // a live link (the LAN only while phone access is on), same constant-time compare, and
            // the page names neither the new token nor anything else.
            if (gate == HubPairing::PhoneGate::ReplacedLink)
                respond(client, 404, "text/html; charset=utf-8", REPLACED_LINK_PAGE, "X-Frame-Options: DENY\r\n");
            else
                respond(client, 404, "text/plain", "not found");
            return;
        }
        if (rest.empty()) { respond(client, 302, "text/plain", "", "Location: " + prefix + "/\r\n"); return; }
        if (rest == "/" || rest == "/index.html") {
            // A top-level page: never in anybody's frame. (The player at /stream.html deliberately
            // carries no X-Frame-Options - this page frames it, and so does the PC's Stream tab
            // from a different origin, which even SAMEORIGIN would block.)
            std::string page;
            if (!serve_web_asset(client, "stream_center.html", page, "X-Frame-Options: DENY\r\n")) return;
            respond(client, 200, "text/html; charset=utf-8", page,
                    "X-Frame-Options: DENY\r\nSet-Cookie: rt=" + token + "; Path=/; SameSite=Lax" + cookie_flags + "\r\n");
        } else if (rest == "/state") {
            m_watch_ms = now_millis();
            // Through Tailscale Serve the phone learns who it is signed in as (shown in its top bar).
            std::string st = state_for_phone();
            if (via_serve) {
                try {
                    json j            = json::parse(st);
                    j["remote_login"] = r.ts_login;
                    st                = j.dump();
                } catch (...) {}
            }
            respond_json(client, 200, st);
        } else if (rest == "/events") {
            // What the printers have been doing, for the Devices tab's badge and its list. Only the
            // event fields: nothing here names this PC, its data dir, its instances' ports or the
            // secret, and the token gate above is the same one the page itself passed.
            respond_json(client, 200, events_json(std::atoi(query_param(r.query, "since").c_str())).dump());
        } else if (rest == "/mosaic") {
            // The TV wall: one H.264 stream for a page of cameras (relay_mosaic). Sets the page; the
            // answer names the go2rtc stream to play and what each cell shows.
            m_watch_ms = now_millis();
            int               status = 500;
            const std::string body   = mosaic_request(r.query, status);
            respond_json(client, status, body);
        } else if (rest == "/bambu") {
            std::string ip, code;
            if (!lookup_host(query_param(r.query, "id"), ip, code) || code.empty()) { respond(client, 404, "text/plain", "unknown camera"); return; }
            const int relay = BambuCamRelay::get().port();
            if (relay == 0) { respond(client, 503, "text/plain", "camera relay is not running"); return; }
            // Quality for the MJPEG path: the phone passes ?fps= and the relay drops frames to
            // match (BambuCamRelay). Clamped here as well as there - this is the tunnelled
            // listener, so the value arrives from the phone and must reach the relay as nothing
            // but a small integer.
            int fps = std::atoi(query_param(r.query, "fps").c_str());
            if (fps < 0 || fps > 60) fps = 0;
            const std::string new_head = "GET /bambu?ip=" + percent_encode(ip) + "&code=" + percent_encode(code) +
                                         (fps > 0 ? "&fps=" + std::to_string(fps) : "") + " HTTP/1.1\r\n" +
                                         r.head.substr(r.head.find("\r\n") + 2);
            DerivedViewGuard viewing(*this, query_param(r.query, "id")); // a derived P1/A1 is never expired mid-view
            tunnel(client, relay, force_close(new_head), "");
        } else if (rest == "/elegoo" || rest == "/elegoo/status") {
            // A Centauri Carbon camera: the same relay the PC's Stream tab uses, so a phone is one
            // more viewer of the one connection the printer is given - never a connection of its own.
            // The printer's address comes from the saved camera list, not from the phone.
            std::string ip, unused_code;
            if (!lookup_host(query_param(r.query, "id"), ip, unused_code)) { respond(client, 404, "text/plain", "unknown camera"); return; }
            ip = ElegooCam::host_from_address(ip);
            if (ip.empty()) { respond(client, 404, "text/plain", "unknown camera"); return; }
            const int relay = BambuCamRelay::get().port();
            if (relay == 0) { respond(client, 503, "text/plain", "camera relay is not running"); return; }
            int fps = std::atoi(query_param(r.query, "fps").c_str());
            if (fps < 0 || fps > 60) fps = 0;
            const std::string new_head = std::string("GET ") + (rest == "/elegoo" ? "/elegoo" : "/elegoo/status") + "?ip=" + percent_encode(ip) +
                                         (fps > 0 ? "&fps=" + std::to_string(fps) : "") + " HTTP/1.1\r\n" +
                                         r.head.substr(r.head.find("\r\n") + 2);
            DerivedViewGuard viewing(*this, query_param(r.query, "id")); // a derived CC1 is never expired mid-view
            tunnel(client, relay, force_close(new_head), "");
        } else if (rest == "/ff") {
            std::string ip, code;
            if (!lookup_host(query_param(r.query, "id"), ip, code) || ip.find_first_of("\"'\\<>") != std::string::npos) {
                respond(client, 404, "text/plain", "unknown printer");
                return;
            }
            std::string url;
            Http::post("http://" + ip + ":8898/detail")
                .timeout_connect(4).timeout_max(8)
                .header("Content-Type", "application/json")
                .set_post_body(std::string("{\"serialNumber\":\"\",\"checkCode\":\"\"}"))
                .on_complete([&url](std::string body, unsigned) { url = ff_camera_url_from_detail(body); })
                .perform_sync();
            json j;
            j["url"] = url;
            respond_json(client, 200, j.dump());
        } else {
            handle_phone(client, r, rest);
        }
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(debug) << "RemoteHub: session ended: " << e.what();
    }
}

bool HubServer::start()
{
    // How long each stretch takes goes into the log when it is slow: a slicer waiting for this hub
    // gives up at START_DEADLINE_MS, and a fresh install's first start was seen to take 105 s.
    const auto t_start = std::chrono::steady_clock::now();
    auto       ms_since = [](std::chrono::steady_clock::time_point t) {
        return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t).count();
    };
    ensure_dirs();
    {
        // Say it at start-up, not only when a phone first asks: the usual cause is a hub launched
        // from an install folder that no longer has its resources.
        boost::system::error_code ig;
        if (!fs::exists(fs::path(resources_dir()) / "web" / "orca" / "stream_center.html", ig))
            BOOST_LOG_TRIVIAL(error) << "RemoteHub: " << resources_dir() << "/web/orca/stream_center.html does not exist; the hub's pages and "
                                     << "cameras will not load (503) until it is started from a complete install";
    }
    {
        boost::system::error_code ig;
        fs::remove(last_exit_json_path(), ig); // describes a hub that is no longer the latest
    }
    // Settings from the last run, unless the caller decided them.
    try {
        json j = json::parse(read_file(hub_json_path()));
        if (!valid_token(m_token)) m_token = j.value("token", "");
        m_phone = m_phone || j.value("phone", false);
    } catch (...) {}
    // Remote access settings live in their own file: hub.json is removed on a clean quit (it
    // is how instances find a live hub), which used to lose remote_on and the allow-list and
    // left Tailscale Serve answering 403 until remote access was switched on again.
    json notify_saved = json::object(), webpush_saved = json::object(), apppush_saved = json::object();
    // Migration: before settings.json existed these two lived in hub.json. A data dir whose last
    // hub was killed rather than quit still has that file, so import them once - settings.json,
    // written below by write_hub_json(), wins from then on.
    if (!fs::exists(settings_json_path())) {
        try {
            json j = json::parse(read_file(hub_json_path()));
            if (j.contains("remote_on") || j.contains("allowed_logins")) {
                m_remote_on = j.value("remote_on", false);
                for (const auto& l : j.value("allowed_logins", json::array())) m_allowed_logins.push_back(lower(l.get<std::string>()));
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: imported remote access settings from an old hub.json";
            }
        } catch (...) {}
    }
    try {
        json j      = json::parse(read_file(settings_json_path()));
        m_remote_on = j.value("remote_on", false);
        // The phone switch as it was last set, from the tray, the hub page or the slicer. This
        // beats the --hub-phone hint the slicer passes (its app config only learns of a change
        // made from the hub page while its Stream panel happens to be polling), exactly as the
        // remembered token beats --hub-token below; the hint only seeds a data dir with no
        // saved switch yet.
        if (j.contains("phone")) m_phone = j.value("phone", false);
        // ... and so do the notification destinations: an ntfy topic or a Pushover key set up
        // once must survive every hub restart.
        notify_saved = j.value("notify", json::object());
        webpush_saved = j.value("webpush", json::object());
        apppush_saved = j.value("apppush", json::object());
        for (const auto& l : j.value("allowed_logins", json::array())) m_allowed_logins.push_back(lower(l.get<std::string>()));
        // ... and so does the phone link, for the same reason: hub.json is gone after a clean
        // quit, and a hub that came back with a new token would break every saved link. The
        // remembered one beats a --hub-token from the slicer, whose copy can be older than the
        // last "New link" somebody made from the tray; a hint only seeds a data dir with none.
        // This hub's identity, for the phone app: minted when these settings are first written and
        // never again, so a client can tell a fresh data dir (whose event ids restart at 1) from
        // this one carrying on. See hub_instance().
        m_hub_instance = j.value("hub_instance", std::string());
        // ... and this data dir's relay identity, if it already has one. A settings file written
        // before this existed, or one whose identity object is malformed, simply yields an invalid
        // one and a fresh pair is minted below.
        m_identity = Testing::identity_from_settings(j.dump());
        // LAN discovery: both switches default on; the known phones survive a new link on purpose.
        // Its own try: a malformed entry must never stop the token below from loading.
        try {
            std::lock_guard<std::mutex> plock(m_pair_mutex);
            m_lan_pairing     = j.value("lan_pairing", true);
            m_reconnect_known = j.value("reconnect_known", true);
            if (j.contains("known_devices") && j["known_devices"].is_array()) {
                m_known_loaded = true;
                for (const auto& e : j["known_devices"]) {
                    try {
                        if (!e.is_object()) continue;
                        const std::string key = e.value("key", std::string());
                        if (m_known_devices.remember(key, e.value("label", std::string()), e.value("added", 0LL)))
                            m_known_devices.touch(key, e.value("seen", 0LL));
                    } catch (...) {} // one bad entry is skipped, not the list
                }
            }
        } catch (...) {}
        // A data dir written before this existed gets its version from what it can still see: the
        // links it remembers replacing, plus this one. Only ever a floor, and it only ever grows.
        m_token_version = std::max(1, j.value("token_version", 0));
        const std::string saved = j.value("token", "");
        for (const auto& t : j.value("old_tokens", json::array())) remember_old_token_locked(t.get<std::string>());
        if (valid_token(saved)) {
            if (valid_token(m_token) && m_token != saved)
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: keeping this data dir's phone link, not the one passed on the command line";
            m_token = saved;
        }
    } catch (...) {} // nothing else runs yet: start() is single-threaded, the _locked helper is safe here
    if (!valid_token(m_token)) m_token = random_token();
    // A data dir with no settings.json yet (or one written before this existed) gets its uuid here,
    // once. write_hub_json() below persists it, and nothing ever replaces it.
    if ((int) m_old_tokens.size() + 1 > m_token_version) m_token_version = (int) m_old_tokens.size() + 1;
    if (m_hub_instance.empty()) {
        m_hub_instance = random_hex(16);
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: this data dir's hub instance is " << m_hub_instance;
    }
    // The durable relay identity, minted once per data dir. Only the hubid is ever logged: the
    // public key is long and uninteresting in a log, and the private key must never appear in one.
    if (s_private_hub) forget_saved_access(notify_saved, webpush_saved, apppush_saved);
    else if (!m_identity.valid()) {
        m_identity = mint_hub_identity();
        if (m_identity.valid()) BOOST_LOG_TRIVIAL(info) << "RemoteHub: this data dir's hub id is " << m_identity.hubid;
        else BOOST_LOG_TRIVIAL(warning) << "RemoteHub: could not generate the hub identity (Ed25519 unavailable); remote registration will not be possible";
    }
    m_secret = random_hex(16);
    m_state  = s_private_hub ? std::string() : read_file(streams_json_path()); // no cameras
    m_state_rev = (long long) now_millis();
    load_events(); // what the printers did before this hub was restarted, and where the ids got to
    load_printers(); // ... and what they were doing, so the app's first refresh is not blank
    // The Work List (design PR 2): the store only; a job found in Sending becomes Unknown here.
    m_worklist = std::make_unique<WorkList::Store>((fs::path(hub_dir()) / "worklist").string());
    m_worklist->load((WorkList::Time) std::time(nullptr));
    if (!m_worklist->notice().empty()) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: Work List: " << m_worklist->notice();
    // Web Push before the relay worker: RemoteNotify::deliver() asks it whether any phone is
    // subscribed before deciding there is nothing to queue.
    WebPush::start(webpush_saved); // mints the VAPID key pair the first time this data dir runs
    // The identity signs every request to the hosted push service; handed over before start() so
    // the very first push can be signed. Only AppPush's memory holds the private half.
    AppPush::set_identity(m_identity.hubid, m_identity.public_hex, m_identity.private_hex);
    AppPush::start(apppush_saved);  // reads the .p8 and the service account, if either is set
    // The first start with LAN discovery: the phones already registered for notifications are the
    // phones that may reconnect by themselves. Once, then settings.json's list is the truth.
    {
        std::lock_guard<std::mutex> plock(m_pair_mutex);
        if (!m_known_loaded) {
            for (const auto& kv : AppPush::device_keys())
                m_known_devices.remember(kv.first, HubPairing::sanitize_device_name(kv.second), now_unix() * 1000);
            m_known_loaded = true;
            if (!m_known_devices.entries().empty())
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: " << m_known_devices.entries().size()
                                        << " registered phone(s) may reconnect on the LAN without the prompt";
        }
    }
    RemoteNotify::start(notify_saved); // the relay worker; deliver() is a no-op until it has one

    const auto t_gc = std::chrono::steady_clock::now();
    gc_uploads(); // whatever last time left behind, before anything new lands
    if (ms_since(t_gc) > 2000) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: tidying uploads took " << ms_since(t_gc) << " ms";
    const auto t_go2rtc = std::chrono::steady_clock::now();
    if (!s_private_hub) start_go2rtc();
    if (ms_since(t_go2rtc) > 2000) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: starting go2rtc took " << ms_since(t_go2rtc) << " ms";
    if (!s_private_hub) BambuCamRelay::get().port();
    // The control plane first: register_streams() points go2rtc at /relay/h264 on the admin port.
    if (!bind_admin()) return false;
    // bind() itself reconciles Tailscale Serve's forwarding target against m_port whenever
    // m_remote_on is already true (Serve's config outlives us - it is Tailscale's own - so a hub
    // that starts on a different port than last time, or moved because HUB_PORT was taken, must
    // re-point it or the tailnet URL keeps forwarding to a dead port). That covers both this
    // start-up bind and every later rebind from set_phone(), so there is nothing more to do here.
    if (!bind(m_phone)) return false;
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: up after " << ms_since(t_start) << " ms";
    if (!s_private_hub) register_streams();
    return true;
}

void HubServer::loop(bool idle_exit)
{
    auto idle_since = std::chrono::steady_clock::now();
    auto printers_at = std::chrono::steady_clock::now() - std::chrono::milliseconds(PRINTERS_POLL_MS);
    auto install_check_at = std::chrono::steady_clock::now();
    int  install_misses   = 0;
    while (!m_quit) {
        {
            // Two seconds between rounds, cut short by request_quit(): a quit from a signal or the
            // end of the session should not wait out the rest of a round.
            std::unique_lock<std::mutex> lock(m_quit_mutex);
            m_quit_cv.wait_for(lock, std::chrono::seconds(2), [this] { return m_quit.load(); });
        }
        if (m_quit) break;
        flush_logs(); // the file sink buffers; keep hub.log readable while we run
        reap_go2rtc();
        // Work List PR 10: a hidden dispatcher that ended (or crashed) mid-send is settled within a
        // round, not after the send deadline.
        try { worklist_dispatcher_tick(false); } catch (...) {}
        // A hub whose install folder was deleted under it (a scratch test copy that was removed)
        // would serve blank pages for days and be reused by the next slicer. Two stats every
        // SELF_CHECK_INTERVAL_S; when the executable or the web pages are gone on consecutive looks
        // it quits the same way POST /hub/quit does.
        if (std::chrono::steady_clock::now() - install_check_at >= std::chrono::seconds(HubHandover::SELF_CHECK_INTERVAL_S)) {
            install_check_at = std::chrono::steady_clock::now();
            boost::system::error_code ig;
            // The resolved path the hub was started from; the launch path only when that could not be read.
            const std::string& me     = own_exe_identity();
            const bool         exe_ok = fs::exists(fs::path(me.empty() ? current_exe() : me), ig);
            const bool web_ok = fs::exists(fs::path(resources_dir()) / "web" / "orca" / "stream_center.html", ig);
            const HubHandover::SelfCheck sc = HubHandover::self_check(install_misses, exe_ok, web_ok);
            install_misses = sc.misses;
            if (sc.misses > 0)
                BOOST_LOG_TRIVIAL(warning) << "RemoteHub: install check " << sc.misses << "/" << HubHandover::SELF_CHECK_MISSES << ": "
                                           << (exe_ok ? "" : (me.empty() ? current_exe() : me) + " is gone; ")
                                           << (web_ok ? "" : resources_dir() + "/web/orca/stream_center.html is gone");
            if (sc.quit) {
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: the install folder this hub runs from has been removed or emptied, exiting "
                                         << "(a slicer will start a hub from its own install)";
                request_quit("install_missing");
                break;
            }
        }
        // The printers every open window can see, remembered here so /summary and /state can
        // answer once every window is closed. One round costs one loopback GET per instance and
        // runs on this thread, never on a request.
        if (m_poll_now.exchange(false) || std::chrono::steady_clock::now() - printers_at >= std::chrono::milliseconds(PRINTERS_POLL_MS)) {
            printers_at = std::chrono::steady_clock::now();
            try { poll_printers(); } catch (...) {}
            // Work List PR 5: follow the started jobs to Done / Failed / Cancelled.
            if (m_worklist) {
                try {
                    const int changed = m_worklist->observe_printers(worklist_rows(printers_json()), (WorkList::Time) std::time(nullptr));
                    if (changed > 0) BOOST_LOG_TRIVIAL(info) << "RemoteHub: Work List followed " << changed << " job(s)";
                } catch (...) {}
                try { worklist_auto_tick(); } catch (...) {} // PR 7: automatic starts
                try { worklist_dispatcher_tick(true); } catch (...) {} // PR 10: the hidden dispatcher
            }
            try { sweep_derived(); } catch (...) {}
            // Hub-driven Live Activity updates for the phones that turned them on: decided right
            // after the poll, so a push carries the freshest row the hub has. The sends run on
            // AppPush's own worker; this only queues them.
            if (AppPush::live_activity_wanted()) {
                try { AppPush::live_activity_tick(printers_json()); } catch (...) {}
            }
        }
        // A phone subscribed, or the sender pruned one the push service said was gone. Saving
        // from here means the sender thread never has to reach back into HubServer.
        if (WebPush::consume_dirty() || AppPush::consume_dirty()) write_hub_json();
        // LAN discovery: pairing requests that timed out, and the mDNS announcement.
        try { discover_tick(); } catch (...) {}
        if (!idle_exit) continue;
        bool phone;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            phone = m_phone;
        }
        // PR 10: with the hidden dispatcher switched on, armed automatic jobs (and sends or prints to
        // follow) keep the hub up with no window open; it may start the dispatcher for them.
        bool worklist_keeps = false;
        try { worklist_keeps = m_worklist && m_worklist->keeps_hub((WorkList::Time) std::time(nullptr)); } catch (...) {}
        const bool busy = phone || !instances(false).empty() || worklist_keeps;
        const auto now  = std::chrono::steady_clock::now();
        if (busy) idle_since = now;
        else if (now - idle_since > std::chrono::seconds(IDLE_EXIT_SECONDS)) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: idle (phone access off, no slicer running), exiting";
            request_quit("idle");
            break;
        }
    }
}

bool HubServer::shutdown()
{
    // Off the LAN first: a phone that browses now must not find a hub that is going away. The
    // loop thread has ended by now, so the announcement is ours alone (bounded wait, ~1.5 s).
    announce_stop();
    {
        // Nobody is left to answer a prompt.
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        m_pair_hooks = PairHooks();
    }
    {
        // The exit note first, then hub.json: a slicer that finds hub.json gone must find the note.
        const char* reason = m_quit_reason.load();
        json        note;
        note["pid"]    = current_pid();
        note["reason"] = reason ? reason : "exit";
        note["at"]     = (long long) std::time(nullptr);
        write_file(last_exit_json_path(), note.dump());
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: shutting down (" << (reason ? reason : "exit") << ")";
        boost::system::error_code ig;
        long record_pid = 0;
        try {
            record_pid = json::parse(read_file(hub_json_path())).value("pid", 0L);
        } catch (...) {}
        if (HubHandover::remove_record_on_quit(record_pid, current_pid()))
            fs::remove(hub_json_path(), ig);
        else
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: hub.json belongs to pid " << record_pid << ", leaving it";
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_acceptor) m_acceptor->close(ig);
        if (m_admin_acceptor) m_admin_acceptor->close(ig);
    }
    // The accept loops end on the closed acceptors; every open connection is shut down so its
    // blocking read returns, and then we wait for all of those threads - and the helper threads
    // (firewall, Tailscale) - to be gone before anything they use is destroyed. Not under m_mutex:
    // the connections take it. Crash a2375b06 was a tunnel thread destroying its socket after
    // HubApp had already destroyed this server, and the io_context with it.
    // The mosaic's ffmpegs and threads end first: their readers (/relay/mosaic connections) are
    // among the threads waited for below.
    std::shared_ptr<MosaicPipeline> mosaic;
    {
        std::lock_guard<std::mutex> lock(m_mosaic_mutex);
        mosaic.swap(m_mosaic_pipe);
    }
    if (mosaic) mosaic->stop();
    const bool drained = m_life.stop(std::chrono::milliseconds(SHUTDOWN_DRAIN_MS));
    if (!drained)
        BOOST_LOG_TRIVIAL(warning) << "RemoteHub: " << m_life.running() << " connection/helper thread(s) still running after "
                                   << SHUTDOWN_DRAIN_MS << " ms; the server is left in place for them";
#ifndef _WIN32
    if (m_go2rtc_pid > 0) {
        // go2rtc and the ffmpeg it started (its process group): SIGTERM, then SIGKILL; reaped either way.
        HubPlatform::terminate_child_group_posix(m_go2rtc_pid, 2000);
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: go2rtc (pid " << m_go2rtc_pid << ") stopped";
        HubQuit::set_forced_exit_group(0);
        m_go2rtc_pid = 0;
        boost::system::error_code ig;
        fs::remove(fs::path(hub_dir()) / "go2rtc.pid", ig);
    }
#endif
    // WebPush first: it only sets a flag, and it is that flag which lets a push waiting out a
    // retry backoff give up, so the join below does not have to wait for it.
    WebPush::stop();
    AppPush::stop();      // same reason: sets the flag a backoff checks, and drops the credentials
    RemoteNotify::stop(); // let an in-flight relay send finish, then join the worker
    // On Windows the kill-on-close job object takes go2rtc down with us.
    flush_logs();
    return drained;
}

// ------------------------------------------------- LAN discovery and pairing ----
// docs/hub_lan_discovery.md is the protocol; HubPairing.hpp the pure rules it is built from.

void HubServer::set_pair_hooks(PairHooks hooks)
{
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    m_pair_hooks = std::move(hooks);
}

bool HubServer::pair_decide(const std::string& id, bool allow, const char* source)
{
    bool ok;
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        ok = m_pair_requests.decide(id, allow, now_millis());
    }
    if (ok)
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: LAN pairing request " << (allow ? "allowed" : "denied") << " from " << source;
    return ok;
}

bool HubServer::lan_pairing()
{
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    return m_lan_pairing;
}

bool HubServer::reconnect_known()
{
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    return m_reconnect_known;
}

void HubServer::set_lan_pairing(bool on)
{
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        if (m_lan_pairing == on) return;
        m_lan_pairing = on;
    }
    m_announce_dirty = true; // the TXT record says whether requests are taken
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: LAN pairing requests " << (on ? "on" : "off");
}

void HubServer::set_reconnect_known(bool on)
{
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        if (m_reconnect_known == on) return;
        m_reconnect_known = on;
    }
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: automatic reconnect of known phones " << (on ? "on" : "off");
}

int HubServer::known_device_count()
{
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    return (int) m_known_devices.entries().size();
}

int HubServer::forget_known_devices()
{
    int n;
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        n = (int) m_known_devices.entries().size();
        m_known_devices.forget_all();
    }
    write_hub_json();
    BOOST_LOG_TRIVIAL(info) << "RemoteHub: " << n << " phone(s) can no longer reconnect on the LAN without the prompt";
    return n;
}

void HubServer::remember_known_device(const std::string& key, const std::string& label)
{
    if (!HubPairing::valid_device_key(key)) return;
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    m_known_devices.remember(key, HubPairing::sanitize_device_name(label), now_millis());
}

void HubServer::forget_known_device(const std::string& key)
{
    if (key.empty()) return;
    bool gone;
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        gone = m_known_devices.forget(key);
    }
    if (gone) BOOST_LOG_TRIVIAL(info) << "RemoteHub: a phone was removed and can no longer reconnect without the prompt";
}

void HubServer::announce_stop()
{
    HubAnnounce::stop();
    m_announce_active = false;
    m_announced       = HubAnnounce::Service();
}

void HubServer::discover_tick()
{
    const long long          now = now_millis();
    std::vector<std::string> expired;
    PairHooks                hooks;
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        expired = m_pair_requests.expire(now);
        hooks   = m_pair_hooks;
    }
    for (const std::string& id : expired) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: a LAN pairing request was not answered in time and was refused";
        if (hooks.close) hooks.close(id);
    }

    // The announcement: on a change of the phone switch or the pairing setting at once, otherwise
    // every 30 s (the address or the port may have moved under us).
    if (!m_announce_dirty.exchange(false) && now - m_announce_checked_ms < 30 * 1000) return;
    m_announce_checked_ms = now;
    bool        phone, lan;
    int         port;
    std::string hubid, inst;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        phone = m_phone;
        lan   = m_lan;
        port  = m_port;
        hubid = m_identity.hubid;
        inst  = m_hub_instance;
    }
    HubAnnounce::Service want;
    if (phone && lan && port > 0) {
        const std::vector<std::string> ips = lan_ips(); // a socket and a resolver call: never under a lock
        if (!ips.empty()) {
            HubPairing::AnnounceInfo info;
            info.hubid        = hubid;
            info.hub_instance = inst;
            info.name         = hub_name();
            info.version      = SLIC3R_VERSION;
            info.pairing      = lan_pairing();
            want.label        = HubPairing::instance_label(hub_name());
            want.port         = port;
            want.ipv4         = ips.front();
            want.txt          = HubPairing::txt_entries(info);
        }
    }
    const bool changed = !(want == m_announced);
    if (want.port == 0) {
        if (!changed) return;
        if (m_announce_active) BOOST_LOG_TRIVIAL(info) << "RemoteHub: phone access is off, no longer announced on the LAN";
        announce_stop();
        m_announced = want;
        return;
    }
    // A failed start is retried on this 30 s tick too, not only when something changes.
    if (!HubPairing::announce_due(true, changed, m_announce_active)) return;
    m_announce_active = HubAnnounce::start(want);
    m_announced       = want;
}

json HubServer::discover_json()
{
    json j;
    const long long now = now_millis();
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    j["lan_pairing"]     = m_lan_pairing;
    j["reconnect_known"] = m_reconnect_known;
    j["announcing"]      = m_announce_active.load();
    j["service_type"]    = HubPairing::SERVICE_TYPE;
    const HubPairing::PendingView p = m_pair_requests.pending();
    if (p.id.empty()) j["pending"] = nullptr;
    else j["pending"] = json{ { "id", p.id }, { "device", p.device }, { "ip", p.ip }, { "code", p.code },
                              { "expires_in", std::max<long long>(0, (p.expires_at_ms - now) / 1000) } };
    j["known_devices"] = json::array();
    for (const auto& e : m_known_devices.entries())
        j["known_devices"].push_back(json{ { "key", e.key }, { "label", e.label }, { "added", e.added_ms }, { "seen", e.seen_ms } });
    return j;
}

void HubServer::handle_discover(tcp::socket& client, Request& r, const std::string& rest, const std::string& peer_ip,
                                bool peer_loopback, bool peer_private, bool phone)
{
    // Never cached, never framed, and no CORS headers at all: a web page elsewhere on the LAN
    // cannot read any of these answers.
    auto send = [&client](int status, const json& j, const std::string& extra = std::string()) {
        respond(client, status, "application/json", j.dump(), "Cache-Control: no-store\r\nX-Frame-Options: DENY\r\n" + extra);
    };
    bool pairing_on, reconnect_on;
    {
        std::lock_guard<std::mutex> lock(m_pair_mutex);
        pairing_on   = m_lan_pairing;
        reconnect_on = m_reconnect_known;
    }

    // Who is this hub? Harmless, and answered to anybody who reached the listener: the same facts
    // the mDNS TXT record carries. Never the token.
    if (rest == "id") {
        if (r.method != "GET") { send(405, json{ { "error", "method_not_allowed" } }); return; }
        std::string hubid, inst;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hubid = m_identity.hubid;
            inst  = m_hub_instance;
        }
        send(200, json{ { "service", "edgeslicer-hub" }, { "proto", HubPairing::PROTOCOL_VERSION }, { "hubid", hubid },
                        { "hub_instance", inst }, { "name", hub_name() }, { "version", std::string(SLIC3R_VERSION) },
                        { "pairing", pairing_on && phone }, { "reconnect", pairing_on && reconnect_on && phone } });
        return;
    }

    // Everything else is the pairing routes: the LAN only.
    const bool through_serve = r.forwarded || r.funnel || !r.ts_login.empty();
    const auto verdict       = HubPairing::check_origin(peer_loopback, peer_private, r.via_relay, through_serve, phone, pairing_on);
    if (verdict != HubPairing::OriginVerdict::Ok) {
        send(403, json{ { "error", HubPairing::origin_error(verdict) } });
        return;
    }
    if (r.method != "POST") { send(405, json{ { "error", "method_not_allowed" } }); return; }
    if (r.sec_fetch_site == "cross-site") { send(403, json{ { "error", "cross_site" } }); return; }
    if (r.content_type.compare(0, 16, "application/json") != 0) { send(415, json{ { "error", "content_type" } }); return; }
    std::string body;
    if (!read_small_body(client, r, body, 4096)) { send(413, json{ { "error", "too_large" } }); return; }
    json in;
    try { in = json::parse(body); } catch (...) {}
    if (!in.is_object()) { send(400, json{ { "error", "bad_json" } }); return; }
    auto str = [](const json& o, const char* k) {
        return (o.is_object() && o.contains(k) && o[k].is_string()) ? o[k].get<std::string>() : std::string();
    };
    const long long now = now_millis();

    if (rest == "pair/challenge") {
        if (!reconnect_on) { send(403, json{ { "error", "reconnect_off" } }); return; }
        HubPairing::Challenges::Issued is;
        {
            std::lock_guard<std::mutex> lock(m_pair_mutex);
            is = m_pair_challenges.issue(now);
        }
        if (is.nonce.empty()) { send(503, json{ { "error", "no_challenge" } }); return; }
        send(200, json{ { "nonce", is.nonce }, { "hub_key", is.hub_key }, { "expires_in", is.expires_in_ms / 1000 } });
        return;
    }

    if (rest == "pair") {
        const std::string device = str(in, "device"), secret = str(in, "secret");
        if (!HubPairing::valid_secret(secret)) { send(400, json{ { "error", "bad_secret" } }); return; }
        const bool  requested = in.contains("known") && in["known"].is_object();
        const json  known     = requested ? in["known"] : json::object();
        std::string hubid;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            hubid = m_identity.hubid;
        }
        HubPairing::CreateResult     res;
        HubPairing::ReconnectVerdict rv;
        HubPairing::PendingView      view;
        PairHooks                    hooks;
        std::string                  label;
        bool                         no_prompt = false;
        {
            std::lock_guard<std::mutex> lock(m_pair_mutex);
            rv = HubPairing::verify_reconnect(m_pair_challenges, m_known_devices, m_reconnect_known, requested, str(known, "key"),
                                              str(known, "nonce"), str(known, "proof"), secret, hubid, now);
            const bool auto_ok = rv == HubPairing::ReconnectVerdict::Approved;
            hooks              = m_pair_hooks;
            if (!auto_ok && !hooks.show) no_prompt = true;
            else {
                // A reconnecting phone is named by what it registered as, never by what this
                // request claims.
                if (auto_ok)
                    if (const auto* e = m_known_devices.find(str(known, "key"))) label = e->label;
                res = m_pair_requests.create(peer_ip, auto_ok && !label.empty() ? label : device, secret, now, auto_ok);
                if (auto_ok && res.outcome == HubPairing::CreateOutcome::Created) m_known_devices.touch(str(known, "key"), now);
                view = m_pair_requests.pending();
            }
        }
        if (no_prompt) { send(503, json{ { "error", "no_prompt" } }); return; }
        const bool auto_ok = rv == HubPairing::ReconnectVerdict::Approved;
        switch (res.outcome) {
        case HubPairing::CreateOutcome::Invalid: send(400, json{ { "error", "bad_secret" } }); return;
        case HubPairing::CreateOutcome::Busy:
        case HubPairing::CreateOutcome::RateLimited: {
            const long long s     = (res.retry_after_ms + 999) / 1000;
            const bool      busy  = res.outcome == HubPairing::CreateOutcome::Busy;
            if (!busy) BOOST_LOG_TRIVIAL(warning) << "RemoteHub: LAN pairing request from " << peer_ip << " refused (rate limit)";
            send(busy ? 409 : 429, json{ { "error", busy ? "busy" : "rate_limited" }, { "retry_after", s } },
                 "Retry-After: " + std::to_string(s) + "\r\n");
            return;
        }
        case HubPairing::CreateOutcome::Created: break;
        }
        if (auto_ok) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: known phone '" << res.device << "' reconnected from " << peer_ip
                                    << " (key agreement verified, no prompt)";
            if (hooks.notice) hooks.notice("Phone reconnected", res.device + " reconnected to this hub over the local network.");
            write_hub_json(); // its last-seen time
        } else {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: LAN pairing request from " << peer_ip << " ('" << res.device
                                    << "'), asking on the PC (reconnect check: " << HubPairing::reconnect_verdict_name(rv) << ")";
            if (hooks.show && !view.id.empty()) hooks.show(view);
        }
        send(202, json{ { "id", res.id }, { "code", res.code }, { "expires_in", res.expires_in_ms / 1000 }, { "poll_after", 2 },
                        { "auto", auto_ok } });
        return;
    }

    if (rest == "pair/status") {
        HubPairing::PollResult pr;
        {
            std::lock_guard<std::mutex> lock(m_pair_mutex);
            pr = m_pair_requests.poll(str(in, "id"), str(in, "secret"), now);
        }
        switch (pr.outcome) {
        case HubPairing::PollOutcome::Unknown: send(404, json{ { "error", "unknown" } }); return;
        case HubPairing::PollOutcome::Pending:
            send(200, json{ { "state", "pending" }, { "expires_in", pr.expires_in_ms / 1000 }, { "poll_after", 2 } });
            return;
        case HubPairing::PollOutcome::Denied: send(200, json{ { "state", "denied" } }); return;
        case HubPairing::PollOutcome::Expired: send(200, json{ { "state", "expired" } }); return;
        case HubPairing::PollOutcome::Cancelled: send(200, json{ { "state", "cancelled" } }); return;
        case HubPairing::PollOutcome::Approved: break;
        }
        // Read at delivery, not at approval: a "new link" in between hands over the new one.
        const PhoneLinks links = phone_links();
        json             pair  = pair_json(false);
        std::string      token;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            token = m_token;
        }
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: LAN pairing: the phone link was handed to " << peer_ip;
        send(200, json{ { "state", "approved" }, { "token", token }, { "url", links.lan }, { "pair", pair } });
        return;
    }

    if (rest == "pair/cancel") {
        const std::string id = str(in, "id");
        bool              ok, was_prompted;
        PairHooks         hooks;
        {
            std::lock_guard<std::mutex> lock(m_pair_mutex);
            was_prompted = m_pair_requests.pending().id == id;
            ok           = m_pair_requests.cancel(id, str(in, "secret"), now);
            hooks        = m_pair_hooks;
        }
        if (!ok) { send(404, json{ { "error", "unknown" } }); return; }
        if (was_prompted && hooks.close) hooks.close(id);
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: a LAN pairing request was withdrawn by the phone";
        send(200, json{ { "state", "cancelled" } });
        return;
    }
    send(404, json{ { "error", "no_such_route" } });
}

// ------------------------------------------------------------ tray icon ----

// The hub's face on the desktop: phone access toggle, the hub page (QR code, link, open
// slicers), a new slicer window, quit. Double-click opens the page.
class HubTaskBarIcon : public wxTaskBarIcon
{
public:
    enum { ID_STATUS = wxID_HIGHEST + 100, ID_PHONE, ID_NEWLINK, ID_PAGE, ID_NEW, ID_NEW_HIDDEN, ID_QUIT,
           ID_LANPAIR, ID_RECONNECT, ID_FORGET_KNOWN,
           ID_INST_FIRST = wxID_HIGHEST + 200, ID_INST_PER = 3, ID_INST_MAX = 32,
           ID_INST_LAST = ID_INST_FIRST + ID_INST_PER * ID_INST_MAX };

    HubTaskBarIcon(HubServer& server, std::function<void()> on_quit) : m_server(server), m_on_quit(std::move(on_quit))
    {
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_server.set_phone(!m_server.snapshot().phone, ""); refresh(); }, ID_PHONE);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) {
            // The only thing in this menu that breaks something a person made; ask in those words.
#ifdef __APPLE__
            mac_activate_app(); // the hub is a menu-bar (accessory) app: bring the question to the front
#endif
            if (wxMessageBox("Make a new phone link?\n\nThe link this hub is using now stops working. Saved links, QR codes "
                             "and home-screen icons made from it all have to be made again from the new code. Phones paired with "
                             "the old link also stop getting notifications until they are paired again.",
                             "New phone link", wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION) != wxYES)
                return;
            // Phones that registered for notifications can reconnect on the LAN by themselves, even
            // with the new link (docs/hub_lan_discovery.md). When the link is replaced because a
            // phone was lost or given away, that is exactly what must not happen - so this is asked,
            // and acted on, BEFORE the old link dies: otherwise a known phone could reconnect in the
            // moment between the new link and the answer.
            if (m_server.known_device_count() > 0 &&
                wxMessageBox("Should the phones that were already paired be able to reconnect on this network by themselves?\n\n"
                             "Choose No if you are making the new link because a phone was lost, stolen or given away: then every "
                             "phone has to be paired again (QR code, or a request you allow here).",
                             "New phone link", wxYES_NO | wxYES_DEFAULT | wxICON_QUESTION) == wxNO)
                m_server.forget_known_devices();
            m_server.new_link();
            refresh();
            open_page(); // where the new code is
        }, ID_NEWLINK);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_server.set_lan_pairing(!m_server.lan_pairing()); }, ID_LANPAIR);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_server.set_reconnect_known(!m_server.reconnect_known()); }, ID_RECONNECT);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) {
#ifdef __APPLE__
            mac_activate_app();
#endif
            if (wxMessageBox("Forget every phone that can reconnect by itself?\n\nA phone that still has a working link registers "
                             "again the next time its app starts. To lock a phone out, also make a new phone link (and answer No "
                             "to the question about paired phones).",
                             "Phones that reconnect by themselves", wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION) == wxYES)
                m_server.forget_known_devices();
        }, ID_FORGET_KNOWN);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { open_page(); }, ID_PAGE);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_server.spawn_slicer(""); }, ID_NEW);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_server.spawn_slicer("", true); }, ID_NEW_HIDDEN);
        Bind(wxEVT_MENU, [this](wxCommandEvent& e) {
            const int n = (e.GetId() - ID_INST_FIRST) / ID_INST_PER, what = (e.GetId() - ID_INST_FIRST) % ID_INST_PER;
            if (n < 0 || n >= (int) m_menu_pids.size()) return;
            const long pid = m_menu_pids[n];
            HubServer* s   = &m_server;
            // HTTP: never on the tray's (GUI) thread. Counted by the server, which waits for it.
            s->spawn([s, pid, what]() {
                if (what == 2) s->instance_quit(pid, false);
                else           s->instance_window(pid, what == 0);
            });
        }, ID_INST_FIRST, ID_INST_LAST);
        Bind(wxEVT_MENU, [this](wxCommandEvent&) { m_on_quit(); }, ID_QUIT);
        Bind(wxEVT_TASKBAR_LEFT_DCLICK, [this](wxTaskBarIconEvent&) { open_page(); });
    }

    void set_icon(const wxIcon& icon)
    {
        m_icon = icon;
        refresh();
    }

    // A printer event, as the balloon the tray icon already owns (Shell_NotifyIcon's NIF_INFO on
    // Windows). Called from the server thread, so the work is handed to the GUI thread; the icon
    // may be gone by then, which is why it is looked up again rather than captured.
    void balloon(const std::string& title, const std::string& text, const std::string& severity)
    {
        // Test harnesses only: a hub on an emulated printer must not put its notices on the desktop of whoever
        // runs the gate. The event itself is stored and delivered as always (accept_event).
        static const bool off = std::getenv("SNORCA_NO_TRAY_NOTICES") != nullptr;
        if (off) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: tray notice not shown (SNORCA_NO_TRAY_NOTICES): " << title;
            return;
        }
        HubTaskBarIcon* self = this; // the concrete type: show_notification() is ours, not wxTaskBarIcon's
        const wxString t = wxString::FromUTF8(title), b = wxString::FromUTF8(text);
        const int      flags = severity == "error" ? wxICON_ERROR : severity == "warning" ? wxICON_WARNING : wxICON_INFORMATION;
        wxTheApp->CallAfter([self, t, b, flags]() {
#if defined(__WXMSW__) && wxUSE_TASKBARICON_BALLOONS
            self->ShowBalloon(t.IsEmpty() ? wxString("Edge Hub") : t, b, 10000, flags);
#elif !defined(__WXMSW__) && wxUSE_NOTIFICATION_MESSAGE
            self->show_notification(t, b, flags); // macOS notification centre / the desktop's notifier
#else
            (void) self; (void) t; (void) b; (void) flags;
#endif
        });
    }

    void refresh()
    {
        const HubServer::Snapshot st = m_server.snapshot();
        wxString tip = "Edge Hub";
        tip += st.phone ? "\nPhone access on" : "\nPhone access off";
        tip += wxString::Format("\n%d slicer window%s open", st.instances, st.instances == 1 ? "" : "s");
        if (st.hidden > 0) tip += wxString::Format(" (%d hidden)", st.hidden);
        if (st.attention > 0) tip += wxString::Format("\n%d need%s attention on the PC", st.attention, st.attention == 1 ? "s" : "");
        if (m_icon.IsOk()) SetIcon(m_icon, tip);
    }

    wxMenu* CreatePopupMenu() override
    {
        const HubServer::Snapshot st = m_server.snapshot();
        auto* menu = new wxMenu;
        menu->Append(ID_STATUS, wxString::Format("Edge Hub: %d slicer window%s open", st.instances, st.instances == 1 ? "" : "s"))->Enable(false);
        menu->AppendSeparator();
        menu->AppendCheckItem(ID_PHONE, "Phone access")->Check(st.phone);
        menu->Append(ID_NEWLINK, "New phone link (breaks saved links and icons)...");
        {
            // LAN discovery (docs/hub_lan_discovery.md).
            auto* lan = new wxMenu;
            lan->AppendCheckItem(ID_LANPAIR, "Allow pairing requests from phones on this network")->Check(m_server.lan_pairing());
            lan->AppendCheckItem(ID_RECONNECT, "Reconnect known phones automatically")->Check(m_server.reconnect_known());
            const int known = m_server.known_device_count();
            lan->Append(ID_FORGET_KNOWN, wxString::Format("Forget phones that reconnect by themselves (%d)...", known))->Enable(known > 0);
            menu->AppendSubMenu(lan, "Phone pairing on this network");
        }
        menu->Append(ID_PAGE, st.phone ? "Open hub page (QR code, link, slicers)" : "Open hub page");
        menu->Append(ID_NEW, "Open a new slicer window");
        menu->Append(ID_NEW_HIDDEN, "Open a new hidden slicer");
        // Cheap: pid / title / hidden all come from <datadir>/hub/instances/<pid>.json.
        m_menu_pids.clear();
        auto* subs = new wxMenu;
        int   n    = 0;
        for (const Instance& inst : m_server.instances(false)) {
            if (n >= ID_INST_MAX) break;
            const int base = ID_INST_FIRST + n * ID_INST_PER;
            auto*     one  = new wxMenu;
            one->Append(base + 0, "Show window")->Enable(inst.hidden);
            one->Append(base + 1, "Hide window")->Enable(!inst.hidden);
            one->AppendSeparator();
            one->Append(base + 2, "Quit this window");
            subs->AppendSubMenu(one, wxString::Format(wxT("%d \u00B7 %s%s%s"), n + 1, // wide literal: a narrow UTF-8 dot came out as "Â·" (2026-09-06)
                inst.title.empty() ? wxString("Untitled") : wxString::FromUTF8(inst.title), inst.hidden ? wxString("  (hidden)") : wxString(),
                inst.needs_attention ? wxString("  (needs attention)") : wxString()));
            m_menu_pids.push_back(inst.pid);
            ++n;
        }
        if (n == 0) subs->Append(wxID_ANY, "No slicer is running")->Enable(false);
        menu->AppendSubMenu(subs, "Slicer windows");
        menu->AppendSeparator();
        menu->Append(ID_QUIT, "Quit hub (stops phone access and camera relays)");
        return menu;
    }

private:
#if !defined(__WXMSW__) && wxUSE_NOTIFICATION_MESSAGE
    // wx's portable notification. The last one is kept so it is not destroyed while it is still
    // showing on platforms that tie its lifetime to the object; a newer one replaces it.
    std::unique_ptr<wxNotificationMessage> m_note;
    void show_notification(const wxString& title, const wxString& text, int flags)
    {
        m_note.reset(new wxNotificationMessage(title.IsEmpty() ? wxString("Edge Hub") : title, text, nullptr, flags));
        m_note->Show(10);
    }
#endif
    void open_page()
    {
        // The hub page lives on the control plane, not on the listener a tunnel can front.
        Slic3r::GUI::launch_default_browser(wxString::Format("http://127.0.0.1:%d/hub/", m_server.snapshot().admin_port));
    }

    HubServer&            m_server;
    std::function<void()> m_on_quit;
    wxIcon                m_icon;
    std::vector<long>     m_menu_pids; // menu order -> pid, rebuilt with every popup
};

// "<device> wants to connect to this hub - Allow / Deny" (docs/hub_lan_discovery.md). Modeless, so
// the hub's GUI thread never waits on it and a timeout or the phone's own Cancel can close it. Deny
// is the default button, Escape and the window's X are Deny, and the device name was already
// stripped of control and bidi characters (HubPairing::sanitize_device_name) and is shown as plain
// text (SetLabelText: no mnemonics). It must be a wxDialog: HubApp::FilterEvent turns a close of
// anything else into a hub quit.
class PairPromptDialog : public wxDialog
{
public:
    PairPromptDialog(const HubPairing::PendingView& v, std::function<void(bool)> on_answer)
        : wxDialog(nullptr, wxID_ANY, "Edge Hub - connect a phone?", wxDefaultPosition, wxDefaultSize,
                   wxDEFAULT_DIALOG_STYLE | wxSTAY_ON_TOP)
        , m_id(v.id)
        , m_on_answer(std::move(on_answer))
    {
        auto* top = new wxBoxSizer(wxVERTICAL);
        auto  text = [this, top](const wxString& s, int point_delta, bool bold, int gap) {
            auto* t = new wxStaticText(this, wxID_ANY, wxEmptyString);
            t->SetLabelText(s);
            wxFont f = t->GetFont();
            if (point_delta) f.SetPointSize(f.GetPointSize() + point_delta);
            if (bold) f.SetWeight(wxFONTWEIGHT_BOLD);
            t->SetFont(f);
            t->Wrap(FromDIP(420));
            top->Add(t, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(gap));
            return t;
        };
        text(wxString::FromUTF8(v.device) + " wants to connect to this hub", 2, true, 18);
        text("The request came from " + wxString::FromUTF8(v.ip) + " on this network. Allow it only if this is your own "
             "device and it shows the same code:", 0, false, 12);
        text(wxString::FromUTF8(HubPairing::spaced_code(v.code)), 10, true, 10);
        text("Allowing gives the device this hub's phone link: it can see your printers and cameras and control prints. "
             "If you do not recognise it, choose Deny. The request is refused by itself after two minutes.", 0, false, 12);
        auto* buttons = new wxBoxSizer(wxHORIZONTAL);
        auto* deny    = new wxButton(this, wxID_CANCEL, "Deny");
        auto* allow   = new wxButton(this, wxID_OK, "Allow");
        buttons->AddStretchSpacer();
        buttons->Add(deny, 0, wxRIGHT, FromDIP(8));
        buttons->Add(allow, 0);
        top->Add(buttons, 0, wxEXPAND | wxALL, FromDIP(18));
        deny->SetDefault();
        deny->SetFocus();
        SetEscapeId(wxID_CANCEL);
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer(false); }, wxID_CANCEL);
        Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { answer(true); }, wxID_OK);
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { answer(false); });
        SetSizerAndFit(top);
        CentreOnScreen();
    }

    const std::string& id() const { return m_id; }

    // The request ended without an answer from here (timed out, the phone cancelled, the hub stops).
    void dismiss()
    {
        m_answered = true;
        Destroy();
    }

private:
    void answer(bool allow)
    {
        if (m_answered) return;
        m_answered = true;
        if (m_on_answer) m_on_answer(allow);
        Destroy();
    }

    std::string               m_id;
    std::function<void(bool)> m_on_answer;
    bool                      m_answered { false };
};

// A wxApp with no windows: the tray icon plus the server running on its own thread.
//
// Every way the hub is asked to stop ends in HubServer::request_quit(): the tray's Quit, POST
// /hub/quit, the idle and install checks, SIGTERM / SIGINT / SIGHUP (macOS, Linux), WM_CLOSE
// (Windows, to the tray icon's hidden window), macOS's power-off notice and the end of the session.
// loop() then returns, its thread hands over to the GUI thread, which leaves the main loop, and
// OnExit() runs the one stop_server(): go2rtc stopped by pid, the listeners closed, hub.json
// removed, "RemoteHub: shutting down" in hub.log. The one exception is the end of the session
// (wxEVT_END_SESSION), after which the OS may end the process without going back to the main
// loop - there stop_server() runs right away. Once the quit has begun a watchdog gives the process
// HubQuit::SHUTDOWN_DEADLINE_MS to be gone, and a second signal ends it at once; both stop
// go2rtc's process group first (Windows: the kill-on-close job does it).
class HubApp : public wxApp
{
public:
    HubApp(std::string token, bool phone) : m_owned(new HubServer(std::move(token), phone)), m_server(*m_owned) {}

#ifdef __WXOSX__
    // Before NSApp finishes launching, so the Dock never shows a tile for the hub. It is the
    // bundle's own executable, so without this macOS treats it as a second EdgeSlicer: a Dock
    // icon of its own (the bundle icon) that, when clicked, activated a process with no windows
    // and the slicer's window seemed to hide itself.
    void OSXOnWillFinishLaunching() override
    {
        wxApp::OSXOnWillFinishLaunching();
        mac_make_accessory_app();
    }
#endif

    bool OnInit() override
    {
        SetAppName("Edge Hub");
        SetExitOnFrameDelete(false); // no frames: the loop runs until the server thread ends
        wxInitAllImageHandlers();
        // Before start(): from here on a request to terminate takes the clean way out, and start()
        // is what launches go2rtc. A request that arrives while start() runs is acted on as soon as
        // loop() begins.
        watch_for_quit_requests();
        if (!m_server.start()) {
            BOOST_LOG_TRIVIAL(error) << "RemoteHub: could not start the listener";
            stop_watching(); // OnExit() does not run after a failed OnInit()
            return false;
        }
        m_icon = new HubTaskBarIcon(m_server, [this]() { m_server.request_quit("tray"); });
        wxIcon icon(wxString::FromUTF8(Slic3r::var("EdgeSlicer.ico")), wxBITMAP_TYPE_ICO);
        if (!icon.IsOk()) icon = wxIcon(wxString::FromUTF8(Slic3r::var("Snapmaker_Orca_128px.png")), wxBITMAP_TYPE_PNG);
        m_icon->set_icon(icon);
        // From here on a printer event shows on the PC as well (accept_event decides which ones).
        set_balloon([this](const std::string& title, const std::string& text, const std::string& severity) {
            if (m_icon) m_icon->balloon(title, text, severity);
        });
        // LAN pairing: the Allow / Deny prompt and the "reconnected" notice (server threads call
        // these; the work is handed to this GUI thread).
        {
            HubServer::PairHooks hooks;
            hooks.show   = [this](const HubPairing::PendingView& v) { CallAfter([this, v]() { show_pair_prompt(v); }); };
            hooks.close  = [this](const std::string& id) { CallAfter([this, id]() { close_pair_prompt(id); }); };
            hooks.notice = [](const std::string& title, const std::string& text) {
                if (BalloonFn fn = balloon_fn()) fn(title, text, "info");
            };
            m_server.set_pair_hooks(std::move(hooks));
        }
        m_thread = std::thread([this]() {
            m_server.loop(false);
            arm_watchdog(); // the quit has begun, whatever asked for it
            CallAfter([this]() {
                if (m_icon) m_icon->RemoveIcon();
                ExitMainLoop();
            });
        });
        // Keep the tooltip's instance count fresh.
        m_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { if (m_icon) m_icon->refresh(); });
        m_timer.Start(5000);
        return true;
    }

    int OnExit() override
    {
        stop_server(nullptr);
        stop_watching();
        delete m_icon;
        m_icon = nullptr;
        return 0;
    }

#ifdef __WXMSW__
    // WM_CLOSE to the only wx window this process has, wxTaskBarIcon's hidden one (class
    // wxWindowNR; a tool that closes an app's windows). Closing it used to destroy that window and
    // leave the hub running with no tray icon; now it is the tray's Quit. `taskkill /PID <pid>`
    // without /F is no way to reach it: tried 2026-10-12, it closed a driver (NVOpenGLPbuffer) and
    // an IME window of the hub and left wxWindowNR alone. Every event passes through here, and only
    // this one is taken.
    int FilterEvent(wxEvent& event) override
    {
        if (event.GetEventType() == wxEVT_CLOSE_WINDOW && !m_stopped && wxDynamicCast(event.GetEventObject(), wxDialog) == nullptr) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: asked to close (WM_CLOSE), quitting as the tray's Quit does";
            arm_watchdog();
            m_server.request_quit("close");
            return Event_Processed; // the window stays; the quit takes it down with everything else
        }
        return wxApp::FilterEvent(event);
    }
#endif

private:
    void watch_for_quit_requests()
    {
        s_app = this;
#ifndef _WIN32
        // macOS sends SIGTERM at logout and restart to whatever has not quit by then, `kill` sends
        // it by default, SIGINT is ^C in the terminal that started a hub by hand and SIGHUP that
        // terminal closing. The callback runs on HubQuit's own thread, never in signal context.
        HubQuit::install_signal_handlers({ SIGTERM, SIGINT, SIGHUP }, [this](int sig) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: " << HubQuit::signal_name(sig)
                                    << " received, quitting as the tray's Quit does (a second signal exits at once)";
            arm_watchdog();
            m_server.request_quit("signal");
        });
#endif
#ifdef __APPLE__
        mac_on_power_off(&HubApp::on_power_off);
#endif
        // Logout, restart or shut down. wxApp's own handlers would Close() the top window - on
        // Windows that is the tray icon's hidden window, whose loss left the process without an
        // icon and without a clean stop - and on Windows end with exit() from inside the window
        // procedure. Neither handler below calls Skip(), so those never run.
        Bind(wxEVT_QUERY_END_SESSION, [](wxCloseEvent& e) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: the session is ending (" << (e.GetLoggingOff() ? "log off" : "restart or shut down")
                                    << "); not objecting";
        });
        Bind(wxEVT_END_SESSION, [this](wxCloseEvent&) {
            // The OS may end the process as soon as this returns (Windows), or call exit() right
            // after it (macOS, applicationWillTerminate), so the stop happens here and now.
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: the session is ending, stopping now";
            stop_server("session_end");
            if (m_icon) m_icon->RemoveIcon();
            stop_watching();
            flush_logs();
            // And leave on our own if the OS has not ended the process by then (OnExit() finds
            // the server stopped already).
            ExitMainLoop();
        });
    }

    // Undo watch_for_quit_requests(): the signal callback and the power-off notice use this app.
    void stop_watching()
    {
        s_app = nullptr;
#ifndef _WIN32
        HubQuit::uninstall_signal_handlers();
#endif
    }

#ifdef __APPLE__
    // NSWorkspaceWillPowerOffNotification (main thread): logout, restart or shut down was chosen.
    // It comes before the quit Apple event (wxEVT_QUERY_END_SESSION / wxEVT_END_SESSION) and before
    // any SIGTERM, so the hub may well be gone before either arrives.
    static void on_power_off()
    {
        if (HubApp* app = s_app) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: this Mac is logging out, restarting or shutting down; quitting";
            app->arm_watchdog();
            app->m_server.request_quit("session_end");
        }
    }
#endif

    // The safety net: the process is gone within HubQuit::SHUTDOWN_DEADLINE_MS of the quit
    // beginning, stopped cleanly or not. Any thread; the first call sets the deadline.
    void arm_watchdog()
    {
        m_watchdog.arm(std::chrono::milliseconds(HubQuit::SHUTDOWN_DEADLINE_MS), []() {
            BOOST_LOG_TRIVIAL(error) << "RemoteHub: still running " << HubQuit::SHUTDOWN_DEADLINE_MS / 1000
                                     << " s after it began to quit; exiting now";
            flush_logs();
            HubQuit::forced_exit(3); // go2rtc's process group first (POSIX); Windows: its job goes with us
        });
    }

    // The one clean stop: the server thread joined, then shutdown(). GUI thread; runs once, from
    // OnExit() or from the end of the session, whichever comes first.
    void stop_server(const char* reason)
    {
        if (m_stopped) return;
        m_stopped = true;
        arm_watchdog();
        m_timer.Stop();
        set_balloon(nullptr); // the icon is about to go; nothing may reach it after this
        m_server.set_pair_hooks(HubServer::PairHooks()); // ... nor a pairing prompt
        if (m_prompt) {
            m_prompt->dismiss();
            m_prompt = nullptr;
        }
        m_server.request_quit(reason);
        if (m_thread.joinable()) m_thread.join();
        if (!m_server.shutdown()) {
            // A connection or helper thread is still running and still uses the server. Leave it
            // alive for them; the process is about to exit and takes everything with it. Destroying
            // it here is what crashed (a2375b06).
            (void) m_owned.release();
        }
    }

    // GUI thread only. One pending request at a time (HubPairing::Requests), so one prompt.
    void show_pair_prompt(const HubPairing::PendingView& v)
    {
        if (m_stopped) return;
        if (m_prompt) {
            m_prompt->dismiss();
            m_prompt = nullptr;
        }
#ifdef __APPLE__
        mac_activate_app(); // the hub is a menu-bar (accessory) app: bring the question to the front
#endif
        const std::string id = v.id;
        m_prompt = new PairPromptDialog(v, [this, id](bool allow) {
            m_prompt = nullptr;
            m_server.pair_decide(id, allow, "the PC prompt");
        });
        m_prompt->Show();
        m_prompt->Raise();
        m_prompt->RequestUserAttention();
    }

    void close_pair_prompt(const std::string& id)
    {
        if (m_prompt && m_prompt->id() == id) {
            m_prompt->dismiss();
            m_prompt = nullptr;
        }
    }

    PairPromptDialog* m_prompt { nullptr };
    inline static HubApp* s_app { nullptr }; // for on_power_off(); set and read on the GUI thread only
    std::unique_ptr<HubServer> m_owned; // released, not destroyed, if shutdown() could not drain
    HubServer&      m_server;
    HubTaskBarIcon* m_icon { nullptr };
    std::thread     m_thread;
    wxTimer         m_timer;
    bool            m_stopped { false }; // stop_server() has run (GUI thread only)
    HubQuit::Watchdog m_watchdog;        // declared last: destroyed (and so disarmed) first
};

int run_server(const std::string& token_hint, bool phone_on)
{
    ensure_dirs();
    try {
        // Only one hub per data dir. The lock first: it also covers a hub that is still starting
        // and has no hub.json yet, which the query below cannot see - and it comes before the log,
        // because opening hub.log truncates it, and a second hub used to wipe the running one's.
        long          holder = 0;
        const LockTry lock   = take_hub_lock(holder);
        set_log_path_and_level(lock == LockTry::Busy ? "hub_refused.log" : "hub.log", 3); // <datadir>/log/hub.log.<n>
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: starting, version " << SLIC3R_VERSION << ", data dir " << data_dir();
        if (lock == LockTry::Busy) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: another hub (pid " << holder << ") holds " << hub_lock_path()
                                    << " (starting or running), exiting";
            return 0;
        }
        if (lock == LockTry::Error)
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: could not lock " << hub_lock_path() << "; starting without the one-hub lock";
#ifndef _WIN32
        ::signal(SIGPIPE, SIG_IGN);
#endif
        // ... and a hub from a build before the lock, which never takes it.
        Info existing = query();
        if (existing.alive) {
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: another hub (pid " << existing.pid << ") is already running, exiting";
            return 0;
        }
        // The tray app owns the server from here; wxEntry returns when it quits.
        wxApp::SetInstance(new HubApp(valid_token(token_hint) ? token_hint : std::string(), phone_on));
#ifdef _WIN32
        // wxEntry wants argv in the ANSI code page; hand it just the module path (GUI_Init does the same).
        wchar_t module_path[MAX_PATH + 1] = {};
        ::GetModuleFileNameW(nullptr, module_path, MAX_PATH);
        char module_ansi[MAX_PATH * 2 + 1] = {};
        ::WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, module_path, -1, module_ansi, sizeof(module_ansi), nullptr, nullptr);
        int   argc   = 1;
        char* argv[] = { module_ansi, nullptr };
#else
        int   argc   = 1;
        char  name[] = "snapmaker-orca";
        char* argv[] = { name, nullptr };
#endif
        return wxEntry(argc, argv);
    } catch (const std::exception& e) {
        // No console to see it on: leave a note next to the state files.
        boost::nowide::ofstream f((fs::path(hub_dir()) / "hub_error.txt").string(), std::ios::trunc);
        f << "RemoteHub died: " << e.what() << "\n";
        BOOST_LOG_TRIVIAL(error) << "RemoteHub died: " << e.what();
        return 1;
    }
}

// --------------------------------------------------------------- client ----

static std::mutex  s_state_mutex;
// --no-hub / marker file (init_hub_mode): this copy is a client of the running hub only.
static std::atomic<bool> s_no_hub { false };
static std::atomic<bool> s_no_hub_logged { false };
static std::string s_last_state;
// ensure_running() one caller at a time within this process: the startup call
// (GUI_App::start_remote_access), the Stream tab and the Home tab can all ask at once, and two
// callers that both find no hub would both spawn one. The second caller now waits and finds the
// first one's hub.
static std::mutex  s_ensure_mutex;

std::string Info::url() const
{
    return (alive && phone && !ips.empty()) ? "http://" + ips.front() + ":" + std::to_string(port) + "/r/" + token + "/" : "";
}

std::string Info::json() const
{
    nlohmann::json j;
    j["on"]    = alive && phone;
    j["port"]  = port;
    j["token"] = token;
    j["ips"]   = ips;
    j["url"]   = url();
    j["remote_url"] = remote_url;
    j["relay_url"]  = relay_url;
    j["hubid"]      = hubid;
    return j.dump();
}

static Info parse_info(const std::string& body)
{
    Info i;
    try {
        json j        = json::parse(body);
        i.alive       = j.value("alive", false);
        i.pid         = j.value("pid", 0L);
        i.port        = j.value("port", 0);
        i.admin_port  = j.value("admin_port", 0);
        i.phone       = j.value("phone", false);
        i.token       = j.value("token", "");
        i.go2rtc_port = j.value("go2rtc_port", 0);
        i.relay_port  = j.value("relay_port", 0);
        if (j.contains("remote") && j["remote"].is_object()) i.remote_url = j["remote"].value("url", "");
        i.relay_url   = j.value("relay_url", "");   // "" until a relay exists (phase 1)
        i.hubid       = j.value("hubid", "");       // this data dir's durable relay identity
        i.version     = j.value("version", "");
        i.exe         = j.value("exe", "");         // "" from a hub older than this field
        for (const auto& ip : j.value("ips", json::array())) i.ips.push_back(ip.get<std::string>());
    } catch (...) {}
    return i;
}

// admin_port is where /hub/* answers (the loopback-only control plane); port is the listener the
// phone and any tunnel use. Everything below talks to the control plane.
struct HubFile { int port { 0 }; int admin_port { 0 }; long pid { 0 }; std::string secret; std::string exe; bool exists { false }; bool parsed { false }; bool pid_alive { false }; };
static HubFile private_hub_file(); // PrivateHub, the end of this file
static HubFile hub_file()
{
    if (s_private_hub) return private_hub_file(); // from memory: a file could name somebody else's hub
    HubFile h;
    // hub.json is rewritten in place when the rename over it fails (a reader has it open), so a
    // read can catch it empty or half written: that is a moment to wait out, not a missing hub.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(40));
        boost::system::error_code ec;
        h.exists = fs::exists(hub_json_path(), ec);
        if (!h.exists) return h;
        try {
            json j   = json::parse(read_file(hub_json_path()));
            h.parsed = true;
            if (!pid_alive(j.value("pid", 0L))) return h;
            h.pid_alive  = true;
            h.pid        = j.value("pid", 0L);
            h.exe        = j.value("exe", "");
            h.port       = j.value("port", 0);
            h.admin_port = j.value("admin_port", 0);
            h.secret     = j.value("secret", "");
            // A hub from before the split served /hub/* on its one listener; talking to it there is
            // what lets ensure_running() shut it down and put this build's hub in its place.
            if (h.admin_port == 0) h.admin_port = h.port;
            return h;
        } catch (...) {}
    }
    return h;
}

static Info hub_call(const std::string& method, const std::string& path, const std::string& body, long timeout)
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return Info();
    Info        out;
    std::string url = "http://127.0.0.1:" + std::to_string(hf.admin_port) + path;
    Http        http = method == "POST" ? Http::post(url) : Http::get(url);
    if (method == "POST") http.set_post_body(body).header("Content-Type", body.empty() ? "text/plain" : "application/json");
    http.header("X-Hub-Secret", hf.secret);
    http.timeout_connect(1).timeout_max(timeout)
        .on_complete([&out, &hf](std::string b, unsigned status) { if (status == 200) { out = parse_info(b); out.secret = hf.secret; } })
        .perform_sync();
    return out;
}

Info query(long timeout_s) { return hub_call("GET", "/hub/info", "", timeout_s); }

Record record()
{
    Record r;
    const HubFile hf = hub_file();
    r.presence       = HubHome::classify_record(hf.exists, hf.parsed, hf.pid_alive);
    r.pid_alive      = hf.pid_alive;
    if (r.presence == HubHome::Presence::NoRecord) {
        try {
            json j        = json::parse(read_file(last_exit_json_path()));
            r.exit_reason = HubHome::exit_reason_from(j.value("reason", ""));
        } catch (...) {}
    }
    return r;
}

std::pair<int, std::string> onvif_discover()
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, "the hub is not running" };
    int         status = 0;
    std::string body;
    Http::get("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/onvif")
        .header("X-Hub-Secret", hf.secret)
        .timeout_connect(1).timeout_max(20)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? err : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

Info set_phone(bool on, const std::string& token)
{
    if (s_no_hub || s_private_hub) return query(); // the hub belongs to another copy: report it, change nothing
    return hub_call("POST", std::string("/hub/phone?on=") + (on ? "1" : "0") + (valid_token(token) ? "&token=" + token : ""), "", 5);
}

Info new_link() { return s_no_hub || s_private_hub ? query() : hub_call("POST", "/hub/newlink", "", 5); }

void quit() { if (s_no_hub || s_private_hub) return; hub_call("POST", "/hub/quit", "", 3); }

std::string saved_state()
{
    const HubFile hf = hub_file();
    if (hf.admin_port != 0) {
        std::string body;
        bool        ok = false;
        Http::get("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/state")
            .header("X-Hub-Secret", hf.secret)
            .timeout_connect(1).timeout_max(5)
            .on_complete([&](std::string b, unsigned status) { ok = status == 200; body = b; })
            .perform_sync();
        if (ok) return body == "{}" ? std::string() : body; // {"rev": n} when nothing is saved yet
    }
    // No hub: what this process last handed over, else what the last hub saved.
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        if (!s_last_state.empty()) return s_last_state;
    }
    return read_file(streams_json_path());
}

bool post_state(const std::string& state_json) { return post_state_answer(state_json).first == 200; }

std::pair<int, std::string> post_state_answer(const std::string& state_json)
{
    {
        // Kept without its revision: a hub started later takes the replay unconditionally (its
        // revisions are its own), and saved_state() never hands a page a dead revision.
        std::lock_guard<std::mutex> lock(s_state_mutex);
        s_last_state = Testing::state_without_rev(state_json);
    }
    if (s_no_hub) return { 0, std::string() }; // this copy's camera list never overwrites the hub owner's
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 0, std::string() };
    int         status = 0;
    std::string body;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/state")
        .timeout_connect(1).timeout_max(5)
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret)
        .set_post_body(state_json)
        .on_complete([&](std::string b, unsigned st) { status = (int) st; body = b; })
        .on_error([&](std::string b, std::string, unsigned st) { status = (int) st; body = b; })
        .perform_sync();
    return { status, body };
}

std::pair<int, std::string> discover_cameras()
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json_error("the hub is not running") };
    int         status = 0;
    std::string body;
    Http::get("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/cameras/discover")
        .header("X-Hub-Secret", hf.secret)
        .timeout_connect(1).timeout_max(10)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

std::pair<int, std::string> keep_cameras(const std::vector<std::string>& printer_ids)
{
    // The camera list belongs to the hub owner's copy: a --no-hub copy never changes it (post_state).
    if (s_no_hub) return { 409, json_error("The phone hub belongs to another copy of EdgeSlicer, so this copy cannot change the Stream tab's cameras.") };
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json_error("the hub is not running") };
    int         status = 0;
    std::string body;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/cameras/keep")
        .timeout_connect(1).timeout_max(20) // a Bambu printer's saved code is read from the settings file
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret)
        .set_post_body(json{ { "ids", printer_ids } }.dump())
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

std::pair<int, std::string> register_own_camera(const std::string& kind, const std::string& ip, const std::string& code)
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json_error("the hub is not running") };
    json req;
    req["kind"] = kind;
    req["ip"]   = ip;
    req["code"] = code;
    int         status = 0;
    std::string body;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/camera")
        .timeout_connect(1).timeout_max(20) // a cold go2rtc can take several seconds to accept a stream
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret)
        .set_post_body(req.dump())
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

bool post_event(const std::string& event_json)
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return false; // no hub: the instance keeps its own ring and that is all
    bool ok = false;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/event")
        .timeout_connect(1).timeout_max(5)
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret)
        .set_post_body(event_json)
        .on_complete([&ok](std::string, unsigned status) { ok = status == 200; })
        .perform_sync();
    return ok;
}

std::pair<int, std::string> hub_printers()
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json_error("the hub is not running") };
    int         status = 0;
    std::string body;
    Http::get("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/printers")
        .timeout_connect(1).timeout_max(5)
        .header("X-Hub-Secret", hf.secret)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

std::pair<int, std::string> worklist_call(const std::string& method, const std::string& sub, const std::string& body)
{
    // A copy with the edgeslicer_no_hub marker reads the running hub's list and never writes it
    // (design 4.3): the Work List belongs to the main install.
    if (method != "GET" && s_no_hub)
        return { 409, json{ { "error", "The Work List belongs to the main EdgeSlicer install; this copy can only show it." }, { "code", "read_only" } }.dump() };
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json{ { "error", "The phone hub is not running." }, { "code", "no_hub" } }.dump() };
    int               status = 0;
    std::string       out;
    const std::string url = "http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/worklist" + sub;
    Http              http = method == "GET" ? Http::get(url) : Http::post(url);
    if (method != "GET") http.header("Content-Type", "application/json").set_post_body(body.empty() ? std::string("{}") : body);
    http.timeout_connect(1).timeout_max(60)
        .header("X-Hub-Secret", hf.secret)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; out = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; out = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, out };
}

std::pair<int, std::string> forget_printer(const std::string& printer_id, bool removed)
{
    const HubFile hf = hub_file();
    if (hf.admin_port == 0) return { 503, json_error("the hub is not running") };
    int         status = 0;
    std::string body;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/printers/" + percent_encode(printer_id) + "/forget" +
               (removed ? "?removed=1" : ""))
        .timeout_connect(1).timeout_max(5)
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret)
        .set_post_body(std::string("{}")) // a bodyless POST hangs the fork's Http
        .on_complete([&](std::string b, unsigned s) { status = (int) s; body = b; })
        .on_error([&](std::string b, std::string err, unsigned s) { status = s ? (int) s : 502; body = b.empty() ? json_error(err) : b; })
        .perform_sync();
    return { status == 0 ? 502 : status, body };
}

// Ask the hub to quit and say whether it accepted: hub_call() hides the status (its answer parses
// to a not-alive Info either way), and the handover has to tell "refused" from "went".
static bool post_quit(const HubFile& hf)
{
    if (hf.admin_port == 0) return false;
    bool ok = false;
    Http::post("http://127.0.0.1:" + std::to_string(hf.admin_port) + "/hub/quit")
        .timeout_connect(1).timeout_max(5)
        .header("Content-Type", "application/json")
        .header("X-Hub-Secret", hf.secret) // never logged
        .set_post_body(std::string("{}"))  // a bodyless POST hangs the fork's Http
        .on_complete([&ok](std::string, unsigned status) { ok = status == 200; })
        .perform_sync();
    return ok;
}

// Only the first ensure_running() of a process may take the hub from another install. The Stream
// tab calls it every time it opens, and two installs open at once would otherwise swap the hub
// back and forth on every tab; after its one reclaim a process just uses whatever hub runs.
static std::atomic<bool> s_handover_used { false };

using SteadyClock = std::chrono::steady_clock;
static int ms_since(SteadyClock::time_point t)
{
    return (int) std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::now() - t).count();
}

// The hub this process spawned that has not answered yet (guarded by s_ensure_mutex). It outlives
// the ensure_running() call that started it: the next caller waits for it instead of spawning a
// second hub next to it (the 2026-10-08 orphan), and whoever is waiting when START_DEADLINE_MS
// runs out stops it rather than leaving it to come up later beside another one.
struct PendingHub
{
    long                    pid { 0 };
    void*                   process { nullptr }; // Windows: the handle from spawn_process(), so a reused pid is never stopped
    SteadyClock::time_point since;
};
static PendingHub s_pending;

static bool pending_alive()
{
    if (s_pending.pid <= 0) return false;
#ifdef _WIN32
    if (s_pending.process) return ::WaitForSingleObject((HANDLE) s_pending.process, 0) == WAIT_TIMEOUT;
#endif
    return pid_alive(s_pending.pid);
}

static void forget_pending()
{
#ifdef _WIN32
    if (s_pending.process) ::CloseHandle((HANDLE) s_pending.process);
#endif
    s_pending = PendingHub();
}

// Stop our own spawn that never answered. Only ever this process's own child: a hub anybody else
// started, or one that answers, is never killed. Its go2rtc goes with it (kill-on-close job).
static void stop_pending()
{
#ifdef _WIN32
    if (s_pending.process) {
        ::TerminateProcess((HANDLE) s_pending.process, 1);
        ::WaitForSingleObject((HANDLE) s_pending.process, 5000);
    }
#else
    if (s_pending.pid > 0) {
        ::kill((pid_t) s_pending.pid, SIGTERM);
        for (int n = 0; n < 30 && pid_alive(s_pending.pid); ++n) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        if (pid_alive(s_pending.pid)) ::kill((pid_t) s_pending.pid, SIGKILL);
    }
#endif
}

// Whether the hub could listen on `port` right now, bound the way try_bind_range() binds it
// (exclusively on Windows): nothing - not the old hub, not an orphan - still holds it.
static bool port_free_for_hub(int port)
{
    if (Slic3r::AgentTestMode::refuse("listening on the phone hub's ports")) return false;
    try {
        asio::io_context ioc;
        tcp::acceptor    a(ioc);
        a.open(tcp::v4());
#ifdef _WIN32
        a.set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true));
#else
        a.set_option(tcp::acceptor::reuse_address(true));
#endif
        a.bind(tcp::endpoint(asio::ip::address_v4::any(), (unsigned short) port));
        return true;
    } catch (...) { return false; }
}

static std::atomic<bool> s_spawn_disabled { false };

void disable_spawn() { s_spawn_disabled = true; }

bool no_hub() { return s_no_hub.load(); }

void init_hub_mode(bool no_hub_flag, bool take_hub_flag)
{
    HubHandover::HubModeInputs in;
    in.take_hub_flag = take_hub_flag;
    in.no_hub_flag   = no_hub_flag;
    in.take_hub_env  = HubHandover::env_switch_on(std::getenv("EDGESLICER_TAKE_HUB"));
    in.no_hub_env    = HubHandover::env_switch_on(std::getenv("EDGESLICER_NO_HUB"));
    boost::system::error_code ec;
    const fs::path            exe = fs::path(current_exe());
    in.marker_file                = !exe.empty() && fs::exists(exe.parent_path() / "edgeslicer_no_hub", ec);
    const HubHandover::HubModeDecision d = HubHandover::decide_hub_mode(in);
    s_no_hub = !HubHandover::should_spawn_or_take_over(d.mode);
    if (s_no_hub)
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: no-hub mode (" << HubHandover::hub_mode_rule_name(d.rule)
                                << "): this copy never starts, restarts or takes over the hub or go2rtc, and uses a running hub as a client only";
    else if (d.rule != HubHandover::HubModeRule::Default)
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: normal hub mode (" << HubHandover::hub_mode_rule_name(d.rule) << ")";
}

static Info private_ensure(); // PrivateHub, the end of this file

Info ensure_running(const std::string& token_hint, bool phone_on)
{
    if (s_private_hub) return private_ensure(); // its own, inside this process; nothing below is reached
    // --no-hub / marker: a client of whatever hub runs. No spawn, no handover, no phone switch, no
    // state push, no kill; a dead Info (alive == false) when there is none.
    if (s_no_hub) {
        if (!s_no_hub_logged.exchange(true))
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: no-hub mode, not starting or taking over a hub; using the running one if there is one";
        return query();
    }
    // Showcase S5: a --showcase-render job never starts a hub (nor, through it, go2rtc), whichever
    // caller asks - the Stream page's hub_start included. A hub would outlive the job.
    if (s_spawn_disabled) {
        BOOST_LOG_TRIVIAL(info) << "RemoteHub: not started (spawning disabled for this process)";
        return Info{};
    }
    std::lock_guard<std::mutex> ensure_lock(s_ensure_mutex);
    Info i = query();
    // A hub answers: an earlier spawn of ours either is that hub or, unable to take hub.lock, is on
    // its way out.
    if (i.alive && (i.pid == s_pending.pid || !pending_alive())) forget_pending();
    HubHandover::Facts facts;
    facts.hub_alive       = i.alive;
    facts.version_differs = i.alive && i.version != SLIC3R_VERSION;
    facts.handover_allowed = !started_by_hub() && !s_handover_used.load();
    std::string hub_exe;
    if (i.alive) {
        // /hub/info first, hub.json second; a hub too old for either is looked up by its pid.
        hub_exe = i.exe;
        long pid = i.pid;
        if (hub_exe.empty()) {
            const HubFile hf = hub_file();
            hub_exe = hf.exe;
            if (pid <= 0) pid = hf.pid;
        }
        const std::string pid_image = hub_exe.empty() ? process_image_path(pid) : std::string();
        facts.exe = HubHandover::judge_exe(own_exe_identity(), hub_exe, pid_image, k_case_insensitive_paths);
        if (hub_exe.empty()) hub_exe = pid_image;
        if (facts.exe == HubHandover::ExeVerdict::Foreign) s_handover_used = true; // one reclaim per process, win or lose
    }
    if (HubHandover::plan(facts) == HubHandover::Step::ReplaceRunning) {
        if (facts.version_differs)
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: hub version " << i.version << " != " << SLIC3R_VERSION << ", restarting it";
        else
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: the running hub (pid " << i.pid << ") belongs to another install (" << hub_exe
                                    << "), not " << own_exe_identity() << "; asking it to hand over";
        const long old_pid  = i.pid;
        const int  old_port = i.port;
        const bool accepted = post_quit(hub_file());
        // Wait for its process to be gone and then for its port: the new hub binds the same one,
        // and a hub that finds it still held moves to the next port and hands out another link.
        const auto              asked = SteadyClock::now();
        SteadyClock::time_point gone_at;
        bool                    gone_seen = false;
        HubHandover::QuitStep   step      = HubHandover::QuitStep::Wait;
        for (;;) {
            HubHandover::QuitFacts q;
            q.old_gone = !pid_alive(old_pid);
            if (q.old_gone && !gone_seen) {
                gone_seen = true;
                gone_at   = SteadyClock::now();
            }
            q.port_free     = !q.old_gone || old_port <= 0 || port_free_for_hub(old_port);
            q.waited_ms     = ms_since(asked);
            q.since_gone_ms = gone_seen ? ms_since(gone_at) : 0;
            step            = HubHandover::after_quit_step(q);
            if (step != HubHandover::QuitStep::Wait) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (step == HubHandover::QuitStep::LeaveRunning) {
            // Graceful only: no kill by pid or by name. A second hub next to it would fight for the
            // ports and overwrite hub.json, so this slicer uses the one that is there.
            BOOST_LOG_TRIVIAL(error) << "RemoteHub: the hub (pid " << old_pid << ") "
                                     << (accepted ? "accepted /hub/quit but is still running after 10 s" : "did not accept /hub/quit")
                                     << "; leaving it running and using it as it is";
        } else {
            if (step == HubHandover::QuitStep::SpawnOwnPortHeld) {
                const std::string holder = port_holder_description(old_port);
                BOOST_LOG_TRIVIAL(warning) << "RemoteHub: the old hub (pid " << old_pid << ") is gone but port " << old_port
                                           << " is still held" << (holder.empty() ? std::string() : " by " + holder)
                                           << "; starting this install's hub anyway";
            } else {
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: the old hub (pid " << old_pid << ") exited and its port is free after "
                                        << ms_since(asked) << " ms";
            }
            i = Info();
        }
    }
    if (!i.alive) {
        if (s_pending.pid > 0 && !pending_alive()) {
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: the hub this slicer started earlier (pid " << s_pending.pid << ") exited without coming up";
            forget_pending();
        }
        HubLockState            lock = hub_lock_state();
        HubHandover::Starting   st;
        st.own_pending_pid   = s_pending.pid;
        st.own_pending_alive = pending_alive();
        st.lock_held         = lock.held;
        bool own             = true;
        long waiting_on      = 0;
        switch (HubHandover::start_plan(st)) {
        case HubHandover::StartPlan::Spawn: {
            std::vector<std::string> args = { current_exe(), "--hub", "--datadir", data_dir() };
            if (valid_token(token_hint)) { args.push_back("--hub-token"); args.push_back(token_hint); }
            if (phone_on) args.push_back("--hub-phone");
            void*      process = nullptr;
            const long pid     = spawn_process(args, {}, true, nullptr, &process);
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: spawned hub pid " << pid;
            if (pid <= 0) {
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: the hub did not come up (it could not be started)";
                return i;
            }
            s_pending.pid     = pid;
            s_pending.process = process;
            s_pending.since   = SteadyClock::now();
            waiting_on        = pid;
            break;
        }
        case HubHandover::StartPlan::WaitOwn:
            waiting_on = s_pending.pid;
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: the hub this slicer started (pid " << waiting_on << ") is still starting ("
                                    << ms_since(s_pending.since) / 1000 << " s); waiting for it, not starting another";
            break;
        case HubHandover::StartPlan::WaitOther:
            own        = false;
            waiting_on = lock.pid;
            BOOST_LOG_TRIVIAL(info) << "RemoteHub: another hub (pid " << waiting_on << ") holds hub.lock and is starting; waiting for it, not starting another";
            break;
        }
        auto other_since = SteadyClock::now();
        for (bool up = false; !up;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            i    = query();
            lock = hub_lock_state();
            HubHandover::WaitFacts w;
            w.hub_answers   = i.alive;
            w.own           = own;
            w.lock_held     = lock.held;
            w.process_alive = own ? pending_alive() : lock.held;
            w.elapsed_ms    = own ? ms_since(s_pending.since) : ms_since(other_since);
            switch (HubHandover::wait_step(w)) {
            case HubHandover::WaitStep::Up:
                if (own) BOOST_LOG_TRIVIAL(info) << "RemoteHub: the hub (pid " << i.pid << ") is up after " << ms_since(s_pending.since) << " ms";
                if (own || i.pid == s_pending.pid) forget_pending();
                up = true;
                break;
            case HubHandover::WaitStep::Wait: break;
            case HubHandover::WaitStep::WaitOther:
                BOOST_LOG_TRIVIAL(info) << "RemoteHub: hub pid " << waiting_on << " exited; another hub (pid " << lock.pid
                                        << ") holds hub.lock, waiting for that one";
                forget_pending();
                own         = false;
                waiting_on  = lock.pid;
                other_since = SteadyClock::now();
                break;
            case HubHandover::WaitStep::Exited:
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: the hub did not come up: pid " << waiting_on << " exited first";
                if (own) forget_pending();
                return i;
            case HubHandover::WaitStep::Terminate:
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: the hub did not come up: pid " << waiting_on << " has not answered "
                                         << HubHandover::START_DEADLINE_MS / 1000
                                         << " s after it was started; stopping it so it cannot come up later as a second hub";
                stop_pending();
                if (pending_alive()) BOOST_LOG_TRIVIAL(error) << "RemoteHub: hub pid " << waiting_on << " did not stop";
                forget_pending();
                return i;
            case HubHandover::WaitStep::GiveUp:
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: the hub did not come up: pid " << waiting_on << " (started by another process) has not answered in "
                                         << HubHandover::START_DEADLINE_MS / 1000 << " s; leaving it to that process";
                return i;
            }
        }
    }
    if (phone_on && !i.phone) i = set_phone(true, token_hint);
    std::string state;
    {
        std::lock_guard<std::mutex> lock(s_state_mutex);
        state = s_last_state;
    }
    if (!state.empty()) post_state(state);
    return i;
}

// ---- the private hub of an agent's test copy --------------------------------------------------------------------
//
// PrivateHubGuard.hpp says when there is one, PrivateHubRules.hpp what it answers. It is a HubServer in this process
// rather than a second one: agent test mode covers it like the rest of the copy (no helper program, no other computer,
// no send), nothing can outlive the copy, and there is no tray icon, balloon or pairing prompt (HubApp has those).
// What it shares with the PC's hub is nothing: its ports are the system's choice and never one of EdgeSlicer's own
// (private_acceptor), its lock and files are in <datadir>/hub, it writes no hub.json, and it is found through memory.

// Asked at start-up and again wherever the hub starts or listens. "" when it may.
static std::string private_refusal()
{
    PrivateHubGuard::Facts f;
    f.option    = true;
    f.test_mode = Slic3r::AgentTestMode::enabled();
#ifdef _WIN32
    f.windows = true;
#endif
    f.scratch = !data_dir().empty() && PrivateHubGuard::made_by_launcher(std::filesystem::u8path(data_dir()));
    return PrivateHubGuard::refusal(f);
}

// A listener on 127.0.0.1 and a port the system picked, or none. A port EdgeSlicer uses for something else is passed
// over; it stays bound, not listening, until another is found, so that the system does not hand it out again.
static std::shared_ptr<tcp::acceptor> private_acceptor(asio::io_context& ioc)
{
    if (const std::string refused = private_refusal(); !refused.empty()) {
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: private hub: " << refused;
        return nullptr;
    }
    std::vector<std::shared_ptr<tcp::acceptor>> passed_over;
    for (int attempt = 0; attempt < 64; ++attempt) {
        auto                      acceptor = std::make_shared<tcp::acceptor>(ioc);
        boost::system::error_code ec;
        acceptor->open(tcp::v4(), ec);
#ifdef _WIN32
        if (!ec) acceptor->set_option(asio::detail::socket_option::boolean<SOL_SOCKET, SO_EXCLUSIVEADDRUSE>(true), ec);
#endif
        if (!ec) acceptor->bind(tcp::endpoint(asio::ip::address_v4::loopback(), 0), ec);
        const int port = ec ? 0 : (int) acceptor->local_endpoint(ec).port();
        if (ec) break;
        if (!PrivateHubGuard::port_allowed(port)) {
            passed_over.push_back(std::move(acceptor));
            continue;
        }
        acceptor->listen(32, ec);
        if (ec) break;
        return acceptor;
    }
    BOOST_LOG_TRIVIAL(error) << "RemoteHub: private hub: no port to listen on";
    return nullptr;
}

bool HubServer::bind_private()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_acceptor) return true; // one listener for its whole life
    }
    auto acceptor = private_acceptor(m_life.io());
    if (!acceptor) return false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_acceptor = acceptor;
        m_lan      = false;
        m_port     = (int) acceptor->local_endpoint().port();
    }
    m_life.spawn([this, acceptor]() { accept_loop(acceptor, false); });
    return true;
}

// Whatever a settings file in the scratch folder says: no phone switch, no remote access, no known phone, nobody to
// notify and no identity to register with.
void HubServer::forget_saved_access(json& notify, json& webpush, json& apppush)
{
    m_phone = m_remote_on = false;
    m_allowed_logins.clear();
    m_old_tokens.clear();
    m_token    = random_token();
    m_identity = Testing::HubIdentity();
    notify = webpush = apppush = json::object();
    std::lock_guard<std::mutex> lock(m_pair_mutex);
    m_lan_pairing = m_reconnect_known = false;
    m_known_devices.forget_all();
    m_known_loaded = true;
}

void HubServer::set_made_up(std::vector<json> printers)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (const json& p : m_made_up) m_printers.erase(p.value("id", std::string()));
    m_made_up  = std::move(printers);
    m_poll_now = true;
}

bool HubServer::shows_made_up()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return std::all_of(m_made_up.begin(), m_made_up.end(), [this](const json& p) { return m_printers.count(p.value("id", std::string())) > 0; });
}

namespace {
struct PrivateState
{
    std::mutex                 mutex; // the fields below; never held during a request or a wait
    std::shared_ptr<HubServer> server;
    std::thread                loop;
    std::shared_ptr<std::atomic<bool>> loop_ended;
    bool                       stopped { false };
    std::string                why; // it could not start: not tried again
    std::vector<json>          printers;
};
PrivateState& private_state()
{
    static PrivateState* state = new PrivateState(); // leaked: the hub's threads may outlast the statics
    return *state;
}
std::shared_ptr<HubServer> private_server()
{
    std::lock_guard<std::mutex> lock(private_state().mutex);
    return private_state().server;
}
} // namespace

static HubFile private_hub_file()
{
    HubFile h;
    if (const std::shared_ptr<HubServer> server = private_server()) {
        const HubServer::Ends e = server->ends();
        h.port       = e.port;
        h.admin_port = e.admin_port;
        h.secret     = e.secret;
        h.pid        = current_pid();
        h.exe        = own_exe_identity();
        h.exists = h.parsed = h.pid_alive = true;
    }
    return h;
}

static Info private_ensure()
{
    {
        std::lock_guard<std::mutex> ensure_lock(s_ensure_mutex); // one start, also against stop()
        PrivateState&               st = private_state();
        bool                        start = false;
        {
            std::lock_guard<std::mutex> lock(st.mutex);
            if (st.stopped || !st.why.empty()) return Info();
            start = !st.server;
        }
        if (start) {
            std::string why = private_refusal();
            if (why.empty()) {
                ensure_dirs();
                // One hub per data folder, as for any other: a second copy on the same folder gets none.
                long holder = 0;
                if (take_hub_lock(holder) != LockTry::Taken) why = "another process holds this data folder's hub lock";
            }
            auto server = std::make_shared<HubServer>(std::string(), false);
            if (why.empty()) {
                bool up = false;
                try { up = server->start(); } catch (const std::exception& e) { why = e.what(); }
                if (!up) {
                    if (why.empty()) why = "the hub could not listen";
                    // Its threads are drained, or it is left in place for them (as HubApp::stop_server does).
                    if (!server->shutdown()) (void) new std::shared_ptr<HubServer>(server);
                }
            }
            std::lock_guard<std::mutex> lock(st.mutex);
            if (!why.empty()) {
                st.why = why;
                BOOST_LOG_TRIVIAL(error) << "RemoteHub: this copy's private hub did not start: " << why;
                return Info();
            }
            st.server     = server;
            st.loop_ended = std::make_shared<std::atomic<bool>>(false);
            st.loop       = std::thread([server, ended = st.loop_ended]() {
                try { server->loop(false); } catch (const std::exception& e) { BOOST_LOG_TRIVIAL(error) << "RemoteHub: private hub: " << e.what(); }
                *ended = true;
            });
            const HubServer::Ends e = server->ends();
            BOOST_LOG_TRIVIAL(warning) << "RemoteHub: this copy's private hub listens on 127.0.0.1:" << e.port << " and 127.0.0.1:" << e.admin_port;
        }
    }
    return query();
}

namespace PrivateHub {

std::string enable()
{
    const std::string refused = private_refusal();
    if (!refused.empty()) return refused;
    s_no_hub      = false; // --no-hub is still passed, so that a copy without a private hub is a client only
    s_private_hub = true;
    return {};
}

bool on() { return s_private_hub; }

void stop()
{
    if (!s_private_hub) return;
    std::lock_guard<std::mutex>        ensure_lock(s_ensure_mutex);
    PrivateState&                      st = private_state();
    std::shared_ptr<HubServer>         server;
    std::shared_ptr<std::atomic<bool>> ended;
    std::thread                        loop;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        st.stopped = true;
        server.swap(st.server);
        ended = st.loop_ended;
        loop  = std::move(st.loop);
    }
    if (!server) return;
    server->request_quit("close");
    for (int i = 0; i < 150 && !*ended; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (*ended) {
        loop.join();
        if (server->shutdown()) {
#ifdef _WIN32
            if (s_hub_lock != INVALID_HANDLE_VALUE) ::CloseHandle(s_hub_lock); // the data folder's; nothing here runs a hub again
            s_hub_lock = INVALID_HANDLE_VALUE;
#endif
            return;
        }
    } else {
        loop.detach();
        BOOST_LOG_TRIVIAL(error) << "RemoteHub: the private hub's loop did not end; it goes with the process";
    }
    (void) new std::shared_ptr<HubServer>(server); // threads still use it: left in place, the process is ending
}

json state()
{
    PrivateState& st = private_state();
    json          j{ { "on", on() }, { "running", false } };
    if (!on()) {
        j["why"] = "This copy was started without --private-hub: edge_mcp.py start --private-hub, on a new data folder.";
        return j;
    }
    const std::shared_ptr<HubServer> server = private_server();
    std::lock_guard<std::mutex>      lock(st.mutex);
    j["printers"] = st.printers;
    if (server) {
        const HubServer::Ends e = server->ends();
        j["running"]    = true;
        j["address"]    = "127.0.0.1";
        j["port"]       = e.port;
        j["admin_port"] = e.admin_port;
        j["pid"]        = current_pid();
    } else
        j["why"] = !st.why.empty() ? st.why : st.stopped ? "It has ended with this copy." : "It is still starting.";
    return j;
}

std::string set_printers(const json& printers)
{
    const std::shared_ptr<HubServer> server = private_server();
    if (!on() || !server) return "This copy has no private hub running.";
    PrivateHubRules::Printers checked = PrivateHubRules::check_printers(printers);
    if (!checked.ok) return checked.why;
    {
        std::lock_guard<std::mutex> lock(private_state().mutex);
        private_state().printers = checked.list;
    }
    server->set_made_up(checked.list);
    // Its next round, within two seconds, asks this copy's window for its printers and adds these.
    for (int i = 0; i < 150 && !server->shows_made_up(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    return server->shows_made_up() ? std::string() : "The hub did not take them in 15 s: this copy's window did not answer it.";
}

std::pair<int, std::string> request(bool control, const std::string& method, const std::string& path, const std::string& body)
{
    const std::shared_ptr<HubServer> server = private_server();
    if (!on() || !server) return { 0, "This copy has no private hub running." };
    const HubServer::Ends e = server->ends();
    // Judged by the hub as well; here it saves sending a path that is no path.
    if (path.empty() || path[0] != '/' || std::any_of(path.begin(), path.end(), [](unsigned char c) { return c <= ' ' || c >= 127; }) ||
        !PrivateHubRules::route_allowed(control, method, path.substr(0, path.find('?'))))
        return { 403, json{ { "error", "A test copy's private hub does not answer this route." }, { "code", "not_in_private_hub" } }.dump() };
    const std::string url = "http://127.0.0.1:" + std::to_string(control ? e.admin_port : e.port) + (control ? std::string() : "/r/" + e.token) + path;
    int               status = 0;
    std::string       answer;
    Http              http = method == "GET" ? Http::get(url) : Http::post(url);
    if (method != "GET") http.header("Content-Type", "application/json").set_post_body(body.empty() ? std::string("{}") : body);
    if (control) http.header("X-Hub-Secret", e.secret); // never logged
    http.timeout_connect(2).timeout_max(60)
        .on_complete([&](std::string b, unsigned s) { status = (int) s; answer = std::move(b); })
        .on_error([&](std::string b, std::string err, unsigned s) { status = (int) s; answer = b.empty() ? err : std::move(b); })
        .perform_sync();
    for (const std::string* secret : { &e.token, &e.secret })
        for (size_t at = answer.find(*secret); at != std::string::npos; at = answer.find(*secret, at)) answer.replace(at, secret->size(), "***");
    return { status, answer };
}

} // namespace PrivateHub

void Testing::private_hub_off()
{
    PrivateState&               st = private_state();
    std::lock_guard<std::mutex> lock(st.mutex);
    if (st.server) return; // PrivateHub::stop() first
    st.stopped = false;
    st.why.clear();
    st.printers.clear();
    s_private_hub = false;
}

} // namespace RemoteHub
} // namespace GUI
} // namespace Slic3r
