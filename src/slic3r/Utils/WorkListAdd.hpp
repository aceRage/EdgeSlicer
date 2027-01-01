#ifndef slic3r_WorkListAdd_hpp_
#define slic3r_WorkListAdd_hpp_

// Adding a sliced plate to the Work List from the slicer (design tests/design_work_list_queue.md,
// PR 4): the send dialogs' "Add to Work List", the plate menu and the instance route
// POST /api/plates/{i}/worklist. Kept free of wx so its rules can be tested on their own
// (tests/slic3rutils/worklist_add_tests.cpp):
//   * what a plate and a send dialog say about one job, turned into the hub's POST /jobs body,
//   * which printer the job goes to (one printer, or the "Any <model>" pool when the dialog's
//     printer is not a Work List target: D21),
//   * the queued file's name,
//   * the rev read and the one retry on a stale rev every add makes (the tab's "Add files..." too).
//
// Nothing here starts or sends anything: a job is always added with start "manual" (D5).

#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkListAdd {

struct Filament
{
    int         index { 0 };
    std::string type, colour;
    double      grams { 0.0 };
    int         tool { -1 }; // the G-code's tool number when it is not `index` (GcodeArchive::Filament)
    double      nozzle { 0.0 }; // what that tool was sliced for (WorkListPage::sliced_nozzle / sliced_flow)
    std::string flow;
};

// What the sliced plate says about the job (GcodeArchive::meta_for_plate + the plate's fingerprint).
struct PlateJob
{
    int                      plate_index { -1 }; // 0-based
    std::string              plate_name, project_title;
    std::string              printer_model;
    std::vector<double>      nozzles;            // diameter per extruder
    std::string              bed_type;
    std::vector<Filament>    filaments;          // the filaments the plate uses
    long long                estimated_time_s { 0 };
    std::string              input_hash;         // PartPlate::input_fingerprint at add time
};

// What the send dialog had chosen when "Add to Work List" was pressed.
struct Choice
{
    // A Bambu dev_id, sm:<id>, ph:<id>; or "host" (the preset's own address), "connect" or "" (no
    // printer picked): those three are not Work List targets (D21) and the job goes to the pool.
    std::string    printer_id;
    nlohmann::json options = nlohmann::json::object(); // the dialog's send options, as it had them
    // The dialog's fixed filament mapping in its wire form ("0:1,1:2" toolheads / slots,
    // "0:0-2,1:128-0" Bambu AMS slots); empty = automatic. kind: "ams" | "slots".
    std::string    mapping_kind;
    std::string    mapping_wire;
};

struct Plan
{
    int            status { 200 }; // 200 = add `job`; anything else: refused, `error` says why
    std::string    error;
    nlohmann::json job;            // the "job" object of POST /hub/worklist/jobs
    bool           to_pool { false };
    std::string    note;           // a sentence when the dialog's printer could not be the target
};

// The job for one plate. Refused (400) only when neither a target printer nor the plate's model is
// known: a pool needs a model.
Plan plan(const PlateJob& plate, const Choice& choice);

// The stored mapping: "auto" for an empty wire, else {kind, wire} (the store keeps only objects,
// arrays or "auto", so a bare wire string would be dropped).
nlohmann::json mapping_json(const std::string& kind, const std::string& wire);

// The name the queued file gets (the store names its payload after the file it copies): the
// dialog's or export's name without folders or characters a file name cannot hold, ending in
// ".gcode.3mf" or ".gcode" as the format says. An empty or unusable name is "plate_<n>".
std::string payload_name(const std::string& wanted, int plate_index, bool gcode_3mf);

// The POST /hub/worklist/jobs body: {rev, file, thumbnail?, job}.
nlohmann::json body(const Plan& plan, const std::string& payload_path, const std::string& thumbnail_path, long long rev);

// ---- one add against the hub's store --------------------------------------------------------------
// `call(method, sub, body)` is RemoteHub::worklist_call (or a test's fake): {status, body}.
using Call = std::function<std::pair<int, std::string>(const std::string& method, const std::string& sub, const std::string& body)>;

// The list's current rev, -1 when the hub did not answer with one.
long long read_rev(const Call& call);

// POST /jobs with make_body(rev): reads the rev first (unless `rev` >= 0 is given), and once more
// on a 409 "stale" (somebody else changed the list in between); never a third time. `rev` is
// updated to the list's rev after a 200. A hub that gives no rev answers {503, error}.
std::pair<int, std::string> post_job(const Call& call, const std::function<nlohmann::json(long long rev)>& make_body, long long& rev);

// The hub's answer as a sentence for the person: "Added to the Work List (Any Snapmaker U1)." /
// the hub's own refusal / "The phone hub did not answer.". `where` names the target.
std::string outcome_sentence(int status, const std::string& reply_body, const std::string& where);
// After an add to a pool: why no printer can take job `job_id`, in the list's own words (its `compat`,
// Store::list); "" when one can, now or later. One GET.
std::string pool_problem(const Call& call, const std::string& job_id);
// PR 11. The hub will not have this printer as a target (it does not know it, it is a kind that never is
// one, or another model): the job may go to the pool instead. Any other refusal is the person's to read.
bool printer_refused(int status, const std::string& reply_body);
// "3 sliced plates added to the Work List (U1 left)." / "2 of 5 sliced plates added to the Work List
// (Any Snapmaker U1). <why the third was not>" / why none was.
std::string all_plates_sentence(int added, size_t count, const std::string& where, const std::string& first_error);
// The toolheads chosen on the Prepare tab ({filament: toolhead}, both 0-based) as a mapping wire, for the
// filaments a plate uses; choices for other filaments or a toolhead the printer cannot have are left out.
std::string toolheads_wire(const std::map<int, int>& chosen, const std::vector<int>& used_filaments, int toolheads);
// What a job's target reads as: "Any <model>" for a pool, else `printer_name` (or the id).
std::string where_text(const Plan& plan, const std::string& printer_name);

} // namespace WorkListAdd
} // namespace Slic3r

#endif
