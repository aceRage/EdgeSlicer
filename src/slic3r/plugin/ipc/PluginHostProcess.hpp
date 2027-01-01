#pragma once

#include "PluginIpcChannel.hpp"
#include "PluginSandbox.hpp"

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <string>
#ifdef _WIN32
#include <vector>
#endif

namespace Slic3r::plugin_ipc {

struct SpawnedHost
{
    Channel      channel;
    std::int64_t pid = 0;
#ifdef _WIN32
    void* process = nullptr; // HANDLE, owned
    void* job     = nullptr; // HANDLE, owned
#endif
#ifndef _WIN32
    int watchdog_write_fd = -1;
    int stderr_read_fd    = -1;
#endif
    int  last_wait_status = 0;
    bool wait_reaped      = false;
    // Windows: spawn_host opened the process-wide AppContainer grant session for this helper. Only
    // then may close_host revoke it: closing a plain helper (unconfined, or the test-only
    // EDGE_PLUGIN_SANDBOX=0 spawn) or a never-started one leaves another helper's grants alone.
    bool holds_grants     = false;
    // Windows: the AppContainer profile this helper runs under, held until it has ended
    // (hold_parent_sandbox_profile). Its grants always go to this one, also after a parked time.
    std::string sandbox_profile;
    // The spec was SandboxSpec::unconfined (the user's choice). Set by spawn_host.
    bool unconfined       = false;
    // Parent-chosen path passed as --host-log. Survives close_host so the caller can
    // still attach the tail after a crash.
    std::string host_log_path;

