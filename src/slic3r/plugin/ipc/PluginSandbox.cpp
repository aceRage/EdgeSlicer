#include "PluginSandbox.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AsciiCtype.hpp"
#include "PluginSandboxPriv.hpp"
#include "PluginHostProcess.hpp"
#include "PluginIpcProtocol.hpp"
#include "PluginLocalhostRelay.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/I18N.hpp>
#include <slic3r/GUI/MsgDialog.hpp>
#include <slic3r/GUI/format.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginPrivatePackages.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <cctype>
#include <atomic>
#include <chrono>
#include <future>
#include <map>
#include <mutex>
#include <sstream>

#include <wx/app.h>
#include <wx/thread.h>

namespace Slic3r::plugin_ipc {
namespace {

std::mutex               g_prompt_mutex;
SandboxUnavailablePrompt g_prompt_for_testing;
std::atomic<bool>        g_abort_sandbox_prompt{false};
GUI::MessageDialog*      g_sandbox_dialog = nullptr;
LanConsentPrompt         g_lan_prompt_for_testing;
LanConsentPrompt         g_localhost_prompt_for_testing;

std::string unsandboxed_bind_hash(const std::string& plugin_key)
{
    if (plugin_key.empty())
        return {};
    boost::filesystem::path root;
    PluginDescriptor        descriptor;
    if (PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor)) {
        root = descriptor.plugin_root.empty() ? boost::filesystem::path(descriptor.entry_path) :
                                                boost::filesystem::path(descriptor.plugin_root);
        boost::system::error_code ec;
        const auto                st = boost::filesystem::status(root, ec);
        if (!ec && boost::filesystem::is_regular_file(st))
            root = root.parent_path();
    } else if (!Slic3r::data_dir().empty()) {
        root = boost::filesystem::path(Slic3r::data_dir()) / "orca_plugins" / plugin_key;
    }
    if (root.empty())
        return {};
    std::string hash_error;
    return plugin_trust::sha256_plugin_tree(root, hash_error);
}

bool is_tree_wildcard(const std::string& path)
{
    // Audit's tree_grant_root accepts "*" as the final component with either separator.
    // A Windows-native "<dir>\*" must be the same OS tree grant as "<dir>/*".
    return path.size() >= 2 && path.back() == '*' && (path[path.size() - 2] == '/' || path[path.size() - 2] == '\\');
}

std::string strip_tree_wildcard(std::string path)
{
    if (is_tree_wildcard(path))
        path.resize(path.size() - 2);
    while (path.size() > 1 && (path.back() == '/' || path.back() == '\\'))
        path.pop_back();
    return path;
}

void add_unique_path(std::vector<SandboxPath>& paths,
                     std::string               path,
                     bool                      write,
                     bool                      low_label       = false,
                     bool                      fail_closed_low = false,
                     bool                      own_storage     = false)
{
    path = strip_tree_wildcard(std::move(path));
    if (path.empty())
        return;
    for (SandboxPath& existing : paths) {
        if (existing.path == path) {
            existing.write           = existing.write || write;
            existing.low_label       = existing.low_label || low_label;
            existing.fail_closed_low = existing.fail_closed_low || fail_closed_low;
            existing.own_storage     = existing.own_storage || own_storage;
            return;
        }
    }
    paths.push_back(SandboxPath{std::move(path), write, low_label, fail_closed_low, own_storage});
}

bool path_exists(const std::string& path)
{
    if (path.empty())
        return false;
    boost::system::error_code ec;
    return boost::filesystem::exists(path, ec) && !ec;
}

bool path_is_regular_file(const std::string& path)
{
    if (path.empty())
        return false;
    boost::system::error_code ec;
    return boost::filesystem::is_regular_file(path, ec) && !ec;
}

// Create an owned directory so a later ACL/Landlock grant has something to attach to.
// Returns false (and logs) when the path cannot be created; the caller then skips the grant.
bool ensure_grant_directory(const std::string& path)
{
    if (path.empty())
        return false;
    boost::system::error_code ec;
    if (boost::filesystem::is_directory(path, ec) && !ec)
        return true;
    ec.clear();
    boost::filesystem::create_directories(path, ec);
    if (ec) {
        BOOST_LOG_TRIVIAL(warning) << "Failed to create sandbox grant directory " << path << ": " << ec.message();
        return false;
    }
    return true;
}

bool env_truthy(const char* name)
{
    if (!helper_env_overrides_allowed())
        return false;
    const char* v = boost::nowide::getenv(name);
    return v != nullptr && v[0] != '\0' && v[0] != '0';
}

} // namespace

nlohmann::json sandbox_spec_to_json(const SandboxSpec& spec)
{
    nlohmann::json extra = nlohmann::json::array();
    for (const SandboxPath& p : spec.extra_paths)
        extra.push_back({{"path", p.path},
                         {"write", p.write},
                         {"low_label", p.low_label},
                         {"fail_closed_low", p.fail_closed_low},
                         {"own_storage", p.own_storage}});
    return {
        {"plugin_key", spec.plugin_key},       {"python_home", spec.python_home}, {"plugin_root", spec.plugin_root},
        {"write_root", spec.write_root},       {"data_dir", spec.data_dir},       {"extra_paths", std::move(extra)},
        {"allow_network", spec.allow_network}, {"allow_exec", spec.allow_exec},   {"dev_seatbelt_probe", spec.dev_seatbelt_probe},
        {"allow_lan", spec.allow_lan},
        {"allow_localhost", spec.allow_localhost},
        {"relay_hosts", spec.relay_hosts},
        {"unconfined", spec.unconfined},
        {"private_packages", spec.unconfined ? spec.private_packages : std::string()},
        {"user_home", spec.user_home},
        {"user_folders", spec.user_folders},
    };
}

bool sandbox_spec_from_json(const nlohmann::json& json, SandboxSpec& spec, std::string& error)
{
    spec = {};
    if (!json.is_object()) {
        error = "sandbox spec is not an object";
        return false;
    }
    spec.plugin_key         = json.value("plugin_key", std::string());
    spec.python_home        = json.value("python_home", std::string());
    spec.plugin_root        = json.value("plugin_root", std::string());
    spec.write_root         = json.value("write_root", std::string());
    spec.data_dir           = json.value("data_dir", std::string());
    spec.allow_network      = json.value("allow_network", false);
    spec.allow_exec         = json.value("allow_exec", false);
    spec.allow_lan          = json.value("allow_lan", false);
    spec.allow_localhost    = json.value("allow_localhost", false);
    if (json.contains("relay_hosts") && json["relay_hosts"].is_array()) {
        for (const auto& item : json["relay_hosts"])
            if (item.is_string() && item.get_ref<const std::string&>().size() < 64 && spec.relay_hosts.size() < 64)
                spec.relay_hosts.push_back(item.get<std::string>());
    }
    spec.dev_seatbelt_probe = json.value("dev_seatbelt_probe", false);
    // Parent -> child only (the hello). A wrongly typed field is "sandboxed".
    {
        const auto it   = json.find("unconfined");
        spec.unconfined = it != json.end() && it->is_boolean() && it->get<bool>();
        const auto own = json.find("private_packages");
        if (spec.unconfined && own != json.end() && own->is_string())
            spec.private_packages = own->get<std::string>();
    }
    if (const auto home = json.find("user_home"); home != json.end() && home->is_string())
        spec.user_home = home->get<std::string>();
    if (const auto folders = json.find("user_folders"); folders != json.end() && folders->is_array())
        for (const auto& item : *folders)
            if (item.is_string())
                spec.user_folders.push_back(item.get<std::string>());
    if (json.contains("extra_paths") && json["extra_paths"].is_array()) {
        for (const auto& item : json["extra_paths"]) {
            if (!item.is_object() || !item.contains("path") || !item["path"].is_string())
                continue;
            add_unique_path(spec.extra_paths, item["path"].get<std::string>(), item.value("write", false), item.value("low_label", false),
                            item.value("fail_closed_low", false), item.value("own_storage", false));
        }
    }
    return true;
}

