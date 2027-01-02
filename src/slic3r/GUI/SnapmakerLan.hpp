#pragma once

#include <functional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "DeviceControls.hpp"      // Caps: what the phone may set on the printer
#include "SkipObjects.hpp"         // State: the print's objects (exclude_object), for skipping them
#include "SnapmakerTaskConfig.hpp" // TOOLHEAD_COUNT, end_unload_parameter, with_end_unload
#include "slic3r/Utils/WorkListPage.hpp" // FileMeta: what a sliced file says about itself

namespace Slic3r {
namespace GUI {

// Snapmaker printers over the LAN, through the Moonraker HTTP API they serve on port 80.
//
// Measured on the U1 (firmware 1.5.2): GET /access/info answers
// {"login_required": false, "trusted": true}, and /server/info, /printer/info,
// /machine/system_info, /printer/objects/query, /server/files/* all answer without any
// credential. Uploading is a multipart POST to /server/files/upload and a print is started with
// POST /printer/print/start?filename=. Nothing here needs the MQTT connection the PC's Device tab
// makes, so the phone can list, watch and feed a printer the PC has never connected to.
//
// The device list lives in <datadir>/hub/snapmaker_lan.json, next to the hub's own state, so every
// slicer instance on this PC sees the same printers.
namespace SnapmakerLan {

struct Device
{
    std::string id;       // the printer's serial number when known, else its address
    std::string name;     // its own device name (or the mDNS instance name)
    std::string model;    // "Snapmaker U1"
    std::string ip;
    int         port { 80 };
    std::string added_by; // discovery | manual | device_tab
};

// What one probe of a printer found. Empty/false when it did not answer.
struct Status
{
    bool        online { false };
    bool        login_required { false };
    std::string state;        // print_stats: standby | printing | paused | complete | cancelled | error
    std::string filename;     // the job the printer is on
    std::string message;      // the printer's own error / display message
    // 0..1, on the basis the printer's own Device page uses: the share of the G-code body consumed
    // (virtual_sdcard.file_position against the file's gcode_start_byte / gcode_end_byte), falling
    // back to display_status.progress. See MoonrakerProgress.hpp.
    double      progress { 0 };
    // Seconds left, as the Device page shows it: the slicer's estimated_time scaled by `progress`
    // (linear extrapolation only past the first few percent, when the file has no estimate).
    // 0 = unknown or no job.
    int         left_time_s { 0 };
    double      bed_temp { 0 }, bed_target { 0 }, nozzle_temp { 0 }, nozzle_target { 0 };
    // (temperature, target) of every toolhead heater that answered, toolhead order; nozzle_temp /
    // nozzle_target above are the first one's, kept for the readers that show a single nozzle.
    std::vector<std::pair<double, double>> nozzles;
    int         layer { 0 }, total_layers { 0 };
    double      print_duration { 0 }, total_duration { 0 };
    std::string klippy;       // klippy_state: ready | startup | shutdown | error
    // How old this reading is: 0 for a probe that just answered, more while the printer is still
    // counted online through a probe or two that did not (see Presence), -1 when it never answered.
    long long   age_ms { -1 };
    // What the phone's printer screen may set, from the same query: the bed and each toolhead with
    // their limits, the speed factor, the cavity light and the fans (DeviceControls::moonraker_caps).
    DeviceControls::Caps caps;
    // The printer's G-code help lists every command the load / unload scripts use
    // (FilamentCommands::u1_filament_macros_available). Asked with the login check, not every probe.
    bool        filament_macros { false };
    // Klipper's exclude_object status (the print's labelled objects, which are skipped, which one is
    // printing) and the toolhead's axis limits, from the same query: the row's `skip_objects`.
    SkipObjects::State skip;
    SkipObjects::Bed   bed;
    bool        printing() const { return state == "printing" || state == "paused"; }
};

// ---- addresses ----
//
// A U1 bound to a Snapmaker account is connected by the Device tab through the cloud's MQTT broker,
// and the Device tab then records that broker (a1pr8yczi3n0se.iot.us-west-1.amazonaws.com) as the
// printer's "ip". That is not an address the printer answers HTTP on - it is not the printer at
// all - so it must never become a LAN card's address or be probed.
//
// The bare host of an address: no scheme, no path, no port, no IPv6 brackets.
std::string host_of(const std::string& address);
// A cloud broker / cloud service endpoint (AWS IoT, Aliyun, Snapmaker's own domains).
bool        is_cloud_host(const std::string& host);
// An address worth probing over the LAN: anything that is not empty, not a cloud endpoint and not
// obviously malformed. A typed-in "u1.home.example" is accepted; only the cloud is refused.
bool        is_lan_host(const std::string& host);
// Stricter, for sources that are known to mix in the cloud broker (the Device tab's record): an IP
// literal, a .local name or a single-label name only.
bool        is_local_address(const std::string& host);

// The list rules, without the file: add or update `d` in `list` (by serial number first, then by
// address, so a printer that moved to another address moves rather than doubling up). A cloud
// endpoint never enters the list and never replaces a LAN address. Returns false when `d` was
// refused. Any other entry carrying the same id afterwards is dropped.
bool                merge_device(std::vector<Device>& list, const Device& d);
// What a stored list looks like once read: cloud endpoints dropped and one entry per id (the first
// one with a usable address wins), so no two cards - and no two status slots - share an id.
std::vector<Device> sanitize(const std::vector<Device>& raw);
// The LAN card a connection address belongs to: the PC's Device tab connects a U1 over MQTT at
// "<ip>:<port>", and this finds the printer in `list` that answers HTTP on the same host. False for
// a cloud broker (a cloud-bound U1 has no LAN identity from its connection alone) or no match.
bool                match_host(const std::vector<Device>& list, const std::string& address, Device& out);
// The same against the stored list (devices()).
bool                device_for_host(const std::string& address, Device& out);

// ---- online / offline ----
//
// A printer is online as soon as one probe answers, and offline only after FAILS_TO_OFFLINE probes
// in a row did not, or after SILENCE_MS without an answer - one slow reply from a busy printer (or
// one dropped Wi-Fi packet) no longer turns its card grey for half a minute.
struct Presence
{
    static constexpr int       FAILS_TO_OFFLINE = 3;
    static constexpr long long SILENCE_MS       = 60000;
    // How often a printer is asked: every PROBE_TTL_MS while it is online (or still being given the
    // benefit of the doubt), every OFFLINE_RETRY_MS once it is offline, so a printer that is off
    // does not cost a timeout on every poll but one that comes back is seen within seconds.
    static constexpr long long PROBE_TTL_MS     = 4000;
    static constexpr long long OFFLINE_RETRY_MS = 10000;

