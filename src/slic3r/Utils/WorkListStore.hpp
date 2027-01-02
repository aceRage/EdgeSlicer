#ifndef slic3r_WorkListStore_hpp_
#define slic3r_WorkListStore_hpp_

// The Work List's store (tests/design_work_list_queue.md, PR 2, section 6.2): the hub owns it, at
// <datadir>/hub/worklist/:
//
//   worklist.json   the document (WorkList::Document): jobs in order, rules, plate tokens, settings
//   files/<id>/     the job's frozen payload (+ thumbnail.png)
//   history.json    finished rows (pointers into the G-code archive)
//
// Single writer: the hub process, through RemoteHub's loopback control plane (/hub/worklist*).
// Every write is atomic (temp file + rename); a file that cannot be read is renamed aside and the
// list starts empty with a notice; a job found in Sending at load becomes Unknown. Every change
// bumps `rev`, and every edit names the rev it was made against (409 `stale` otherwise).
//
// No wx, no network, no clock (callers pass `now`): tests drive it on a temp directory
// (tests/slic3rutils/worklist_store_tests.cpp). Nothing here sends a print.

#include "WorkList.hpp"
#include "WorkListAuto.hpp"

#include <map>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {

// An answer for the HTTP layer: status code and a JSON body.
struct Reply
{
    int            status { 200 };
    nlohmann::json body = nlohmann::json::object();
};

// The loopback control plane's routes under /hub/worklist (RemoteHub::handle_hub). `rest` is the
// path after "/hub/worklist"; `id` is the job id (checked) or the still percent-encoded printer
// id segment (the hub decodes it; the store checks it).
struct Route
{
    enum class Kind { None, List, History, Add, Edit, Move, Remove, Pause, PlateClear,
                      // PR 5
                      Start, Redeem, Outcome, Payload, HandOff, Requeue, Printed,
                      // PR 7
                      Rule, Resume, Settings };
    Kind        kind { Kind::None };
    std::string id;
};
Route parse_route(const std::string& method, const std::string& rest);

class Store
{
public:
    explicit Store(const std::string& dir);

    // Reads the files (or starts empty and paused), applies the restart recovery, writes back what
    // recovery changed. Safe to call again.
    void load(Time now);

    const std::string& dir() const { return m_dir; }

    // GET: {rev, paused, jobs[display rows], rules, plate_tokens, settings, notice?, caps}.
    Reply list(Time now) const;
    // PR 6: the same, each waiting job's row with its `compat` (WorkListCompat::annotate_list)
    // against `rows`, the hub's printer rows (models in one spelling). Worked out at read time.
    Reply list(Time now, const nlohmann::json& rows) const;
    // GET history: {rows[]}.
    Reply history() const;

    // POST jobs: {rev, file: <local path of a sliced .gcode / .gcode.3mf>, thumbnail?: <.png>,
    //             job: {title, plate_number, plate_name, project_title, sliced_for, filaments,
    //                   estimated_time_s, target, options, mapping, start, not_before, hold, note,
    //                   input_hash}}
    // `printer_row` is the hub's row for a printer-targeted job (null when the hub has none): a
    // job for a printer of another model is refused here (D8), and so is a printer nobody knows.
    Reply add(const nlohmann::json& body, const nlohmann::json& printer_row, const std::string& source, Time now);
    // POST jobs/<id>: {rev, hold?, target?, start?, not_before?, note?}.
    Reply edit(const std::string& id, const nlohmann::json& body, const nlohmann::json& printer_row, Time now);
    // POST jobs/<id>/move: {rev, before: <job id> | ""}.
    Reply move(const std::string& id, const nlohmann::json& body);
    // POST jobs/<id>/remove: {rev}. Not while it is sending or printing.
    Reply remove(const std::string& id, const nlohmann::json& body, Time now);
    // POST pause: {paused: bool}. Pausing and resuming are always allowed (no rev needed).
    Reply set_paused(const nlohmann::json& body);
    // POST printers/<id>/plate_clear: the person says the plate is clear. `printer_row` is the
    // hub's row for it (null when none); `stale` rows and rows that are not watched are refused.
    Reply plate_clear(const std::string& printer_id, const nlohmann::json& printer_row, const std::string& by, Time now);

    // ---- PR 5: a person's Start, the dispatch ticket, following the printer -------------------------

