#pragma once

// Localhost relay (owner decision 2026-12-01, option 2). Windows AppContainer blocks a sandboxed
// helper from reaching this computer (localhost, 127.0.0.0/8, ::1 and the PC's own addresses),
// whatever capabilities it holds, and lifting that needs admin. Instead EdgeSlicer, which is not
// sandboxed, performs plain HTTP(S) requests for the plugin over the existing host-call channel:
//
//   plugin (requests / urllib / http.client / httpx) -> shim in edge-plugin-host
//     -> host_call "host.net.localhost_http" -> EdgeSlicer checks and performs it -> reply
//
// Every request is checked here, never in the helper: the user allowed localhost for this plugin
// version (trust.json "localhost"), the target is this computer and named by one of the plugin's
// network grants, the port is not one EdgeSlicer itself (or a program it started) listens on,
// the method and headers pass the allow-list, sizes are capped and the plugin is under its rate.
// No DNS lookup, no proxy, no redirect is ever followed, no cookie jar, netrc or default auth.

#include "PluginHostRpc.hpp"

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
struct PluginPermissions;
}

namespace Slic3r::plugin_ipc {

// Host-call methods (helper -> EdgeSlicer).
inline constexpr const char* k_method_localhost_http  = "host.net.localhost_http";
inline constexpr const char* k_method_localhost_stage = "host.net.localhost_stage";

// Sub-folder of the plugin's storage folder for staged bodies. EdgeSlicer picks every file name.
inline constexpr const char* k_relay_stage_dir = ".edge-localhost-relay";

struct RelayLimits
{
    // Bodies up to this size travel inside the IPC message (base64); larger ones go through a
    // staged file in the plugin's storage folder.
    std::size_t   inline_body_bytes  = 4u * 1024u * 1024u;
    std::uint64_t max_request_bytes  = 64ull * 1024u * 1024u;
    std::uint64_t max_response_bytes = 128ull * 1024u * 1024u;
    int           default_timeout_ms = 30000;
    int           max_timeout_ms     = 120000;
    int           max_connect_ms     = 10000;
    std::size_t   max_headers        = 100;
    std::size_t   max_header_bytes   = 64u * 1024u;
    std::size_t   max_response_headers      = 256;
    std::size_t   max_response_header_bytes = 256u * 1024u;
};
RelayLimits relay_limits();
// Tests: shrink the caps (nullopt restores the defaults).
void        set_relay_limits_for_testing(std::optional<RelayLimits> limits);

// localhost, *.localhost, 127.0.0.0/8 and ::1 (host part only, no brackets).
bool relay_is_loopback_host(const std::string& host);
// This PC's own unicast addresses (IPv4 and IPv6, loopback ones included), cached for a few
// seconds. Tests replace the list.
std::vector<std::string> relay_this_computer_addresses();
void                     set_this_computer_addresses_for_testing(std::optional<std::vector<std::string>> addresses);
// A grant or URL (URL, host, host:port, [v6]:port, legacy ('host', port)) that names this
// computer: a loopback name/literal or one of relay_this_computer_addresses().
bool relay_is_this_computer(const std::string& target);

struct RelayTarget
{
    std::string scheme;       // "http" or "https"
    std::string host;         // lowercase, IPv6 without brackets
    int         port = 0;
    std::string path;         // path and query, starts with '/'
    std::string connect_ip;   // the literal address curl connects to (never a DNS lookup)
    bool        loopback = false;
    std::string url() const;  // scheme://host:port/path as curl gets it
};
// Parses an absolute http(s) URL aimed at this computer. Refuses user info, other schemes,
// control characters, and any name other than localhost / *.localhost (no DNS lookups).
bool relay_parse_target(const std::string& url, RelayTarget& out, std::string& error);

// True when one of the plugin's network grants names this target's host AND port (owner
// 2026-12-01: localhost grants must name a port). Every loopback spelling (localhost, 127.x, ::1)
// counts as one host; one of the PC's other addresses must be named exactly. A grant for this
// computer without a port allows nothing here, with an error that says so.
bool relay_grant_allows(const PluginPermissions& permissions, const RelayTarget& target, std::string& error);
// The plugin's grants for services on this computer that name a port, as "host:port" (the list
// the consent question shows). Grants without a port are left out: the relay refuses them.
std::vector<std::string> relay_localhost_grant_targets(const PluginPermissions& permissions);

// EdgeSlicer's own local services, refused whatever the grants say: the phone hub's port range
// (13640-13659), the WebRTC media range (8555-8574), and the ports the hub and this data
// folder's slicer windows wrote to <data_dir>/hub (hub.json, instances/*.json).
bool relay_port_reserved_for_edgeslicer(int port, std::string& what);
// Windows: listener process chains (listener first, then its parents) belong to EdgeSlicer when
// one of them is this process or an EdgeSlicer.exe / edge-plugin-host.exe (any install).
bool relay_owner_chain_is_edgeslicer(const std::vector<std::pair<unsigned long, std::string>>& chain, unsigned long self_pid);

// Request headers from the plugin -> "Name: value" lines for curl. Refuses bad names, CR/LF/NUL
// in values and too many or too large headers. Drops Host, Content-Length, Transfer-Encoding,
// Connection, Keep-Alive, TE, Trailer, Upgrade, Expect and Proxy-* (the relay builds those).
// Cookie and Authorization pass only because the plugin set them: the relay itself adds none.
bool relay_filter_request_headers(const nlohmann::json& headers, std::vector<std::string>& out, std::string& error);
bool relay_method_allowed(const std::string& method);

// Per-plugin token bucket (burst 40, 20 requests a second). Tests change or reset it.
bool relay_rate_allows(const std::string& plugin_key);
void set_relay_rate_for_testing(double burst, double per_second);
void reset_relay_rate_for_testing();

// Windows: true when the TCP listener on this port belongs to this EdgeSlicer, any other
// EdgeSlicer.exe (another install's hub) or a program one of them started (go2rtc, camera
// relays...). Elsewhere: false. Tests replace it.
bool relay_port_owned_by_edgeslicer(int port, std::string& owner);
void set_own_port_probe_for_testing(std::function<bool(int)> probe);

struct RelayRequest
{
    std::string              plugin_key;
    std::string              method;
    RelayTarget              target;
    std::vector<std::string> headers; // filtered
    std::string              body;
    bool                     verify_tls = true;
    int                      timeout_ms = 0;
};

// Everything but the transfer: consent is checked by the caller. args from the helper:
// method, url, headers [[name, value]...], body_b64 or body_file (a name from
// k_method_localhost_stage), timeout_ms, verify. storage_dir is the plugin's storage folder (for
// body_file).
bool relay_prepare(const std::string&       plugin_key,
                   const PluginPermissions& permissions,
                   const nlohmann::json&    args,
                   const std::string&       storage_dir,
                   RelayRequest&            out,
                   std::string&             error);

// Performs the request (no redirects, no proxy, pinned address) and builds the reply for the
// helper: status, reason, headers [[name, value]...], and body_b64 or body_file (a full path to a
// staged file in the plugin's storage folder; the helper reads and removes it).
bool relay_perform(const RelayRequest&          request,
                   const std::string&           storage_dir,
                   const std::function<bool()>& cancelled,
                   nlohmann::json&              reply,
                   std::string&                 error);

// Creates an empty staged request file (create-new) and returns {"name", "path"}. The name is
// remembered for that plugin and accepted once as body_file.
bool relay_stage_request_file(const std::string& plugin_key, const std::string& storage_dir, nlohmann::json& reply, std::string& error);

// Helper side (edge-plugin-host, PluginLocalhostShim.cpp): installs the Python shim that sends
// http.client / urllib / requests / httpx requests aimed at this computer through the relay.
// hosts: this PC's own addresses from the spec (loopback names are always relayed). Called once,
// after the sandbox is applied and before any plugin is imported.
bool install_localhost_shim(const std::vector<std::string>& hosts, std::string& error);

// The host-call handler for both methods (called from handle_host_call after the trust and audit
// context checks). Checks the stored localhost decision for this plugin version first.
HostResult handle_localhost_relay(const HostCall& call);

} // namespace Slic3r::plugin_ipc
