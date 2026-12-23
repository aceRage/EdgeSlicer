#include "PluginLocalhostRelay.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <boost/asio/ip/address.hpp>

#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginTrust.hpp>

#include <libslic3r/Utils.hpp>

#include <fstream>

#include <boost/beast/core/detail/base64.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <unordered_map>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <tlhelp32.h>
#include <fcntl.h>
#include <io.h>
#pragma comment(lib, "iphlpapi.lib")
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace Slic3r::plugin_ipc {
namespace {

namespace fs = boost::filesystem;
using json   = nlohmann::json;

std::mutex                 g_limits_mutex;
std::optional<RelayLimits> g_limits_override;

std::mutex                                     g_addresses_mutex;
std::optional<std::vector<std::string>>        g_addresses_override;
std::vector<std::string>                       g_addresses_cache;
std::chrono::steady_clock::time_point          g_addresses_at{};

std::mutex                g_port_probe_mutex;
std::function<bool(int)>  g_port_probe_for_testing;

struct Bucket
{
    double                                tokens = 0.;
    std::chrono::steady_clock::time_point at{};
};
std::mutex                              g_rate_mutex;
double                                  g_rate_burst      = 40.;
double                                  g_rate_per_second = 20.;
std::unordered_map<std::string, Bucket> g_rate_buckets;

// Staged request files EdgeSlicer created, per plugin (accepted once each).
std::mutex                                               g_staged_mutex;
std::unordered_map<std::string, std::deque<std::string>> g_staged_names;
constexpr std::size_t                                    k_max_staged_per_plugin = 4;

std::string ascii_lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(Slic3r::ascii_tolower(c)); });
    return s;
}

bool ends_with(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Canonical text of an IP literal ("::1", "127.0.0.1"), empty if it is not one. Zone ids dropped.
std::string canonical_ip(std::string host)
{
    const auto zone = host.find('%');
    if (zone != std::string::npos)
        host.erase(zone);
    if (host.find(':') == std::string::npos) {
        // Dotted quad only: some resolvers read "127.1" or "0x7f.1" as addresses.
        int parts = 0, digits = 0;
        for (char c : host) {
            if (c == '.') {
                if (digits == 0)
                    return {};
                ++parts;
                digits = 0;
            } else if (c >= '0' && c <= '9' && digits < 3) {
                ++digits;
            } else {
                return {};
            }
        }
        if (parts != 3 || digits == 0)
            return {};
    }
    boost::system::error_code ec;
    const auto                address = boost::asio::ip::make_address(host, ec);
    if (ec)
        return {};
    if (address.is_v6() && address.to_v6().is_v4_mapped())
        return {}; // ::ffff:a.b.c.d is refused rather than guessed about
    return address.to_string();
}

struct HostPort
{
    std::string scheme; // lowercase, empty when the entry has none
    std::string host;   // lowercase, no brackets
    int         port = -1;
};

// URL, host, host:port, [v6]:port, bare v6 literal or the legacy ('host', port) tuple.
bool split_host_port(const std::string& entry, HostPort& out)
{
    out          = {};
    std::string s = entry;
    while (!s.empty() && Slic3r::is_ascii_space(static_cast<unsigned char>(s.front())))
        s.erase(s.begin());
    while (!s.empty() && Slic3r::is_ascii_space(static_cast<unsigned char>(s.back())))
        s.pop_back();
    if (s.empty())
        return false;
    if (s.front() == '(') {
        const auto q = s.find_first_of("'\"");
        if (q == std::string::npos)
            return false;
        const auto e = s.find(s[q], q + 1);
        if (e == std::string::npos)
            return false;
        out.host         = ascii_lower(s.substr(q + 1, e - q - 1));
        const auto comma = s.find(',', e);
        if (comma != std::string::npos) {
            std::size_t i = comma + 1;
            while (i < s.size() && Slic3r::is_ascii_space(static_cast<unsigned char>(s[i])))
                ++i;
            int p = 0, digits = 0;
            while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) && digits < 6)
                p = p * 10 + (s[i++] - '0'), ++digits;
            if (digits > 0 && p > 0 && p < 65536)
                out.port = p;
        }
        return !out.host.empty();
    }
    const auto scheme = s.find("://");
    if (scheme != std::string::npos) {
        out.scheme = ascii_lower(s.substr(0, scheme));
        s          = s.substr(scheme + 3);
    }
    s = s.substr(0, s.find_first_of("/?#"));
    if (s.find('@') != std::string::npos)
        return false;
    std::string port_text;
    if (!s.empty() && s.front() == '[') {
        const auto close = s.find(']');
        if (close == std::string::npos)
            return false;
        out.host = s.substr(1, close - 1);
        if (close + 1 < s.size()) {
            if (s[close + 1] != ':')
                return false;
            port_text = s.substr(close + 2);
        }
    } else if (std::count(s.begin(), s.end(), ':') > 1) {
        out.host = s; // bare IPv6 literal, no port
    } else {
        const auto colon = s.find(':');
        out.host         = s.substr(0, colon);
        if (colon != std::string::npos)
            port_text = s.substr(colon + 1);
    }
    out.host = ascii_lower(out.host);
    while (!out.host.empty() && out.host.back() == '.')
        out.host.pop_back();
    if (!port_text.empty()) {
        if (port_text.size() > 5 || !std::all_of(port_text.begin(), port_text.end(), [](unsigned char c) { return std::isdigit(c); }))
            return false;
        const int p = std::stoi(port_text);
        if (p <= 0 || p > 65535)
            return false;
        out.port = p;
    }
    return !out.host.empty();
}

bool is_own_address(const std::string& host)
{
    const std::string ip = canonical_ip(host);
    if (ip.empty())
        return false;
    for (const std::string& own : relay_this_computer_addresses())
        if (canonical_ip(own) == ip)
            return true;
    return false;
}

