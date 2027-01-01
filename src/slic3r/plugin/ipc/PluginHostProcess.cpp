#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "PluginHostProcess.hpp"
#include "PluginSandbox.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/dll/runtime_symbol_info.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <boost/system/error_code.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <cwchar>
#include <cwctype>
#pragma comment(lib, "wintrust.lib")
#pragma comment(lib, "crypt32.lib")
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#endif
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <cerrno>
#include <poll.h>
#endif

#ifndef _WIN32
#ifndef __APPLE__
// POSIX: environ is not in the C++ standard library headers. Declare it at file
// scope so it is not Slic3r::plugin_ipc::environ. macOS has no such symbol;
// use *_NSGetEnviron() instead.
extern char** environ;
#endif
#endif

namespace Slic3r::plugin_ipc {
namespace {

std::atomic<bool> g_allow_env_overrides{false};

void add_grant_path(SandboxSpec& spec, const std::string& path, bool write, bool low_label = false)
{
    if (path.empty())
        return;
    for (SandboxPath& existing : spec.extra_paths) {
        if (existing.path == path) {
            existing.write     = existing.write || write;
            existing.low_label = existing.low_label || low_label;
            return;
        }
    }
    spec.extra_paths.push_back({path, write, low_label});
}

void prepare_spawn_spec(SpawnedHost& out, SandboxSpec& spec)
{
    add_grant_path(spec, helper_path().parent_path().string(), false);
    out.host_log_path = host_child_log_path(spec);
    if (out.host_log_path.empty())
        return;
    boost::system::error_code ec;
    boost::filesystem::create_directories(boost::filesystem::path(out.host_log_path).parent_path(), ec);
    add_grant_path(spec, host_child_log_dir(spec), true, true);
}

std::string sanitise_host_log_line(const std::string& line)
{
    constexpr std::size_t k_max = 240;
    std::string           out   = "helper log: ";
    std::size_t           n     = 0;
    for (unsigned char c : line) {
        if (n >= k_max) {
            out += "...";
            break;
        }
        if (c == '\t' || (c >= 0x20 && c != 0x7f))
            out += static_cast<char>(c);
        else
            out += '?';
        ++n;
    }
    return out;
}

std::string read_host_log_tail(const std::string& path, std::size_t max_lines)
{
    if (path.empty() || max_lines == 0)
        return {};
    boost::nowide::ifstream in(path);
    if (!in)
        return {};
    std::deque<std::string> lines;
    std::string             line;
    while (std::getline(in, line)) {
        lines.push_back(std::move(line));
        if (lines.size() > max_lines)
            lines.pop_front();
    }
    std::string out;
    for (const std::string& l : lines) {
        if (!out.empty())
            out += '\n';
        out += sanitise_host_log_line(l);
        if (out.size() > 8192) {
            out.resize(8192);
            out += "...";
            break;
        }
    }
    return out;
}

std::string host_exit_code_name(int code)
{
    switch (code) {
    case 2: return "handshake";
    case 3: return "protocol";
    case 4: return "python-init";
    case 5: return "sandbox-spec";
    case 10: return "uncaught-std::exception";
    case 11: return "uncaught-unknown";
    case 12: return "std::terminate";
    case 13: return "invalid-parameter";
    case 14: return "abort";
    default: return {};
    }
}

#ifdef _WIN32
// NTSTATUS / Win32 codes seen when JOB_OBJECT_LIMIT_PROCESS_MEMORY kills the child.
constexpr DWORD k_status_no_memory       = 0xC0000017u;
constexpr DWORD k_status_quota_exceeded  = 0xC0000044u;
constexpr DWORD k_status_commit_limit    = 0xC000012Du;
constexpr DWORD k_error_not_enough_quota = 1816u;
constexpr DWORD k_error_commitment_limit = 1455u;
// PluginHostMain returns 1000 + GetLastError() when CreateFileW on the IPC pipe fails.
constexpr DWORD k_host_pipe_open_exit_base = 1000u;

std::string win32_error_text(DWORD err)
{
    wchar_t*    buf = nullptr;
    const DWORD n   = ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                                       err, 0, reinterpret_cast<LPWSTR>(&buf), 0, nullptr);
    std::string text;
    if (n > 0 && buf != nullptr) {
        text = boost::nowide::narrow(buf);
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
            text.pop_back();
        ::LocalFree(buf);
    }
    return text;
}

std::string host_connect_failure_message(DWORD exit_code)
{
    std::string msg = "edge-plugin-host exited before connecting (exit code " + std::to_string(exit_code) + ")";
    if (exit_code >= 0xC0000000u) {
        // An NTSTATUS from the loader / kernel (0xC0000142 = a DLL failed to initialize), not
        // PluginHostMain's 1000 + GetLastError(): the child never reached the pipe.
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%08lX", static_cast<unsigned long>(exit_code));
        msg += std::string(": NTSTATUS ") + hex;
    } else if (exit_code >= k_host_pipe_open_exit_base && exit_code < k_host_pipe_open_exit_base + 0x10000u) {
        const DWORD winerr = exit_code - k_host_pipe_open_exit_base;
        msg += ": pipe open failed";
        if (winerr == ERROR_ACCESS_DENIED)
            msg += " (access denied)";
        const std::string detail = win32_error_text(winerr);
        if (!detail.empty())
            msg += " — " + detail;
    }
    return msg;
}

bool win_env_entry_allowed(const wchar_t* entry)
{
    if (entry == nullptr || entry[0] == L'\0')
        return false;
    auto starts = [](const wchar_t* e, const wchar_t* p) {
        for (; *p != L'\0'; ++p, ++e) {
            if (*e == L'\0')
                return false;
            if (std::towupper(static_cast<wint_t>(*e)) != std::towupper(static_cast<wint_t>(*p)))
                return false;
        }
        return true;
    };
    static const wchar_t* prefixes[] = {L"PATH=", L"PATHEXT=", L"SYSTEMROOT=", L"SYSTEMDRIVE=", L"WINDIR=", L"COMSPEC=", L"TEMP=", L"TMP=",
                                        L"USERNAME=", L"USERDOMAIN=", L"COMPUTERNAME=", L"NUMBER_OF_PROCESSORS=",
                                        L"PROCESSOR_ARCHITECTURE=", L"PROGRAMFILES=", L"PROGRAMFILES(X86)=", L"PROGRAMW6432=",
                                        L"PYTHONNOUSERSITE=", L"ALLUSERSPROFILE=", L"PUBLIC=",
                                        // CreateProcessW with SECURITY_CAPABILITIES fails with
                                        // ERROR_ENVVAR_NOT_FOUND (203) if LOCALAPPDATA is absent.
                                        // Only SHGetKnownFolderPath(FOLDERID_LocalAppData) is
                                        // redirected inside the container; the env var still
                                        // carries the real user path unless we rewrite it below.
                                        // APPDATA / USERPROFILE / HOMEDRIVE / HOMEPATH stay dropped.
                                        L"LOCALAPPDATA="};
    for (const wchar_t* prefix : prefixes) {
        if (starts(entry, prefix))
            return true;
    }
    return false;
}

// The helper's CPython reads the Windows certificate stores for TLS (ssl.create_default_context),
// but inside the AppContainer those stores come back without the roots the user's machine trusts,
// so every HTTPS request from urllib failed with CERTIFICATE_VERIFY_FAILED (hosted plugin fixture,
// 2026-12-01). EdgeSlicer writes the current user's ROOT and CA certificates as one PEM file into
// {data_dir}/python/ca (read-only to the helper, and no package is ever installed there, so no plugin
// can change it for another) and points SSL_CERT_FILE at it (Python also reads it next to the Windows stores). Written once
// per data folder. Empty on failure. Note: a root Windows fetches only on demand (not yet in the
// local store) is in neither, for the helper as for any Python on this PC.
std::wstring helper_ca_bundle_path()
{
    static std::mutex   mutex;
    static std::wstring path;
    std::lock_guard<std::mutex> lock(mutex);
    try {
        const std::string ca_dir = Slic3r::PythonInterpreter::ca_dir();
        if (Slic3r::data_dir().empty())
            return path = std::wstring();
        // Once per data folder: written again only when it is gone or the data folder changed.
        boost::system::error_code exists_ec;
        const boost::filesystem::path wanted = boost::filesystem::path(ca_dir) / "edgeslicer-ca-bundle.pem";
        if (!path.empty() && path == wanted.wstring() && boost::filesystem::exists(wanted, exists_ec))
            return path;
        path.clear();
        boost::system::error_code ec;
        boost::filesystem::create_directories(ca_dir, ec);
        const boost::filesystem::path out = boost::filesystem::path(ca_dir) / "edgeslicer-ca-bundle.pem";
        // Where it was until 2026-12-23: a package install could replace it.
        boost::filesystem::remove(boost::filesystem::path(Slic3r::PythonInterpreter::shared_packages_dir()) / "edgeslicer-ca-bundle.pem", ec);
        std::string                   pem;
        std::size_t                   count = 0;
        for (const wchar_t* store_name : {L"ROOT", L"CA"}) {
            HCERTSTORE store = ::CertOpenSystemStoreW(0, store_name);
            if (store == nullptr)
                continue;
            for (PCCERT_CONTEXT cert = ::CertEnumCertificatesInStore(store, nullptr); cert != nullptr;
                 cert = ::CertEnumCertificatesInStore(store, cert)) {
                if (cert->dwCertEncodingType != X509_ASN_ENCODING)
                    continue;
                DWORD chars = 0;
                if (!::CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded, CRYPT_STRING_BASE64HEADER, nullptr, &chars) ||
                    chars == 0)
                    continue;
                std::string text(chars, '\0');
                if (!::CryptBinaryToStringA(cert->pbCertEncoded, cert->cbCertEncoded, CRYPT_STRING_BASE64HEADER, text.data(), &chars))
                    continue;
                text.resize(chars);
                pem += text;
                ++count;
            }
            ::CertCloseStore(store, 0);
        }
        if (count == 0)
            return path;
        boost::nowide::ofstream file(out.string(), std::ios::binary | std::ios::trunc);
        file << pem;
        file.close();
        if (!file)
            return path;
        path = out.wstring();
        BOOST_LOG_TRIVIAL(info) << "Plugin helper CA bundle: " << count << " certificates in " << out.string();
    } catch (const std::exception& ex) {
        BOOST_LOG_TRIVIAL(warning) << "Plugin helper CA bundle not written: " << ex.what();
    }
    return path;
}

