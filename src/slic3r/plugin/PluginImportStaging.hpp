#ifndef slic3r_PluginImportStaging_hpp_
#define slic3r_PluginImportStaging_hpp_

// Files a plugin hands to EdgeSlicer to put on the plate (orca.host.plater.import_files,
// tests/design_plugin_downloads.md section 3). The plugin's files are hostile input: this module
// checks each path against the plugin's own storage folder (and, when the caller allows more, the
// folders the plugin may read), opens it without following links, copies it into a folder no plugin can write (the imports root in the OS cache folder), and
// checks the copy. Nothing that happens to the plugin's file after the copy matters.
//
// Plain C++ (no wx, no Python, no PluginManager): the caller passes the plugin key, its storage
// folder and the answer to "may this plugin read that path", so every rule here can be unit tested on its own.

#include <chrono>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

namespace Slic3r { namespace plugin_import {

// ---- limits (D4) -------------------------------------------------------------------------------

struct Limits
{
    std::uint64_t max_file_bytes       = std::uint64_t(500) * 1024 * 1024;  // MODEL_DOWNLOAD_SIZE_LIMIT
    std::size_t   max_files            = 32;                                 // per call
    std::uint64_t max_total_bytes      = std::uint64_t(1024) * 1024 * 1024;  // per call
    std::size_t   max_calls_per_minute = 6;                                  // per plugin
    std::uint64_t max_kept_bytes       = std::uint64_t(2048) * 1024 * 1024;  // kept imports per plugin
    std::size_t   max_title_bytes      = 200;                                // title / source shown in the dialog
    // A Cancel is remembered this long: a call in that time is refused without a dialog.
    std::chrono::milliseconds cancel_memory{5000};
};

const Limits& limits();
// Replaces the limits for a test; nullptr restores the defaults.
void set_limits_for_testing(const Limits* limits);

// ---- where imported files live (D8) --------------------------------------------------------------

// <OS cache folder>/EdgeSlicer/PluginImports: %LOCALAPPDATA% on Windows, ~/Library/Caches on
// macOS, the XDG cache on Linux (the ZIP work folder's family, ZipOpen default_zip_work_root).
// Never Documents, never inside a plugin's storage. Listed with EdgeSlicer's secret stores
// (PluginAuditManager::secret_store_paths), so no plugin grant reaches it.
boost::filesystem::path imports_root();
// Points imports_root() at a test folder; an empty path restores the default.
void set_imports_root_for_testing(const boost::filesystem::path& root);

// <imports root>/.staging: one random folder per call while it is checked and shown.
boost::filesystem::path staging_root();
// <imports root>/<plugin_key>: one session folder per accepted import below it.
boost::filesystem::path plugin_imports_dir(const std::string& plugin_key);

// Removes everything below the staging root (calls that never finished: a crash, a closed app).
// Links are removed as links, never followed. Returns how many entries were removed.
std::size_t remove_staging_leftovers();

// ---- file types (D3) ----------------------------------------------------------------------------

enum class FileKind { Stl, ThreeMf, Step, Obj, Zip };

// v1 types: .stl .3mf .step .stp .obj .zip (case-insensitive). Refused: everything else, and a
// name whose stem ends in a program or script type ("model.exe.stl"), which a file browser may
// show without its last extension.
bool file_kind_from_name(const std::string& file_name, FileKind& kind);
const char* file_kind_label(FileKind kind); // "STL", "3MF", "STEP", "OBJ", "ZIP"

// ---- source checks --------------------------------------------------------------------------------

// Lexical checks before anything is opened: absolute, not UNC or a device path, no "." / ".."
// component, inside storage_dir (component-wise, case-insensitive on Windows). Returns "" when
// fine, else the reason.
std::string lexical_source_refusal(const boost::filesystem::path& storage_dir, const boost::filesystem::path& path);

#ifdef _WIN32
// Where an open file or folder really is ("C:\\x", long names); empty on another computer.
std::wstring opened_file_path(void* handle);
// The path's drive is one of this computer.
bool on_local_drive(const boost::filesystem::path& path);
#endif

// ---- staging --------------------------------------------------------------------------------------

struct StagedFile
{
    std::string             name;        // clean file name (sanitize_download_filename)
    std::string             source_name; // the name the plugin gave
    FileKind                kind = FileKind::Stl;
    std::uint64_t           size = 0;    // bytes of the copy
    boost::filesystem::path staged_path; // the copy, in the batch folder
};

struct SkippedFile
{
    std::string name; // file name as given (last component), for the dialog and the reply
    std::string reason;
};

struct StageResult
{
    // false: the whole call is refused (error says why); nothing was copied.
    bool                     ok = false;
    std::string              error;
    boost::filesystem::path  batch_dir; // <staging root>/<random>
    std::vector<StagedFile>  files;
    std::vector<SkippedFile> skipped;
};

// Where the files of a call may come from. Set by EdgeSlicer, never from the helper's message.
struct SourceAccess
{
    boost::filesystem::path storage_dir;
    // Files outside the storage folder: true for a path the plugin may read (sandboxed: a folder or
    // file the user granted it; without the sandbox: anything but EdgeSlicer's secret stores). Asked
    // for the path as written out in full and again for where the opened file really is. Empty: the
    // storage folder only.
    std::function<bool(const boost::filesystem::path&)> may_read;
};

// Checks and copies `paths` into a new batch folder.
// A file outside the storage folder (only with may_read): an absolute local path without "." / "..",
// ':' after the drive, device names or names ending in a dot or space; no network drive; short 8.3
// names written out; no symbolic link on the way; then opened, and where the open file really is
// must be local and covered too. All refusals that depend on what is on the disk read the same, so a
// plugin cannot use them to look for files it may not read.
// For every file:
// Per file, fail closed: lexical check, no-follow open, a regular file with one link that is
// really where the path says (no symlink, junction or reparse point on the way), a v1 type, at
// most limits().max_file_bytes (also while copying: a growing file is cut off and refused), the
// call total at most limits().max_total_bytes, then content_matches_extension on the copy.
// A call with no paths or more than limits().max_files, a bad plugin key, or a storage folder
// that cannot be resolved is refused as a whole.
StageResult stage_files(const std::string& plugin_key, const SourceAccess& access, const std::vector<std::string>& paths);
// The storage folder only.
StageResult stage_files(const std::string& plugin_key, const boost::filesystem::path& storage_dir, const std::vector<std::string>& paths);

// Moves the staged files into a new session folder <plugin imports dir>/import_<yyyymmdd-hhmmss>[_n]
// and removes the batch folder. out_paths gets the final paths in the order of result.files.
bool commit_batch(const StageResult&                    result,
                  const std::string&                    plugin_key,
                  std::vector<boost::filesystem::path>& out_paths,
                  boost::filesystem::path&              session_dir,
                  std::string&                          error);

// Removes the batch folder (Cancel, or a refused call after staging).
void discard_batch(const StageResult& result);

// ---- one dialog at a time, rate limit, remembered Cancel ------------------------------------------

class ImportGate
{
public:
    using Clock = std::chrono::steady_clock;