nlohmann::json sandbox_report_to_json(const SandboxReport& report)
{
    return {
        {"applied", report.applied}, {"kind", report.kind}, {"detail", report.detail},     {"landlock_abi", report.landlock_abi},
        {"network", report.network}, {"exec", report.exec}, {"degraded", report.degraded},
    };
}

SandboxReport sandbox_report_from_json(const nlohmann::json& json)
{
    SandboxReport report;
    if (!json.is_object())
        return report;
    // H2: a wrongly typed field (the helper wrote it) means "not applied", never an exception.
    try {
    report.applied      = json.value("applied", false);
    report.kind         = json.value("kind", std::string(k_sandbox_kind_none));
    report.detail       = json.value("detail", std::string());
    report.landlock_abi = json.value("landlock_abi", 0);
    report.network      = json.value("network", false);
    report.exec         = json.value("exec", false);
    report.degraded     = json.value("degraded", false);
    } catch (const std::exception&) {
        report        = SandboxReport{};
        report.detail = "malformed sandbox report from the plugin host";
        return report;
    }
    if (!report.applied)
        report.kind = k_sandbox_kind_none;
    return report;
}

bool sandbox_specs_equal(const SandboxSpec& a, const SandboxSpec& b)
{
    if (a.plugin_key != b.plugin_key || a.python_home != b.python_home || a.plugin_root != b.plugin_root || a.write_root != b.write_root ||
        a.data_dir != b.data_dir || a.allow_network != b.allow_network || a.allow_lan != b.allow_lan ||
        a.allow_localhost != b.allow_localhost || a.allow_exec != b.allow_exec || a.unconfined != b.unconfined ||
        a.private_packages != b.private_packages ||
        a.dev_seatbelt_probe != b.dev_seatbelt_probe || a.shared_runtime_paths != b.shared_runtime_paths ||
        a.shared_runtime_withdrawn != b.shared_runtime_withdrawn)
        return false;
    if (a.extra_paths.size() != b.extra_paths.size())
        return false;
    for (size_t i = 0; i < a.extra_paths.size(); ++i) {
        if (a.extra_paths[i].path != b.extra_paths[i].path || a.extra_paths[i].write != b.extra_paths[i].write ||
            a.extra_paths[i].low_label != b.extra_paths[i].low_label ||
            a.extra_paths[i].fail_closed_low != b.extra_paths[i].fail_closed_low || a.extra_paths[i].own_storage != b.extra_paths[i].own_storage)
            return false;
    }
    return true;
}

