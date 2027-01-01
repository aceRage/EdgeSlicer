#include "PluginOpenApi.hpp"

#include "PluginTrust.hpp"

#include <boost/algorithm/string/case_conv.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <vector>

namespace Slic3r { namespace plugin_open {

namespace fs = boost::filesystem;

namespace {

std::string lower(std::string s)
{
    boost::algorithm::to_lower(s);
    return s;
}

std::string utf8_of(const fs::path& p)
{
#ifdef _WIN32
    return boost::nowide::narrow(p.wstring());
#else
    return p.string();
#endif
}

fs::path path_of_utf8(const std::string& s)
{
#ifdef _WIN32
    return fs::path(boost::nowide::widen(s));
#else
    return fs::path(s);
#endif
}

// canonical() on Windows may answer in the \\?\C:\ form; the plain form is what the rules expect.
fs::path without_long_prefix(const fs::path& p)
{
#ifdef _WIN32
    const std::wstring w = p.wstring();
    if (w.size() > 6 && w.compare(0, 4, L"\\\\?\\") == 0 && w[5] == L':')
        return fs::path(w.substr(4));
#endif
    return p;
}

bool component_equal(const fs::path& a, const fs::path& b)
{
#ifdef _WIN32
    return lower(utf8_of(a)) == lower(utf8_of(b));
#else
    return a == b;
#endif
}

// `child` is `root` or below it, component-wise (both already canonical).
bool is_within(const fs::path& root, const fs::path& child)
{
    std::vector<fs::path> r, c;
    for (const fs::path& part : root)
        if (!part.empty() && utf8_of(part) != "/" && utf8_of(part) != "\\")
            r.push_back(part);
    for (const fs::path& part : child)
        if (!part.empty() && utf8_of(part) != "/" && utf8_of(part) != "\\")
            c.push_back(part);
    if (r.empty() || c.size() < r.size())
        return false;
    for (std::size_t i = 0; i < r.size(); ++i)
        if (!component_equal(r[i], c[i]))
            return false;
    return true;
}

// Extensions that run something when opened. Lowercase, without the dot.
const std::set<std::string>& executable_extensions()
{
    static const std::set<std::string> k = {
        // Windows programs, installers, scripts and shortcuts
        "exe", "com", "bat", "cmd", "ps1", "psm1", "psd1", "ps1xml", "psc1", "vbs", "vbe", "js", "jse", "wsf", "wsh", "wsc", "msi", "msp",
        "mst", "msc", "lnk", "url", "scr", "pif", "cpl", "hta", "jar", "reg", "inf", "scf", "sct", "shs", "chm", "ins", "isp", "sys",
        "dll", "ocx", "drv", "appref-ms", "application", "gadget", "appx", "appxbundle", "msix", "msixbundle", "diagcab", "diagcfg",
        "diagpkg", "settingcontent-ms", "library-ms", "search-ms", "searchconnector-ms", "website", "vb", "ade", "adp", "mde", "mda",
        "xbap", "xll", "cab",
        // macOS
        "app", "command", "tool", "workflow", "action", "terminal", "pkg", "mpkg", "dmg", "webloc", "inetloc", "fileloc", "scpt",
        "scptd", "applescript", "osax", "kext", "prefpane",
        // Unix and interpreters
        "sh", "bash", "zsh", "csh", "ksh", "fish", "desktop", "appimage", "run", "bin", "elf", "deb", "rpm", "snap", "flatpakref",
        "py", "pyw", "pyc", "pyo", "pyz", "pyzw", "pl", "rb", "php", "lua", "tcl",
        // browser extensions
        "xpi", "crx",
    };
    return k;
}

const std::set<std::string>& openable_extensions()
{
    static const std::set<std::string> k = {"txt", "md", "log", "csv", "json", "pdf", "png", "jpg", "jpeg", "gif", "bmp", "webp"};
    return k;
}

const std::set<std::string>& import_extensions()
{
    static const std::set<std::string> k = {"stl", "3mf", "step", "stp", "obj"};
    return k;
}

// The name without trailing dots and spaces (Windows drops them), lowercase.
std::string normalized_name(const std::string& file_name)
{
    std::string n = file_name;
    while (!n.empty() && (n.back() == '.' || n.back() == ' '))
        n.pop_back();
    return lower(n);
}

std::string last_extension(const std::string& normalized)
{
    const std::size_t dot = normalized.rfind('.');
    return dot == std::string::npos ? std::string() : normalized.substr(dot + 1);
}

bool is_windows_device_name(const std::string& component)
{
    std::string stem = normalized_name(component);
    const std::size_t dot = stem.find('.');
    if (dot != std::string::npos)
        stem = stem.substr(0, dot);
    while (!stem.empty() && stem.back() == ' ')
        stem.pop_back();
    static const std::set<std::string> k = {"con", "prn", "aux", "nul", "conin$", "conout$", "clock$"};
    if (k.count(stem) != 0)
        return true;
    if (stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) && stem[3] >= '0' && stem[3] <= '9')
        return true;
    return false;
}

} // namespace

std::string path_lexical_refusal(const std::string& s, const fs::path& p)
{
    if (s.empty())
        return "empty path";
    if (s.size() > k_max_path_bytes)
        return "the path is too long";
    if (s.find('\0') != std::string::npos)
        return "the path contains a NUL character";
    for (unsigned char c : s)
        if (c < 0x20 || c == 0x7f)
            return "the path contains a control character";
    if (s.size() >= 2 && (s[0] == '\\' || s[0] == '/') && (s[1] == '\\' || s[1] == '/'))
        return "network and device paths are not accepted";
    if (!p.is_absolute())
        return "the path must be absolute (a file inside orca.host.plugin.storage())";
    bool first = true;
    for (const fs::path& part : p) {
        const std::string cs = utf8_of(part);
        if (cs == "." || cs == "..")
            return "the path must not contain \".\" or \"..\"";
#ifdef _WIN32
        if (first && part == p.root_name()) {
            first = false;
            continue; // "C:"
        }
        first = false;
        if (cs == "/" || cs == "\\")
            continue;
        if (cs.find(':') != std::string::npos)
            return "the path must not contain ':' after the drive";
        if (!cs.empty() && (cs.back() == '.' || cs.back() == ' '))
            return "a name in the path ends in a dot or a space";
        if (is_windows_device_name(cs))
            return "the path names a device";
#else
        (void) first;
#endif
    }
    return {};
}

namespace {

// No link, junction or other reparse point between `root` and `p` (both canonical-equivalent
// spellings of the same tree): each component below root is checked without following it.
bool no_links_below(const fs::path& root, const fs::path& p)
{
    std::vector<fs::path> parts;
    for (const fs::path& part : p)
        parts.push_back(part);
    std::vector<fs::path> rparts;
    for (const fs::path& part : root)
        rparts.push_back(part);
    fs::path cur;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        cur /= parts[i];
        if (i < rparts.size())
            continue;
        boost::system::error_code ec;
        const fs::file_status st = fs::symlink_status(cur, ec);
        if (ec)
            return false;
        if (st.type() == fs::symlink_file || st.type() == fs::reparse_file)
            return false;
    }
    return true;
}

// ---- seams and gates -----------------------------------------------------------------------------

std::mutex& ui_mutex()
{
    static std::mutex m;
    return m;
}

OpenUi*& ui_for_testing()
{
    static OpenUi* ui = nullptr;
    return ui;
}

OpenUi& current_ui()
{
    {
        std::lock_guard<std::mutex> lock(ui_mutex());
        if (ui_for_testing() != nullptr)
            return *ui_for_testing();
    }
    return gui_open_ui();
}

std::atomic<int>                                                    g_rate_limit{k_rate_limit};
std::mutex                                                          g_gate_mutex;
std::set<std::string>                                               g_asking;
std::map<std::string, std::deque<std::chrono::steady_clock::time_point>> g_recent;

// False (with the reason) when the plugin opened k_rate_limit things in the last k_rate_window.
bool take_rate_slot(const std::string& plugin_key, std::string& reason)
{
    std::lock_guard<std::mutex> lock(g_gate_mutex);
    auto&                       q   = g_recent[plugin_key];
    const auto                  now = std::chrono::steady_clock::now();
    while (!q.empty() && now - q.front() > k_rate_window)
        q.pop_front();
    if (int(q.size()) >= g_rate_limit.load()) {
        reason = "the plugin opened too many links or files in a short time; try again in a few seconds";
        return false;
    }
    q.push_back(now);
    return true;
}

} // namespace

