#ifndef slic3r_GUI_SkipObjects_hpp_
#define slic3r_GUI_SkipObjects_hpp_

// Skipping objects in a running print from the companion app (skip objects v1, P0: Moonraker
// printers). The contract is ~/edgebuild-mac/handoff/skip_objects_v1_contract.md; its fixtures are
// copied into tests/slic3rutils/skip_objects_v1/ and pinned by skip_objects_tests.cpp.
//
//   * GET /api/printers: each row gains `skip_objects` ({available, total, skipped} or
//     {available false, reason, message});
//   * GET /api/printers/{id}/objects: the objects of the running print, with outlines, from
//     Klipper's `exclude_object` status;
//   * POST /api/printers/{id}/control action=skip_objects&ids=A,B&confirm=1[&dry_run=1]: one
//     /printer/gcode/script with an EXCLUDE_OBJECT NAME=<id> line per object.
//
// P1 adds Bambu printers, for jobs EdgeSlicer sent (namespace Bambu at the end of this file); P2 fetches
// the file of a Bambu print EdgeSlicer did not send from the printer itself (SkipObjectsFetch.hpp).
//
// This file is the part that needs neither wx, the device lists nor the network, so it is unit
// tested on its own: parsing the Moonraker status, the display names, every check the skip makes,
// the script and the JSON. RemoteControl is the glue that finds the printer, reads it and sends.
//
// Where the ids come from: GCode.cpp's get_instance_name labels every instance
// "<object>_id_<n>_copy_<m>" (EXCLUDE_OBJECT_DEFINE NAME=..., with "Exclude objects" on for Klipper),
// and Klipper upper-cases the name, so the printer reports "<OBJECT>_ID_<N>_COPY_<M>".

#include <nlohmann/json.hpp>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace SkipObjects {

// What the /pair feature list carries for this feature.
constexpr const char* PAIR_FEATURE = "printer_skip_objects";

// The objects a /printer/objects/query adds for this feature (after "print_stats&").
std::string moonraker_query();

// ---- the printer's answer ------------------------------------------------------------------------

struct Point
{
    double x { 0 }, y { 0 };
};

struct Object
{
    std::string        id;                   // the printer's own name, as Klipper reports it
    bool               has_center { false };
    Point              center;
    std::vector<Point> polygon;              // empty when the print was sliced without outlines
};

struct State
{
    // The answer carried Klipper's exclude_object status (the module is configured). False for a
    // printer without it: Klipper leaves the object out of the answer or answers it empty.
    bool                     supported { false };
    std::vector<Object>      objects;        // the printer's order
    std::vector<std::string> excluded;       // excluded_objects
    std::string              current;        // current_object ("" = none)

    bool is_excluded(const std::string& id) const; // case-insensitive, as every id comparison here
    int  skipped_count() const;                    // objects of the list that are excluded
};

// `status` is result.status of a /printer/objects/query answer.
State parse_status(const nlohmann::json& status);

// The bed, top-down: toolhead.axis_minimum / axis_maximum in x and y.
struct Bed
{
    bool  known { false };
    Point min, max;
};
Bed            parse_bed(const nlohmann::json& status);
// The bounds of a bed shape (the printer preset's printable_area), for a printer that reports no
// axis limits. Unknown for fewer than three points or no area.
Bed            bed_from_shape(const std::vector<Point>& shape);
// {"min": [x, y], "max": [x, y]}, or null.
nlohmann::json bed_json(const Bed& bed);

// The print_stats states in which objects can be skipped: printing and paused.
bool is_printing_state(const std::string& state);

// ---- display names ---------------------------------------------------------------------------------

// "<base>_ID_<n>_COPY_<m>" at the end of `id` (case-insensitive). False when it does not end that way
// or the base is empty.
bool                     parse_label(const std::string& id, std::string& base, long long& object_id, long long& copy);
// "BENCHY_3DBENCHY" -> "Benchy 3dbenchy": `_` to spaces (runs collapsed, ends trimmed), and each word
// title-cased (first letter upper, the rest lower; bytes outside ASCII are left as they are).
std::string              title_words(const std::string& base);
// One name per id, same order. The base, title-cased; the second and later copies of one object
// (same base and same _ID_<n>), in copy order, get " (2)", " (3)", ...; an id that does not parse is
// its own name.
std::vector<std::string> display_names(const std::vector<std::string>& ids);

// ---- answers ----------------------------------------------------------------------------------------

