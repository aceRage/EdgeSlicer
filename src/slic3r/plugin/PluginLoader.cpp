#include "PluginLoader.hpp"
#include "libslic3r/AsciiCtype.hpp"
#include "PluginDependencyLock.hpp"

// plugin_loader fills and tears down a Plugin, so it needs the complete type. The
// declaration lives with the registry that owns it; the dependency is .cpp-only, so the
// service header stays free of the manager.
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include "PluginManager.hpp"

#include "OrcaApiVersion.hpp"
#include "PluginConfig.hpp"
#include "PluginFsUtils.hpp"
#include "PluginPrivatePackages.hpp"
#include "PluginTrust.hpp"
#include "PythonInterpreter.hpp"
#include "PythonPluginBridge.hpp"
#include "ipc/PluginIpcProtocol.hpp"
#include "libslic3r/Utils.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/format.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/join.hpp>
#include <boost/filesystem.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/directory.hpp>
#include <boost/filesystem/file_status.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <slic3r/Utils/BoostProcessCompat.hpp>
#ifdef _WIN32
#include <boost/process/windows.hpp>
#endif
#include <boost/process/env.hpp>
#include "slic3r/plugin/PluginDescriptor.hpp"
#include <optional>
#include <vector>
#include <memory>
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include <cstddef>
#include <functional>
#include <system_error>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace Slic3r::plugin_loader {
namespace {

boost::filesystem::path canonical_or_absolute(const boost::filesystem::path& path)
{
    namespace fs = boost::filesystem;

    boost::system::error_code ec;
    fs::path                  resolved = fs::weakly_canonical(path, ec);
    if (!ec && !resolved.empty())
        return resolved;

    ec.clear();
    resolved = fs::absolute(path, ec);
    if (!ec && !resolved.empty())
        return resolved;

    return path;
}

std::string plugin_package_extension(const boost::filesystem::path& path)
{
    std::string ext = path.extension().string();
    boost::algorithm::to_lower(ext);
    return ext;
}

boost::filesystem::path local_plugin_root() { return boost::filesystem::path(data_dir()) / "orca_plugins"; }

boost::filesystem::path local_plugin_install_dir(const boost::filesystem::path& source_path, const PluginDescriptor& plugin_descriptor)
{
    // Wheels: install dir follows the package name (plugin_key), not the versioned
    // filename. Orca #17100: a wheel stem includes the version and would collide
    // across upgrades if used as the key or folder.
    const std::string ext = plugin_package_extension(source_path);
    if (ext == ".whl") {
        const std::string key = !plugin_descriptor.plugin_key.empty() ?
                                    plugin_descriptor.plugin_key :
                                    (!plugin_descriptor.name.empty() ? make_local_plugin_key(plugin_descriptor.name) :
                                                                       make_local_plugin_key(source_path.stem().string()));
        return local_plugin_root() / filesystem_safe_escape(key);
    }
    return local_plugin_root() / filesystem_safe_escape(source_path.filename().string());
}

void assign_local_plugin_key(PluginDescriptor& plugin_descriptor, const boost::filesystem::path& entry_file)
{
    const std::string ext = plugin_package_extension(entry_file);
    if (ext == ".whl" && !plugin_descriptor.name.empty())
        plugin_descriptor.plugin_key = make_local_plugin_key(plugin_descriptor.name);
    else
        plugin_descriptor.plugin_key = make_local_plugin_key(entry_file.stem().string());
}

bool read_local_plugin_package_metadata(const boost::filesystem::path& source_path, PluginDescriptor& plugin_descriptor, std::string& error)
{
    error.clear();

    const std::string ext = plugin_package_extension(source_path);
    if (ext != ".py" && ext != ".whl") {
        error = GUI::format(_u8L("Plugin package must be a .py or .whl file, got: %1%"), ext);
        return false;
    }

    bool ok = false;
    if (ext == ".whl")
        ok = read_wheel_plugin_metadata(source_path, plugin_descriptor, error);
    else
        ok = read_python_plugin_metadata(source_path, plugin_descriptor, error);

    if (!ok)
        return false;

    plugin_descriptor.cloud = std::nullopt;
    return true;
}

// on_unload() the first `lifecycle_count` capabilities — the ones that actually got on_load() —
// then drop them all.
//
void teardown_capabilities(std::vector<std::shared_ptr<PluginCapabilityInterface>>& capabilities, std::size_t lifecycle_count)
{
    if (capabilities.empty())
        return;

    if (!PythonInterpreter::instance().is_initialized()) {
        capabilities.clear();
        return;
    }

    PythonGILState gil;
    if (!gil) {
        capabilities.clear();
        return;
    }

    lifecycle_count = std::min(lifecycle_count, capabilities.size());
    for (std::size_t index = 0; index < lifecycle_count; ++index) {
        const auto& capability = capabilities[index];
        if (!capability)
            continue;
        try {
            capability->on_unload();
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": Plugin on_unload failed: " << ex.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << ": Plugin on_unload failed";
        }
    }
    capabilities.clear();
}

// Where the plugin's wheels are unpacked: its storage folder in the sandboxed helper. In a helper without
// the sandbox and in EdgeSlicer itself (`app_folder`) its private packages folder: a sandboxed helper can
// write to the storage folder, so what runs with the user's rights must not be imported from there.
// Unpacked afresh for every import.
std::string wheel_extract_root(const PluginDescriptor& descriptor, const std::string& app_folder)
{
    if (!app_folder.empty())
        return app_folder;
    if (const std::string own = plugin_ipc::child_private_folder(); !own.empty())
        return own;
    try {
        return PluginManager::instance().get_storage_dir(descriptor.plugin_key);
    } catch (...) {}
    return {};
}

// The plugin is a wheel, or has wheels next to its entry file.
bool brings_wheels(const PluginDescriptor& descriptor)
{
    namespace fs = boost::filesystem;
    const fs::path entry_path(descriptor.entry_path);
    if (entry_path.extension() == ".whl")
        return true;
    const fs::path            plugin_dir = entry_path.has_extension() ? entry_path.parent_path() : entry_path;
    boost::system::error_code ec;
    for (fs::directory_iterator it(plugin_dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().extension() == ".whl")
            return true;
    return false;
}

// Add every .whl sitting next to the plugin entry file to sys.path, extracting it first.
bool add_wheel_dependencies_to_sys_path(const PluginDescriptor&   descriptor,
                                        const std::string&        app_folder,
                                        std::vector<std::string>& plugin_paths,
                                        std::string&              error)
{
    namespace fs = boost::filesystem;

    const fs::path entry_path(descriptor.entry_path);
    const fs::path plugin_dir = entry_path.has_extension() ? entry_path.parent_path() : entry_path;
    if (!fs::exists(plugin_dir) || !fs::is_directory(plugin_dir))
        return true;

    PythonInterpreter& interpreter = PythonInterpreter::instance();
    for (fs::directory_iterator it(plugin_dir); it != fs::directory_iterator(); ++it) {
        if (!fs::is_regular_file(it->status()) || it->path().extension() != ".whl")
            continue;
        // Skip the entry file itself — it is loaded by its own path.
        if (it->path() == entry_path)
            continue;

        const std::string         root         = wheel_extract_root(descriptor, app_folder);
        const fs::path            extract_root = (root.empty() ? plugin_dir : fs::path(root)) / "__whl_extracted__";
        const fs::path            dep_dir      = extract_root / it->path().stem().string();
        boost::system::error_code ec;
        fs::remove_all(dep_dir, ec);
        if (boost::system::error_code left_ec; fs::symlink_status(dep_dir, left_ec).type() != fs::file_not_found) {
            error = GUI::format(_u8L("Files left over from an earlier run of the plugin could not be deleted: %1%"), dep_dir.string());
            return false;
        }
        std::string extract_error;
        if (!extract_zip_to_directory(it->path(), dep_dir, extract_error)) {
            // TRN %1% is the dependency file, %2% the error detail.
            error = GUI::format(_u8L("Failed to extract plugin .whl dependency %1%: %2%"), it->path().string(), extract_error);
            return false;
        }

        std::string syspath_error;
        if (!interpreter.add_plugin_sys_path(dep_dir.string(), syspath_error)) {
            error = GUI::format(_u8L("Failed to add .whl dependency to sys.path: %1%"), syspath_error);
            return false;
        }
        plugin_paths.push_back(dep_dir.string());
    }

    return true;
}

PyObject* import_plugin_module(const PluginDescriptor&   descriptor,
                               const std::string&        app_folder,
                               std::vector<std::string>& plugin_paths,
                               std::vector<std::string>& plugin_modules,
                               std::string&              error)
{
    PythonInterpreter& interpreter = PythonInterpreter::instance();

    if (descriptor.entry_package.empty())
        return interpreter.load_module_from_file(descriptor.entry_path, error, &plugin_paths, &plugin_modules);

    if (boost::filesystem::path(descriptor.entry_path).extension() == ".whl") {
        return interpreter.load_module_from_whl(descriptor.entry_path, descriptor.entry_package, error, &plugin_paths, &plugin_modules,
                                                wheel_extract_root(descriptor, app_folder));
    }

    return interpreter.load_module_from_directory(descriptor.entry_path, descriptor.entry_package, error, &plugin_paths, &plugin_modules);
}

std::string plugin_module_name(const PluginDescriptor& descriptor)
{
    if (!descriptor.entry_package.empty())
        return descriptor.entry_package;
    return boost::filesystem::path(descriptor.entry_path).stem().string();
}

bool is_ws(char c) { return c == ' ' || c == '\t'; }

void skip_ws(const std::string& s, size_t& i)
{
    while (i < s.size() && is_ws(s[i]))
        ++i;
}

bool is_letter_or_digit(char c) { return Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)) != 0; }

