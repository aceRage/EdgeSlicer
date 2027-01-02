#pragma once

// Open a link or a file for a hosted plugin (owner go 2026-12-03, feat/plugins-open-shim).
//
// Plugins written for Orca call webbrowser.open, os.startfile or subprocess (explorer, open,
// xdg-open, the slicer itself) to show a web page, a report or a folder. The sandboxed helper may
// not start processes, so its Python shim (ipc/PluginOpenShim.cpp) turns those calls into three
// host calls, checked here and performed by EdgeSlicer:
//
//   host.open.url     {"url": str}   http/https only; the user is asked (Open once / Always for
//                                    this plugin version / Don't open, the default). Stored like
//                                    import access (plugin_trust NetworkScope::Links), revocable
//                                    from the plugin's card in Home > Plugins.
//   host.open.path    {"path": str}  a file or folder inside the plugin's storage folder
//                                    (orca_plugins/plugin_data/<key>), or a path a saved read or
//                                    read-write grant of the plugin covers. Folders open in the file
//                                    manager; only a short list of document and image types opens
//                                    in its default app; model files go to the plate through
//                                    import_files' own dialog; anything else (programs, scripts,
//                                    shortcuts, unknown types) is shown in its folder instead.
//   host.open.reveal  {"path": str}  the same path rules; shows the item selected in its folder.
//
// Nothing here starts an arbitrary process: no command line, no arguments, no program or script
// is ever opened. No wx here; the GUI implements OpenUi (GUI/PluginOpenDialog.cpp), tests replace it.

#include <nlohmann/json.hpp>

#include <boost/filesystem/path.hpp>

#include <chrono>
#include <cstddef>
#include <functional>
#include <string>