std::vector<std::string> enumerate_addresses()
{
    std::vector<std::string> out;
#ifdef _WIN32
    const ULONG                flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG                      size  = 16 * 1024, rc = ERROR_BUFFER_OVERFLOW;
    std::vector<unsigned char> buf;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buf.assign(size, 0);
        rc = ::GetAdaptersAddresses(AF_UNSPEC, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (rc != NO_ERROR)
        return out;
    for (const IP_ADAPTER_ADDRESSES* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); a; a = a->Next) {
        for (const IP_ADAPTER_UNICAST_ADDRESS* u = a->FirstUnicastAddress; u; u = u->Next) {
            const sockaddr* sa = u->Address.lpSockaddr;
            if (sa == nullptr)
                continue;
            char text[INET6_ADDRSTRLEN] = {};
            if (sa->sa_family == AF_INET)
                ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(sa)->sin_addr, text, sizeof(text));
            else if (sa->sa_family == AF_INET6)
                ::inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr, text, sizeof(text));
            if (text[0] != '\0')
                out.emplace_back(text);
        }
    }
#else
    struct ifaddrs* list = nullptr;
    if (::getifaddrs(&list) != 0 || list == nullptr)
        return out;
    for (const struct ifaddrs* i = list; i; i = i->ifa_next) {
        if (i->ifa_addr == nullptr)
            continue;
        char text[INET6_ADDRSTRLEN] = {};
        if (i->ifa_addr->sa_family == AF_INET)
            ::inet_ntop(AF_INET, &reinterpret_cast<const sockaddr_in*>(i->ifa_addr)->sin_addr, text, sizeof(text));
        else if (i->ifa_addr->sa_family == AF_INET6)
            ::inet_ntop(AF_INET6, &reinterpret_cast<const sockaddr_in6*>(i->ifa_addr)->sin6_addr, text, sizeof(text));
        if (text[0] != '\0')
            out.emplace_back(text);
    }
    ::freeifaddrs(list);
#endif
    std::vector<std::string> unique;
    for (const std::string& a : out) {
        const std::string c = canonical_ip(a);
        if (!c.empty() && c != "0.0.0.0" && c != "::" && std::find(unique.begin(), unique.end(), c) == unique.end())
            unique.push_back(c);
    }
    return unique;
}

std::string random_hex(std::size_t bytes)
{
    static std::mutex      m;
    static std::mt19937_64 rng{std::random_device{}() ^ static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
    std::lock_guard<std::mutex> lock(m);
    static const char* digits = "0123456789abcdef";
    std::string        out;
    for (std::size_t i = 0; i < bytes; ++i) {
        const auto v = static_cast<unsigned>(rng() & 0xff);
        out.push_back(digits[v >> 4]);
        out.push_back(digits[v & 0xf]);
    }
    return out;
}

std::string b64_encode(const std::string& bytes)
{
    namespace b64 = boost::beast::detail::base64;
    std::string out(b64::encoded_size(bytes.size()), '\0');
    out.resize(b64::encode(out.data(), bytes.data(), bytes.size()));
    return out;
}

bool b64_decode(const std::string& text, std::string& out)
{
    namespace b64 = boost::beast::detail::base64;
    out.assign(b64::decoded_size(text.size()), '\0');
    const auto r = b64::decode(out.data(), text.data(), text.size());
    out.resize(r.first);
    // Strict: the text must be exactly the encoding of what was decoded (no junk, right padding).
    return b64_encode(out) == text;
}

// Header text crosses the IPC as Latin-1 code points in UTF-8 JSON strings (what Python's
// http.client uses for header bytes), so any byte survives the JSON round trip.
bool utf8_to_latin1(const std::string& in, std::string& out)
{
    out.clear();
    for (std::size_t i = 0; i < in.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c < 0x80) {
            out.push_back(char(c));
        } else if ((c == 0xC2 || c == 0xC3) && i + 1 < in.size() && (static_cast<unsigned char>(in[i + 1]) & 0xC0) == 0x80) {
            out.push_back(char(((c & 0x03) << 6) | (static_cast<unsigned char>(in[i + 1]) & 0x3F)));
            ++i;
        } else {
            return false;
        }
    }
    return true;
}

