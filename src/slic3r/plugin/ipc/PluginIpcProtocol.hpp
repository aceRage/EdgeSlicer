#pragma once

#include <nlohmann/json.hpp>

#include <libslic3r/LifecycleEvents.hpp>
#include <slic3r/plugin/PythonPluginInterface.hpp>
#include <slic3r/plugin/PluginNetworkHosts.hpp>

#include <boost/filesystem/path.hpp>

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {
struct AuditDecision;
struct PluginPermissions;
}

namespace Slic3r::plugin_ipc {

// 2 (D3, 2026-11-20): load_ok carries the capabilities the helper imported, and the helper may
// forward a load-time permission request ("plugin.request_permissions") to EdgeSlicer.
// 3 (2026-11-29): the UI bridge (host.ui.* / host.plater.* host calls, ui_event / ui_event_ok).
// 4 (2026-12-03): plugin page tabs (load_ok carries a page's HTML, "page_message" ui events and
// the host.ui.page_post host call).
inline constexpr int         k_protocol_version     = 4;
inline constexpr uint32_t    k_max_payload_bytes    = 16u * 1024u * 1024u;
inline constexpr const char* k_helper_name          = "edge-plugin-host";
inline constexpr int         k_default_timeout_ms   = 120000;
inline constexpr int         k_max_timeout_ms       = 30 * 60 * 1000;
inline constexpr int         k_handshake_timeout_ms = 15000;
inline constexpr int         k_cancel_grace_ms      = 300;
inline constexpr int         k_pump_poll_ms         = 200;

inline constexpr const char* k_type_hello         = "hello";
inline constexpr const char* k_type_hello_ok      = "hello_ok";
inline constexpr const char* k_type_load          = "load";
inline constexpr const char* k_type_load_ok       = "load_ok";
inline constexpr const char* k_type_unload        = "unload";
inline constexpr const char* k_type_unload_ok     = "unload_ok";
inline constexpr const char* k_type_execute       = "execute";
inline constexpr const char* k_type_result        = "result";
inline constexpr const char* k_type_error         = "error";
inline constexpr const char* k_type_cancel        = "cancel";
inline constexpr const char* k_type_shutdown      = "shutdown";
inline constexpr const char* k_type_shutdown_ok   = "shutdown_ok";
inline constexpr const char* k_type_host_call     = "host_call";
inline constexpr const char* k_type_host_result   = "host_result";
inline constexpr const char* k_type_audit_check   = "audit_check";
inline constexpr const char* k_type_audit_result  = "audit_result";
// Lifecycle events for a hosted plugin (fire-and-forget for the app; the helper acknowledges each
// batch so the channel stays in step).
inline constexpr const char* k_type_event         = "lifecycle_event";
inline constexpr const char* k_type_event_ok      = "lifecycle_event_ok";
// UI bridge: events from a hosted plugin's windows (page message, submit, close, notification
// click), acknowledged per batch.
inline constexpr const char* k_type_ui_event      = "ui_event";
inline constexpr const char* k_type_ui_event_ok   = "ui_event_ok";
inline constexpr const char* k_ui_kind_message    = "message";
inline constexpr const char* k_ui_kind_submit     = "submit";
inline constexpr const char* k_ui_kind_close      = "close";
inline constexpr const char* k_ui_kind_click      = "click";
// A message from a plugin page tab (orca.pages) for the page's on_message. Not tied to a window
// id or a helper generation: window is 0 and data is {"page": <capability name>, "data": <value>}.
// Any helper of the plugin can take it (each import registers the page again).
inline constexpr const char* k_ui_kind_page       = "page_message";
inline constexpr std::size_t k_max_ui_event_queue = 256;
// A page message or a window post: at most this much JSON.
inline constexpr std::size_t k_max_ui_payload_bytes = 1024u * 1024u;
// A host call that waits on the person (host.ui.message): the helper waits this long for the
// answer instead of k_default_timeout_ms.
inline constexpr int         k_blocking_ui_timeout_ms = 30 * 60 * 1000;

inline constexpr const char* k_kind_script       = "script";
inline constexpr const char* k_kind_post_process = "post_process";
// Step.posSlice for a hosted slicing-pipeline plugin: the request carries the object's layer
// snapshot ("geometry"), the result the plugin's edits ("geometry"), see host/PluginHostLayers.hpp.
inline constexpr const char* k_kind_layer_geometry = "layer_geometry";

// Post-process G-code travels as a file, never inside an IPC message: a real print's G-code is far
// bigger than k_max_payload_bytes (owner hand test 2026-11-30). EdgeSlicer copies it into the
// plugin's storage folder (already a read-write grant of the sandbox) under a fresh name, sends
// only that bare name in k_field_gcode_file, the helper runs the plugin on the file in place and
// answers k_field_gcode_file = true, and EdgeSlicer copies the file back and removes it. No path
// ever crosses the channel; the helper joins the name to its own storage folder.
inline constexpr const char* k_field_gcode_file = "gcode_file";
// Fresh staging name for one request: post_process-<request id>-<random hex>.gcode.
std::string make_gcode_staging_name(std::uint64_t request_id);
// True for a name make_gcode_staging_name() can produce (no separators, no "..", fixed shape).
bool is_gcode_staging_name(const std::string& name);
// Streams `from` into `to` in fixed-size chunks, with no size limit. `to` is created or truncated
// in place, so an existing file keeps its own ACL and integrity label. `from` must be a regular
// file (a link or a missing file fails).
bool stream_copy_regular_file(const std::string& from, const std::string& to, std::string& error);

struct DecodeError
{
    std::string message;
};

// Little-endian length-prefixed UTF-8 JSON. Returns false and sets error on
// oversized, truncated, empty, or non-object payloads.
bool encode_message(const nlohmann::json& message, std::vector<uint8_t>& out, std::string& error);
bool decode_payload(const uint8_t* data, uint32_t size, nlohmann::json& out, std::string& error);
uint32_t read_le32(const uint8_t bytes[4]);
void     write_le32(uint8_t bytes[4], uint32_t value);

bool handshake_versions_compatible(int remote_version, std::string& error);

// H2: limits on what the parent accepts from the helper. decode_payload refuses deeper nesting;
// validate_child_message refuses longer strings and lists.
inline constexpr int         k_max_json_depth          = 64;
inline constexpr std::size_t k_max_short_string_bytes  = 4096;               // ids, keys, method names, paths
inline constexpr std::size_t k_max_message_bytes       = 64u * 1024u;        // human-readable message / reason
inline constexpr std::size_t k_max_data_bytes          = 8u * 1024u * 1024u; // ExecutionResult.data
inline constexpr std::size_t k_max_audit_targets       = 64;

// H2: strict schema check of a message the helper sent to Edge (result, error, host_call,
// audit_check, load_ok, unload_ok, lifecycle_event_ok, hello_ok, shutdown_ok). Every field the parent reads must
// have the right JSON type and be in range (ids non-negative integers, status a PluginResult,
// strings and lists within the limits above). Returns false with a reason otherwise; the parent
// then kills the helper and fails the run. Never throws.
bool validate_child_message(const nlohmann::json& msg, std::string& error);

// D3: plugin import runs in the helper. Its load_ok reply lists what the plugin registered, so
// EdgeSlicer can show and dispatch the capabilities without importing the plugin itself.
inline constexpr std::size_t k_max_capabilities           = 64;
inline constexpr std::size_t k_max_capability_name_bytes  = 256;
inline constexpr std::size_t k_max_config_ui_bytes        = 1024u * 1024u;
inline constexpr std::size_t k_max_permission_entries     = 256;
// A plugin page's HTML (orca.pages get_ui(), called when the helper imports the plugin). Catalog
// pages with an inlined app bundle reach 2 MiB.
inline constexpr std::size_t k_max_page_ui_bytes          = 4u * 1024u * 1024u;
// The helper keeps the config and page HTML of one load_ok under this, so the reply always fits
// k_max_payload_bytes; a page past it is reported without HTML (no tab).
inline constexpr std::size_t k_max_load_ui_total_bytes    = 12u * 1024u * 1024u;

struct HostedCapabilityInfo
{
    std::string          name;
    PluginCapabilityType type{PluginCapabilityType::Unknown};
    bool                 has_config_ui{false};
    std::string          config_ui;      // the plugin's custom config HTML, empty without one
    nlohmann::json       default_config = nlohmann::json::object();
    bool                 lifecycle_events{false}; // the capability overrides on_lifecycle_event
    std::string          page_ui;        // Pages only: the HTML get_ui() returned at import, empty when none
};

// Strict parse of load_ok's "capabilities" list, the helper being untrusted input. At least one
// and at most k_max_capabilities entries; each an object with a non-empty "name" (at most
// k_max_capability_name_bytes, no ';' and no control characters), a known "type" string, and
// optional "has_config_ui" (bool), "config_ui" (string, at most k_max_config_ui_bytes),
// "default_config" (object), "lifecycle_events" (bool) and, for a Pages capability only,
// "page_ui" (string, at most k_max_page_ui_bytes). A (type, name) pair may appear once.
// Anything else refuses the whole reply. Never throws.
bool parse_hosted_capabilities(const nlohmann::json& load_ok, std::vector<HostedCapabilityInfo>& out, std::string& error);
// The helper side of the same list.
nlohmann::json hosted_capabilities_to_json(const std::vector<HostedCapabilityInfo>& capabilities);

// Load-time permission requests forwarded from the helper. Strict: only the known buckets, lists
// of at most k_max_permission_entries strings of at most k_max_short_string_bytes. Never throws.
nlohmann::json permissions_to_json(const PluginPermissions& permissions);
bool           permissions_from_json(const nlohmann::json& value, PluginPermissions& out, std::string& error);

inline constexpr const char* k_method_request_permissions = "plugin.request_permissions";

// ---- Lifecycle events for hosted plugins ----------------------------------------------------
// EdgeSlicer queues events per plugin (at most k_max_event_queue; when full the OLDEST event is
// dropped) and sends them to the helper in one batch per drain. The helper calls the plugin's
// on_lifecycle_event with an ordinary LifecycleEventContext built from the snapshot, so the
// plugin sees the same names and fields as in-process.
inline constexpr std::size_t k_max_event_queue       = 64;
inline constexpr std::size_t k_max_event_field_bytes = 4096;
inline constexpr int         k_event_timeout_ms      = 10000; // per batch, then the helper is reset
// The parent answers calls a helper's own threads make between jobs this often (idle worker).
inline constexpr int k_idle_service_ms = 50;
// Writing one small reply (host_result / audit_result) to a helper.
inline constexpr int k_reply_write_timeout_ms = 200;

// Plain-data copy of a LifecycleEventContext: no callables, no pointers. Strings are cut to
// k_max_event_field_bytes, made valid UTF-8 and passed through redact_secrets().
struct LifecycleEventSnapshot
{
    LifecycleEvent   event{LifecycleEvent::NewProject};
    LifecycleEvtCode code{LifecycleEvtCode::Ok};
    std::string      name;
    std::string      msg;
    std::string      id;
    std::string      previous_name;
    std::string      device_id;
    std::string      job_id;
    std::string      source;
    int              index{-1};
    bool             dirty{false};
};

LifecycleEventSnapshot snapshot_lifecycle_event(LifecycleEvent event, const LifecycleEventContext& ctx);
LifecycleEventContext  context_from_snapshot(const LifecycleEventSnapshot& snapshot);
nlohmann::json         lifecycle_event_to_json(const LifecycleEventSnapshot& snapshot);
// Strict: known event and code names, string fields of at most k_max_event_field_bytes, an int
// index and a bool dirty. Never throws.
bool lifecycle_event_from_json(const nlohmann::json& value, LifecycleEventSnapshot& out, std::string& error);
bool lifecycle_event_from_name(const std::string& name, LifecycleEvent& out);

// Replaces credential-looking values with "***": URL user info (scheme://user:pass@host),
// key=value / key: value / "key": "value" pairs whose key names a secret (password, token,
// api key, access code, secret, session, cookie, auth, ...), and Bearer/Basic tokens.
std::string redact_secrets(const std::string& text);
// Absolute local path or file:// URL (drive letter, UNC, POSIX root, ~/).
bool looks_like_local_path(const std::string& text);
// The fields of a snapshot that hold a local path (the permission filter checks each one).
std::vector<std::string> lifecycle_snapshot_paths(const LifecycleEventSnapshot& snapshot);

bool in_child_process();
void set_in_child_process();
// Child-only: this helper was started without the sandbox by the user's choice (the hello's
// SandboxSpec::unconfined). Its audit hook then only enforces the secret-store deny-list (D3 a:
// no prompts; best effort, a plain process can bypass a Python hook). Never true in EdgeSlicer.
bool child_unconfined();
void set_child_unconfined(bool unconfined);
// Child-only, with child_unconfined(): the folder EdgeSlicer made for this plugin's packages and wheels
// (PluginPrivatePackages.hpp), as the hello named it. Empty otherwise.
void        set_child_private_folder(const std::string& folder);
std::string child_private_folder();
bool        in_child_private_folder(const boost::filesystem::path& path);

// Child-only: the plugin this helper hosts (one helper per plugin), set when it is first imported.
// A thread the plugin started itself has no audit context of its own; in the helper it runs as
// this plugin (PluginAuditManager::current_plugin), so its host calls and audited events are
// the plugin's, as they are on the thread that started it.
std::string helper_plugin_key();
void        set_helper_plugin_key(const std::string& plugin_key);

// Child-only: RPC a host method back to Edge. Throws std::runtime_error on denial or transport failure.
nlohmann::json call_host(const std::string& method, const nlohmann::json& args = nlohmann::json::object());
// Same, waiting at most timeout_ms for EdgeSlicer's answer (the localhost relay passes the request's own timeout).
nlohmann::json call_host(const std::string& method, const nlohmann::json& args, int timeout_ms);
// Helper only: locks the host channel and says whether EdgeSlicer is waiting on a request now
// (only then may a plugin thread call the host). Hold the lock across the calls that need it.
std::unique_lock<std::recursive_mutex> lock_child_request(bool& active);

// Child-only: Edge-side audit decision for a filesystem event.
AuditDecision rpc_audit_check(const std::string& event_name,
                              const std::vector<std::string>& targets,
                              bool is_write,
                              const std::string& event_type);

// Child-only: an audited event (threading, network, a read outside the allowed roots) that the
// plugin's saved grants do not cover. The helper cannot ask the user; EdgeSlicer decides it with
// the same rules and question as for an in-process plugin, saves a Yes, and answers.
// `category` is an AuditEventCategory value. `destination` is what the "all public HTTPS" grant
// judges (EdgeSlicer decides it too). Denied on any transport failure.
AuditDecision rpc_audit_decide(const std::string&                  event_name,
                               int                                 category,
                               const std::vector<std::string>&     targets,
                               const plugin_net::HttpsDestination& destination = {});

// Child-only (D3): a permission request a plugin made while the helper imported it. EdgeSlicer
// asks the user (it owns the install-state sidecar and the UI) and answers. False on denial or
// any transport failure. Safe with or without the GIL held.
bool rpc_request_permissions(const std::string& plugin_key, const PluginPermissions& requested);

} // namespace Slic3r::plugin_ipc