// ---- URLs ----------------------------------------------------------------------------------------

std::string url_refusal(const std::string& url)
{
    if (url.empty())
        return "empty URL";
    if (url.size() > k_max_url_bytes)
        return "the URL is too long";
    for (unsigned char c : url) {
        if (c <= 0x20 || c == 0x7f)
            return "the URL contains a space or a control character";
        if (c == '\\' || c == '"' || c == '<' || c == '>' || c == '`')
            return "the URL contains a character a link may not have";
    }
    const std::string l = lower(url.substr(0, std::min<std::size_t>(url.size(), 8)));
    std::size_t       start = 0;
    if (l.compare(0, 7, "http://") == 0)
        start = 7;
    else if (l.compare(0, 8, "https://") == 0)
        start = 8;
    else
        return "only http:// and https:// links can be opened";
    const std::size_t end       = url.find_first_of("/?#", start);
    const std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (authority.empty())
        return "the link has no host";
    if (url_host(url).empty())
        return "the link has no host";
    return {};
}

std::string url_host(const std::string& url)
{
    const std::string l     = lower(url);
    std::size_t       start = l.compare(0, 8, "https://") == 0 ? 8 : l.compare(0, 7, "http://") == 0 ? 7 : std::string::npos;
    if (start == std::string::npos)
        return {};
    const std::size_t end       = l.find_first_of("/?#", start);
    std::string       authority = l.substr(start, end == std::string::npos ? std::string::npos : end - start);
    const std::size_t at        = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);
    if (!authority.empty() && authority.front() == '[') {
        const std::size_t close = authority.find(']');
        return close == std::string::npos ? std::string() : authority.substr(0, close + 1);
    }
    const std::size_t colon = authority.find(':');
    if (colon != std::string::npos)
        authority = authority.substr(0, colon);
    return authority;
}