// What a program the user starts would get, less what is EdgeSlicer's own: switches and tokens
// (EDGE_MCP_TOKEN, SNORCA_*), and the printer settings a post-processing script is given
// (SLIC3R_*, which can hold a print host's key). The same list on every system.
bool env_name_is_edgeslicers_own(const std::string& upper_name)
{
    static const char* const prefixes[] = {"EDGE_",   "EDGESLICER", "SNORCA_",   "SNAPMAKER_", "ORCA_",
                                           "SLIC3R_", "SENTRY_",    "WEBVIEW2_", "ULTRANET"};
    for (const char* prefix : prefixes)
        if (upper_name.rfind(prefix, 0) == 0)
            return true;
    return false;
}

std::vector<std::wstring> plain_helper_env_entries()
{
    std::vector<std::wstring> kept;
    LPWCH                     strings = ::GetEnvironmentStringsW();
    if (strings == nullptr)
        return kept;
    for (LPWCH p = strings; *p != L'\0'; p += std::wcslen(p) + 1) {
        std::string name;
        // Names are compared as ASCII; a leading '=' (cmd's per-drive folders) is part of the name.
        for (const wchar_t* c = p; *c != L'\0' && (*c != L'=' || c == p); ++c)
            name += *c < 0x80 ? static_cast<char>(std::towupper(static_cast<wint_t>(*c))) : '?';
        if (!env_name_is_edgeslicers_own(name))
            kept.emplace_back(p);
    }
    ::FreeEnvironmentStringsW(strings);
    return kept;
}

// unconfined: the user's environment as it is (LOCALAPPDATA included: the rewrite below names the folder
// of whichever plugin holds the AppContainer session), and Windows' own certificate stores.
std::vector<std::wstring> scrubbed_helper_env_entries(bool unconfined)
{
    if (unconfined)
        return plain_helper_env_entries();
    std::vector<std::wstring> kept;
    bool                      have_nousersite = false;
    LPWCH                     strings         = ::GetEnvironmentStringsW();
    if (strings) {
        for (LPWCH p = strings; *p != L'\0'; p += std::wcslen(p) + 1) {
            if (!win_env_entry_allowed(p))
                continue;
            kept.emplace_back(p);
            const wchar_t prefix[] = L"PYTHONNOUSERSITE=";
            bool          match    = true;
            for (size_t i = 0; prefix[i] != L'\0'; ++i) {
                if (p[i] == L'\0' || std::towupper(static_cast<wint_t>(p[i])) != prefix[i]) {
                    match = false;
                    break;
                }
            }
            if (match)
                have_nousersite = true;
        }
        ::FreeEnvironmentStringsW(strings);
    }
    if (!have_nousersite)
        kept.emplace_back(L"PYTHONNOUSERSITE=1");
    const std::wstring ca_bundle = helper_ca_bundle_path();
    if (!ca_bundle.empty())
        kept.emplace_back(L"SSL_CERT_FILE=" + ca_bundle);
    const std::wstring ac_local = win_appcontainer_localappdata_path();
    if (!ac_local.empty()) {
        const std::wstring prefix   = L"LOCALAPPDATA=";
        bool               replaced = false;
        for (std::wstring& e : kept) {
            if (e.size() >= prefix.size() && ::_wcsnicmp(e.c_str(), prefix.c_str(), prefix.size()) == 0) {
                e        = prefix + ac_local;
                replaced = true;
                break;
            }
        }
        if (!replaced)
            kept.emplace_back(prefix + ac_local);
    }
    return kept;
}

