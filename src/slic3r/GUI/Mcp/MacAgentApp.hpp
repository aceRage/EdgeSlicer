#pragma once

// macOS only, agent test mode only (--mcp): a test copy that never takes the owner's screen.
//
// macOS has no private desktop like the Win32 one the launcher gives a copy on Windows. Here the copy shares the
// owner's desktop and stays out of it:
//  - it is never the active app and has no Dock tile: the activation policy is "prohibited", set before NSApp
//    finishes launching (as the hub sets "accessory" for itself, RemoteHub.cpp);
//  - every window it shows is fully transparent, lets clicks through to what lies under it and casts no shadow.
//    A wx window is set so as it is shown (wxEVT_SHOW comes before the window is ordered on screen), the main
//    frame and the start-up splash included; a window the system draws for the app (a message box) as it is
//    ordered on screen. Alpha and not ordering out: a modal session orders its dialog and the main window back
//    on screen, and the main window stays.
// Nothing here sends a key or a pointer event, and nothing reads the screen.
//
// tools/mcp/edge_mcp.py starts the copy this way and checks, read only, that it never comes to the front or shows a window.

#include <string>

class wxWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

// GUI_Run, under --mcp, before the application object exists: the prohibited activation policy at
// NSApplicationWillFinishLaunching, the event filter that hides each top-level wx window as it is shown, and the
// same for every window of the process as it is ordered on screen.
void mac_agent_app_start();

// The top-level window holding `window`: transparent, click-through, no shadow. UI thread.
void mac_agent_hide_window(wxWindow& window);

// While a system message box is open, runs wx's queued events (CallAfter) from the main queue, which the box's
// modal loop serves and wx's loop, paused under it, does not: the macOS counterpart of the message hook wx runs
// them from in a native modal loop on Windows. Nothing when no box is open. Any thread.
void mac_agent_run_pending_in_alert();

// Clicks the button titled `label` of the open system message box (the app's modal NSAlert), in this process: the
// button's own performClick:, no pointer event. Any thread: an open alert runs none of wx's events, so the click
// is run by the main queue, which its modal loop serves. False when no such alert or button is there within
// `timeout_ms`.
bool mac_agent_press_alert_button(const std::string& label, int timeout_ms);

}}} // namespace Slic3r::GUI::Mcp
