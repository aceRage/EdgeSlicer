#ifndef slic3r_WorkListPage_hpp_
#define slic3r_WorkListPage_hpp_

// The Work List tab (GUI/WorkListPanel.cpp, page resources/web/orca/worklist.html), kept free of wx
// so its rules can be tested on their own (tests/slic3rutils/worklist_page_tests.cpp):
//   * which script-channel messages the page may send, and what each one names,
//   * what a sliced file says about itself (model, nozzles, filaments, time) when it is added.
//
// Design tests/design_work_list_queue.md, PR 3: list / lanes, reorder, edit, remove, plate clear,
// pause, add files. PR 5 adds the manual Start (a confirm sheet first, then one message the hub
// decides on), Hand off, Export, Queue again and "It printed". Nothing starts by itself (PR 7).
// The page never talks to the hub itself; everything goes through the "wx" channel of its own web
// view, and the panel checks the page is ours.

#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r {
namespace WorkListPage {

// ---- messages from the page ------------------------------------------------------------------------
//
//   worklist_get                         the list and the hub's printer rows: __worklist(payload)
//   worklist_history                     finished rows: __worklistHistory(payload)
//   worklist_pause:<0|1>                 the Paused / Running switch: __worklistDone(reply)
//   worklist_plate:<printer id>          "Plate is clear" on a lane header
//   worklist_move:<rev>:<id>:<before>    move job <id> before job <before> ("" = to the end)
//   worklist_remove:<rev>:<id>           remove a job (the page asked the person)
//   worklist_edit:<json>                 {id, rev, hold?, note?, target?, not_before?}
//   worklist_add_files[:<printer id>]    pick sliced files to add (to that printer, or to the
//                                        model pool each file was sliced for)
//   worklist_drag                        files from outside are being dragged over the page (PR 4):
//                                        the panel lays a native drop target over it, because a web
//                                        view never hands over a dropped file's path
//   worklist_start_preview:<json>        PR 5: {id, printer?, mapping?} the confirm sheet for a Start
//                                        (mapping preview read from the printer): __worklistSheet(payload).
//                                        `mapping`: checked again with the toolheads the person picked
//   worklist_start:<json>                PR 5: {id, rev, printer?, route?: "cloud" (PR 12), plate_clear: true, mapping?,
//                                        ams_mapping?, accept_warnings?: [id] the sheet's warnings the person
//                                        ticked "Start anyway" for} the confirm sheet's Start: __worklistDone
//   worklist_handoff:<rev>:<id>          PR 5: give a Bambu job to Bambu Connect (a person's click)
//   worklist_export:<id>                 PR 5: save a copy of the job's file
//   worklist_requeue:<rev>:<id>          PR 5: a failed / cancelled / unknown job waits again
//   worklist_printed:<rev>:<id>          PR 5: an unknown job did print (to History)
//   worklist_rule:<json>                 PR 7: {printer, rev, auto_start, acknowledged?} a printer's
//                                        auto-start switch (PC only; turning it on needs the enable
//                                        dialog's acknowledgement)
//   worklist_resume:<rev>:<printer id>   PR 7: resume a lane paused after a failed / doubtful print
//   worklist_settings:<json>             PR 7: {rev, quiet_hours: {start_min, end_min} | null}
//   worklist_add_address:<json>          {address} a Snapmaker's address on this network, typed in for a
//                                        job whose printer is only connected through the account: __worklistDone
//   worklist_edit also takes start ("manual" | "auto") and not_before from PR 7 on.
//
// Ids carry colons (sm:U1-1): for plate and add_files everything after the first separator is the
// id; for move and remove the job ids carry none.
struct Message
{
    enum class Kind { Invalid, Get, History, Pause, Plate, Move, Remove, Edit, AddFiles, Drag,
                      StartPreview, Start, HandOff, Export, Requeue, Printed,
                      Rule, Resume, Settings, // PR 7
                      AddAddress };
    Kind           kind { Kind::Invalid };
    long long      rev { -1 };
    bool           paused { false };
    std::string    id;      // job id (move, remove, edit, start ...) or printer id (plate, add_files)
    std::string    printer; // start_preview / start: the printer picked for a pool job ("" = the job's own)
    std::string    before;  // move
    nlohmann::json body;    // edit / start: the fields to send to the hub, rev included, id not
    std::string    address; // add_address
};

Message parse_message(const std::string& raw);

// ---- what a sliced file says about itself ---------------------------------------------------------
struct FileMeta
{
    std::string              printer_model;
    std::vector<double>      nozzles;
    std::vector<std::string> filament_types, filament_colours;
    // PR 6: grams each project filament uses ("; filament used [g] = ..." / slice_info used_g of the
    // first plate); empty = not known. A filament with 0 g is not used by the print.
    std::vector<double>      filament_grams;
    long long                estimated_time_s { 0 };
    // .gcode only: the flow type each filament was sliced with (standard | high_flow), the tool each
    // filament was put on (1-based, 0 = its own) and the extruder map, as the file writes them.
    std::vector<std::string> filament_flows;
    std::vector<int>         nozzle_assignment, filament_map;
    // .gcode only: how many tools `physical_extruder_map` names; 0 = the file does not say.
    size_t                   mapped_tools { 0 };
};

// Whether a G-code tool `tool` (0-based) past the printer's own toolheads may be put on one of them by the printer's
// map commands. Not for a multiACE plate (has_virtual_tools): multiACE decides what feeds those tools. Also false when
// the file does not say what it was sliced for.
bool        tool_can_be_mapped(const FileMeta& meta, int tool, int toolheads);

// The nozzle diameter the G-code's tool `tool` (0-based) was sliced for, by the slicer's own rule
// (physical_extruder_for_filament). 0 when the file does not say.
double      sliced_nozzle(const FileMeta& meta, int tool);
// The flow type that tool was sliced with: "standard" | "high_flow"; "" when the file does not say.
std::string sliced_flow(const FileMeta& meta, int tool);
// The tools a .gcode file changes to (its T<n> lines, 0-based): the ones it prints with. Reads the whole file.
std::set<int> used_tools(const std::string& path);
// A .gcode written before the footer listed the amounts by tool says "0 g" for a tool that prints (its
// project moved filaments). Such amounts are dropped: which filaments print is then not known. Reads the
// whole file.
void        check_amounts(FileMeta& meta, const std::string& path);

// The slicer's own comment lines in the head and tail of a .gcode file ("; printer_model = ...",
// "; nozzle_diameter = 0.4,0.4", "; filament_type = PLA;PETG", "; filament_colour = ...",
// "; estimated printing time (normal mode) = 1h 2m 3s"). Missing lines leave the field empty: a
// file whose model is not known may only go to one named printer and never starts by itself.
FileMeta    read_gcode_meta(const std::string& text);
// A .gcode.3mf: the slicer's Metadata/project_settings.config (JSON: printer_model,
// nozzle_diameter, filament_type, filament_colour - all project filaments in order, as a .gcode
// header lists them) and Metadata/slice_info.config (the first plate's "prediction", seconds).
// Either text may be empty; what cannot be read stays empty.
FileMeta    read_3mf_meta(const std::string& project_settings, const std::string& slice_info);
// .gcode: reads the head and tail of the file (at most 256 KB each). .gcode.3mf: the two metadata
// entries above (and, when they name no model, the head of the first plate's G-code). Anything
// else, or a file that cannot be read: empty.
FileMeta    read_file_meta(const std::string& path);

// The answer to one "Add files..." for window.__worklistDone: {action: "add", ok, added, count,
// skipped, cancelled, message, error?}. `message` is always a sentence for the page to show and
// keep (the picker closed without files, "2 files added", or why nothing was added), so no add
// ends without a visible word. `skipped`: files whose model could not be read (header add only).
nlohmann::json add_outcome(int added, size_t count, int skipped, const std::string& first_error, bool cancelled);
long long   parse_duration(const std::string& s); // "1d 2h 3m 4s" -> seconds, 0 when unreadable

// The hub's printer rows as the page shows them: {id, name, model, kind, online, state,
// plate_offered, can_send, can_auto} (can_send: WorkList::capability - a Bambu printer without a LAN
// route cannot be started from the list, only handed off or exported; can_auto: PR 7's rollout,
// WorkList::auto_rollout - the types whose auto-start switch this version offers).
// `state` is the Work List's own word (WorkList::normalise_state: idle, printing, finished ...;
// "offline", "unknown" when the row does not say or is out of date), and `plate_offered` is the
// hub's own rule for "Plate is clear" (Store::plate_clear), so the page never guesses from the
// vendors' status words. Rows that are not Work List targets (host, connect) are left out.
nlohmann::json page_rows(const nlohmann::json& rows, long long now);

// The POST /hub/worklist/jobs body for one file: to `printer_id` when given, else to the pool of
// the model the file was sliced for. Start rule manual (D5).
nlohmann::json add_body(const std::string& path, const FileMeta& meta, const std::string& printer_id, long long rev);

} // namespace WorkListPage
} // namespace Slic3r

#endif
