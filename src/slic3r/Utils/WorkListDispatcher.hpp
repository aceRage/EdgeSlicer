#ifndef slic3r_WorkListDispatcher_hpp_
#define slic3r_WorkListDispatcher_hpp_

// Work List PR 10 (tests/design_work_list_queue.md, section 10 row 10; D2): starts while the slicer
// is closed. With the opt-in "hidden dispatcher" setting on (off by default, set at the PC only),
// the tray hub keeps running while armed automatic jobs exist and, when no EdgeSlicer window is open
// to execute one, starts ONE hidden EdgeSlicer of its own (the dispatcher). The dispatcher is an
// ordinary executor: the hub's scheduler (Store::auto_tick) still decides every start against the
// dispatcher's fresh printer rows and writes Sending before anything leaves the PC; the dispatcher
// redeems the ticket and runs the same executor path as any window, inside the PR 8b deny scope.
//
// This file holds the rules only - when to start one, when it has to go, how long to wait before
// the next one - so they can be tested without a process (tests/slic3rutils/
// worklist_dispatcher_tests.cpp). No wx, no network, no clock, no files.
//
// Safety, in short:
//   * spawning is not dispatching: a dispatcher is started only for an automatic job whose every
//     gate the hub can check without a window holds (switch on, list running, rule on, rollout,
//     lane not paused, no send in doubt, an unused plate confirmation, not before / quiet hours);
//     the freshness and compatibility gates are then checked by auto_tick on the live rows;
//   * at most one dispatcher, tracked by its process (handle + pid); only that process is ever
//     stopped, first by asking it to quit, by force only past its limits;
//   * it never takes a person's Start (manual tickets go to visible windows only) and never selects
//     a printer: a Bambu job is sent only when the dispatcher itself has that printer selected, which
//     it does on its own start exactly as any window does (the user's remembered printer);
//   * a dispatcher that dies with a ticket redeemed leaves the job Unknown and its lane paused.