std::vector<wchar_t> scrubbed_helper_env_block(bool unconfined)
{
    const std::vector<std::wstring> kept = scrubbed_helper_env_entries(unconfined);
    std::vector<wchar_t>            block;
    for (const std::wstring& s : kept) {
        block.insert(block.end(), s.begin(), s.end());
        block.push_back(L'\0');
    }
    block.push_back(L'\0');
    return block;
}

std::wstring quote_arg(const std::wstring& arg)
{
    if (arg.find_first_of(L" \t\"") == std::wstring::npos)
        return arg;
    std::wstring out = L"\"";
    for (wchar_t c : arg) {
        if (c == L'"')
            out += L"\\\"";
        else
            out += c;
    }
    out += L'"';
    return out;
}
#else

void set_cloexec(int fd)
{
    if (fd < 0)
        return;
    const int fl = ::fcntl(fd, F_GETFD);
    if (fl >= 0)
        ::fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
}

void clear_cloexec(int fd)
{
    if (fd < 0)
        return;
    const int fl = ::fcntl(fd, F_GETFD);
    if (fl >= 0)
        ::fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC);
}

// Move fd to a number >= min_fd so later dup2(3)/dup2(4) cannot clobber it.
// F_DUPFD clears FD_CLOEXEC; F_DUPFD_CLOEXEC keeps it so the exec-error pipe
// closes on execv (ipc/wd then dup2 to 3/4, which clears CLOEXEC on purpose).
int move_fd_ge(int fd, int min_fd)
{
    if (fd < 0)
        return -1;
#ifdef F_DUPFD_CLOEXEC
    const int n = ::fcntl(fd, F_DUPFD_CLOEXEC, min_fd);
#else
    const int n = ::fcntl(fd, F_DUPFD, min_fd);
#endif
    if (n < 0)
        return -1;
    ::close(fd);
#ifndef F_DUPFD_CLOEXEC
    set_cloexec(n);
#endif
    return n;
}

void set_nosigpipe(int fd)
{
#ifdef SO_NOSIGPIPE
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#else
    (void) fd;
#endif
}

int socketpair_cloexec(int sv[2])
{
#ifdef SOCK_CLOEXEC
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0)
        return 0;
#endif
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0)
        return -1;
    set_cloexec(sv[0]);
    set_cloexec(sv[1]);
    return 0;
}

int pipe_cloexec(int p[2])
{
#ifdef __linux__
    if (::pipe2(p, O_CLOEXEC) == 0)
        return 0;
#endif
    if (::pipe(p) != 0)
        return -1;
    set_cloexec(p[0]);
    set_cloexec(p[1]);
    return 0;
}

#endif

} // namespace

void set_allow_helper_env_overrides_for_testing(bool allow) { g_allow_env_overrides.store(allow, std::memory_order_release); }

bool helper_env_overrides_allowed() { return g_allow_env_overrides.load(std::memory_order_acquire); }

#ifdef _WIN32
std::vector<std::wstring> win_scrubbed_helper_env_entries_for_testing(bool unconfined) { return scrubbed_helper_env_entries(unconfined); }
#endif

boost::filesystem::path helper_path()
{
    if (g_allow_env_overrides.load(std::memory_order_acquire)) {
        if (const char* env = boost::nowide::getenv("EDGE_PLUGIN_HOST")) {
            if (env[0] != '\0')
                return boost::filesystem::path(env);
        }
    }
    boost::filesystem::path dir = boost::dll::program_location().parent_path();
#ifdef _WIN32
    return dir / (std::string(k_helper_name) + ".exe");
#else
    return dir / k_helper_name;
#endif
}

bool helper_exists()
{
    boost::system::error_code ec;
    const auto                path = helper_path();
    return boost::filesystem::exists(path, ec) && boost::filesystem::is_regular_file(path, ec);
}

bool helper_signature_policy_allows(bool app_signed, bool helper_signed) { return !app_signed || helper_signed; }

bool regrant_host_sandbox(const SpawnedHost& host, const SandboxSpec& spec, std::string& error)
{
    if (sandbox_env_disable_requested() || sandbox_env_force_unavailable())
        return true;
#ifdef _WIN32
    if (host.sandbox_profile.empty())
        return true;
#endif
    // The same grants spawn_host applied for this spec (helper folder, helper log folder).
    SpawnedHost scratch;
    SandboxSpec granted = spec;
    prepare_spawn_spec(scratch, granted);
    return prepare_parent_sandbox(granted, error, host.sandbox_profile);
}

#ifdef _WIN32
namespace {
// Authenticode check of one file (no UI, no network revocation fetch).
bool win_file_has_valid_signature(const std::wstring& path)
{
    WINTRUST_FILE_INFO file_info{};
    file_info.cbStruct      = sizeof(file_info);
    file_info.pcwszFilePath = path.c_str();
    GUID         action     = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data{};
    data.cbStruct            = sizeof(data);
    data.dwUIChoice          = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice       = WTD_CHOICE_FILE;
    data.pFile               = &file_info;
    data.dwStateAction       = WTD_STATEACTION_VERIFY;
    data.dwProvFlags         = WTD_CACHE_ONLY_URL_RETRIEVAL;
    const LONG status        = ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    data.dwStateAction       = WTD_STATEACTION_CLOSE;
    (void) ::WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
    return status == ERROR_SUCCESS;
}
} // namespace
#endif

bool app_is_signed_release()
{
#ifdef _WIN32
    static const bool signed_release = win_file_has_valid_signature(boost::dll::program_location().wstring());
    return signed_release;
#else
    return false;
#endif
}

