#ifndef slic3r_PluginUserFiles_hpp_
#define slic3r_PluginUserFiles_hpp_

// Files outside its own storage a sandboxed plugin may use (docs/HLSD/plugin-permissions.md, "Saving
// into the user's folders"):
//
//  - Saving into Downloads, Documents, Desktop, Pictures, Music, Videos and the folders below them,
//    after the user said yes for that folder. The OS sandbox stays as it is: EdgeSlicer opens the file
//    itself, without following a link, checks what is open now, and hands the plugin's helper a handle
//    that can write this one file and nothing else.
//  - The sliced files of the open project (Orca plugins look for them in %TEMP%/orcaslicer_model),
//    read only, handed over the same way.
//  - A copy of the open project as a 3MF (orca.host.plater().export_3mf_copy()), after the user said yes
//    for this plugin. EdgeSlicer makes it in its own folder, without printer logins and the like
//    (libslic3r/Format/SharedProjectCopy.hpp), and hands over a handle that can only read it. Where the
//    bytes go then is subject to the same rules as any other file the plugin writes.
//
// Everything is decided here, on the EdgeSlicer side, from EdgeSlicer's own records: the helper only
// names a path. Windows only; elsewhere every call is refused and the helper does not make any.
//
// No wx here: the questions go through FilesUi, which the GUI implements (GUI/PluginFolderDialog.cpp)
// and tests replace.

#include <nlohmann/json.hpp>

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace plugin_files {

inline constexpr const char* k_method_open       = "host.files.open";
inline constexpr const char* k_method_folder     = "host.files.make_folder";
inline constexpr const char* k_method_rename     = "host.files.rename";
inline constexpr const char* k_method_remove     = "host.files.remove";
inline constexpr const char* k_method_stat       = "host.files.stat";
inline constexpr const char* k_method_slice_list = "host.files.slice_list";
inline constexpr const char* k_method_slice_open = "host.files.slice_open";
inline constexpr const char* k_method_project    = "host.files.project_copy";
inline constexpr const char* k_method_copied     = "host.files.project_copied";
bool is_files_method(const std::string& method);
// True when the call may end in a question, so the helper waits for the person.
bool may_ask(const std::string& method);

// ---- the user's folders ----------------------------------------------------------------------------

struct UserFolders
{
    std::string              home;    // the user's profile folder
    std::vector<std::string> folders; // Downloads, Documents, ... as Windows names them, and <home>/<name>
};
UserFolders user_folders();
// Tests and test copies: these folders instead of the real ones. An empty list restores them.
void set_user_folders_for_testing(const std::vector<std::string>& folders);

// "" and the folder as it is stored (its real place, without a trailing separator) when a plugin may be
// allowed to save there; else why not (for the Plugins inspector). The folder must exist.
std::string save_folder_refusal(const std::string& plugin_key, const std::string& folder, std::string& stored);

// ---- questions -------------------------------------------------------------------------------------

struct FolderQuestion
{
    std::string plugin_key;
    std::string plugin_name;
    std::string folder;             // what is asked for, and the folders below it
    std::string file;               // the file it wants to save there now; empty for a new folder
    bool        new_folder = false; // the folder is not there yet
    bool        replaces   = false; // a file of that name is there
    bool        once       = true;  // false: "Allow once" would change nothing (the call is over)
};

struct ProjectQuestion
{
    std::string plugin_key;
    std::string plugin_name;
};

enum class FolderAnswer { Deny, Once, Always };

// Called on the worker thread that serves the plugin; implementations marshal to the UI themselves.
class FilesUi
{
public:
    virtual ~FilesUi() = default;
    virtual bool         can_ask()                                                                  = 0;
    virtual FolderAnswer ask(const FolderQuestion& question)                                        = 0;
    // Asks when the UI has time; the call does not wait.
    virtual void ask_later(const FolderQuestion& question, std::function<void(FolderAnswer)> done) = 0;
    // Where EdgeSlicer keeps the sliced files of the project that is open now; "" when there is none.
    virtual std::string slice_folder()                                                              = 0;
    // Tells the user, without waiting, that a folder they allowed cannot be opened to the sandbox.
    virtual void report_left_out(const std::string& plugin_name, const std::vector<std::string>& folders) = 0;
    // May the plugin have copies of the open project?
    virtual FolderAnswer ask_project(const ProjectQuestion&) { return FolderAnswer::Deny; }
    // Writes the copy to path (UTF-8); work_folder is a name for a folder it may use meanwhile. False with
    // the reason for the plugin, and no file, when there is no project to copy now.
    virtual bool write_project_copy(const std::string& /*path*/, const std::string& /*work_folder*/, std::string& error)
    {
        error = "EdgeSlicer runs without its window";
        return false;
    }
};
FilesUi& gui_files_ui();
void     set_files_ui_for_testing(FilesUi* ui); // a new one also forgets every question asked before

// ---- calls -----------------------------------------------------------------------------------------

inline constexpr const char* k_refused_prefix = "PermissionError: ";

struct FilesCall
{
    std::string    method;
    std::string    plugin_key;
    std::string    plugin_name;
    nlohmann::json args;
    bool           may_block_on_ui = true;
    bool           during_load     = false;
    bool           unconfined      = false;
    // The helper process that asked (HANDLE, EdgeSlicer's own one): handles are made for it.
    void*          helper_process  = nullptr;
    // Folders of the plugin's read-and-write permission Windows could not open to the sandbox
    // (plugin_ipc::sandbox_ungranted_folders): saved into from here.
    std::vector<std::string> left_out;
};

struct FilesOutcome
{
    bool           ok = false;
    nlohmann::json value; // {"failed": word} for what Python reports as an OSError
    std::string    error; // starts with k_refused_prefix for a refusal
};

// open: {path, mode: r|w|x|a|c, update} -> {handle, created} or {direct: true} when the plugin's own
//   permissions reach the path and the helper opens it itself.
// make_folder: {path}; rename: {path, to, replace}; remove: {path}; stat: {path};
// slice_list: {} -> {files: [{name, size, mtime}]}; slice_open: {name} -> {handle}.
// project_copy: {} -> {handle, size}. The file is gone when the last handle to it is closed.
// project_copied: {path}: the plugin wrote such a copy there (remove_project_copies).
FilesOutcome run_files_call(const FilesCall& call);

// Its helper has ended, by itself or not: removes the copies of the project it wrote into the plugin's
// storage folder, except what the plugin changed, moved or replaced since.
void remove_project_copies(const std::string& plugin_key);
// The largest project copy that is handed over, 0 for the normal limit.
void set_project_copy_limit_for_testing(std::uint64_t bytes);

// ---- what is remembered ----------------------------------------------------------------------------

// A new run of the plugin: "Allow once" and "Don't allow" of the last one are over.
void begin_run(const std::string& plugin_key);
// Its helper has stopped: also which files it saved is forgotten.
void forget(const std::string& plugin_key);
// Folders of a read-and-write permission that could not be opened to the sandbox: the user is told.
void report_left_out(const std::string& plugin_key, const std::vector<std::string>& folders);
// True for a file the plugin saved through a call above and nobody replaced since. Such a file may be
// imported, opened or shown like one in the plugin's own folder.
bool saved_by_plugin(const std::string& plugin_key, const boost::filesystem::path& path);

// Takes the targets that mean Orca's folder of sliced files (.../orcaslicer_model/...) out of a
// permission list: below the temp folder or the plugin's storage only. True when there was one.
bool take_slice_targets(const boost::filesystem::path& storage_dir, std::vector<std::string>& targets);

}} // namespace Slic3r::plugin_files

#endif // slic3r_PluginUserFiles_hpp_
