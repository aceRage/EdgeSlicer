#ifndef slic3r_WorkListAuto_hpp_
#define slic3r_WorkListAuto_hpp_

// The Work List's scheduler (tests/design_work_list_queue.md, PR 7, sections 4.2, 4.5 and 9): which
// job, if any, the hub starts by itself on this tick, why every other automatic job waits, and
// which of those reasons are worth one notification.
//
// Pure rules: no wx, no network, no files, no clock (the caller passes `now` and the local minute of
// the day). The store (WorkListStore::auto_tick) builds the inputs from the hub's printer rows,
// writes the start down before anything leaves the PC and hands the ticket to a slicer window.
// Tests: tests/slic3rutils/worklist_auto_tests.cpp, tag [WorkList].
//
// Fail closed: a printer row that is stale, not watched, or says nothing the checks can use never
// takes a job; a job that cannot be fully checked waits for a person.

#include "WorkList.hpp"
#include "WorkListCompat.hpp"

#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {

// One printer as the scheduler sees it: the row read into a Printer (a row the hub marks stale is
// not watched; state_since stamped by the store), what it has loaded, and its name for sentences.
struct PrinterView
{
    Printer     p;
    Loaded      loaded;
    std::string name;
};

// From a hub printers.json row (models in one spelling). `state_since` is when the store first saw
// the row's current state (0 = unknown, which keeps a finished printer in its cooldown).
PrinterView printer_view(const nlohmann::json& row, Time now, Time state_since);

struct AutoPick
{
    std::string    job_id, printer;
    // {mapping: "<filament>:<position>,..."}: the slots the check verified; a Bambu printer (PR 8b):
    // {ams_mapping: "<filament>:<ams>-<slot>,...", verified: [{index, wire, type, colour}]}
    nlohmann::json overrides = nlohmann::json::object();
};

struct AutoWait
{
    Block       reason { Block::None };
    std::string printer; // the printer it waits on ("" for a pool with none)
};

struct AutoPlan
{
    bool                            has_pick { false };
    AutoPick                        pick;
    std::map<std::string, AutoWait> waits; // every waiting automatic job that is not the pick
};

// The automatic start for this tick, at most one, in the global order (design 3.3): for each
// printer whose rule has auto-start on, the lane is walked (pick_candidate) with decide(...,
// Trigger::Auto); the first job any printer would start wins. On top of decide():
//   * a printer with one of our jobs in Unknown (an interrupted or lost send) takes nothing until a
//     person resolves it (NeedsAttention);
//   * the job's filaments must map onto the printer's toolheads slot by slot (the mapping the check
//     verified is what the send uses); anything else is FilamentNotChecked. PR 8b: a Bambu printer's
//     AMS slots the same way (ams_mapping + verified), whether the job's mapping is fixed or not.
// `ctx.paused`, quiet hours, the stagger and the one-dispatch rule come in through `ctx`.
AutoPlan plan_auto(const Document& d, const std::vector<PrinterView>& printers, const Context& ctx);

// The toolhead mapping the compatibility check verified, as the send's "<filament>:<position>,..."
// wire: every used filament on a slot of a "toolheads" printer, else "" (not fully checked).
std::string verified_mapping(const Report& r, const Loaded& loaded);
// PR 8b: a Bambu AMS ("ams" rows) gives "<filament>:<ams_id>-<slot_id>,..." the same way: every used
// filament on an AMS slot whose type the printer names (never the external spool holder 254 / 255).
// verified_slots() lists those slots as the check saw them, [{index, wire, type, colour}], for the
// executor to compare with the live AMS right before the send ([] when verified_mapping() is "").
nlohmann::json verified_slots(const Report& r, const Loaded& loaded);

// ---- notifications (design 9) ------------------------------------------------------------------------

// Whether a waiting automatic job's reason is worth telling the owner about: something a person has
// to do (clear the plate, load a filament, swap a nozzle, look at a lane or a send in doubt, open a
// window). Passing states (busy, stagger, cooldown, not before, quiet hours, paused) are not.
bool reason_notifies(Block b);

// One notification per job and reason: `last` is what was told before for this job (None = nothing).
// True when `now_reason` notifies and differs from `last`.
bool should_notify(Block last, Block now_reason);

// The words for a waiting job's reason on a printer, for the tab and the notification.
std::string wait_text(Block b, const std::string& printer_name);

} // namespace WorkList
} // namespace Slic3r

#endif
