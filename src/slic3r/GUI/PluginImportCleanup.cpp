#include "PluginImportCleanup.hpp"

#include "GUI_App.hpp"
#include "ZipCleanup.hpp"

#include <libslic3r/AppConfig.hpp>
#include <libslic3r/CoalescingWorker.hpp>
#include <libslic3r/ZipWorkCleaner.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>

#include <boost/log/trivial.hpp>

#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Slic3r {
namespace GUI {
namespace PluginImportCleanup {

namespace fs = boost::filesystem;
namespace pi = plugin_import;

namespace {

struct ClearRequest
{
    std::string                                   plugin_key;
    fs::path                                      storage_dir;
    std::function<void(bool, const std::string&)> done;
    bool                                          remove_all = false; // the plugin was deleted
};

// What the next pass does. Every submitted task drains this, so a request is never lost when the
// worker coalesces tasks: a later task simply finds more to do.
struct Pending
{
    int                                           mode = -1; // highest Mode asked for (-1: none)
    pi::CleanOptions                              options;
    std::vector<std::pair<std::string, fs::path>> plugins; // key, storage folder
    std::vector<ClearRequest>                     clears;
};

// Namespace-scope (not function-local) so they outlive the worker defined below them.
std::mutex s_pending_mutex;
Pending    s_pending;
std::mutex& pending_mutex() { return s_pending_mutex; }
Pending&    pending() { return s_pending; }

// UI thread only.
std::map<int, Listener> s_listeners;
int                     s_next_listener = 1;

void lower_thread_priority()
{
#ifdef _WIN32
    ::SetThreadPriority(::GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
#endif
}

// Defined last among the statics, so it is destroyed (cancelled and joined) first at exit.
CoalescingWorker s_worker(lower_thread_priority);

void post_to_ui(std::function<void()> fn)
{
    s_worker.run_unless_stopped([&fn]() {
        if (wxTheApp != nullptr)
            wxTheApp->CallAfter(std::move(fn));
    });
}

void run_pass()
{
    Pending work;
    {
        std::lock_guard<std::mutex> lock(pending_mutex());
        work = std::move(pending());
        pending() = Pending{};
    }
    const auto stop = []() { return s_worker.cancelled(); };
    try {
        for (ClearRequest& c : work.clears) {
            if (stop())
                return;
            std::size_t removed = 0;
            std::string error;
            bool        ok = pi::clear_storage(c.storage_dir, removed, error);
            if (ok && c.remove_all) {
                boost::system::error_code ec;
                fs::remove(c.storage_dir, ec); // now empty
                ok = pi::remove_plugin_imports(c.plugin_key, error);
            }
            BOOST_LOG_TRIVIAL(info) << "plugin " << c.plugin_key << ": plugin data cleared, " << removed << " entries removed"
                                    << (ok ? "" : " (" + error + ")");
            if (c.done)
                post_to_ui([done = std::move(c.done), ok, error]() { done(ok, error); });
        }

        std::shared_ptr<pi::CleanResult> result;
        if (work.mode >= int(Mode::Auto)) {
            pi::CleanOptions options = work.options;
            options.cancelled        = stop;
            result                   = std::make_shared<pi::CleanResult>(pi::clean_imports(options));
        }
        if (work.mode < 0 && work.clears.empty())
            return;

        Usage usage;
        usage.imports_bytes = pi::folder_bytes(pi::imports_root(), stop);
        for (const auto& [key, storage] : work.plugins) {
            if (stop())
                return;
            usage.per_plugin[key] = {pi::folder_bytes(storage, stop), pi::folder_bytes(pi::plugin_imports_dir(key), stop)};
        }
        post_to_ui([usage, result]() {
            // Copied: a listener may remove itself.
            const std::map<int, Listener> listeners = s_listeners;
            for (const auto& [id, listener] : listeners)
                if (listener)
                    listener(usage, result.get());
        });
    } catch (const std::exception& e) {
        if (!stop())
            BOOST_LOG_TRIVIAL(error) << "plugin imports clean-up failed: " << e.what();
    } catch (...) {
        if (!stop())
            BOOST_LOG_TRIVIAL(error) << "plugin imports clean-up failed";
    }
}

std::vector<std::pair<std::string, fs::path>> listed_plugins()
{
    std::vector<std::pair<std::string, fs::path>> out;
    PluginManager&                                mgr = PluginManager::instance();
    if (mgr.is_discovery_in_progress())
        return out;
    for (const PluginDescriptor& d : mgr.get_plugin_descriptors(true)) {
        if (d.plugin_key.empty() || !is_valid_plugin_id(d.plugin_key))
            continue;
        try {
            out.emplace_back(d.plugin_key, fs::path(mgr.get_storage_dir(d.plugin_key)));
        } catch (...) {
            // A cloud plugin without a signed-in user has no storage folder.
        }
    }
    return out;
}

void submit()
{
    if (!s_worker.submit(0, []() { run_pass(); }) && !s_worker.cancelled())
        BOOST_LOG_TRIVIAL(error) << "Could not start the plugin imports clean-up";
}

} // namespace

void ensure_defaults(AppConfig* cfg)
{
    if (cfg == nullptr)
        return;
    if (cfg->get(CLEANUP_KEY).empty())
        cfg->set_bool(CLEANUP_KEY, true);
    if (cfg->get(CLEANUP_DAYS_KEY).empty())
        cfg->set(CLEANUP_DAYS_KEY, std::to_string(ZIP_WORK_CLEANUP_DEFAULT_DAYS));
}

void start(Mode mode)
{
    if (s_worker.cancelled() || wxTheApp == nullptr)
        return;
    AppConfig* cfg = wxGetApp().app_config;
    if (cfg == nullptr)
        return;
    ensure_defaults(cfg);
    // The same install id as the ZIP work folder: a session record names it.
    pi::set_install_id(cfg->get(ZIP_WORK_INSTALL_ID_KEY));
    if (mode == Mode::Auto && !cfg->get_bool(CLEANUP_KEY))
        mode = Mode::UsageOnly;

    pi::CleanOptions options;
    options.max_age_days = mode == Mode::Now ? 0 : zip_cleanup_days_from_value(cfg->get(CLEANUP_DAYS_KEY));
    options.now          = std::time(nullptr);
    options.in_use       = ZipCleanup::paths_in_use();
    auto plugins         = listed_plugins();
    {
        std::lock_guard<std::mutex> lock(pending_mutex());
        Pending& p = pending();
        if (int(mode) >= p.mode) {
            p.mode    = int(mode);
            p.options = std::move(options);
        }
        p.plugins = std::move(plugins);
    }
    submit();
}

void clear_plugin_data(const std::string& plugin_key, std::function<void(bool, const std::string&)> done)
{
    if (s_worker.cancelled() || !is_valid_plugin_id(plugin_key)) {
        if (done)
            done(false, "not available");
        return;
    }
    fs::path storage;
    try {
        storage = fs::path(PluginManager::instance().get_storage_dir(plugin_key));
    } catch (const std::exception& e) {
        if (done)
            done(false, e.what());
        return;
    }
    // The helper holds files open in its storage and would write again at once: stop it first,
    // as the network settings do. It starts again on next use.
    plugin_ipc::PluginHostClient::instance().drop_helper(plugin_key);
    auto plugins = listed_plugins();
    {
        std::lock_guard<std::mutex> lock(pending_mutex());
        pending().clears.push_back({plugin_key, storage, std::move(done)});
        pending().plugins = std::move(plugins);
    }
    submit();
}

void remove_plugin_files(const std::string& plugin_key, const fs::path& storage_dir, std::function<void(bool, const std::string&)> done)
{
    if (s_worker.cancelled() || !is_valid_plugin_id(plugin_key) || storage_dir.empty()) {
        if (done)
            done(false, "not available");
        return;
    }
    plugin_ipc::PluginHostClient::instance().drop_helper(plugin_key);
    auto plugins = listed_plugins();
    {
        std::lock_guard<std::mutex> lock(pending_mutex());
        pending().clears.push_back({plugin_key, storage_dir, std::move(done), true});
        pending().plugins = std::move(plugins);
    }
    submit();
}

int add_listener(Listener listener)
{
    const int id     = s_next_listener++;
    s_listeners[id]  = std::move(listener);
    return id;
}

void remove_listener(int id) { s_listeners.erase(id); }

void shutdown()
{
    s_worker.shutdown();
    s_listeners.clear();
}

} // namespace PluginImportCleanup
} // namespace GUI
} // namespace Slic3r