std::string latin1_to_utf8(const std::string& in)
{
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c < 0x80) {
            out.push_back(char(c));
        } else {
            out.push_back(char(0xC0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

bool is_tchar(unsigned char c)
{
    return Slic3r::is_ascii_alnum(c) || std::string("!#$%&'*+-.^_`|~").find(char(c)) != std::string::npos;
}

// ---- staged files --------------------------------------------------------------------------

// The staging folder: <storage>/.edge-localhost-relay. Created by EdgeSlicer; a reparse point or
// symlink there (the helper can write the storage folder) is refused.
bool stage_dir(const std::string& storage_dir, fs::path& out, std::string& error)
{
    if (storage_dir.empty()) {
        error = "the plugin has no storage folder for staged bodies";
        return false;
    }
    if (PluginAuditManager::instance().is_ultranet_plugins_path(fs::path(storage_dir))) {
        error = "the plugin's storage folder cannot hold staged bodies";
        return false;
    }
    const fs::path            dir = fs::path(storage_dir) / k_relay_stage_dir;
    boost::system::error_code ec;
    fs::create_directories(dir, ec);
    const auto st = fs::symlink_status(dir, ec);
    if (ec || st.type() != fs::directory_file) {
        error = "the staging folder is not a plain folder";
        return false;
    }
#ifdef _WIN32
    const DWORD attrs = ::GetFileAttributesW(dir.wstring().c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        error = "the staging folder is a link; refused";
        return false;
    }
#endif
    out = dir;
    return true;
}

#ifdef _WIN32
std::wstring final_path_of(HANDLE h)
{
    std::wstring buf(1024, L'\0');
    DWORD        n = ::GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n >= buf.size()) {
        buf.assign(n + 1, L'\0');
        n = ::GetFinalPathNameByHandleW(h, buf.data(), DWORD(buf.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    }
    if (n == 0 || n >= buf.size())
        return {};
    buf.resize(n);
    return buf;
}

std::wstring lower_w(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return wchar_t(::towlower(c)); });
    return s;
}

// Where a file in the staging folder must really live: the final path of the storage folder's
// parent (not writable by the helper) plus the fixed names below it.
std::wstring expected_final_path(const fs::path& stage, const std::string& name)
{
    const fs::path storage = stage.parent_path();
    HANDLE parent = ::CreateFileW(storage.parent_path().wstring().c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (parent == INVALID_HANDLE_VALUE)
        return {};
    std::wstring base = final_path_of(parent);
    ::CloseHandle(parent);
    if (base.empty())
        return {};
    return lower_w(base + L"\\" + storage.filename().wstring() + L"\\" + stage.filename().wstring() + L"\\" + fs::path(name).wstring());
}
#endif

// Opens <stage>/<name>. write: create-new, else open existing. Checks the handle: no reparse
// point, one link, and its final path is where it should be. delete_after (read only): the file
// is removed when closed.
FILE* open_staged(const fs::path& stage, const std::string& name, bool write, bool delete_after, std::string& error)
{
    const fs::path path = stage / name;
#ifdef _WIN32
    const DWORD access = (write ? GENERIC_WRITE : GENERIC_READ) | DELETE;
    HANDLE      h      = ::CreateFileW(path.wstring().c_str(), access, 0, nullptr, write ? CREATE_NEW : OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | (delete_after ? FILE_FLAG_DELETE_ON_CLOSE : 0),
                                       nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = write ? "cannot create the staged file" : "the staged file is missing";
        return nullptr;
    }
    BY_HANDLE_FILE_INFORMATION info{};
    const bool                 info_ok = ::GetFileInformationByHandle(h, &info) != 0;
    const std::wstring         actual  = lower_w(final_path_of(h));
    const std::wstring         wanted  = expected_final_path(stage, name);
    if (!info_ok || (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0 ||
        info.nNumberOfLinks != 1 || actual.empty() || actual != wanted) {
        if (write) {
            FILE_DISPOSITION_INFO del{TRUE};
            ::SetFileInformationByHandle(h, FileDispositionInfo, &del, sizeof(del));
        }
        ::CloseHandle(h);
        error = "the staged file is not a plain file in the plugin's staging folder; refused";
        return nullptr;
    }
    const int fd = ::_open_osfhandle(reinterpret_cast<intptr_t>(h), write ? _O_WRONLY | _O_BINARY : _O_RDONLY | _O_BINARY);
    if (fd < 0) {
        ::CloseHandle(h);
        error = "cannot open the staged file";
        return nullptr;
    }
    FILE* f = ::_fdopen(fd, write ? "wb" : "rb");
    if (f == nullptr) {
        ::_close(fd);
        error = "cannot open the staged file";
    }
    return f;
#else
    const int fd = ::open(path.c_str(), (write ? (O_WRONLY | O_CREAT | O_EXCL) : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        error = write ? "cannot create the staged file" : "the staged file is missing";
        return nullptr;
    }
    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_nlink != 1) {
        ::close(fd);
        error = "the staged file is not a plain file; refused";
        return nullptr;
    }
    if (delete_after)
        ::unlink(path.c_str());
    FILE* f = ::fdopen(fd, write ? "wb" : "rb");
    if (f == nullptr) {
        ::close(fd);
        error = "cannot open the staged file";
    }
    return f;
#endif
}

// Removes staged files older than ten minutes (a helper that died before reading its reply).
void sweep_stage(const fs::path& stage)
{
    boost::system::error_code ec;
    const auto                now = std::time(nullptr);
    for (fs::directory_iterator it(stage, ec), end; !ec && it != end; it.increment(ec)) {
        const auto st = fs::symlink_status(it->path(), ec);
        if (ec || st.type() != fs::regular_file)
            continue;
        const std::string name = it->path().filename().string();
        if (name.rfind("req-", 0) != 0 && name.rfind("resp-", 0) != 0)
            continue;
        const auto t = fs::last_write_time(it->path(), ec);
        if (!ec && now - t > 600)
            fs::remove(it->path(), ec);
    }
}

bool name_is_staged_request(const std::string& name)
{
    if (name.size() != 4 + 32 + 4 || name.rfind("req-", 0) != 0 || !ends_with(name, ".bin"))
        return false;
    return std::all_of(name.begin() + 4, name.end() - 4, [](unsigned char c) { return std::isdigit(c) || (c >= 'a' && c <= 'f'); });
}

bool take_staged_name(const std::string& plugin_key, const std::string& name)
{
    std::lock_guard<std::mutex> lock(g_staged_mutex);
    auto                        it = g_staged_names.find(plugin_key);
    if (it == g_staged_names.end())
        return false;
    auto pos = std::find(it->second.begin(), it->second.end(), name);
    if (pos == it->second.end())
        return false;
    it->second.erase(pos);
    return true;
}

// ---- transfer ------------------------------------------------------------------------------

struct Transfer
{
    const RelayLimits*           limits = nullptr;
    const std::function<bool()>* cancelled = nullptr;
    int                          status = 0;
    std::string                  reason;
    std::vector<std::pair<std::string, std::string>> headers;
    std::size_t                  header_bytes = 0;
    bool                         header_overflow = false;
    std::string                  body;
    std::uint64_t                body_size = 0;
    bool                         body_overflow = false;
    fs::path                     stage;
    std::string                  staged_name;
    FILE*                        staged = nullptr;
    std::string                  stage_error;
};

std::size_t on_header(char* data, std::size_t size, std::size_t n, void* user)
{
    auto&       t   = *static_cast<Transfer*>(user);
    const auto  len = size * n;
    std::string line(data, len);
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
        line.pop_back();
    t.header_bytes += len;
    if (t.header_bytes > t.limits->max_response_header_bytes) {
        t.header_overflow = true;
        return 0;
    }
    if (line.rfind("HTTP/", 0) == 0) {
        // A new status line (after a 1xx): start over.
        t.headers.clear();
        const auto sp1 = line.find(' ');
        if (sp1 != std::string::npos) {
            const auto sp2 = line.find(' ', sp1 + 1);
            t.status       = std::atoi(line.substr(sp1 + 1, 3).c_str());
            t.reason       = sp2 == std::string::npos ? std::string() : line.substr(sp2 + 1);
        }
        return len;
    }
    if (line.empty())
        return len;
    const auto colon = line.find(':');
    if (colon == std::string::npos || colon == 0)
        return len; // obsolete folding or junk: dropped
    std::string name  = line.substr(0, colon);
    std::string value = line.substr(colon + 1);
    while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
        value.erase(value.begin());
    const std::string lower = ascii_lower(name);
    // The relay hands over a complete body; framing headers would be wrong for it.
    if (lower == "transfer-encoding" || lower == "connection" || lower == "keep-alive" || lower == "content-length")
        return len;
    if (t.headers.size() >= t.limits->max_response_headers) {
        t.header_overflow = true;
        return 0;
    }
    t.headers.emplace_back(std::move(name), std::move(value));
    return len;
}

std::size_t on_body(char* data, std::size_t size, std::size_t n, void* user)
{
    auto&      t   = *static_cast<Transfer*>(user);
    const auto len = size * n;
    if (t.body_size + len > t.limits->max_response_bytes) {
        t.body_overflow = true;
        return 0;
    }
    t.body_size += len;
    if (t.staged == nullptr && t.body.size() + len > t.limits->inline_body_bytes) {
        // Too large for the IPC message: continue in a staged file the helper reads.
        if (t.stage.empty()) {
            t.stage_error = "the response is too large to pass inline and the plugin has no staging folder";
            return 0;
        }
        t.staged_name = "resp-" + random_hex(16) + ".bin";
        t.staged      = open_staged(t.stage, t.staged_name, /*write=*/true, /*delete_after=*/false, t.stage_error);
        if (t.staged == nullptr)
            return 0;
        if (!t.body.empty() && std::fwrite(t.body.data(), 1, t.body.size(), t.staged) != t.body.size()) {
            t.stage_error = "cannot write the staged response";
            return 0;
        }
        t.body.clear();
        t.body.shrink_to_fit();
    }
    if (t.staged != nullptr) {
        if (std::fwrite(data, 1, len, t.staged) != len) {
            t.stage_error = "cannot write the staged response";
            return 0;
        }
        return len;
    }
    t.body.append(data, len);
    return len;
}

int on_progress(void* user, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
    const auto& t = *static_cast<Transfer*>(user);
    return (t.cancelled != nullptr && *t.cancelled && (*t.cancelled)()) ? 1 : 0;
}

std::string path_for_log(const std::string& path)
{
    // Queries can carry tokens: the audit log keeps the path only.
    return path.substr(0, std::min(path.find('?'), std::size_t(200)));
}

} // namespace

// ---- public ----------------------------------------------------------------------------------

RelayLimits relay_limits()
{
    std::lock_guard<std::mutex> lock(g_limits_mutex);
    return g_limits_override ? *g_limits_override : RelayLimits{};
}

void set_relay_limits_for_testing(std::optional<RelayLimits> limits)
{
    std::lock_guard<std::mutex> lock(g_limits_mutex);
    g_limits_override = std::move(limits);
}

bool relay_is_loopback_host(const std::string& host_in)
{
    const std::string host = ascii_lower(host_in);
    if (host == "localhost" || ends_with(host, ".localhost"))
        return true;
    const std::string ip = canonical_ip(host);
    if (ip.empty())
        return false;
    boost::system::error_code ec;
    const auto                address = boost::asio::ip::make_address(ip, ec);
    return !ec && address.is_loopback();
}

std::vector<std::string> relay_this_computer_addresses()
{
    std::lock_guard<std::mutex> lock(g_addresses_mutex);
    if (g_addresses_override)
        return *g_addresses_override;
    const auto now = std::chrono::steady_clock::now();
    if (g_addresses_at == std::chrono::steady_clock::time_point{} || now - g_addresses_at > std::chrono::seconds(30)) {
        g_addresses_cache = enumerate_addresses();
        g_addresses_at    = now;
    }
    return g_addresses_cache;
}

void set_this_computer_addresses_for_testing(std::optional<std::vector<std::string>> addresses)
{
    std::lock_guard<std::mutex> lock(g_addresses_mutex);
    g_addresses_override = std::move(addresses);
    g_addresses_at       = {};
}

bool relay_is_this_computer(const std::string& target)
{
    HostPort hp;
    if (!split_host_port(target, hp))
        return false;
    return relay_is_loopback_host(hp.host) || is_own_address(hp.host);
}

std::string RelayTarget::url() const
{
    const bool v6 = host.find(':') != std::string::npos;
    return scheme + "://" + (v6 ? "[" + host + "]" : host) + ":" + std::to_string(port) + path;
}

bool relay_parse_target(const std::string& url, RelayTarget& out, std::string& error)
{
    out = {};
    if (url.empty() || url.size() > 8192) {
        error = "bad URL";
        return false;
    }
    for (unsigned char c : url)
        if (c <= 0x20 || c == 0x7f) {
            error = "the URL has spaces or control characters";
            return false;
        }
    const auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        error = "the URL is not absolute";
        return false;
    }
    out.scheme = ascii_lower(url.substr(0, scheme_end));
    if (out.scheme != "http" && out.scheme != "https") {
        error = "only http and https are relayed";
        return false;
    }
    const auto        rest_at   = scheme_end + 3;
    const auto        path_at   = url.find_first_of("/?#", rest_at);
    const std::string authority = url.substr(rest_at, path_at == std::string::npos ? std::string::npos : path_at - rest_at);
    if (authority.find('@') != std::string::npos) {
        error = "user names or passwords in the URL are not relayed (send an Authorization header)";
        return false;
    }
    HostPort hp;
    if (!split_host_port(authority, hp)) {
        error = "bad host or port in the URL";
        return false;
    }
    out.host = hp.host;
    out.port = hp.port > 0 ? hp.port : (out.scheme == "https" ? 443 : 80);
    std::string path = path_at == std::string::npos ? std::string() : url.substr(path_at);
    const auto  hash = path.find('#');
    if (hash != std::string::npos)
        path.erase(hash);
    if (path.empty() || path.front() != '/')
        path.insert(path.begin(), '/');
    out.path = path;

    if (out.host == "localhost" || ends_with(out.host, ".localhost")) {
        out.connect_ip = "127.0.0.1"; // never resolved: a hosts file cannot send it elsewhere
        out.loopback   = true;
        return true;
    }
    const std::string ip = canonical_ip(out.host);
    if (ip.empty()) {
        error = "only localhost and this computer's IP addresses are relayed (no name lookups)";
        return false;
    }
    out.host       = ip;
    out.connect_ip = ip;
    out.loopback   = relay_is_loopback_host(ip);
    if (!out.loopback && !is_own_address(ip)) {
        error = "the relay only reaches services on this computer";
        return false;
    }
    return true;
}

bool relay_grant_allows(const PluginPermissions& permissions, const RelayTarget& target, std::string& error)
{
    std::string portless;
    for (const auto* bucket : {&permissions.network_http, &permissions.network_socket}) {
        for (const std::string& entry : *bucket) {
            HostPort grant;
            if (!split_host_port(entry, grant))
                continue;
            if (!grant.scheme.empty() && grant.scheme != target.scheme)
                continue;
            bool host_ok = false;
            if (target.loopback)
                host_ok = relay_is_loopback_host(grant.host);
            else
                host_ok = canonical_ip(grant.host) == target.host;
            if (!host_ok)
                continue;
            if (grant.port <= 0) {
                if (portless.empty())
                    portless = entry;
                continue;
            }
            if (grant.port != target.port)
                continue;
            return true;
        }
    }
    if (!portless.empty())
        error = "grants for services on this computer must name a port (" + portless.substr(0, 200) + " has none); ask for " +
                target.scheme + "://" + target.host + ":" + std::to_string(target.port);
    else
        error = "no network grant of this plugin names " + target.scheme + "://" + target.host + ":" + std::to_string(target.port);
    return false;
}

std::vector<std::string> relay_localhost_grant_targets(const PluginPermissions& permissions)
{
    std::vector<std::string> out;
    for (const auto* bucket : {&permissions.network_http, &permissions.network_socket}) {
        for (const std::string& entry : *bucket) {
            HostPort grant;
            if (!split_host_port(entry, grant) || grant.port <= 0 || !relay_is_this_computer(entry))
                continue;
            const bool        v6   = grant.host.find(':') != std::string::npos;
            const std::string text = (v6 ? "[" + grant.host + "]" : grant.host) + ":" + std::to_string(grant.port);
            if (std::find(out.begin(), out.end(), text) == out.end())
                out.push_back(text);
        }
    }
    return out;
}

bool relay_port_reserved_for_edgeslicer(int port, std::string& what)
{
    // Defaults of the phone hub (RemoteHub.cpp HUB_PORT and the 20 ports it may step to) and of
    // go2rtc's WebRTC media range.
    if (port >= 13640 && port < 13660) {
        what = "the EdgeSlicer phone hub";
        return true;
    }
    if (port >= 8555 && port <= 8574) {
        what = "EdgeSlicer's camera video (WebRTC)";
        return true;
    }
    // Ports this data folder's hub and slicer windows actually use (admin page, go2rtc, camera
    // relay, the windows' own APIs). Only the numbers are read.
    const std::string data = Slic3r::data_dir();
    if (data.empty())
        return false;
    const fs::path hub = fs::path(data) / "hub";
    std::vector<fs::path> files{hub / "hub.json"};
    boost::system::error_code ec;
    for (fs::directory_iterator it(hub / "instances", ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".json")
            files.push_back(it->path());
    for (const fs::path& file : files) {
        std::ifstream in(file.string(), std::ios::binary);
        if (!in)
            continue;
        const json j = json::parse(in, nullptr, /*allow_exceptions=*/false);
        if (!j.is_object())
            continue;
        for (auto it = j.begin(); it != j.end(); ++it) {
            const std::string& key = it.key();
            if ((key == "port" || ends_with(key, "_port")) && it->is_number_integer() && it->get<int>() == port) {
                what = "EdgeSlicer's own service (" + file.filename().string() + " " + key + ")";
                return true;
            }
        }
    }
    return false;
}

bool relay_owner_chain_is_edgeslicer(const std::vector<std::pair<unsigned long, std::string>>& chain, unsigned long self_pid)
{
    for (const auto& link : chain) {
        if (link.first == self_pid)
            return true;
        const std::string name = ascii_lower(link.second);
        if (name == "edgeslicer.exe" || name == "edge-plugin-host.exe")
            return true;
    }
    return false;
}

bool relay_method_allowed(const std::string& method)
{
    static const char* k[] = {"GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS"};
    return std::any_of(std::begin(k), std::end(k), [&](const char* m) { return method == m; });
}

bool relay_filter_request_headers(const json& headers, std::vector<std::string>& out, std::string& error)
{
    out.clear();
    if (headers.is_null())
        return true;
    if (!headers.is_array()) {
        error = "headers must be a list of [name, value] pairs";
        return false;
    }
    const RelayLimits limits = relay_limits();
    if (headers.size() > limits.max_headers) {
        error = "too many request headers";
        return false;
    }
    std::size_t total = 0;
    for (const json& pair : headers) {
        if (!pair.is_array() || pair.size() != 2 || !pair[0].is_string() || !pair[1].is_string()) {
            error = "headers must be a list of [name, value] pairs";
            return false;
        }
        const std::string& name = pair[0].get_ref<const std::string&>();
        std::string        value;
        if (!utf8_to_latin1(pair[1].get_ref<const std::string&>(), value)) {
            error = "request header " + name.substr(0, 64) + " has characters outside Latin-1";
            return false;
        }
        if (name.empty() || name.size() > 256 || !std::all_of(name.begin(), name.end(), [](unsigned char c) { return is_tchar(c); })) {
            error = "bad request header name";
            return false;
        }
        if (value.size() > 16384 || value.find_first_of(std::string("\r\n\0", 3)) != std::string::npos) {
            error = "bad value for request header " + name;
            return false;
        }
        total += name.size() + value.size() + 4;
        if (total > limits.max_header_bytes) {
            error = "request headers too large";
            return false;
        }
        const std::string lower = ascii_lower(name);
        if (lower == "host" || lower == "content-length" || lower == "transfer-encoding" || lower == "connection" || lower == "keep-alive" ||
            lower == "te" || lower == "trailer" || lower == "upgrade" || lower == "expect" || lower.rfind("proxy-", 0) == 0)
            continue;
        out.push_back(name + (value.empty() ? ";" : ": " + value)); // "Name;" sends an empty header in curl
    }
    return true;
}

bool relay_rate_allows(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_rate_mutex);
    const auto                  now = std::chrono::steady_clock::now();
    auto                        it  = g_rate_buckets.find(plugin_key);
    if (it == g_rate_buckets.end())
        it = g_rate_buckets.emplace(plugin_key, Bucket{g_rate_burst, now}).first;
    Bucket&      b       = it->second;
    const double elapsed = std::chrono::duration<double>(now - b.at).count();
    b.tokens             = std::min(g_rate_burst, b.tokens + elapsed * g_rate_per_second);
    b.at                 = now;
    if (b.tokens < 1.)
        return false;
    b.tokens -= 1.;
    return true;
}

void set_relay_rate_for_testing(double burst, double per_second)
{
    std::lock_guard<std::mutex> lock(g_rate_mutex);
    g_rate_burst      = burst;
    g_rate_per_second = per_second;
    g_rate_buckets.clear();
}

void reset_relay_rate_for_testing() { set_relay_rate_for_testing(40., 20.); }

void set_own_port_probe_for_testing(std::function<bool(int)> probe)
{
    std::lock_guard<std::mutex> lock(g_port_probe_mutex);
    g_port_probe_for_testing = std::move(probe);
}

bool relay_port_owned_by_edgeslicer(int port, std::string& owner)
{
    {
        std::lock_guard<std::mutex> lock(g_port_probe_mutex);
        if (g_port_probe_for_testing) {
            const bool own = g_port_probe_for_testing(port);
            if (own)
                owner = "EdgeSlicer (test)";
            return own;
        }
    }
#ifdef _WIN32
    std::vector<DWORD> pids;
    for (const ULONG family : {ULONG(AF_INET), ULONG(AF_INET6)}) {
        DWORD                      size = 0;
        std::vector<unsigned char> buf;
        DWORD                      rc = ERROR_INSUFFICIENT_BUFFER;
        for (int attempt = 0; attempt < 4 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
            buf.resize(size + 4096);
            size = DWORD(buf.size());
            rc   = ::GetExtendedTcpTable(buf.data(), &size, FALSE, family, TCP_TABLE_OWNER_PID_LISTENER, 0);
        }
        if (rc != NO_ERROR)
            continue;
        if (family == AF_INET) {
            const auto* table = reinterpret_cast<const MIB_TCPTABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < table->dwNumEntries; ++i)
                if (::ntohs(u_short(table->table[i].dwLocalPort)) == port)
                    pids.push_back(table->table[i].dwOwningPid);
        } else {
            const auto* table = reinterpret_cast<const MIB_TCP6TABLE_OWNER_PID*>(buf.data());
            for (DWORD i = 0; i < table->dwNumEntries; ++i)
                if (::ntohs(u_short(table->table[i].dwLocalPort)) == port)
                    pids.push_back(table->table[i].dwOwningPid);
        }
    }
    if (pids.empty())
        return false;
    const DWORD self = ::GetCurrentProcessId();
    // Parent of every process, to walk up from the listener to EdgeSlicer.
    std::unordered_map<DWORD, std::pair<DWORD, std::wstring>> parents;
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL ok = ::Process32FirstW(snap, &entry); ok; ok = ::Process32NextW(snap, &entry))
            parents[entry.th32ProcessID] = {entry.th32ParentProcessID, entry.szExeFile};
        ::CloseHandle(snap);
    }
    for (DWORD pid : pids) {
        // The listener and its parents, up to eight levels (go2rtc under a hub under a slicer).
        std::vector<std::pair<unsigned long, std::string>> chain;
        DWORD                                              cur = pid;
        for (int depth = 0; depth < 8 && cur != 0; ++depth) {
            const auto it = parents.find(cur);
            chain.emplace_back(cur, it == parents.end() ? std::string() : fs::path(it->second.second).string());
            if (it == parents.end() || it->second.first == cur)
                break;
            cur = it->second.first;
        }
        if (relay_owner_chain_is_edgeslicer(chain, self)) {
            const auto it = parents.find(pid);
            owner         = it == parents.end() ? std::string("EdgeSlicer") : fs::path(it->second.second).string();
            return true;
        }
    }
    return false;
