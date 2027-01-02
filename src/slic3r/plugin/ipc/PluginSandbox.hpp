#pragma once

#include <nlohmann/json.hpp>

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r {
struct PluginPermissions;
struct PluginDescriptor;
} // namespace Slic3r

namespace Slic3r::plugin_ipc {

// Kind string reported in hello_ok.sandbox.kind. "none" means the OS sandbox was not applied.
inline constexpr const char* k_sandbox_kind_none             = "none";
inline constexpr const char* k_sandbox_kind_landlock_seccomp = "landlock+seccomp";
inline constexpr const char* k_sandbox_kind_appcontainer     = "appcontainer";
inline constexpr const char* k_sandbox_kind_app_sandbox      = "app-sandbox";
inline constexpr const char* k_sandbox_kind_seatbelt_probe   = "seatbelt-probe";

// Test-only env (honoured only when helper env overrides are allowed, same as Phase 7).
inline constexpr const char* k_env_sandbox_disable           = "EDGE_PLUGIN_SANDBOX";
inline constexpr const char* k_env_sandbox_force_unavailable = "EDGE_PLUGIN_SANDBOX_FORCE_UNAVAILABLE";
inline constexpr const char* k_env_sandbox_seatbelt_probe    = "EDGE_PLUGIN_SANDBOX_SEATBELT_PROBE";
inline constexpr const char* k_env_sandbox_bwrap             = "EDGE_PLUGIN_SANDBOX_BWRAP";

struct SandboxPath
{
    std::string path;
    bool        write = false;
    // Windows: apply a Low-IL mandatory label when the helper needs to write (plugin_data,
    // host-log, write_root, and user fs_readwrite). Skip if the path is already Low; restore
    // only a label this process added.
    bool low_label = false;
    // User fs_readwrite only: the path is left out (sandbox_ungranted_folders) if its permissions or
    // the Low label cannot be set, also not with a WRITE_OWNER the owner adds for the moment.
    // Edge work dirs (plugin_host, plugin_data, write_root) warn and continue.
    bool fail_closed_low = false;
    // The plugin's own storage folder (plugin_data/<key>). Windows: everything already in it gets
    // the Low label before the helper starts, and keeps it when the grant is revoked, so the
    // Low-IL helper can always write files an earlier helper session, EdgeSlicer or an
    // in-process run left there (no-write-up made them read-only to the helper).
    bool own_storage = false;
};

// What the child should lock down to. Built on the Edge side from p4 grants plus the
// bundled Python tree, the plugin dir, and the post-process G-code folder.
struct SandboxSpec
{
    std::string plugin_key;
    std::string python_home;
    std::string plugin_root;
    std::string write_root; // extra writable path for tests; post-process G-code is a file in plugin_data (k_field_gcode_file)
    // Parent AppContainer grants a non-inherited traverse ACE on this folder (not list/read).
    std::string              data_dir;
    std::vector<SandboxPath> extra_paths;
    // Owner decision 2026-12-04 (proposal C, the Chromium lpacChromeInstallFiles pattern): the shared
    // read-only runtime trees every helper reads (python_home and the helper folder, resources and
    // shared packages entries of extra_paths, after the secret-store narrowing). Windows gives them
    // one permanent read-only ACE for the EdgeSlicer plugin runtime capability SID, which every
    // helper token carries, instead of a per-plugin grant that each helper switch rewrote. Parent
    // only; never write, never a secret store.
    std::vector<std::string> shared_runtime_paths;
    // Shared runtime roots the narrowing dropped or split (they reach a secret store, e.g. a portable
    // copy whose data folder sits inside the install folder): a permanent ACE on one is removed.
    std::vector<std::string> shared_runtime_withdrawn;
    bool                     allow_network = false;
    // Owner 2026-12-01: local-network access, only for a plugin the user allowed (per plugin and
    // version, trust.json). Windows: the AppContainer also gets privateNetworkClientServer, which
    // internetClient alone does not include. Part of the spec, so a helper is restarted whenever
    // it changes and a LAN-allowed and a non-LAN plugin never share a helper's grants.
    bool                     allow_lan     = false;
    // The plugin's network grants name a local-network host (sandbox_network_target_kind == Lan):
    // the first use asks the user when no decision exists yet. Not sent to the helper.
    bool                     lan_wanted    = false;
    // Version the LAN decision is bound to (descriptor version). Not sent to the helper.
    std::string              plugin_version;
    // Owner 2026-12-01 (option 2): services on this computer, reached through EdgeSlicer's HTTP
    // relay (PluginLocalhostRelay.hpp). Only for a plugin the user allowed (per plugin and version,
    // trust.json "localhost"). The helper installs the Python shim when set; EdgeSlicer checks
    // every request again. Part of the spec equality, so a change restarts the helper.
    bool                     allow_localhost  = false;
    // The plugin's network grants name localhost, 127.0.0.0/8, ::1 or this PC's own address: the
    // first use asks when no decision exists yet. Not sent to the helper.
    bool                     localhost_wanted = false;
    // This PC's own addresses at spawn, so the helper's shim also relays them (only with
    // allow_localhost). Not part of the spec equality: a stale list only means a direct attempt.
    std::vector<std::string> relay_hosts;
    bool                     allow_exec    = false;
    // Parent-gated EDGE_PLUGIN_SANDBOX_SEATBELT_PROBE. Carried in hello so the child can apply
    // the labelled probe without honouring raw env (that would be reachable in release).
    bool dev_seatbelt_probe = false;
    // Unsandboxed mode (tests/design_plugins_unsandboxed_mode.md, UM-1): the user chose "Run without
    // the sandbox" for this plugin's current files and the global key is on (unconfined_effective).
    // Set only by make_sandbox_spec on the EdgeSlicer side; nothing the plugin sends can set it. The
    // helper then starts as a plain process: no AppContainer, no grant session, no Landlock/seccomp,
    // a job that only kills on close (4 GiB cap, D7). Part of the spec equality, so switching either
    // way restarts the helper and an unconfined and a sandboxed plugin never share one.
    bool unconfined = false;
    // Only with `unconfined`: the plugin's own packages folder (plugin_private::packages_dir). The helper
    // puts it on sys.path instead of the shared one and never works it out itself. It is in no path list
    // of a sandboxed spec.
    std::string private_packages;
    // Windows, sandboxed: the user's profile folder (the helper's USERPROFILE) and the folders whose files
    // EdgeSlicer opens for the plugin after a question (PluginUserFiles.hpp). Names only, no access; the
    // helper's shim sends calls for them to EdgeSlicer. Not part of the equality: a stale list only
    // means a refusal.
    std::string              user_home;
    std::vector<std::string> user_folders;
    // Not sent: the tree hash the choice was found for (what the watch compares with trust.json).
    std::string unconfined_sha256;
};

struct SandboxReport
{
    bool        applied = false;
    std::string kind    = k_sandbox_kind_none;
    std::string detail;
    int         landlock_abi = 0;
    bool        network      = false;
    bool        exec         = false;
    // True when the shipping sandbox is applied but weaker than the current policy
    // (Linux Landlock ABI < 3 has no truncate; ABI < 6 has no abstract-unix/signal scopes).
    // Fail-closed still requires applied.
    bool degraded = false;
};

// Fail-closed handshake: only these kinds skip the Don't-run prompt. seatbelt-probe
// is labelled isolation for tests and does not satisfy production.
inline bool sandbox_kind_is_shipping(const std::string& kind)
{
    return kind == k_sandbox_kind_landlock_seccomp || kind == k_sandbox_kind_appcontainer || kind == k_sandbox_kind_app_sandbox;
}

struct SandboxProbe
{
    std::string os_name;
    bool        available = false;
    std::string reason; // why available is false, or a short note when true
    int         landlock_abi   = 0;
    bool        landlock       = false;
    bool        seccomp        = false;
    bool        appcontainer   = false;
    bool        app_sandbox    = false;
    bool        inside_flatpak = false;
    bool        bwrap_on_path  = false;
};

nlohmann::json sandbox_spec_to_json(const SandboxSpec& spec);
bool           sandbox_spec_from_json(const nlohmann::json& json, SandboxSpec& spec, std::string& error);
nlohmann::json sandbox_report_to_json(const SandboxReport& report);
SandboxReport  sandbox_report_from_json(const nlohmann::json& json);

bool sandbox_specs_equal(const SandboxSpec& a, const SandboxSpec& b);

// Where a network grant points. Lan: RFC 1918 / link-local / CGNAT / IPv6 ULA and link-local
// addresses, and names that only resolve on a local network (no dot, .local, .lan, .home,
// .home.arpa, .internal). Loopback: localhost, 127.0.0.0/8, ::1 (a different mechanism on
// Windows, not covered by the LAN permission). A target is a URL, host, host:port or [v6]:port.
enum class NetworkTargetKind { Internet, Lan, Loopback, Invalid };
NetworkTargetKind sandbox_network_target_kind(const std::string& target);
bool              permissions_want_lan(const PluginPermissions& permissions);
// The grants name localhost / 127.0.0.0/8 / ::1 or this PC's own address WITH a port.
bool              permissions_want_localhost(const PluginPermissions& permissions);

// Whether a helper starts with internet access at the OS level (SandboxSpec::allow_network).
// Windows: always (the audit hook asks per host, so an Allow takes effect in the running helper).
// Elsewhere: only with a network grant.
bool sandbox_internet_at_start(const PluginPermissions& permissions);

// The AppContainer network capabilities a helper for this spec gets (Windows): internetClient
// when the plugin holds a network grant, privateNetworkClientServer only when allow_lan.
std::vector<std::string> sandbox_network_capability_names(const SandboxSpec& spec);

// Probe this OS. Landlock ABI 0 on Linux means unavailable (fail closed, never a silent skip).
SandboxProbe probe_os_sandbox();
bool         os_sandbox_available();
std::string  expected_sandbox_kind();

// True inside a Flatpak sandbox (/.flatpak-info or FLATPAK_ID). Nested bwrap is never used.
bool running_inside_flatpak();

// Build the spec for a plugin execute: python home, plugin dir, extra writable test root, p4 grants.
SandboxSpec make_sandbox_spec(const std::string& plugin_key, const std::string& write_root = {});
SandboxSpec make_sandbox_spec(const PluginDescriptor& descriptor, const PluginPermissions& permissions, const std::string& write_root);

// ---- Unsandboxed mode (UM-1) -------------------------------------------------------------------
// What EdgeSlicer saw of a running helper's token (observe_host_confinement, PluginHostProcess.hpp).
enum class HostConfinement { Unknown, Confined, Unconfined };
// The child's report for a helper started without the sandbox by the user's choice.
inline constexpr const char* k_unconfined_detail = "user chose no sandbox";
// Windows and Linux. macOS needs a second helper signed without the app-sandbox entitlement (UM-4).
bool unconfined_platform_supported();
// The per-plugin switch may be offered: platform supported, global key on, and the plugin is
// trusted (signed or approved locally). The key only reveals the switch; it changes no plugin.
bool unconfined_switch_available(const std::string& plugin_key);
// This plugin's helper starts without the sandbox: platform supported, global key on, and a
// trust.json "unconfined" entry for exactly the plugin's current tree hash. Hashes the tree only when
// the key is on and an entry for the key exists; false (sandboxed) on any doubt.
bool unconfined_effective(const std::string& plugin_key);
// The choice counts (as above), whether or not the plugin's packages are in place yet. A plugin with
// Python requirements runs without the sandbox only once they are in its own folder; until then, or
// when that failed, it runs sandboxed.
bool unconfined_chosen(const std::string& plugin_key);
// The preference and its copy in trust.json (TrustStore::allow_unconfined) both say yes.
bool unconfined_mode_allowed();
// Records / drops the user's choice for the plugin's current files (UM-2's dialog and card call these;
// UM-1 has no UI). set fails when the platform is unsupported, the global key is off, or the plugin
// is not trusted. `shown_sha256` (unconfined_choice_hash() taken before the question was shown): the
// choice is refused when the files changed meanwhile.
std::string unconfined_choice_hash(const std::string& plugin_key);
bool choose_unconfined(const std::string& plugin_key, std::string& error, const std::string& shown_sha256 = {});
bool choose_sandboxed(const std::string& plugin_key, std::string& error);
// The one-time warning shown before the choice (GUI/PluginSandboxDialog.cpp). Says plainly that the
// plugin gets the user's full rights and that EdgeSlicer cannot keep its secrets from it. Translated
// UTF-8. The plugin's name and version are its own text: control characters are dropped and long ones
// cut, so they cannot rearrange the question.
struct UnconfinedWarning
{
    std::string              question; // Run "<name>" without the sandbox?
    std::string              identity; // <name> <version>
    std::string              intro;
    std::vector<std::string> points;
    std::string              outro;
    std::string              consent;  // the tick box
};
UnconfinedWarning unconfined_warning(const std::string& plugin_name, const std::string& plugin_version);
// The same as one text (tests, logs).
std::string unconfined_warning_message(const std::string& plugin_name, const std::string& plugin_version,
                                       const std::string& trust_line);
std::string plugin_text_for_dialog(const std::string& text, std::size_t max_chars = 80);

struct UnconfinedPlugin
{
    std::string plugin_key;
    std::string name;
};
// The installed plugins whose stored choice still matches their files, whatever the global key says:
// the ones that would run without the sandbox again when it is turned on.
std::vector<UnconfinedPlugin> stored_unconfined_plugins();
// Plugins whose files changed since the user's choice and that are approved to run (an update): their
// stale entry is removed and they are returned once, for the "runs in the sandbox again" notice.
// Empty while the global key is off. A plugin that is not approved yet keeps its entry (it does not
// run, and the entry matches nothing).
std::vector<UnconfinedPlugin> take_updated_unconfined_plugins();

// H5: drops grants that are or lie inside an EdgeSlicer secret store and narrows directory
// grants that contain one to their direct entries (PluginAuditManager::secret_store_paths()).
// make_sandbox_spec() calls it last; public for tests.
void narrow_grants_around_secret_stores(SandboxSpec& spec);

// The read-only grants of a spec (python_home, plugin_root, read-only extra paths) that lie inside
// another read-only grant of the same spec that is an existing folder: an installed copy's python and
// resources folders inside the helper's folder. On Windows the outer inheritable ACE already reaches
// them; granting them again rewrote the whole tree on every helper switch (owner hand test
// 2026-12-04: 7-12 s per switch). Windows grants these last and only when access is not inherited.
std::vector<std::string> nested_readonly_grants(const SandboxSpec& spec);

// Windows: the capability every plugin helper token carries for the shared runtime ACEs
// (SandboxSpec::shared_runtime_paths), as an SDDL SID string; empty elsewhere or when it cannot be
// derived. Remove the ACE with: icacls <folder> /remove:g *<this SID> /t /c
std::string shared_runtime_capability_sid();
// Windows: how many times this process wrote a shared runtime ACE (a tree walk). Tests.
std::uint64_t shared_runtime_ace_writes_for_testing();

// ---- Packaging (docs/plugins/packaging.md) ------------------------------------------------------
// What `edge-plugin-host --runtime-acl install|remove` and `--remove-plugin-profiles` do. The NSIS
// installer of an EDGE_PYTHON_PLUGINS=ON package runs them; nothing else does. No-ops (true, one
// report line) outside Windows.
//
// install: give the shared runtime capability its read-only, inheritable ACE on an installed tree:
// the folder itself, then python/ and resources/ inside it (they normally inherit it). A tree that
// ALL APPLICATION PACKAGES can already read (a Program Files install) is left alone. Run elevated by
// the installer on every install, so an upgrade or a repair install re-applies it; the running app
// still checks (and, where it may, writes) the same ACE at every helper start.
bool install_shared_runtime_acl(const std::string& install_root, std::vector<std::string>& report);
// remove: drop that ACE where it is explicit (the folder, python/, resources/). Uninstall only.
bool remove_shared_runtime_acl(const std::string& install_root, std::vector<std::string>& report);
// Delete this Windows user's EdgeSlicer plugin AppContainer profiles (monikers EdgeSlicer.ph.* and
// EdgeSlicer.t.*, those of earlier versions included): their registry mappings and
// %LOCALAPPDATA%\Packages folders. A real uninstall
// only (the installer skips it on the silent uninstall an upgrade runs). Returns how many it deleted.
int delete_all_plugin_appcontainer_profiles(std::vector<std::string>& report);
// False when the volume holding `path` keeps no file permissions (FAT32 / exFAT): an AppContainer
// cannot be confined there, so the helper must not start with its data folder, its own folder or the
// bundled Python on such a volume. True on NTFS / ReFS, when the path does not exist yet (its parent
// is checked) and when Windows cannot say (logged). Always true outside Windows.
bool volume_keeps_file_permissions(const std::string& path, std::string* why = nullptr);

// make_sandbox_spec caches each plugin's narrowing (keyed on every input). Called on any trust.json
// save and on plugin install / update / remove / permission changes; the next spec is built afresh.
void invalidate_sandbox_spec_cache();
// Invalidates when it goes out of scope, i.e. after the change it guards (every return path).
struct ScopedSandboxSpecInvalidation
{
    ScopedSandboxSpecInvalidation() = default;
    ScopedSandboxSpecInvalidation(const ScopedSandboxSpecInvalidation&) = delete;
    ScopedSandboxSpecInvalidation& operator=(const ScopedSandboxSpecInvalidation&) = delete;
    ~ScopedSandboxSpecInvalidation() { invalidate_sandbox_spec_cache(); }
};
struct SandboxSpecCacheStats
{
    std::uint64_t hits   = 0;
    std::uint64_t misses = 0;
};
SandboxSpecCacheStats sandbox_spec_cache_stats();
// Tests: false always narrows afresh (the reference for "a hit equals a fresh build"). Clears the cache.
void set_sandbox_spec_cache_enabled_for_testing(bool enabled);

// Writable directory for the helper diagnostic log: write_root if set, else <data_dir>/plugin_host.
std::string host_child_log_dir(const SandboxSpec& spec);
std::string host_child_log_path(const SandboxSpec& spec);

// Child: apply the OS sandbox. Fail closed (return false) rather than skip. Called after
// CPython starts (so encodings/libpython are already mapped) and before load/execute so a
// plugin import cannot observe the unsandboxed filesystem. Landlock/seccomp are inherited.
bool apply_os_sandbox(const SandboxSpec& spec, SandboxReport& report, std::string& error);

// Parent: Windows AppContainer + ACLs around CreateProcess. No-op on POSIX (child-applied).
// Returns false when the platform requires a parent-applied sandbox and it cannot be set up.
// `running_profile`: the profile a running helper was started under (SpawnedHost::sandbox_profile), when
// it gets its grants back. Empty for a new helper, which gets the first profile no other EdgeSlicer uses.
bool  prepare_parent_sandbox(const SandboxSpec& spec, std::string& error, const std::string& running_profile = {});
// Windows: folders and files of fs_readwrite grants the last prepare_parent_sandbox had to leave out because
// this user may not change their permissions. The helper cannot reach them itself; EdgeSlicer writes there
// for the plugin (PluginUserFiles.hpp). Same thread as prepare_parent_sandbox. Empty elsewhere.
std::vector<std::string> sandbox_ungranted_folders();
// Windows: marks the profile of the session just prepared as this EdgeSlicer's until the release, and
// returns its name. The journal cannot say that: a parked helper has no grants and so no entry there. While
// it is held no other EdgeSlicer starts a helper under it or deletes it. `share` makes it last as long as
// the helper process too, should this EdgeSlicer die first.
bool  hold_parent_sandbox_profile(std::string& profile, std::string& error);
void  share_parent_sandbox_profile_hold(const std::string& profile, void* helper_process);
void  release_parent_sandbox_profile(const std::string& profile);
void* parent_sandbox_security_capabilities(); // Windows STARTUPINFOEX blob; nullptr elsewhere
void  close_parent_sandbox();
// Windows: revoke package-SID ACEs and restore Low-IL labels listed in the grant journal
// left by a crash/kill, then delete the journal. No-op on POSIX, in the helper, and when
// no journal exists. Call on every **parent** process start that can spawn the helper
// (GUI PluginManager::initialize, CLI after data_dir is set, and prepare). The journal
// is parent-only at `{spec.data_dir or data_dir()}/plugin_host_acl/acl_journal.json` (not
// the helper-writable `plugin_host` log dir, and not `%LOCALAPPDATA%` / Packages\\*\\AC).
// The path is resolved once at grant time and stored on the session; close/revoke never
// re-reads the global. An explicit DACL excludes the package SID and ALL APPLICATION
// PACKAGES. Sweep accepts only SIDs that match a derived `EdgeSlicer.ph.*` /
// test `EdgeSlicer.t.*` profile name stored on the session, today's or an earlier
// version's form (empty profile_name is rejected). ACE revoke and Low-label restore on a recorded grant path are
// allowed for that session's python_home / helper / resources / data_dir even when
// those paths sit outside this process's current roots (moved install, portable
// copy, test binary vs GUI). Hosted `fs_readwrite` trees (`<dir>/*`) get package-SID
// modify and a Low label when needed for writes; a bare directory is an exact grant
// (audit policy) and is not an OS tree grant. Close/sweep restore only a label this
// process added (a user root that cannot be labelled is left out of the grants). Edge work dirs
// warn and continue if the Low label cannot be set. Close/sweep skip
// the grant root unless this process added the label, and apply grant-time
// (the earliest stamp for that SID/session) before any label removal. Copy-replace of
// Low-IL files stays inside this process's known user-rw roots (current data_dir,
// remembered spec data_dirs, plugin dirs, python_home, helper, resources, temp)
// and only rewrites files created at/after the session grant time that are
// Low-labelled, singly linked,
// and have no extra ADS (MoveFileEx replace; original kept if the move fails).
// Write roots also get an inheritable user/SYSTEM ACE (GRANT_ACCESS, no child
// propagate; journaled, restored on close) so helper-created files are not left
// with an empty DACL after the package ACE is revoked. Close stamps explicit
// owner ACEs only on files created at/after grant time (and edge-plugin-host.log)
// and never downgrades existing ACEs. Copy-replace temps get an explicit owner
// DACL. ERROR_ACCESS_DENIED on a stream/link query is not treated as extra ADS.
// A session is rewritten
// with only the remainder and kept if any grant was skipped or failed; the
// journal is deleted only after every grant in every session is removed.
// Sweep skips a session whose recorded owner pid is still alive (same start
// time), so two Edge processes sharing a data_dir do not revoke each other.
// Journal load-modify-write is serialized with a per-path Local\\ mutex. The permission lists of the
// folders themselves are changed under a second, PC-wide lock (Global\\EdgeSlicer.plugin_acl_edit,
// always taken last), since EdgeSlicers with other data folders share the install and user folders.
// Waiting for either is bounded: a start is then refused with a message, a close or sweep leaves the
// rest in the journal, and a later start in the same EdgeSlicer (or the next one) finishes it.
// Leftover package-SID ACEs are recorded even when RX is already present.
// ALL APPLICATION PACKAGES RX (Program Files) is not journaled. A missing journal
// directory is created; spawn fails only when no data dir is resolvable.
void sweep_stale_parent_sandbox_grants();
// Windows: DeleteAppContainerProfile for this exact plugin_key on **permanent uninstall**
// only: its profiles for the current data folder, except one that another EdgeSlicer uses. The one under an
// earlier version's name stays for the uninstaller: it belongs to every data folder of this Windows user,
// and nothing tells whether an older EdgeSlicer runs the plugin under it.
// Never general cleanup, never close_host, never test teardown of a pre-existing profile.
// No-op elsewhere, if the profile is missing, or while a host still uses it.
void delete_parent_sandbox_profile(const std::string& plugin_key);
// Test-only: DeleteAppContainerProfile iff this process's CreateAppContainerProfile
// succeeded (not ERROR_ALREADY_EXISTS). No-op on POSIX and for pre-existing profiles.
void delete_test_created_parent_sandbox_profile(const std::string& plugin_key);
// Test-only: the same for every key, after a test case and at the end of a test run. `keep_last` leaves
// the profile created last: its helper may still run.
void delete_all_test_created_parent_sandbox_profiles(bool keep_last = false);
// Test harness: honour `test.` plugin keys as EdgeSlicer.t.* AppContainer monikers.
// Production never enables this; without it, `test.*` hashes to EdgeSlicer.ph.* like any other key.
void set_test_only_plugin_keys_for_testing(bool enable);

#ifdef _WIN32
// Named-pipe SECURITY_ATTRIBUTES that lets the AppContainer SID connect. nullptr when unused.
void* parent_sandbox_pipe_security_attributes();
// Fixed-length profile name: a prefix and 192 bits of a SHA-256 over the data folder, the slot (0, or the
// next free one when the same data folder is open in several EdgeSlicers) and the key. Empty when SHA-256
// is not available.
std::wstring win_appcontainer_profile_name(const std::string& plugin_key, const std::string& data_dir, unsigned slot = 0);
// The capability that opens the shared packages and certificates of one data folder to its helpers.
std::string data_folder_runtime_capability_sid(const std::string& data_dir);
// The name before that (64-bit FNV-1a), which is only cleaned up after, and the check that says which
// profile names are EdgeSlicer's.
std::wstring win_legacy_appcontainer_profile_name_for_testing(const std::string& plugin_key);
bool         win_is_plugin_profile_name_for_testing(const std::wstring& name);
// Named-pipe SECURITY_DESCRIPTOR used for AppContainer IPC. DACL grants GENERIC_ALL to the
// package SID, the current process TokenUser, and SYSTEM (not BA: a non-elevated token has
// Administrators as deny-only, so the user/groups check fails). SACL is Low IL + no-write-up.
// Caller LocalFree's *out_sd. container_sid / out_sd are PSID / PSECURITY_DESCRIPTOR.
bool win_build_pipe_security_descriptor(void* container_sid, void** out_sd, std::string& error);
// Paths that received a package-SID ACE during the current prepare (skipped RO grants omitted).
std::vector<std::string> win_granted_paths_for_testing();
// True when the process (a HANDLE) runs with the named AppContainer capability (e.g.
// "privateNetworkClientServer") in its token. Tests check the helper's grants with it.
bool                     win_process_has_capability_for_testing(void* process, const std::string& capability_name,
                                                                std::string* why = nullptr);
std::wstring             win_current_package_sid_string_for_testing();
// Last package SID from prepare. Survives close_parent_sandbox (current is cleared).
std::wstring             win_last_package_sid_string_for_testing();
// Drop in-memory grant state without revoking or deleting the journal (crash simulation).
void win_abandon_grants_for_testing();
// The lock around every DACL edit, the lock of one journal file, and how long one start, close or
// sweep waits for them (0: the built-in limits). A test that holds the first one for long gives it a name
// of its own ("" = the real one), so it does not hold up test processes beside it.
std::wstring win_acl_edit_mutex_name_for_testing();
void         win_set_acl_edit_mutex_name_for_testing(const std::wstring& name);
std::wstring win_acl_journal_mutex_name_for_testing(const std::string& journal);
void         win_set_acl_wait_for_testing(unsigned ms);
bool win_path_has_low_integrity_label(const std::string& path);
bool win_apply_low_integrity_label_for_testing(const std::string& path);
// Restore the default (no Low ML ACE). Used after Edge writes hosted G-code out of plugin_data.
// If LABEL_SECURITY_INFORMATION fails (no WRITE_OWNER), copy-replaces a regular file as the user.
void        win_clear_low_integrity_label(const std::string& path);
std::string win_acl_journal_path_for_testing();
bool        win_low_label_used_copy_replace_for_testing();
// Whether the original permissions of a folder granted for writing are still noted (they are until the
// last helper that may write there is gone).
bool        win_folder_baseline_exists_for_testing(const std::string& path);
// Packages\<family>\AC when the current AppContainer SID is known; empty otherwise.
std::wstring win_appcontainer_localappdata_path();
// Pre-create a profile without recording it as test-created (simulates a leftover).
bool win_create_appcontainer_profile_for_testing(const std::string& plugin_key, std::string& error);
bool win_appcontainer_profile_exists_for_testing(const std::string& plugin_key);
#endif

// Test-only: EDGE_PLUGIN_SANDBOX=0 / FORCE_UNAVAILABLE, same gate as EDGE_PLUGIN_HOST.
bool sandbox_env_disable_requested();
bool sandbox_env_force_unavailable();
bool sandbox_env_seatbelt_probe();
bool sandbox_env_bwrap_requested();

// Fail-closed prompt. Default button is Don't run. Production never stores an override unless
// the user explicitly chooses Run anyway. Tests install a seam; an unset seam denies.
enum class SandboxUnavailableChoice { DontRun, RunUnsandboxed };

using SandboxUnavailablePrompt = std::function<SandboxUnavailableChoice(const std::string& plugin_key, const std::string& reason)>;
void set_sandbox_unavailable_prompt_for_testing(SandboxUnavailablePrompt prompt);

// Unblock allow_unsandboxed_run waiters (host shutdown). Tests can poll the flag.
void abort_sandbox_unavailable_prompt();
void clear_sandbox_unavailable_prompt_abort();
bool sandbox_unavailable_prompt_aborted();

// Returns true when the workload may proceed. applied_out is false when the user (or a stored
// override / test env) allowed an unsandboxed run. Default is Don't run.
bool allow_unsandboxed_run(const std::string& plugin_key, const std::string& reason, bool& applied_out, std::string& error);

// The same decision without a prompt: true only when the user already chose "Run anyway" for
// this plugin's current files (or a test disabled the sandbox). Background work that must never
// pop a dialog (lifecycle events) uses this.
bool unsandboxed_run_already_allowed(const std::string& plugin_key);

std::string sandbox_unavailable_message(const std::string& plugin_key, const std::string& reason);

// Local-network consent (owner 2026-12-01): "<plugin> wants to talk to devices on your local
// network". Default button is Don't allow. The answer is stored per plugin and version
// (plugin_trust::set_lan_access); a dialog that cannot be shown (shutdown, abort) denies without
// storing anything. Tests install a seam; an unset seam in a test run shows nothing and denies.
enum class LanConsentChoice { Deny, Allow };
using LanConsentPrompt = std::function<LanConsentChoice(const std::string& plugin_key, const std::string& plugin_name)>;
void set_lan_consent_prompt_for_testing(LanConsentPrompt prompt);
// Returns true when the plugin may use the local network. Asks only when no decision exists for
// this version; a stored Allow/Deny is returned without a dialog.
bool request_lan_access(const std::string& plugin_key, const std::string& plugin_version, std::string& error);
std::string lan_consent_message(const std::string& plugin_name);

// Localhost consent (owner 2026-12-01, option 2): "<plugin> wants to talk to services on this
// computer (localhost)". Same rules as the LAN question; its own seam.
void        set_localhost_consent_prompt_for_testing(LanConsentPrompt prompt);
bool        request_localhost_access(const std::string& plugin_key, const std::string& plugin_version, std::string& error);
// The question lists each granted host:port ("127.0.0.1:8000, localhost:7912").
std::string localhost_consent_message(const std::string& plugin_name, const std::vector<std::string>& targets);
// Those host:port entries for a registered plugin (relay_localhost_grant_targets of its grants).
std::vector<std::string> localhost_consent_targets(const std::string& plugin_key);

} // namespace Slic3r::plugin_ipc
