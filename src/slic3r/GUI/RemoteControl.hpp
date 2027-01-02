#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/Utils/PrintHost.hpp"
#include "SkipObjects.hpp"

namespace Slic3r {
class MachineObject;
namespace GUI {

// Pausing, resuming and stopping a running print for the phone / agent API (RemoteAccess), without
// any of the desktop's dialogs. It sends what StatusPanel's own Pause / Resume / Stop buttons send:
// MachineObject::command_task_pause / _resume / _abort for a Bambu printer, gated by the same
// can_pause() / can_resume() / can_abort() predicates, and Moonraker's print controls for a
// Snapmaker. Nothing here can start a print - that stays in RemoteSend, behind its own confirm.
//
// On top of those three it carries the printer-error actions: the buttons the desktop's error
// dialog draws for one specific error code, offered remotely for the subset a person can judge
// without standing at the printer (PrintErrorCommands.hpp decides which). They are separate verbs
// rather than a flag on "resume" because the commands are different - an error-aware resume
// carries "err", "job_id" and param "reserve", and firmware that wants those silently drops the
// generic one - and because "ignore" must never be reachable by a person who pressed "resume".
namespace U1Page { class Link; }
namespace RemoteControl {

struct Request
{
    std::string printer;           // a Bambu dev_id, "host" (the printer preset's print host),
                                   // "connect" (the Snapmaker connected on the PC's Device tab) or
                                   // "sm:<id>" (a Snapmaker on the LAN list, SnapmakerLan.hpp)
    std::string action;            // "pause" | "resume" | "stop", or one of the error verbs below
    bool        confirm { false }; // stop and stop_error need it: the phone asks the person first
    bool        dry_run { false }; // work everything out but send nothing (SNORCA_SEND_DRYRUN=1 forces it)
    // The printer-error actions (PrintErrorCommands.hpp): resume_error | stop_error |
    // ignore_error | idle_ignore_error | ack_proceed | dont_remind | ack_close. Unlike the three
    // generic controls these are about one specific error, so the request has to name it: `err` is
    // the eight-hex code the status JSON carries, and the route refuses (409) unless it is still
    // the code the printer is reporting right now. A status page a person left open for ten
    // minutes is exactly how a resume meant for a filament runout would otherwise land on the
    // nozzle-crash that replaced it.
    std::string err;               // "0C00402D" - required by every error verb, ignored by the rest
    // The settings verbs (DeviceControls.hpp): set_temp heater=<bed|chamber|nozzle<N>>&target=<C>,
    // set_speed value=<level or %>, set_light on=<1|0>, set_fan fan=<id>&percent=<0..100>. Carried as
    // the form spelled them and checked against the printer's own `controls` before anything goes out.
    std::string heater, target, value, fan, percent, on;
    // load_filament / unload_filament: ams=<AMS id, 128+ for an AMS HT, 254 / 255 for an external
    // spool>&slot=<0..3> on a Bambu printer; slot=<toolhead 0..3> (no ams) on a Snapmaker U1.
    std::string ams, slot;
    // skip_objects (SkipObjects.hpp): ids=<id>,<id>,... as GET /api/printers/{id}/objects names them.
    std::string ids;
};

// Everything prepare() worked out on the GUI thread; run() only sends the command.
struct Prepared
{
    std::string kind;       // bambu | printhost | connect | snapmaker (the LAN list)
    std::string action;     // pause | resume | stop, or one of the error verbs
    bool        dry_run { false };
    std::string printer_id, printer_name;
    // Bambu: the MachineObject command the desktop's own buttons call.
    std::string command;            // pause | resume | stop (what goes into the MQTT payload)
    std::string call;               // command_task_pause | command_task_resume | command_task_abort
    std::string status_before;      // print_status when the command was composed
    int         print_error_before { 0 };
    // An error action: what prepare() read off the printer while it held the GUI thread, so run()
    // sends the same command the check passed on rather than re-reading a state that has moved.
    bool        is_error_action { false };
    std::string err_code;           // the eight-hex code this action targets, as verified
    std::string err_arg;            // what the command carries: std::to_string(print_error)
    std::string job_id;             // the printer's job_id, for the commands that need one
    // The blob ack_proceed / dont_remind build their payloads out of, copied off the printer while
    // prepare() held the GUI thread, for the same reason err_code is: by the time run() publishes,
    // the object may have been handed a blob for a different error. Null for every other verb.
    nlohmann::json action_json;
    // Moonraker (a Snapmaker over the LAN, or any Moonraker print host): one POST.
    std::shared_ptr<U1Page::Link> account_link; // a U1 that only the Snapmaker account leads to: this, and no `url`
    std::string url;                // http://<printer>/printer/print/{pause,resume,cancel}
    std::string moonraker_method;   // printer.print.pause | .resume | .cancel (the MQTT name)
    std::shared_ptr<PrintHost> host; // only for "connect": the live MQTT host, used if the POST fails
    // A settings verb (set_temp | set_speed | set_light | set_fan): what prepare() checked, and what
    // run() sends. For a Moonraker printer `script` is the G-code and `url` its /printer/gcode/script
    // POST; for a Bambu printer `call` names the MachineObject method and these are its arguments.
    bool        is_setting { false };
    std::string setting_text;       // "Bed to 60 C", for the job text and the log
    std::string script;             // the Klipper G-code, Moonraker printers only
    std::string heater;             // set_temp: bed | chamber | nozzle<N>
    int         int_value { 0 };    // the target, the speed level / %, the fan value sent (0..255)
    int         extruder_id { -1 }; // set_temp on a nozzle: the Bambu extruder id
    bool        dual_nozzle { false }; // command_set_nozzle_new (per extruder) rather than command_set_nozzle
    int         fan_type { 0 };     // MachineObject::FanType
    bool        light_on { false };
    // load_filament / unload_filament on a Bambu printer: the arguments of
    // command_ams_change_filament, as StatusPanel's Load / Unload work them out.
    std::string fil_ams, fil_slot;
    int         fil_old_temp { -1 }, fil_new_temp { -1 };
    bool        multi_extruders { false };
    bool        rack { false }; // an H3C AMS 3H slot or rack spool holder: Bambu Studio's hotend-page command
    // How long a Moonraker command may take: a filament load or unload runs for minutes and the
    // printer answers the script only when it is done.
    int         timeout_s { 15 };
    // An Elegoo SDCP printer (kind "elegoo"): the command and its Data, sent over the hub's own
    // connection to the printer at sdcp_host (ElegooSdcpMonitor).
    std::string    sdcp_host;
    int            sdcp_cmd { -1 };
    nlohmann::json sdcp_data;
    // An Elegoo Centauri Carbon 2 (kind "elegoo", cc2 true): the MQTT method sent over the hub's own
    // connection to sdcp_host (ElegooCc2Monitor), with the device's access code.
    bool           cc2 { false };
    int            cc2_method { -1 };
    std::string    cc2_token;
    // skip_objects: the objects, in the printer's own spelling, that `script` excludes (a Bambu
    // printer: the identify_ids, as strings here and as the numbers command_task_partskip sends).
    std::vector<std::string> skip_ids;
    std::vector<int>         skip_int_ids;
};

struct Sink
{
    std::function<void(int percent, const std::string& text)>                            progress;
    std::function<void(bool ok, const std::string& error, const nlohmann::json& result)> done;
};

// GUI thread. Validates the request against the printer's own state and composes the command.
// {200, ""} with `out` filled, or an HTTP status and an error text for the phone.
std::pair<int, std::string> prepare(const Request& req, std::shared_ptr<Prepared>& out);

// Worker thread. Sends the command (or, on a dry run, does not) and watches what the printer does;
// reports through the sink and always ends with sink.done.
void run(std::shared_ptr<Prepared> p, Sink sink);

// GUI thread. What GET /api/printers adds for the control buttons of one Bambu printer:
// can_pause / can_resume / can_stop, print_status, the current stage and the print error, and the
// native controls: `controls` (DeviceControls::to_json - heaters with limits, speed level, chamber
// light, fans) and `ams` (every AMS unit with its side, humidity and trays).
//
// print_error is {code, message, job_id, has_details, actions[]} while one is reported and null
// otherwise. `actions` is the dialog's own button set for that code, resolved through the same
// hms_action table and the same resolver the desktop uses, each entry
// {id, verb, label, needs_job_id, needs_details, remote_safe} - so the hub page and the app draw
// what the desktop would draw, and know which of them they are allowed to press.
//
// `has_details` is true only while the printer's latest refused command left an action_json blob
// for this very code; the two actions with needs_details=true are remote_safe only then, which is
// the same rule needs_job_id follows.
void describe_bambu(MachineObject* m, nlohmann::json& p);

// describe_bambu's ams[]: one row per AMS unit {id, nozzle, side, type, name (a rack AMS only:
// "AMS 3H" / "AMS 3P"), humidity_level, humidity_pct, temp, trays[] {id, exists, type, sub_type,
// color, remain, active (the tray feeding the toolhead; only when true), can_load, can_unload,
// filament_why}}.
nlohmann::json ams_json(MachineObject* m);

// Whether a print host speaks Elegoo's SDCP (a Centauri Carbon 1 on "elegoolink"): its live state
// comes from the hub's persistent connection to it, not from a Moonraker probe. `printer_model` is
// the device's or preset's model; the Centauri Carbon 2 speaks MQTT instead and is left out.
bool speaks_sdcp(const std::string& host_type_key, const std::string& printer_model);
// The Centauri Carbon 2 / Centauri 2 on "elegoolink": its live state comes from the hub's MQTT
// connection to it (ElegooCc2Monitor).
bool speaks_cc2(const std::string& host_type_key, const std::string& printer_model);

// ---- skip objects v1 (SkipObjects.hpp), Moonraker printers: sm:<id>, host, connect (a ph:<id>
// device is read-only here: 501 unsupported) ----
//
// Unlike prepare(), both of these run on the request thread: they read the printer's exclude_object
// status fresh over HTTP (the GUI thread must not wait on the network) and only ask the GUI thread
// for the lists that live there. A Bambu printer (P1) is read from its MachineObject on the GUI
// thread and from the job's skip index entry (or archived file) on this one.

// action=skip_objects: every check of the contract's section 4, against that fresh reading, then the
// one /printer/gcode/script run() sends (or, on a dry run, does not). A refusal is
// {error, code, message} (SkipObjects::error_json).
SkipObjects::Refusal prepare_skip_objects(const Request& req, std::shared_ptr<Prepared>& out);

// GET /api/printers/{id}/objects: the 200 body (SkipObjects::objects_json) or the error.
struct ObjectsAnswer
{
    int         status { 200 };
    std::string body;
};
ObjectsAnswer objects(const std::string& printer);

// P1, Bambu printers (SkipObjects::Bambu): the job is found by what the printer's push says it runs,
// first in the skip index every Bambu send leaves, then in the G-code archive (cached per job). The command
// goes over the connection the PC already has, through MachineObject::command_task_partskip.
//
// describe_bambu() leaves the push it read in the row's BAMBU_SKIP_PUSH field (GUI thread); the
// request thread then answers the row's skip_objects with bambu_skip_row() - which may read the
// skip index or the archive - and removes the field.
constexpr const char* BAMBU_SKIP_PUSH = "_skip_objects_push";
nlohmann::json bambu_skip_row(const nlohmann::json& push);

// ---- the desktop's Skip objects window and buttons (SkipObjectsDialog.hpp) ----
//
// They go through the same calls as the phone: objects() for the list, the control route
// (RemoteAccess::monitor_skip_objects -> prepare_skip_objects -> run) for the skip, and for a button's
// state the same skip_objects a row of /api/printers carries.

// GUI thread: what a Bambu printer's push says, as bambu_skip_row(push_to_json(...)) answers from.
SkipObjects::Bambu::Push bambu_skip_push(MachineObject* m);
// Request / worker thread, never the GUI one: one printer's row skip_objects ({available, total,
// skipped} or {available false, reason, message}). A Moonraker printer (sm:<id>, host, connect; a
// ph:<id> device is read-only) is read fresh over HTTP; a Bambu one from its MachineObject (on the GUI
// thread) and the skip index.
nlohmann::json skip_row(const std::string& printer);

// Whether an action is one of the settings verbs (set_temp, set_speed, set_light, set_fan).
bool is_setting_verb(const std::string& action);
// load_filament / unload_filament.
bool is_filament_verb(const std::string& action);

// GUI thread. The action ids the desktop's error dialog would draw for this printer and this
// code: the shipped hms_action_<devtype>.json entry, StatusPanel's 0300-800x liveview special
// case, and resolve_print_error_actions' generic fallback - the one place that knows the whole
// rule, so the status JSON, the event payload and the control route's own check cannot disagree
// about what an error offers. Empty when there is no HMS query yet.
std::vector<int> resolved_print_error_actions(const std::string& dev_id, int print_error);

// A print-host entry of /api/printers that speaks Moonraker, and where to reach it. Collected on
// the GUI thread (the preset and the connected host live there), probed off it.
struct HostTarget
{
    std::string id;   // "host" | "connect" | "ph:<device id>"
    std::string base; // http://<address>, ready for /printer/...
    // A PrusaLink / PrusaConnect device is asked over its own REST API instead of Moonraker's,
    // with the credentials its preset holds (a Buddy board answers 401 to everything without
    // them). Empty host_type = ask as a Moonraker printer, which is what every other target is.
    std::string host_type;
    std::string auth_type, apikey, user, password;
    // What a person calls it (the device's alias), for the event watcher's notifications; empty =
    // the address. An Elegoo SDCP printer (host_type "elegoolink") has its bare host in `base`.
    std::string name;
    // "cc2" for an Elegoo Centauri Carbon 2 (host_type "elegoolink", bare host in `base`, its access
    // code in `apikey`); empty for everything else.
    std::string protocol;
};
void list_host_targets(std::vector<HostTarget>& out);

// Request thread, never the GUI one: ask each printer what it is doing and fill the same
// control fields into its entry of the printers array, plus the temperatures a Bambu entry carries
// (bed_temp, bed_target, nozzles) when the printer reports them. A printer that does not answer
// keeps its buttons off and gets no temperatures. Safe to call with an empty list.
// `demand`: somebody is looking (an Elegoo SDCP printer then connects; see ElegooSdcpMonitor).
void describe_hosts(const std::vector<HostTarget>& targets, nlohmann::json& printers, bool demand = false);

} // namespace RemoteControl
} // namespace GUI
} // namespace Slic3r
