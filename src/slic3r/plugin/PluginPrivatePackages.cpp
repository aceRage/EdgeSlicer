#include "PluginPrivatePackages.hpp"

#include "PluginDependencyLock.hpp"
#include "PluginDescriptor.hpp"
#include "PluginTrust.hpp"
#include "PythonInterpreter.hpp"
#include "ipc/PluginHostClient.hpp"
#include "ipc/PluginIpcProtocol.hpp"

#include <libslic3r/Utils.hpp>
#include <libslic3r/ZipWorkCleaner.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <ctime>
#include <iterator>
#include <mutex>
#include <set>
#include <vector>

namespace Slic3r::plugin_private {

namespace fs = boost::filesystem;

namespace {

// Folders being installed into; sweep() leaves them alone. Under g_mutex.
std::mutex            g_mutex;
std::set<std::string> g_installing;
// One sweep or install at a time: a sweep must not look at a folder while an install creates it.
std::mutex            g_folder_mutex;

struct Installing
{
    std::string path;
    bool        mine{false};
    explicit Installing(const fs::path& p) : path(p.string())
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        mine = g_installing.insert(path).second;
    }
    ~Installing()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (mine)
            g_installing.erase(path);
    }
};

// Tells another EdgeSlicer on the same data folder that an install is going on: its sweep has no
// stored choice to go by yet. Longer than uv's two minutes; an old one (a crash) counts for nothing.
const char* const     k_installing_file    = "installing";
constexpr std::time_t k_installing_max_age = 10 * 60;

bool other_process_installs(const fs::path& dir)
{
    boost::system::error_code ec;
    const std::time_t         t = fs::last_write_time(dir / k_installing_file, ec);
    return !ec && std::time(nullptr) - t < k_installing_max_age;
}

bool is_sha256(const std::string& s)
{
    return s.size() == 64 && std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::string key_stem(const std::string& plugin_key)
{
    std::string stem;
    for (const char c : plugin_key) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        stem += ok ? c : '_';
        if (stem.size() >= 48)
            break;
    }
    return stem;
}

fs::path ready_file(const fs::path& dir) { return dir / (PythonInterpreter::python_abi_tag() + ".ready"); }

// The marker goes first, so a folder that could only be deleted in part never counts as ready. Only
// a real folder is descended into: a link in its place is removed itself.
bool delete_folder(const fs::path& dir, std::string& error)
{
    boost::system::error_code ec;
    const fs::file_status     st = fs::symlink_status(dir, ec);
    if (st.type() == fs::file_not_found)
        return true;
    if (fs::is_directory(st) && !ZipWorkCleaner::is_link_or_reparse(dir)) {
        std::vector<fs::path> markers;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (it->path().extension() == ".ready")
                markers.push_back(it->path());
        for (const fs::path& marker : markers)
            fs::remove(marker, ec);
        ec.clear();
        fs::remove_all(dir, ec);
    } else {
        ec.clear();
        fs::remove(dir, ec);
    }
    boost::system::error_code left_ec;
    if (fs::symlink_status(dir, left_ec).type() == fs::file_not_found)
        return true;
    error = "could not delete " + dir.string() + (ec ? ": " + ec.message() : std::string());
    return false;
}

bool make_folder(const fs::path& dir, std::string& error)
{
    boost::system::error_code ec;
    fs::create_directories(dir, ec);
    for (const fs::path& p : {root(), dir.parent_path(), dir}) {
        if (!fs::is_directory(fs::symlink_status(p, ec)) || ZipWorkCleaner::is_link_or_reparse(p)) {
            error = "the plugin's own packages folder could not be created: " + dir.string();
            return false;
        }
    }
    return true;
}

} // namespace

fs::path root() { return fs::path(data_dir()) / "python" / "packages_private"; }

fs::path folder(const std::string& plugin_key, const std::string& sha256)
{
    if (plugin_key.empty() || !is_sha256(sha256) || data_dir().empty())
        return {};
    return root() / (key_stem(plugin_key) + "-" + sha256.substr(0, 16));
}

