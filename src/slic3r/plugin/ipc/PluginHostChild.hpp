#pragma once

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
// slicer_only (an unconfined helper, design 2.5): only a Popen / os.system of the slicer executable
// with model files is routed (to import_files); webbrowser, os.startfile and other commands are
// left to the OS.
bool install_open_shim(std::string& error, bool slicer_only = false);
// Tests: the shim's plan for one command line in a mode ("open", "reveal", "import" or "none") and
// the names that mode patches, from a scratch copy of the shim that patches nothing.
bool open_shim_plan_for_testing(const std::vector<std::string>& argv, bool slicer_only, std::string& kind,
                                std::vector<std::string>& patched, std::string& error);

} // namespace Slic3r::plugin_ipc