// The hub's wording: the app shows `message` as is.
namespace Msg {
constexpr const char* NOT_PRINTING   = "Nothing is printing.";
constexpr const char* LABELS_OFF     = "This print was sliced without object labels, so its objects can't be skipped. "
                                       "Turn on \"Exclude objects\" (Klipper) or \"Label objects\" when slicing.";
constexpr const char* NOT_YET        = "Skipping objects on Bambu printers comes in a later update.";
constexpr const char* NO_MODULE      = "This printer can't skip objects: its Klipper configuration has no [exclude_object] section.";
constexpr const char* NOT_KLIPPER    = "Skipping objects works on Klipper (Moonraker) printers only.";
constexpr const char* NOT_ON_LAN     = "Skipping objects needs the printer on the local network.";
constexpr const char* LOGIN_REQUIRED = "This printer requires a login for its LAN API, so its objects can't be skipped from here.";
constexpr const char* OFFLINE        = "The printer is offline.";
constexpr const char* READ_ONLY      = "Objects can't be skipped on this printer from here.";
constexpr const char* NO_IDS         = "Pick at least one object to skip.";
constexpr const char* BAD_ID         = "That isn't an object id this printer reported.";
constexpr const char* CONFIRM        = "Skipping objects can't be undone, so the request needs confirm=1.";
constexpr const char* WOULD_SKIP_ALL = "That would skip every object left. Use Stop instead.";
} // namespace Msg

// A refusal: the HTTP status, the code (`error`) and the message. status 0 = no refusal.
struct Refusal
{
    int         status { 0 };
    std::string code;
    std::string message;
    bool        refused() const { return status != 0; }
};
Refusal        refuse(int status, const std::string& code, const std::string& message);
// {"error": code, "code": status, "message": message}
nlohmann::json error_json(const Refusal& r);

// The row field of GET /api/printers.
nlohmann::json available_json(int total, int skipped);
nlohmann::json unavailable_json(const std::string& reason, const std::string& message);
// A Moonraker printer that answered: not_printing, unsupported (no exclude_object), labels_off
// (printing with no objects), else available with the counts.
nlohmann::json row_json(const std::string& state, const State& s);

// A print-host device of any printer model's list (`ph:<id>`) is read-only here, as it is for pause /
// resume / stop and the settings verbs: its row is unsupported (Msg::READ_ONLY), and GET /objects and
// action=skip_objects answer 501 unsupported. sm:<id>, host and connect can skip objects.
bool           read_only_target(const std::string& printer_id);
// 501 unsupported for a read-only target, else no refusal.
Refusal        target_refusal(const std::string& printer_id);
// The row field for a Moonraker print host that answered: read-only for ph:<id>, else row_json.
nlohmann::json host_row_json(const std::string& printer_id, const std::string& state, const State& s);

// ---- GET /api/printers/{id}/objects -----------------------------------------------------------------

// Whether the route answers 200 for this reading: 501 unsupported without the module, 409 labels_off
// while printing with no objects. Not printing is a 200 with can_skip false.
Refusal        objects_refusal(const std::string& state, const State& s);
// The 200 body. `printer` is {id, name, kind}.
nlohmann::json objects_json(const nlohmann::json& printer, const std::string& state, const State& s, const Bed& bed);

// The instance API path after "/api": "/printers/{id}/objects". `printer` is the id segment as it
// arrived, still percent-encoded. False for every other path.
bool match_route(const std::string& path, std::string& printer);

// ---- POST .../control action=skip_objects ----------------------------------------------------------

// An id as a request may carry it. The contract's pattern is [A-Za-z0-9_]+, but an object's label
// keeps what GCode.cpp's sanitize_instance_name leaves of its name, and an object loaded from
// "3DBenchy.stl" is labelled 3DBENCHY.STL_ID_0_COPY_0 - so this admits any 1..255 bytes without
// whitespace, control characters or the G-code comment starters ';' and '#'. What reaches the
// printer is in any case only a name the printer itself listed (check_against).
bool                     valid_id(const std::string& id);
// The comma-separated list, split and trimmed; empty pieces kept (so "A,,B" fails valid_id).
std::vector<std::string> split_ids(const std::string& csv);
// The checks that need no printer: 400 bad_ids (no ids, too many, or one that fails valid_id) and
// 400 confirm. `ids` receives the ids, duplicates (case-insensitive) dropped.
Refusal                  check_form(const std::string& ids_csv, bool confirm, std::vector<std::string>& ids);
// The checks against a fresh reading, in this order: 501 unsupported, 409 not_printing,
// 409 labels_off, 409 unknown_object, 409 already_skipped, 400 would_skip_all. `out` receives the
// ids in the printer's own spelling, request order.
Refusal                  check_against(const std::vector<std::string>& ids, const std::string& state, const State& s,
                                       std::vector<std::string>& out);