bool url_has_userinfo(const std::string& url)
{
    const std::string l     = lower(url);
    std::size_t       start = l.compare(0, 8, "https://") == 0 ? 8 : l.compare(0, 7, "http://") == 0 ? 7 : std::string::npos;
    if (start == std::string::npos)
        return false;
    const std::size_t end = l.find_first_of("/?#", start);
    return l.substr(start, end == std::string::npos ? std::string::npos : end - start).find('@') != std::string::npos;
}

// ---- paths ---------------------------------------------------------------------------------------

bool is_executable_name(const std::string& file_name)
{
    const std::string n = normalized_name(file_name);
    if (n.empty())
        return false;
    // Every extension after the first dot counts ("report.exe.txt" is shown as "report.exe" when
    // extensions are hidden).
    std::size_t pos = n.find('.');
    while (pos != std::string::npos) {
        const std::size_t next = n.find('.', pos + 1);
        std::string       ext  = n.substr(pos + 1, next == std::string::npos ? std::string::npos : next - pos - 1);
        while (!ext.empty() && ext.back() == ' ')
            ext.pop_back();
        if (executable_extensions().count(ext) != 0)
            return true;
        pos = next;
    }
    return false;
}

PathAction action_for_file_name(const std::string& file_name)
{
    if (is_executable_name(file_name))
        return PathAction::Reveal;
    const std::string ext = last_extension(normalized_name(file_name));
    if (openable_extensions().count(ext) != 0)
        return PathAction::OpenFile;
    if (import_extensions().count(ext) != 0)
        return PathAction::Import;
    return PathAction::Reveal;
}

