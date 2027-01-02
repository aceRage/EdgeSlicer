#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include <nlohmann/json.hpp>

#include "BambuSendDiagnosis.hpp"
#include "GcodeArchive.hpp"
#include "SnapmakerCloudRoute.hpp"
#include "SnapmakerLan.hpp"
#include "slic3r/Utils/ElegooCanvasMapping.hpp"
#include "slic3r/Utils/PrintHost.hpp"
#include "slic3r/Utils/PrintHostDevices.hpp"
#include "slic3r/Utils/bambu_networking.hpp"

namespace Slic3r {
class MachineObject;
namespace GUI {

// Sending a sliced plate to a printer for the phone / agent API (RemoteAccess), without any of the
// desktop's dialogs. It composes exactly what SelectMachineDialog + PrintJob (upload and print),
// SendToPrinterDialog + SendJob (upload only) and the print-host / Snapmaker branch of
// Plater::send_gcode_legacy would send, so a phone send looks like a desktop send to the printer.
namespace RemoteSend {

struct Request
{
    int         plate { -1 };
    std::string printer;           // a Bambu dev_id, "host" (the printer preset's print host) or
                                   // "connect" (the Snapmaker connected on the PC's Device tab)
    std::string mode;              // "upload" | "print"
    bool        confirm { false }; // mode=print needs it: the phone asks the person first
    bool        force { false };   // send although the printer's model differs from the sliced profile
    bool        dry_run { false }; // everything but the upload / print command (SNORCA_SEND_DRYRUN=1 forces it)
    // Bambu options; -1 = the desktop's remembered choice (AppConfig section "print").
    int         bed_leveling { -1 }, flow_cali { -1 }, vibration_cali { -1 }, timelapse { -1 }, use_ams { -1 };
    std::string name;              // print host: the file name on the printer (default: the export name)
    // Snapmaker over the LAN: which toolhead prints which of the file's filaments,
    // "<filament>:<toolhead>,..." (0-based). Empty = the auto-match the printer's own app makes.
    std::string mapping;
    // Snapmaker over the LAN: "unload the filaments this print used when it ends". Empty = the
    // printer preset's own unload_filaments_at_end (or, for a reprint, what the archived send did);
    // "1"/"0" overrides it for this send only, the way the desktop send dialog's checkbox does.
    std::string unload_at_end;
    // Stage 2 (a reprint): the G-code archive record whose bytes are the payload. Set by
    // /api/archive/{id}/send only; a plate send leaves it empty.
    std::string record;
    // A Bambu reprint: which AMS slot feeds each of the job's filaments,
    // "<filament>:<ams_id>-<slot_id>,..." (0-based filament). Empty = the send dialog's automatic
    // mapping (BambuSendMapping); the preview (/api/archive/{id}/preview) hands out that mapping in
    // this form, and the phone sends it back, edited or not.
    std::string ams_mapping;
    // Bambu two-nozzle printers: nozzle offset calibration (-1 = the desktop's remembered choice).
    int         nozzle_offset_cali { -1 };
    // slice_v1: a plate send's preview (POST /api/plates/{i}/send/preview). prepare() then only
    // works out what a send would do: it records nothing (no "last used" device) and does not
    // switch the plate the PC shows.
    bool        preview { false };
    // A Bambu preview: select and connect the printer to read its AMS live (live=1). Without it the
    // preview uses only what the PC already holds for that printer (SliceV1::CachedPrinter).
    bool        live { false };
    // Work List PR 5: a queued job's send (prepare_from_payload). Its id, and the plate input
    // fingerprint it was made from (plate print history is recorded only when the open project has
    // exactly one plate with that fingerprint).
    std::string worklist_job;
    std::string worklist_input_hash;
    // Work List PR 11: `mapping` is what was chosen when the job was queued and may leave filaments out
    // (SnapmakerLan::complete_mapping fills them in). The confirm sheet's own mapping never does.
    bool        complete_mapping { false };
    // Work List PR 8b: an automatic start (the scheduler's ticket, trigger "auto"). For a Bambu
    // printer the window must already have the printer selected and connected (nothing is selected),
    // the send must be LAN-only start_local_print, and BambuReprint::auto_start_refusal() must pass
    // against what the hub verified: `worklist_verified` (the ticket's overrides.verified) and the
    // job's colour policy.
    bool           worklist_auto { false };
    nlohmann::json worklist_verified = nlohmann::json::array();
    bool           worklist_colour_ignore { false };
    // Work List PR 12: a U1 whose LAN card does not answer may be reached through the Device tab's
    // Snapmaker cloud session (SnapmakerCloudRoute): the confirm sheet, which says so, and the start it led
    // to. Never an automatic start.
    bool           allow_cloud { false };
    // Work List: the warnings the person ticked "Start anyway" for on the confirm sheet, by id
    // (BambuReprint::Request::accepted_warnings). Never an automatic start, never a phone's.
    std::vector<std::string> accepted_warnings;
};

// prepare_from_payload(): the way to the printer is gone (another printer on the Device tab, the session
// lost). Nothing was sent; the job goes back to Waiting.
constexpr int PREPARE_ROUTE_GONE = 423;
// prepare_from_payload(): a warning a person may overrule came up that the Start did not accept. Nothing was sent;
// the job goes back to Waiting, and the next Start's sheet shows the warning.
constexpr int PREPARE_NEEDS_PERSON = 428;

// Everything prepare() worked out on the GUI thread; run() only performs the transfer.
struct Prepared
{
    std::string kind;              // bambu | printhost | connect
    std::string mode;              // upload | print
    int         plate { -1 };
    bool        dry_run { false };
    std::string printer_id, printer_name;
    // Bambu (the network plugin)
    BBL::PrintParams params {};
    std::string      call;                          // the NetworkAgent function the desktop would call
    bool             verify_access_code { false };  // PrintJob's tiny upload that proves IP + access code first
    bool             lan_fallback_to_cloud { false };
    BambuLanSkip     lan_skip { BambuLanSkip::None }; // call is start_print because the LAN route could not run
    int              print_error_before { 0 };      // the printer's error code before the send
    // Print host (Moonraker / OctoPrint / … and the connected Snapmaker)
    std::shared_ptr<PrintHost> host;
    PrintHostUpload  upload {};
    bool             two_step { false };            // upload with print=false, then printer.print.start over MQTT
    // One of this printer model's devices (<datadir>/hub/print_host_devices.json), when the target
    // was "ph:<id>" rather than the preset's own address. Empty for the plain "host" target.
    std::string      device_id, model_key;
    // A print on a Moonraker print host that may be a QIDI with a QIDI Box: run() asks the printer
    // (PrintHostDevices::probe) and starts the print only with a complete material-first Box
    // mapping sent first (qidi_send_policy), never on the printer's stale value_t<n>. The filaments
    // are file_filaments below; qidi_model_box: the target's printer_model can carry a Box, so an
    // unreadable printer is refused the start rather than started blind.
    bool                     qidi_guard { false };
    bool                     qidi_model_box { false };
    PrintHostDevices::Device qidi_device {};
    // A print on an Elegoo Centauri Carbon 1 (Elegoo Link): run() reads the printer first (its
    // status and CANVAS, over the hub's on-demand SDCP connection), refuses a busy printer before
    // anything is uploaded, and maps the filaments to CANVAS trays the way the desktop dialog does
    // (the remembered tray, else the closest colour; ElegooCanvasMapping::plan_unattended_send).
    // canvas_mapping: filament -> tray position the request named (-1 = as sliced); empty = auto.
    bool                                           canvas_guard { false };
    PrintHostDevices::Device                       canvas_device {};
    std::vector<ElegooCanvasMapping::UsedFilament> canvas_used;
    std::map<int, int>                             canvas_mapping;
    // Snapmaker over the LAN (Moonraker HTTP): no host object, just the printer and the mapping.
    SnapmakerLan::Device                    lan {};
    std::string                             lan_filename;
    std::vector<SnapmakerLan::FileFilament> file_filaments;
    std::vector<int>                        mapping;      // toolhead per project filament, -1 = unused
    std::vector<SnapmakerLan::Toolhead>     toolheads;
    // Work List PR 12: through the Snapmaker cloud instead, on this very session.
    bool                                          cloud { false };
    std::string                                   cloud_serial, cloud_note;
    std::shared_ptr<SnapmakerCloudRoute::Session> cloud_session;
    // The desktop's send through the Snapmaker account (U1AccountSend): where the file is stored (unset: the account the
    // Device tab is signed in to), and the last question before it leaves this PC: true = the printer answers at its
    // address (`lan`), so it goes there instead, over the LAN and as any LAN send; a text in `refusal` ends the send.
    std::shared_ptr<SnapmakerCloudRoute::Storage> cloud_storage;
    std::function<bool(std::string& refusal)>     lan_is_back;
    // A Work List job through the account's own connection: where its file goes. Unset: the Device tab's (live_storage).
    std::shared_ptr<SnapmakerCloudRoute::Storage> cloud_job_storage;
    // The printer preset's unload_filaments_at_end, for a Snapmaker tool changer. The flag cannot
    // ride in the G-code (the firmware refuses print_task_config commands while it is printing),
    // so it goes with the print start as END_UNLOAD_FILAMENT.
    bool                                    unload_at_end { false };
    // Whether this printer can do it at all (is_snapmaker_toolchanger). The send sheet shows its
    // toggle only when it can, and the dry run reports both so the sheet needs no second request.
    bool                                    unload_supported { false };
    // Leveling, flow calibration and time-lapse for this print of a Snapmaker: the send dialog's ticks, or the Work
    // List job's options. All off unless asked for.
    SnapmakerLan::PrintPreferences          preferences {};
    // Ultra: what the G-code archive records about this send, gathered on the GUI thread by
    // prepare() so run() only has to copy the file it uploaded.
    GcodeArchive::Meta archive_meta;
    // Stage 2: this send replays an archived record. Its bytes are already in the archive, so
    // run() neither archives them again nor deducts filament for a plate that is not loaded.
    bool        from_record { false };
    std::string record_id;
    // A reprint to a printer that still holds the file (the same name, the same size): start it
    // where it is instead of uploading it again. Snapmaker over the LAN only.
    bool        reuse_remote { false };
    // Stage 1d: after a successful send, ask Spoolman to deduct this plate's filament the way the
    // desktop's own send path does. Decided on the GUI thread in prepare(), where the preference
    // and the Spoolman URL can be read; run() only fires it.
    bool        spoolman_deduct { false };
    // Plate print history: the id of the entry archive_sent() recorded, so a print start that
    // follows an upload (a two-step host send, a Snapmaker LAN start) can upgrade it.
    std::string history_uid;
    // Work List PR 5: this send is a queued job's (its id). Like a reprint (from_record) its bytes
    // are a file kept on this PC, never the plater's; unlike one there is no archive record yet:
    // archive_sent() archives it with source "worklist", and records plate history only for the
    // matching open plate (`plate`, -1 when none).
    std::string worklist_job;
    // The desktop's send to a U1 added by IP address (U1LanSend), the same transfer with the person at the PC:
    // asked between the steps and during the upload, true ends the send; asked right before the start, a text
    // refuses it. Both unset for the phone and the Work List.
    std::function<bool()>        cancelled;
    std::function<std::string()> before_start;
    // The plate print history's connection for a send of the open project.
    std::string history_connection { "phone_hub" };
    // false: no archive copy and no plate print history (the tests, which run without the app).
    bool        records { true };
    // How long a Snapmaker is given between two looks after the start (the tests do not wait that long).
    int         look_every_ms { 1500 };
};

struct Sink
{
    std::function<void(int percent, const std::string& text)>                              progress;
    std::function<void(bool ok, const std::string& error, const nlohmann::json& result)>   done;
};

#ifdef EDGE_PYTHON_PLUGINS
// Plugin lifecycle events for a phone send (EDGE_PYTHON_PLUGINS builds only; an OFF build has
// neither the declarations nor the events). Orca's names: a Bambu print is a PrintJob, a Bambu
// upload a SendJob, everything else (Moonraker, Elegoo, FlashForge, OctoPrint, the Snapmaker on
// the LAN) an Upload, as PrintHostJobQueue fires them for a desktop send. A dry run fires nothing:
// nothing leaves the PC.
struct LifecyclePlan
{
    bool        fire { false };
    int         started { 0 };  // a Slic3r::LifecycleEvent
    int         finished { 0 }; // a Slic3r::LifecycleEvent
    std::string name;           // the file or job name, never a path
    std::string device_id;      // the printer id the phone named (a Bambu dev_id, "host", "ph:<id>", "sm:<id>")
    std::string source;         // "phone_hub:bambu", "phone_hub:print_host:Moonraker", "phone_hub:snapmaker_lan" (+ ":reprint")
};
LifecyclePlan lifecycle_plan(const Prepared& p);
// `sink` with the plan's Started fired now and its Finished fired on the first done() (Ok or
// Error, the error text with URL credentials and query strings masked). Never throws.
Sink with_lifecycle_events(const Prepared& p, Sink sink);
#endif

// GUI thread, first. A Bambu printer other than the selected one is selected (and so connected)
// like picking it in the dialog's combo box; `wait` then says the caller should give its status
// (SD card, connection) a moment to arrive before prepare(): the GUI thread must not block for it.
// Anything else returns {200, ""} with wait = false. Errors as prepare().
std::pair<int, std::string> preselect(const Request& req, bool& wait);
// GUI thread. True once the printer's connection and status have arrived (or it is not a Bambu one).
bool printer_ready(const std::string& printer);

// GUI thread. Validates the request against the plater and the printer, exports the plate file the
// way the desktop does and composes the parameters. {200, ""} with `out` filled, or an HTTP status
// and an error text for the phone.
std::pair<int, std::string> prepare(const Request& req, std::shared_ptr<Prepared>& out);

// Stage 2, a reprint: the same Prepared, filled from a G-code archive record instead of from the
// plater. There is no plate and no project - the archived bytes are the payload and the sidecar is
// the memory - so nothing is re-sliced and no project has to be open. Any thread but the GUI one:
// it talks to the printer, and only steps onto the GUI thread for the printer preset. Errors as
// prepare(), plus 409 when the record's file is gone or the target printer is of another kind.
std::pair<int, std::string> prepare_from_record(const Request& req, std::shared_ptr<Prepared>& out);

// Work List PR 5: the same as prepare_from_record(), for a payload that is not (yet) an archive
// record - a queued job's frozen file. `payload` carries the file (path, file, size) and its
// sidecar (WorkListDispatch::payload_sidecar: the target printer, filaments, mapping, nozzles); its
// id stays empty. req.worklist_job must be set. Never reuses a file already on the printer, never
// writes a reprint note. Any thread but the GUI one.
std::pair<int, std::string> prepare_from_payload(const Request& req, const GcodeArchive::Record& payload, std::shared_ptr<Prepared>& out);
// The Work List's confirm sheet for that payload: for a Bambu printer the reprint preview
// (preview_record's sheet: the printer is selected, which connects it, as the send dialog does);
// for the rest the plate send preview's sheet (toolheads, CANVAS, QIDI Box, or "none"). Nothing is
// sent. Any thread but the GUI one.
std::pair<int, std::string> preview_payload(const Request& req, const GcodeArchive::Record& payload, nlohmann::json& out);

// A Bambu reprint's mapping sheet, before anything is sent: the record's job read back from its
// .gcode.3mf, the target printer selected (and so connected, as picking it in the send dialog
// does) and matched the way prepare_from_record() would send it - the proposed AMS slot per
// filament, the printer's slots, the print options with their defaults, and what stands in the way.
// `out` is that JSON. Any thread but the GUI one. Errors as prepare_from_record(): a printer that
// cannot take the job at all (offline, busy, another model or nozzle, no storage) is a 409 with
// the reason; mapping problems are not errors - they are in the preview, with can_send false.
std::pair<int, std::string> preview_record(const Request& req, nlohmann::json& out);

// slice_v1 (feature slice_send_preview): a plate send's mapping sheet, before anything is sent -
// for a Bambu printer the reprint preview's checks and AMS mapping over the plate's own exported
// .gcode.3mf (the same file a send uploads), for a Snapmaker U1 its toolheads, for an Elegoo CANVAS
// and a QIDI Box the slot send policy's reading of the printer (read, never written; a Box is
// "none" with its slots shown read-only), and "none" for the rest. `out` is the JSON (RemoteSliceV1::sheet_json + printer, plate, mode, options...).
// Any thread but the GUI one. Refusals as prepare(): 4xx with the reason; mapping problems are in
// the sheet with can_send false.
std::pair<int, std::string> preview_plate(const Request& req, nlohmann::json& out);

// Which send path a printer id names, without asking anything: "sm:<id>" snapmaker, "host" and
// "ph:<device>" printhost, "connect" connect, anything else a Bambu serial.
std::string printer_kind_of(const std::string& id);
// The filaments of an archive record's sidecar, as a Snapmaker send maps them.
std::vector<SnapmakerLan::FileFilament> file_filaments_of_record(const nlohmann::json& sidecar);

// Worker thread. The upload / print start (or the dry run); reports through the sink and always
// ends with sink.done.
void run(std::shared_ptr<Prepared> p, Sink sink);

// The desktop's send to a U1 added by IP address, through the same code. U1LanSend asks the printer first.
// GUI thread. The plate's filaments as a Snapmaker send maps them: the project's, and which tool each prints on.
std::vector<SnapmakerLan::FileFilament> plate_filaments(int plate);
// GUI thread; asks the printer nothing. `mode` upload | print; `mapping` a toolhead per project filament, -1 = none.
std::shared_ptr<Prepared> prepare_by_ip(const SnapmakerLan::Device& printer, int plate, const std::string& mode, const std::string& file_name,
                                        const std::vector<int>& mapping, bool unload_at_end,
                                        const SnapmakerLan::PrintPreferences& preferences = {});
// Every send to a Snapmaker (run() and run_on_lan()) goes through U1SendGate first. A send it turns away ends with
// result["gate"] = true and nothing sent. A start the printer did not confirm ends with result["start_in_doubt"] = true,
// unless the printer is seen printing the file; it is never sent again.
// Worker thread. The transfer to a LAN Snapmaker alone: the plug-in events are the caller's (the print-host queue's).
void run_on_lan(std::shared_ptr<Prepared> p, Sink sink);

// GUI thread. The file name the desktop's own export gives a plate ("<project>_plate_2.gcode"),
// for any plate, without making it the current one on the PC. `plate` out of range = the current
// plate; an empty extension gives the bare name.
std::string export_name_for(int plate, const std::string& extension);

// GUI thread. What /api/printers adds for the send UI: a Bambu machine's send capabilities and
// option defaults, and the print-host / connected-Snapmaker entries. `plate` says which plate the
// `upload_name` defaults are for (-1 = the current one).
void describe_bambu(MachineObject* m, nlohmann::json& p);
void list_hosts(nlohmann::json& printers, int plate = -1);
// The upload name a Snapmaker over the LAN gets for `plate` (always the plate's G-code, whatever
// the preset's vendor). GUI thread; the LAN listing itself happens off it.
std::string lan_upload_name(int plate = -1);

} // namespace RemoteSend
} // namespace GUI
} // namespace Slic3r