// The G-code: "EXCLUDE_OBJECT NAME=<id>" per id, joined by "\n".
std::string              script(const std::vector<std::string>& ids);
// The form of action=skip_objects as the contract has a client send it: "action=skip_objects&ids=
// <id>,<id>&confirm=1[&dry_run=1]", each id percent-encoded as UTF-8 (unreserved A-Za-z0-9-._~ kept).
// The desktop's Skip objects window posts exactly this to the control route the phone uses.
std::string              control_form(const std::vector<std::string>& ids, bool dry_run = false);

// ---- the shared calls --------------------------------------------------------------------------------
//
// What GET /objects, action=skip_objects and a row's skip_objects do once RemoteControl has found the
// printer. The phone's routes and the desktop's Skip objects window both go through
// RemoteControl::objects(), prepare_skip_objects() and skip_row(), which call these; the printer's
// own read is passed in, so the order of the checks and every answer are the same for both and are
// tested without a printer.

// A Moonraker printer's fresh reading: print_stats.state, exclude_object and the bed.
struct Reading
{
    std::string state;
    State       skip;
    Bed         bed;
};
// Reads the printer. A refusal (409 offline, 502 printer_error) is answered as it is.
using ReadFn = std::function<Refusal(Reading& out)>;

// GET /objects: the read, objects_refusal, then objects_json. `printer` is {id, name, kind}.
struct Answer
{
    int            status { 200 };
    nlohmann::json body;
};
Answer         objects_call(const nlohmann::json& printer, const ReadFn& read);
// action=skip_objects after check_form: the read, then check_against. `reading` is what the command is
// composed from (status_before), `named` the ids in the printer's spelling.
Refusal        skip_call(const std::vector<std::string>& ids, const ReadFn& read, Reading& reading, std::vector<std::string>& named);
// A row's skip_objects for one printer: `target` is what finding it answered (a ph:<id> device's 501,
// a cloud connect's 501, a printer that is gone), else the read and host_row_json.
nlohmann::json row_call(const std::string& printer_id, const Refusal& target, const ReadFn& read);
// A refusal as a row's skip_objects: the reasons a row knows keep their code and message; anything else
// (no answer, an answer that isn't Moonraker's, a printer that is gone, a busy slicer) is offline, as
// /api/printers says for a printer its status poll could not read.
nlohmann::json row_of_refusal(const Refusal& r);

