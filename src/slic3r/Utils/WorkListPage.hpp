#ifndef slic3r_WorkListPage_hpp_
#define slic3r_WorkListPage_hpp_

// The Work List tab (GUI/WorkListPanel.cpp, page resources/web/orca/worklist.html), kept free of wx
// so its rules can be tested on their own (tests/slic3rutils/worklist_page_tests.cpp):
//   * which script-channel messages the page may send, and what each one names,
//   * what a sliced file says about itself (model, nozzles, filaments, time) when it is added.
//
// Design tests/design_work_list_queue.md, PR 3: list / lanes, reorder, edit, remove, plate clear,
// pause, add files. There is NO start of any kind in this PR: no message starts or sends a job.
// The page never talks to the hub itself; everything goes through the "wx" channel of its own web
// view, and the panel checks the page is ours.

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
//
// Ids carry colons (sm:U1-1): for plate and add_files everything after the first separator is the
// id; for move and remove the job ids carry none.
struct Message
{
    enum class Kind { Invalid, Get, History, Pause, Plate, Move, Remove, Edit, AddFiles };
    Kind           kind { Kind::Invalid };
    long long      rev { -1 };
    bool           paused { false };
    std::string    id;      // job id (move, remove, edit) or printer id (plate, add_files)
    std::string    before;  // move
    nlohmann::json body;    // edit: the fields to send to the hub, rev included, id not
};

Message parse_message(const std::string& raw);

// ---- what a sliced file says about itself ---------------------------------------------------------
struct FileMeta
{
    std::string              printer_model;
    std::vector<double>      nozzles;
    std::vector<std::string> filament_types, filament_colours;
    long long                estimated_time_s { 0 };
};

// The slicer's own comment lines in the head and tail of a .gcode file ("; printer_model = ...",
// "; nozzle_diameter = 0.4,0.4", "; filament_type = PLA;PETG", "; filament_colour = ...",
// "; estimated printing time (normal mode) = 1h 2m 3s"). Missing lines leave the field empty: a
// file whose model is not known may only go to one named printer and never starts by itself.
FileMeta    read_gcode_meta(const std::string& text);
// Reads the head and tail of the file (at most 256 KB each). A .gcode.3mf is not read here yet:
// its meta is empty (design 7.2, VERIFY which reader to reuse; PR 4).
FileMeta    read_file_meta(const std::string& path);
long long   parse_duration(const std::string& s); // "1d 2h 3m 4s" -> seconds, 0 when unreadable

// The hub's printer rows as the page shows them: {id, name, model, online, state, plate_offered}.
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