bool proc_status_shows_seccomp_filter(const std::string& status_text)
{
    auto field = [&status_text](const char* name) -> std::string {
        const std::string key = std::string("\n") + name + ":";
        const std::string text = "\n" + status_text;
        const size_t      at   = text.find(key);
        if (at == std::string::npos)
            return {};
        size_t       b = at + key.size();
        const size_t e = text.find('\n', b);
        std::string  v = text.substr(b, e == std::string::npos ? std::string::npos : e - b);
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
            v.erase(v.begin());
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r'))
            v.pop_back();
        return v;
    };
    return field("Seccomp") == "2" && field("NoNewPrivs") == "1";
}

bool verify_child_sandbox(const SpawnedHost& host, const SandboxReport& report, std::string& why)
{
    if (!report.applied)
        return true; // nothing claimed; the caller already treats it as unsandboxed
#ifdef _WIN32
    if (report.kind == k_sandbox_kind_appcontainer) {
        HANDLE token = nullptr;
        if (host.process == nullptr || !::OpenProcessToken(static_cast<HANDLE>(host.process), TOKEN_QUERY, &token)) {
            why = "cannot open the plugin host's token";
            return false;
        }
        DWORD      is_app = 0;
        DWORD      len    = 0;
        const BOOL ok     = ::GetTokenInformation(token, TokenIsAppContainer, &is_app, sizeof(is_app), &len);
        ::CloseHandle(token);
        if (!ok || is_app == 0) {
            why = "the plugin host reported an AppContainer but its token is not one";
            return false;
        }
    }
#elif defined(__linux__)
    if (report.kind == k_sandbox_kind_landlock_seccomp) {
        boost::nowide::ifstream in("/proc/" + std::to_string(host.pid) + "/status");
        const std::string       text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!proc_status_shows_seccomp_filter(text)) {
            why = "the plugin host reported Landlock+seccomp but /proc shows no seccomp filter";
            return false;
        }
    }
#else
    (void) host;
#endif
    return true;
}

bool helper_runnable(std::string& reason)
{
    const boost::filesystem::path path = helper_path();
    if (!helper_exists()) {
        reason = "The plugin helper (edge-plugin-host) is missing from this installation (antivirus quarantine or an "
                 "incomplete install?), so plugins do not run. Reinstall EdgeSlicer to run plugins again.";
        return false;
    }
#ifdef _WIN32
    static std::mutex              s_mutex;
    static boost::filesystem::path s_checked;
    static bool                    s_ok = true;
    std::lock_guard<std::mutex>    lock(s_mutex);
    if (s_checked != path) {
        const bool app_signed    = win_file_has_valid_signature(boost::dll::program_location().wstring());
        const bool helper_signed = app_signed && win_file_has_valid_signature(path.wstring());
        s_ok                     = helper_signature_policy_allows(app_signed, helper_signed);
        s_checked                = path;
        if (!s_ok)
            BOOST_LOG_TRIVIAL(error) << "edge-plugin-host is not signed although EdgeSlicer is: " << path.string();
    }
    if (!s_ok) {
        reason = "The plugin helper (edge-plugin-host) is not signed like EdgeSlicer, so plugins do not run. "
                 "Reinstall EdgeSlicer to run plugins again.";
        return false;
    }
#endif
    return true;
}

#ifdef _WIN32

bool spawn_host(SpawnedHost& out, std::string& error) { return spawn_host(out, SandboxSpec{}, error); }