// ==== P1: Bambu printers, for jobs EdgeSlicer sent ===================================================
//
// The protocol, from Bambu Studio's own "Part Skip" (protocol facts only; DeviceManager.cpp,
// PartSkipDialog.cpp, SkipPartCanvas.cpp, StatusPanel.cpp on bambulab/BambuStudio master):
//   * the command: {"print": {"command": "skip_objects", "obj_list": [<identify_id>, ...],
//     "sequence_id": "<n>"}}, the ids JSON integers, published with QoS 1. Only the ids newly picked
//     go out; skipping every object left is a Stop there (and refused here);
//   * the printer reports the objects it has skipped as print.s_obj, an array of integer
//     identify_ids, in its push_status; nothing in the push names the object printing now;
//   * the printer says it can do it with bit 49 of print.fun (a hex string; the new-format push that
//     also carries cfg / aux / stat): X1 Carbon from firmware 01.09.02.12, H2D from 01.02.00.00 (Bambu
//     Studio 02.02.00.60's notes); every other model only as its firmware reports the bit;
//   * the objects and ids are the plate's <object identify_id name skipped> entries in
//     Metadata/slice_info.config, which also says label_object_enabled; Bambu Studio refuses a plate
//     with more than 64 objects;
//   * the plate printing is print.plate_idx in the push when the firmware sends it.
//
// The ids on the wire are the identify_ids as decimal strings ("42"). The objects come from the
// .gcode.3mf EdgeSlicer sent: their names from slice_info, their outlines from the plate's G-code (the
// convex hull of every extrusion between "; start printing object, unique label id: <id>" and its stop
// line, in bed millimetres). A sliced job's 3MF carries no meshes (SaveStrategy::SkipModel), so the
// G-code is the exact footprint there is. Every Bambu send keeps a small skip index of them (below),
// whatever the G-code archive setting; a send the index does not know is looked up in the archive.
namespace Bambu {

constexpr int    FUN_BIT_PARTSKIP = 49;
constexpr size_t MAX_OBJECTS      = 64;

namespace Msg {
constexpr const char* NOT_FROM_EDGESLICER = "Skipping objects on this Bambu printer works for prints sent from EdgeSlicer.";
constexpr const char* UNSUPPORTED = "This printer's firmware doesn't support skipping objects. Update the printer's firmware and "
                                    "try again.";
constexpr const char* TOO_MANY    = "This plate has more than 64 objects. Bambu printers can only skip objects on plates with up "
                                    "to 64.";
constexpr const char* NOT_CONNECTED = "The PC isn't connected to this printer. Open it once on the PC's Device tab and try again.";
constexpr const char* JOB_UNREADABLE = "The file EdgeSlicer sent for this print can't be read, so its objects can't be skipped from here.";
} // namespace Msg

// ---- the printer's push (DeviceManager parses with these) ----

// Bit 49 of the push's "fun" hex string.
bool           partskip_flag(const std::string& fun);
// print.s_obj: false when this push carries none (the last one stands), else `out` is its ids.
bool           parse_s_obj(const nlohmann::json& print, std::vector<int>& out);
// print.plate_idx (a number or a numeric string), 1-based; -1 when absent or not a plate.
int            plate_from_push(const nlohmann::json& print);
// ".../plate_3.gcode" -> 3; -1 for any other name.
int            plate_from_gcode_file(const std::string& gcode_file);
// The command, exactly as Bambu Studio's Part Skip sends it.
nlohmann::json skip_command(const std::vector<int>& ids, const std::string& sequence_id);

// What the hub knows of a Bambu printer: a snapshot of its MachineObject, taken on the GUI thread.
struct Push
{
    std::string      dev_id, name;
    bool             found { false };
    bool             online { false };
    bool             connected { false };   // the PC's MQTT link is up and, in LAN mode, has the access code
    bool             supported { false };   // fun bit 49
    std::string      print_status;          // RUNNING | PAUSE | FINISH | ...
    std::string      subtask_name, gcode_file;
    int              plate { -1 };          // 1-based; -1 unknown
    std::vector<int> skipped;               // s_obj
};
nlohmann::json push_to_json(const Push& p);
Push           push_from_json(const nlohmann::json& j);
// RUNNING or PAUSE: Bambu Studio's Part Skip is offered while a print runs or is paused.
bool           is_printing(const Push& p);

// ---- the archived job ----

struct SliceObject
{
    int         identify_id { 0 };
    std::string name;
    bool        skipped { false }; // skipped="true" in the file
};
struct SlicePlate
{
    int                      index { -1 }; // 1-based, as the file says
    bool                     label_objects { false };
    std::vector<SliceObject> objects;
};
// Metadata/slice_info.config. Empty when it does not parse.
std::vector<SlicePlate> parse_slice_info(const std::string& xml);
// The bed of Metadata/project_settings.config: the bounds of its printable_area ("0x0", "256x0", ...).
Bed                     bed_from_project_settings(const std::string& json_text);

// The objects' footprints in a plate's G-code: fed in pieces, as it is unpacked.
class Footprints
{
public:
    Footprints();
    ~Footprints();
    Footprints(const Footprints&)            = delete;
    Footprints& operator=(const Footprints&) = delete;
    void feed(const char* data, size_t size);
    // Ends the last line. hulls() is final after this.
    void finish();
    // Per identify_id, the convex hull (counter-clockwise, mm) of every extrusion inside its labels.
    std::map<int, std::vector<Point>> hulls() const;

private:
    struct Impl;
    Impl* m;
};
std::map<int, std::vector<Point>> footprints_of_gcode(const std::string& gcode);

struct Job
{
    std::string              error;   // the file could not be read (Msg::JOB_UNREADABLE)
    int                      plate { -1 };
    bool                     label_objects { false };
    std::vector<SliceObject> objects; // the plate's, the file's order
    Bed                      bed;
    bool                     has_footprints { false };
    std::map<int, std::vector<Point>> footprints;
    // The names are already the display names (a skip index entry stores them so): copy_names is
    // not applied again.
    bool                     display_names { false };
    // P2: set on a stand-in with no objects while the job is being fetched from the printer, or when
    // it could not be (SkipObjectsFetch.hpp): refusal() answers this instead of the job.
    Refusal                  unavailable;
};
// Reads a .gcode.3mf. `plate` the 1-based plate the printer runs, -1 = the file's only plate.
// `footprints`: also scan the plate's G-code (what /objects needs; a row does not).
Job load_job(const std::string& path, int plate, bool footprints);

// ---- the skip index ----
//
// Every Bambu send EdgeSlicer makes (the desktop's Print and Send, the phone's plate send and its
// reprint) leaves a few KB of JSON at <data_dir>/skip_index/<dev_id>/<time>_<hash>.json: who it went
// to, under which name, the plate, the bed and each object's identify_id, display name and outline.
// That is what a skip is answered from, so it works with the G-code archive off and never opens a 3MF.
// An entry older than INDEX_MAX_AGE_S goes, and at most INDEX_MAX_ENTRIES are kept in all, both
// enforced whenever one is written.

constexpr long long INDEX_MAX_AGE_S   = 7LL * 24 * 3600;
constexpr size_t    INDEX_MAX_ENTRIES = 200;

struct IndexEntry
{
    std::string dev_id;
    std::string sent_name;   // the name the printer was given ("Cube.gcode.3mf")
    std::string file;        // the sent file's own name
    int         plate { -1 }; // 1-based
    long long   time { 0 };   // unix seconds
    Job         job;          // display_names set, error empty
    std::string id;           // the entry's file stem (<time>_<hash>), set when read or written
    bool        fetched { false }; // P2: built from the printer's own copy of the file, not a send
};
nlohmann::json index_json(const IndexEntry& e);
// False when `j` is not an index entry (a newer version, a missing dev_id or objects).
bool           index_from_json(const nlohmann::json& j, IndexEntry& out);
// An entry for a job already read (load_job): the display names applied (copy_names), `plate` the
// 1-based plate when the job doesn't say. False for a job with an error or no printer.
bool           index_job(Job job, const std::string& dev_id, const std::string& sent_name, const std::string& file, int plate,
                         long long time, IndexEntry& out);
// The plates of a .gcode.3mf's Metadata/slice_info.config; empty when the file can't be read.
std::vector<SlicePlate> plates_of(const std::string& gcode_3mf);
// Reads the sent .gcode.3mf. False, with `error` set, when it can't be read.
bool           build_index(const std::string& gcode_3mf, const std::string& dev_id, const std::string& sent_name, int plate,
                           long long time, IndexEntry& out, std::string& error);
// The folder one printer's entries go to (the dev_id, made safe for a path); "" for an unusable id.
std::string    index_dir_name(const std::string& dev_id);
// Writes the entry under `root` and prunes (prune_index at the entry's time). Sets e.id. Never throws.
bool           write_index(const std::string& root, IndexEntry& e, std::string& error);
// Removes entries older than max_age_s before `now`, then the oldest beyond max_entries, under `root`.
// Returns how many went. Never throws.
size_t         prune_index(const std::string& root, long long now, long long max_age_s = INDEX_MAX_AGE_S,
                           size_t max_entries = INDEX_MAX_ENTRIES);
// One printer's entries, newest first. Files that don't parse are left out. Never throws.
std::vector<IndexEntry> read_index(const std::string& root, const std::string& dev_id);
// The newest entry for this printer whose name is the job's and whose plate is the push's when both are
// known, by match_record's rules. -1: none.
int            match_index(const Push& push, const std::vector<IndexEntry>& entries);

// The whole of a send's indexing, on the caller's thread: build_index then write_index. False (logged,
// never thrown) when anything fails; a send never depends on it.
bool           record_send_now(const std::string& root, const std::string& dev_id, const std::string& gcode_3mf,
                               const std::string& sent_name, int plate, long long time);
// What the send paths call once the printer took the file: copies the file aside (so the caller may
// delete or overwrite it straight away) and indexes the copy on a thread of its own. Returns at once
// and never throws; an error is only logged. `root` "" = <data_dir>/skip_index.
void           record_send(const std::string& dev_id, const std::string& gcode_3mf, const std::string& sent_name, int plate,
                           const std::string& root = std::string());
// <data_dir>/skip_index
std::string    index_root();
// The indexing threads record_send started (and P2's fetches) that have not finished yet.
size_t         pending_count();
// P2: a background job of this module starts (false, and nothing is counted, once the app is exiting)
// and ends. exiting(): wait_for_pending gave up, so a running job should stop and log nothing more.
bool           pending_begin();
void           pending_end();
bool           exiting();
// At exit, before logging and the app's statics go: waits up to `max` for those threads. True when none
// is left. On a timeout the ones still running finish without logging, and record_send does nothing
// from then on.
bool           wait_for_pending(std::chrono::milliseconds max);

// ---- which archived send the printer is running ----

struct ArchiveEntry
{
    std::string    id, path;
    bool           file_present { false };
    long long      time { 0 };
    nlohmann::json json; // the sidecar: printer {id}, sent_name, plate (0-based), reprints [{time, printer {id}, plate}]
};
// Whether the job has a name to look it up by (subtask_name, or a gcode_file that is more than the
// plate's G-code), and whether `file_name` is one of them (folder, extension and case aside).
bool has_job_name(const Push& push);
bool is_job_named(const Push& push, const std::string& file_name);
// The newest record sent (or reprinted) to this printer whose name is the job's (subtask_name or
// gcode_file, extension and case aside) and whose plate is the push's when both are known. -1: none.
int  match_record(const Push& push, const std::vector<ArchiveEntry>& records);
// The 1-based plate a matched record names for this printer (-1 unknown).
int  record_plate(const Push& push, const ArchiveEntry& record);

// Which send the printer is running: the skip index under `index_root` first, then - only when it has
// none - the archive records `archive` lists. Never throws.
struct JobLookup
{
    enum class Source { None, Index, Archive };
    Source      source { Source::None };
    std::string id;          // the index entry's or the archive record's
    Job         job;         // Index: the entry's job, ready to answer from
    std::string path;        // Archive: the file to load_job
    int         plate { -1 }; // Archive: the plate to read (1-based, -1 = the file's only one)
};
JobLookup lookup_job(const Push& push, const std::string& index_root, const std::function<std::vector<ArchiveEntry>()>& archive);

// Display names: the file's names, the second and later objects of one name (in the file's order)
// "Name (2)", "Name (3)" - P0's rule for copies.
std::vector<std::string> copy_names(const std::vector<std::string>& names);

// ---- answers ----

// The job as P0's State: ids are the identify_ids as decimal strings, `excluded` the push's s_obj
// (ids not in the job left out) and the objects the file itself marks skipped. Polygons and centres
// from the footprints, when loaded.
State          state_of(const Job& job, const Push& push);
// Why nothing can be skipped, before the objects matter: 409 offline, 409 not_printing, 501
// unsupported, 409 not_from_edgeslicer (job null), the stand-in's own refusal (P2: fetching,
// fetch_failed, job_mismatch, ...), 409 labels_off, 501 unsupported (more than MAX_OBJECTS). `job` null =
// no send EdgeSlicer made matched and nothing could be fetched.
Refusal        refusal(const Push& push, const Job* job);
// The row field of GET /api/printers.
nlohmann::json row_json(const Push& push, const Job* job);
// GET /objects. `status` is 200 with the body, or the refusal's: not printing is a 200 with can_skip
// false (and the objects when the job is still known).
struct ObjectsAnswer
{
    int            status { 200 };
    nlohmann::json body;
};
ObjectsAnswer  objects_answer(const nlohmann::json& printer, const Push& push, const Job* job);
// action=skip_objects, after check_form: refusal(), then P0's check_against on state_of(). `out`
// receives the identify_ids to send, request order.
Refusal        check_against(const std::vector<std::string>& ids, const Push& push, const Job* job, std::vector<int>& out);

// ---- the shared calls (as the Moonraker ones above) ----

// The job the push names (RemoteControl: the skip index, then the archive, cached, then - P2 - a fetch
// from the printer, which may answer a stand-in with `unavailable` set), null when no send EdgeSlicer
// made matches and nothing can be fetched. `footprints`: the outlines are wanted too (GET /objects).
using JobFn = std::function<std::shared_ptr<const Job>(const Push& push, bool footprints)>;
// Whether the job is worth looking up: the printer answers and can skip objects at all.
bool           wants_job(const Push& p);
// GET /objects: 404 for a printer the PC doesn't know, else objects_answer on the job (looked up with
// footprints when wants_job).
ObjectsAnswer  objects_call(const nlohmann::json& printer, const Push& push, const JobFn& job);
// action=skip_objects after check_form: 404 unknown printer, check_against on the job (looked up only
// while printing), then 409 offline when the PC holds no connection that could carry the command.
Refusal        skip_call(const std::vector<std::string>& ids, const Push& push, const JobFn& job, std::vector<int>& out);
// A row's skip_objects: row_json on the job (looked up only while printing).
nlohmann::json row_call(const Push& push, const JobFn& job);

} // namespace Bambu

}}} // namespace Slic3r::GUI::SkipObjects

#endif // slic3r_GUI_SkipObjects_hpp_