    // POST jobs/<id>/start: {rev, printer?, confirm: true, plate_clear: true, mapping?, ams_mapping?,
    // dry_run?, by?}. `printer_row` is the hub's row for the printer (the job's own, or the pool
    // printer the person picked); `executor_available` says a slicer window can execute it. Runs the
    // manual start decision with the token the click supplies (design 4.2, 4.5): on a go the job is
    // Sending with a new attempt (persisted before anything leaves the PC), the token is spent and a
    // single-use ticket is returned for the executor. A dry run changes nothing in the list: it only
    // makes the ticket. Only one dispatch runs at a time on a hub.
    // PR 6: the job is checked against the printer (model, nozzle, the filament loaded, with the
    // sheet's mapping when it names one) and a mismatch is refused in words. A pool job named no
    // printer: refused with `suggested`, the printer resolve_pool picks now (the plate tick belongs to
    // one printer the person looked at); `rows` are all the hub's printer rows for that.
    Reply start(const std::string& id, const nlohmann::json& body, const nlohmann::json& printer_row, bool executor_available, Time now,
                const nlohmann::json& rows = nlohmann::json());
    // POST tickets/redeem: {ticket}. Single use, at most TICKET_TTL_S old. Answers the job as stored,
    // the printer, the payload's path (loopback only), the overrides and whether it is a dry run.
    Reply redeem(const nlohmann::json& body, Time now);
    // POST jobs/<id>/outcome: {attempt, result: sent | failed | lost | dry_run, error?, archive_id?,
    // history_uid?, file?}. The executor's word on its send.
    Reply outcome(const std::string& id, const nlohmann::json& body, Time now);
    // GET jobs/<id>/payload: {path, name, size, sha256, title} for Export and Hand off (loopback).
    Reply payload(const std::string& id) const;
    // POST jobs/<id>/handoff: {rev}. The person sent it on by hand (Bambu Connect, a card): the job
    // leaves the list for History and its payload is dropped. Only a waiting job.
    Reply hand_off(const std::string& id, const nlohmann::json& body, Time now);
    // POST jobs/<id>/requeue: {rev}. Failed / Cancelled / Unknown -> Queued.
    Reply requeue(const std::string& id, const nlohmann::json& body);
    // POST jobs/<id>/printed: {rev}. Unknown -> Done ("It printed"), to History.
    Reply printed(const std::string& id, const nlohmann::json& body, Time now);

    // The hub's printer poll: follows every Printing job (WorkList::follow) to Done / Failed /
    // Cancelled, turns a Sending job without word from its executor for SEND_DEADLINE_S into
    // Unknown, and lets the plate tokens observe the rows. `rows` is the printers.json array.
    // Returns how many jobs changed (the list is saved when any did).
    int  observe_printers(const nlohmann::json& rows, Time now);
    // A dispatch is in flight (a ticket not yet answered): the hub then asks the printers often.
    bool dispatch_running(Time now) const;
    // The executor could not be reached at all: the attempt failed before anything left the PC.
    void dispatch_undelivered(const std::string& ticket, const std::string& why, Time now);

    static constexpr Time TICKET_TTL_S = 60;

    // ---- PR 7: automatic starts (Moonraker / U1 LAN) ----------------------------------------------

    // POST printers/<id>/rule: {rev, auto_start: bool, acknowledged?: true}. The per-printer
    // auto-start switch (D13: set at the PC only). `source` is who asks: anything but "desktop"
    // (the loopback control plane the PC's own tab uses) is refused, so a token / app route can
    // never switch a printer on. Turning it on needs `acknowledged` (the enable dialog's warning was
    // shown and accepted) and a printer of a type this version starts by itself (auto_rollout);
    // turning it off is always allowed.
    Reply set_rule(const std::string& printer_id, const nlohmann::json& body, const nlohmann::json& printer_row, const std::string& source,
                   Time now);
    // POST printers/<id>/resume: {rev}. A person looked at the printer after a failed, cancelled or
    // doubtful print: the lane runs again (D14). The plate still has to be confirmed again.
    Reply resume_lane(const std::string& printer_id, const nlohmann::json& body, const std::string& source);
    // POST settings: {rev, quiet_hours?: {start_min, end_min} | null, stagger_s?}. PC only, as rules.
    Reply set_settings(const nlohmann::json& body, const std::string& source);

    struct AutoTick
    {
        std::string ticket, job_id, printer; // a start to hand to a slicer window ("" = none this tick)
        // PR 8b: the only window that may execute it (the row's `instance`), for a Bambu printer: the
        // window whose live LAN session the row is, with the printer selected. 0 = any window.
        long        only_pid { 0 };
    };
    // One scheduler tick (design 4.2): plans with plan_auto() on the hub's printer rows, and on a go
    // writes the job Sending with a new attempt (trigger auto, the token that authorised it), spends
    // the plate token and stamps the stagger - all in one save, before the ticket leaves this call.
    // A failed save starts nothing. `minute_of_day` is local time (quiet hours).
    AutoTick auto_tick(const nlohmann::json& rows, bool executor_available, Time now, int minute_of_day);
    // Notifications the hub should send (design 9): RemoteNotify-shaped events without the printer's
    // name ({kind, severity, title, text, code, job, printer: {id}}). Each is handed out once.
    std::vector<nlohmann::json> take_notices();
    // Whether the hub's background poll must watch the printers for the Work List: a dispatch in
    // flight, a job sending or printing, or an armed automatic job (not paused, its printer's rule
    // on) - otherwise the rows would never be fresh enough to start one.
    bool wants_watching(Time now) const;
    // A job is being sent or printing on a printer whose row says it is reached through the Snapmaker cloud.
    bool follows_through_cloud(const nlohmann::json& rows) const;

