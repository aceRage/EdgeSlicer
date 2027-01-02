#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r::plugin_ipc {

class Channel;

// Distinct helper exit codes. Handshake/protocol/python/spec stay 2-5; 10-14 are
// crash diagnostics so the parent can tell abort from a clean handshake failure.
inline constexpr int k_host_exit_handshake        = 2;
inline constexpr int k_host_exit_protocol         = 3;
inline constexpr int k_host_exit_python           = 4;
inline constexpr int k_host_exit_spec             = 5;
inline constexpr int k_host_exit_uncaught_std     = 10;
inline constexpr int k_host_exit_uncaught_unknown = 11;
inline constexpr int k_host_exit_terminate        = 12;
inline constexpr int k_host_exit_invalid_param    = 13;
inline constexpr int k_host_exit_abort            = 14;

// Open (or append) a diagnostic log and dup it over stderr so CPython fatal
// errors and faulthandler dump there. Best-effort: a missing path is ignored.
void set_child_diag_log_path(const std::string& path);
void child_diag(const std::string& msg);

// Child-side session. Blocks until shutdown or a fatal transport error.
int run_child(Channel& channel);

// The open shim (PluginOpenShim.cpp): webbrowser / os.startfile / subprocess "open" commands become
// host.open.* calls. Installed in every helper after the sandbox, before any plugin is imported.
// slicer_only (an unconfined helper, design 2.5): only the slicer is routed: a Popen / os.system /
// os.startfile of it with model files (to import_files) and a shutil.which for it that finds nothing;
// webbrowser, other files and other commands are left to the OS.
bool install_open_shim(std::string& error, bool slicer_only = false);
// Files outside the plugin's storage (PluginFilesShim.cpp, PluginUserFiles.hpp). Windows.
// A new empty temp folder in the plugin's own storage becomes this process's TEMP and TMP, leftovers of
// helpers that did not end cleanly are removed, and USERPROFILE names the user's profile folder (no
// access comes with the name). Before Python starts. Does nothing without the sandbox.
struct SandboxSpec;
void prepare_helper_folders(const SandboxSpec& spec);
// Removes the temp folder and the copies of sliced files. After Python has ended.
void remove_helper_folders();
// The same from EdgeSlicer's side, once the helper process has ended: most helpers are stopped, they
// do not get to clean up. Only what this helper made: the plugin's own temp folders, and for an
// unconfined helper the copies of sliced files that carry its process id.
void remove_helper_leftovers(const SandboxSpec& spec, std::int64_t pid);
// Routes Python's file functions: paths in the user's folders go to EdgeSlicer, and a look at
// orcaslicer_model in the temp folder brings in the sliced files of the open project.
bool install_files_shim(const SandboxSpec& spec, std::string& error);
// Hands over what the plugin has sent to the helper's window so far (PluginHandoffWindow.hpp) and
// waits for the answer; nothing when there is no window. Not with the GIL held.
void flush_handoff_window();

// What shutil.which("orca-slicer") answers when there is no such program (sandboxed: always): the path
// of a small text file named orca-slicer(.exe) in a new folder of the helper's temp folder. Plugins
// check that the file exists before they "start" it; the shim takes that start, and the file itself
// cannot run. Made on first use, "" when it could not be made.
std::string handoff_program_path();
std::string existing_handoff_program(); // "" when it was not made yet
void        remove_handoff_program();
// Tests: the shim's plan for one command line in a mode ("open", "reveal", "import" or "none") and
// the names that mode patches, from a scratch copy of the shim that patches nothing.
bool open_shim_plan_for_testing(const std::vector<std::string>& argv, bool slicer_only, std::string& kind,
                                std::vector<std::string>& patched, std::string& error);

} // namespace Slic3r::plugin_ipc