#else
    (void) port;
    (void) owner;
    return false;
#endif
}

bool relay_stage_request_file(const std::string& plugin_key, const std::string& storage_dir, json& reply, std::string& error)
{
    fs::path stage;
    if (!stage_dir(storage_dir, stage, error))
        return false;
    sweep_stage(stage);
    const std::string name = "req-" + random_hex(16) + ".bin";
    FILE*             f    = open_staged(stage, name, /*write=*/true, /*delete_after=*/false, error);
    if (f == nullptr)
        return false;
    std::fclose(f);
    {
        std::lock_guard<std::mutex> lock(g_staged_mutex);
        auto&                       names = g_staged_names[plugin_key];
        names.push_back(name);
        while (names.size() > k_max_staged_per_plugin) {
            boost::system::error_code ec;
            fs::remove(stage / names.front(), ec);
            names.pop_front();
        }
    }
    reply = json{{"name", name}, {"path", (stage / name).string()}};
    return true;
}

bool relay_prepare(const std::string&       plugin_key,
                   const PluginPermissions& permissions,
                   const json&              args,
                   const std::string&       storage_dir,
                   RelayRequest&            out,
                   std::string&             error)
{
    out                      = {};
    out.plugin_key           = plugin_key;
    const RelayLimits limits = relay_limits();
    if (!args.is_object()) {
        error = "bad relay request";
        return false;
    }
    const auto method_it = args.find("method");
    const auto url_it    = args.find("url");
    if (method_it == args.end() || !method_it->is_string() || url_it == args.end() || !url_it->is_string()) {
        error = "the relay needs a method and a URL";
        return false;
    }
    out.method = method_it->get<std::string>();
    std::transform(out.method.begin(), out.method.end(), out.method.begin(), [](unsigned char c) { return char(Slic3r::ascii_toupper(c)); });
    if (!relay_method_allowed(out.method)) {
        error = "method " + out.method.substr(0, 32) + " is not relayed";
        return false;
    }
    if (!relay_parse_target(url_it->get<std::string>(), out.target, error))
        return false;
    if (!relay_grant_allows(permissions, out.target, error))
        return false;
    std::string owner;
    if (relay_port_reserved_for_edgeslicer(out.target.port, owner)) {
        error = "port " + std::to_string(out.target.port) + " belongs to EdgeSlicer (" + owner + "); plugins cannot reach it";
        return false;
    }
    if (relay_port_owned_by_edgeslicer(out.target.port, owner)) {
        error = "port " + std::to_string(out.target.port) + " belongs to EdgeSlicer (" + owner + "); plugins cannot reach it";
        return false;
    }
    if (!relay_filter_request_headers(args.contains("headers") ? args["headers"] : json(), out.headers, error))
        return false;

    const auto b64_it  = args.find("body_b64");
    const auto file_it = args.find("body_file");
    const bool has_b64 = b64_it != args.end() && !b64_it->is_null();
    const bool has_file = file_it != args.end() && !file_it->is_null();
    if (has_b64 && has_file) {
        error = "send the body inline or as a staged file, not both";
        return false;
    }
    if (has_b64) {
        if (!b64_it->is_string() || b64_it->get_ref<const std::string&>().size() > (limits.inline_body_bytes / 3 + 1) * 4 ||
            !b64_decode(b64_it->get<std::string>(), out.body)) {
            error = "bad inline request body";
            return false;
        }
    } else if (has_file) {
        if (!file_it->is_string() || !name_is_staged_request(file_it->get<std::string>()) ||
            !take_staged_name(plugin_key, file_it->get<std::string>())) {
            error = "unknown staged request body";
            return false;
        }
        fs::path stage;
        if (!stage_dir(storage_dir, stage, error))
            return false;
        FILE* f = open_staged(stage, file_it->get<std::string>(), /*write=*/false, /*delete_after=*/true, error);
        if (f == nullptr)
            return false;
        char buf[64 * 1024];
        for (;;) {
            const std::size_t n = std::fread(buf, 1, sizeof(buf), f);
            if (n == 0)
                break;
            if (out.body.size() + n > limits.max_request_bytes) {
                std::fclose(f);
                error = "request body larger than " + std::to_string(limits.max_request_bytes / (1024 * 1024)) + " MiB";
                return false;
            }
            out.body.append(buf, n);
        }
        std::fclose(f);
    }
    if (out.body.size() > limits.max_request_bytes) {
        error = "request body too large";
        return false;
    }

    out.timeout_ms = limits.default_timeout_ms;
    const auto timeout_it = args.find("timeout_ms");
    if (timeout_it != args.end() && timeout_it->is_number())
        out.timeout_ms = std::clamp(timeout_it->get<int>(), 100, limits.max_timeout_ms);
    const auto verify_it = args.find("verify");
    out.verify_tls       = !(verify_it != args.end() && verify_it->is_boolean() && !verify_it->get<bool>());
    return true;
}