#include "WorkList.hpp"
#include "WorkListAuto.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {
namespace WorkListDispatcher {

using Time = WorkList::Time;

// The environment marker the hub gives the process it starts. Inside it (while it stays hidden):
// every dialog gets its do-nothing answer, attention never shows the window, only automatic tickets
// are executed, and it quits by itself past SELF_LIMIT_S.
constexpr const char* ENV = "EDGE_WORKLIST_DISPATCHER";

constexpr Time REGISTER_TIMEOUT_S = 240;      // started but never registered its instance API: stopped
constexpr Time IDLE_EXIT_S        = 180;      // nothing it could send for this long after its last work
constexpr Time MAX_LIFETIME_S     = 30 * 60;  // asked to quit after this (never during a send)
constexpr Time HARD_LIMIT_S       = 45 * 60;  // stopped by force after this, even during a send
constexpr Time QUIT_GRACE_S       = 60;       // asked to quit and still running after this: stopped
constexpr Time SELF_LIMIT_S       = 50 * 60;  // the dispatcher's own limit (a hub that lost track of it)
constexpr Time MIN_GAP_S          = 5 * 60;   // between the end of one dispatcher and the next start
constexpr Time BACKOFF_BASE_S     = 15 * 60;  // after a run that sent nothing, for the same jobs
constexpr Time BACKOFF_MAX_S      = 4 * 3600;
constexpr std::uint64_t MEMORY_CAP_BYTES = 4ull << 30; // working set past this: asked to quit (not during a send)

// ---- which automatic jobs wait only for a window ------------------------------------------------------

// A plate confirmation that can still authorise a start once a window watches the printer again:
// present, unused, not voided, not dated ahead, younger than TOKEN_MAX_AGE_S. (A watch gap is not
// held against it here: the dispatcher's fresh row re-confirms the snapshot or voids it.)
bool token_usable(const WorkList::PlateToken* t, Time now);

// The automatic jobs that wait only because no window is open. `plan` is WorkList::plan_auto() run
// on the hub's remembered rows with ctx.executor_available = false; a job counts when its wait is
// NeedsSlicer (every gate decide() checks before the window held: list running, rule, rollout, lane
// not paused, no send in doubt on the printer, not on hold) and, on top:
//   * its not-before has passed and quiet hours are not in force;
//   * a printer of its lane (the named one, or for a pool any printer of the model whose switch is
//     on) has a remembered row and a usable plate confirmation;
//   * a Bambu printer's remembered row was the selected printer of the window that reported it (the
//     dispatcher selects the remembered printer on its own start, as any window does; it never
//     selects another one, so another Bambu printer would only wait as not_selected).
std::vector<std::string> jobs_needing_window(const WorkList::Document& d, const WorkList::AutoPlan& plan,
                                             const std::vector<WorkList::PrinterView>& printers, Time now, int minute_of_day);

// What changed since the last dispatcher: the jobs and the plate confirmations they would use.
std::string signature(const WorkList::Document& d, const std::vector<std::string>& jobs);

// A wait that clears by itself within a minute or two (the stagger, the cooldown after a finished
// print, another dispatch): a dispatcher waiting on one is not idle.
bool transient_wait(WorkList::Block b);

// ---- starting one ---------------------------------------------------------------------------------------

struct SpawnInput
{
    Time        now { 0 };
    bool        enabled { false };       // the setting
    bool        supported { true };      // this system (Windows only in this version)
    bool        dispatch_off { false };  // EDGE_WORKLIST_NO_DISPATCH=1
    int         windows { 0 };           // live EdgeSlicer instances, and starts not registered yet, other than a dispatcher
    bool        dispatcher_alive { false }; // ours (tracked) or one a previous hub started (its marker)
    std::string wanted;                  // signature() of jobs_needing_window(); "" = none
    Time        last_end { 0 };          // when the last dispatcher ended (0 = none this run)
    int         idle_runs { 0 };         // dispatchers in a row that sent nothing (or ended badly)
    std::string last_signature;          // what the last dispatcher was started for
    // Why no hidden EdgeSlicer can work on this data dir right now (spawn_block()); "" = nothing in the way.
    std::string blocked;
};

enum class Spawn { Yes, Off, Unsupported, NoDispatch, WindowOpen, Running, Blocked, NothingDue, TooSoon, Backoff };
const char* spawn_name(Spawn s);

// Yes only when the setting is on, nothing switched dispatching off, no window and no dispatcher is
// alive, some job needs a window, MIN_GAP_S passed since the last one ended, and - when the last runs
// sent nothing and the jobs are the same ones - backoff_s(idle_runs) passed too.
Spawn should_spawn(const SpawnInput& in);

// The wait after `idle_runs` runs in a row that sent nothing: 0 for none, then BACKOFF_BASE_S doubled
// per run, at most BACKOFF_MAX_S.
Time backoff_s(int idle_runs);

// After a dispatcher ended: a run that delivered a start resets the count; one that sent nothing,
// or was stopped / died, adds one.
int next_idle_runs(int idle_runs, bool delivered);

// ---- keeping it, asking it to quit, stopping it ------------------------------------------------------

struct Life
{
    Time spawned { 0 };
    Time registered { 0 };  // when its instance API was first seen (0 = not yet)
    Time last_work { 0 };   // last time it had work: a ticket in flight, or a start about to come
    Time quit_asked { 0 };  // when it was asked to quit (0 = not asked)
};

struct LifeInput
{
    Time          now { 0 };
    bool          busy { false };      // a ticket handed to it is still open (redeemed or not)
    // An automatic job's wait on the live rows is only transient (transient_wait), or a job of ours
    // is being sent. A job waiting on anything else (no plate confirmation, a busy or offline
    // printer, a filament to load, not_selected) is no work: the dispatcher idles out.
    bool          has_work { false };
    int           windows { 0 };       // live EdgeSlicer windows other than it
    bool          attention { false }; // it raised attention (a start-up guard, a dialog it could not answer)
    bool          owned { true };      // still hidden and with no project: a person has not taken it over
    std::uint64_t memory { 0 };        // its working set (0 = not known)
    bool          enabled { true };    // the setting is still on
};

enum class Act { Keep, Quit, Kill, Disown };
struct Verdict
{
    Act         act { Act::Keep };
    std::string reason;
};
const char* act_name(Act a);

// In order: a dispatcher a person took over (shown, or a project opened in it) is disowned - never
// stopped; past HARD_LIMIT_S it is stopped by force (a send cut there is Unknown, never re-sent);
// one asked to quit that is still there after QUIT_GRACE_S is stopped; one that never registered
// within REGISTER_TIMEOUT_S is stopped; while a ticket is open nothing else happens; then it is asked
// to quit when the setting went off, a window opened, it needs attention, its memory passed the cap,
// MAX_LIFETIME_S passed, or it had no work for IDLE_EXIT_S (counted from registration at the earliest).
Verdict life_verdict(const Life& life, const LifeInput& in);

// The dispatcher's own check (its marker set, a timer in the process): quit when it has run past
// SELF_LIMIT_S, is not sending, and is still hidden with no project open.
bool self_should_quit(Time uptime, bool sending, bool hidden, bool has_project);

// ---- a data dir a hidden EdgeSlicer cannot work on (follow-up on #1566) ---------------------------------

// Whether <datadir>/EdgeSlicer.conf says the first-run setup was finished (firstguide/finish "true"
// or "1", as GUI_App::config_wizard_startup reads it). The text may end with the checksum comment the
// slicer appends. Empty or unreadable text: not finished.
bool setup_finished(const std::string& conf_text);

// Why the hub must not start a dispatcher now, in words for the person ("" = nothing in the way):
// the first-run setup is not finished (a hidden EdgeSlicer would stop at the wizard), or the last
// dispatcher asked for attention (`attention_reason`, until a window is opened on this PC).
std::string spawn_block(bool conf_read, bool setup_done, const std::string& attention_reason);

// Whether an instance may be handed a Work List ticket: any window may; a dispatcher only once its
// start-up has settled (the first-run check ran) and while it does not ask for attention.
bool takes_tickets(bool dispatcher, bool settled, bool attention);

} // namespace WorkListDispatcher
} // namespace Slic3r

#endif