bool starts_with_at(const std::string& s, size_t i, const char* lit)
{
    const size_t n = std::strlen(lit);
    return i + n <= s.size() && s.compare(i, n, lit) == 0;
}

// PEP 508 identifier = letterOrDigit identifier_end*, identifier_end = letterOrDigit | (('.'|'_'|'-')* letterOrDigit)
bool parse_identifier(const std::string& s, size_t& i)
{
    if (i >= s.size() || !is_letter_or_digit(s[i]))
        return false;
    ++i;
    while (i < s.size()) {
        if (is_letter_or_digit(s[i])) {
            ++i;
            continue;
        }
        if (s[i] != '.' && s[i] != '_' && s[i] != '-')
            break;
        size_t j = i;
        while (j < s.size() && (s[j] == '.' || s[j] == '_' || s[j] == '-'))
            ++j;
        if (j >= s.size() || !is_letter_or_digit(s[j]))
            break;
        i = j + 1;
    }
    return true;
}

bool parse_extras(const std::string& s, size_t& i)
{
    if (i >= s.size() || s[i] != '[')
        return true;
    ++i;
    skip_ws(s, i);
    if (!parse_identifier(s, i))
        return false;
    for (;;) {
        skip_ws(s, i);
        if (i < s.size() && s[i] == ',') {
            ++i;
            skip_ws(s, i);
            if (!parse_identifier(s, i))
                return false;
            continue;
        }
        break;
    }
    skip_ws(s, i);
    if (i >= s.size() || s[i] != ']')
        return false;
    ++i;
    return true;
}

bool parse_version_cmp(const std::string& s, size_t& i)
{
    static const char* const ops[] = {"===", "<=", ">=", "==", "~=", "!=", "<", ">"};
    for (const char* op : ops) {
        if (starts_with_at(s, i, op)) {
            i += std::strlen(op);
            return true;
        }
    }
    return false;
}

bool parse_version(const std::string& s, size_t& i)
{
    auto is_ver_char = [](char c) { return is_letter_or_digit(c) || c == '-' || c == '_' || c == '.' || c == '*' || c == '+' || c == '!'; };
    if (i >= s.size() || !is_ver_char(s[i]))
        return false;
    while (i < s.size() && is_ver_char(s[i]))
        ++i;
    return true;
}

bool parse_version_one(const std::string& s, size_t& i)
{
    if (!parse_version_cmp(s, i))
        return false;
    skip_ws(s, i);
    return parse_version(s, i);
}

bool parse_version_many(const std::string& s, size_t& i)
{
    if (!parse_version_one(s, i))
        return false;
    for (;;) {
        const size_t save = i;
        skip_ws(s, i);
        if (i < s.size() && s[i] == ',') {
            ++i;
            skip_ws(s, i);
            if (!parse_version_one(s, i))
                return false;
            continue;
        }
        i = save;
        return true;
    }
}

bool parse_versionspec(const std::string& s, size_t& i)
{
    const size_t save = i;
    skip_ws(s, i);
    if (i < s.size() && s[i] == '(') {
        ++i;
        skip_ws(s, i);
        if (!parse_version_many(s, i))
            return false;
        skip_ws(s, i);
        if (i >= s.size() || s[i] != ')')
            return false;
        ++i;
        return true;
    }
    if (parse_version_cmp(s, i)) {
        i = save;
        skip_ws(s, i);
        return parse_version_many(s, i);
    }
    i = save;
    return true;
}

bool parse_quoted(const std::string& s, size_t& i)
{
    if (i >= s.size() || (s[i] != '"' && s[i] != '\''))
        return false;
    const char q = s[i++];
    while (i < s.size()) {
        if (s[i] == q) {
            ++i;
            return true;
        }
        if (s[i] == '\\' && i + 1 < s.size()) {
            i += 2;
            continue;
        }
        if (s[i] == '\n' || s[i] == '\r')
            return false;
        ++i;
    }
    return false;
}

bool parse_marker_var(const std::string& s, size_t& i)
{
    // Longest match; dotted names (os.name) before the un-dotted form.
    static const char* const vars[] = {
        "python_full_version",
        "python_version",
        "platform_python_implementation",
        "platform.python_implementation",
        "python_implementation",
        "implementation_version",
        "implementation_name",
        "platform_release",
        "platform_system",
        "platform_version",
        "platform.version",
        "platform_machine",
        "platform.machine",
        "sys_platform",
        "sys.platform",
        "os_name",
        "os.name",
        "extra",
    };
    size_t best = 0;
    for (const char* v : vars) {
        const size_t n = std::strlen(v);
        if (n > best && starts_with_at(s, i, v) && (i + n == s.size() || !is_letter_or_digit(s[i + n])))
            best = n;
    }
    if (best == 0)
        return false;
    i += best;
    return true;
}