    int       fails { 0 };      // probes in a row that did not answer
    long long last_ok_ms { -1 }; // when the printer last answered (-1 = never)
    bool      online { false };

    // Feed one probe result. Returns true when `online` changed.
    bool      observe(bool answered, long long now_ms);
    // How long a reading taken now stays good before the printer is asked again.
    long long refresh_after_ms() const { return online ? PROBE_TTL_MS : OFFLINE_RETRY_MS; }
};

// One of the printer's toolheads and what is loaded in it (print_task_config, per-toolhead arrays).
struct Toolhead
{
    int         index { 0 };
    std::string type;      // PLA, PETG, ...
    std::string sub_type;  // Matte, Silk, ...
    std::string vendor;
    std::string color;     // #RRGGBB, from filament_color_rgba (RRGGBBAA)
    bool        loaded { false };  // filament_exist
    bool        official { false };
    // extruder<N>.nozzle_diameter and .nozzle_volume_type (standard | high_flow): what is set on the
    // printer for this toolhead. The U1's firmware reports the diameter from 1.3.0 and the type from
    // 1.6.0 on (Snapmaker/u1-klipper, klippy/kinematics/extruder.py get_status). 0 / "" = not reported.
    double      nozzle { 0 };
    std::string flow;
    bool        nozzle_from_preset { false }; // `nozzle` is the file's printer preset's (apply_sliced_nozzles)
};

// ---- the shared list ----
std::vector<Device> devices();                                   // any thread
bool                find(const std::string& id, Device& out);
// Ask an address who it is, without remembering it (blocking, a few seconds).
bool                identify_at(const std::string& ip, int port, Device& out, std::string& error);
// Probe an address and remember it (blocking, a few seconds). error is for the phone.
bool                add(const std::string& ip, int port, Device& out, std::string& error);
bool                remove(const std::string& id);               // only what a person added
// The printers this PC already knows from its Device tab (AppConfig): GUI thread.
void                merge_app_devices();
// One mDNS pass in the background, merging what answers into the list (the fork's Bonjour, the
// "snapmaker" service the Device page's own search uses). Cheap to call: at most one pass a minute.
void                start_discovery();
// The Stream tab's camera list (<datadir>/hub/streams.json) is a fourth source: a camera whose
// address answers as a Snapmaker is that printer, with the camera's alias as its name. Bambu
// cameras are left alone - those printers arrive through the device manager.
void                merge_stream_devices();
// A printer the app has just asked who it is at `d.ip` (identify_at) and which answered as `d.id`: kept
// as a LAN card, or moved to that address. "Remove printer" still holds, and the cloud is never an address.
void                remember(const Device& d, const std::string& source);
// The network half of the search the phone's printer list makes: the mDNS pass and the cameras.
// Any thread but the GUI one.
void                search_network();
// The whole search (the Device tab's devices, then search_network() on a worker), for a view that shows
// Snapmaker printers. GUI thread; returns at once. One at a time and at most once a minute.
void                search_in_background();

// ---- printers added by IP address ----
//
// The Devices window of a Snapmaker U1 preset: printers a person added by address, which the Device tab's
// picker lists beside the "Snapmaker account" row. Such a printer is an ordinary entry of the list above
// (one printer, one card); what is kept besides is the mark that a person added it here, in the same file:
//   "by_ip":      [ { id, name, model, ip, port, own_card } ]
//   "by_ip_pick": "sm:<serial>" - the row the picker was last on; absent = the account
// Versions without this rewrite "devices" only and leave both keys alone. A mark keeps the printer's own
// serial number and address, since an entry of the list is re-keyed when another printer answers there.

// The row id of the "Snapmaker account" row.
extern const char* const ACCOUNT_ROW;

enum class U1Check {
    Ok,
    BadAddress, // not an address at all
    Cloud,      // the Snapmaker cloud's broker, not the printer
    NoAnswer,   // nothing answered there (`detail`: why)
    NotU1,      // something else answered, or a U1 that does not say its serial number (`detail`: what)
    OtherU1,    // a U1, but not the one with the expected serial number
};
// "192.0.2.5", "192.0.2.5:7125", "http://u1.local/": the host and port to ask. Ok, BadAddress or Cloud.
U1Check parse_u1_address(const std::string& address, std::string& host, int& port);
// Is what identify_at() found a U1 with a serial number - and, when `expected_serial` is given, that very one?
// The answer without a serial number (id = the address: any Moonraker gives that) never passes.
U1Check check_u1(const Device& answered, const std::string& expected_serial = std::string());
// Both, with the question to the printer between them (blocking, a few seconds). Nothing is remembered.
U1Check identify_u1(const std::string& address, const std::string& expected_serial, Device& out, std::string& detail);

// The printers added by address, in the order they were added, each with the name it goes by (the person's
// own, PrintersMonitor::alias_of, else the printer's) and its present address (the list's entry with its serial number,
// else the mark's). Without those "Remove printer" took away.
std::vector<Device> by_ip_devices();
bool                by_ip_find(const std::string& row_id, Device& out); // "sm:<serial>"
// Mark a printer identify_u1() accepted, and put it in the list. Again for a known one: its new address.
void                by_ip_add(const Device& identified);
// Take the mark away; the list's entry goes too when adding the mark made it.
bool                by_ip_remove(const std::string& row_id);
// The picker's row: "sm:<serial>" of a printer added by address, or "" for the account. Read from the file once,
// then this window's own: another window's pick never changes what this one shows or sends to.
std::string         by_ip_pick();
void                set_by_ip_pick(const std::string& row_id); // ACCOUNT_ROW or "" = the account
// The printer the send dialog last sent to ("sm:<serial>", "" = none), kept beside the pick ("by_ip_last_sent").
std::string         last_sent_to();
void                set_last_sent_to(const std::string& row_id);
// The picker's rows: the printers added by address, then the account; none at all without such a printer.
struct PickerRow { std::string id, name, address; };
std::vector<PickerRow> picker_rows(const std::vector<Device>& by_ip, const std::string& account_printer);
// "ip", or "ip:port" when it is not Moonraker's port 80.
std::string         address_of(const Device& d);

// ---- live state ----
// (temperature, target) of extruder, extruder1, ... in a /printer/objects/query status object, in
// toolhead order, up to TOOLHEAD_COUNT; stops at the first toolhead the answer lacks so the index
// stays the toolhead number.
std::vector<std::pair<double, double>> nozzle_temps_of(const nlohmann::json& status_obj);
// The toolheads of a /printer/objects/query status object: print_task_config's per-toolhead arrays
// and each extruder's nozzle.
std::vector<Toolhead> toolheads_of(const nlohmann::json& status_obj);
// The objects a status query asks for ("print_stats&display_status&..."), and what the answer's status
// object says, but for the progress (print_stats, the heaters, the controls, the print's objects). Shared
// by the LAN probe and the Snapmaker cloud route.
std::string           status_query();
void                  read_status(const nlohmann::json& status_obj, Status& s);
// The `toolheads` of a printer row.
nlohmann::json        toolheads_json(const std::vector<Toolhead>& heads);
// Probes the printer, at most once every few seconds per device. Online/offline follows Presence:
// a probe that does not answer leaves a printer that was online online (with its last reading)
// until it has missed FAILS_TO_OFFLINE probes or been silent for SILENCE_MS.
Status status(const Device& d);
// The same, ignoring that cache: for watching a printer right after telling it to do something.
Status status_now(const Device& d);
// The last probe's answer without asking the printer: for the GUI thread, which must not wait on
// the network. False when this printer has never been probed.
bool cached_status(const Device& d, Status& out);
// What each toolhead holds, from the same cached probe.
std::vector<Toolhead> toolheads(const Device& d);
// Probe several printers side by side and wait at most `budget_ms` for all of them together; a
// printer still being asked when the budget runs out is reported from its last reading (or as
// offline if it never answered), and its probe lands in the cache for the next call. One slow or
// switched-off printer therefore never holds up the others' cards. Any thread but the GUI one.
std::vector<Status> status_all(const std::vector<Device>& list, long long budget_ms);
// The whole list with each printer's state, probed in parallel. Any thread but the GUI one.
void   list_json(nlohmann::json& out);
// What /api/printers needs for the send picker (one entry per device).
void   list_printers(nlohmann::json& printers);
// The LAN wins: a "connect" row (the Device tab's MQTT link, possibly through the Snapmaker cloud)
// whose `lan_id` names a LAN row that is online is dropped from `printers`, so the printer has one
// card and a send goes over the LAN. While the LAN row is offline the connect row stays - it is
// then the only way to the printer - and the LAN row is marked `cloud_online` with its state.
void   prefer_lan(nlohmann::json& printers);

// ---- sending ----
// Multipart upload to /server/files/upload with print=false, so a failed print start still leaves
// a usable file on the printer. `progress` is called with 0..100.
// An upload the printer stops taking - nothing sent for `stall_s` seconds - is given up rather than
// left to hang the send. Once the whole file is sent, the wait for the printer's answer (it writes the
// file away first) may last UPLOAD_ANSWER_FACTOR times as long.
constexpr int UPLOAD_STALL_S       = 120;
constexpr int UPLOAD_ANSWER_FACTOR = 5;
bool upload(const Device& d, const std::string& source_path, const std::string& filename,
            std::function<void(int)> progress, std::string& error, int stall_s = UPLOAD_STALL_S,
            const std::function<bool()>& cancelled = {}); // asked during the upload: true ends it
// GET /server/files/metadata?filename= - proof that the file really landed.
bool metadata(const Device& d, const std::string& filename, long long& size, std::string& error);
// The file is still on the printer, byte for byte as far as a size can tell: what lets a reprint
// start it in place instead of uploading it again. `expected_size` <= 0 accepts any size.
bool file_on_printer(const Device& d, const std::string& filename, long long expected_size);
// POST /printer/print/start?filename= - the whole file as it was sliced, no mapping.
// On false, `in_doubt` says that the printer may have taken it all the same: no answer came, or the answer was not a
// plain refusal (HTTP 4xx). Never send it a second time then.
bool start_print(const Device& d, const std::string& filename, std::string& error, bool* in_doubt = nullptr);

// One filament of the sliced file, as the plate holds it.
struct FileFilament
{
    int         index { 0 };  // the project's filament, 0-based: what the phone and `mapping` name
    // The tool the G-code prints it on (its T number, 0-based), when that is not `index`: a project
    // that puts filaments on other tools (filament_nozzle_assignment) names those in the G-code
    // (GCodeProcessorResult::output_tool_filaments). -1 = the same number.
    int         tool { -1 };
    int         gcode_tool() const { return tool >= 0 ? tool : index; }
    std::string color;        // #RRGGBB
    std::string type;         // PLA, PETG, ...
    double      used_g { 0 };
    bool        used { true };
    double      nozzle { 0 }; // the nozzle diameter it was sliced for, 0 = unknown
    std::string flow;         // the flow type it was sliced with (standard | high_flow), "" = unknown
};

// Fill in what the sliced file says about nozzles (WorkListPage::read_file_meta): the size and flow
// type each filament was sliced for, and - for a toolhead whose size the printer does not report -
// the size the file's printer preset gives that toolhead.
void apply_sliced_nozzles(std::vector<FileFilament>& filaments, std::vector<Toolhead>& heads, const WorkListPage::FileMeta& meta);

// The tools of a file archived before its record named them (FileFilament::tool): each used filament is
// the one of the G-code's `used_tools` whose colour and material in the file are the filament's. Changes
// nothing when every filament is on its own number, or when they do not pair up one to one.
void restore_gcode_tools(std::vector<FileFilament>& filaments, const WorkListPage::FileMeta& meta, const std::set<int>& used_tools);

// Why `filament` cannot print from `head`: another nozzle diameter, or a High Flow slice on a Standard
// nozzle (a Standard slice prints on a High Flow one; the firmware's own rule). "" when it fits, or
// when either side is unknown.
std::string nozzle_misfit(const FileFilament& filament, const Toolhead& head);

// Which toolhead prints which of the file's filaments, chosen the way the printer's own app and
// u1hub choose it: the nearest loaded colour (redmean distance), one toolhead per colour, a
// filament of the same colour shares that toolhead, and anything left over falls back to the first
// loaded toolhead. Type never decides - it only earns a warning on the phone.
// Only among the toolheads whose nozzle fits (nozzle_misfit). When none that fits is loaded, an empty
// one that fits, else the choice without the nozzle: both are refused by the send with the reason.
// Returns one toolhead per filament (-1 for a filament the file does not use).
std::vector<int> auto_match(const std::vector<FileFilament>& filaments, const std::vector<Toolhead>& heads);

// What stands against printing with `mapping` (a toolhead per filament, as auto_match gives it), worst first: every
// used filament without a toolhead or on one the printer does not have, then the nozzles that do not fit
// (nozzle_misfit, in `detail`), then the empty toolheads. No `heads` at all: only the first kind is looked for.
struct MapFault
{
    enum class Kind { Unmapped, NoSuchToolhead, Nozzle, Empty };
    Kind        kind { Kind::Unmapped };
    int         filament { 0 };
    int         toolhead { -1 };
    std::string detail;
};
std::vector<MapFault> mapping_faults(const std::vector<FileFilament>& filaments, const std::vector<int>& mapping,
                                     const std::vector<Toolhead>& heads);
// A mapping that names only some of the used filaments (the Prepare tab's toolhead choice, which may be
// for one filament of three): the others get auto_match()'s toolhead, on one nobody named when it can.
void             complete_mapping(const std::vector<FileFilament>& filaments, const std::vector<Toolhead>& heads, std::vector<int>& mapping);

// POST /printer/gcode/script?script= - one or more macros, run at once. The transport every
// task-config command below travels on.
bool run_script(const Device& d, const std::string& script, std::string& error);
// The same at a print host's own origin ("https://host:7125", see PrinterStorage::base_url_of),
// with its Moonraker API key as X-Api-Key when it has one.
bool run_script(const std::string& base_url, const std::string& apikey, const std::string& script, std::string& error);

// A mapping by the project's filaments (mapping[i] = the toolhead for filaments[i]) as the printer
// needs it: by the tools the G-code names. The same mapping unless the project moved filaments.
std::vector<int> gcode_mapping(const std::vector<FileFilament>& filaments, const std::vector<int>& mapping);

// The Device page's answer about the sliced file (sw_GetFileFilamentMapping), which lists the project's
// filaments, by the tools the G-code names: the page shows entry t as the file's filament t and sends its
// row number as CONFIG_EXTRUDER. `tool_filaments` is GCodeProcessorResult::output_tool_filaments; empty
// (no filament moved) leaves the answer as it is. The nozzle lists are by tool already.
void filament_answer_by_tool(nlohmann::json& answer, const std::vector<int>& tool_filaments);
// The same answer when the project puts two filaments on one tool: the G-code then keeps the filaments'
// numbers, so row f needs the nozzle of the tool filament f was sliced for. `filament_nozzles[f]` is that
// tool (0-based); empty (nothing assigned) leaves the nozzle lists as they are.
void nozzle_answer_by_filament(nlohmann::json& answer, const std::vector<int>& filament_nozzles);

// The macros for one mapping (gcode_mapping), without the start (what a dry run reports).
// `unload_at_end` adds END_UNLOAD_FILAMENT=[..] to SET_PRINT_PREFERENCES: a 1 for every toolhead
// this print uses, so the firmware's PRINT_END unloads them once the job is done.
std::string mapping_script(const std::vector<int>& mapping, bool unload_at_end = false, const PrintPreferences& preferences = {});

// Start `filename` with that mapping: the SET_PRINT_EXTRUDER_MAP / SET_PRINT_USED_EXTRUDERS /
// SET_PRINT_PREFERENCES macros, then SDCARD_PRINT_FILE, each a POST /printer/gcode/script.
// `sent` receives the scripts. mapping[t] = the toolhead for the G-code's tool t (gcode_mapping). `in_doubt` as for
// start_print(); never set when the macros failed, since the start was not sent then.
bool start_print_mapped(const Device& d, const std::string& filename, const std::vector<int>& mapping,
                        bool unload_at_end, nlohmann::json& sent, std::string& error, const PrintPreferences& preferences = {},
                        bool* in_doubt = nullptr);

std::string base_url(const Device& d);

} // namespace SnapmakerLan
} // namespace GUI
} // namespace Slic3r