bool spawn_host(SpawnedHost& out, const SandboxSpec& spec, std::string& error)
{
    close_host(out);
    const boost::filesystem::path helper = helper_path();
    if (!helper_exists()) {
        error = "edge-plugin-host not found at " + helper.string();
        return false;
    }

    SandboxSpec granted = spec;
    prepare_spawn_spec(out, granted);

    // Unconfined (the user's choice) and the test-only env overrides start a plain helper: no
    // grant session is opened, so none may be revoked on the way out either (holds_grants).
    const bool sandbox_on = !spec.unconfined && !sandbox_env_disable_requested() && !sandbox_env_force_unavailable();
    if (sandbox_on && !prepare_parent_sandbox(granted, error))
        return false;
    // Every failure below revokes only a session this spawn opened.
    std::string profile;
    const auto  close_parent_sandbox = [sandbox_on, &profile]() {
        if (!sandbox_on)
            return;
        ::Slic3r::plugin_ipc::close_parent_sandbox();
        release_parent_sandbox_profile(profile);
    };
    if (sandbox_on && !hold_parent_sandbox_profile(profile, error)) {
        close_parent_sandbox();
        return false;
    }

    wchar_t     pipe_name[128];
    static LONG counter = 0;
    const LONG  n       = ::InterlockedIncrement(&counter);
    swprintf(pipe_name, 128, L"\\\\.\\pipe\\edge-plugin-host-%lu-%ld", static_cast<unsigned long>(::GetCurrentProcessId()),
             static_cast<long>(n));

    SECURITY_ATTRIBUTES* pipe_sa = sandbox_on ? static_cast<SECURITY_ATTRIBUTES*>(parent_sandbox_pipe_security_attributes()) : nullptr;
    HANDLE pipe = ::CreateNamedPipeW(pipe_name, PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                     1, 64 * 1024, 64 * 1024, 0, pipe_sa);
    if (pipe == INVALID_HANDLE_VALUE) {
        close_parent_sandbox();
        error = "CreateNamedPipe failed";
        return false;
    }

    // Unnamed: the child is assigned by handle and never opens this object by name.
    HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
    if (job == nullptr) {
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = "CreateJobObject failed";
        return false;
    }
    // DoS cap, not a security boundary, and not plugin-configurable (that would be an escape).
    // Unconfined: 4 GiB (D7), so a runaway plugin cannot exhaust the PC; it applies to each
    // program the plugin starts too (they stay in this job, D18 a).
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    jeli.ProcessMemoryLimit               = static_cast<SIZE_T>(host_job_memory_limit_bytes(spec.unconfined));
    if (!spec.allow_exec && !spec.unconfined) {
        jeli.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
        jeli.BasicLimitInformation.ActiveProcessLimit = 1;
    }
    if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli, sizeof(jeli))) {
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = "SetInformationJobObject failed";
        return false;
    }
    // M4: no UI side channels. The helper's one window is the hidden one that takes files from the
    // plugin itself (PluginHandoffWindow.hpp); the helper may not read or write
    // the clipboard, use global atoms, use other processes' USER handles, switch desktops,
    // change system parameters or display settings, or log the user off.
    // Unconfined: none (D7): the plugin runs like a normal program, and programs it starts (an
    // editor) need the clipboard and their own windows.
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{};
    ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS |
                             JOB_OBJECT_UILIMIT_GLOBALATOMS | JOB_OBJECT_UILIMIT_HANDLES | JOB_OBJECT_UILIMIT_READCLIPBOARD |
                             JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS | JOB_OBJECT_UILIMIT_WRITECLIPBOARD;
    if (!spec.unconfined && !::SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui))) {
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = "SetInformationJobObject (UI restrictions) failed";
        return false;
    }

    std::wstring cmd = quote_arg(helper.wstring()) + L" --ipc-pipe " + quote_arg(pipe_name);
    if (!out.host_log_path.empty())
        cmd += L" --host-log " + quote_arg(boost::nowide::widen(out.host_log_path));
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(L'\0');

    STARTUPINFOEXW      siex{};
    STARTUPINFOW*       si = &siex.StartupInfo;
    PROCESS_INFORMATION pi{};
    DWORD               flags = CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED | CREATE_NO_WINDOW;
    LPVOID              attr  = parent_sandbox_security_capabilities();
    if (sandbox_on && attr) {
        si->cb               = sizeof(siex);
        siex.lpAttributeList = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attr);
        flags |= EXTENDED_STARTUPINFO_PRESENT;
    } else {
        si->cb = sizeof(STARTUPINFOW);
    }
    std::vector<wchar_t> env_block = scrubbed_helper_env_block(spec.unconfined);
    const BOOL           ok = ::CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, flags, env_block.data(), nullptr, si, &pi);
    if (!ok) {
        const DWORD err = ::GetLastError();
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error                    = "CreateProcess failed for edge-plugin-host (error " + std::to_string(err) + ")";
        const std::string detail = win32_error_text(err);
        if (!detail.empty())
            error += " — " + detail;
        return false;
    }
    if (!::AssignProcessToJobObject(job, pi.hProcess)) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        error = "AssignProcessToJobObject failed";
        close_parent_sandbox();
        return false;
    }
    if (sandbox_on)
        share_parent_sandbox_profile_hold(profile, pi.hProcess);
    ::ResumeThread(pi.hThread);
    ::CloseHandle(pi.hThread);
    // Keep AppContainer ACL grants until close_host. Revoking here (r1) dropped
    // plugin_root / write_root from the running child.

    OVERLAPPED ov{};
    // Unnamed, parent-only. The AppContainer child never opens this event.
    ov.hEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ov.hEvent == nullptr) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = "CreateEvent failed";
        return false;
    }

    auto abort_connect = [&](const std::string& msg, bool terminate_child) {
        // M6: wait for the cancelled connect to finish before ov (on this stack) goes away.
        if (::CancelIoEx(pipe, &ov) || ::GetLastError() != ERROR_NOT_FOUND) {
            DWORD ignored = 0;
            (void) ::GetOverlappedResult(pipe, &ov, &ignored, TRUE);
        }
        ::CloseHandle(ov.hEvent);
        if (terminate_child)
            ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = msg;
        return false;
    };

    BOOL connected = ::ConnectNamedPipe(pipe, &ov);
    if (!connected) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_IO_PENDING) {
            HANDLE      wait[2] = {ov.hEvent, pi.hProcess};
            const DWORD wr      = ::WaitForMultipleObjects(2, wait, FALSE, 15000);
            if (wr == WAIT_OBJECT_0 + 1) {
                DWORD exit_code = 1;
                ::GetExitCodeProcess(pi.hProcess, &exit_code);
                return abort_connect(host_connect_failure_message(exit_code), false);
            }
            if (wr != WAIT_OBJECT_0)
                return abort_connect("ConnectNamedPipe timed out", true);
        } else if (err != ERROR_PIPE_CONNECTED) {
            return abort_connect("ConnectNamedPipe failed", true);
        }
    }
    ::CloseHandle(ov.hEvent);

    ULONG client_pid = 0;
    if (!::GetNamedPipeClientProcessId(pipe, &client_pid) || client_pid != pi.dwProcessId) {
        ::TerminateProcess(pi.hProcess, 1);
        ::CloseHandle(pi.hProcess);
        ::CloseHandle(job);
        ::CloseHandle(pipe);
        close_parent_sandbox();
        error = "named pipe client pid mismatch";
        return false;
    }

    out.channel          = Channel::from_windows_handle(pipe);
    out.pid              = static_cast<std::int64_t>(pi.dwProcessId);
    out.process          = pi.hProcess;
    out.job              = job;
    out.last_wait_status = 0;
    out.wait_reaped      = false;
    out.holds_grants     = sandbox_on;
    out.sandbox_profile  = profile;
    out.unconfined       = spec.unconfined;
    return true;
}

void kill_host_handle(void* process)
{
    if (process)
        ::TerminateProcess(static_cast<HANDLE>(process), 1);
}

void wait_host_handle_exit(void* process, unsigned timeout_ms)
{
    if (process)
        ::WaitForSingleObject(static_cast<HANDLE>(process), timeout_ms);
}

void kill_host(SpawnedHost& host)
{
    if (host.job)
        ::TerminateJobObject(static_cast<HANDLE>(host.job), 1);
    kill_host_handle(host.process);
}

void kill_host_pid(std::int64_t pid)
{
    if (pid <= 0)
        return;
    HANDLE h = ::OpenProcess(PROCESS_TERMINATE, FALSE, static_cast<DWORD>(pid));
    if (h) {
        ::TerminateProcess(h, 1);
        ::CloseHandle(h);
    }
}

HostStopHandle host_stop_handle(const SpawnedHost& host)
{
    HostStopHandle handle;
    HANDLE         copy = nullptr;
    if (host.job != nullptr && ::DuplicateHandle(::GetCurrentProcess(), static_cast<HANDLE>(host.job), ::GetCurrentProcess(), &copy, 0,
                                                 FALSE, DUPLICATE_SAME_ACCESS))
        handle.job = copy;
    return handle;
}

bool stop_host_tree(const HostStopHandle& handle)
{
    return handle.job != nullptr && ::TerminateJobObject(static_cast<HANDLE>(handle.job), 1) != 0;
}

void release_host_stop_handle(HostStopHandle& handle)
{
    if (handle.job != nullptr)
        ::CloseHandle(static_cast<HANDLE>(handle.job));
    handle.job = nullptr;
}

namespace {
void close_host_impl(SpawnedHost& host, bool release_grants);
}

void close_host(SpawnedHost& host) { close_host_impl(host, true); }

void close_host_keep_grants(SpawnedHost& host) { close_host_impl(host, false); }