    // ---- PR 10: the hidden dispatcher (WorkListDispatcher.hpp) --------------------------------------

    // The opt-in setting (Settings::hidden_dispatcher).
    bool hidden_dispatcher_on() const;
    struct DispatcherNeed
    {
        std::vector<std::string> jobs;      // WorkListDispatcher::jobs_needing_window on the remembered rows
        std::string              signature; // WorkListDispatcher::signature of those
        // The last scheduler tick saw an automatic job wait only on a transient reason, or a job of
        // ours is being sent: a running dispatcher has work (LifeInput::has_work).
        bool                     transient { false };
    };
    // Plans the automatic starts as if no window were open (ctx.executor_available = false) on the
    // hub's rows, and reports which jobs wait only for a window. Changes nothing (no notices, no
    // waits overlay, no rev).
    DispatcherNeed dispatcher_need(const nlohmann::json& rows, Time now, int minute_of_day) const;
    // Whether a ticket is still open (handed out, not answered, not expired): the window holding it
    // may be sending.
    bool ticket_open(const std::string& ticket, Time now) const;
    // Whether the hub should stay up for the Work List with no window and no phone access: the
    // setting is on and wants_watching() holds (an armed automatic job, a send or print to follow).
    bool keeps_hub(Time now) const;
    // Follow-up on #1566: why the hub cannot start a hidden EdgeSlicer on this data dir ("" = it can).
    // Memory only, set by the hub each round; while set (and the setting is on) the jobs that wait
    // for a window say so in words, and list() reports it as "dispatcher_blocked".
    void        set_dispatcher_blocked(const std::string& why);
    std::string dispatcher_blocked() const;

    // For tests and the hub's own log.
    Document           snapshot() const;
    std::string        notice() const;
    std::string        payload_path(const std::string& job_id) const; // "" when none

    // A store whose files could not be written stays usable in memory; writes report 500.
    static std::string sha256_file(const std::string& path);

private:
    bool        save_locked();
    void        save_history_locked();
    Reply       stale_locked() const;
    nlohmann::json list_locked(Time now) const;
    std::string job_dir(const std::string& id) const;
    void        drop_payload(const std::string& id);
    std::string new_job_id();
    bool        dispatch_running_locked(Time now) const;
    void        pause_lane_locked(const std::string& printer, const std::string& why);
    void        notice_locked(const std::string& kind, const std::string& severity, const std::string& title, const std::string& text,
                              const std::string& code, const Job* job, const std::string& printer);
    void        finish_to_history_locked(size_t index, Time now);
    Reply       outcome_locked(const std::string& id, const nlohmann::json& body, Time now);

    // One dispatch in flight per hub: its ticket (until redeemed), job, attempt and deadline.
    struct InFlight
    {
        std::string    ticket, job_id, attempt_id, printer;
        bool           dry_run { false }, redeemed { false };
        nlohmann::json overrides = nlohmann::json::object();
        Time           made { 0 };
        // PR 7: an automatic start - the executor re-checks the printer against the token's snapshot.
        bool           automatic { false };
        Snapshot       token_snapshot;
        // PR 12: the person was shown, and started, a send through the Snapmaker cloud.
        bool           cloud_route { false };
    };
    std::vector<InFlight> m_inflight;
    // The last dry run's word per job (memory only, shown on the row).
    std::map<std::string, nlohmann::json> m_dry_runs;

    std::string             m_dir;
    mutable std::mutex      m_mutex;
    Document                m_doc;
    std::vector<HistoryRow> m_history;
    std::string             m_notice;
    unsigned                m_seq { 0 };
    // PR 7, memory only: when each printer's current state was first seen (the cooldown after a
    // finished print), why each automatic job waits (the list overlay; never written, so a poll
    // never bumps rev), what each job was last notified for, and the notices not yet sent.
    std::map<std::string, std::pair<std::string, Time>> m_state_seen;
    std::map<std::string, AutoWait>                     m_auto_waits;
    std::string                                         m_dispatcher_blocked; // follow-up on #1566
    std::map<std::string, Block>                        m_notified;
    std::vector<nlohmann::json>                         m_outbox;
};

} // namespace WorkList
} // namespace Slic3r

#endif
