#pragma once

#include <functional>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "slic3r/Utils/HubHomeLogic.hpp"
#include "slic3r/Utils/TailscaleCli.hpp"
#include "slic3r/Utils/HubMosaic.hpp" // HubMosaic::Cell (mosaic_cell_for_host)

namespace Slic3r {
namespace GUI {

// The "hub": one long-lived helper process per PC (this same executable started with
// --hub) that owns everything a phone or an agent talks to, so it keeps working after the
// slicer window is closed and serves every open slicer instance at once:
//
//   * the token-gated LAN listener on :13640 (phone page, camera list, JSON API),
//   * the bundled go2rtc relay and the Bambu MJPEG relay (camera streams),
//   * the list of running slicer instances (each instance runs a loopback-only JSON API
//     and drops a <pid>.json under <datadir>/hub/instances; the hub proxies
//     /r/<token>/i/<pid>/api/... to it),
//   * uploads from the phone (<datadir>/hub/uploads), opened in an existing instance or
//     in a freshly spawned one.
//
// The first slicer instance that needs it spawns the hub detached; the hub exits on its
// own once phone access is off and no instance has been alive for a minute. State the
// hub needs across restarts (phone on/off, the camera list) lives in
// <datadir>/hub/hub.json and streams.json. The phone link's token lives in settings.json
// next to them, because hub.json is deleted on a clean quit and the link must survive that:
// it is in QR codes people scanned and in home-screen icons they installed.
namespace RemoteHub {

struct Info
{
    bool                     alive { false };
    long                     pid { 0 };
    int                      port { 0 };      // the listener port (LAN when phone is on, loopback otherwise)
    int                      admin_port { 0 }; // the loopback-only control plane: where /hub/* and the hub page answer
    bool                     phone { false }; // LAN listener + /r/<token>/ routes enabled
    std::string              token;
    std::string              secret;          // hub.json's per-run secret for /hub/* (client side only)
    int                      go2rtc_port { 0 };
    int                      relay_port { 0 };
    std::string              version;
    std::string              exe;             // the executable the hub runs from, resolved; "" from a hub older than the field
    std::vector<std::string> ips; // LAN IPv4 addresses, default-route one first (phone on only)
    std::string              remote_url; // https://<machine>.<tailnet>.ts.net/r/<token>/ while Tailscale remote access is on
    std::string              relay_url;  // the hosted-relay link; always "" in phase 0 (nothing hosts it yet)
    std::string              hubid;      // this data dir's durable relay identity (16 hex chars); see RemoteHub::Testing::hubid_from_public_key
    std::string url() const;      // http://<ip>:<port>/r/<token>/ or ""
    std::string json() const;     // what the Stream tab's phone modal shows: {on, port, token, ips, url}
};

// Process mode: serve until asked to quit or idle. Called from CLI::run for `--hub`.
int run_server(const std::string& token_hint, bool phone_on);

// ---- client side (a slicer instance) ----
Info query(long timeout_s = 3);                                     // is a hub running? (answer within timeout_s)
// What <datadir>/hub says when query() got no answer: no network, one file read and a process
// check. Tells "quit cleanly" (and why) and "crashed" apart from "running but slow to answer".
struct Record
{
    HubHome::Presence   presence { HubHome::Presence::Unknown };
    HubHome::ExitReason exit_reason { HubHome::ExitReason::Unknown }; // NoRecord only
    bool                pid_alive { false };
};
Record record();
std::pair<int, std::string> onvif_discover();                       // ONVIF WS-Discovery via the hub's go2rtc: {http status, body}
// Decide, once at start-up, whether this copy may start or take over the hub (HubHandover::decide_hub_mode:
// --take-hub > --no-hub > env > marker file next to the exe > normal) and log which rule applied.
void init_hub_mode(bool no_hub_flag, bool take_hub_flag);
// True when this copy is a client only: ensure_running() just asks for the running hub, set_phone() /
// new_link() / post_state() / quit() leave it alone. The GUI says so instead of starting one.
bool no_hub();
void disable_spawn(); // from now on ensure_running() never spawns a hub and returns a dead Info (CLI render jobs)
Info ensure_running(const std::string& token_hint, bool phone_on); // spawn one if needed; waits for it, or for one
                                                                 // already starting (up to HubHandover::START_DEADLINE_MS)
Info set_phone(bool on, const std::string& token = ""); // off and on keeps the same link; a valid
                                                        // token seeds a hub that has none yet
Info new_link();                                        // replace the phone link (explicit only):
                                                        // saved links, QR codes and home-screen
                                                        // icons made from the old one stop working
bool post_state(const std::string& json); // full Stream-tab state; remembered for a hub started later
// post_state with the hub's answer: {200, {ok, rev}}, {409, {error, code: "stale", rev}} when the
// state names a revision the hub's list has moved on from, other statuses as they come; {0, ""}
// when nothing was posted (no hub, or a --no-hub copy).
std::pair<int, std::string> post_state_answer(const std::string& json);
// Spike (opt-in "liveview_go2rtc"): make sure the hub's go2rtc has a stream for this Bambu camera
// (see Testing::own_camera_stream) without touching the Stream tab's camera list. Returns the HTTP
// status and the hub's JSON answer ({"name","mode"} on 200, {"error"} otherwise).
std::pair<int, std::string> register_own_camera(const std::string& kind, const std::string& ip, const std::string& code);
// The camera list the Stream tab last saved: from the running hub, else what this process last
// posted, else <datadir>/hub/streams.json. Empty when there is none. Every window's Stream tab
// opens with this rather than its own localStorage, which is per port and so per window.
std::string saved_state();
// The Stream tab's "+ Discovered" list (GET /hub/cameras/discover, Testing::discoverable_cameras_json):
// {http status, body}; 503 with no hub running, 404 from a hub older than this build.
std::pair<int, std::string> discover_cameras();
// Put these printers' cameras on the Stream tab (POST /hub/cameras/keep, the hub page's "Keep in
// Stream tab"): {http status, body {ok, results: [{id, ok, camera, added} | {id, ok: false, code, error}]}}.
// Never with --no-hub / the marker (the camera list belongs to the hub owner's copy, as post_state).
std::pair<int, std::string> keep_cameras(const std::vector<std::string>& printer_ids);
// One printer event from this instance's watcher (RemoteEvents.hpp), handed to the hub's
// POST /hub/event on the loopback control plane. Fire and forget: with no hub running it is a
// failed connect and false, never an error anybody sees. The hub assigns the id and the time.
bool post_event(const std::string& event_json);
// The hub's remembered printer rows (GET /hub/printers on the loopback control plane): what the
// app's /summary is built from, each row with age_s / stale and, once a window has reported its
// list, `configured`. {http status, body}; 503 with no hub running.
std::pair<int, std::string> hub_printers();
// Forget one leftover row (POST /hub/printers/<id>/forget): 200, 404 (no such row) or 409 (still
// set up in the slicer). {http status, body}.
// `removed`: the printer was just removed at its source on the Printers tab, so the hub drops the
// row even though its last configured list still names it (POST ...?removed=1), and takes the id
// off that list.
std::pair<int, std::string> forget_printer(const std::string& printer_id, bool removed = false);
// The Work List's store on the hub (GET / POST /hub/worklist<sub>, WorkListStore.hpp). {http status,
// JSON body}; 503 with no hub running; a copy with the edgeslicer_no_hub marker may only GET (409
// read_only otherwise).
std::pair<int, std::string> worklist_call(const std::string& method, const std::string& sub, const std::string& body = std::string());
void quit();

// ---- the private hub of an agent's test copy (common_func/PrivateHubGuard.hpp) ----
// `edge_mcp.py start --private-hub`: the hub runs inside this process, on 127.0.0.1 and ports the system picks, and
// everything it stores is in the scratch data folder. Every function above then talks to it and to nothing else; the
// rules for finding, taking over and ending the PC's hub are never reached. Off in every other start.
namespace PrivateHub {
// Start-up only (GUI_Run), after AgentTestMode::enable(). "" when this copy has a private hub from now on, else why not.
std::string enable();
bool        on();
// Ends it and waits, bounded. The process ending does the same. Any thread but the hub's own; harmless without one.
void        stop();
// {on, running, why, address, port, admin_port, pid, printers: [the made-up ones, as given, with their ids]}. No token.
nlohmann::json state();
// The made-up printers it shows beside the copy's own (PrivateHubRules::check_printers), all of them. "" or why not.
std::string set_printers(const nlohmann::json& printers);
// One request over its listeners, as the PC's pages (`control`: "/hub/...") or a phone (what follows "/r/<token>")
// send it. The token and the secret are added here and taken out of the answer. {http status, body}; 0 = no answer.
std::pair<int, std::string> request(bool control, const std::string& method, const std::string& path, const std::string& body);
} // namespace PrivateHub

std::string hub_dir();
// <datadir>/hub/removed_printers.json: the printers a person removed on the Printers tab, which
// discovery must not re-add (PrintersMonitor::tombstoned).
std::string removed_printers_path();
// <datadir>/hub/printer_aliases.json: the person's own names for printers (Printers tab "Rename"),
// put on the /api/printers rows (PrintersMonitor::apply_aliases).
std::string printer_aliases_path();
std::string instances_dir();
std::string uploads_dir();
std::string saves_dir();

// ---- pure parsing helpers, exposed for tests (slic3rutils remote_hub_tests.cpp) ----
// Each of these takes captured text rather than running the command itself, so the parsing rule
// can be exercised with no process, no socket and no real netstat/tailscale on the test machine.
namespace Testing {
// Puts a process that ran a private hub, now stopped, back to having none, for the tests that follow.
void private_hub_off();

// One row of `netstat -ano` for a TCP port in LISTENING state: the PID that holds it, or 0 if the
// port does not appear as LISTENING in `text`. Local address column may be "0.0.0.0:<port>",
// "127.0.0.1:<port>" or "[::]:<port>" depending on what bound it.
long netstat_holder_pid(const std::string& netstat_text, int port);

// The image name (no path, no ".exe" stripped) `tasklist /fi "PID eq <n>" /fo csv /nh` printed
// for that pid, or "" if the row is not there (process exited between the two calls, or the
// filter matched nothing).
std::string tasklist_image_name(const std::string& tasklist_csv_text);

// `tailscale serve status --json`'s "Web" -> "<domain>:443" -> Handlers -> "/" -> Proxy field is
// "http://127.0.0.1:<port>"; this pulls that port back out, or 0 if nothing is being served.
int serve_status_target_port(const std::string& serve_status_json_text);

// ---- remote access (Tailscale) as one state ----
// Everything the hub page needs to draw the remote-access card, and the only place the wording
// lives. The classifier below turns what `tailscale status --json` / `tailscale serve status
// --json` said into exactly one of these, so the page never has to re-derive "installed but not
// signed in" out of three separate booleans.
enum class RemoteAccessState {
    NotInstalled,  // no tailscale CLI on this computer -> offer the download
    NotSignedIn,   // installed, BackendState=NeedsLogin -> `tailscale login`
    NotRunning,    // installed and signed in, backend is Stopped/NoState/... -> start it
    NoAnswer,      // installed, but the CLI ran too long and was stopped (not the same as missing)
    HttpsOff,      // running, but the tailnet issues no certificates -> admin console > DNS
    Serving,       // running, certificates on, Serve is pointed at this hub: the URL works
    Ready,         // running, certificates on, remote access simply switched off
    Error          // anything else the CLI said
};

// What the classifier produced: the state, the one sentence the card shows, and the link the card's
// button opens (empty when there is nothing to open).
struct RemoteAccessInfo
{
    RemoteAccessState state { RemoteAccessState::NotInstalled };
    std::string       message;
    std::string       action_url;
    std::string       action;   // the button's label ("Install Tailscale", "Try again", ...) or ""
};

const char* remote_access_state_name(RemoteAccessState s); // "not_installed", "not_signed_in", ...

// The classifier itself: pure, no CLI, no socket. `installed` is "the tailscale CLI ran at all",
// `backend` is BackendState, `https` is "CertDomains is non-empty", `serving` is "Serve forwards
// the root to our loopback port", `on` is the hub's own remote_on switch, `error` is whatever the
// CLI printed (only used for RemoteAccessState::Error).
RemoteAccessInfo classify_remote_access(bool installed, const std::string& backend, bool https,
                                        bool serving, bool on, const std::string& error);
// The same for a named platform (the wording says "Mac"/"menu bar" there and the install link goes
// to that platform's download page); the one above uses the platform this build runs on.
RemoteAccessInfo classify_remote_access(TailscaleCli::Platform platform, bool installed, const std::string& backend, bool https,
                                        bool serving, bool on, const std::string& error);

// ---- hub identity (design_hosted_relay.md section 2) ----
// `hubid` = the first 16 hex characters of SHA-256 over the 32 raw bytes of the Ed25519 public key.
// Durable: minted once per data dir, kept in settings.json, and what a relay will later know this
// hub by. Returns "" if the key is not 32 bytes.
std::string hubid_from_public_key(const std::vector<unsigned char>& public_key);
std::string hubid_from_public_key_hex(const std::string& public_key_hex);

// The identity as it is stored and read back. The private half never leaves settings.json: it is
// not in hub.json, not in /pair, not in the hub info JSON and never logged.
struct HubIdentity
{
    std::string public_hex;   // 32 bytes, hex
    std::string private_hex;  // 32 bytes (the Ed25519 seed), hex - secret
    std::string hubid;        // derived, 16 hex chars
    bool        valid() const { return public_hex.size() == 64 && private_hex.size() == 64 && hubid.size() == 16; }
};

// settings.json round trip for the identity: what gets written under "identity", and what a later
// start reads back out of it. parse returns an invalid HubIdentity when the object is missing or
// malformed, which is the signal to mint a fresh pair.
std::string  identity_settings_dump(const HubIdentity& id);              // the JSON object, as text
HubIdentity  identity_from_settings(const std::string& settings_json_text);

// The whole identity rebuilt from the 32-byte Ed25519 seed (64 hex): the public half and the hubid
// are derived, never trusted. Invalid if the seed is not 64 hex characters. Used by the tests to
// pin RFC 8032's vectors; a running hub mints its pair instead.
HubIdentity  identity_from_seed_hex(const std::string& private_hex);

// ---- the loopback trust of Tailscale Serve's headers (design section 6.6) ----
// Tailscale Serve terminates on loopback and sets Tailscale-User-Login / X-Forwarded-Proto,
// stripping whatever the client sent. Those two headers are therefore trusted from a loopback peer
// and from nowhere else - and phase 1's relayed streams will also arrive on loopback, so this is
// the single place that decides it and the single place a relay stream will have to say "no" in.
// true = the request may keep ts_login / fwd_proto; false = both must be cleared before anything
// looks at them.
bool trusted_proxy_headers(bool peer_is_loopback, bool via_relay);

// What a request on the main listener is, as far as Tailscale Serve goes. Serve always marks what
// it forwards (X-Forwarded-Host / -For, X-Forwarded-Proto on HTTPS, Tailscale-Funnel-Request on a
// Funnel request) and adds Tailscale-User-Login only for a signed-in tailnet user - never for a
// tagged device and never for Funnel. So a request with Serve's marks and no login is somebody the
// allow-list cannot check, and it is refused (it used to fall through to the token alone).
//   Local   - not through Serve (or headers not trusted): the LAN / loopback rules apply
//   Tailnet - through Serve with a login: the allow-list decides
//   NoLogin - through Serve with no login (tagged device, Funnel): refused
// `headers_trusted` is trusted_proxy_headers(); when false everything else is ignored.
enum class ServeRequest { Local, Tailnet, NoLogin };
ServeRequest classify_serve_request(bool headers_trusted, const std::string& ts_login, bool forwarded, bool funnel);

// ---- the pairing document's identity and origins ----
// The part of pair_json() that is pure: the three named origins and this hub's identity. Pulled
// out so the shape the apps read generically can be exercised without a running hub. `relay` is
// always present and always "" in phase 0 - a client that handles an empty origin correctly today
// needs no change when phase 1 fills it in. The private key is not an argument here and never
// appears in the result.
std::string pair_identity_json(const std::string& lan_url, const std::string& remote_url,
                               const std::string& relay_url, const std::string& hubid,
                               const std::string& public_key_hex);

// ---- joining a camera to the printer it watches (summary_json's "camera" field) ----
// One entry of the Stream tab's camera wall, reduced to what the join needs: its own id, the
// alias a person gave it, the address a "LAN camera on this printer's address" match goes by
// (streams.json's own `ip`), and the host pulled out of its stream URL (`rurl` for a browser
// camera, `rsrc` for a go2rtc one) for a printer whose row never got an `ip` of its own recorded
// under that exact string - a camera someone typed in by hostname, or a printer whose LAN address
// changed since the camera was added.
struct CameraCandidate
{
    std::string id;
    std::string alias;
    std::string ip;
    std::string url_host; // host_of(rurl), or host_of(rsrc) when rurl is empty
};

// Which camera (its id, or "" for none) watches `printer_id`: the camera's own id first, then one
// on the same address as `printer_ip` - by its recorded `ip`, or failing that by the host its own
// stream URL names. Never guesses from the printer's *name*; that join is the app's own alias
// fallback and happens on the phone, not here. Empty strings on either side are never a match, so
// a printer or a camera missing an address does not accidentally pair with every other one that is
// also missing it.
std::string camera_for_printer(const std::string& printer_id, const std::string& printer_ip,
                               const std::vector<CameraCandidate>& cams);

// ---- a printer's running-job picture (/printers/<id>/thumbnail.png) ----
// The picture is the plate image of a job this PC sent, out of the G-code archive's sidecars. It is
// only shown for the job the printer says it is running: a printer running something this PC never
// sent (another PC, the phone, the SD card) has no picture, not the previous job's.
struct ArchiveRecord
{
    std::string printer;   // the sidecar's printer.id
    std::string id;        // the record id, which is also the picture's file stem
    std::string sent_name; // the name the printer was given
    std::string file;      // the archived file name
    long long   time { 0 };
    std::string title;      // project_title: the project the plate came from
    int         plate { -1 }; // 0-based plate index, -1 = unknown
    std::string plate_name; // the plate's own name, "" = none
};
// Whether a printer's reported job name is this archived name. A Bambu printer reports its
// subtask_name without the ".gcode.3mf" it was sent with, and a cloud / Bambu Studio send names
// the job "<project>_plate_<n>.3mf" with characters such as '%' turned into '_', so names are
// compared without the extension, case-insensitively, with everything but letters, digits and
// - ( ) + . read as '_'.
bool same_job_name(const std::string& reported, const std::string& archived);
// Whether a reported job name is this record's plate: "<project>_plate_<n>" (n 1-based) or
// "<project>_<plate name>", or the bare project for a record of a one-plate project (plate 0, no name).
bool same_project_plate(const std::string& reported, const ArchiveRecord& r);
// printer id -> record id for the job in `jobs` (printer id -> job name), in this order, newest
// record within a step:
//   1. a record of that printer whose sent / archived name is the job (same_job_name);
//   2. a record of that printer whose project and plate are the job (same_project_plate);
//   3. a record sent to another printer with the same name, or of the same project and plate - the
//      same plate's picture, when the file was sliced here and reached this printer some other way
//      (Bambu Studio, Handy, the SD card, a copy of the file sent to a second U1);
//   4. none. Printers with no job are absent.
std::map<std::string, std::string> pick_job_thumbnails(const std::vector<ArchiveRecord>& records,
                                                       const std::map<std::string, std::string>& jobs);
// The `?job=` value on a row's thumbnail URL: a short hash of the job name and the record behind
// the picture, so a client caching by URL sees a new URL for every job.
std::string thumbnail_version(const std::string& job, const std::string& record_id);
// A row whose printer may be asked for its own picture of the job (HubMoonrakerThumb): a Snapmaker
// LAN card ("sm:<id>") that is online, printing or paused, not stale, with a job name.
bool wants_own_thumbnail(const std::string& kind, const std::string& id, bool online, bool printing, bool stale,
                         const std::string& job);
// The row's thumbnail: the archive record's picture when one matched the job (`own_ready` is then
// never asked, so no fetch starts), else the printer's own once `own_ready()` says it is there.
// `version` is the URL's ?job= ("" = no field); the printer's own picture hashes the job with
// "printer:<id>", so it never shares a URL with an archive record's.
struct RowThumbnail
{
    std::string version;
    bool        own { false };
};
RowThumbnail pick_row_thumbnail(const std::string& printer, const std::string& job, const std::string& archive_record_id,
                                const std::function<bool()>& own_ready);

// ---- the Device tab's own live view (spike, opt-in "liveview_go2rtc") ----
// The go2rtc stream a Bambu printer's camera plays through, for the desktop camera panel.
//
// The name is the one stream_center.html gives the same camera ('s' + hashStr(src), FNV-1a 32 in
// unpadded lower-case hex, over src built with encodeURIComponent), so a printer that is also on
// the Stream tab / phone camera wall is ONE go2rtc stream with one connection to the printer, not
// a second one. That only holds when the Stream tab entry used the same address and access code.
//
//   kind "rtsps" (X1/X1C/X1E/H2D/H2C/H2S/P2S, LAN Liveview on): rtspx:// to port 322, played as MSE.
//   kind "rtsp"  (plain RTSP, port 554 - rare): rtsp://, played as MSE.
//   kind "local" (P1/A1, the JPEG-over-TLS stream on port 6000): go2rtc pulls the hub's own
//                BambuCamRelay MJPEG (http://127.0.0.1:<relay_port>/bambu?...), played as mjpeg -
//                go2rtc then fans one relay connection out to every viewer. relay_port 0 = none.
// Anything invalid (an address with characters BambuCamRelay refuses, an empty or over-long
// code, an unknown kind) gives an empty `name`.
struct OwnCameraStream
{
    std::string name;
    std::string src;
    std::string mode; // the player's ?mode=: "mse" or "mjpeg"
};
OwnCameraStream own_camera_stream(const std::string& kind, const std::string& ip, const std::string& code, int relay_port);
std::string     js_encode_uri_component(const std::string& s); // JavaScript's encodeURIComponent, byte-wise
std::string     js_hash_str(const std::string& s);             // stream_center.html's hashStr (ASCII input)

// ---- one printer reported by several windows (poll_printers) ----
// Every slicer window lists every Bambu printer it knows, but a Bambu LAN printer reports only to
// the one window holding its MQTT session (the network plug-in has one LAN session per window):
// the visible window's selected printer, the hidden instance's current watch. Every other window's
// row for it is a MachineObject nobody is updating - no temperatures, and no AMS unless it was once
// selected there. Last-polled-wins let such a row replace the live one.
//
// So: a fresh row (`cached_fresh`) from the window that is `connected` to the printer is kept over a
// not-connected row from another window (`keep_cached`). Otherwise the incoming row is taken, and
// when it carries no filament at all (no AMS tray, no external spool) while the cached one did, the
// cached `ams` / `ext_spools` are carried into it as the last reading, with load / unload off on
// every slot: the window that answers would not be the one connected to the printer.
struct MergedPrinterRow
{
    bool        keep_cached { false };
    std::string row; // the row to store when !keep_cached (JSON)
};
MergedPrinterRow merge_printer_row(const std::string& cached_row_json, long cached_instance, bool cached_fresh,
                                   const std::string& incoming_row_json, long incoming_instance);

// ---- leftover printers (poll_printers / load_printers / POST .../printers/<id>/forget) ----
// The hub remembers every printer a slicer window ever reported. A row stays only while the
// printer is still set up in the slicer: each window's /api/printers carries `configured`, every
// printer id it knows (bound or saved Bambu printers, LAN Snapmakers, saved print hosts - offline
// ones included), and the hub keeps the union of the live windows' lists. A row missing from it
// for `grace_ms` is dropped; load_printers applies the list saved with the rows at once (grace 0).
//
// `kind` is the row's kind, except that a cloud-bound Bambu row (kind bambu, lan_mode false) is
// judged as "bambu_cloud": a window that is not signed in to Bambu cannot list those, so it says
// so in `unsure_kinds` and such rows are kept rather than judged.
//
// Returns the row's new `unconfigured_since`: 0 while the printer is configured (or its kind
// cannot be judged), the time it was first found missing while it is, and -1 once it has been
// missing for grace_ms - the row goes.
long long configured_row_fate(const std::string& id, const std::string& kind, const std::set<std::string>& configured,
                              const std::set<std::string>& unsure_kinds, long long unconfigured_since, long long now_ms,
                              long long grace_ms);
// The kind configured_row_fate judges a cached row by (see there).
std::string configured_judge_kind(const std::string& row_json);
// POST .../printers/<id>/forget: 200 (the row goes), 404 (no such row) or 409 (the printer is still
// set up in the slicer, by the last list a window gave - forgetting it would only last until the
// next poll). With no list known yet (no window has reported one) a row can always be forgotten.
int forget_printer_status(const std::string& id, bool row_exists, const std::set<std::string>& configured,
                          bool configured_known);

// What a new phone link (HubServer::new_link) revokes besides the token itself: every native-app
// push device (AppPush) and every phone-page Web Push subscription (WebPush), all of which were
// registered under the old token. Without this, a phone that lost its link kept receiving this
// hub's notifications (privacy audit 2026-10). The hosted push service keeps no per-device rows,
// so nothing is left there. Answers how many of each were forgotten.
struct LinkRevocation
{
    int app_devices { 0 };
    int web_subscriptions { 0 };
};
LinkRevocation revoke_push_for_old_link();

// ---- go2rtc stream registration (HubServer::register_streams) ----
// go2rtc 1.9.14 builds a NEW stream object on every PUT of a name, even an unchanged one; viewers
// already watching stay on the old object and its upstream connection, and the next viewer opens a
// second connection to the camera (measured: tests/phone/go2rtc_share_probe.py). DELETE only
// unlists a stream - its producer runs on until its last viewer leaves - and PATCH of a name that
// exists does not touch the running connection. So the hub registers a stream only when go2rtc
// does not have it or its source really changed, and never re-PUTs one that is unchanged.

// One stream as go2rtc's GET /api/streams lists it: the first producer's URL and whether that
// producer is connected right now. An idle producer reports exactly the source it was given; a
// connected one reports its connection's URL, which for some sources (ffmpeg:, rtspx:) is not the
// registered string, so `url` is only compared while `active` is false.
struct Go2rtcLiveStream
{
    std::string url;
    bool        active { false };
    int         consumers { 0 }; // viewers on it right now (its consumers[]): WebRTC, MSE, an ffmpeg variant, the mosaic
};
// Parse GET /api/streams (a JSON object, name -> {producers, consumers}). False on anything that
// is not such an object, with `out` untouched.
bool parse_go2rtc_streams(const std::string& body, std::map<std::string, Go2rtcLiveStream>& out);

// What register_streams() does to bring go2rtc to `desired` (name -> source, every Stream-tab
// camera and its quality variants). `registered` is what this hub itself put into this go2rtc
// (name -> source); `live` is go2rtc's own list, or nullptr when it could not be read.
//
//   add     - go2rtc does not have the name: PUT it.
//   replace - the name exists with a different source (ours with a changed source, or one we did
//             not register that is idle with another source): DELETE, PUT, then end the hub's
//             viewer tunnels on it so the old producer closes and the players reconnect to the new
//             one. A quality variant (`ffmpeg:<name>#...`) of a replaced stream is replaced too,
//             because its ffmpeg is a viewer of the old stream object.
//   remove  - registered by us and no longer wanted (a camera taken off the Stream tab, or one
//             whose source - and so its s<hash> name - changed): DELETE and end its viewers.
//   adopt   - already in go2rtc and not ours: idle with this very source, or connected (viewers
//             are on it - never disturbed). Recorded as ours, nothing sent to go2rtc.
// Unchanged streams of ours appear in none of the lists: nothing is sent and no viewer notices.
struct StreamSyncPlan
{
    std::vector<std::pair<std::string, std::string>> add;     // name, source
    std::vector<std::pair<std::string, std::string>> replace; // name, new source
    std::vector<std::string>                         remove;  // name
    std::vector<std::pair<std::string, std::string>> adopt;   // name, source
};
StreamSyncPlan plan_stream_sync(const std::map<std::string, std::string>& desired,
                                const std::map<std::string, std::string>& registered,
                                const std::map<std::string, Go2rtcLiveStream>* live);

// The `desired` map plan_stream_sync() is given: every Stream-tab camera (and its variants) plus
// every camera the Device tab's live view ("New Bambu LiveView", POST /hub/camera) has asked for
// in this go2rtc run. Taking the live-view cameras into `desired` is what makes a Stream-tab save
// unable to delete or replace a stream the Device tab is playing: a camera taken off the Stream
// tab that the Device tab also plays under the same s<hash> name is still wanted, so it is
// "unchanged", not "remove". On a name both lists have, the Stream tab's source wins (the names are
// hashes of the sources, so the two only differ on a hash collision).
std::map<std::string, std::string> merge_desired_streams(const std::map<std::string, std::string>& stream_tab,
                                                         const std::map<std::string, std::string>& live_view);

// ---- what the phone link exposes (slice_v1 and earlier) ----
// Whether the hub proxies `method` `sub` (an /api/... path of a slicer instance, no query) through
// /r/<token>/i/<pid>/api/...: the explicit allow-list, one entry per route of the instance manifest.
bool instance_api_allowed(const std::string& method, const std::string& sub);
// The `features` list /pair answers with.
std::vector<std::string> pair_features();

// ---- derived cameras (tests/design_app_add_camera.md, PR 1) ----
// POST /r/<token>/printers/<id>/camera: the app asks the hub for the camera of a printer the slicer
// has set up, so the owner need not add it on the Stream tab first. The hub derives the camera from
// its own printer row - never from an address, kind or URL the phone sends - and keeps it in memory
// only, keyed by the printer id, beside the Stream tab's list and never in it (a Stream-tab save
// replaces that list wholesale, and GET /hub/state must stay exactly what the Stream tab saved).
// Every camera reader (lookup, /state, /summary, desired streams, the mosaic, the U1 relay) reads the
// Stream tab's hosts plus these through one helper, state_with_derived().
//
// Deriving opens no connection to the printer: go2rtc and the hub's MJPEG relays connect only while
// somebody watches.
struct DerivedCamera
{
    std::string id;     // the printer id, which is also the camera id (the app's cameraFor joins on it)
    std::string alias;  // the printer's name
    std::string kind;   // which derivation made it: "u1" | "elegoo" | "bambu" | "moonraker" | "flashforge" (hub page, log)
    std::string rkind;  // the Stream-tab descriptor it plays as: "url" (relayed U1 / camera-streamer) | "elegoo" |
                        // "go2rtc" (Bambu RTSPS/RTSP, Moonraker / FlashForge, d_<id>) | "p1" (Bambu port 6000 via /bambu)
    std::string proto;  // Bambu: the printer's LAN liveview, "rtsps" | "rtsp" | "local"; Moonraker /
                        // FlashForge: what the printer said its camera is, "mjpeg" | "webrtc" | "rtsp"
    std::string ip;     // the camera's LAN host; hub-side only, never in a phone answer or a log line
    // Moonraker / FlashForge only (PR 4): the camera's own URL as the printer gave it (resolved) - the
    // go2rtc source of an MJPEG / RTSP camera, the camera-streamer page of a WebRTC one. Hub-side only,
    // like `ip`: never in a phone answer, a log line or the hub page's list.
    std::string src;
    std::string probed_from; // Moonraker / FlashForge: the address the printer was asked at (CameraProbeTarget::api_base)
    // Bambu only: the LAN access code, read from the slicer's saved settings (D3). Hub memory only:
    // never in a phone answer, a log line, streams.json or GET /hub/state. It goes where a Stream-tab
    // code already goes - the loopback relay query and the go2rtc source.
    std::string code;
    long long   derived_at { 0 }; // unix ms
    long long   last_used { 0 };  // unix ms of the last ask or viewer; expiry counts from here
    long long   unconfigured_since { 0 }; // unix ms the printer was first missing from the configured rows (0: it is there)
};

// ---- derived cameras, PR 4: Moonraker print hosts and FlashForge ----
// Where a print-host row's camera is asked for (`family` "moonraker" | "flashforge"; "" when the row
// is neither). Built from the row's saved address alone:
//   api_base - Moonraker: the address as the slicer's Moonraker / OctoPrint host uses it (scheme
//              added, no trailing slash), so /server/webcams/list goes where uploads go;
//              FlashForge: http://<host>:8898, the LAN detail API;
//   web_base - Moonraker only: scheme://host[:port] that a webcam's relative stream_url is resolved
//              against - the web UI's origin, so Moonraker's own API port 7125 is dropped (the
//              webcam is served by the web front end's nginx, not by Moonraker);
//   host     - the bare printer host (derived_host_ok), "" when the address has none.
struct Ipv4Subnet;
struct CameraProbeTarget
{
    std::string family;
    std::string api_base;
    std::string web_base;
    std::string host;
};
CameraProbeTarget camera_probe_target(const std::string& row_json);

// What a printer's answer says its camera is (moonraker_webcam_plan / flashforge_camera_plan). ok:
// `proto` "mjpeg" | "webrtc" | "rtsp", `url` the camera's own URL (resolved, checked), `host` its
// bare host. Not ok: `code` (no_camera) and `message`, the sentence the app shows.
struct CameraPlan
{
    bool        ok { false };
    std::string code;
    std::string message;
    std::string service; // Moonraker: the webcam's service; FlashForge: "flashforge"
    std::string proto;
    std::string url;
    std::string host;
};

// Whether a camera URL a printer handed over may go into go2rtc's config or a relay: one of
// `schemes` (lower case, compared case-insensitively), a host that derived_host_ok accepts, an
// optional numeric port, and nothing that could smuggle a second source or option into go2rtc
// (whitespace, control characters, '#', quotes, backslashes, '<' '>' '`' '|' '{' '}' '^'), at most
// 1024 characters. The host is checked further by the plans (camera_host_allowed). `host_out`: the bare host.
bool camera_url_ok(const std::string& url, const std::vector<std::string>& schemes, std::string& host_out);

// A camera may be fetched from the printer's own host, or from a private / link-local IPv4 address
// on one of the PC's own networks (lan_camera_address_ok) - a webcam on a second board beside the
// printer. Never another host (a loopback address the printer names would be the PC itself).
bool camera_host_allowed(const std::string& camera_host, const std::string& printer_host, const std::vector<Ipv4Subnet>& own);

// GET /server/webcams/list's answer ({"result":{"webcams":[...]}}) to the camera to play. Only
// enabled webcams (no "enabled" counts as enabled) with a playable service count; one flagged
// "default": true wins, else the first in the list:
//   mjpegstreamer, mjpegstreamer-adaptive - the stream_url (relative ones resolved against
//       `web_base`) as an MJPEG source (proto mjpeg; go2rtc re-encodes it to H.264);
//   webrtc-camerastreamer - camera-streamer's page; playable only at http://<host>[:port]/webcam/webrtc
//       (the U1 relay, which reads /webcam/stream.h264 beside it) - proto webrtc;
//   hlsstream, iframe, anything else, a snapshot-only webcam (no stream_url) - not playable.
// No playable webcam (an empty list, all disabled, only unplayable ones, unparsable text): no_camera.
CameraPlan moonraker_webcam_plan(const std::string& webcams_list_body, const std::string& web_base, const std::string& printer_host,
                                 const std::vector<Ipv4Subnet>& own);

// POST :8898/detail's answer ({"code":0,"detail":{"cameraStreamUrl":...}}) to the camera to play:
// an rtsp:// / rtsps:// URL as an RTSP source (proto rtsp), an http:// one as MJPEG (proto mjpeg).
// A refusal (code not 0), no URL, another scheme or unparsable text: no_camera.
CameraPlan flashforge_camera_plan(const std::string& detail_body, const std::string& printer_host, const std::vector<Ipv4Subnet>& own);

// The refusal codes, also what the app words its message by.
struct DeriveResult
{
    int           status { 200 };
    std::string   code;      // "" when ok; else no_printer | not_configured | no_camera | no_lan_address |
                             // needs_slicer | lan_liveview_off | no_access_code | settings_unreadable (Bambu)
    std::string   message;   // one plain-English sentence for the app to show
    std::string   existing;  // ok and a Stream-tab camera already watches this printer: its id (nothing derived)
    DerivedCamera cam;       // ok and existing empty: the camera to keep
    // ok, a Bambu camera, and derive_camera was given no saved-code reader: everything but the access
    // code has passed; the caller does its own checks (relay, rate) and then apply_saved_code().
    bool          needs_code { false };
    // ok, a Moonraker / FlashForge print host (PR 4): the camera is only known once the printer is
    // asked (`probe`); the caller does its own checks (rate), asks, then apply_camera_plan().
    bool              needs_probe { false };
    CameraProbeTarget probe;
};

// The last step of a Moonraker / FlashForge derive (`res` ok with needs_probe): the printer's answer
// goes into res.cam (kind, rkind, proto, src, ip), or `res` becomes a refusal (409 no_camera with the
// plan's sentence). An MJPEG camera needs the PC's ffmpeg (`have_ffmpeg`) - go2rtc re-encodes it to
// H.264 for the phones' players - and is refused as no_camera without one.
void apply_camera_plan(DeriveResult& res, const CameraPlan& plan, bool have_ffmpeg);

// A Bambu printer's saved LAN access code, as the slicer keeps it in its settings file
// (<datadir>/EdgeSlicer.conf, JSON followed by a "# MD5 checksum" line): the user-typed code
// (section user_access_code) when there is one, else the one the printer gave (access_code),
// keyed by serial - MachineObject::get_access_code's order. `readable` is false when the text is
// not such a file (missing, half-written, not JSON); `code` is then empty. Read-only, pure.
struct SavedAccessCode
{
    bool        readable { false };
    std::string code;
};
SavedAccessCode saved_access_code(const std::string& appconfig_text, const std::string& serial);

// The last step of a Bambu derive (`res` ok with needs_code): the saved code goes into res.cam, or
// `res` becomes a refusal - 503 settings_unreadable (the file could not be read; never cached, try
// again) or 409 no_access_code (none saved for this serial, or one the relays would refuse).
void apply_saved_code(DeriveResult& res, const SavedAccessCode& saved);

// One of this PC's own IPv4 networks: an adapter address and its prefix length (192.168.1.20/24).
struct Ipv4Subnet
{
    std::string addr;
    int         prefix { 0 };
};
// Whether a Bambu camera may be offered the access code at `ip`: a dotted IPv4 address that is
// private (10/8, 172.16/12, 192.168/16) or link-local (169.254/16) AND inside one of `own` (prefix
// 8..32) - a printer on a network this PC is on. Anything else (a public address, a host name, a
// network the PC is not on) is refused as no_lan_address, so a row can never send the code off the LAN.
bool lan_camera_address_ok(const std::string& ip, const std::vector<Ipv4Subnet>& own);

// What a slicer window puts on a Bambu printer's /api/printers row for the camera (RemoteAccess):
//   ip           - the camera's address, BambuNetInfo::camera_address: the discovered / saved one,
//                  else the one the printer reports itself (a cloud-bound printer on the LAN whose
//                  discovery never arrived), as the Device tab's live view uses it; "" when none;
//   camera_hint  - no secret: {vendor "bambu", liveview "rtsps"|"rtsp"|"local"|"off"|"none", rkind
//                  "go2rtc"|"p1", available, why "lan_liveview_off"|"no_camera"}. `liveview` is
//                  absent (and so is everything but vendor) while the printer has not reported its
//                  camera to this window - only the window holding its MQTT session knows it.
// `liveview_word` is MachineObject::liveview_local as "rtsps" | "rtsp" | "local" | "off", "none" (the
// printer reported and offers no LAN stream) or "" (nothing reported to this window yet).
struct BambuCameraRow
{
    std::string ip;
    std::string camera_hint; // JSON object
};
BambuCameraRow bambu_camera_row(const std::string& dev_ip, const std::string& net_reported_ip, const std::string& liveview_word,
                                bool has_camera);

// Whether a printer row changed what its camera is derived from (camera_hint or ip): the route's
// failure cache forgets the printer then, so a fixed setting is not refused from memory.
bool camera_inputs_changed(const std::string& old_row_json, const std::string& new_row_json);

// A derived camera's go2rtc stream name: u1_<id> for a U1 or a Moonraker camera-streamer (both through
// /relay/h264), d_<id> for a Bambu RTSPS/RTSP camera and a Moonraker / FlashForge MJPEG or RTSP one
// (printer-id based - nothing derived from the access code reaches the phone, D4); "" for one that
// is not a go2rtc stream (a CC1, a Bambu P1/A1 played through /bambu).
std::string derived_stream_name(const DerivedCamera& c);

// The derived cameras a go2rtc consumer is on right now: those whose stream (or a quality variant
// of it, <name>_<q>) lists consumers in go2rtc's /api/streams. A WebRTC viewer keeps playing after
// its signalling WebSocket closes, so the /api/ws tunnel alone does not show it.
std::set<std::string> derived_watched_in_go2rtc(const std::map<std::string, DerivedCamera>& derived,
                                                const std::map<std::string, Go2rtcLiveStream>& live);

// The one hub.log line for a derived camera's outcome: a 6-character id prefix, the kind and the
// outcome - never the address, the access code or the whole id.
std::string derived_camera_log(const DerivedCamera& c, const std::string& outcome);

// A refusal as the route answers it: {error, code}. Nothing from the camera itself.
std::string derive_refusal_json(const DeriveResult& r);

// The hub page's list (GET /hub/cameras): id, alias, kind, derived_at, idle_s, expires_in_s - no
// address, no code.
std::string derived_cameras_json(const std::map<std::string, DerivedCamera>& derived, long long now_ms, long long idle_ms);

// The cameras /summary joins its printer rows to (camera_for_printer): id, alias, ip and the host
// inside rurl / rsrc, from a state_with_derived() state. Hub-side only.
std::vector<CameraCandidate> camera_candidates(const std::string& state);

// The route's 1-in-flight limit per printer: begin() is false while another ask for the same id is
// being worked on (the route answers 429 rate_limited, retry_after 1).
struct DeriveInFlight
{
    std::set<std::string> ids;
    bool                  begin(const std::string& id) { return ids.insert(id).second; }
    void                  end(const std::string& id) { ids.erase(id); }
};

// The route's failure cache: a printer refused for a setting on the printer or in the slicer
// (lan_liveview_off, no_access_code, no_camera) is answered from here for `ttl_ms` (30 s), so a retry
// loop does not make the hub read the settings file again. Nothing else is kept (a 429, a 503, an
// unreadable settings file, a refusal that a window's next poll may change). At most `cap` entries
// (expired ones go first, then the soonest to expire). forget() when the printer's row changes its
// camera inputs; clear() when the Stream tab saves.
struct DeriveFailureCache
{
    struct Entry
    {
        long long   until { 0 };
        int         status { 0 };
        std::string code;
        std::string message;
    };
    std::map<std::string, Entry> m;
    static bool cacheable(const std::string& code);
    void put(const std::string& id, const DeriveResult& r, long long now_ms, long long ttl_ms, size_t cap = 64);
    bool get(const std::string& id, long long now_ms, DeriveResult& out); // false: nothing cached (an expired entry goes)
    void forget(const std::string& id) { m.erase(id); }
    void clear() { m.clear(); }
};

// Derive the camera for `printer_id` from its hub row (`row_json` as printers_json gives it, with
// `configured`; empty when the hub has no such row) and the Stream tab's saved state. Pure.
//   - no row: 404 no_printer; `configured` not true: 409 not_configured (a leftover, or no window
//     has said yet);
//   - a Stream-tab camera that already watches the printer (camera_for_printer: by id, then by the
//     row's address, then by the address the camera would be derived on - a CC1's camera_hint ip
//     may differ from the row's) wins: ok, `existing` set, nothing derived;
//   - a LAN Snapmaker (U1, kind snapmaker): the camera-streamer page, relayed into go2rtc as
//     u1_<printer id>;
//   - an Elegoo Centauri Carbon (a row with camera_hint vendor elegoo, and no cc2 block): the hub's
//     Elegoo relay;
//   - a Bambu printer (kind bambu; LAN mode or cloud-bound, as long as the PC knows a LAN address):
//     the protocol the printer reported (camera_hint liveview) - RTSPS/RTSP (X1, H2, P2S) as the
//     go2rtc stream d_<printer id>, port 6000 (P1, A1) through the hub's /bambu relay. Refused, in
//     this order (all 409): needs_slicer (the liveview was never reported to a window),
//     lan_liveview_off, no_camera (the printer offers no LAN stream, or says it has no camera),
//     no_lan_address (none, or not a private address on one of `own_subnets`). Then the access code:
//     with `saved_code`, it is asked and apply_saved_code() applied; without one, `needs_code` is set
//     and the caller applies it after its own checks;
//   - a print-host row (ph:<id>) whose host type speaks Moonraker, or a FlashForge one: ok with
//     `needs_probe` (PR 4) - the camera is only known once the printer is asked; the caller asks
//     (camera_probe_target) and applies the answer (apply_camera_plan);
//   - anything else, and a CC1 whose camera_hint says it has none: 409 no_camera.
//   - a supported printer with no usable LAN address: 409 no_lan_address.
DeriveResult derive_camera(const std::string& printer_id, const std::string& row_json, const std::string& stream_tab_state,
                           long long now_ms, const std::function<SavedAccessCode(const std::string& serial)>& saved_code = nullptr,
                           const std::vector<Ipv4Subnet>& own_subnets = {});

// The Stream tab's state with the derived cameras appended to its hosts[], as Stream-tab-shaped
// hosts ({id, alias, rkind, rcam, rurl, ip, derived: true}), so every reader's per-host code applies
// unchanged. A derived camera a Stream-tab camera now covers (camera_for_printer) is left out: the
// Stream tab always wins. `stream_tab_state` itself is never changed; "" or unparsable state counts
// as no hosts (and then only the derived ones are listed).
std::string state_with_derived(const std::string& stream_tab_state, const std::map<std::string, DerivedCamera>& derived);

// One host as /state gives it to the phone, from a host of state_with_derived(): id, alias, rkind,
// rcam, rname, rurl, relay, qnames - never an address or a credential. A derived host's rurl is
// blank (it would name the printer's address) and it carries derived: true. `variants` are the
// quality suffixes the hub has (quality_variants()).
std::string phone_host_json(const std::string& host_json, const std::vector<std::string>& variants);

// One TV-wall cell (mosaic_cells) for a host of state_with_derived() that plays through go2rtc (a
// go2rtc stream, a relayed U1: ffmpeg reads go2rtc's loopback RTSP, `rtsp_port`) or the Bambu
// port-6000 relay (rkind p1: the loopback /bambu MJPEG on `relay_port`, at `fps`). The access code
// is only ever in a p1 cell's loopback url; the label is the camera's name. False for any other
// kind (a CC1 cell asks the Elegoo relay first, which the hub does itself); `c` is then untouched.
bool mosaic_cell_for_host(const std::string& host_json, int relay_port, int rtsp_port, int fps, Slic3r::HubMosaic::Cell& c);

// The derived cameras that must go now (the caller erases them):
//   - idle for `ttl_ms` (12 h) - unless its id is in `in_use` (a relay is streaming it right now:
//     a camera watched for longer than the ttl is never cut off mid-view);
//   - the printer missing from `configured_rows` (its row gone, or no longer set up in the slicer)
//     for `grace_ms` - the same grace the hub gives its printer rows, so one poll round that misses
//     a window does not drop a camera. Updates each camera's unconfigured_since;
//   - a Stream-tab camera now covering it.
std::vector<std::string> derived_to_drop(std::map<std::string, DerivedCamera>& derived, const std::set<std::string>& configured_rows,
                                         const std::set<std::string>& in_use, const std::string& stream_tab_state, long long now_ms,
                                         long long ttl_ms, long long grace_ms);

// Which derived cameras a relay is streaming right now (/relay/h264 for a U1 - go2rtc pulls it
// while anybody watches - and the /elegoo tunnel for a CC1). enter() when a relay starts, leave()
// when it ends; in_use() is what derived_to_drop() never expires.
struct DerivedViewers
{
    std::map<std::string, int> n;
    void                  enter(const std::string& id) { ++n[id]; }
    void                  leave(const std::string& id) { auto it = n.find(id); if (it != n.end() && --it->second <= 0) n.erase(it); }
    std::set<std::string> in_use() const;
};

// Ask `probe` until it says yes or `budget_ms` has passed (a steady_clock deadline), waiting
// `step_ms` between asks; gives up early when `stopping` says so. Answers the last probe. The
// route's wait for go2rtc to list a new U1 stream.
bool poll_until(const std::function<bool()>& probe, long long budget_ms, long long step_ms, const std::function<bool()>& stopping);

// Keep `cam` in `derived` (replacing the same id). At `cap` entries the least recently used other
// one is dropped first; its id is returned ("" when none was).
std::string keep_derived(std::map<std::string, DerivedCamera>& derived, const DerivedCamera& cam, size_t cap);

// The route's rate limit: at most `per_minute` derives in any 60 s. take() records one and answers
// 0, or answers how many ms until one is allowed (and records nothing). A repeat ask for a camera
// that is already derived does not count.
struct DeriveRateLimit
{
    std::vector<long long> at;
    long long take(long long now_ms, size_t per_minute);
};

// ---- the Stream tab's list revision (GET / POST /hub/state) ----
// GET /hub/state: the saved state with "rev" added ({"rev": n} when nothing is saved yet); a state
// that is not a JSON object is answered as it is.
std::string state_with_rev(const std::string& state, long long rev);
// The state without "rev" (what a client keeps to replay to a hub started later); anything else as it is.
std::string state_without_rev(const std::string& state);
// POST /hub/state: a body with "rev" is taken only when it is the current revision (`state` is then
// the body without "rev"); one without (an older page) or one that is not a JSON object is taken as
// it is. ok false: stale, nothing changes.
struct StatePost
{
    bool        ok { true };
    std::string state;
};
StatePost state_post(const std::string& body, long long current_rev);

// ---- derived cameras, PR 3: "Keep in Stream tab", and the Stream tab's "+ Discovered" ----
// A derived camera as the Stream-tab host the "+ Add" dialog would have made for the same printer
// (applyDialog's fields: id, ip, alias, kind, code, user, pass, profile, name), plus what the page's
// remoteDescriptor() computes for the hub (rkind, rcam, and rname + rsrc or rurl), so the hub plays
// it at once even with no Stream tab open. A U1 is kind "auto" (its camera-streamer page), a CC1
// "elegoo", a Bambu port-6000 camera "p1" and a Bambu RTSPS camera "rtsps"; the Bambu two carry the
// access code in `code` (and rsrc), exactly where a hand-added Bambu tile keeps it. "" when the
// camera has no Stream-tab kind (a Bambu printer whose LAN liveview is plain RTSP).
std::string stream_tab_host_json(const DerivedCamera& c, const std::string& new_id);

// Put `c` on the Stream tab: `stream_tab_state` with stream_tab_host_json(c, new_id) appended to
// hosts[] and its id to active[], as "+ Add" does. A Stream-tab camera that already covers the
// printer (camera_for_printer on the camera's address) wins: ok, `camera` is its id, `added` false.
// A camera with no Stream-tab kind: 409 cannot_keep. A saved state that is not a JSON object: 409
// state_unreadable (never rebuilt from nothing, which would drop its cameras). Pure.
struct KeepResult
{
    int         status { 200 };
    std::string code;    // "" when ok; else cannot_keep | state_unreadable
    std::string message; // one plain sentence when refused
    std::string camera;  // ok: the Stream-tab camera's id (the new one, or the one already there)
    bool        added { false };
    std::string state;   // ok and added: the new Stream-tab state
};
KeepResult keep_in_stream_tab(const std::string& stream_tab_state, const DerivedCamera& c, const std::string& new_id);

// The Stream tab's "+ Discovered" list (GET /hub/cameras/discover): every configured printer of a
// kind the hub can derive a camera for (Snapmaker U1, Elegoo CC1, Bambu), with what the app's ask
// would answer - derive_camera() on the hub's own rows, read-only: nothing is derived, cached,
// counted or contacted - plus the cameras already derived. `rows_json` is a JSON array of rows as
// printers_json gives them. One object per printer:
//   {id, name, model, kind "u1"|"elegoo"|"bambu", kind_label, available, derived, in_stream_tab, why, reason}
// `available` false comes with `why` (the refusal code, "in_stream_tab" or "cannot_keep") and
// `reason` (the plain sentence the app would show). Printers of other kinds and rows that are not
// configured are left out. Never an address or an access code: `saved_code` only decides whether a
// code is saved.
std::string discoverable_cameras_json(const std::string& rows_json, const std::string& stream_tab_state,
                                      const std::map<std::string, DerivedCamera>& derived, long long now_ms,
                                      const std::function<SavedAccessCode(const std::string& serial)>& saved_code,
                                      const std::vector<Ipv4Subnet>& own_subnets);

// The name for a derived camera's kind on the hub page and in the "+ Discovered" list: "U1", "CC1",
// "Bambu RTSPS", "Bambu P1", "Bambu" (a Bambu camera whose protocol is not known), else `kind`.
// `proto` is a Bambu camera's liveview ("rtsps" | "rtsp" | "local") or the hint's rkind ("go2rtc" | "p1").
std::string derived_kind_label(const std::string& kind, const std::string& proto);

} // namespace Testing

// ---- signing with the hub identity (the push forwarder's X-Hub-Sig) ----
// Ed25519 (RFC 8032, pure - no pre-hash) over exactly the bytes of `message`, as base64url with no
// padding. The caller signs the very string it is about to post and never re-serialises it: a
// signature over "the same JSON" re-dumped is a signature over different bytes. False, with the
// output empty, if the identity's private half is not a 32-byte hex seed.
bool identity_sign(const Testing::HubIdentity& id, const std::string& message, std::string& out_sig_b64url);

// The other half, for the tests and a loopback mock: whether `sig_b64url` (padding tolerated) is a
// valid Ed25519 signature by `public_hex` over exactly `message`.
bool identity_verify(const std::string& public_hex, const std::string& message, const std::string& sig_b64url);

} // namespace RemoteHub
} // namespace GUI
} // namespace Slic3r
