#include "PluginDependencyLock.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/I18N.hpp>
#include <slic3r/GUI/MsgDialog.hpp>
#include <slic3r/GUI/format.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginLoader.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/algorithm/string/trim.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <future>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>

#include <wx/app.h>
#include <wx/thread.h>

namespace Slic3r::plugin_deps {
namespace {

namespace fs = boost::filesystem;
using json   = nlohmann::json;

constexpr const char* k_index_url = "https://pypi.org/simple";
constexpr int         k_lock_version = 1;

std::mutex g_seam_mutex;
Resolver   g_resolver;
Consent    g_consent;
Installer  g_installer;
// One consent dialog at a time (several plugins load at start-up).
std::mutex g_prompt_mutex;

std::string platform_tag()
{
#if defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
    return "win_arm64";
#elif defined(_WIN32)
    return "win_amd64";
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    return "macos_arm64";
#elif defined(__APPLE__)
    return "macos_x86_64";
#elif defined(__aarch64__)
    return "linux_aarch64";
#else
    return "linux_x86_64";
#endif
}

std::string file_stem_for(const std::string& plugin_key)
{
    std::string stem;
    for (const char c : plugin_key) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        stem += ok ? c : '_';
        if (stem.size() >= 64)
            break;
    }
    const std::string digest = plugin_trust::sha256_hex(reinterpret_cast<const unsigned char*>(plugin_key.data()), plugin_key.size());
    return stem + "-" + digest.substr(0, 12);
}

fs::path declined_path(const std::string& plugin_key) { return lock_dir() / (file_stem_for(plugin_key) + ".declined"); }

bool read_text(const fs::path& path, std::string& out)
{
    boost::nowide::ifstream in(path.string(), std::ios::binary);
    if (!in)
        return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return !in.bad();
}

bool write_text_atomic(const fs::path& path, const std::string& text, std::string& error)
{
    boost::system::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.parent_path() / (path.filename().string() + ".tmp");
    {
        boost::nowide::ofstream out(tmp.string(), std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot write " + tmp.string();
            return false;
        }
        out << text;
        out.close();
        if (out.fail()) {
            error = "cannot write " + tmp.string();
            return false;
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        error = "cannot write " + path.string();
        return false;
    }
    return true;
}

std::vector<std::string> lock_lines(const DependencyLock& lock)
{
    std::vector<std::string> lines;
    for (const LockedPackage& p : lock.packages)
        lines.push_back(p.line);
    return lines;
}

// A real EdgeSlicer window to ask in (tests may run with a plain wxApp or none).
bool gui_available()
{
    auto* app = dynamic_cast<GUI::GUI_App*>(wxTheApp);
    return app != nullptr && !app->is_closing();
}

std::string display_name(const PluginDescriptor& descriptor) { return descriptor.name.empty() ? descriptor.plugin_key : descriptor.name; }

bool real_resolve(const std::vector<std::string>& requirements, std::string& compiled, std::string& error)
{
    const std::string python = PythonInterpreter::bundled_python_executable();
    if (python.empty()) {
        error = "Bundled Python executable not found.";
        return false;
    }
    boost::system::error_code ec;
    const fs::path            tmp_root = fs::temp_directory_path(ec);
    if (ec) {
        error = "no temporary folder for uv: " + ec.message();
        return false;
    }
    struct Dir
    {
        fs::path p;
        ~Dir()
        {
            boost::system::error_code rm_ec;
            if (!p.empty())
                fs::remove_all(p, rm_ec);
        }
    } dir;
    dir.p = tmp_root / fs::unique_path("orca-uv-compile-%%%%-%%%%", ec);
    fs::create_directories(dir.p, ec);
    if (ec) {
        error = "no temporary folder for uv: " + ec.message();
        return false;
    }
    const fs::path in_file  = dir.p / "requirements.in";
    const fs::path out_file = dir.p / "requirements.txt";
    {
        boost::nowide::ofstream out(in_file.string(), std::ios::binary | std::ios::trunc);
        for (const std::string& r : requirements)
            out << r << '\n';
        out.close();
        if (out.fail()) {
            error = "cannot write the requirements for uv";
            return false;
        }
    }
    if (!plugin_loader::run_uv(plugin_loader::uv_compile_args(python, in_file.string(), out_file.string()), dir.p, "uv pip compile", error))
        return false;
    if (!read_text(out_file, compiled)) {
        error = "uv pip compile wrote no output";
        return false;
    }
    return true;
}

bool real_consent(const std::string& plugin_name, const DependencyLock& lock)
{
    std::string list;
    constexpr size_t k_max_listed = 40;
    for (size_t i = 0; i < lock.packages.size() && i < k_max_listed; ++i)
        list += "    " + lock.packages[i].name + "==" + lock.packages[i].version + "\n";
    if (lock.packages.size() > k_max_listed)
        list += "    " + GUI::format(_u8L("and %1% more"), lock.packages.size() - k_max_listed) + "\n";
    // TRN %1% plugin name, %2% the package index, %3% the list of package==version lines.
    const std::string body = GUI::format(
        _u8L("The plugin \"%1%\" needs Python packages whose versions it does not pin. EdgeSlicer resolved them on %2% to "
             "these exact versions. Each wheel is checked against its SHA-256 hash when it is installed:\n\n%3%\n"
             "Install these packages for this plugin? You are asked again only when the plugin's requirements change."),
        plugin_name, lock.index_url, list);
    auto show = [body]() {
        GUI::MessageDialog dialog(nullptr, wxString::FromUTF8(body.c_str()), _L("Plugin Python packages"),
                                  wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
        dialog.SetButtonLabel(wxID_YES, _L("Install"));
        dialog.SetButtonLabel(wxID_NO, _L("Don't install"), /*set_focus=*/true);
        return dialog.ShowModal() == wxID_YES;
    };
    if (!gui_available())
        return false;
    if (wxIsMainThread())
        return show();
    auto result = std::make_shared<std::promise<bool>>();
    auto future = result->get_future();
    GUI::wxGetApp().CallAfter([result, show]() {
        try {
            if (!gui_available())
                result->set_value(false);
            else
                result->set_value(show());
        } catch (const std::future_error&) {}
    });
    while (future.wait_for(std::chrono::milliseconds(100)) != std::future_status::ready) {
        if (!gui_available())
            return false;
    }
    return future.get();
}

} // namespace

std::string normalized_requirement_name(const std::string& requirement)
{
    std::string name;
    size_t      i = 0;
    while (i < requirement.size() && (requirement[i] == ' ' || requirement[i] == '\t'))
        ++i;
    bool last_sep = false;
    for (; i < requirement.size(); ++i) {
        const char c = requirement[i];
        if (Slic3r::is_ascii_alnum(static_cast<unsigned char>(c))) {
            name += static_cast<char>(Slic3r::ascii_tolower(static_cast<unsigned char>(c)));
            last_sep = false;
        } else if (c == '-' || c == '_' || c == '.') {
            if (name.empty())
                break; // a name starts with a letter or digit ("--index-url" is not one)
            if (!last_sep)
                name += '-';
            last_sep = true;
        } else {
            break;
        }
    }
    while (!name.empty() && name.back() == '-')
        name.pop_back();
    return name;
}

bool requirements_are_locked(const std::vector<std::string>& requirements)
{
    std::vector<std::string> lines;
    std::string              error;
    return !requirements.empty() && plugin_loader::validate_locked_requirements(requirements, lines, error);
}

std::string environment_tag()
{
    return "lock" + std::to_string(k_lock_version) + "|" + PythonInterpreter::python_abi_tag() + "|" + platform_tag() + "|" + k_index_url;
}

std::string requirements_fingerprint(const std::vector<std::string>& requirements, const std::string& environment)
{
    std::vector<std::string> sorted;
    for (std::string r : requirements) {
        boost::algorithm::trim(r);
        sorted.push_back(std::move(r));
    }
    std::sort(sorted.begin(), sorted.end());
    std::string text = environment;
    for (const std::string& r : sorted)
        text += "\n" + r;
    return plugin_trust::sha256_hex(reinterpret_cast<const unsigned char*>(text.data()), text.size());
}

bool parse_uv_compile_output(const std::string& text, std::vector<LockedPackage>& out, std::string& error)
{
    out.clear();
    std::vector<std::string> logical;
    std::string              pending;
    std::istringstream       in(text);
    std::string              line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        std::string trimmed = line;
        boost::algorithm::trim(trimmed);
        if (pending.empty() && (trimmed.empty() || trimmed.front() == '#'))
            continue;
        const bool continued = !trimmed.empty() && trimmed.back() == '\\';
        if (continued) {
            trimmed.pop_back();
            boost::algorithm::trim(trimmed);
        }
        if (!trimmed.empty())
            pending += (pending.empty() ? "" : " ") + trimmed;
        if (!continued && !pending.empty()) {
            logical.push_back(std::move(pending));
            pending.clear();
        }
    }
    if (!pending.empty())
        logical.push_back(std::move(pending));

    for (const std::string& entry : logical) {
        if (entry.front() == '-') {
            error = "uv returned an option line instead of a package: " + entry.substr(0, 80);
            return false;
        }
        std::vector<std::string> lines;
        if (!plugin_loader::validate_locked_requirements({entry}, lines, error) || lines.size() != 1)
            return false;
        LockedPackage p;
        p.line                  = lines.front();
        const std::string req   = p.line.substr(0, p.line.find(" --hash="));
        const size_t      eq    = req.find("==");
        std::string       name  = req.substr(0, eq);
        const size_t      extra = name.find('[');
        if (extra != std::string::npos)
            name = name.substr(0, extra);
        boost::algorithm::trim(name);
        std::string version = req.substr(eq + 2);
        version             = version.substr(0, version.find(';'));
        boost::algorithm::trim(version);
        p.name    = name;
        p.version = version;
        std::istringstream tokens(p.line.substr(req.size()));
        std::string        token;
        while (tokens >> token)
            if (token.rfind("--hash=", 0) == 0)
                p.hashes.push_back(token.substr(7));
        out.push_back(std::move(p));
    }
    if (out.empty()) {
        error = "uv resolved no packages";
        return false;
    }
    return true;
}

bool lock_covers_requirements(const DependencyLock& lock, const std::vector<std::string>& requirements, std::string& error)
{
    for (const std::string& r : requirements) {
        const std::string want = normalized_requirement_name(r);
        const bool        found = std::any_of(lock.packages.begin(), lock.packages.end(),
                                              [&](const LockedPackage& p) { return normalized_requirement_name(p.name) == want; });
        if (want.empty() || !found) {
            error = "the lock does not list '" + r + "'";
            return false;
        }
    }
    return true;
}

std::string lock_to_json(const DependencyLock& lock)
{
    json packages = json::array();
    for (const LockedPackage& p : lock.packages)
        packages.push_back({{"name", p.name}, {"version", p.version}, {"hashes", p.hashes}, {"line", p.line}});
    return json{{"version", lock.version},
                {"plugin_key", lock.plugin_key},
                {"fingerprint", lock.fingerprint},
                {"index_url", lock.index_url},
                {"packages", std::move(packages)}}
        .dump(2);
}

bool lock_from_json(const std::string& text, DependencyLock& out, std::string& error)
{
    out = DependencyLock{};
    try {
        const json j = json::parse(text);
        out.version     = j.at("version").get<int>();
        out.plugin_key  = j.at("plugin_key").get<std::string>();
        out.fingerprint = j.at("fingerprint").get<std::string>();
        out.index_url   = j.at("index_url").get<std::string>();
        for (const json& p : j.at("packages")) {
            LockedPackage pkg;
            pkg.name    = p.at("name").get<std::string>();
            pkg.version = p.at("version").get<std::string>();
            pkg.hashes  = p.at("hashes").get<std::vector<std::string>>();
            pkg.line    = p.at("line").get<std::string>();
            out.packages.push_back(std::move(pkg));
        }
    } catch (const std::exception& ex) {
        error = std::string("the lock cannot be read: ") + ex.what();
        return false;
    }
    return true;
}

fs::path lock_dir() { return fs::path(data_dir()) / "orca_plugins" / PLUGIN_DEPENDENCY_LOCKS_DIR; }

fs::path lock_path(const std::string& plugin_key) { return lock_dir() / (file_stem_for(plugin_key) + ".json"); }

bool load_trusted_lock(const std::string&              plugin_key,
                       const std::vector<std::string>& requirements,
                       const std::string&              fingerprint,
                       DependencyLock&                 out,
                       std::string&                    error)
{
    std::string text;
    if (!read_text(lock_path(plugin_key), text)) {
        error = "no lock";
        return false;
    }
    if (!lock_from_json(text, out, error))
        return false;
    if (out.version != k_lock_version || out.plugin_key != plugin_key || out.fingerprint != fingerprint || out.index_url != k_index_url) {
        error = "the lock was made for other requirements";
        return false;
    }
    if (out.packages.empty()) {
        error = "the lock is empty";
        return false;
    }
    std::vector<std::string> lines;
    for (const LockedPackage& p : out.packages) {
        if (!plugin_loader::validate_locked_requirements({p.line}, lines, error))
            return false;
        if (normalized_requirement_name(p.line) != normalized_requirement_name(p.name) || p.line.find("==" + p.version) == std::string::npos) {
            error = "the lock entry for '" + p.name + "' does not match its line";
            return false;
        }
    }
    return lock_covers_requirements(out, requirements, error);
}

void forget_declined(const std::string& plugin_key)
{
    boost::system::error_code ec;
    fs::remove(declined_path(plugin_key), ec);
}

bool was_declined(const std::string& plugin_key, const std::string& fingerprint)
{
    std::string text;
    if (!read_text(declined_path(plugin_key), text))
        return false;
    boost::algorithm::trim(text);
    return text == fingerprint;
}

bool install_plugin_dependencies(const PluginDescriptor& descriptor, std::string& error, const std::string& target_dir)
{
    const std::vector<std::string>& requirements = descriptor.dependencies;
    if (requirements.empty())
        return true;

    Resolver  resolver;
    Consent   consent;
    Installer installer;
    {
        std::lock_guard<std::mutex> lock(g_seam_mutex);
        resolver  = g_resolver;
        consent   = g_consent;
        installer = g_installer;
    }
    if (!installer)
        installer = [](const std::vector<std::string>& lines, const std::string& target, std::string& err) {
            return plugin_loader::install_packages(lines, err, target);
        };

    // Pinned and hashed: today's path, no prompt.
    if (requirements_are_locked(requirements))
        return installer(requirements, target_dir, error);

    // The plugin's strings are checked before uv sees them: no options (--index-url, -r, -e),
    // no URLs or paths, no line breaks.
    for (const std::string& r : requirements) {
        if (r.find_first_of(std::string("\r\n\0", 3)) != std::string::npos) {
            error = "Refused Python dependency: line breaks are not allowed";
            return false;
        }
    }
    if (!plugin_loader::validate_pep508_requirements(requirements, error))
        return false;

    const std::string plugin_name = display_name(descriptor);
    const std::string fingerprint = requirements_fingerprint(requirements, environment_tag());

    DependencyLock lock;
    std::string    lock_error;
    if (load_trusted_lock(descriptor.plugin_key, requirements, fingerprint, lock, lock_error)) {
        BOOST_LOG_TRIVIAL(info) << "Plugin " << descriptor.plugin_key << ": installing its Python packages from the approved lock";
        return installer(lock_lines(lock), target_dir, error);
    }
    boost::system::error_code ec;
    if (fs::exists(lock_path(descriptor.plugin_key), ec))
        BOOST_LOG_TRIVIAL(warning) << "Plugin " << descriptor.plugin_key << ": dependency lock not used (" << lock_error << ")";

    // No way to ask (no window, tests, closing): refuse as before, before any network.
    const bool can_ask = consent || gui_available();
    if (!can_ask) {
        std::vector<std::string> ignored;
        if (plugin_loader::validate_locked_requirements(requirements, ignored, error))
            error = "Python dependencies need the person's approval";
        return false;
    }
    if (was_declined(descriptor.plugin_key, fingerprint)) {
        // TRN %1% plugin name.
        error = GUI::format(_u8L("The Python packages for \"%1%\" were not approved. Enable the plugin again in Home > Plugins to review "
                                 "them."),
                            plugin_name);
        return false;
    }

    std::lock_guard<std::mutex> prompt_lock(g_prompt_mutex);
    std::string                 compiled;
    std::string                 resolve_error;
    const bool resolved = resolver ? resolver(requirements, compiled, resolve_error) : real_resolve(requirements, compiled, resolve_error);
    if (!resolved) {
        // TRN %1% plugin name, %2% why.
        error = GUI::format(_u8L("Could not resolve the Python packages for \"%1%\": %2%"), plugin_name, resolve_error);
        return false;
    }
    lock             = DependencyLock{};
    lock.plugin_key  = descriptor.plugin_key;
    lock.fingerprint = fingerprint;
    lock.index_url   = k_index_url;
    if (!parse_uv_compile_output(compiled, lock.packages, resolve_error) || !lock_covers_requirements(lock, requirements, resolve_error)) {
        error = GUI::format(_u8L("Could not resolve the Python packages for \"%1%\": %2%"), plugin_name, resolve_error);
        return false;
    }

    const bool approved = consent ? consent(plugin_name, lock) : real_consent(plugin_name, lock);
    if (!approved) {
        std::string ignored;
        write_text_atomic(declined_path(descriptor.plugin_key), fingerprint, ignored);
        // TRN %1% plugin name.
        error = GUI::format(_u8L("The Python packages for \"%1%\" were not approved, so the plugin was not loaded."), plugin_name);
        return false;
    }
    std::string write_error;
    if (!write_text_atomic(lock_path(descriptor.plugin_key), lock_to_json(lock), write_error)) {
        error = "Could not save the approved Python packages: " + write_error;
        return false;
    }
    forget_declined(descriptor.plugin_key);
    BOOST_LOG_TRIVIAL(info) << "Plugin " << descriptor.plugin_key << ": " << lock.packages.size() << " Python package(s) approved and locked";
    return installer(lock_lines(lock), target_dir, error);
}

void set_resolver_for_testing(Resolver resolver)
{
    std::lock_guard<std::mutex> lock(g_seam_mutex);
    g_resolver = std::move(resolver);
}

void set_consent_for_testing(Consent consent)
{
    std::lock_guard<std::mutex> lock(g_seam_mutex);
    g_consent = std::move(consent);
}

void set_installer_for_testing(Installer installer)
{
    std::lock_guard<std::mutex> lock(g_seam_mutex);
    g_installer = std::move(installer);
}

} // namespace Slic3r::plugin_deps