bool relay_perform(const RelayRequest& request, const std::string& storage_dir, const std::function<bool()>& cancelled, json& reply, std::string& error)
{
    // Agent test mode: a plug-in's relayed request does not go through Http, so it is refused here.
    if (Slic3r::AgentTestMode::refuse("plug-in relay request")) {
        error = Slic3r::AgentTestMode::refusal("plug-in relay request");
        return false;
    }
    const RelayLimits limits = relay_limits();
    Transfer          t;
    t.limits    = &limits;
    t.cancelled = &cancelled;
    // The staging folder is only needed for a large reply; a missing one fails that reply only.
    std::string stage_error;
    if (!stage_dir(storage_dir, t.stage, stage_error))
        t.stage.clear();

    CURL* curl = ::curl_easy_init();
    if (curl == nullptr) {
        error = "cannot start the request";
        return false;
    }
    struct curl_slist* header_list = nullptr;
    struct curl_slist* resolve     = nullptr;
    bool               has_accept  = false;
    bool               has_type    = false;
    for (const std::string& h : request.headers) {
        header_list             = ::curl_slist_append(header_list, h.c_str());
        const std::string lower = ascii_lower(h.substr(0, 13));
        if (lower.rfind("accept:", 0) == 0 || lower.rfind("accept;", 0) == 0)
            has_accept = true;
        if (lower == "content-type:" || lower == "content-type;")
            has_type = true;
    }
    // curl adds nothing the plugin did not send (no Accept, no form Content-Type).
    if (!has_accept)
        header_list = ::curl_slist_append(header_list, "Accept:");
    if (!has_type)
        header_list = ::curl_slist_append(header_list, "Content-Type:");
    header_list = ::curl_slist_append(header_list, "Expect:");
    if (request.target.connect_ip != request.target.host) {
        const std::string pin = request.target.host + ":" + std::to_string(request.target.port) + ":" + request.target.connect_ip;
        resolve               = ::curl_slist_append(resolve, pin.c_str());
    }

    const std::string url = request.target.url();
    ::curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    ::curl_easy_setopt(curl, CURLOPT_PROTOCOLS, long(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    ::curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, long(CURLPROTO_HTTP | CURLPROTO_HTTPS));
    ::curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    ::curl_easy_setopt(curl, CURLOPT_PROXY, "");
    ::curl_easy_setopt(curl, CURLOPT_NOPROXY, "*");
    ::curl_easy_setopt(curl, CURLOPT_NETRC, long(CURL_NETRC_IGNORED));
    ::curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    ::curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, long(CURL_HTTP_VERSION_1_1));
    ::curl_easy_setopt(curl, CURLOPT_HTTPHEADER, header_list);
    if (resolve != nullptr)
        ::curl_easy_setopt(curl, CURLOPT_RESOLVE, resolve);
    ::curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, long(request.timeout_ms));
    ::curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, long(std::min(request.timeout_ms, limits.max_connect_ms)));
    ::curl_easy_setopt(curl, CURLOPT_HEADERFUNCTION, on_header);
    ::curl_easy_setopt(curl, CURLOPT_HEADERDATA, &t);
    ::curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    ::curl_easy_setopt(curl, CURLOPT_WRITEDATA, &t);
    ::curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    ::curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_progress);
    ::curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &t);
    ::curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, request.verify_tls ? 1L : 0L);
    ::curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, request.verify_tls ? 2L : 0L);
    if (request.method == "HEAD") {
        ::curl_easy_setopt(curl, CURLOPT_NOBODY, 1L);
    } else if (request.method != "GET" || !request.body.empty()) {
        ::curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, request.method.c_str());
        if (!request.body.empty() || request.method == "POST" || request.method == "PUT" || request.method == "PATCH") {
            ::curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(request.body.size()));
            ::curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request.body.data());
        }
    }

    const auto     started = std::chrono::steady_clock::now();
    const CURLcode rc      = ::curl_easy_perform(curl);
    const auto     ms      = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    ::curl_easy_cleanup(curl);
    ::curl_slist_free_all(header_list);
    ::curl_slist_free_all(resolve);
    if (t.staged != nullptr)
        std::fclose(t.staged);

    const auto drop_staged = [&]() {
        if (!t.staged_name.empty()) {
            boost::system::error_code ec;
            fs::remove(t.stage / t.staged_name, ec);
        }
    };
    if (rc != CURLE_OK) {
        drop_staged();
        if (rc == CURLE_ABORTED_BY_CALLBACK)
            error = "cancelled";
        else if (t.body_overflow)
            error = "response larger than " + std::to_string(limits.max_response_bytes / (1024 * 1024)) + " MiB";
        else if (t.header_overflow)
            error = "response headers too large";
        else if (!t.stage_error.empty())
            error = t.stage_error;
        else if (rc == CURLE_OPERATION_TIMEDOUT)
            error = "timed out";
        else if (rc == CURLE_COULDNT_CONNECT)
            error = "connection refused";
        else
            error = ::curl_easy_strerror(rc);
        BOOST_LOG_TRIVIAL(info) << "[AUDIT] localhost relay plugin=" << request.plugin_key << " " << request.method << " "
                                << request.target.scheme << "://" << request.target.host << ":" << request.target.port
                                << path_for_log(request.target.path) << " failed: " << error << " (" << ms << " ms)";
        return false;
    }
    json headers = json::array();
    for (auto& h : t.headers)
        headers.push_back(json::array({latin1_to_utf8(h.first), latin1_to_utf8(h.second)}));
    reply = json{{"status", t.status}, {"reason", latin1_to_utf8(t.reason)}, {"headers", std::move(headers)}, {"body_size", t.body_size}};
    if (!t.staged_name.empty())
        reply["body_file"] = (t.stage / t.staged_name).string();
    else
        reply["body_b64"] = b64_encode(t.body);
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] localhost relay plugin=" << request.plugin_key << " " << request.method << " " << request.target.scheme
                            << "://" << request.target.host << ":" << request.target.port << path_for_log(request.target.path) << " -> "
                            << t.status << " " << t.body_size << " bytes (" << ms << " ms)";
    return true;
}