bool parse_marker_op(const std::string& s, size_t& i)
{
    skip_ws(s, i);
    if (starts_with_at(s, i, "not") && (i + 3 == s.size() || !is_letter_or_digit(s[i + 3]))) {
        size_t j = i + 3;
        skip_ws(s, j);
        if (starts_with_at(s, j, "in") && (j + 2 == s.size() || !is_letter_or_digit(s[j + 2]))) {
            i = j + 2;
            return true;
        }
        return false;
    }
    if (starts_with_at(s, i, "in") && (i + 2 == s.size() || !is_letter_or_digit(s[i + 2]))) {
        i += 2;
        return true;
    }
    static const char* const ops[] = {"===", "<=", ">=", "==", "~=", "!=", "<", ">"};
    for (const char* op : ops) {
        if (starts_with_at(s, i, op)) {
            i += std::strlen(op);
            return true;
        }
    }
    return false;
}

bool parse_marker(const std::string& s, size_t& i);

bool parse_marker_atom(const std::string& s, size_t& i)
{
    skip_ws(s, i);
    if (i < s.size() && s[i] == '(') {
        ++i;
        if (!parse_marker(s, i))
            return false;
        skip_ws(s, i);
        if (i >= s.size() || s[i] != ')')
            return false;
        ++i;
        return true;
    }
    const size_t save = i;
    if (parse_marker_var(s, i)) {
        if (!parse_marker_op(s, i))
            return false;
        skip_ws(s, i);
        return parse_quoted(s, i);
    }
    i = save;
    if (!parse_quoted(s, i))
        return false;
    if (!parse_marker_op(s, i))
        return false;
    skip_ws(s, i);
    return parse_marker_var(s, i);
}

bool parse_marker_and(const std::string& s, size_t& i)
{
    if (!parse_marker_atom(s, i))
        return false;
    for (;;) {
        const size_t save = i;
        skip_ws(s, i);
        if (starts_with_at(s, i, "and") && (i + 3 == s.size() || !is_letter_or_digit(s[i + 3]))) {
            i += 3;
            if (!parse_marker_atom(s, i))
                return false;
            continue;
        }
        i = save;
        return true;
    }
}

bool parse_marker(const std::string& s, size_t& i)
{
    if (!parse_marker_and(s, i))
        return false;
    for (;;) {
        const size_t save = i;
        skip_ws(s, i);
        if (starts_with_at(s, i, "or") && (i + 2 == s.size() || !is_letter_or_digit(s[i + 2]))) {
            i += 2;
            if (!parse_marker_and(s, i))
                return false;
            continue;
        }
        i = save;
        return true;
    }
}

// uv and the bundled python need a working PATH, TLS, temp, cache, and locale. Drop the rest of
// the parent environment so plugin-declared install does not inherit tokens, AWS keys, PYTHONPATH,
// VIRTUAL_ENV, or similar.
const char* const k_uv_env_keep[] = {
    "PATH",
    "HOME",
    "USER",
    "LOGNAME",
    "TMPDIR",
    "TEMP",
    "TMP",
    "LANG",
    "LC_ALL",
    "LC_CTYPE",
    "LC_MESSAGES",
    "SSL_CERT_FILE",
    "SSL_CERT_DIR",
    "REQUESTS_CA_BUNDLE",
    "CURL_CA_BUNDLE",
    "APPDATA",
    "LOCALAPPDATA",
    "XDG_CACHE_HOME",
    "HTTP_PROXY",
    "HTTPS_PROXY",
    "NO_PROXY",
    "http_proxy",
    "https_proxy",
    "no_proxy",
    "ALL_PROXY",
    "all_proxy",
    "LD_LIBRARY_PATH",
    "DYLD_LIBRARY_PATH",
    "DYLD_FALLBACK_LIBRARY_PATH",
#ifdef _WIN32
    "SYSTEMROOT",
    "SystemRoot",
    "WINDIR",
    "windir",
    "COMSPEC",
    "ComSpec",
    "PATHEXT",
    "USERPROFILE",
    "HOMEDRIVE",
    "HOMEPATH",
    "USERNAME",
    "SystemDrive",
#endif
};

boost::process::environment uv_child_environment()
{
    namespace process = boost::process;
    // Default-constructed environment copies the parent; drop it so uv sees only the keep-list.
    process::environment env;
    env.clear();
    for (const char* key : k_uv_env_keep) {
        if (const char* v = std::getenv(key))
            env[key] = v;
    }
    return env;
}

// PEP 508 name, or the URL after `@`. Extras, version specifiers, and environment markers
// are ignored so `evil.whl; python_version>'3'` is judged as `evil.whl`, not the whole token.
std::string pep508_name_or_url(const std::string& trimmed)
{
    size_t i = 0;
    if (!parse_identifier(trimmed, i))
        return trimmed;
    const std::string name = trimmed.substr(0, i);
    skip_ws(trimmed, i);
    if (!parse_extras(trimmed, i))
        return name;
    skip_ws(trimmed, i);
    if (i < trimmed.size() && trimmed[i] == '@') {
        ++i;
        skip_ws(trimmed, i);
        size_t url_end  = trimmed.size();
        bool   in_quote = false;
        char   q        = '\0';
        for (size_t k = i; k < trimmed.size(); ++k) {
            const char c = trimmed[k];
            if (in_quote) {
                if (c == '\\' && k + 1 < trimmed.size()) {
                    ++k;
                    continue;
                }
                if (c == q)
                    in_quote = false;
                continue;
            }
            if (c == '"' || c == '\'') {
                in_quote = true;
                q        = c;
                continue;
            }
            if (c == ';') {
                url_end = k;
                break;
            }
        }
        while (url_end > i && is_ws(trimmed[url_end - 1]))
            --url_end;
        if (url_end > i)
            return trimmed.substr(i, url_end - i);
    }
    return name;
}

bool has_archive_suffix(const std::string& token)
{
    std::string lower = token;
    boost::algorithm::to_lower(lower);
    static const char* const suffixes[] = {".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst", ".tgz", ".whl", ".zip", ".egg", ".tar"};
    for (const char* suffix : suffixes) {
        const size_t n = std::strlen(suffix);
        if (lower.size() >= n && lower.compare(lower.size() - n, n, suffix) == 0)
            return true;
    }
    return false;
}

// Refuse local files uv would otherwise install: path separators, and archive suffixes on the
// parsed PEP 508 name/URL so `numpy-1.26.0-py3-none-any.whl` is not treated as `numpy` and
// `evil.whl; python_version>'3'` is not treated as a named requirement with a marker.
// URL / direct references (`://`) stay a generic PEP 508 refusal — they are not local files.
bool is_archive_or_path_requirement(const std::string& trimmed)
{
    if (trimmed.find("://") != std::string::npos)
        return false;

    if (trimmed.find('/') != std::string::npos || trimmed.find('\\') != std::string::npos)
        return true;

    return has_archive_suffix(pep508_name_or_url(trimmed));
}

} // namespace

std::vector<std::string> uv_install_args(const std::string& python_executable,
                                         const std::string& target_dir,
                                         const std::string& requirements_file,
                                         bool               own_copies)
{
    std::vector<std::string> args = {"pip",           "install",          "--no-config",       "--python",
                                     python_executable, "--no-python-downloads", "--target",   target_dir,
                                     "--only-binary", ":all:",            "--require-hashes"};
    if (own_copies)
        args.insert(args.end(), {"--link-mode", "copy"});
    args.insert(args.end(), {"--index-url", "https://pypi.org/simple", "-r", requirements_file});
    return args;
}