namespace {
void close_host_impl(SpawnedHost& host, bool release_grants)
{
    host.channel.close();
    if (host.process) {
        // Label restore copy-replaces plugin_host\edge-plugin-host.log. The helper keeps
        // that FILE* open; MoveFileEx then fails with Access is denied (5). Wait until
        // the process has actually exited (TerminateProcess is asynchronous) before strip.
        constexpr DWORD k_host_exit_wait_ms = 15000;
        ::WaitForSingleObject(static_cast<HANDLE>(host.process), k_host_exit_wait_ms);
        DWORD code = STILL_ACTIVE;
        if (::GetExitCodeProcess(static_cast<HANDLE>(host.process), &code)) {
            if (code == STILL_ACTIVE)
                BOOST_LOG_TRIVIAL(warning) << "plugin host still running after " << k_host_exit_wait_ms << " ms close wait";
            else {
                host.last_wait_status = static_cast<int>(code);
                host.wait_reaped      = true;
            }
        }
        ::CloseHandle(static_cast<HANDLE>(host.process));
        host.process = nullptr;
    }
    if (host.job) {
        ::CloseHandle(static_cast<HANDLE>(host.job));
        host.job = nullptr;
    }
    host.pid = 0;
    // Only the helper that opened the live grant session revokes it: a plain (unconfined or
    // test-env) helper or a never-started SpawnedHost leaves another helper's grants alone.
    if (release_grants && host.holds_grants)
        close_parent_sandbox();
    host.holds_grants = false;
    // Last: from here on another EdgeSlicer may start the plugin under this profile.
    release_parent_sandbox_profile(host.sandbox_profile);
    host.sandbox_profile.clear();
    host.unconfined = false;
}
} // namespace

#else

namespace {

void close_watchdog(SpawnedHost& host)
{
    if (host.watchdog_write_fd >= 0) {
        ::close(host.watchdog_write_fd);
        host.watchdog_write_fd = -1;
    }
}

void close_fd(int& fd)
{
    if (fd >= 0) {
        ::close(fd);
        fd = -1;
    }
}

bool env_entry_allowed(const char* entry)
{
    if (entry == nullptr || entry[0] == '\0')
        return false;
    static const char* exact[] = {"PATH=",
                                  "HOME=",
                                  "USER=",
                                  "LOGNAME=",
                                  "LANG=",
                                  "TZ=",
                                  "TMPDIR=",
                                  "TMP=",
                                  "TEMP=",
                                  "TERM=",
                                  "CURL_CA_BUNDLE=",
                                  "REQUESTS_CA_BUNDLE=",
                                  "FLATPAK_ID=",
                                  "PYTHONNOUSERSITE=",
                                  "LD_LIBRARY_PATH=",
                                  "APPDIR=",
                                  "APPIMAGE="};
    for (const char* prefix : exact) {
        const size_t n = std::strlen(prefix);
        if (std::strncmp(entry, prefix, n) == 0)
            return true;
    }
    return std::strncmp(entry, "LC_", 3) == 0 || std::strncmp(entry, "SSL_CERT_", 9) == 0;
}

// As plain_helper_env_entries on Windows: the user's environment less EdgeSlicer's own entries.
bool env_entry_is_edgeslicers_own(const char* entry)
{
    static const char* const prefixes[] = {"EDGE_",   "EDGESLICER", "SNORCA_",   "SNAPMAKER_", "ORCA_",
                                           "SLIC3R_", "SENTRY_",    "WEBVIEW2_", "ULTRANET"};
    for (const char* prefix : prefixes)
        if (std::strncmp(entry, prefix, std::strlen(prefix)) == 0)
            return true;
    return false;
}

std::vector<std::string> scrubbed_helper_env(bool unconfined)
{
    std::vector<std::string> kept;
    bool                     have_nousersite = false;
#ifdef __APPLE__
    char** envp = *_NSGetEnviron();
#else
    char** envp = environ;
#endif
    for (char** e = envp; e && *e; ++e) {
        if (unconfined ? env_entry_is_edgeslicers_own(*e) : !env_entry_allowed(*e))
            continue;
        kept.emplace_back(*e);
        if (std::strncmp(*e, "PYTHONNOUSERSITE=", 17) == 0)
            have_nousersite = true;
    }
    if (!have_nousersite && !unconfined)
        kept.emplace_back("PYTHONNOUSERSITE=1");
    return kept;
}

bool spawn_host_fork(SpawnedHost&                   out,
                     const boost::filesystem::path& helper,
                     int                            sv[2],
                     int                            watchdog[2],
                     int                            errp[2],
                     int                            stderrp[2],
                     long                           maxfd,
                     bool                           unconfined,
                     const std::string&             host_log_path,
                     std::string&                   error)
{
    // argv and env live in the parent so the child does not allocate after fork.
    const std::string        helper_str   = helper.string();
    char                     fd_arg[]     = "3";
    char                     wd_arg[]     = "4";
    const char               log_flag[]   = "--host-log";
    char*                    argv_nolog[] = {const_cast<char*>(helper_str.c_str()),
                                             const_cast<char*>("--ipc-fd"),
                                             fd_arg,
                                             const_cast<char*>("--parent-watchdog-fd"),
                                             wd_arg,
                                             nullptr};
    char*                    argv_log[]   = {const_cast<char*>(helper_str.c_str()),
                                             const_cast<char*>("--ipc-fd"),
                                             fd_arg,
                                             const_cast<char*>("--parent-watchdog-fd"),
                                             wd_arg,
                                             const_cast<char*>(log_flag),
                                             const_cast<char*>(host_log_path.c_str()),
                                             nullptr};
    char**                   argv         = host_log_path.empty() ? argv_nolog : argv_log;
    std::vector<std::string> env_keep     = scrubbed_helper_env(unconfined);
    std::vector<char*>       envp;
    envp.reserve(env_keep.size() + 1);
    for (std::string& s : env_keep)
        envp.push_back(s.data());
    envp.push_back(nullptr);

    const pid_t pid = ::fork();
    if (pid < 0) {
        error = "fork failed";
        return false;
    }
    if (pid == 0) {
        ::setpgid(0, 0);
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (::getppid() == 1)
            ::_exit(1);
#endif
        ::close(sv[0]);
        ::close(errp[0]);
        ::close(watchdog[1]);
        ::close(stderrp[0]);
        // Move the kept fds above 10 first so dup2(3)/dup2(4) cannot clobber
        // watchdog[0] or errp[1], and so a CLOEXEC fd that already is 3 or 4 still
        // gets a real dup2 (dup2 clears FD_CLOEXEC; skipping it left CLOEXEC set).
        int ipc     = move_fd_ge(sv[1], 11);
        int wd      = move_fd_ge(watchdog[0], 11);
        int err     = move_fd_ge(errp[1], 11);
        int stderrw = move_fd_ge(stderrp[1], 11);
        if (ipc < 0 || wd < 0 || err < 0 || stderrw < 0)
            ::_exit(127);
        if (::dup2(ipc, 3) < 0)
            ::_exit(127);
        if (ipc != 3)
            ::close(ipc);
        if (::dup2(wd, 4) < 0)
            ::_exit(127);
        if (wd != 4)
            ::close(wd);
        if (::dup2(stderrw, STDERR_FILENO) < 0)
            ::_exit(127);
        if (stderrw != STDERR_FILENO)
            ::close(stderrw);
        // M1: stdin and stdout are /dev/null, never the terminal EdgeSlicer was started from.
        {
            const int devnull = ::open("/dev/null", O_RDWR | O_CLOEXEC);
            if (devnull < 0 || ::dup2(devnull, STDIN_FILENO) < 0 || ::dup2(devnull, STDOUT_FILENO) < 0)
                ::_exit(127);
            if (devnull != STDIN_FILENO && devnull != STDOUT_FILENO)
                ::close(devnull);
            clear_cloexec(STDIN_FILENO);
            clear_cloexec(STDOUT_FILENO);
        }
        clear_cloexec(3);
        clear_cloexec(4);
        // Error pipe must stay CLOEXEC so execv closes it and the parent's
        // poll(errp[0]) sees EOF instead of waiting the full 3 s.
        set_cloexec(err);
        errp[1]          = err;
        const int ipc_fd = 3;
        const int wd_fd  = 4;
        const int keep[] = {ipc_fd, wd_fd, errp[1]};
        for (int fd = 3; fd < maxfd; ++fd) {
            bool keep_fd = false;
            for (int k : keep) {
                if (fd == k)
                    keep_fd = true;
            }
            if (!keep_fd)
                ::close(fd);
        }
        ::execve(helper_str.c_str(), argv, envp.data());
        const int e = errno;
        (void) !::write(errp[1], &e, sizeof(e));
        ::_exit(127);
    }

    // Race-proof the child's setpgid(0,0): the parent also assigns the group.
    ::setpgid(pid, pid);

    close_fd(sv[1]);
    close_fd(errp[1]);
    close_fd(watchdog[0]);
    close_fd(stderrp[1]);
    int    exec_err = 0;
    pollfd p{errp[0], POLLIN, 0};
    int    r;
    do {
        r = ::poll(&p, 1, 3000);
    } while (r < 0 && errno == EINTR);
    ssize_t n = 0;
    if (r > 0) {
        do {
            n = ::read(errp[0], &exec_err, sizeof(exec_err));
        } while (n < 0 && errno == EINTR);
    }
    close_fd(errp[0]);
    if (n == static_cast<ssize_t>(sizeof(exec_err))) {
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        error = "edge-plugin-host exec failed";
        return false;
    }

    set_nosigpipe(sv[0]);
    out.channel           = Channel::from_posix_fd(sv[0]);
    out.pid               = static_cast<std::int64_t>(pid);
    out.watchdog_write_fd = watchdog[1];
    out.last_wait_status  = 0;
    out.wait_reaped       = false;
    out.stderr_read_fd    = stderrp[0];
    if (out.stderr_read_fd >= 0) {
        const int fl = ::fcntl(out.stderr_read_fd, F_GETFL);
        if (fl >= 0)
            ::fcntl(out.stderr_read_fd, F_SETFL, fl | O_NONBLOCK);
    }
    sv[0]       = -1;
    watchdog[1] = -1;
    stderrp[0]  = -1;
    return true;
}

} // namespace