namespace Slic3r { namespace plugin_open {

inline constexpr const char* k_method_open_url    = "host.open.url";
inline constexpr const char* k_method_open_path   = "host.open.path";
inline constexpr const char* k_method_reveal_path = "host.open.reveal";
// A refusal the plugin gets as PermissionError (the rest of the text is the reason).
inline constexpr const char* k_refused_prefix = "PermissionError: ";

inline constexpr std::size_t k_max_url_bytes  = 2048;
inline constexpr std::size_t k_max_path_bytes = 4096;
// Opens per plugin in any k_rate_window (a plugin stuck in a loop cannot flood the desktop),
// also after "Always".
inline constexpr int k_rate_limit = 5;
inline constexpr std::chrono::seconds k_rate_window{10};

// ---- URLs ----------------------------------------------------------------------------------------

// "" when `url` may be offered to the user, else the reason. Only http:// and https:// with a
// host; no control characters, spaces or backslashes; at most k_max_url_bytes.
std::string url_refusal(const std::string& url);
// The host part of an accepted URL, lowercase, without user info or port ("example.com").
std::string url_host(const std::string& url);
// True when the URL carries user info ("https://name@host/"), which the dialog points out.
bool url_has_userinfo(const std::string& url);

// ---- paths ---------------------------------------------------------------------------------------

// What EdgeSlicer does with an accepted path.
enum class PathAction {
    OpenFolder, // a folder: shown in the file manager
    OpenFile,   // a safe document or image type: opened in its default app
    Import,     // a model or project file: put on the plate through import_files
    Reveal,     // anything else: shown selected in its folder, never opened
};

// True for program, script and shortcut types that must never be opened (".exe", ".bat", ".cmd",
// ".ps1", ".vbs", ".js", ".lnk", ".msi", ".com", ".scr", ".app", ".command", ...), case-insensitive,
// also when hidden behind a trailing dot or space ("x.exe."), and for a name whose inner extension
// is one ("report.exe.txt").
bool is_executable_name(const std::string& file_name);
// The action for a file name (not for folders): OpenFile for the short allow-list (.txt .md .log
// .csv .json .pdf .png .jpg .jpeg .gif .bmp .webp), Import for .stl .3mf .step .stp .obj, Reveal
// for everything else, executables included.
PathAction action_for_file_name(const std::string& file_name);

// The lexical part of check_path on its own (`path` is `utf8` as a path), nothing on disk is looked
// at: "" when fine, else the reason. The import of files outside the storage folder uses it too.
std::string path_lexical_refusal(const std::string& utf8, const boost::filesystem::path& path);

struct PathCheck
{
    bool                    ok{false};
    std::string             reason;   // when refused
    boost::filesystem::path resolved; // the canonical path that is acted on
    bool                    is_directory{false};
};

// The path rules for open_path and reveal_path:
//  - lexical: absolute, no NUL, not UNC / \\?\ / \\.\ / a device name, no "." or "..", no ':' after
//    the drive (alternate data streams), no component ending in a dot or space (Windows);
//  - it exists; the canonical path (links and junctions resolved) is inside the canonical storage
//    folder (component-wise, case-insensitive on Windows), or `grant_covers` (the plugin's saved
//    fs_read / fs_readwrite grants, never EdgeSlicer's own roots) accepts it;
// A program or script passes these checks: run_open only ever reveals it (see PathAction), and a
// folder named like one (a macOS .app bundle) is revealed, never opened. grant_covers may be empty
// (storage folder only).
PathCheck check_path(const boost::filesystem::path&                            storage_dir,
                     const std::string&                                        path,
                     const std::function<bool(const boost::filesystem::path&)>& grant_covers);

// ---- the user interface seam -----------------------------------------------------------------------

struct UiState
{
    bool window_shown = false; // false: hub / phone-driven instance or no GUI, nobody to ask
};

struct UrlQuestion
{
    std::string plugin_key;
    std::string plugin_name;
    std::string url;
    std::string host;
    bool        has_userinfo = false;
};

struct UrlAnswer
{
    bool open   = false;
    bool always = false; // "Always for this plugin" (this version)
};

// What the GUI does. Every method is called on the thread that serves the plugin; implementations
// marshal to the UI thread themselves. The default (no GUI) refuses everything.
class OpenUi
{
public:
    virtual ~OpenUi() = default;
    virtual UiState   state()                                                         = 0;
    virtual UrlAnswer ask_url(const UrlQuestion& question)                            = 0;
    virtual bool      launch_url(const std::string& url, std::string& error)          = 0;
    virtual bool      open_folder(const boost::filesystem::path& dir, std::string& error) = 0;
    virtual bool      open_file(const boost::filesystem::path& file, std::string& error) = 0;
    virtual bool      reveal(const boost::filesystem::path& item, std::string& error) = 0;
};

// The GUI's implementation (GUI/PluginOpenDialog.cpp).
OpenUi& gui_open_ui();
// Replaces the GUI for tests; nullptr restores it.
void set_open_ui_for_testing(OpenUi* ui);
// Forgets the rate-limit history (tests).
void reset_rate_limit_for_testing();
// Replaces k_rate_limit for a test; 0 restores it.
void set_rate_limit_for_testing(int limit);

struct OpenCall
{
    std::string             method; // one of the k_method_* above
    std::string             plugin_key;
    std::string             plugin_name;
    std::string             plugin_version;
    boost::filesystem::path storage_dir;
    nlohmann::json          args;
    bool                    may_block_on_ui = true;  // false in a slicing step
    bool                    during_load     = false; // the plugin is being imported
    // The plugin runs without the sandbox by the user's choice (design 2.5): a link is not asked
    // about (an explicit "turned off" on its card is still honoured); the URL and program rules stay.
    bool                    unconfined      = false;
    // The plugin's saved read / read-write grants (production: PluginAuditManager); may be empty.
    std::function<bool(const boost::filesystem::path&)> grant_covers;
    // Model files (PathAction::Import) go to import_files with these args; may be empty (refused).
    std::function<bool(const nlohmann::json& import_args, nlohmann::json& value, std::string& error)> import_files;
};

struct OpenOutcome
{
    bool           ok = false;
    nlohmann::json value; // {"opened": bool, "action": "url"|"folder"|"file"|"import"|"reveal"}
    std::string    error; // starts with k_refused_prefix for a refusal
};

// The whole call: argument checks, refused contexts, the rules above, the question for a URL
// (one at a time per plugin) and the rate limit, then the OpenUi action.
OpenOutcome run_open(const OpenCall& call);

}} // namespace Slic3r::plugin_open