fs::path packages_dir(const std::string& plugin_key, const std::string& sha256)
{
    const fs::path dir = folder(plugin_key, sha256);
    return dir.empty() ? dir : dir / PythonInterpreter::python_abi_tag();
}

bool ready(const std::string& plugin_key, const std::string& sha256)
{
    const fs::path dir = folder(plugin_key, sha256);
    if (dir.empty())
        return false;
    boost::nowide::ifstream in(ready_file(dir).string(), std::ios::binary);
    if (!in)
        return false;
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return text == sha256;
}

bool prepare(const PluginDescriptor& descriptor, const std::string& sha256, std::string& error, const std::function<bool()>& when_ready)
{
    error.clear();
    const fs::path dir = folder(descriptor.plugin_key, sha256);
    if (dir.empty()) {
        error = "cannot name the plugin's packages folder without its hash";
        return false;
    }
    Installing claimed(dir);
    if (!claimed.mine) {
        error = "the plugin's packages are being installed already";
        return false;
    }
    const fs::path packages = packages_dir(descriptor.plugin_key, sha256);
    {
        std::lock_guard<std::mutex> one_at_a_time(g_folder_mutex);
        if (!delete_folder(dir, error) || !make_folder(packages, error))
            return false;
        boost::nowide::ofstream((dir / k_installing_file).string(), std::ios::binary | std::ios::trunc) << "";
    }
    std::string undo_error;
    if (!plugin_deps::install_plugin_dependencies(descriptor, error, packages.string())) {
        delete_folder(dir, undo_error);
        return false;
    }
    {
        boost::nowide::ofstream out(ready_file(dir).string(), std::ios::binary | std::ios::trunc);
        out << sha256;
        out.close();
        boost::system::error_code ec;
        fs::remove(dir / k_installing_file, ec);
        if (!out) {
            error = "could not finish the plugin's packages folder: " + dir.string();
            delete_folder(dir, undo_error);
            return false;
        }
    }
    if (when_ready && !when_ready()) {
        delete_folder(dir, undo_error);
        return false;
    }
    BOOST_LOG_TRIVIAL(info) << "Plugin " << descriptor.plugin_key << ": " << descriptor.dependencies.size()
                            << " package requirement(s) installed into its own folder";
    return true;
}

bool ensure_folder(const std::string& plugin_key, const std::string& sha256, std::string& error)
{
    const fs::path packages = packages_dir(plugin_key, sha256);
    if (packages.empty()) {
        error = "cannot name the plugin's packages folder without its hash";
        return false;
    }
    std::lock_guard<std::mutex> one_at_a_time(g_folder_mutex);
    return make_folder(packages, error);
}

void sweep()
{
    if (plugin_ipc::in_child_process() || data_dir().empty())
        return;
    boost::system::error_code ec;
    const fs::path            base = root();
    if (!fs::is_directory(fs::symlink_status(base, ec)) || ZipWorkCleaner::is_link_or_reparse(base))
        return;
    std::lock_guard<std::mutex> one_at_a_time(g_folder_mutex);
    const plugin_trust::TrustStore store = plugin_trust::load_trust_store();
    if (store.user_file_corrupt)
        return;
    std::set<std::string> keep;
    for (const plugin_trust::UnconfinedChoice& choice : store.unconfined)
        keep.insert(folder(choice.plugin_key, choice.sha256).string());
    for (const std::string& used : plugin_ipc::PluginHostClient::instance().private_folders_in_use())
        keep.insert(used);
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        keep.insert(g_installing.begin(), g_installing.end());
    }
    std::vector<fs::path> orphans;
    for (fs::directory_iterator it(base, ec), end; !ec && it != end; it.increment(ec))
        if (keep.count(it->path().string()) == 0 && !other_process_installs(it->path()))
            orphans.push_back(it->path());
    for (const fs::path& orphan : orphans) {
        std::string error;
        if (delete_folder(orphan, error))
            BOOST_LOG_TRIVIAL(info) << "Deleted the packages of a plugin that no longer runs without the sandbox: "
                                    << orphan.filename().string();
        else
            BOOST_LOG_TRIVIAL(warning) << "Plugin packages folder kept until the next start: " << error;
    }
}

} // namespace Slic3r::plugin_private