bool spawn_host(SpawnedHost& out, std::string& error) { return spawn_host(out, SandboxSpec{}, error); }

bool spawn_host(SpawnedHost& out, const SandboxSpec& spec, std::string& error)
{
    close_host(out);
    const boost::filesystem::path helper = helper_path();
    if (!helper_exists()) {
        error = "edge-plugin-host not found at " + helper.string();
        return false;
    }
#ifdef __linux__
    if (sandbox_env_bwrap_requested() && running_inside_flatpak()) {
        // Nested bwrap is never used; Landlock+seccomp inside Flatpak is the path.
    }
#endif

    SandboxSpec granted = spec;
    prepare_spawn_spec(out, granted);

    int sv[2] = {-1, -1};
    if (socketpair_cloexec(sv) != 0) {
        error = "socketpair failed";
        return false;
    }
    set_nosigpipe(sv[0]);
    set_nosigpipe(sv[1]);

    int watchdog[2] = {-1, -1};
    if (pipe_cloexec(watchdog) != 0) {
        ::close(sv[0]);
        ::close(sv[1]);
        error = "watchdog pipe failed";
        return false;
    }

    int errp[2] = {-1, -1};
    if (pipe_cloexec(errp) != 0) {
        ::close(sv[0]);
        ::close(sv[1]);
        ::close(watchdog[0]);
        ::close(watchdog[1]);
        error = "error pipe failed";
        return false;
    }

    int stderrp[2] = {-1, -1};
    if (pipe_cloexec(stderrp) != 0) {
        ::close(sv[0]);
        ::close(sv[1]);
        ::close(watchdog[0]);
        ::close(watchdog[1]);
        ::close(errp[0]);
        ::close(errp[1]);
        error = "stderr pipe failed";
        return false;
    }

    long maxfd = ::sysconf(_SC_OPEN_MAX);
    if (maxfd < 0 || maxfd > 4096)
        maxfd = 4096;

    if (!spawn_host_fork(out, helper, sv, watchdog, errp, stderrp, maxfd, spec.unconfined, out.host_log_path, error)) {
        close_fd(sv[0]);
        close_fd(sv[1]);
        close_fd(watchdog[0]);
        close_fd(watchdog[1]);
        close_fd(errp[0]);
        close_fd(errp[1]);
        close_fd(stderrp[0]);
        close_fd(stderrp[1]);
        return false;
    }
    // The child skips Landlock/seccomp for an unconfined spec (it reads the flag from the hello).
    out.unconfined = spec.unconfined;
    return true;
}

void kill_host(SpawnedHost& host) { kill_host_pid(host.pid); }

void kill_host_pid(std::int64_t pid)
{
    if (pid <= 0)
        return;
    const pid_t p = static_cast<pid_t>(pid);
    ::kill(-p, SIGKILL);
    ::kill(p, SIGKILL);
}