namespace {

// Host part of a URL, host, host:port or [v6]:port, lowercased, without brackets. Empty if none.
std::string network_target_host(const std::string& target)
{
    std::string rest = target;
    const auto  scheme = rest.find("://");
    if (scheme != std::string::npos)
        rest = rest.substr(scheme + 3);
    rest = rest.substr(0, rest.find_first_of("/?#"));
    const auto at = rest.rfind('@');
    if (at != std::string::npos)
        rest = rest.substr(at + 1);
    std::string host;
    if (!rest.empty() && rest.front() == '[') {
        const auto close = rest.find(']');
        if (close == std::string::npos)
            return {};
        host = rest.substr(1, close - 1);
    } else if (std::count(rest.begin(), rest.end(), ':') > 1) {
        host = rest; // bare IPv6 without a port
    } else {
        host = rest.substr(0, rest.find(':'));
    }
    std::transform(host.begin(), host.end(), host.begin(), [](unsigned char c) { return char(Slic3r::ascii_tolower(c)); });
    while (!host.empty() && host.back() == '.')
        host.pop_back();
    return host;
}

bool parse_ipv4(const std::string& host, unsigned (&octets)[4])
{
    int  part = 0;
    long value = -1;
    for (size_t i = 0; i <= host.size(); ++i) {
        const char c = i < host.size() ? host[i] : '.';
        if (c == '.') {
            if (value < 0 || value > 255 || part > 3)
                return false;
            octets[part++] = unsigned(value);
            value          = -1;
        } else if (c >= '0' && c <= '9') {
            value = (value < 0 ? 0 : value * 10) + (c - '0');
            if (value > 255)
                return false;
        } else {
            return false;
        }
    }
    return part == 4;
}

bool lan_host_ends_with(const std::string& s, const std::string& suffix)
{
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

} // namespace

NetworkTargetKind sandbox_network_target_kind(const std::string& target)
{
    const std::string host = network_target_host(target);
    if (host.empty())
        return NetworkTargetKind::Invalid;
    if (host == "localhost" || lan_host_ends_with(host, ".localhost"))
        return NetworkTargetKind::Loopback;
    unsigned v4[4];
    if (parse_ipv4(host, v4)) {
        if (v4[0] == 127)
            return NetworkTargetKind::Loopback;
        if (v4[0] == 10 || (v4[0] == 172 && v4[1] >= 16 && v4[1] <= 31) || (v4[0] == 192 && v4[1] == 168) ||
            (v4[0] == 169 && v4[1] == 254) || (v4[0] == 100 && v4[1] >= 64 && v4[1] <= 127))
            return NetworkTargetKind::Lan;
        if (v4[0] == 0)
            return NetworkTargetKind::Invalid;
        return NetworkTargetKind::Internet;
    }
    if (host.find(':') != std::string::npos) { // IPv6 literal
        if (host == "::1")
            return NetworkTargetKind::Loopback;
        if (host.rfind("fc", 0) == 0 || host.rfind("fd", 0) == 0 || host.rfind("fe8", 0) == 0 || host.rfind("fe9", 0) == 0 ||
            host.rfind("fea", 0) == 0 || host.rfind("feb", 0) == 0)
            return NetworkTargetKind::Lan;
        return NetworkTargetKind::Internet;
    }
    if (host.find('.') == std::string::npos)
        return NetworkTargetKind::Lan; // single-label name: only a local resolver knows it
    for (const char* suffix : {".local", ".lan", ".home", ".home.arpa", ".internal", ".localdomain"})
        if (lan_host_ends_with(host, suffix))
            return NetworkTargetKind::Lan;
    return NetworkTargetKind::Internet;
}

bool permissions_want_lan(const PluginPermissions& permissions)
{
    for (const auto* bucket : {&permissions.network_http, &permissions.network_socket})
        for (const std::string& target : *bucket)
            if (sandbox_network_target_kind(target) == NetworkTargetKind::Lan && !relay_is_this_computer(target))
                return true;
    return false;
}

bool permissions_want_localhost(const PluginPermissions& permissions)
{
    // Only grants with a port can be relayed, so only they are worth the question.
    return !relay_localhost_grant_targets(permissions).empty();
}

std::vector<std::string> sandbox_network_capability_names(const SandboxSpec& spec)
{
    std::vector<std::string> names;
    if (spec.allow_network)
        names.emplace_back("internetClient");
    if (spec.allow_lan)
        names.emplace_back("privateNetworkClientServer");
    return names;
}

bool running_inside_flatpak()
{
    if (boost::nowide::getenv("FLATPAK_ID") != nullptr)
        return true;
    boost::system::error_code ec;
    return boost::filesystem::exists("/.flatpak-info", ec);
}

SandboxProbe probe_os_sandbox()
{
    SandboxProbe probe;
#if defined(_WIN32)
    probe.os_name = "windows";
    probe_win_sandbox(probe);
#elif defined(__APPLE__)
    probe.os_name = "macos";
    probe_mac_sandbox(probe);
#else
    probe.os_name        = "linux";
    probe.inside_flatpak = running_inside_flatpak();
    probe_linux_sandbox(probe);
#endif
    if (sandbox_env_force_unavailable()) {
        probe.available = false;
        probe.reason    = "EDGE_PLUGIN_SANDBOX_FORCE_UNAVAILABLE is set (test only)";
    }
    return probe;
}

bool os_sandbox_available() { return probe_os_sandbox().available; }

std::string expected_sandbox_kind()
{
#if defined(_WIN32)
    return k_sandbox_kind_appcontainer;
#elif defined(__APPLE__)
    return k_sandbox_kind_app_sandbox;
#else
    return k_sandbox_kind_landlock_seccomp;
#endif
}

std::string host_child_log_dir(const SandboxSpec& spec)
{
    if (!spec.write_root.empty())
        return spec.write_root;
    if (!Slic3r::data_dir().empty())
        return (boost::filesystem::path(Slic3r::data_dir()) / "plugin_host").string();
    return {};
}

std::string host_child_log_path(const SandboxSpec& spec)
{
    const std::string dir = host_child_log_dir(spec);
    if (dir.empty())
        return {};
    return (boost::filesystem::path(dir) / "edge-plugin-host.log").string();
}

bool sandbox_internet_at_start(const PluginPermissions& permissions)
{
#ifdef _WIN32
    // Owner hand test 2026-12-02 (3D Model Search): an AppContainer's capabilities are fixed when
    // the helper starts, so a network Allow given while the plugin runs reached it only after a
    // restart ("close its window and run it again"). Every helper now starts with internetClient
    // and the audit hook asks per host, so an Allow works at once. Local network
    // (privateNetworkClientServer, only on the LAN Allow) and loopback (never granted) stay
    // blocked by the OS as before.
    (void) permissions;
    return true;
#else
    // Linux seccomp / macOS: network is all or nothing at the OS level, local network included, so
    // it stays off until the plugin holds a network grant (a new grant applies on the next start).
    return !permissions.network_http.empty() || !permissions.network_socket.empty() || permissions.network_public_https;
#endif
}

namespace {
// Owner 2026-12-03 (option A): the secret-store narrowing costs about 40 path comparisons per grant
// (weakly_canonical / equivalent / symlink checks), seconds per job on Windows, and ran for every
// page message, script run and lifecycle batch. Its result is cached per plugin, keyed on every
// input of the spec (plugin, version, entry and folder times, roots, data_dir, python home, every
// grant with its flags, the network/exec flags, the secret store list) plus a generation that
// trust.json saves and plugin install / update / remove / permission changes bump. No time limit;
// never shared between plugins. A cached narrowing only ever holds entries that were checked.
struct NarrowCacheEntry
{
    std::string              key;
    std::vector<SandboxPath> extra_paths;
    std::string              plugin_root;
    std::string              write_root;
};
std::mutex                              g_narrow_mutex;
std::map<std::string, NarrowCacheEntry> g_narrow_cache; // plugin_key -> its one entry
std::atomic<std::uint64_t>              g_narrow_generation{1};
std::atomic<bool>                       g_narrow_cache_enabled{true};
std::atomic<std::uint64_t>              g_narrow_hits{0};
std::atomic<std::uint64_t>              g_narrow_misses{0};

std::string mtime_text(const std::string& path)
{
    if (path.empty())
        return "-";
    boost::system::error_code ec;
    const std::time_t         t = boost::filesystem::last_write_time(path, ec);
    return ec ? std::string("?") : std::to_string(static_cast<long long>(t));
}

std::string narrow_cache_key(const SandboxSpec& spec, const PluginDescriptor& descriptor)
{
    std::ostringstream k;
    k << g_narrow_generation.load(std::memory_order_acquire) << '\n'
      << spec.plugin_key << '\n'
      << descriptor.version << '\n'
      << descriptor.entry_path << '|' << mtime_text(descriptor.entry_path) << '\n'
      << spec.plugin_root << '|' << mtime_text(spec.plugin_root) << '\n'
      << spec.write_root << '\n'
      << spec.data_dir << '\n'
      << spec.python_home << '\n'
      << spec.allow_network << spec.allow_lan << spec.lan_wanted << spec.allow_localhost << spec.localhost_wanted << spec.allow_exec
      << '\n';
    for (const SandboxPath& p : spec.extra_paths)
        k << p.path << '|' << p.write << p.low_label << p.fail_closed_low << p.own_storage << '\n';
    for (const boost::filesystem::path& secret : PluginAuditManager::secret_store_paths())
        k << "secret|" << secret.string() << '\n';
    return k.str();
}

void narrow_with_cache(SandboxSpec& spec, const PluginDescriptor& descriptor)
{
    const auto start = std::chrono::steady_clock::now();
    if (spec.plugin_key.empty() || !g_narrow_cache_enabled.load(std::memory_order_acquire)) {
        narrow_grants_around_secret_stores(spec);
        return;
    }
    const std::string key = narrow_cache_key(spec, descriptor);
    {
        std::lock_guard<std::mutex> lock(g_narrow_mutex);
        auto                        it = g_narrow_cache.find(spec.plugin_key);
        if (it != g_narrow_cache.end() && it->second.key == key) {
            spec.extra_paths = it->second.extra_paths;
            spec.plugin_root = it->second.plugin_root;
            spec.write_root  = it->second.write_root;
            g_narrow_hits.fetch_add(1, std::memory_order_relaxed);
            BOOST_LOG_TRIVIAL(info) << "plugin " << spec.plugin_key << ": sandbox spec cache hit ("
                                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
                                    << " ms)";
            return;
        }
    }
    narrow_grants_around_secret_stores(spec);
    {
        std::lock_guard<std::mutex> lock(g_narrow_mutex);
        g_narrow_cache[spec.plugin_key] = NarrowCacheEntry{key, spec.extra_paths, spec.plugin_root, spec.write_root};
    }
    g_narrow_misses.fetch_add(1, std::memory_order_relaxed);
    BOOST_LOG_TRIVIAL(info) << "plugin " << spec.plugin_key << ": sandbox spec cache miss, narrowed in "
                            << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()
                            << " ms";
}
} // namespace

void invalidate_sandbox_spec_cache()
{
    g_narrow_generation.fetch_add(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(g_narrow_mutex);
    g_narrow_cache.clear();
}

SandboxSpecCacheStats sandbox_spec_cache_stats()
{
    return {g_narrow_hits.load(std::memory_order_acquire), g_narrow_misses.load(std::memory_order_acquire)};
}

void set_sandbox_spec_cache_enabled_for_testing(bool enabled)
{
    g_narrow_cache_enabled.store(enabled, std::memory_order_release);
    invalidate_sandbox_spec_cache();
}

SandboxSpec make_sandbox_spec(const std::string& plugin_key, const std::string& write_root)
{
    PluginDescriptor  descriptor;
    PluginPermissions permissions;
    if (!plugin_key.empty()) {
        PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor);
        PluginInstallState state;
        if (PluginManager::instance().get_install_state(plugin_key, state))
            permissions = state.permissions;
    }
    return make_sandbox_spec(descriptor, permissions, write_root);
}

SandboxSpec make_sandbox_spec(const PluginDescriptor& descriptor, const PluginPermissions& permissions, const std::string& write_root)
{
    SandboxSpec spec;
    spec.plugin_key  = descriptor.plugin_key;
    spec.python_home = PythonInterpreter::bundled_python_home();
    spec.plugin_root = descriptor.plugin_root.empty() ? descriptor.entry_path : descriptor.plugin_root;
    if (!spec.plugin_root.empty()) {
        boost::system::error_code ec;
        const auto                st = boost::filesystem::status(spec.plugin_root, ec);
        if (!ec && boost::filesystem::is_regular_file(st))
            spec.plugin_root = boost::filesystem::path(spec.plugin_root).parent_path().string();
    }
    spec.write_root         = strip_tree_wildcard(write_root);
    spec.data_dir           = Slic3r::data_dir();
    spec.allow_network      = sandbox_internet_at_start(permissions);
    spec.allow_exec         = !permissions.process.empty();
    spec.dev_seatbelt_probe = sandbox_env_seatbelt_probe();
    // Local network: only on the user's stored Allow for this plugin version (default deny). The
    // first-use question is asked by the plugin host client before it spawns (lan_wanted).
    spec.plugin_version = descriptor.version;
    spec.lan_wanted     = permissions_want_lan(permissions);
    spec.allow_lan      = !descriptor.plugin_key.empty() &&
                     plugin_trust::lan_access(descriptor.plugin_key, descriptor.version) == plugin_trust::LanAccess::Allowed;
    // Localhost (owner 2026-12-01, option 2): Windows blocks loopback for the helper whatever its
    // capabilities, so EdgeSlicer relays HTTP to granted services on this computer. The helper
    // only gets the flag (it installs the Python shim) and this PC's addresses; every request is
    // checked again on the EdgeSlicer side (PluginLocalhostRelay.cpp).
    spec.localhost_wanted = permissions_want_localhost(permissions);
    spec.allow_localhost  = !descriptor.plugin_key.empty() &&
                           plugin_trust::localhost_access(descriptor.plugin_key, descriptor.version) == plugin_trust::LanAccess::Allowed;
    if (spec.allow_localhost)
        spec.relay_hosts = relay_this_computer_addresses();

    // write_root is an owned scratch folder (tests, post-process staging). Create it so
    // Windows SetNamedSecurityInfoW has a real object; Linux add_req still needs the path.
    if (!spec.write_root.empty())
        ensure_grant_directory(spec.write_root);

    // Helper crash log. AppContainer must be able to create this file during CPython init.
    const std::string log_dir = host_child_log_dir(spec);
    if (ensure_grant_directory(log_dir))
        add_unique_path(spec.extra_paths, log_dir, true, true);

    const boost::filesystem::path helper_dir = helper_path().parent_path();
    if (path_exists(helper_dir.string()))
        add_unique_path(spec.extra_paths, helper_dir.string(), false);

    // {data_dir}/python/packages/{abi}. Interpreter init creates this under the data_dir
    // that was current at initialize(); a later ScopedDataDir / first-run user tree does
    // not have it. Create it here so pip installs inside the sandbox can still write, and
    // so Windows AppContainer ACL grants do not abort the spawn on a missing path.
    const std::string packages = PythonInterpreter::shared_packages_dir();
    if (ensure_grant_directory(packages))
        add_unique_path(spec.extra_paths, packages, false);

    const std::string resources = Slic3r::resources_dir();
    if (path_exists(resources))
        add_unique_path(spec.extra_paths, resources, false);

#ifdef _WIN32
    // The certificates SSL_CERT_FILE names (PluginHostProcess.cpp, helper_ca_bundle_path).
    const std::string ca_dir = PythonInterpreter::ca_dir();
    if (ensure_grant_directory(ca_dir))
        add_unique_path(spec.extra_paths, ca_dir, false);
#else
    const std::string ca_dir;
#endif

    // H5: trust.json is NOT granted. The helper checks the plugin tree against the hash Edge
    // verified (sent with every load), so it never needs the trust list.

    if (!descriptor.plugin_key.empty()) {
        try {
            add_unique_path(spec.extra_paths, PluginManager::instance().get_storage_dir(descriptor.plugin_key), true, true, false,
                            /*own_storage=*/true);
        } catch (...) {}
    }

    for (const std::string& path : permissions.fs_read) {
        if (is_tree_wildcard(path)) {
            const std::string stripped = strip_tree_wildcard(path);
            if (path_exists(stripped))
                add_unique_path(spec.extra_paths, stripped, false);
        } else if (path_is_regular_file(path)) {
            add_unique_path(spec.extra_paths, path, false);
        }
    }
    for (const std::string& path : permissions.fs_readwrite) {
        // Audit is the plugin-visible policy: exact path vs <dir>/*. OS matches that split so
        // a bare directory is not a tree grant. Tree roots get package-SID modify plus Low
        // (AppContainer cannot write up). A root whose permissions this user may not change is left
        // out of the grants (sandbox_ungranted_folders).
        // Edge work dirs (plugin_host, plugin_data, write_root) warn and continue instead.
        if (is_tree_wildcard(path)) {
            const std::string stripped = strip_tree_wildcard(path);
            if (ensure_grant_directory(stripped))
                add_unique_path(spec.extra_paths, stripped, true, true, true);
        } else if (path_is_regular_file(path)) {
            add_unique_path(spec.extra_paths, path, true, true, true);
        }
    }
    // Shared runtime trees (python, the helper folder, shared packages, resources): read-only for
    // every plugin. Only those the narrowing kept whole count; one it dropped or split is withdrawn.
    std::vector<std::string> shared_candidates;
    for (const std::string& path : {helper_dir.string(), packages, resources, ca_dir})
        if (!path.empty() && path_exists(path))
            shared_candidates.push_back(path);
    narrow_with_cache(spec, descriptor);
    if (!spec.python_home.empty() && !PluginAuditManager::grant_reaches_secret_store(spec.python_home))
        spec.shared_runtime_paths.push_back(spec.python_home);
    for (const std::string& path : shared_candidates) {
        const auto kept = std::find_if(spec.extra_paths.begin(), spec.extra_paths.end(),
                                       [&](const SandboxPath& p) { return p.path == path && !p.write; });
        if (kept != spec.extra_paths.end())
            spec.shared_runtime_paths.push_back(path);
        else
            spec.shared_runtime_withdrawn.push_back(path);
    }
    // Unsandboxed mode: the helper connects directly (no LAN / localhost questions, no relay) and
    // the OS does not limit its network. The folder lists stay for the log; nothing is granted.
    if (!descriptor.plugin_key.empty() && unconfined_effective(descriptor.plugin_key)) {
        spec.unconfined        = true;
        spec.unconfined_sha256 = unsandboxed_bind_hash(descriptor.plugin_key);
        spec.private_packages  = plugin_private::packages_dir(descriptor.plugin_key, spec.unconfined_sha256).string();
        spec.allow_network    = true;
        spec.allow_lan        = false;
        spec.lan_wanted       = false;
        spec.allow_localhost  = false;
        spec.localhost_wanted = false;
        spec.relay_hosts.clear();
    } else {
        const plugin_files::UserFolders user = plugin_files::user_folders();
        spec.user_home    = user.home;
        spec.user_folders = user.folders;
    }
    return spec;
}

void narrow_grants_around_secret_stores(SandboxSpec& spec)
{
    namespace fs = boost::filesystem;
    // A grant that is (or is inside) a secret store is dropped. A directory grant that contains
    // one (%USERPROFILE%/*, ~/.config/*, a portable install's folder that holds data_dir) is
    // replaced by grants on its direct entries that do not reach a secret store; an entry that
    // still contains one is dropped. Landlock cannot deny below a granted tree, and on Windows
    // an inherited allow would reach the secrets, so narrowing is the one rule for every OS.
    constexpr size_t         k_max_entries = 512;
    std::vector<SandboxPath> narrowed;
    for (const SandboxPath& grant : spec.extra_paths) {
        if (!PluginAuditManager::grant_reaches_secret_store(grant.path)) {
            narrowed.push_back(grant);
            continue;
        }
        if (PluginAuditManager::instance().is_secret_store_path(grant.path)) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: grant dropped, it is an EdgeSlicer secret store: " << grant.path;
            continue;
        }
        boost::system::error_code ec;
        if (!fs::is_directory(grant.path, ec)) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: grant dropped, it reaches an EdgeSlicer secret store: " << grant.path;
            continue;
        }
        std::vector<SandboxPath> children;
        bool                     too_many = false;
        for (fs::directory_iterator it(grant.path, ec), end; !ec && it != end; it.increment(ec)) {
            if (children.size() >= k_max_entries) {
                too_many = true;
                break;
            }
            const std::string child = it->path().string();
            if (PluginAuditManager::grant_reaches_secret_store(child)) {
                BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: left out of a grant, it reaches an EdgeSlicer secret store: " << child;
                continue;
            }
            SandboxPath narrowed_child = grant;
            narrowed_child.path        = child;
            children.push_back(std::move(narrowed_child));
        }
        if (ec || too_many) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: grant dropped, it reaches an EdgeSlicer secret store and cannot be narrowed: "
                                       << grant.path;
            continue;
        }
        BOOST_LOG_TRIVIAL(info) << "Plugin sandbox: grant narrowed around EdgeSlicer secret stores: " << grant.path << " -> "
                                << children.size() << " entries";
        for (SandboxPath& c : children)
            add_unique_path(narrowed, c.path, c.write, c.low_label, c.fail_closed_low, c.own_storage);
    }
    // Other plugins: their data is out of reach, and code that they or EdgeSlicer import is never
    // writable, whatever folder the user granted.
    std::vector<SandboxPath> guarded;
    for (SandboxPath& grant : narrowed) {
        const auto reach = grant.own_storage ? PluginAuditManager::PluginFolderReach::Any :
                                               PluginAuditManager::plugin_folder_reach(grant.path, spec.plugin_key);
        if (reach == PluginAuditManager::PluginFolderReach::NoAccess) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: grant dropped, it is another plugin's data: " << grant.path;
            continue;
        }
        if (reach == PluginAuditManager::PluginFolderReach::NoWrite && grant.write) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: grant made read-only, plugins import code from there: " << grant.path;
            grant.write = grant.low_label = grant.fail_closed_low = false;
        }
        guarded.push_back(std::move(grant));
    }
    spec.extra_paths = std::move(guarded);
    for (std::string* root : {&spec.plugin_root, &spec.write_root})
        if (!root->empty() && PluginAuditManager::grant_reaches_secret_store(*root)) {
            BOOST_LOG_TRIVIAL(warning) << "Plugin sandbox: root dropped, it reaches an EdgeSlicer secret store: " << *root;
            root->clear();
        }
}

