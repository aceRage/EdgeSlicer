#ifndef slic3r_WorkListCompat_hpp_
#define slic3r_WorkListCompat_hpp_

// The Work List's compatibility checks (tests/design_work_list_queue.md, section 5, PR 6): does a
// job fit a printer - its model, its nozzle diameter(s), the filament loaded in its slots (type,
// and colour as the job's policy says) - and which printer of an "Any <model>" pool takes it.
//
// Pure rules, no wx, no network, no clock: the hub's store calls them with the printer rows it has
// (RemoteAccess::api_printers rows, as printers.json keeps them, models in one spelling) when it
// answers the list and when a person presses Start. Tests: tests/slic3rutils/worklist_compat_tests.cpp.
//
// Fail closed, and say so: a row that is not watched, a printer that lists no slots, a file that
// does not say its nozzle or which of its filaments it uses - each is "not checked" with the reason
// in words, never a silent pass and never a made-up mismatch. A person's Start is allowed past
// "not checked" (D9: the confirm sheet shows the mapping); an automatic start is not (decide()).

#include "WorkList.hpp"

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkList {

// ---- what the printer has loaded -------------------------------------------------------------------

struct Slot
{
    std::string label;  // "T1", "AMS 1 slot 3", "External spool", "CANVAS 1 slot 2"
    std::string wire;   // what a fixed mapping names: a position ("0".."n") or a Bambu "<ams>-<tray>"
    std::string type;   // as the printer names it ("PLA", "PETG"); "" = not identified
    std::string colour; // "#RRGGBB" or ""
    bool        loaded { false };
    // A U1 toolhead's own nozzle: diameter (0 = not reported) and flow type (standard | high_flow, "" =
    // not reported). Other slots feed a nozzle the whole printer shares: Report::nozzle covers it.
    double      nozzle { 0 };
    std::string flow;
};

struct Loaded
{
    bool              known { false }; // the row lists its slots
    std::string       kind;            // toolheads | ams | canvas
    std::vector<Slot> slots;
};

// U1 `toolheads`, Bambu `ams` (+ `ext_spools`), Elegoo CANVAS `ams` (unit type "canvas"). A row with
// none of them, or a Bambu row whose AMS has not reported yet, is not known.
Loaded loaded_from_row(const nlohmann::json& row);

// ---- the job's side ---------------------------------------------------------------------------------

// D9: per job, options.colour_match = "exact" (default) | "closest" | "ignore".
enum class ColourPolicy { Exact, Closest, Ignore };
ColourPolicy colour_policy(const Job& j);

// The nozzle filament `f` was sliced for, 0 = not known: its own (Filament::nozzle: the G-code's tool, read
// from the file), else the job's when every extruder has the same one. Never the size at the filament's
// position in the job's list: a project that moved filaments prints them from other tools.
double wanted_nozzle(const Job& j, const Filament& f);

// "PLA", "pla", "PLA " are one type; so are "PLA-CF" and "PLA CF".
std::string type_key(const std::string& type);
// "#rrggbb", "RRGGBB", "#RRGGBBAA" -> "#RRGGBB"; anything else -> "".
std::string colour_key(const std::string& colour);

// The filaments a job uses: those with grams > 0. When the file gives no grams at all, a one-filament
// job uses its one filament and a longer list is not known (`*known` = false): a .gcode header lists
// every filament of the project, used or not.
std::vector<Filament> used_filaments(const Job& j, bool* known);

// A Start body that carries the confirm sheet's mapping (`mapping` / `ams_mapping`) replaces the job's
// stored fixed mapping: the check goes back to automatic (the sheet judged the picked slots itself).
void override_mapping(Job& j, const nlohmann::json& start_body);

// ---- one job on one printer ----------------------------------------------------------------------------

struct Need
{
    int         index { 0 };
    std::string type, colour;
    // ok | colour_differs | colour_unknown | no_type | type_unknown | slot_empty | slot_changed | slot_missing |
    // no_nozzle (no loaded toolhead with its type has the nozzle it was sliced for) | slot_nozzle (the fixed
    // mapping's toolhead has another nozzle)
    std::string verdict;
    std::string slot; // the slot it goes to (ok, colour_*), or the fixed mapping's slot
    Check       nozzle { Check::Ok }; // a U1: that toolhead's nozzle against the one the filament was sliced for
};

struct Report
{
    Check model { Check::NotChecked };
    Check nozzle { Check::NotChecked };
    Check filament { Check::NotChecked };
    Check colour { Check::Ok };
    Block block { Block::None };     // ModelMismatch | NozzleMismatch | FilamentMismatch | None
    std::string state;               // ok | warning (a colour differs) | not_checked | mismatch | unknown (the row says nothing now)
    std::string text;                // the block or the "can't check" in words
    std::vector<std::string> notes;  // "Nozzle not checked: ...", "Filament not checked: ...", colour words
    std::vector<Need> needs;

    Compat compat() const { return Compat{ nozzle, filament, colour }; }
};

// `name` is how the printer is called in the sentences.
Report check_job(const Job& j, const Printer& p, const Loaded& loaded, const std::string& name);
// From a hub row: printer_from_row + loaded_from_row; a row the hub marks stale is not watched.
Report check_job_row(const Job& j, const nlohmann::json& row, Time now);
nlohmann::json report_json(const Report& r);
std::string    row_name(const nlohmann::json& row); // alias, name, or id

// ---- "Any <model>" pools --------------------------------------------------------------------------------

struct Candidate
{
    std::string id, name;
    bool        eligible { false };
    Block       reason { Block::None };
    std::string text; // why not, in words ("busy", the compatibility sentence ...)
    Report      report;
};

struct Pool
{
    std::string            printer;   // the printer a Start goes to now; "" = none
    std::vector<Candidate> candidates; // every printer of the model, in row order
    Block                  block { Block::None };
    std::string            state;     // ok | waiting | mismatch | none
    std::string            text;
    // state "none", but a printer of the model is connected on the Device tab: only its address on this
    // network is missing (the page offers to enter it).
    bool                   needs_address { false };
};

// The printers of the job's model (model_matches) a person's Start could go to right now: the manual
// start decision (decide, Trigger::Manual) with the plate tick the person would give, the
// compatibility checks, and none that has one of our jobs sending or printing on it (the row may
// still say idle one poll after a send). Fully checked printers come before "not checked" ones;
// otherwise row order. `rows` are the hub's printer rows (models in one spelling).
Pool resolve_pool(const Job& j, const nlohmann::json& rows, const Document& d, Time now);
nlohmann::json pool_json(const Pool& p);

// The list's overlay (Store::list): each waiting job's display row gets `compat` - its printer's
// report_json, a pool's pool_json, or {state: "unknown"} when the hub has no row for its printer.
// Worked out at read time from the rows given; nothing is stored (no rev bump on a printer poll).
void annotate_list(nlohmann::json& list, const Document& d, const nlohmann::json& rows, Time now);

} // namespace WorkList
} // namespace Slic3r

#endif
