#pragma once

// Edge: the window-less part of the commands that press a key or turn the wheel (canvas_key, widget_key, the wheel of
// canvas_click and widget_click): what a caller may name, and which keys go where. No wx and no application here.
//
// A key is handed to the 3D view or to one control as an event of that window. The window's own shortcuts (a
// wxEVT_CHAR_HOOK of the frame, its accelerators) and the default button of a dialog are found by the system on the way
// there, so an event made here never meets them. What they do has commands of its own, some of which only a person may
// use (send, print, quit), so such a key is refused by name instead of being swallowed.

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

struct KeyPress
{
    std::string name;            // "a", "7", "enter", "pageup", "shift" ...
    int         code    = 0;     // of wxEVT_KEY_DOWN and wxEVT_KEY_UP: a wxKeyCode; for a letter its upper case
    int         ch      = 0;     // the key code of the wxEVT_CHAR between them, 0 when the system sends none
    int         unicode = 0;     // its character, 0 for a key that types none
    bool        modifier = false, printable = false, function = false;
    bool        shift = false, ctrl = false, alt = false; // held with it
};

// Reads a key: one printable ASCII character, or enter, escape, tab, space, backspace, delete, left, right, up, down,
// home, end, pageup, pagedown, shift, ctrl, alt, f1 to f12. False, with `err` saying why, for anything else.
bool parse_key(const std::string& name, bool shift, bool ctrl, bool alt, KeyPress& out, std::string& err);

// Why this key is not pressed in the 3D view, or "" when it is. `tool_open`: a tool of the view is open.
std::string canvas_key_refusal(const KeyPress& key, bool tool_open);
// Whether a text field that has the keys would copy to or paste from the clipboard, which the test copy shares with the
// person at this computer.
bool clipboard_key(const KeyPress& key);

// Why this key is not pressed on a control of the kind widget_list calls `kind` ("object_list" for the list of
// objects), or "" when it is. `code` is refused_shortcut, or unsupported for a control that takes no such key here.
std::string widget_key_refusal(const std::string& kind, const KeyPress& key, std::string& code);

constexpr int kMaxKeyRepeat = 50;
constexpr int kMaxNotches   = 50;
// Notches of the wheel: a whole number, not 0, at most kMaxNotches either way.
bool valid_notches(int notches);

}}} // namespace Slic3r::GUI::Mcp
