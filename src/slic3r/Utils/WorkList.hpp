#ifndef slic3r_WorkList_hpp_
#define slic3r_WorkList_hpp_

// The Work List (a print queue, tests/design_work_list_queue.md): the job model, its states and
// transitions, the order and lane rules, the start decision, the plate-clear token rules, the
// stored document (tolerant JSON), revision conflicts and the storage caps.
//
// Pure rules only: no wx, no network, no files, no clock. Every function that depends on time
// takes `now` (seconds since the epoch). The hub's store (PR 2) and the tab (PR 3) build on this;
// nothing here sends a print. Tests: tests/slic3rutils/worklist_tests.cpp, tag [WorkList].
//
// The rule everywhere: fail closed. A missing, unknown or unreadable fact never turns into
// "idle", "valid" or "Start".

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {

using Time = std::int64_t; // seconds since the epoch; 0 = never / unknown

// ---- limits (design 4.2, 4.5, 6.2, 6.3, 9; D7, D16) ----------------------------------------------
constexpr int           DOC_VERSION         = 1;
constexpr Time          STATUS_FRESH_S      = 30;            // a printer row older than this is not a fact
constexpr Time          FINISHED_COOLDOWN_S = 60;            // after "finished" before the next auto start
constexpr Time          DEFAULT_STAGGER_S   = 30;            // between automatic starts on one hub
constexpr Time          TOKEN_MAX_AGE_S     = 24 * 3600;     // D7
constexpr Time          TOKEN_WATCH_GAP_S   = 10 * 60;       // D7: unwatched longer than this
constexpr Time          CLOCK_SKEW_S        = 60;            // a token dated further ahead is void
constexpr std::size_t   MAX_OPEN_JOBS       = 200;           // D16
constexpr std::uint64_t MAX_PAYLOAD_BYTES   = 10ull << 30;   // D16: 10 GB
constexpr Time          HISTORY_MAX_AGE_S   = 30 * 24 * 3600; // D15
constexpr std::size_t   HISTORY_MAX_ROWS    = 500;           // D15

// ---- states (design 3.2) --------------------------------------------------------------------------
enum class State { Queued, Blocked, Ready, Sending, Printing, Done, Failed, Cancelled, HandedOff, Unknown };

const char*          state_name(State s);
// An unknown name (a newer file, garbage) reads as Unknown: a person has to look at it.
State                state_from_name(const std::string& name);
bool                 is_terminal(State s);       // Done, Failed, Cancelled, HandedOff (History)
bool                 is_open(State s);           // counts against MAX_OPEN_JOBS: not Done / HandedOff
bool                 is_waiting(State s);        // Queued, Blocked, Ready: may still become the candidate
// Failed, Cancelled and Unknown keep their payload (the archive is written only after a send).
bool                 keeps_payload(State s);
bool                 can_transition(State from, State to);

// ---- block reasons (design 3.2, 4.2, 5) -----------------------------------------------------------
enum class Block {
    None,
    PrinterBusy,        // preparing / printing / paused, or a job of ours is on it
    PrinterOffline,
    StatusUnknown,      // unwatched, stale, or a state we do not know
    PlateNotCleared,
    FilamentMismatch,
    FilamentNotChecked, // the printer reports no slots and the rule does not allow that for auto
    NozzleMismatch,
    ModelMismatch,
    NotBefore,
    NoPrinterOfModel,
    NeedsSlicer,
    ManualOnly,         // this printer type / route can never start automatically
    LanePaused,         // D14: a failed or cancelled print waits for a person
    NeedsAttention,
    WorkListPaused,     // the global switch (automatic starts only)
    OnHold,
    QuietHours,
    AutoStartOff,       // the printer's own auto-start switch is off
    ManualStart,        // the job's start rule is manual: it waits for a person's Start
    DispatchBusy,       // another dispatch is running on this hub
    Stagger,            // too soon after the last start
    Cooldown,           // the printer turned finished less than FINISHED_COOLDOWN_S ago
    // PR 6
    NozzleNotChecked,   // the file does not say which nozzle it was sliced for (automatic starts only)
    // PR 8b
    NotSelected,        // a Bambu printer no EdgeSlicer window has selected and connected (automatic starts only)
    // PR 12
    CloudRoute,         // a U1 that answers only through the Snapmaker cloud right now (automatic starts only)
};

const char* block_name(Block b);
Block       block_from_name(const std::string& name); // unknown -> NeedsAttention
// D10: a later job may pass a job blocked for one of these; any other block stops the lane.
bool        block_passable(Block b);

// ---- printers --------------------------------------------------------------------------------------

// What the Work List knows about one printer row (RemoteAccess::api_printers / the hub's
// printers.json). Filled by the store from the row JSON with printer_from_row().
struct Printer
{
    std::string id;           // Bambu dev_id, sm:<id>, ph:<id>
    std::string kind;         // bambu | snapmaker | printhost | connect | host | ...
    std::string host_type;    // print-host flavour for kind printhost (moonraker, octoprint, ...)
    std::string model;        // printer model key (the archive's model_key)
    bool        watched { false };
    bool        online { false };
    std::string state;        // idle | preparing | printing | paused | finished | failed | cancelled | ""
    Time        state_since { 0 };  // when `state` was first seen; 0 = unknown
    Time        status_at { 0 };    // when the status was read from the printer; 0 = unknown
    bool        has_error { false };
    std::string job;          // the printer's last / current job name
    std::string job_id;       // the printer's own job id, "" / "0" = none
    std::vector<double> nozzles; // diameter per extruder, empty = the printer does not say
    // PR 6: `nozzles` is the set of diameters the printer has, in no particular extruder order (a
    // Bambu row: left / right and the H2C rack). Compared as a set; the send's own check
    // (BambuReprint::evaluate) still compares each extruder before anything is sent.
    bool        nozzles_unordered { false };
    // `nozzles` are a U1's toolheads: any tool of the G-code can print from any of them (the send's
    // mapping says which), so the check goes filament by filament (WorkListCompat), never by position.
    bool        nozzles_by_toolhead { false };
    bool        bambu_lan_route { false }; // a Bambu row with a usable LAN route (design 4.1)
    // PR 8b: what an automatic Bambu start needs to know about the row (RemoteAccess::api_printers).
    bool        bambu_lan_mode { false };    // LAN-only mode (not bound to a Bambu account): the send is start_local_print
    bool        bambu_access_code { false }; // the access code is entered on this PC
    bool        bambu_storage { false };     // SD card / storage usable
    bool        bambu_has_ams { false };
    bool        bambu_ams_mapping { false }; // the printer maps AMS slots (is_support_ams_mapping)
    int         bambu_extruders { 0 };       // 0 = not reported yet
    bool        bambu_nozzle_rack { false }; // H2C: the printer picks nozzles from its rack at print time
    bool        bambu_nozzle_rack_known { false };
    bool        bambu_full_report { false }; // a full report (AMS / spools) arrived on the current session
    bool        bambu_nozzle_type_known { false }; // the first extruder reported its nozzle type (hardness)
    // The window whose live session this row is (the hub's `instance`) has the printer selected:
    // only that window may send to it by itself (D2: an automatic start never switches a window's
    // selected printer, so the Device tab is never changed under a person).
    bool        bambu_selected_by_executor { false };
    // PR 12: a U1 whose LAN card does not answer, reached through the Snapmaker cloud session of the
    // window `instance` (apply_cloud_routes). The same printer and lane as over the LAN; a person's Start only.
    bool        cloud_route { false };
};

// PR 12 (D21 as changed on 2026-12-29). The Device tab's "connect" row as a route of the printer it is
// connected to: a row that goes through the Snapmaker cloud, names its printer's serial (lan_id) and
// carries that printer's own answer (`cloud`, SnapmakerCloudRoute::describe_row) becomes the row
// "sm:<serial>" with `route`: "cloud". An offline LAN card of the same printer is replaced by it, one that
// answers wins and the connect row stays what it was: no target. `rows` are the hub's.
void apply_cloud_routes(nlohmann::json& rows);

// Reads `watched` and `status_at` when the row carries them (PR 2 adds them to every row); a Bambu
// row without `status_at` dates its status from `report_age_s`, and only a status_source "report"
// counts as watched. The state word is normalised from print_status / status; a word it does not
// know reads as "" (unknown), never as idle.
Printer     printer_from_row(const nlohmann::json& row, Time now);
std::string normalise_state(const std::string& word);
bool        state_busy(const std::string& s); // preparing, printing, paused

// Ids a job may target (design 4.3): a Bambu dev_id, sm:<id> or ph:<id>. Never the preset's own
// "host" or the Device tab's "connect" (D21).
bool valid_target_id(const std::string& id);
bool valid_job_id(const std::string& id);

// Who can do what (design 4.1). `can_auto` is the type's ceiling; D12's rollout decides which of
// them is switched on in which PR (none before PR 7).
struct Capability
{
    bool can_target { false }; // may be a Work List target at all
    bool can_send { false };   // a person's Start can send it
    bool can_auto { false };   // the scheduler may start it under an owner rule
};
Capability capability(const Printer& p);
// PR 7 (D12's rollout, step 1): the types the scheduler may start by itself in this version - a
// Snapmaker U1 on the LAN (sm:) and a Moonraker / Klipper print-host device (ph:). Elegoo CC1 and
// Bambu LAN stay manual until their own PRs (8, 8b), even though capability().can_auto allows them.
// PR 8 (2026-12-19) looked at the Elegoo CC1 and keeps it manual: its SDCP status names no nozzle
// diameter and a CANVAS tray is not a slot-by-slot verified mapping, so two of the automatic-start
// checks can never be Ok on it (any "not checked" blocks; gates are never loosened).
//
// PR 8b (2026-12-19) adds Bambu Lab printers in LAN-only mode, and only the cases every check can be
// made for: one extruder, no nozzle rack, an AMS that maps slots, the access code entered and the
// storage usable (bambu_auto_case). Bound to a Bambu account (cloud), two extruders (H2D / H2C: the
// job does not say which side each filament was sliced for), a rack, no AMS: by hand, with the reason.
bool auto_rollout(const Printer& p);
// PR 8b: "" when a Bambu row is a case the scheduler may start by itself, else the reason in words.
std::string bambu_manual_reason(const Printer& p);
// Why a printer cannot be started by itself in this version, in words for the switch and the
// refusal ("" when auto_rollout(p) holds).
std::string manual_only_reason(const Printer& p);

// ---- plate-clear token (design 4.5; D6, D7) ----------------------------------------------------------
struct Snapshot
{
    std::string job, job_id, state;
    bool operator==(const Snapshot& o) const { return job == o.job && job_id == o.job_id && state == o.state; }
};

struct PlateToken
{
    std::string printer_id;
    Time        created { 0 };
    std::string by;          // desktop | phone
    Snapshot    snapshot;    // the printer's last job identity and state when the person confirmed
    Time        last_watched { 0 }; // last time a watched row re-confirmed the snapshot
    bool        used { false };
    bool        voided { false };
    std::string void_reason;
};

enum class TokenVerdict { Valid, Missing, Used, Voided, Expired, FutureDated, SnapshotChanged, WatchGap, PrinterBusy };
const char* token_verdict_name(TokenVerdict v);

// The person says "the plate is clear": offered only while the printer is idle or finished (and
// after a failed / cancelled print, which also needs the lane acknowledged), never while it
// prints, and only on a watched printer.
bool        can_confirm_plate(const Printer& p);
Snapshot    snapshot_of(const Printer& p);
PlateToken  make_token(const Printer& p, const std::string& by, Time now);
// A printer row was seen: a watched row that shows a print (started here or anywhere) or a
// different last job voids the token; a watched row that still matches refreshes last_watched.
void        observe(PlateToken& t, const Printer& p, Time now);
TokenVerdict check_token(const PlateToken* t, const Printer& p, Time now);

// ---- jobs (design 3.1) -------------------------------------------------------------------------------
struct Filament
{
    int         index { 0 };
    std::string type, colour;
    double      grams { 0 };
    // The tool the G-code prints it on (its T number, 0-based) when the project put the filament on
    // another tool than its own number (GcodeArchive::Filament::tool); -1 = `index`. `index` is what
    // a mapping names; the tool is what the printer's toolhead map and the nozzle checks need.
    int         tool { -1 };
    int         gcode_tool() const { return tool >= 0 ? tool : index; }
    // What it was sliced for on that tool, read from the queued file (WorkListPage::sliced_nozzle /
    // sliced_flow): the nozzle diameter (0 = not known) and the flow type ("standard" | "high_flow",
    // "" = not known). A U1 toolhead is checked against these, not against the toolhead of the same number.
    double      nozzle { 0 };
    std::string flow;
};

struct Attempt
{
    std::string id, printer;
    Time        started_at { 0 };
    std::string archive_id, history_uid;
    // PR 5: what following the printer needs. `file` is the name the printer was given (its job
    // name is matched against it); `seen_printing` latches once the printer showed this job busy, so
    // a row still showing the previous print's "finished" never finishes the new job; `sent_at` is
    // when the executor said the start was accepted; `error` is the executor's or printer's words
    // for a failed or lost send.
    std::string file;
    bool        seen_printing { false };
    Time        sent_at { 0 };
    std::string error;
    // PR 7: who started it ("manual": a person's Start; "auto": the scheduler under the printer's
    // rule) and which plate confirmation authorised it (its time and who gave it), logged with it.
    std::string trigger { "manual" };
    Time        token_created { 0 };
    std::string token_by;
};

struct Job
{
    std::string id;
    Time        created { 0 };
    std::string title, plate_name, project_title;
    int         plate_number { 0 };
    // payload (the store keeps the file; only display fields leave the hub)
    std::string payload_name;     // file name inside files/<id>/
    std::uint64_t payload_size { 0 };
    std::string payload_sha256;
    bool        has_thumbnail { false };
    // sliced for
    std::string model;            // printer model key
    std::vector<double> nozzles;  // per extruder
    std::string bed_type;
    std::vector<Filament> filaments;
    Time        estimated_time_s { 0 };
    // target: exactly one of printer / pool_model
    std::string target_printer;
    std::string target_model;
    nlohmann::json options = nlohmann::json::object();
    nlohmann::json mapping = "auto";  // "auto" or a fixed mapping object / array
    bool        auto_start { false }; // start rule: false = manual (D5)
    Time        not_before { 0 };
    bool        hold { false };
    State       state { State::Queued };
    Block       block_reason { Block::None };
    Attempt     attempt;
    std::string source { "desktop" }; // desktop | phone
    std::string input_hash;
    std::string note;
    Time        finished_at { 0 };
};

bool is_pool(const Job& j);
// D8: same printer model and nozzle diameter(s). A printer that reports no nozzles matches on the
// model alone (D9, "Nozzle not checked").
bool model_matches(const std::string& job_model, const std::string& printer_model);
// Section 5's checks for one job on one printer. NotChecked = there is nothing to compare with.
enum class Check { Ok, Mismatch, NotChecked };
const char* check_name(Check c); // ok | mismatch | not_checked
// PR 6. The file's nozzle diameter(s) against the printer's:
//   * the printer does not say, or the file does not say -> NotChecked (never a pass, never a
//     mismatch: a person's Start is allowed with "Nozzle not checked", an automatic one is not
//     when the file does not say);
//   * `unordered` (Bambu): every diameter the file needs is one the printer has -> Ok, else Mismatch;
//   * as many diameters on both sides -> compared extruder by extruder;
//   * otherwise (a one-nozzle file on a four-toolhead U1): Ok when both sides are one and the same
//     diameter, Mismatch when the file needs a diameter the printer does not have at all, else
//     NotChecked (it depends on which toolhead the mapping picks).
Check nozzle_check(const std::vector<double>& job, const std::vector<double>& printer, bool unordered = false);
// nozzle_check(...) != Mismatch.
bool nozzles_match(const std::vector<double>& job, const std::vector<double>& printer, bool unordered = false);
bool lane_includes(const Job& j, const Printer& p); // printer lane, or the matching model pool

// ---- the start decision (design 4.2) -----------------------------------------------------------------
enum class Trigger { Auto, Manual };

// Section 5's checks for one job on one printer, computed by the caller (WorkListCompat.hpp, PR 6).
// `colour` is the colour policy's verdict (Ok when the job ignores colour or every colour matches):
// only an automatic start is held by it (D9: a person's Start shows the mapping sheet).
struct Compat
{
    Check nozzle { Check::NotChecked };
    Check filament { Check::NotChecked };
    Check colour { Check::Ok };
};

struct Rule // per printer, set at the PC (D13)
{
    bool auto_start { false };
    // "this printer has no filament sensor data, start anyway" (design 5). PR 7 keeps it read but
    // never lets it pass an automatic start: every "not checked" blocks one (owner brief 2026-12-19).
    bool start_without_slot_data { false };
    bool lane_paused { false };             // D14
    std::string lane_pause_reason;
};

struct QuietHours { int start_min { -1 }, end_min { -1 }; }; // minutes of the day; -1 = none
bool in_quiet_hours(const QuietHours& q, int minute_of_day);

struct Context
{
    Time       now { 0 };
    int        minute_of_day { 0 }; // local time, for quiet hours
    bool       paused { true };     // D22: the Work List starts paused
    QuietHours quiet;
    bool       dispatch_running { false };
    Time       last_start_at { 0 };
    Time       stagger_s { DEFAULT_STAGGER_S };
    bool       executor_available { true };
};

struct Decision
{
    bool  start { false };
    Block reason { Block::None };
    static Decision go() { return { true, Block::None }; }
    static Decision no(Block b) { return { false, b }; }
};

// Start only when every rule holds. For Trigger::Manual the person's click supplies the rule and
// the token (the confirm sheet's "The plate is clear" tick): the global pause, the per-printer
// auto-start switch, the job's start rule, not-before, quiet hours, the cooldown and the stagger
// do not apply, everything else does.
//
// PR 7, Trigger::Auto in addition: only the rollout's types (auto_rollout), and every part of the
// compatibility check must be Ok - a nozzle, filament or colour that was "not checked" blocks.
Decision decide(const Job& job, const Printer& printer, const Rule& rule, const PlateToken* token, const Compat& compat,
                const Context& ctx, Trigger trigger);

// PR 7: what the executing slicer window checks against its own, live printer row right before an
// automatic start (design 4.3): online, watched and fresh, not busy, no error, and the printer's
// last job and state still what the plate confirmation saw. Block::None = go.
Block executor_recheck(const Printer& p, const Snapshot& token_snapshot, Time now);

// ---- order and lanes (design 3.3) --------------------------------------------------------------------

// "Move job X before job Y" (empty before_id = to the end). False when either id is unknown or
// they are the same job; the order is unchanged then.
bool move_before(std::vector<Job>& jobs, const std::string& id, const std::string& before_id);

// The job printer `p` would take next, walking the global order over its lane (its own jobs and
// the pools it matches). `eval` decides each waiting job on that printer. Held jobs are skipped; a
// job of ours sending or printing on `p` stops the walk; a pool job that does not match `p` is
// skipped (that printer is just not a candidate); a block that D10 lets later jobs pass is skipped,
// any other block stops the walk. Returns the index of the first job `eval` starts, or -1, and
// the block that stopped the walk (or the first passable block met) in `*stopped_by`.
int pick_candidate(const std::vector<Job>& jobs, const Printer& p, const std::function<Decision(const Job&)>& eval,
                   Block* stopped_by = nullptr);

// ---- state machine ------------------------------------------------------------------------------------
enum class Event {
    Evaluate,         // set Queued / Blocked / Ready from a decision (`reason`)
    Dispatch,         // -> Sending, with a new attempt (persisted before anything is sent)
    SendOk,           // -> Printing
    SendFailed,       // nothing left the PC -> Failed
    SendLost,         // something may have -> Unknown
    SendReturned,     // PR 12: nothing was started because the way to the printer went away -> Queued
    PrinterFinished,  // -> Done
    PrinterFailed,    // -> Failed
    PrinterCancelled, // -> Cancelled
    UserCancel,       // a waiting job -> Cancelled
    HandOff,          // -> HandedOff
    Requeue,          // Failed / Cancelled / Unknown -> Queued (attempt cleared)
    ResolvedPrinted,  // Unknown -> Done ("It printed")
};

struct EventArgs
{
    Decision    decision;      // Evaluate
    Attempt     attempt;       // Dispatch
    Time        now { 0 };
};

// Applies the event when the transition is allowed; false (and the job unchanged) otherwise.
bool apply(Job& j, Event e, const EventArgs& a = {});

// ---- following a started job (PR 5) -------------------------------------------------------------------
constexpr Time FOLLOW_FRESH_S  = 120;     // a printer row older than this says nothing about the job
constexpr Time SEND_DEADLINE_S = 20 * 60; // a send with no word from its executor after this is Unknown

// A send's reason without the "force=1" advice some of them end with ("...; send with force=1 to ignore"): that is for the
// phone's own send routes. The Work List has no such switch, so it never stores or shows it.
std::string plain_reason(std::string text);

// Is `printer_job` (what the printer row names as its job) the file we sent? Folders, the
// extensions (.gcode, .gcode.3mf, .3mf) and case are ignored, and a name the printer cut short
// (Bambu keeps the first 100 bytes) still matches. An empty name on either side matches: the
// printer does not say.
bool job_name_matches(const std::string& printer_job, const std::string& sent_file);

enum class Follow { None, SeenPrinting, Finished, Failed, Cancelled };
const char* follow_name(Follow f);
// What a printer row says about a Printing job: only a watched, online row of the attempt's
// printer at most FOLLOW_FRESH_S old counts. Busy with our file -> SeenPrinting (once). After that:
// finished or idle -> Finished, failed -> Failed, cancelled -> Cancelled, busy with another file ->
// Finished (ours must have ended for it to start). Before the latch nothing ends the job.
Follow follow(const Job& j, const Printer& p, Time now);

// ---- the stored document (design 6.2) ----------------------------------------------------------------
struct HistoryRow
{
    std::string job_id, title, printer;
    State       result { State::Done };
    Time        created { 0 }, started_at { 0 }, finished_at { 0 };
    std::string archive_id;
};

struct Settings
{
    Time       stagger_s { DEFAULT_STAGGER_S };
    QuietHours quiet;
    // PR 10: the hub may start a hidden EdgeSlicer of its own to send an armed automatic job while
    // no window is open (WorkListDispatcher.hpp). Off by default; set at the PC only.
    bool       hidden_dispatcher { false };
};

struct Document
{
    int                               version { DOC_VERSION };
    long long                         rev { 0 };
    bool                              paused { true }; // D22
    std::vector<Job>                  jobs;
    std::map<std::string, Rule>       rules;
    std::map<std::string, PlateToken> tokens;
    Settings                          settings;
    Time                              last_start_at { 0 }; // PR 7: the stagger survives a hub restart
};

nlohmann::json job_to_json(const Job& j);
// Tolerant: wrong types fall back to defaults; false when the job has no valid id or no valid
// target (it cannot be kept).
bool           job_from_json(const nlohmann::json& in, Job& out);
// The display row for the tab and (later) the app: no payload path, no sha, no mapping internals.
nlohmann::json job_display_json(const Job& j);

nlohmann::json document_to_json(const Document& d);
struct ParseResult
{
    bool        ok { false };   // false: the text was not a Work List (the store renames it aside)
    std::string error;
    Document    doc;
    int         dropped_jobs { 0 };
};
// Never throws. Jobs without a valid id or target are dropped (counted), later duplicates too.
ParseResult    parse_document(const std::string& text);
// What a hub restart does to the loaded document: Sending -> Unknown. Returns how many changed.
int            recover_after_restart(Document& d);

nlohmann::json history_to_json(const std::vector<HistoryRow>& rows);
std::vector<HistoryRow> parse_history(const std::string& text);
// D15: drop rows older than 30 days, keep the newest 500.
void           prune_history(std::vector<HistoryRow>& rows, Time now);
HistoryRow     history_row(const Job& j);

// ---- revisions (design 6.2) ---------------------------------------------------------------------------
enum class RevCheck { Ok, Missing, Stale };
// Every edit names the rev it was made against; a missing or different one is refused.
RevCheck check_rev(long long current, const nlohmann::json& body);

// ---- caps (D16) ---------------------------------------------------------------------------------------
enum class CapCheck { Ok, TooManyJobs, TooManyBytes };
CapCheck       can_add(const Document& d, std::uint64_t new_payload_bytes);
std::uint64_t  payload_bytes(const Document& d); // bytes still held by jobs that keep their payload
std::size_t    open_jobs(const Document& d);

} // namespace WorkList
} // namespace Slic3r

#endif
