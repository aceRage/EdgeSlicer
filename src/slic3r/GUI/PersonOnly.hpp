#ifndef slic3r_GUI_PersonOnly_hpp_
#define slic3r_GUI_PersonOnly_hpp_

#include <functional>
#include <string>

class wxWindow;

namespace Slic3r {
namespace GUI {

// Controls that take their answer from the person at the computer only: the MCP endpoint
// (GUI/Mcp: widget_click, widget_set, dialog_answer) refuses them with code `person_only` and `why`.
// UI thread. The mark goes with the window.
//
// `applies` (optional) is asked at each attempt: a switch that may be turned off by anyone but on by the
// person only returns true while it is off.
void mark_person_only(wxWindow* window, const std::string& why, std::function<bool()> applies = {});

// `why` when the control is marked and the mark applies now, "" otherwise.
std::string person_only_reason(const wxWindow* window);

} // namespace GUI
} // namespace Slic3r

#endif