    static ImportGate& instance();

    // Starts a call for plugin_key: refused (false, reason set) while another import of this plugin
    // is open, after limits().max_calls_per_minute calls in the last minute, or within
    // limits().cancel_memory of a Cancel. Every started call must be ended with end().
    bool try_begin(const std::string& plugin_key, std::string& reason, Clock::time_point now = Clock::now());
    void end(const std::string& plugin_key, bool cancelled, Clock::time_point now = Clock::now());

    void reset_for_testing();

private:
    struct State
    {
        bool                          open = false;
        std::deque<Clock::time_point> calls;
        Clock::time_point             cancelled_at{};
        bool                          has_cancel = false;
    };
    std::mutex                   m_mutex;
    std::map<std::string, State> m_state;
};

// ---- retention and housekeeping (PR 3, D8, D14) ----------------------------------------------------

// The install id session records carry (the ZIP cleaner's zip_work_install_id, set by the GUI).
// Without one, commit_batch writes no record and the session is never cleaned automatically.
void        set_install_id(const std::string& id);
std::string install_id();

struct CleanOptions
{
    unsigned                             max_age_days = 30; // 0: every session not in use (Clean now)
    std::time_t                          now          = 0;  // 0 = time(nullptr)
    std::vector<boost::filesystem::path> in_use;            // files on the plate (Reload from disk)
    std::function<bool()>                cancelled;
    std::uint64_t                        max_bytes_per_plugin = 0; // 0: limits().max_kept_bytes
};

struct CleanResult
{
    unsigned      removed          = 0;
    unsigned      removed_for_size = 0;
    unsigned      kept             = 0;
    unsigned      failed           = 0;
    std::uint64_t bytes_freed      = 0;
};

// One ZipWorkCleaner pass per plugin folder below imports_root(): only sessions with this
// install's record, never through a link, never in use; then the oldest until the plugin's
// folder fits max_bytes_per_plugin. The staging folder and anything that is not a plugin folder
// are left alone.
CleanResult clean_imports(const CleanOptions& options);

// Size of everything below `dir`, links not followed (0 when missing).
std::uint64_t folder_bytes(const boost::filesystem::path& dir, const std::function<bool()>& cancelled = {});

// "Clear plugin data" (D14): removes everything inside the plugin's storage folder, keeping the
// folder. Links are removed as links, never followed. False (error set) when the folder is a link
// or not a folder. The caller stops the plugin's helper first.
bool clear_storage(const boost::filesystem::path& storage_dir, std::size_t& removed, std::string& error);

// Removes <imports root>/<plugin_key> (plugin removal). Links removed as links.
bool remove_plugin_imports(const std::string& plugin_key, std::string& error);

}} // namespace Slic3r::plugin_import

#endif // slic3r_PluginImportStaging_hpp_