namespace {
// Component-wise "child lies strictly inside parent", after lexical normalisation; on Windows
// either slash and any letter case.
std::vector<std::string> path_components_for_compare(const std::string& path)
{
    std::vector<std::string> out;
    for (const auto& part : boost::filesystem::path(path).lexically_normal()) {
        std::string s = part.string();
        if (s.empty() || s == "." || s == "/" || s == "\\")
            continue;
#ifdef _WIN32
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(Slic3r::ascii_tolower(c)); });
#endif
        out.push_back(std::move(s));
    }
    return out;
}

bool path_strictly_inside(const std::string& child, const std::string& parent)
{
    const auto c = path_components_for_compare(child);
    const auto p = path_components_for_compare(parent);
    if (p.empty() || c.size() <= p.size())
        return false;
    return std::equal(p.begin(), p.end(), c.begin());
}
} // namespace

std::vector<std::string> nested_readonly_grants(const SandboxSpec& spec)
{
    std::vector<std::string> readonly;
    if (!spec.python_home.empty())
        readonly.push_back(spec.python_home);
    if (!spec.plugin_root.empty())
        readonly.push_back(spec.plugin_root);
    for (const SandboxPath& extra : spec.extra_paths)
        if (!extra.write && !extra.path.empty())
            readonly.push_back(extra.path);
    std::vector<std::string> outer;
    for (const std::string& path : readonly) {
        boost::system::error_code ec;
        if (boost::filesystem::is_directory(path, ec) && !ec)
            outer.push_back(path);
    }
    std::vector<std::string> nested;
    for (const std::string& path : readonly) {
        const bool inside = std::any_of(outer.begin(), outer.end(), [&](const std::string& root) { return path_strictly_inside(path, root); });
        if (inside && std::find(nested.begin(), nested.end(), path) == nested.end())
            nested.push_back(path);
    }
    return nested;
}

