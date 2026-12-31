#pragma once

// Pictures of the app's own windows, for window_screenshot.
//
// Edge, the MCP port (OrcaSlicer #17819). Upstream's ScreenCapture.cpp, ScreenCapture_win.cpp and
// ScreenCapture_mac.mm (2,058 lines) are NOT ported. They read windows through Windows Graphics Capture,
// ScreenCaptureKit and XGetImage, and read our popups from the screen (BitBlt from the screen's DC). Here:
//
//  - A 3D canvas is drawn into a framebuffer object and read back (GLCanvas3D::render_and_capture()). No window
//    system takes part, so it is the same on every platform.
//  - A top-level window is asked to print itself into a memory bitmap (Windows: PrintWindow on the window's own
//    handle, which must belong to this process; macOS, WindowCapture_mac.mm: the window's frame view draws itself
//    with -[NSView cacheDisplayInRect:toBitmapImageRep:], which needs no screen-recording permission and works for
//    a window that is see-through or covered). The 3D canvas in it, which both leave blank, is filled in from its
//    framebuffer capture.
//  - Nothing reads the screen, the desktop, a monitor or another process's window, and nothing here has a way to:
//    there is no screen DC, no capture item and no window handle that did not come from a wx window of ours.
//    tests/automation/test_agent_test_mode.cpp scans the sources for such calls.
//  - Linux has no window pictures in this build: capture_window() answers "unsupported" there. No
//    ScreenCaptureKit, no screen-recording permission, no fall-back to the screen anywhere.
//
// Not in a window's picture: open menus, drop-down lists and tooltips (each is a window of its own), and other
// top-level windows of ours that lie over it.

#include "slic3r/GUI/Mcp/McpImage.hpp"

#include <string>

class wxNonOwnedWindow;

namespace Slic3r { namespace GUI {

class GLCanvas3D;

namespace Mcp {

struct WindowCapture
{
    RgbImage    image;
    std::string source;              // "framebuffer", "print_window" (Windows) or "cache_display" (macOS)
    bool        approximate = false; // a part may not be what the window shows; `note` says which
    std::string note;
};

// Whether this build pictures top-level windows (Windows and macOS). The canvas target works everywhere.
bool window_capture_supported();

// The 3D view the main window shows now (Prepare, Preview or Assemble), or null.
GLCanvas3D* shown_canvas();

// The canvas's frame at its own size. UI thread. False with `err` and a `code` (not_shown, capture_failed).
bool capture_canvas(GLCanvas3D& canvas, WindowCapture& out, std::string& err, std::string& code);

// A top-level window (or an open popup) of this process, frame and title bar included, with the shown 3D canvas filled in. UI
// thread. False with `err` and a `code`: unsupported (not Windows), not_shown (hidden or minimized),
// not_own_window, capture_failed.
bool capture_window(wxNonOwnedWindow& window, WindowCapture& out, std::string& err, std::string& code);

}}} // namespace Slic3r::GUI::Mcp