    bool valid() const { return channel.valid() && pid > 0; }
};

boost::filesystem::path helper_path();
bool                    helper_exists();

// H4: may EdgeSlicer start the helper at all? False, with a message for the user, when it is
// missing, or (Windows) when EdgeSlicer itself carries a valid Authenticode signature and the
// helper does not: a release install whose helper was swapped or stripped. Unsigned developer
// builds (neither signed) are allowed. The signature check runs once per helper path.
bool helper_runnable(std::string& reason);
// The signature rule on its own, for tests: app signed => helper must be signed.
bool helper_signature_policy_allows(bool app_signed, bool helper_signed);
// True when this EdgeSlicer executable carries a valid Authenticode signature (Windows release
// builds). Always false on macOS and Linux for now. Checked once per process.
bool app_is_signed_release();

// M8: the parent's own check of what the helper reported in hello_ok. Windows: an
// "appcontainer" report must match TokenIsAppContainer on the child's token. Linux: a
// "landlock+seccomp" report must match Seccomp: 2 and NoNewPrivs: 1 in /proc/<pid>/status.
// Other kinds (macOS App Sandbox is checked by the kernel in the child) pass. False with
// `why` when the report cannot be confirmed; the caller then treats the helper as unsandboxed.
bool verify_child_sandbox(const SpawnedHost& host, const SandboxReport& report, std::string& why);
// What EdgeSlicer itself sees of a running helper, independent of what the helper reported: the
// "No sandbox" badge and the [AUDIT] spawn line come from this, never from hello_ok. Windows:
// TokenIsAppContainer on the child's token. Linux: Seccomp 2 + NoNewPrivs 1 in /proc/<pid>/status.
// Unknown where EdgeSlicer cannot look (macOS: the App Sandbox is the kernel's, entitlement-based).
// (HostConfinement is declared in PluginSandbox.hpp.)
HostConfinement observe_host_confinement(const SpawnedHost& host);
const char*     host_confinement_name(HostConfinement confinement);
// Linux /proc/<pid>/status text check, for tests.
bool proc_status_shows_seccomp_filter(const std::string& status_text);

// EDGE_PLUGIN_HOST / EDGE_PLUGIN_HOST_IN_PROCESS are ignored unless this is true.
// Production never enables it; slic3rutils tests may. Hidden so a release DSO does not
// export a switch for the env gate (Russ accepted the runtime-only gate).
#if defined(__GNUC__) || defined(__clang__)
#define EDGE_PLUGIN_TEST_HOOK __attribute__((visibility("hidden")))
#else
#define EDGE_PLUGIN_TEST_HOOK
#endif
EDGE_PLUGIN_TEST_HOOK void set_allow_helper_env_overrides_for_testing(bool allow);
bool                       helper_env_overrides_allowed();
#ifdef _WIN32
// Entries that go into the AppContainer CreateProcessW env block (KEY=value).
EDGE_PLUGIN_TEST_HOOK std::vector<std::wstring> win_scrubbed_helper_env_entries_for_testing(bool unconfined = false);
#endif

// Spawn edge-plugin-host. POSIX: socketpair + fork/exec. POSIX_SPAWN_CLOEXEC_DEFAULT
// is Apple-only (glibc has no such flag), so Linux never takes a posix_spawn path.
// Linux child installs PR_SET_PDEATHSIG. Every POSIX spawn also keeps a parent-pipe
// EOF watchdog so the helper dies if the spawning thread exits while Edge lives.
// The child is placed in its own process group; kill_host signals the group so
// grandchildren die too. setsid and setpgid are denied in the Linux seccomp filter
// after the sandbox applies (the pre-exec setpgid(0,0) still runs). Linux does not
// set PR_SET_CHILD_SUBREAPER (no reap path, and orphans would become Edge zombies).
// Unconfined spec (the user's choice): no AppContainer, no grant session (another helper's grants
// stay live), default pipe security; the job keeps KILL_ON_JOB_CLOSE with a 4 GiB per-process cap
// and nothing else (D7; programs the plugin starts stay in the job and die with it, D18 a). Linux:
// the child skips Landlock/seccomp; PR_SET_PDEATHSIG and the watchdog stay.
// Windows: named pipe + Job object (KILL_ON_JOB_CLOSE, ACTIVE_PROCESS=1, no breakaway),
// create suspended, assign, resume. AppContainer ACL grants live until close_host.
// The pipe client pid must match the child. The helper env is an allow-list, not
// CreateProcessW lpEnvironment=nullptr. Exceeding the 1 GiB job memory cap is reported
// as a distinct error (not a generic closed pipe).
// Nested bubblewrap is never used (Flatpak already is bwrap).
bool spawn_host(SpawnedHost& out, std::string& error);
bool spawn_host(SpawnedHost& out, const SandboxSpec& spec, std::string& error);

void kill_host(SpawnedHost& host);
void kill_host_pid(std::int64_t pid);
#ifdef _WIN32
void kill_host_handle(void* process);
// Waits up to timeout_ms for a killed helper to have exited (tests: TerminateProcess is async).
void wait_host_handle_exit(void* process, unsigned timeout_ms);
#endif
// Stops a running helper and every program it started, from any thread, without its SpawnedHost
// (which belongs to the worker that talks to it). Windows: its own handle to the helper's job, taken
// while the helper is alive; release it before close_host, or the job outlives the close. POSIX:
// the helper's process group; valid only until the helper is reaped.
struct HostStopHandle
{
#ifdef _WIN32
    void* job = nullptr; // HANDLE
#else
    std::int64_t pid = 0;
#endif
};
HostStopHandle host_stop_handle(const SpawnedHost& host);
bool           stop_host_tree(const HostStopHandle& handle);
void           release_host_stop_handle(HostStopHandle& handle);
void close_host(SpawnedHost& host);
// close_host for a parked helper: Windows keeps one AppContainer grant session per process, and
// a parked helper's grants were already handed to another helper, so its close must not revoke
// the live session. Same as close_host elsewhere.
void close_host_keep_grants(SpawnedHost& host);
// Gives a running (parked) helper its folder grants back, as spawn_host applied them for `spec`, under
// the profile it was started with; whichever helper's grants were live loses them. Windows only; true
// elsewhere, and for a helper that was started without the sandbox.
bool regrant_host_sandbox(const SpawnedHost& host, const SandboxSpec& spec, std::string& error);

// Drain the child's captured stderr (POSIX spawn redirects fd 2 to a pipe). Empty on Windows.
std::string drain_host_stderr(SpawnedHost& host);
// Human-readable waitpid / GetExitCodeProcess result after close_host.
std::string host_exit_summary(const SpawnedHost& host);
// The job's per-process memory cap: 1 GiB sandboxed, 4 GiB unconfined (D7).
std::uint64_t host_job_memory_limit_bytes(bool unconfined);
// True when the child was killed for exceeding JOB_OBJECT_LIMIT_PROCESS_MEMORY.
bool host_exceeded_job_memory_limit(const SpawnedHost& host);
// On closed-pipe / early-exit, wait briefly, record GetExitCodeProcess / waitpid, and
// append the exit code plus the last ~40 lines of host_log_path (and POSIX stderr).
void enrich_host_error(SpawnedHost& host, std::string& error);

} // namespace Slic3r::plugin_ipc