bool apply_os_sandbox(const SandboxSpec& spec, SandboxReport& report, std::string& error)
{
    report = {};
    if (sandbox_env_disable_requested()) {
        report.kind   = k_sandbox_kind_none;
        report.detail = "EDGE_PLUGIN_SANDBOX=0 (test only)";
        error         = report.detail;
        return false;
    }
    if (sandbox_env_force_unavailable()) {
        report.kind   = k_sandbox_kind_none;
        report.detail = "EDGE_PLUGIN_SANDBOX_FORCE_UNAVAILABLE (test only)";
        error         = report.detail;
        return false;
    }
#if defined(__linux__)
    return apply_linux_sandbox(spec, report, error);
#elif defined(_WIN32)
    return apply_win_child_sandbox(spec, report, error);
#elif defined(__APPLE__)
    return apply_mac_sandbox(spec, report, error);
#else
    error         = "no OS sandbox on this platform";
    report.kind   = k_sandbox_kind_none;
    report.detail = error;
    return false;
#endif
}

#ifndef _WIN32
std::vector<std::string> sandbox_ungranted_folders() { return {}; }
#endif

bool prepare_parent_sandbox(const SandboxSpec& spec, std::string& error, const std::string& running_profile)
{
#ifdef _WIN32
    if (in_child_process()) {
        error = "AppContainer parent sandbox is parent-only";
        return false;
    }
    if (sandbox_env_disable_requested() || sandbox_env_force_unavailable())
        return true;
    return prepare_win_appcontainer(spec, error, running_profile);
#else
    (void) spec;
    (void) error;
    (void) running_profile;
    return true;
#endif
}

bool hold_parent_sandbox_profile(std::string& profile, std::string& error)
{
#ifdef _WIN32
    return hold_win_appcontainer_profile(profile, error);
#else
    (void) profile;
    (void) error;
    return true;
#endif
}

void share_parent_sandbox_profile_hold(const std::string& profile, void* helper_process)
{
#ifdef _WIN32
    share_win_appcontainer_profile_hold(profile, helper_process);
#else
    (void) profile;
    (void) helper_process;
#endif
}

void release_parent_sandbox_profile(const std::string& profile)
{
#ifdef _WIN32
    release_win_appcontainer_profile(profile);
#else
    (void) profile;
#endif
}

void* parent_sandbox_security_capabilities()
{
#ifdef _WIN32
    return win_security_capabilities();
#else
    return nullptr;
#endif
}

void close_parent_sandbox()
{
#ifdef _WIN32
    if (in_child_process())
        return;
    close_win_appcontainer();
#endif
}

void sweep_stale_parent_sandbox_grants()
{
#ifdef _WIN32
    if (in_child_process())
        return;
    sweep_win_acl_journal();
#endif
}

void delete_parent_sandbox_profile(const std::string& plugin_key)
{
#ifdef _WIN32
    if (in_child_process())
        return;
    delete_win_appcontainer_profile(plugin_key);
#else
    (void) plugin_key;
#endif
}