HostStopHandle host_stop_handle(const SpawnedHost& host)
{
    HostStopHandle handle;
    handle.pid = host.pid > 0 ? host.pid : 0;
    return handle;
}

bool stop_host_tree(const HostStopHandle& handle)
{
    if (handle.pid <= 0)
        return false;
    kill_host_pid(handle.pid);
    return true;
}

void release_host_stop_handle(HostStopHandle& handle) { handle.pid = 0; }

void close_host(SpawnedHost& host)
{
    host.channel.close();
    close_watchdog(host);
    if (host.pid > 0) {
        int   status = 0;
        pid_t w      = 0;
        for (int i = 0; i < 50; ++i) {
            w = ::waitpid(static_cast<pid_t>(host.pid), &status, WNOHANG);
            if (w != 0)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (w == 0) {
            ::kill(static_cast<pid_t>(host.pid), SIGKILL);
            do {
                w = ::waitpid(static_cast<pid_t>(host.pid), &status, 0);
            } while (w < 0 && errno == EINTR);
        }
        if (w > 0) {
            host.last_wait_status = status;
            host.wait_reaped      = true;
        }
        host.pid = 0;
    }
    close_fd(host.stderr_read_fd);
    host.unconfined = false;
}

// The sandbox is applied inside the child here; the parent holds no grant session.
void close_host_keep_grants(SpawnedHost& host) { close_host(host); }

#endif

std::string drain_host_stderr(SpawnedHost& host)
{
#ifdef _WIN32
    (void) host;
    return {};
#else
    if (host.stderr_read_fd < 0)
        return {};
    std::string out;
    char        buf[1024];
    for (;;) {
        const ssize_t n = ::read(host.stderr_read_fd, buf, sizeof(buf));
        if (n > 0) {
            out.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        break;
    }
    return out;
#endif
}

std::string host_exit_summary(const SpawnedHost& host)
{
    if (!host.wait_reaped)
        return "not reaped";
#ifdef _WIN32
    std::string       msg  = "exit-code " + std::to_string(host.last_wait_status);
    const std::string name = host_exit_code_name(host.last_wait_status);
    if (!name.empty())
        msg += " (" + name + ")";
    return msg;
#else
    if (WIFEXITED(host.last_wait_status)) {
        const int         code = WEXITSTATUS(host.last_wait_status);
        std::string       msg  = "exited " + std::to_string(code);
        const std::string name = host_exit_code_name(code);
        if (!name.empty())
            msg += " (" + name + ")";
        return msg;
    }
    if (WIFSIGNALED(host.last_wait_status))
        return "signal " + std::to_string(WTERMSIG(host.last_wait_status));
    return "wait-status " + std::to_string(host.last_wait_status);
#endif
}

void enrich_host_error(SpawnedHost& host, std::string& error)
{
#ifdef _WIN32
    if (host.process != nullptr) {
        ::WaitForSingleObject(static_cast<HANDLE>(host.process), 2000);
        DWORD code = 0;
        if (::GetExitCodeProcess(static_cast<HANDLE>(host.process), &code) && code != STILL_ACTIVE) {
            host.last_wait_status = static_cast<int>(code);
            host.wait_reaped      = true;
        }
    }
#else
    if (host.pid > 0 && !host.wait_reaped) {
        int   status = 0;
        pid_t w      = 0;
        for (int i = 0; i < 50; ++i) {
            w = ::waitpid(static_cast<pid_t>(host.pid), &status, WNOHANG);
            if (w != 0)
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (w > 0) {
            host.last_wait_status = status;
            host.wait_reaped      = true;
        }
    }
#endif
    std::string extra;
    extra += host_exit_summary(host);
    const std::string captured = drain_host_stderr(host);
    if (!captured.empty())
        extra += " stderr=" + captured;
    const std::string tail = read_host_log_tail(host.host_log_path, 40);
    if (!tail.empty()) {
        if (!extra.empty())
            extra += " ";
        extra += tail;
    } else if (!host.host_log_path.empty())
        extra += " host-log=" + host.host_log_path + " (empty or unreadable)";
    if (!extra.empty()) {
        if (error.empty())
            error = extra;
        else
            error += " (" + extra + ")";
    }
}

std::uint64_t host_job_memory_limit_bytes(bool unconfined)
{
    constexpr std::uint64_t k_gib = 1024ull * 1024ull * 1024ull;
    return unconfined ? 4 * k_gib : k_gib;
}

const char* host_confinement_name(HostConfinement confinement)
{
    switch (confinement) {
    case HostConfinement::Confined: return "confined";
    case HostConfinement::Unconfined: return "unconfined";
    default: return "unknown";
    }
}

HostConfinement observe_host_confinement(const SpawnedHost& host)
{
#ifdef _WIN32
    HANDLE token = nullptr;
    if (host.process == nullptr || !::OpenProcessToken(static_cast<HANDLE>(host.process), TOKEN_QUERY, &token))
        return HostConfinement::Unknown;
    DWORD      is_app = 0;
    DWORD      len    = 0;
    const BOOL ok     = ::GetTokenInformation(token, TokenIsAppContainer, &is_app, sizeof(is_app), &len);
    ::CloseHandle(token);
    if (!ok)
        return HostConfinement::Unknown;
    return is_app != 0 ? HostConfinement::Confined : HostConfinement::Unconfined;
#elif defined(__linux__)
    if (host.pid <= 0)
        return HostConfinement::Unknown;
    boost::nowide::ifstream in("/proc/" + std::to_string(host.pid) + "/status");
    if (!in)
        return HostConfinement::Unknown;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.find("\nSeccomp:") == std::string::npos && text.rfind("Seccomp:", 0) != 0)
        return HostConfinement::Unknown;
    return proc_status_shows_seccomp_filter(text) ? HostConfinement::Confined : HostConfinement::Unconfined;
#else
    (void) host;
    return HostConfinement::Unknown;
#endif
}

bool host_exceeded_job_memory_limit(const SpawnedHost& host)
{
#ifdef _WIN32
    DWORD code = STILL_ACTIVE;
    if (host.wait_reaped)
        code = static_cast<DWORD>(host.last_wait_status);
    else if (host.process != nullptr) {
        if (!::GetExitCodeProcess(static_cast<HANDLE>(host.process), &code))
            return false;
    } else
        return false;
    if (code == STILL_ACTIVE)
        return false;
    return code == k_status_no_memory || code == k_status_quota_exceeded || code == k_status_commit_limit ||
           code == k_error_not_enough_quota || code == k_error_commitment_limit;
#else
    (void) host;
    return false;
#endif
}

} // namespace Slic3r::plugin_ipc