HostResult handle_localhost_relay(const HostCall& call)
{
    HostResult r;
    const auto deny = [&r](std::string message) {
        r.ok    = false;
        r.error = std::move(message);
        return r;
    };
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(call.plugin_key, descriptor))
        return deny("plugin is not registered");
    // Re-read on every request: a revoke in Home > Plugins applies to the next one.
    if (plugin_trust::localhost_access(call.plugin_key, descriptor.version) != plugin_trust::LanAccess::Allowed) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] localhost relay refused for plugin " << call.plugin_key << ": not allowed by the user";
        return deny("access to services on this computer (localhost) is not allowed for this plugin; allow it in Home > Plugins");
    }
    std::string storage;
    try {
        storage = PluginManager::instance().get_storage_dir(call.plugin_key);
    } catch (...) {}
    std::string error;
    if (call.method == k_method_localhost_stage) {
        json value;
        if (!relay_stage_request_file(call.plugin_key, storage, value, error))
            return deny(error);
        r.ok    = true;
        r.value = std::move(value);
        return r;
    }
    if (!relay_rate_allows(call.plugin_key)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] localhost relay rate limit hit for plugin " << call.plugin_key;
        return deny("too many localhost requests; slow down");
    }
    PluginInstallState state;
    if (!PluginManager::instance().get_install_state(call.plugin_key, state))
        return deny("the plugin's grants could not be read");
    RelayRequest request;
    if (!relay_prepare(call.plugin_key, state.permissions, call.args, storage, request, error)) {
        BOOST_LOG_TRIVIAL(warning) << "[AUDIT] localhost relay refused for plugin " << call.plugin_key << ": " << error;
        return deny(error);
    }
    if (call.remaining_ms >= 0) {
        // Finish (or fail) before EdgeSlicer stops waiting on this helper; 1 s is left for the reply.
        if (call.remaining_ms < 1100)
            return deny("timed out");
        request.timeout_ms = std::min(request.timeout_ms, call.remaining_ms - 1000);
    }
    json value;
    if (!relay_perform(request, storage, call.cancelled ? call.cancelled : std::function<bool()>{}, value, error))
        return deny(error);
    r.ok    = true;
    r.value = std::move(value);
    return r;
}

} // namespace Slic3r::plugin_ipc
