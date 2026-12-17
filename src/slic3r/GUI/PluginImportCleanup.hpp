#ifndef slic3r_GUI_PluginImportCleanup_hpp_
#define slic3r_GUI_PluginImportCleanup_hpp_

// Housekeeping for plugin imports and plugin storage (tests/design_plugin_downloads.md PR 3, D8,
// D14): the 30-day / 2 GiB-per-plugin clean-up of <cache>/EdgeSlicer/PluginImports, the sizes the
// Plugins cards and Preferences show, and "Clear plugin data". Everything that walks or deletes
// runs on one low-priority worker thread, never on the UI thread. EDGE_PYTHON_PLUGINS only.

#include <slic3r/plugin/PluginImportStaging.hpp>

#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace Slic3r {
class AppConfig;
namespace GUI {
namespace PluginImportCleanup {

inline constexpr const char* CLEANUP_KEY      = "plugin_imports_cleanup";      // bool, default on
inline constexpr const char* CLEANUP_DAYS_KEY = "plugin_imports_cleanup_days"; // default 30

// Seeds the two settings when they are missing (UI thread). Called before they are read or shown.
void ensure_defaults(AppConfig* cfg);

enum class Mode {
    UsageOnly, // measure only (cards, Preferences)
    Auto,      // the configured age and the per-plugin cap, only when clean-up is on
    Now        // Preferences > Clean now: every import not on the plate
};

struct Usage
{
    std::uint64_t imports_bytes = 0; // the whole imports folder
    // Per listed plugin: its storage folder and its kept imports.
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> per_plugin;
};

// UI thread. Reads the settings, the plugins and the paths in use here; the pass runs on the worker.
void start(Mode mode);

// UI thread: stops the plugin's helper, then empties its storage folder on the worker (links
// removed as links). `done` runs on the UI thread with false and the reason on failure.
void clear_plugin_data(const std::string& plugin_key, std::function<void(bool, const std::string&)> done);

// UI thread, after the plugin was deleted: removes its storage folder (given, as the plugin is no
// longer registered) and its kept imports on the worker.
void remove_plugin_files(const std::string& plugin_key, const boost::filesystem::path& storage_dir,
                         std::function<void(bool, const std::string&)> done);

// Called on the UI thread after each pass. Two listeners (Preferences, the Plugins section);
// returns an id for remove_listener.
using Listener = std::function<void(const Usage& usage, const plugin_import::CleanResult* result)>;
int  add_listener(Listener listener);
void remove_listener(int id);

// Cancels and joins the worker (from ZipCleanup::shutdown). Idempotent.
void shutdown();

} // namespace PluginImportCleanup
} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GUI_PluginImportCleanup_hpp_