void delete_test_created_parent_sandbox_profile(const std::string& plugin_key)
{
#ifdef _WIN32
    if (in_child_process())
        return;
    delete_win_test_created_appcontainer_profile(plugin_key);
#else
    (void) plugin_key;
#endif
}

void delete_all_test_created_parent_sandbox_profiles(bool keep_last)
{
#ifdef _WIN32
    if (in_child_process())
        return;
    delete_all_win_test_created_appcontainer_profiles(keep_last);
#else
    (void) keep_last;
#endif
}

#ifdef _WIN32
std::vector<std::string> parent_sandbox_known_roots()
{
    std::vector<std::string> roots;
    auto                     add = [&](std::string path) {
        if (path.empty())
            return;
        for (const std::string& existing : roots) {
            if (existing == path)
                return;
        }
        roots.push_back(std::move(path));
    };
    add(Slic3r::data_dir());
    add(Slic3r::resources_dir());
    add(PythonInterpreter::bundled_python_home());
    add(helper_path().parent_path().string());
    return roots;
}
#endif

#ifdef _WIN32
void* parent_sandbox_pipe_security_attributes() { return win_pipe_security_attributes(); }
#endif

bool sandbox_env_disable_requested()
{
    if (!helper_env_overrides_allowed())
        return false;
    const char* v = boost::nowide::getenv(k_env_sandbox_disable);
    return v != nullptr && v[0] == '0';
}

bool sandbox_env_force_unavailable() { return env_truthy(k_env_sandbox_force_unavailable); }

bool sandbox_env_seatbelt_probe() { return env_truthy(k_env_sandbox_seatbelt_probe); }

bool sandbox_env_bwrap_requested()
{
    if (running_inside_flatpak())
        return false;
    return env_truthy(k_env_sandbox_bwrap);
}

void set_sandbox_unavailable_prompt_for_testing(SandboxUnavailablePrompt prompt)
{
    std::lock_guard<std::mutex> lock(g_prompt_mutex);
    g_prompt_for_testing = std::move(prompt);
    g_abort_sandbox_prompt.store(false, std::memory_order_release);
}

void abort_sandbox_unavailable_prompt()
{
    g_abort_sandbox_prompt.store(true, std::memory_order_release);
    auto dismiss = []() {
        std::lock_guard<std::mutex> lock(g_prompt_mutex);
        if (g_sandbox_dialog != nullptr)
            g_sandbox_dialog->EndModal(wxID_NO);
    };
    if (wxTheApp == nullptr)
        return;
    if (wxIsMainThread())
        dismiss();
    else
        GUI::wxGetApp().CallAfter(dismiss);
}

void clear_sandbox_unavailable_prompt_abort() { g_abort_sandbox_prompt.store(false, std::memory_order_release); }

bool sandbox_unavailable_prompt_aborted() { return g_abort_sandbox_prompt.load(std::memory_order_acquire); }

std::string sandbox_unavailable_message(const std::string& plugin_key, const std::string& reason)
{
    const std::string name = plugin_key.empty() ? std::string("plugin") : plugin_key;
    std::string       body = GUI::format(_u8L("The OS sandbox could not be applied for \"%1%\".\n\n"
                                                    "Without an OS sandbox the plugin runs with this account's filesystem and network "
                                                    "access. The default is not to run it.\n\n%2%"),
                                         name, reason);
    return body;
}

void set_lan_consent_prompt_for_testing(LanConsentPrompt prompt)
{
    std::lock_guard<std::mutex> lock(g_prompt_mutex);
    g_lan_prompt_for_testing = std::move(prompt);
    g_abort_sandbox_prompt.store(false, std::memory_order_release);
}

std::string lan_consent_message(const std::string& plugin_name)
{
    return GUI::format(_u8L("\"%1%\" wants to talk to devices on your local network.\n\n"
                            "Allow it only if you trust this plugin with your printers and other devices at home "
                            "or at work. You can change this later in Home > Plugins."),
                       plugin_name);
}

std::string localhost_consent_message(const std::string& plugin_name, const std::vector<std::string>& targets)
{
    std::string list;
    for (const std::string& t : targets)
        list += (list.empty() ? "" : ", ") + t;
    if (list.empty())
        list = "localhost";
    return GUI::format(_u8L("\"%1%\" wants to talk to services on this computer: %2%\n\n"
                            "EdgeSlicer passes its web requests on to these ports only, for example a local Spoolman, "
                            "Moonraker or OctoPrint. Allow it only if you trust this plugin with those services. "
                            "You can change this later in Home > Plugins."),
                       plugin_name, list);
}

std::vector<std::string> localhost_consent_targets(const std::string& plugin_key)
{
    PluginInstallState state;
    if (plugin_key.empty() || !PluginManager::instance().get_install_state(plugin_key, state))
        return {};
    return relay_localhost_grant_targets(state.permissions);
}

void set_localhost_consent_prompt_for_testing(LanConsentPrompt prompt)
{
    std::lock_guard<std::mutex> lock(g_prompt_mutex);
    g_localhost_prompt_for_testing = std::move(prompt);
    g_abort_sandbox_prompt.store(false, std::memory_order_release);
}

namespace {

// The LAN and localhost questions: asked once per plugin version, Don't allow is the default
// button, an answer that cannot be shown denies and stores nothing.
bool request_network_consent(plugin_trust::NetworkScope scope, const std::string& plugin_key, const std::string& plugin_version,
                             std::string& error)
{
    error.clear();
    if (plugin_key.empty())
        return false;
    const bool localhost = scope == plugin_trust::NetworkScope::Localhost;
    switch (plugin_trust::network_access(scope, plugin_key, plugin_version)) {
    case plugin_trust::LanAccess::Allowed: return true;
    case plugin_trust::LanAccess::Denied: return false;
    case plugin_trust::LanAccess::Unknown: break;
    }

    std::string plugin_name = plugin_key;
    {
        PluginDescriptor descriptor;
        if (PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) && !descriptor.name.empty())
            plugin_name = descriptor.name;
    }

    LanConsentPrompt prompt;
    {
        std::lock_guard<std::mutex> lock(g_prompt_mutex);
        prompt = localhost ? g_localhost_prompt_for_testing : g_lan_prompt_for_testing;
    }
    bool answered = false;
    LanConsentChoice choice = LanConsentChoice::Deny;
    if (prompt) {
        choice   = prompt(plugin_key, plugin_name);
        answered = true;
    } else {
        const wxString body = wxString::FromUTF8(
            (localhost ? localhost_consent_message(plugin_name, localhost_consent_targets(plugin_key)) : lan_consent_message(plugin_name)).c_str());
        const wxString title = localhost ? _L("Localhost access") : _L("Local network access");
        // Returns 1 Allow, 0 Don't allow, -1 not shown (nothing is stored then).
        auto show = [](const wxString& message, const wxString& caption) -> int {
            GUI::MessageDialog dialog(nullptr, message, caption, wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
            dialog.SetButtonLabel(wxID_NO, _L("Don't allow"), /*set_focus=*/true);
            dialog.SetButtonLabel(wxID_YES, _L("Allow"));
            {
                std::lock_guard<std::mutex> lock(g_prompt_mutex);
                if (g_abort_sandbox_prompt.load(std::memory_order_acquire))
                    return -1;
                g_sandbox_dialog = &dialog;
            }
            const int rc = dialog.ShowModal();
            {
                std::lock_guard<std::mutex> lock(g_prompt_mutex);
                g_sandbox_dialog = nullptr;
                if (g_abort_sandbox_prompt.load(std::memory_order_acquire))
                    return -1;
            }
            return rc == wxID_YES ? 1 : 0;
        };
        int result = -1;
        if (wxTheApp == nullptr || GUI::wxGetApp().is_closing() || g_abort_sandbox_prompt.load(std::memory_order_acquire)) {
            result = -1;
        } else if (wxIsMainThread()) {
            result = show(body, title);
        } else {
            auto promise = std::make_shared<std::promise<int>>();
            auto future  = promise->get_future();
            GUI::wxGetApp().CallAfter([promise, body, title, show]() {
                try {
                    if (wxTheApp == nullptr || GUI::wxGetApp().is_closing() || g_abort_sandbox_prompt.load(std::memory_order_acquire))
                        promise->set_value(-1);
                    else
                        promise->set_value(show(body, title));
                } catch (const std::future_error&) {}
            });
            for (;;) {
                if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready)
                    break;
                if (g_abort_sandbox_prompt.load(std::memory_order_acquire) || wxTheApp == nullptr || GUI::wxGetApp().is_closing()) {
                    try {
                        promise->set_value(-1);
                    } catch (const std::future_error&) {}
                    break;
                }
            }
            try {
                result = future.get();
            } catch (const std::future_error&) {
                result = -1;
            }
        }
        answered = result >= 0;
        choice   = result == 1 ? LanConsentChoice::Allow : LanConsentChoice::Deny;
    }