PathCheck check_path(const fs::path& storage_dir, const std::string& path, const std::function<bool(const fs::path&)>& grant_covers)
{
    PathCheck r;
    const fs::path p = path_of_utf8(path);
    if (std::string why = path_lexical_refusal(path, p); !why.empty()) {
        r.reason = why;
        return r;
    }
    boost::system::error_code ec;
    if (!fs::exists(p, ec) || ec) {
        r.reason = "the file or folder does not exist";
        return r;
    }
    const fs::path resolved = without_long_prefix(fs::canonical(p, ec));
    if (ec || resolved.empty()) {
        r.reason = "the path cannot be resolved";
        return r;
    }
    if (std::string why = path_lexical_refusal(utf8_of(resolved), resolved); !why.empty()) {
        r.reason = "the path leads somewhere that is not accepted (" + why + ")";
        return r;
    }

    bool inside_storage = false;
    if (!storage_dir.empty()) {
        boost::system::error_code sec;
        const fs::path            storage = without_long_prefix(fs::canonical(storage_dir, sec));
        if (!sec && is_within(storage, resolved) && is_within(storage_dir, p)) {
            // Below the storage folder nothing may be a link or junction (one that points back
            // inside would pass the canonical check, but a link is never needed here).
            inside_storage = no_links_below(storage_dir, p);
            if (!inside_storage) {
                r.reason = "the path goes through a link or junction";
                return r;
            }
        }
    }
    if (!inside_storage) {
        // A saved grant of the plugin must cover both the given and the resolved path.
        if (!grant_covers || !grant_covers(p) || !grant_covers(resolved)) {
            r.reason = "the path is not inside the plugin's storage folder or a folder the plugin was granted";
            return r;
        }
    }
    r.ok           = true;
    r.resolved     = resolved;
    r.is_directory = fs::is_directory(resolved, ec) && !ec;
    return r;
}

// ---- the call ------------------------------------------------------------------------------------

void set_open_ui_for_testing(OpenUi* ui)
{
    std::lock_guard<std::mutex> lock(ui_mutex());
    ui_for_testing() = ui;
}

void set_rate_limit_for_testing(int limit) { g_rate_limit.store(limit > 0 ? limit : k_rate_limit); }

void reset_rate_limit_for_testing()
{
    std::lock_guard<std::mutex> lock(g_gate_mutex);
    g_recent.clear();
    g_asking.clear();
}

