#pragma once

// "Add to Work List" from the slicer (design tests/design_work_list_queue.md, PR 4): the one GUI
// path the send dialogs, the plate menu and the instance route POST /api/plates/{i}/worklist all
// take. It exports the plate the way its send would (the .gcode.3mf a Bambu printer or a 3mf host
// gets, else the plate's G-code), hands the file to the hub's Work List store and says what
// happened: a notification with "Open Work List", and a warning-level log line (the GUI log keeps
// warnings only). Nothing is sent to a printer and nothing starts: the job is manual (D5).
//
// The rules (target, file name, body, rev retry) are wx-free in Utils/WorkListAdd.hpp.

#include <functional>
#include <string>

#include "slic3r/Utils/WorkListAdd.hpp"

namespace Slic3r {
namespace GUI {
namespace WorkListPlate {

// Every way in is offered only while the Work List tab is (Developer mode on, D22).
bool offered();

enum class Format { Auto, Gcode, Gcode3mf };

struct Result
{
    int         status { 0 };   // 200 added; otherwise why not (HTTP-like)
    std::string message;        // the sentence the person sees
    std::string job_id;
    std::string where;          // "Any Snapmaker U1" / the printer
    std::string problem;        // added to a pool no printer can take now (WorkListAdd::pool_problem)
};

struct Options
{
    WorkListAdd::Choice choice;
    Format              format { Format::Auto }; // Auto: what this plate's send to that printer would upload
    std::string         file_name;               // the dialog's name for the file; "" = the export name
    std::string         printer_name;            // for the sentence; "" = the id
    bool                notify { true };         // the notification with "Open Work List"
    // PR 11, the print button's drop-down and the plate menu (`choice` is then empty): to the printer that
    // is selected in the slicer when the Work List can address it (a U1 on the LAN, a saved print-host
    // device, the Device tab's Bambu printer), else to the pool of the plate's model. Toolheads the person
    // chose on the Prepare tab for that U1 go along as the job's mapping; everything else is automatic.
    bool                selected_printer { false };
};

// GUI thread. Returns at once; the export runs here, the hub call on a worker, and `done` (if any)
// is called on the GUI thread with the outcome. `plate` < 0 = the current plate.
void add_plate(int plate, const Options& options, std::function<void(const Result&)> done = {});
// The menus' "Add to Work List": add_plate with selected_printer on.
void add_to_selected(int plate);

// GUI thread. Every sliced, printable plate, each as add_to_selected() would, one after the other; one
// notification at the end. Stops at the first refusal and says it.
void add_sliced_plates();

// Any thread but the GUI one: add_plate and wait for its outcome (up to 5 minutes). The instance
// route's way in.
Result add_plate_blocking(int plate, const Options& options);

} // namespace WorkListPlate
} // namespace GUI
} // namespace Slic3r