    if (!answered) {
        error = localhost ? "the localhost question could not be shown; the plugin runs without access to services on this computer" :
                            "the local-network question could not be shown; the plugin runs without local-network access";
        return false;
    }
    const bool  allowed = choice == LanConsentChoice::Allow;
    std::string save_error;
    if (!plugin_trust::set_network_access(scope, plugin_key, plugin_version, allowed, save_error)) {
        // Not stored: this run still follows the answer, the next first use asks again.
        BOOST_LOG_TRIVIAL(warning) << (localhost ? "Localhost" : "Local-network") << " decision for " << plugin_key
                                   << " not saved: " << save_error;
    }
    BOOST_LOG_TRIVIAL(info) << (localhost ? "Localhost" : "Local-network") << " access for plugin " << plugin_key << " " << plugin_version
                            << ": " << (allowed ? "allowed" : "denied") << " by the user";
    return allowed;
}

} // namespace

bool request_lan_access(const std::string& plugin_key, const std::string& plugin_version, std::string& error)
{
    return request_network_consent(plugin_trust::NetworkScope::Lan, plugin_key, plugin_version, error);
}

bool request_localhost_access(const std::string& plugin_key, const std::string& plugin_version, std::string& error)
{
    return request_network_consent(plugin_trust::NetworkScope::Localhost, plugin_key, plugin_version, error);
}

bool unconfined_platform_supported()
{
#if defined(_WIN32) || defined(__linux__)
    return true;
#else
    return false;
#endif
}

bool unconfined_switch_available(const std::string& plugin_key)
{
    if (plugin_key.empty() || !unconfined_mode_allowed())
        return false;
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor))
        return false;
    return plugin_trust::evaluate(descriptor).allowed();
}

bool unconfined_mode_allowed()
{
    return !in_child_process() && unconfined_platform_supported() && plugin_prefs::enabled(plugin_prefs::k_allow_unconfined) &&
           plugin_trust::unconfined_allowed();
}

bool unconfined_effective(const std::string& plugin_key)
{
    if (!unconfined_chosen(plugin_key))
        return false;
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor) || descriptor.dependencies.empty())
        return true;
    return plugin_private::ready(plugin_key, unsandboxed_bind_hash(plugin_key));
}

bool unconfined_chosen(const std::string& plugin_key)
{
    if (plugin_key.empty() || !unconfined_mode_allowed())
        return false;
    // Cheap first: no entry for the key, no tree hash.
    if (!plugin_trust::has_unconfined_entry(plugin_key))
        return false;
    return plugin_trust::is_unconfined(plugin_key, unsandboxed_bind_hash(plugin_key));
}

std::string unconfined_choice_hash(const std::string& plugin_key) { return unsandboxed_bind_hash(plugin_key); }

bool choose_unconfined(const std::string& plugin_key, std::string& error, const std::string& shown_sha256)
{
    if (!unconfined_switch_available(plugin_key)) {
        error = "running without the sandbox is not available for this plugin";
        return false;
    }
    PluginDescriptor descriptor;
    PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor);
    const std::string hash = unsandboxed_bind_hash(plugin_key);
    if (hash.empty()) {
        error = "cannot record the choice without a plugin hash";
        return false;
    }
    // The files the user was asked about, not whatever is there now.
    if (!shown_sha256.empty() && shown_sha256 != hash) {
        error = _u8L("The plugin's files changed while the question was open, so it stays in the sandbox.");
        return false;
    }
    if (!plugin_trust::set_unconfined(plugin_key, hash, descriptor.version, error))
        return false;
    BOOST_LOG_TRIVIAL(warning) << "[AUDIT] plugin=" << plugin_key << " version=" << descriptor.version
                               << " the user chose to run it without the sandbox (sha256 " << hash.substr(0, 12) << ")";
    return true;
}

bool choose_sandboxed(const std::string& plugin_key, std::string& error)
{
    if (!plugin_trust::clear_unconfined(plugin_key, error))
        return false;
    BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << plugin_key << " runs in the sandbox again (the user's choice)";
    // Its packages folder, unless its helper still runs: the client deletes it once that has ended.
    plugin_private::sweep();
    return true;
}

std::string plugin_text_for_dialog(const std::string& text, std::size_t max_chars)
{
    std::string out;
    std::size_t chars = 0;
    bool        space = false;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c   = static_cast<unsigned char>(text[i]);
        const std::size_t   len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > text.size()) {
            ++i; // not UTF-8
            continue;
        }
        std::uint32_t code = len == 1 ? c : c & (0x7Fu >> len);
        bool          ok   = true;
        for (std::size_t k = 1; k < len; ++k) {
            const unsigned char t = static_cast<unsigned char>(text[i + k]);
            ok                    = ok && (t >> 6) == 0x2;
            code                  = (code << 6) | (t & 0x3Fu);
        }
        if (!ok) {
            ++i;
            continue;
        }
        // Line breaks and tabs become one space; other controls and the characters that reorder or
        // hide text (bidi marks, zero width) go.
        const bool breaks = code < 0x20 || code == 0x7F || (code >= 0x80 && code <= 0xA0) || code == 0x2028 || code == 0x2029;
        const bool hidden = (code >= 0x200B && code <= 0x200F) || (code >= 0x202A && code <= 0x202E) || (code >= 0x2060 && code <= 0x206F) ||
                            code == 0xFEFF || code == 0x061C;
        if (breaks || code == 0x20) {
            space = !out.empty();
        } else if (!hidden) {
            if (chars >= max_chars) {
                out += "...";
                return out;
            }
            if (space) {
                out += ' ';
                ++chars;
                space = false;
            }
            out.append(text, i, len);
            ++chars;
        }
        i += len;
    }
    return out;
}

UnconfinedWarning unconfined_warning(const std::string& plugin_name, const std::string& plugin_version)
{
    UnconfinedWarning w;
    const std::string name    = plugin_text_for_dialog(plugin_name);
    const std::string version = plugin_text_for_dialog(plugin_version, 24);
    // TRN %1% is a plugin's name.
    w.question = GUI::format(_u8L("Run \"%1%\" without the sandbox?"), name);
    w.identity = version.empty() ? name : name + " " + version;
    w.intro    = _u8L("Without the sandbox this plugin gets your full user rights on this computer, like any program you run:");
    w.points   = {_u8L("It can read and change any of your files, including EdgeSlicer's saved printer access codes and sign-in "
                       "data. EdgeSlicer cannot keep these secrets from it."),
                  _u8L("It can use the internet and your local network freely."), _u8L("It can start other programs."),
                  _u8L("It can change EdgeSlicer's settings and your other plugins.")};
    w.outro = _u8L("EdgeSlicer will stop asking before it does these things, and cannot undo what it does. Only choose this for a "
                   "plugin whose author you trust.");
    if (running_inside_flatpak())
        w.outro += "\n\n" + _u8L("This EdgeSlicer is a Flatpak: Flatpak still limits what the plugin can reach.");
    w.consent = _u8L("I understand this plugin will have full access to this computer");
    return w;
}