std::vector<std::string> uv_compile_args(const std::string& python_executable,
                                         const std::string& requirements_file,
                                         const std::string& output_file)
{
    return {"pip",           "compile",          "--no-config",       "--python",
            python_executable, "--no-python-downloads", "--only-binary", ":all:",
            "--generate-hashes", "--no-header",      "--no-annotate",
            "--index-url",   "https://pypi.org/simple", "--quiet",     "-o",
            output_file,     requirements_file};
}

namespace {

bool is_sha256_hash_option(const std::string& token)
{
    static const std::string prefix = "--hash=sha256:";
    if (token.size() != prefix.size() + 64 || token.compare(0, prefix.size(), prefix) != 0)
        return false;
    for (size_t i = prefix.size(); i < token.size(); ++i) {
        const char c = token[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')))
            return false;
    }
    return true;
}

// The version specifier of a PEP 508 requirement is exactly one "==<version>" with no wildcard.
bool is_exact_pin(const std::string& requirement)
{
    std::string spec = requirement.substr(0, requirement.find(';'));
    const size_t eq  = spec.find("==");
    if (eq == std::string::npos || spec.find("===") != std::string::npos)
        return false;
    if (spec.find_first_of("<>!~,*", 0) != std::string::npos)
        return false;
    if (spec.find("==", eq + 2) != std::string::npos)
        return false;
    std::string version = spec.substr(eq + 2);
    version.erase(std::remove_if(version.begin(), version.end(), [](char c) { return c == ' ' || c == '\t' || c == ')'; }),
                  version.end());
    return !version.empty();
}

} // namespace

bool validate_locked_requirements(const std::vector<std::string>& pkgs,
                                  std::vector<std::string>&       requirement_lines,
                                  std::string&                    error)
{
    requirement_lines.clear();
    for (const std::string& pkg : pkgs) {
        if (pkg.find('\0') != std::string::npos || pkg.find('\n') != std::string::npos || pkg.find('\r') != std::string::npos) {
            error = "Refused Python dependency: line breaks are not allowed";
            return false;
        }
        const size_t      hash_at     = pkg.find(" --hash=");
        const std::string requirement = pkg.substr(0, hash_at);
        if (!validate_pep508_requirements({requirement}, error))
            return false;
        std::vector<std::string> hashes;
        if (hash_at != std::string::npos) {
            std::istringstream tokens(pkg.substr(hash_at));
            std::string        token;
            while (tokens >> token) {
                if (!is_sha256_hash_option(token)) {
                    error = "Refused Python dependency '" + requirement + "': only --hash=sha256:<64 hex digits> may follow it";
                    return false;
                }
                hashes.push_back(token);
            }
        }
        if (!is_exact_pin(requirement) || hashes.empty()) {
            error = "Refused Python dependency '" + requirement +
                    "': dependencies must be pinned to one exact version with a SHA-256 hash of the wheel, "
                    "e.g. name==1.2.3 --hash=sha256:<64 hex digits>";
            return false;
        }
        std::string line = requirement;
        boost::algorithm::trim(line);
        for (const std::string& h : hashes)
            line += " " + h;
        requirement_lines.push_back(std::move(line));
    }
    return true;
}

bool uv_child_environment_keeps(const char* key)
{
    if (key == nullptr || *key == '\0')
        return false;
    for (const char* k : k_uv_env_keep)
        if (std::strcmp(k, key) == 0)
            return true;
    return false;
}

bool is_pep508_requirement(const std::string& requirement)
{
    if (requirement.find('\0') != std::string::npos || requirement.find('\n') != std::string::npos ||
        requirement.find('\r') != std::string::npos)
        return false;

    size_t start = 0;
    size_t end   = requirement.size();
    while (start < end && is_ws(requirement[start]))
        ++start;
    while (end > start && is_ws(requirement[end - 1]))
        --end;
    if (start == end)
        return false;

    const std::string s = requirement.substr(start, end - start);
    if (s.front() == '-')
        return false;
    if (is_archive_or_path_requirement(s))
        return false;

    size_t i = 0;
    if (!parse_identifier(s, i))
        return false;
    skip_ws(s, i);
    if (!parse_extras(s, i))
        return false;
    skip_ws(s, i);
    if (!parse_versionspec(s, i))
        return false;
    skip_ws(s, i);
    if (i < s.size() && s[i] == ';') {
        ++i;
        if (!parse_marker(s, i))
            return false;
        skip_ws(s, i);
    }
    return i == s.size();
}

bool validate_pep508_requirements(const std::vector<std::string>& pkgs, std::string& error)
{
    for (const std::string& pkg : pkgs) {
        if (is_pep508_requirement(pkg))
            continue;

        size_t start = 0;
        size_t end   = pkg.size();
        while (start < end && is_ws(pkg[start]))
            ++start;
        while (end > start && is_ws(pkg[end - 1]))
            --end;
        if (start == end) {
            error = "Refused Python dependency: empty requirement";
            return false;
        }
        const std::string trimmed = pkg.substr(start, end - start);
        if (trimmed.front() == '-') {
            error = "Refused Python dependency '" + trimmed + "': installer options are not allowed";
            return false;
        }
        if (is_archive_or_path_requirement(trimmed)) {
            error = "Refused Python dependency '" + trimmed +
                    "': archive and path-style names (.whl, .tar.gz, .zip, paths) are not allowed";
            return false;
        }
        error = "Refused Python dependency '" + trimmed +
                "': not a valid PEP 508 requirement (name, optional extras, version specifiers, markers)";
        return false;
    }
    return true;
}

void unload(Plugin& plugin)
{
    // Dropping the capabilities drops their state with them; the user's enable choices survive in
    // the .install_state.json sidecar, which the next load seeds from.
    teardown_capabilities(plugin.capabilities, plugin.capabilities.size());
    plugin.release_module();
}

bool load(const PluginDescriptor&                          descriptor,
          bool                                             skip_deps,
          const std::vector<std::string>&                  capabilities_to_enable,
          const std::function<std::string(const Plugin&)>& registry_precheck,
          Plugin&                                          out,
          std::string&                                     error,
          bool*                                            registration_failed)
{
    error.clear();
    out = Plugin{};
    if (registration_failed != nullptr)
        *registration_failed = false;

    BOOST_LOG_TRIVIAL(info) << "[plugin_loader::load] START plugin=" << descriptor.plugin_key << " thread=" << std::this_thread::get_id();

    PythonInterpreter& interpreter = PythonInterpreter::instance();
    if (!interpreter.is_initialized()) {
        error = GUI::format(_u8L("Python interpreter not initialized: %1%"), interpreter.last_error());
        return false;
    }

    if (!descriptor.is_metadata_valid()) {
        error = GUI::format(_u8L("Plugin manifest is invalid: %1%"), descriptor.plugin_key);
        if (descriptor.has_error())
            error += " - " + descriptor.normalized_error();
        return false;
    }

    std::string api_error;
    if (!orca_api_version_supported(descriptor.required_orca_api, api_error)) {
        error = api_error;
        return false;
    }

    // Serialize the entire load sequence — only one thread may run it at a time. This prevents
    // sys.path / sys.modules races when two plugins share the same entry-point filename (e.g.
    // plugin.py), and keeps the caller's check-then-commit of the registry free of an interleaved
    // load (which could otherwise force a wasted on_load/on_unload rollback). install_packages()
    // has a 120s timeout so this cannot block indefinitely.
    static std::mutex           load_serializer;
    std::lock_guard<std::mutex> load_lock(load_serializer);

    // A sidecar whose contents do not parse (cut short by a crash, or broken by a hand edit) would
    // make every writer refuse it, so a plugin that declares permissions could never load and no
    // grant or capability choice could be saved. Set it aside before any plugin code runs, so this
    // load treats the plugin as having no sidecar: request_permissions asks again and the on-load
    // writer creates a fresh one, as for a new plugin. The old bytes stay beside it for manual
    // recovery, and the denied-filename prefix keeps the backup out of the plugin's reach too.
    // Anything else at the sidecar path (a link, a directory, a file that cannot be opened or read
    // in full) is left alone, so its writers keep refusing.
    if (!descriptor.plugin_root.empty()) {
        std::lock_guard<std::mutex>   state_lock(install_state_mutex());
        const boost::filesystem::path plugin_root(descriptor.plugin_root);
        PluginInstallState            unused_state;
        bool                          malformed = false;
        if (read_install_state_status(plugin_root, unused_state, &malformed) == InstallStateReadStatus::Unreadable && malformed) {
            const std::string sidecar = (plugin_root / INSTALL_STATE_FILE).string();
            const std::string backup  = sidecar + ".corrupt";
            if (const std::error_code ec = rename_file(sidecar, backup))
                BOOST_LOG_TRIVIAL(warning) << "[plugin_loader::load] Cannot set aside unparsable " << sidecar << ": " << ec.message();
            else
                BOOST_LOG_TRIVIAL(warning) << "[plugin_loader::load] Install state of " << descriptor.plugin_key
                                           << " could not be parsed; moved it to " << backup << " and starting fresh";
        }
    }

    Plugin plugin;
    plugin.descriptor  = descriptor;
    plugin.module_name = plugin_module_name(descriptor);

    const boost::filesystem::path import_root = !descriptor.plugin_root.empty() ?
                                                    boost::filesystem::path(descriptor.plugin_root) :
                                                    boost::filesystem::path(descriptor.entry_path).parent_path();
    // Nothing Python would import but the tree hash skips (__pycache__, an old extract folder) may stay.
    // The sandboxed helper has the folder read-only: EdgeSlicer did this before it sent the load.
    if (std::string left; !discard_stale_plugin_import_artifacts(import_root, left) &&
                          (!plugin_ipc::in_child_process() || plugin_ipc::child_unconfined())) {
        error = GUI::format(_u8L("Files left over from an earlier run of the plugin could not be deleted: %1%"), left);
        return false;
    }

    if (!skip_deps) {
        // Into the shared folder, for its scripts and post-process steps: they run in the sandboxed helper.
        std::string pkg_install_error;
        if (!plugin_deps::install_plugin_dependencies(descriptor, pkg_install_error)) {
            error = GUI::format(_u8L("Failed to install plugin dependencies: %1%"), pkg_install_error);
            return false;
        }
    }

    // This import, when it runs in EdgeSlicer itself, has the user's rights: it never uses the shared
    // folder, where any other plugin's requirement can put a module, but a folder of the plugin's own
    // (PluginPrivatePackages.hpp). Without that folder the plugin is not loaded.
    std::string app_folder;
    std::string app_packages;
    if (!plugin_ipc::in_child_process() && (!descriptor.dependencies.empty() || brings_wheels(descriptor))) {
        std::string       own_error;
        const std::string hash = plugin_trust::sha256_plugin_tree(import_root, own_error);
        if (hash.empty() || !plugin_private::prepare_for_app(descriptor, import_root, hash,
                                                             /*install=*/!skip_deps && !descriptor.dependencies.empty(), own_error)) {
            error = GUI::format(_u8L("Failed to install plugin dependencies: %1%"), own_error);
            return false;
        }
        app_folder = plugin_private::folder(descriptor.plugin_key, hash, plugin_private::Use::App).string();
        if (!descriptor.dependencies.empty()) {
            app_packages = plugin_private::packages_dir(descriptor.plugin_key, hash, plugin_private::Use::App).string();
            if (!plugin_private::ready(descriptor.plugin_key, hash, plugin_private::Use::App))
                BOOST_LOG_TRIVIAL(warning) << "[plugin_loader::load] plugin=" << descriptor.plugin_key
                                           << " loads in EdgeSlicer without its Python packages: they are not installed for this version of it";
        }
    }

    PythonPluginBridge& bridge = PythonPluginBridge::instance();
    bridge.begin_plugin_capture(descriptor.entry_path);

    std::string wheel_error;
    if (!add_wheel_dependencies_to_sys_path(descriptor, app_folder, plugin.plugin_sys_paths, wheel_error)) {
        bridge.cancel_plugin_capture(descriptor.entry_path);
        error = std::move(wheel_error);
        return false;
    }

    interpreter.invalidate_plugin_bytecode_caches(import_root.string());

    // Behind the standard library, as in the helpers.
    if (std::string path_error; !app_packages.empty() && !interpreter.add_plugin_sys_path(app_packages, path_error, /*append=*/true)) {
        bridge.cancel_plugin_capture(descriptor.entry_path);
        error = GUI::format(_u8L("Failed to install plugin dependencies: %1%"), path_error);
        return false;
    }

    std::string load_error;
    PyObject*   module = import_plugin_module(descriptor, app_folder, plugin.plugin_sys_paths, plugin.plugin_modules, load_error);
    // Taken off sys.path with the plugin. Named only now: the modules under the paths named before the
    // import leave sys.modules at unload, and many compiled packages cannot be imported twice in one process.
    if (!app_packages.empty())
        plugin.plugin_sys_paths.push_back(app_packages);
    if (module == nullptr) {
        bridge.cancel_plugin_capture(descriptor.entry_path);
        error = GUI::format(_u8L("Failed to load plugin module: %1%"), load_error);
        return false;
    }

    // From here on the module reference is owned by `plugin`: every failure path below returns and
    // lets ~Plugin release it.
    plugin.module = module;

    // finalize_plugin_capture runs the module's @orca.plugin package class register_capabilities()
    // (while the active plugin key is set), then instantiates each registered capability and caches
    // its get_name(). Returns one entry per capability.
    std::string bridge_error;
    auto        capabilities_found = bridge.finalize_plugin_capture(descriptor.entry_path, descriptor.plugin_key, bridge_error);
    if (!bridge_error.empty()) {
        capabilities_found.clear();
        error = GUI::format(_u8L("Plugin registration failed: %1%"), bridge_error);
        if (registration_failed != nullptr)
            *registration_failed = true;
        return false;
    }
    if (capabilities_found.empty()) {
        error = _u8L("Plugin module did not register any capabilities");
        return false;
    }

    plugin.descriptor.clear_error();

    // The user's per-capability enable choices live in the sidecar — the only durable record, since
    // a capability has no state (and no existence) while the package is not loaded.
    PluginInstallState install_state;
    bool               have_install_state = false;
    {
        std::lock_guard<std::mutex> state_lock(install_state_mutex());
        have_install_state = !descriptor.plugin_root.empty() &&
                             read_install_state(boost::filesystem::path(descriptor.plugin_root), install_state);
    }

    // get_name()/get_type() are read exactly once — here, under the GIL this block already holds —
    // and cached on the capability, which is the only place capability state lives.
    std::unordered_map<PluginCapabilityType, std::unordered_set<std::string>> seen_capabilities;
    std::vector<std::shared_ptr<PluginCapabilityInterface>>                   capabilities;
    capabilities.reserve(capabilities_found.size());
    std::string materialization_error;

    {
        PythonGILState gil;
        if (!gil) {
            materialization_error = "Python interpreter is shutting down";
        } else {
            try {
                for (auto& found : capabilities_found) {
                    if (!found.instance) {
                        materialization_error = "Plugin capability instance is null";
                        break;
                    }

                    std::shared_ptr<PluginCapabilityInterface> instance = std::move(found.instance);
                    const PluginCapabilityType                 type     = instance->get_type();

                    // An empty request restores the sidecar state (or enables capabilities by
                    // default). An explicit request overrides the sidecar for that capability;
                    // all other capabilities retain their persisted state.
                    const bool explicitly_requested = std::find(capabilities_to_enable.begin(), capabilities_to_enable.end(), found.name) !=
                                                      capabilities_to_enable.end();
                    bool enabled = capabilities_to_enable.empty() || explicitly_requested;
                    if (have_install_state && !explicitly_requested) {
                        for (const auto& [cap_name, cap_enabled] : install_state.capabilities) {
                            if (cap_name == found.name) {
                                enabled = cap_enabled;
                                break;
                            }
                        }
                    }

                    if (!seen_capabilities[type].insert(found.name).second) {
                        // TRN %1% is the capability name, %2% the capability type (e.g. Script).
                        materialization_error = GUI::format(_u8L("Plugin declares duplicate capability '%1%' for type %2%"), found.name,
                                                            PluginConfig::capability_type_label(type));
                        break;
                    }

                    instance->set_audit_plugin_key(descriptor.plugin_key);
                    instance->set_resolved_identity(found.name, type);
                    instance->set_enabled(enabled);

                    // Cache has_config_ui() once, under this same GIL, so the GUI can pick the
                    // capability's custom UI vs. the host JSON editor without touching Python. It is
                    // optional and plugin-authored: a raising or non-bool override only costs this
                    // capability its custom UI, so it is caught locally rather than failing the load.
                    try {
                        instance->set_config_ui_available(instance->has_config_ui());
                    } catch (const std::exception& ex) {
                        BOOST_LOG_TRIVIAL(warning)
                            << "Plugin capability '" << found.name << "' of plugin '" << descriptor.plugin_key
                            << "': has_config_ui() failed (" << ex.what() << "); falling back to the default JSON editor";
                        instance->set_config_ui_available(false);
                    }

                    capabilities.push_back(std::move(instance));
                }
            } catch (const std::exception& ex) {
                materialization_error = GUI::format(_u8L("Plugin capability materialization failed: %1%"), ex.what());
            } catch (...) {
                materialization_error = _u8L("Plugin capability materialization failed");
            }
        }

        if (!materialization_error.empty()) {
            capabilities.clear();
            capabilities_found.clear();
        }
    }
    if (!materialization_error.empty()) {
        error = std::move(materialization_error);
        return false;
    }
    capabilities_found.clear();

    plugin.capabilities = std::move(capabilities);

    // Let the caller reject the load against its registry BEFORE on_load() runs, so a duplicate
    // package or a capability-name collision costs no on_load/on_unload cycle.
    if (registry_precheck) {
        std::string precheck_error = registry_precheck(plugin);
        if (!precheck_error.empty()) {
            teardown_capabilities(plugin.capabilities, 0);
            error = std::move(precheck_error);
            return false;
        }
    }

    // lifecycle_count is incremented BEFORE on_load(), so a capability whose on_load() throws
    // still gets its on_unload().
    std::size_t lifecycle_count = 0;
    try {
        PythonGILState gil;
        if (!gil)
            throw std::runtime_error("Python interpreter is shutting down");
        for (const auto& capability : plugin.capabilities) {
            ++lifecycle_count;
            capability->on_load();
        }
    } catch (const std::exception& ex) {
        teardown_capabilities(plugin.capabilities, lifecycle_count);
        // TRN on_load is the name of the plugin's startup function; keep it untranslated.
        error = GUI::format(_u8L("Plugin on_load failed: %1%"), ex.what());
        return false;
    } catch (...) {
        teardown_capabilities(plugin.capabilities, lifecycle_count);
        error = _u8L("Plugin on_load failed");
        return false;
    }

    out = std::move(plugin);

    BOOST_LOG_TRIVIAL(info) << "[plugin_loader::load] SUCCESS plugin=" << descriptor.plugin_key << " thread=" << std::this_thread::get_id();
    return true;
}

bool refuse_new_startup_hooks(const std::string& target_dir, const std::vector<std::string>& hooks_before, std::string& error)
{
    namespace fs = boost::filesystem;
    std::vector<std::string> added;
    for (const std::string& name : PythonInterpreter::find_startup_hook_files(target_dir))
        if (std::find(hooks_before.begin(), hooks_before.end(), name) == hooks_before.end())
            added.push_back(name);
    if (added.empty())
        return true;
    for (const std::string& name : added) {
        boost::system::error_code rm_ec;
        fs::remove_all(fs::path(target_dir) / name, rm_ec);
        if (rm_ec)
            BOOST_LOG_TRIVIAL(error) << "Could not remove the Python start-up hook " << name << ": " << rm_ec.message();
    }
    error = "Refused Python dependencies: they install interpreter start-up code (" + boost::algorithm::join(added, ", ") +
            "), which EdgeSlicer does not allow. The files were removed.";
    return false;
}

bool run_uv(const std::vector<std::string>& args, const boost::filesystem::path& cwd, const std::string& what, std::string& error)
{
    const std::string uv_path = PythonInterpreter::bundled_uv_path();
    if (uv_path.empty()) {
        error = "Bundled uv executable not found. Python package installation is unavailable.";
        return false;
    }
    try {
        namespace process = boost::process;

        process::ipstream    std_err;
        process::environment uv_env = uv_child_environment();
        process::child       child(uv_path, process::args(args), uv_env, process::start_dir(cwd),
#ifdef _WIN32
                             // uv.exe (and the python.exe it spawns) are console-subsystem programs.
                             // OrcaSlicer is a GUI app with no console of its own, so without this flag
                             // Windows allocates a fresh console window for the child that flashes on
                             // screen during startup plugin loading. Matches ProcessRunner/MediaPlayCtrl.
                             process::windows::create_no_window,
#endif
                             process::std_err > std_err);

        std::string err_output;
        std::thread stderr_reader([&std_err, &err_output]() {
            std::string line;
            while (std::getline(std_err, line)) {
                err_output += line + '\n';
            }
        });

        // Wait up to 120 seconds for package install to complete.
        //
        // NOTE: we poll child.running() instead of calling child.wait_for().
        // On macOS (which lacks sigtimedwait) boost.process v1 implements the
        // timed waits with a sigwait()-based fallback that deadlocks inside a
        // multi-threaded process: SIGCHLD is delivered to an arbitrary thread
        // and consumed by an async handler, so the worker thread's sigwait()
        // never returns and the timeout never fires — the plugin load hangs
        // forever (the "Loading" status never clears). child.running() uses
        // waitpid(WNOHANG), which behaves correctly on every platform.
        // (boost.process v2, in Boost >= 1.86, implements timed waits via Asio
        // and is unaffected — revisit this when the bundled Boost is upgraded.)
        constexpr auto kInstallTimeout = std::chrono::seconds(120);
        const auto     deadline        = std::chrono::steady_clock::now() + kInstallTimeout;

        std::error_code run_ec;
        while (child.running(run_ec)) {
            if (run_ec) {
                stderr_reader.join();
                error = "Failed to query uv process status: " + run_ec.message();
                BOOST_LOG_TRIVIAL(error) << error;
                return false;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                std::error_code term_ec;
                child.terminate(term_ec);
                child.wait(term_ec);
                stderr_reader.join();
                error = what + " timed out after 120s";
                BOOST_LOG_TRIVIAL(error) << error;
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        stderr_reader.join();

        const int exit_code = child.exit_code();
        if (exit_code != 0) {
            if (!err_output.empty())
                error = what + " failed (exit code " + std::to_string(exit_code) + "): " + err_output;
            else
                error = what + " failed with exit code " + std::to_string(exit_code);
            BOOST_LOG_TRIVIAL(error) << error;
            return false;
        }

        return true;
    } catch (const std::exception& ex) {
        error = std::string("Failed to run uv: ") + ex.what();
        BOOST_LOG_TRIVIAL(error) << error;
        return false;
    }
}


bool install_packages(const std::vector<std::string>& pkgs, std::string& error, const std::string& own_target_dir)
{
    if (pkgs.empty())
        return true;

    std::vector<std::string> requirement_lines;
    if (!validate_locked_requirements(pkgs, requirement_lines, error))
        return false;

    const std::string uv_path = PythonInterpreter::bundled_uv_path();
    if (uv_path.empty()) {
        error = "Bundled uv executable not found. Python package installation is unavailable.";
        return false;
    }

    const std::string python_executable = PythonInterpreter::bundled_python_executable();
    if (python_executable.empty()) {
        error = "Bundled Python executable not found. Python package installation is unavailable.";
        return false;
    }

    const std::string target_dir = own_target_dir.empty() ? PythonInterpreter::shared_packages_dir() : own_target_dir;

    namespace fs = boost::filesystem;
    boost::system::error_code ec;
    fs::create_directories(target_dir, ec);
    if (ec) {
        error = "Failed to create package target directory: " + ec.message();
        return false;
    }

    BOOST_LOG_TRIVIAL(info) << "Installing Python packages via uv for " << python_executable << ": " << boost::algorithm::join(pkgs, ", ");

    // Start-up hook files already in the folder; anything new after the install is refused.
    const std::vector<std::string> hooks_before = PythonInterpreter::find_startup_hook_files(target_dir);

    struct UvCwd
    {
        fs::path p;
        ~UvCwd()
        {
            boost::system::error_code rm_ec;
            if (!p.empty())
                fs::remove_all(p, rm_ec);
        }
    } uv_cwd;
    {
        boost::system::error_code tmp_ec;
        const fs::path            tmp_root = fs::temp_directory_path(tmp_ec);
        if (tmp_ec) {
            error = "Failed to create a temporary directory for uv: " + tmp_ec.message();
            return false;
        }
        tmp_ec.clear();
        uv_cwd.p = tmp_root / fs::unique_path("orca-uv-%%%%-%%%%", tmp_ec);
        if (tmp_ec) {
            error = "Failed to create a temporary directory for uv: " + tmp_ec.message();
            return false;
        }
        fs::create_directories(uv_cwd.p, tmp_ec);
        if (tmp_ec) {
            error = "Failed to create a temporary directory for uv: " + tmp_ec.message();
            uv_cwd.p.clear();
            return false;
        }
    }

    // The locked requirements go to uv as a requirements file (hashes are file syntax).
    const fs::path requirements_file = uv_cwd.p / "requirements.txt";
    {
        boost::nowide::ofstream req(requirements_file.string(), std::ios::binary | std::ios::trunc);
        for (const std::string& line : requirement_lines)
            req << line << '\n';
        req.close();
        if (!req) {
            error = "Failed to write the requirements file for uv";
            return false;
        }
    }
    const std::vector<std::string> args = uv_install_args(python_executable, target_dir, requirements_file.string(),
                                                          /*own_copies=*/!own_target_dir.empty());

    if (!run_uv(args, uv_cwd.p, "uv pip install", error))
        return false;
    if (!refuse_new_startup_hooks(target_dir, hooks_before, error)) {
        BOOST_LOG_TRIVIAL(error) << error;
        return false;
    }

    BOOST_LOG_TRIVIAL(info) << "Python packages installed successfully";
    return true;
}

bool inspect_local_plugin_package(const boost::filesystem::path& filepath,
                                  PluginDescriptor&              plugin_descriptor,
                                  bool&                          existing_installation,
                                  std::string&                   error)
{
    namespace fs = boost::filesystem;

    error.clear();
    plugin_descriptor     = PluginDescriptor{};
    existing_installation = false;

    auto fail = [&error](const std::string& message) {
        error = "Plugin package inspection failed: " + message;
        return false;
    };

    boost::system::error_code ec;
    const fs::path            source_path = canonical_or_absolute(filepath);

    if (!fs::exists(source_path, ec) || !fs::is_regular_file(source_path, ec))
        return fail("Plugin package is not a file: " + filepath.string());

    std::string metadata_error;
    if (!read_local_plugin_package_metadata(source_path, plugin_descriptor, metadata_error))
        return fail(metadata_error);

    assign_local_plugin_key(plugin_descriptor, source_path);
    const fs::path final_dir      = local_plugin_install_dir(source_path, plugin_descriptor);
    plugin_descriptor.plugin_root = final_dir.string();

    ec.clear();
    const fs::file_status final_status = fs::status(final_dir, ec);
    if (ec && final_status.type() != fs::file_not_found)
        return fail("Failed to check existing plugin " + final_dir.string() + ": " + ec.message());

    existing_installation = final_status.type() != fs::file_not_found && final_status.type() != fs::status_error;

    return true;
}

bool install_plugin(const boost::filesystem::path& filepath, const std::string& cloud_user_id, std::string& error)
{
    PluginDescriptor descriptor{};
    return install_plugin(filepath, cloud_user_id, descriptor, error);
}

bool install_plugin(const boost::filesystem::path& filepath,
                    const std::string&             cloud_user_id,
                    PluginDescriptor&              plugin_descriptor,
                    std::string&                   error)
{
    namespace fs = boost::filesystem;

    const std::string cloud_uuid       = plugin_descriptor.cloud_uuid();
    const bool        is_cloud_install = !cloud_uuid.empty();

    fs::path backup_dir;
    bool     backup_created = false;

    auto fail = [&error](const std::string& message) {
        error = GUI::format(_u8L("Plugin installation failed: %1%"), message);
        return false;
    };

    boost::system::error_code ec;
    const fs::path            source_path = canonical_or_absolute(filepath);

    if (!fs::exists(source_path, ec) || !fs::is_regular_file(source_path, ec))
        return fail(GUI::format(_u8L("Plugin package is not a file: %1%"), filepath.string()));

    const std::string ext = plugin_package_extension(source_path);
    if (ext != ".py" && ext != ".whl")
        return fail(GUI::format(_u8L("Plugin package must be a .py or .whl file, got: %1%"), ext));
    // The cloud UUID is concatenated into the install path (final_dir = plugin_root / cloud_uuid).
    // It comes verbatim from the server's catalog JSON, so reject anything that could escape the
    // per-user plugin root (traversal, leading dots, separators) before touching the filesystem.
    // CloudPluginState.uuid is the catalog UUID without a cloud: prefix (8-4-4-12 hex). A real
    // UUID cannot start with test.; is_valid_plugin_id still reserves that prefix so a catalog
    // id of Test.Foo cannot land in the test-harness namespace.
    if (is_cloud_install && !is_valid_plugin_id(cloud_uuid))
        return fail(GUI::format(_u8L("Cloud plugin UUID is not a valid identifier: %1%"), cloud_uuid));

    const fs::path plugin_root = is_cloud_install && !cloud_user_id.empty() ? fs::path(get_cloud_plugin_dir(cloud_user_id)) :
                                                                              local_plugin_root();
    fs::create_directories(plugin_root, ec);
    if (ec)
        // TRN %1% is a folder path, %2% the system error message.
        return fail(GUI::format(_u8L("Failed to create plugin directory %1%: %2%"), plugin_root.string(), ec.message()));

    std::string meta_error;
    if (is_cloud_install) {
        PluginDescriptor package_metadata;
        if (!read_local_plugin_package_metadata(source_path, package_metadata, meta_error))
            return fail(meta_error);
        apply_plugin_metadata_fallbacks(plugin_descriptor, package_metadata);
        plugin_descriptor.dependencies = std::move(package_metadata.dependencies);

        if (plugin_descriptor.plugin_key.empty())
            plugin_descriptor.plugin_key = cloud_uuid;
        if (!plugin_descriptor.cloud.has_value())
            plugin_descriptor.cloud = CloudPluginState{cloud_uuid, true, false, false, false};
        else
            plugin_descriptor.cloud->installed = true;
    } else {
        if (!read_local_plugin_package_metadata(source_path, plugin_descriptor, meta_error))
            return fail(meta_error);
        // A side-loaded .py with no (or incomplete) PEP 723 block parses as success but has no
        // usable identity: an empty name collides in local_plugin_install_dir() (every nameless
        // plugin maps to orca_plugins/"path"), so it installs but never loads. Wheels are exempt:
        // read_wheel_plugin_metadata() already requires a Name and may legitimately leave the type
        // Unknown.
        if (ext == ".py" && plugin_descriptor.name.empty())
            return fail("Side-loaded .py plugin is missing required PEP 723 metadata: 'name' is required");
    }

    // Local key is the plugin file stem (or wheel package name); cloud key is the cloud UUID.
    if (is_cloud_install)
        plugin_descriptor.plugin_key = cloud_uuid;
    else
        assign_local_plugin_key(plugin_descriptor, source_path);

    if (!is_valid_plugin_id(plugin_descriptor.plugin_key))
        return fail(GUI::format(_u8L("Plugin id is not a valid identifier: %1%"), plugin_descriptor.plugin_key));

    const fs::path final_dir = is_cloud_install ? plugin_root / cloud_uuid : local_plugin_install_dir(source_path, plugin_descriptor);
    const fs::path dest_file = final_dir / source_path.filename();

    // Backup existing installation if present.
    if (fs::exists(final_dir, ec)) {
        backup_dir = plugin_root / (final_dir.filename().string() + ".backup-" + fs::unique_path("%%%%-%%%%-%%%%").string());
        fs::rename(final_dir, backup_dir, ec);
        if (ec)
            // TRN %1% is a folder path, %2% the system error message.
            return fail(GUI::format(_u8L("Failed to back up existing plugin %1%: %2%"), final_dir.string(), ec.message()));
        backup_created = true;
    }

    // Create the plugin directory and copy the file.
    fs::create_directories(final_dir, ec);
    if (ec) {
        if (backup_created) {
            boost::system::error_code restore_ec;
            fs::rename(backup_dir, final_dir, restore_ec);
        }
        return fail(GUI::format(_u8L("Failed to create plugin directory %1%: %2%"), final_dir.string(), ec.message()));
    }

    fs::copy_file(source_path, dest_file, ec);
    if (ec) {
        if (backup_created) {
            boost::system::error_code restore_ec;
            fs::remove_all(final_dir, restore_ec);
            fs::rename(backup_dir, final_dir, restore_ec);
        }
        // TRN %1% is a file path, %2% the system error message.
        return fail(GUI::format(_u8L("Failed to copy plugin file to %1%: %2%"), dest_file.string(), ec.message()));
    }

    const fs::path source_sig = plugin_trust::signature_path(source_path);
    ec.clear();
    if (fs::exists(source_sig, ec) && !ec && fs::is_regular_file(source_sig, ec) && !ec) {
        const fs::path dest_sig = plugin_trust::signature_path(dest_file);
        fs::copy_file(source_sig, dest_sig, ec);
        if (ec) {
            if (backup_created) {
                boost::system::error_code restore_ec;
                fs::remove_all(final_dir, restore_ec);
                fs::rename(backup_dir, final_dir, restore_ec);
            } else {
                boost::system::error_code remove_ec;
                fs::remove_all(final_dir, remove_ec);
            }
            return fail(GUI::format(_u8L("Failed to copy plugin signature to %1%: %2%"), dest_sig.string(), ec.message()));
        }
    }

    // Update entry_path to the installed location.
    plugin_descriptor.plugin_root = final_dir.string();
    plugin_descriptor.entry_path  = dest_file.string();
    plugin_descriptor.set_metadata_valid(true);
    plugin_descriptor.clear_error();

    // Write install state sidecar before removing the backup. The write takes the shared
    // install-state mutex so it cannot interleave with an in-process read-modify-write writer.
    {
        std::lock_guard<std::mutex> state_lock(install_state_mutex());
        PluginDescriptor            installed_entry = plugin_descriptor;
        if (is_cloud_install)
            installed_entry.cloud = CloudPluginState{cloud_uuid, true, false, false, plugin_descriptor.cloud->is_mine};
        if (!write_install_state(final_dir, installed_entry)) {
            // Roll back: remove new files and restore backup.
            boost::system::error_code rollback_ec;
            fs::remove_all(final_dir, rollback_ec);
            if (backup_created)
                fs::rename(backup_dir, final_dir, rollback_ec);
            return fail(GUI::format(_u8L("Failed to write plugin install state: %1%"), (final_dir / INSTALL_STATE_FILE).string()));
        }
    }

    if (backup_created) {
        boost::system::error_code remove_ec;
        fs::remove_all(backup_dir, remove_ec);
        if (remove_ec)
            BOOST_LOG_TRIVIAL(warning) << "Failed to remove plugin backup " << backup_dir.string() << ": " << remove_ec.message();
    }

    BOOST_LOG_TRIVIAL(info) << "Installed plugin " << plugin_descriptor.name << " to " << final_dir.string();

    if (is_cloud_install) {
        boost::system::error_code remove_ec;
        fs::remove(source_path, remove_ec);
    }
    return true;
}

} // namespace Slic3r::plugin_loader
