#pragma once

#include <algorithm>
#include "libslic3r/AsciiCtype.hpp"
#include <cctype>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace GUI {
namespace U1AccountRows { struct Printer; }

// The printer event watcher (P4 of docs/superpowers/specs/2026-09-03-phone-mobile-capabilities-research.md).
//
// The slicer instance is the only place where printer state already lives: a Bambu printer's
// MachineObject is fed by the networking plugin's MQTT push, a Snapmaker on the LAN answers
// Moonraker over plain HTTP, and a print host is probed by the same code /api/printers uses. So the
// watcher runs here, on the instance's own one-second GUI heartbeat, and is edge-triggered: it
// remembers what each printer looked like last time and emits an event only where something
// actually changed.
//
// Each event is posted to the hub (POST /hub/event on its loopback control plane), which owns
// delivery: the tray balloon, the ring the phone reads, and - once P5 lands - the relays. Posting
// is fire-and-forget off the GUI thread; with no hub running the event is simply dropped.
namespace RemoteEvents {

// What one printer looked like at one moment, in one vocabulary. Bambu's print_status and
// Klipper's print_stats.state are both normalised into `state` so the transition rule below has
// only one set of words to know about.
// One button on a printer-error event, flattened for the payload. A copy of
// PrintErrorCommands' PrintErrorRemoteAction rather than the type itself: this header is included
// by the wx-free hub-side modules (RemoteNotify, WebPush, AppPush) and must not drag the GUI's
// error-command translation unit in behind it.
struct PrintErrorEventAction
{
    int         id { 0 };
    std::string verb, label;
    bool        needs_job_id { false };
    // The action's payload is built from the blob a refused command brought with it; without one
    // the action is described and greyed, the same way a resume is when there is no job_id.
    bool        needs_action_json { false };
    bool        remote_safe { false };
};

struct PrinterState
{
    std::string id, name, kind; // kind: bambu | snapmaker | printhost | connect
    // False when this instance cannot actually see this printer's print state. In LAN mode only
    // the connected Bambu printer reports one; the rest are known by discovery alone and their
    // "idle" is an absence of information, not a fact - no event may ever be invented for them.
    bool        watched { false };
    bool        online { false };
    std::string state; // idle | preparing | printing | paused | finished | failed | cancelled | ""
    std::string raw_state; // what the printer itself said (FINISH, complete, ...), for the text
    std::string job;       // the file / task it is on
    std::string stage;     // the printer's own words for what it is doing (Bambu get_curr_stage())
    int         stage_curr { -1 }; // Bambu stage index; 6 is "Paused due to filament runout"
    std::string error_code, error_text;
    // A Bambu print error's buttons, as PrintErrorCommands describes them for the wire: the same
    // set the desktop's dialog draws and the same set GET /api/printers carries, so the app can
    // put the buttons on the notification's card instead of only the sentence. Empty for every
    // other source of an error_code (HMS items, a Klipper message, a relayed hub's event).
    std::vector<PrintErrorEventAction> error_actions;
    // The printer's own id for the job it is on (Bambu's job_id), when it reports one. It is what
    // tells "the same print, seen again" from "the same file, printed again", so a start is keyed
    // on it where there is one; the actions that need a job read it too. "" or "0" = none.
    std::string                        job_id;
    // Every serious code the printer is reporting right now, `error_code` included. Only
    // `error_code` (the worst) is ever announced; the rest keep an already-announced code "held"
    // while a worse one sits on top of it, so it is not announced again when it resurfaces.
    std::vector<std::string>           active_codes;
    // True while a printer that says it failed has not (yet) said why. Bambu reports gcode_state
    // FAILED and the print_error behind it in separate pushes, and a cancel the owner pressed
    // is both, in that order: the failure arrives first and the "task was cancelled" code a few
    // seconds later. The rule waits a settle window for the code before it calls the stop a
    // failure (see FAIL_SETTLE_MS); a source that sends state and code together leaves this off.
    bool                               error_may_follow { false };
    // `error_code` is an HMS item, not the printer's print_error: the printer said FAILED, has no
    // print_error up yet, and is already showing an HMS fault (a stop raises 0500-0600-0002-0006 a
    // few seconds before the "task was canceled" print_error, and the failure used to go out with
    // that HMS code the moment it showed). That is not yet the reason, so the failure waits for
    // the print_error exactly as if there were no code (error_may_follow); a code that IS the
    // print_error leaves this off and is final.
    bool                               error_is_hms { false };
};

// The print errors a Bambu printer raises when the PERSON stopped the print, not when something
// went wrong: 0300400C "The task was canceled." (a cancel from the screen, Studio, the app or
// Handy) and 0500400E "Job was cancelled." (the older firmware's spelling). Both come with
// gcode_state FAILED, which is why a cancel used to be announced as a failure and then as an error.
// `code` is the printer's print_error as hex8 ("0300400C"); separators and case do not matter. The
// number itself is accepted too, as the decimal the MQTT push carries it in (50348044 for
// 0300400C); a string that reads as both is taken as hex first.
inline bool is_user_cancel_number(long long value) { return value == 0x0300400CLL || value == 0x0500400ELL; }

inline bool is_user_cancel_code(const std::string& code)
{
    std::string c;
    for (char ch : code) {
        if (ch == ' ' || ch == '-' || ch == '_') continue;
        c.push_back((char) Slic3r::ascii_toupper((unsigned char) ch));
    }
    if (c.compare(0, 2, "0X") == 0) c.erase(0, 2);
    if (c == "0300400C" || c == "0500400E") return true;
    // A bare decimal print_error. No real hex code reads as the decimal of a cancel code, so the
    // two spellings cannot be confused.
    if (!c.empty() && c.size() <= 10 && std::all_of(c.begin(), c.end(), [](char ch) { return ch >= '0' && ch <= '9'; }))
        return is_user_cancel_number((long long) std::strtoull(c.c_str(), nullptr, 10));
    return false;
}

// A Snapmaker U1 that only the Snapmaker account leads to, as its last reading has it.
PrinterState state_of(const U1AccountRows::Printer& printer);

struct Snapshot
{
    long long                           at { 0 }; // unix ms; the only clock the rule sees
    std::map<std::string, PrinterState> printers;
};

// One event, without the id and time the hub assigns.
struct Event
{
    std::string printer_id, printer_name, printer_kind;
    std::string kind;     // started | finished | failed | cancelled | paused | resumed | runout | error
    std::string severity; // info | warning | error
    std::string title, text, code, job;
    // Only an "error" event carries these, and only from a Bambu printer: what the person can do
    // about it, so the app's notification can offer the buttons rather than sending them to the
    // printer to read the same sentence again. The text above is unchanged by their presence.
    std::vector<PrintErrorEventAction> actions;
    std::string                        job_id; // the printer's job, for the actions that need one
    nlohmann::json to_json(long instance_pid) const;
};

// ---- the canonical kind list ----
// Every kind the rule above can emit, in the order a person reads them, and nothing else. The
// hub validates an incoming event against this set and each notification channel's per-kind
// filter is a subset of it, so the list has to be one list. It lives in this header rather than
// in RemoteEvents.cpp because the hub-side modules that filter on it (RemoteNotify, WebPush,
// AppPush) are wx-free and must not link the watcher to ask what the kinds are.
inline const std::vector<std::string>& all_kinds()
{
    static const std::vector<std::string> k { "started", "finished", "failed",  "cancelled",
                                              "paused",  "resumed",  "runout",  "error" };
    return k;
}

inline bool is_kind(const std::string& s)
{
    const std::vector<std::string>& k = all_kinds();
    return std::find(k.begin(), k.end(), s) != k.end();
}

// A channel's per-kind filter, as an allow-list. Empty means every kind: that is what a hub
// upgraded from a build without filters has and what a new channel starts as, so nothing anybody
// already set up begins dropping events the day this lands. Minimum severity is a separate,
// coarser filter and both must allow a kind for it to be delivered.
inline bool kind_allowed(const std::vector<std::string>& filter, const std::string& kind)
{
    if (filter.empty()) return true;
    return std::find(filter.begin(), filter.end(), kind) != filter.end();
}

// The filter spelled out: the kinds that are actually on, always a real list even when the
// filter is the empty "everything".
inline std::vector<std::string> enabled_kinds(const std::vector<std::string>& filter)
{
    if (filter.empty()) return all_kinds();
    std::vector<std::string> out;
    for (const std::string& k : all_kinds())
        if (kind_allowed(filter, k)) out.push_back(k);
    return out;
}

// What a GET hands back next to `kinds`: every kind with a boolean, which is the shape a row of
// checkboxes binds to and saves the page from having to know the list itself.
inline nlohmann::json events_map(const std::vector<std::string>& filter)
{
    nlohmann::json j = nlohmann::json::object();
    for (const std::string& k : all_kinds()) j[k] = kind_allowed(filter, k);
    return j;
}

// Whether a settings body is trying to set the filter at all - so a POST that only changes the
// minimum severity leaves the kinds alone.
inline bool has_kind_filter(const nlohmann::json& in)
{
    if (!in.is_object()) return false;
    return (in.contains("kinds") && in["kinds"].is_array()) || (in.contains("events") && in["events"].is_object());
}

// Read a filter out of a settings body, in either of the two shapes it is written in:
//   "kinds":  ["finished","failed"]        the stored form, an allow-list, replaces the filter
//   "events": {"started": false}           the page's form, a patch over what is already set
// The map is a patch on purpose: a checkbox sends the one box that moved, and sending one box
// must not silently turn the other seven off. A list holding every kind is stored as the empty
// "everything", so ticking the last box goes back to the default instead of leaving a filter
// that has to be widened by hand the day a ninth kind is added.
//
// The two shapes disagree about the empty case, and on purpose. `"kinds": []` has meant
// "everything" since the filter was first stored and hubs in the field are written that way, so
// it still does. A map that turns the last kind off means the opposite - nothing - and there is
// no way to store that; it is refused, because the channel already has an on/off of its own and
// silently reading "none" as "all" is the one outcome nobody would guess.
inline bool read_kinds(const nlohmann::json& in, std::vector<std::string>& inout, std::string& why)
{
    std::vector<std::string> next = enabled_kinds(inout);
    bool                     from_events = false;
    if (in.contains("kinds") && in["kinds"].is_array()) {
        next.clear();
        for (const auto& k : in["kinds"]) {
            if (!k.is_string() || !is_kind(k.get<std::string>())) {
                why = "kinds must name event kinds this hub sends";
                return false;
            }
            const std::string s = k.get<std::string>();
            if (std::find(next.begin(), next.end(), s) == next.end()) next.push_back(s);
        }
    }
    if (in.contains("events") && in["events"].is_object()) {
        from_events = true;
        for (auto it = in["events"].begin(); it != in["events"].end(); ++it) {
            if (!is_kind(it.key()) || !it.value().is_boolean()) {
                why = "events must map event kinds this hub sends to true or false";
                return false;
            }
            const bool on  = it.value().get<bool>();
            auto       pos = std::find(next.begin(), next.end(), it.key());
            if (on && pos == next.end()) next.push_back(it.key());
            if (!on && pos != next.end()) next.erase(pos);
        }
    }
    if (from_events && next.empty()) {
        why = "leave at least one event type on, or turn the whole channel off";
        return false;
    }
    // Stored in the canonical order, and "all of them" stored as the empty list.
    std::vector<std::string> tidy;
    for (const std::string& k : all_kinds())
        if (std::find(next.begin(), next.end(), k) != next.end()) tidy.push_back(k);
    inout = tidy.size() == all_kinds().size() ? std::vector<std::string>() : tidy;
    return true;
}

// The kind a "Send test" should wear: the one the person is most likely to care about among the
// kinds they left on, so the test arrives shaped like the notification it is standing in for. A
// filter with nothing on still tests as "finished" - the button's job is to prove the relay
// works - and the answer says which kinds are on, so an empty filter reads as itself.
inline std::string test_kind(const std::vector<std::string>& filter)
{
    static const char* const prefer[] = { "finished", "failed",  "started", "runout",
                                          "error",    "paused",  "resumed", "cancelled" };
    for (const char* p : prefer)
        if (kind_allowed(filter, p)) return p;
    return "finished";
}

// What the watcher remembers about one printer's current job, across polls and across the gaps
// where it could not see the printer at all.
//
// The cooldown alone was not enough. It is keyed on time (three minutes) and on the job name, so a
// printer that flapped - idle/unknown/offline and back, which a Klipper raw state, a Snapmaker
// login timeout or a brief Bambu re-seed all produce - re-announced the same print hours later,
// and a printer whose job name alternates between two spellings of the same file announced each
// spelling. What actually decides whether a start is new is the job, not the clock: the same job
// is announced once and not again until something ended it.
struct JobMemory
{
    std::string job;            // the job whose "started" was announced (may be empty: an unnamed print)
    std::string job_id;         // the printer's id for that job, when it reported one
    bool        announced { false }; // a "started" has gone out for it
    long long   started_at { 0 };    // when that went out (snapshot time)
    std::string terminal;       // finished | cancelled | failed, once one has been seen for it
    long long   terminal_at { 0 };
    // The job's end was a stop the PERSON asked for (a cancel: FAILED + 0300400C / 0500400E, or a
    // Klipper "cancelled"), and which job that was. This is what the "ended" field of /summary and
    // /api/printers is read from: the printer drops its print_error a while after the stop (dismissed
    // on its screen, or cleared by the firmware) and is left saying FAILED, which on its own reads as
    // a failure. Kept while the printer stays FAILED / idle on the same job; cleared by a new job
    // (id or name changes, or the printer is busy again) and by a genuine print_error. It sits beside
    // `terminal` and is set from the same places - one memory of how the job ended, not a second tracker.
    bool        ended_cancel { false };
    std::string ended_job;
    std::string ended_job_id;
};

// Everything the watcher carries from one poll to the next.
struct Memory
{
    Snapshot                         last;
    std::map<std::string, long long> last_emit; // "<printer>|<kind>|<code or job>" -> snapshot time
    // The poll at which each printer was seeded: the first snapshot in which the watcher could
    // actually see its print state (watched and online). Until a printer has one, and until a
    // later poll has run, nothing it does can produce an event - the first sight only seeds.
    // A printer that goes offline or unwatched loses its entry and is seeded again on its return.
    std::map<std::string, long long> seen_at;
    // Per-printer job memory, keyed by printer id. Unlike `seen_at` this deliberately SURVIVES a
    // printer going offline or unwatched: "I cannot see it" is not "it stopped printing", and
    // throwing the memory away on every flap is exactly what let the repeat "started" through.
    std::map<std::string, JobMemory> jobs;
    // The last raw state each printer reported, so a change in the printer's own words can be
    // logged even where it maps to the same normalised state. This is what names a flap source.
    std::map<std::string, std::string> last_raw;
    // The error codes each printer is holding: printer id -> code -> 0 while the code is being
    // reported, or the snapshot time it was first seen missing. A code is announced once when it
    // appears and not again until it has been gone for ERROR_CLEAR_MS of visible snapshots - the
    // printer re-sending the same HMS item on every status push, or two codes taking turns at
    // being the worst, is one event, not one per change. Survives the printer going offline, for
    // the same reason `jobs` does: not seeing a code is not the code clearing.
    std::map<std::string, std::map<std::string, long long>> codes;
    // A printer that has just reported FAILED without saying why (PrinterState::error_may_follow):
    // the snapshot time it did, and the job it was on. The failure is held back until the reason
    // arrives or FAIL_SETTLE_MS has passed, so a user cancel is announced as a cancel and not as
    // a failure that a second, "error", event then contradicts.
    struct FailHold
    {
        long long   at { 0 };
        std::string job;
    };
    std::map<std::string, FailHold> holds;
};

// How long a failure with no reason is held back for the reason to arrive. The reason has been
// seen five seconds behind (one poll) on an H2C; two further polls of slack cost a real failure
// ten seconds of delay and nothing else.
static constexpr long long FAIL_SETTLE_MS = 10000;

// How long a code must be missing (while the printer is visible) before it counts as cleared, so
// that its return is a new occurrence and announced again.
static constexpr long long ERROR_CLEAR_MS = 60000;

// HMS codes that stay on the Device page's HMS list but never raise a push notification.
// 0500050000010031 is the Bambu A2L firmware's "Studio / Suite is not compatible with this
// device" advisory (firmware 01.01.06.00): it asks for a newer Bambu Studio, prints still run
// (also when sent through Bambu Connect), and it re-raises every few minutes. As a FATAL it
// was forwarded as "reported an error". More advisory codes can be added to the list in the .cpp.
bool is_push_suppressed_hms(const std::string& code);

// The first code in `codes` (the printer's FATAL/SERIOUS HMS codes, in order) that is worth a
// push, or "" when every one is suppressed.
std::string first_push_hms_code(const std::vector<std::string>& codes);

// How long after a cancel was announced a "failed" for the same print is still its tail and not a
// second event: the printer flickers FAILED -> IDLE -> FAILED on a stop, and the second FAILED used
// to go out two seconds after the "cancelled" (the X1C, 2026-10-10). A new print clears it.
static constexpr long long CANCEL_TAIL_MS = 60000;

// One line per raw-state change, for the hub log. `step` fills this so the caller can log it
// without the rule touching a logger (it stays pure and testable).
struct RawChange
{
    std::string printer_id, from, to;
    bool        was_visible { false }; // the watcher could see the printer before this change
    bool        visible { false };     // it can see it now
    long long   at { 0 };
};

// The transition rule, and the only place an event is decided: the previous memory plus the
// snapshot just taken give the events to send, with `mem` advanced to the new state. It reads no
// clock, touches no network and holds no globals - `now.at` is the only time it knows - so a test
// can drive a whole print through it without a printer. `cooldown_ms` suppresses a repeat of the
// same printer + kind + code (a flapping error, a reconnect that re-announces a start).
std::vector<Event> step(Memory& mem, const Snapshot& now, long long cooldown_ms = 180000);

// Same rule, and additionally reports every raw-state change it saw, so the caller can put the
// flap sources in the log with a timestamp. `step` above is this with the changes discarded.
std::vector<Event> step(Memory& mem, const Snapshot& now, long long cooldown_ms, std::vector<RawChange>* raw_changes);

// How the printer's current job ended, as the hub remembers it: "cancelled" when the stop was the
// person's, "" when there is nothing to say (running, finished, failed for real, a different job,
// or a printer the watcher has no memory of). `state` is the rule's normalised word (idle |
// preparing | printing | paused | finished | failed | cancelled); `job` / `job_id` identify the job
// the printer is on now and `error_code` is its print_error now ("" when none). A printer that is
// FAILED with a user-cancel code right now is "cancelled" even before the watcher has polled it.
// Pure over the memory; the live wrapper below reads the watcher's own.
std::string ended_of(const Memory& mem, const std::string& printer_id, const std::string& state, const std::string& job,
                     const std::string& job_id, const std::string& error_code);

// The same, for a Bambu printer: `print_status` is its gcode_state as the status JSON carries it
// (RUNNING | FAILED | IDLE ...). Reads the live watcher's memory.
std::string ended_bambu(const std::string& printer_id, const std::string& print_status, const std::string& job,
                        const std::string& job_id, const std::string& error_code);

// ---- the live watcher ----
// Called from RemoteAccess's one-second GUI heartbeat; polls at its own slower rate.
void heartbeat();
void stop();
// This instance's own recent events (the last 50), for GET /api/events?since=.
// The answer also carries `watcher`: when the last poll finished, how long it took, and one entry
// per printer with the poll that seeded it. That is the honest answer to "is this printer being
// watched yet?" - a caller that needs a state change to be reported rather than silently seeded
// waits for the printer to carry a seen_at and for last_poll to have moved past it.
nlohmann::json recent(int since);

// Test hook (the SNORCA_DEBUG_ROUTES back door): run `step` over snapshots handed in as JSON and
// report what each one produced. This is how the transition rule is covered without hardware.
nlohmann::json replay(const nlohmann::json& in);

// The notification body for an event, shared by ntfy, Web Push and the native-app push plane so
// that the three cannot drift. The event's code is appended only when the text does not already
// name it - the error text now carries its own code (HMSQuery::format_error), and appending it a
// second time produced "... (0C00 0100 0002 0015). (0C00010000020015)" on the lock screen.
std::string notification_body(const std::string& text, const std::string& code);

} // namespace RemoteEvents
} // namespace GUI
} // namespace Slic3r
