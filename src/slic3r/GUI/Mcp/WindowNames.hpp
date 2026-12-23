#pragma once

// The window names the MCP tools read. A header of their own, so that a window that sets one includes nothing more.
namespace Slic3r { namespace GUI { namespace Mcp {

// The name of a window the MCP GUI tools never see: widget_list, window_list and widget_click skip it and what is
// inside it, and window_screenshot refuses it. Upstream gives it to its Action Replay window and to the window that
// changes the Python scripts setting; no EdgeSlicer window carries it yet. A modal dialog of that name is still
// tracked here (app_state lists it and dialog_answer can press its buttons): upstream leaves such a dialog out of
// its tracker, which this port does not.
inline constexpr char kHiddenFromAutomation[] = "OrcaHiddenFromMcp";

// The name of a text field that holds a secret its dialog shows in plain text, such as a printer's
// access code: a modal dialog's description writes its value as [******] (describe_dialog()). A field
// with password style, or a setting field for a password or key, needs no name.
inline constexpr char kSecretField[] = "OrcaSecretForMcp";

}}} // namespace Slic3r::GUI::Mcp