OpenOutcome run_open(const OpenCall& call)
{
    OpenOutcome out;
    auto        refuse = [&out](const std::string& reason) {
        out.ok    = false;
        out.error = std::string(k_refused_prefix) + reason;
        return out;
    };
    auto bad_call = [&out, &call](const std::string& reason) {
        out.ok    = false;
        out.error = "bad " + call.method + " call: " + reason;
        return out;
    };

    const bool is_url    = call.method == k_method_open_url;
    const bool is_open   = call.method == k_method_open_path;
    const bool is_reveal = call.method == k_method_reveal_path;
    if (!is_url && !is_open && !is_reveal)
        return bad_call("unknown method");
    if (!call.args.is_object())
        return bad_call("arguments must be an object");
    const char* const key = is_url ? "url" : "path";
    if (!call.args.contains(key) || !call.args[key].is_string())
        return bad_call(std::string("'") + key + "' must be a string");
    const std::string value = call.args[key].get<std::string>();

    if (call.during_load)
        return refuse("links and files cannot be opened while the plugin is being loaded; do it from a script, a page or a window callback");
    if (!call.may_block_on_ui)
        return refuse("links and files cannot be opened from a slicing step");

    OpenUi& ui = current_ui();
    if (!ui.state().window_shown)
        return refuse("EdgeSlicer has no window to open this from (it runs without its GUI)");

    std::string error;
    if (is_url) {
        if (std::string why = url_refusal(value); !why.empty())
            return refuse(why);
        const plugin_trust::LanAccess access = plugin_trust::network_access(plugin_trust::NetworkScope::Links, call.plugin_key, call.plugin_version);
        if (access == plugin_trust::LanAccess::Denied)
            return refuse("opening links is turned off for this plugin; allow it again from its card in Home > Plugins");
        std::string rate_reason;
        if (!take_rate_slot(call.plugin_key, rate_reason))
            return refuse(rate_reason);
        bool asked = false;
        if (access != plugin_trust::LanAccess::Allowed && !call.unconfined) {
            {
                std::lock_guard<std::mutex> lock(g_gate_mutex);
                if (!g_asking.insert(call.plugin_key).second)
                    return refuse("EdgeSlicer is already asking about a link from this plugin");
            }
            struct GateEnd
            {
                const std::string& key;
                ~GateEnd()
                {
                    std::lock_guard<std::mutex> lock(g_gate_mutex);
                    g_asking.erase(key);
                }
            } gate_end{call.plugin_key};
            UrlQuestion q;
            q.plugin_key   = call.plugin_key;
            q.plugin_name  = call.plugin_name.empty() ? call.plugin_key : call.plugin_name;
            q.url          = value;
            q.host         = url_host(value);
            q.has_userinfo = url_has_userinfo(value);
            const UrlAnswer answer = ui.ask_url(q);
            asked                  = true;
            if (!answer.open) {
                BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": the user did not open a link to " << q.host;
                out.ok    = true;
                out.value = {{"opened", false}, {"action", "url"}};
                return out;
            }
            if (answer.always) {
                std::string trust_error;
                if (!plugin_trust::set_network_access(plugin_trust::NetworkScope::Links, call.plugin_key, call.plugin_version, true, trust_error))
                    BOOST_LOG_TRIVIAL(warning) << "plugin " << call.plugin_key << ": \"always open links\" not saved: " << trust_error;
            }
        }
        if (!ui.launch_url(value, error))
            return refuse("the link could not be opened: " + error);
        BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": opened a link to " << url_host(value)
                                << (asked ? "" : " (always allowed)");
        out.ok    = true;
        out.value = {{"opened", true}, {"action", "url"}};
        return out;
    }

    const PathCheck checked = check_path(call.storage_dir, value, call.grant_covers);
    if (!checked.ok)
        return refuse(checked.reason);
    std::string rate_reason;
    if (!take_rate_slot(call.plugin_key, rate_reason))
        return refuse(rate_reason);

    // Executable names are checked on the given and the resolved name.
    const std::string given_name    = utf8_of(path_of_utf8(value).filename());
    const std::string resolved_name = utf8_of(checked.resolved.filename());
    PathAction        action        = PathAction::Reveal;
    if (is_open) {
        if (checked.is_directory)
            action = (is_executable_name(given_name) || is_executable_name(resolved_name)) ? PathAction::Reveal : PathAction::OpenFolder;
        else if (is_executable_name(given_name) || is_executable_name(resolved_name))
            action = PathAction::Reveal;
        else
            action = action_for_file_name(resolved_name);
        // The given name must agree (a link "notes.txt" to "run.html" is revealed).
        if (action != PathAction::OpenFolder && action != action_for_file_name(given_name))
            action = PathAction::Reveal;
    }

    bool        ok = false;
    const char* label = "reveal";
    switch (action) {
    case PathAction::OpenFolder:
        label = "folder";
        ok    = ui.open_folder(checked.resolved, error);
        break;
    case PathAction::OpenFile:
        label = "file";
        ok    = ui.open_file(checked.resolved, error);
        break;
    case PathAction::Import: {
        label = "import";
        if (!call.import_files)
            return refuse("model files cannot be added from here");
        nlohmann::json value_out;
        if (!call.import_files(nlohmann::json{{"paths", nlohmann::json::array({value})}}, value_out, error))
            return refuse(error.rfind(k_refused_prefix, 0) == 0 ? error.substr(std::string(k_refused_prefix).size()) : error);
        out.ok    = true;
        out.value = {{"opened", true}, {"action", label}, {"import", value_out}};
        return out;
    }
    case PathAction::Reveal: ok = ui.reveal(checked.resolved, error); break;
    }
    if (!ok)
        return refuse("EdgeSlicer could not do that: " + error);
    BOOST_LOG_TRIVIAL(info) << "plugin " << call.plugin_key << ": " << call.method << " -> " << label;
    out.ok    = true;
    out.value = {{"opened", true}, {"action", label}};
    return out;
}

}} // namespace Slic3r::plugin_open
