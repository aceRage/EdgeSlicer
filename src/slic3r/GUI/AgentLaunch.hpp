#pragma once

// The one way EdgeSlicer opens a web browser or hands a file to another program (MCP port, decision D15 of
// tests/design_orca_mcp_port.md): in agent test mode (--mcp) both are refused and logged, so a test copy an agent
// drives starts nothing outside itself. Everywhere else these are wxLaunchDefaultBrowser() and
// wxLaunchDefaultApplication(). No call site names those two directly; tests/automation checks that.
//
// Program launches that do not go through wx's two functions (the file manager, an external editor, Bambu Studio,
// Blender, post-processing scripts, a second EdgeSlicer, the hub's helpers) ask AgentTestMode::refuse() themselves.

#include "libslic3r/AgentTestMode.hpp"

#include <wx/string.h>
#include <wx/utils.h>

namespace Slic3r { namespace GUI {

inline bool launch_default_browser(const wxString& url, int flags = 0)
{
    if (Slic3r::AgentTestMode::refuse("opening a web browser"))
        return false;
    return ::wxLaunchDefaultBrowser(url, flags);
}

inline bool launch_default_application(const wxString& document, int flags = 0)
{
    if (Slic3r::AgentTestMode::refuse("opening a file or folder in another program"))
        return false;
    return ::wxLaunchDefaultApplication(document, flags);
}

}} // namespace Slic3r::GUI