std::string unconfined_warning_message(const std::string& plugin_name, const std::string& plugin_version, const std::string& trust_line)
{
    const UnconfinedWarning w    = unconfined_warning(plugin_name, plugin_version);
    std::string             text = w.question + "\n\n" + w.identity;
    if (!trust_line.empty())
        text += "\n" + trust_line;
    text += "\n\n" + w.intro + "\n";
    for (const std::string& point : w.points)
        text += "- " + point + "\n";
    return text + w.outro;
}

namespace {
std::string installed_plugin_name(const PluginDescriptor& descriptor)
{
    return plugin_text_for_dialog(descriptor.name.empty() ? descriptor.plugin_key : descriptor.name);
}
} // namespace

std::vector<UnconfinedPlugin> stored_unconfined_plugins()
{
    std::vector<UnconfinedPlugin> out;
    if (in_child_process() || !unconfined_platform_supported())
        return out;
    for (const std::string& key : plugin_trust::unconfined_plugin_keys()) {
        PluginDescriptor descriptor;
        if (PluginManager::instance().try_get_plugin_descriptor(key, descriptor) &&
            plugin_trust::is_unconfined(key, unsandboxed_bind_hash(key)))
            out.push_back({key, installed_plugin_name(descriptor)});
    }
    return out;
}

std::vector<UnconfinedPlugin> take_updated_unconfined_plugins()
{
    std::vector<UnconfinedPlugin> out;
    if (in_child_process() || !unconfined_platform_supported() || !plugin_prefs::enabled(plugin_prefs::k_allow_unconfined))
        return out;
    const plugin_trust::TrustStore store = plugin_trust::load_trust_store();
    if (store.user_file_corrupt)
        return out;
    for (const plugin_trust::UnconfinedChoice& choice : store.unconfined) {
        PluginDescriptor descriptor;
        if (!PluginManager::instance().try_get_plugin_descriptor(choice.plugin_key, descriptor))
            continue;
        const plugin_trust::TrustState trust = plugin_trust::evaluate(descriptor);
        if (!trust.allowed() || trust.sha256.empty() || trust.sha256 == choice.sha256)
            continue;
        std::string error;
        if (!plugin_trust::clear_unconfined(choice.plugin_key, error)) {
            BOOST_LOG_TRIVIAL(warning) << "plugin " << choice.plugin_key << ": its old no-sandbox choice could not be removed: " << error;
            continue; // not announced: it would be again every time
        }
        BOOST_LOG_TRIVIAL(info) << "[AUDIT] plugin=" << choice.plugin_key << " was updated and runs in the sandbox again";
        out.push_back({choice.plugin_key, installed_plugin_name(descriptor)});
    }
    if (!out.empty())
        plugin_private::sweep(); // the old version's packages
    return out;
}

bool unsandboxed_run_already_allowed(const std::string& plugin_key)
{
    if (sandbox_env_disable_requested())
        return true;
    return plugin_trust::is_unsandboxed(plugin_key, unsandboxed_bind_hash(plugin_key));
}

bool allow_unsandboxed_run(const std::string& plugin_key, const std::string& reason, bool& applied_out, std::string& error)
{
    applied_out = false;
    error.clear();

    if (sandbox_env_disable_requested()) {
        error = "OS sandbox disabled by EDGE_PLUGIN_SANDBOX=0 (test only)";
        return true;
    }

    const std::string bind_hash = unsandboxed_bind_hash(plugin_key);
    if (plugin_trust::is_unsandboxed(plugin_key, bind_hash))
        return true;
    // The question is a person's: in agent test mode it is not asked, and the plugin does not run.
    if (AgentTestMode::refuse("running a plugin without the sandbox")) {
        error = "OS sandbox unavailable; plugin did not run";
        return false;
    }

    SandboxUnavailableChoice choice = SandboxUnavailableChoice::DontRun;
    SandboxUnavailablePrompt prompt;
    {
        std::lock_guard<std::mutex> lock(g_prompt_mutex);
        prompt = g_prompt_for_testing;
    }
    if (prompt) {
        choice = prompt(plugin_key, reason);
    } else {
        const wxString body = wxString::FromUTF8(sandbox_unavailable_message(plugin_key, reason).c_str());
        auto           show = [](const wxString& message) {
            GUI::MessageDialog dialog(nullptr, message, _L("Plugin sandbox unavailable"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
            dialog.SetButtonLabel(wxID_NO, _L("Don't run"), /*set_focus=*/true);
            dialog.SetButtonLabel(wxID_YES, _L("Run anyway"));
            {
                std::lock_guard<std::mutex> lock(g_prompt_mutex);
                if (g_abort_sandbox_prompt.load(std::memory_order_acquire))
                    return SandboxUnavailableChoice::DontRun;
                g_sandbox_dialog = &dialog;
            }
            const int rc = dialog.ShowModal();
            {
                std::lock_guard<std::mutex> lock(g_prompt_mutex);
                g_sandbox_dialog = nullptr;
            }
            return rc == wxID_YES ? SandboxUnavailableChoice::RunUnsandboxed : SandboxUnavailableChoice::DontRun;
        };
        if (wxTheApp == nullptr || GUI::wxGetApp().is_closing() || g_abort_sandbox_prompt.load(std::memory_order_acquire)) {
            choice = SandboxUnavailableChoice::DontRun;
        } else if (wxIsMainThread()) {
            choice = show(body);
        } else {
            auto result = std::make_shared<std::promise<SandboxUnavailableChoice>>();
            auto future = result->get_future();
            GUI::wxGetApp().CallAfter([result, body, show]() {
                try {
                    if (wxTheApp == nullptr || GUI::wxGetApp().is_closing() || g_abort_sandbox_prompt.load(std::memory_order_acquire))
                        result->set_value(SandboxUnavailableChoice::DontRun);
                    else
                        result->set_value(show(body));
                } catch (const std::future_error&) {}
            });
            for (;;) {
                if (future.wait_for(std::chrono::milliseconds(100)) == std::future_status::ready)
                    break;
                if (g_abort_sandbox_prompt.load(std::memory_order_acquire) || wxTheApp == nullptr || GUI::wxGetApp().is_closing()) {
                    try {
                        result->set_value(SandboxUnavailableChoice::DontRun);
                    } catch (const std::future_error&) {}
                    break;
                }
            }
            try {
                choice = future.get();
            } catch (const std::future_error&) {
                choice = SandboxUnavailableChoice::DontRun;
            }
        }
    }

    if (choice != SandboxUnavailableChoice::RunUnsandboxed) {
        error = "OS sandbox unavailable; plugin did not run";
        return false;
    }
    std::string save_error;
    if (!plugin_key.empty() && bind_hash.empty()) {
        error = "cannot record unsandboxed override without a plugin hash";
        return false;
    }
    if (!plugin_key.empty() && !plugin_trust::allow_unsandboxed(plugin_key, bind_hash, save_error)) {
        error = save_error.empty() ? std::string("failed to record unsandboxed override") : save_error;
        return false;
    }
    return true;
}

} // namespace Slic3r::plugin_ipc
