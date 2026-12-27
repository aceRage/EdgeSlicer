#pragma once

// The parts of a window that paints itself, for the automation (widget_list, widget_click): a project tile, a nozzle
// tile, an AMS slot. The window names them; a click on one goes to the window's own mouse handlers at the point it gives.
// Reading them changes nothing. UI thread only.

#include <wx/gdicmn.h>
#include <wx/string.h>

#include <vector>

namespace Slic3r { namespace GUI {

struct AgentRegion
{
    const char* kind = "";      // "project_tile", "nozzle_tile", "ams_slot", "device_axis"
    wxString    label;          // what the part shows; the first of two with one label is the one above
    wxString    value;
    wxRect      rect;           // in the window's client coordinates; may lie outside what is scrolled into view
    int         checked = -1;   // 1 the current one, 0 another, -1 no such state
    wxPoint     at;             // the point of the part a click goes to
    bool        left = true;    // whether a command may left-click it
    const char* left_instead = ""; // what does it when not
    bool        hover = false;  // the window takes the part under the pointer from its movement: a click moves there first
};

class HasAgentRegions
{
public:
    virtual ~HasAgentRegions() = default;
    virtual std::vector<AgentRegion> agent_regions() const = 0;
};

}} // namespace Slic3r::GUI
