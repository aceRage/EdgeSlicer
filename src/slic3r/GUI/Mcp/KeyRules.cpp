// The window-less part of the commands that press a key or turn the wheel. It includes no wx header: it is a unit of
// the library libslic3r_automation, which is built without wx.

#include "KeyRules.hpp"

#include <algorithm>
#include <cstdlib>
#include <initializer_list>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

struct NamedKey
{
    const char* name;
    int         code;    // the wxKeyCode; Tools/CanvasTools.cpp checks them against wx
    int         unicode; // what its wxEVT_CHAR types
};
const NamedKey kNamedKeys[] = {{"backspace", 8, 8}, {"tab", 9, 9},      {"enter", 13, 13},  {"escape", 27, 27}, {"space", 32, 32},
                               {"delete", 127, 0},  {"shift", 306, 0},  {"alt", 307, 0},    {"ctrl", 308, 0},   {"end", 312, 0},
                               {"home", 313, 0},    {"left", 314, 0},   {"up", 315, 0},     {"right", 316, 0},  {"down", 317, 0},
                               {"pageup", 366, 0},  {"pagedown", 367, 0}};

bool one_of(const std::string& name, std::initializer_list<const char*> names)
{
    return std::any_of(names.begin(), names.end(), [&name](const char* n) { return name == n; });
}

bool is_letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool is_digit(char c) { return c >= '0' && c <= '9'; }

std::string spelled(const KeyPress& key)
{
    return std::string(key.ctrl ? "Ctrl+" : "") + (key.alt ? "Alt+" : "") + (key.shift ? "Shift+" : "") + key.name;
}

} // namespace

bool parse_key(const std::string& name, bool shift, bool ctrl, bool alt, KeyPress& out, std::string& err)
{
    out       = KeyPress();
    out.name  = name;
    out.shift = shift;
    out.ctrl  = ctrl;
    out.alt   = alt;
    for (const NamedKey& named : kNamedKeys)
        if (name == named.name) {
            out.code     = named.code;
            out.modifier = one_of(name, {"shift", "ctrl", "alt"});
            out.ch       = out.modifier ? 0 : named.code;
            out.unicode  = named.unicode;
            if (out.modifier && (shift || ctrl || alt)) {
                err = "Press one modifier at a time: key shift, ctrl or alt takes no other";
                return false;
            }
            return true;
        }
    if (name.size() >= 2 && name.size() <= 3 && name[0] == 'f' && std::all_of(name.begin() + 1, name.end(), is_digit)) {
        const int number = std::atoi(name.c_str() + 1);
        if (number >= 1 && number <= 12) {
            out.function = true;
            return true;
        }
    }
    if (name.size() == 1 && name[0] > ' ' && name[0] <= '~') {
        const char c  = name[0];
        out.printable = true;
        if (is_letter(c)) {
            const char upper = char(c & ~0x20), lower = char(c | 0x20);
            if (c == upper && !ctrl && !alt)
                out.shift = true; // "A" is Shift+a
            out.name    = std::string(1, lower);
            out.code    = upper;
            // Ctrl+letter types the control character, as Windows does.
            out.ch      = ctrl ? upper - 'A' + 1 : out.shift ? upper : lower;
            out.unicode = out.ch;
            return true;
        }
        if (shift) {
            err = "Give the character itself, not Shift and the key it is on (\"?\", not Shift and \"/\")";
            return false;
        }
        out.code = c;
        // Ctrl with a digit or a sign types nothing.
        out.ch = out.unicode = ctrl ? 0 : c;
        return true;
    }
    err = "key is one character, or enter, escape, tab, space, backspace, delete, left, right, up, down, home, end, pageup, pagedown, shift, "
          "ctrl or alt; what is held with it goes in shift, ctrl and alt";
    return false;
}

std::string canvas_key_refusal(const KeyPress& key, bool tool_open)
{
    const auto of_the_window = [&key](const std::string& instead) {
        return spelled(key) + " is no key of the 3D view: it belongs to the window or the system and is not pressed here (" + instead + ")";
    };
    if (key.modifier)
        return {};
    if (key.function)
        return of_the_window("a menu item is clicked by widget_click");
    if (key.alt && !one_of(key.name, {"left", "right", "up", "down", "enter", "pageup", "pagedown"}))
        return of_the_window("a menu item is clicked by widget_click");
    if (key.ctrl) {
        // An allow list: a shortcut the window gets later is refused until somebody looked at it.
        const bool letter = key.printable && is_letter(key.name[0]) && one_of(key.name, {"a", "c", "d", "e", "k", "v", "x", "y", "z"});
        const bool view   = key.printable && key.name[0] >= '0' && key.name[0] <= '7';
        if (!letter && !view && !one_of(key.name, {"left", "right", "up", "down", "enter", "delete", "backspace", "home", "end"}))
            return of_the_window("plate_slice, export_gcode, project_save and the menu items do what the window's shortcuts do; sending and "
                                 "printing are a person's");
    }
    if (key.name == "z" && !key.ctrl && !tool_open)
        return of_the_window("view_set fits the camera");
    return {};
}

bool clipboard_key(const KeyPress& key)
{
    return (key.ctrl && one_of(key.name, {"c", "v", "x"})) || (key.shift && key.name == "delete");
}

std::string widget_key_refusal(const std::string& kind, const KeyPress& key, std::string& code)
{
    code = "refused_shortcut";
    if (key.ctrl || key.alt || key.function || key.modifier)
        return spelled(key) + " is a shortcut of the window or reads the real keyboard: it is not pressed on a control (menu items are clicked by "
                              "widget_click, canvas_key works in the 3D view)";
    code = "unsupported";
    if (one_of(kind, {"button", "checkbox", "switch", "toggle", "radio", "tab", "tabs", "tool", "menu_item", "label"}))
        return "A key on a " + kind + " would be a click on it: widget_click clicks it, and refuses what may not be clicked";
    const bool arrow = one_of(key.name, {"left", "right", "up", "down"});
    const bool page  = one_of(key.name, {"pageup", "pagedown"});
    bool       takes = false;
    std::string keys;
    if (kind == "combo") {
        takes = arrow || key.printable || one_of(key.name, {"enter", "space", "escape", "backspace"});
        keys  = "the arrows, enter, space, escape, backspace and a character";
    } else if (kind == "selector") {
        takes = arrow;
        keys  = "the arrows";
    } else if (kind == "spin") {
        takes = key.name == "up" || key.name == "down";
        keys  = "up and down (widget_set types a number)";
    } else if (kind == "text") {
        takes = page || key.name == "up" || key.name == "down" || key.name == "escape";
        keys  = "up, down, pageup, pagedown and escape (widget_set types text and commits it with enter)";
    } else if (kind == "check_tree") {
        takes = arrow || page || one_of(key.name, {"home", "end", "space"});
        keys  = "the arrows, home, end, pageup, pagedown and space";
    } else if (kind == "list" || kind == "object_list") {
        const bool objects = kind == "object_list";
        takes = arrow || page || one_of(key.name, {"home", "end", "escape"}) ||
                (objects && (key.name == "delete" || (key.printable && is_digit(key.name[0]))));
        keys  = std::string("the arrows, home, end, pageup, pagedown and escape") + (objects ? ", delete and a digit" : "");
    } else
        return "No key is pressed on a " + kind + " here";
    if (takes && (!key.shift || key.printable || kind == "list" || kind == "object_list"))
        return {};
    return "On a " + std::string(kind == "object_list" ? "list of objects" : kind) + " only these keys are pressed: " + keys;
}

bool valid_notches(int notches) { return notches != 0 && std::abs(notches) <= kMaxNotches; }

}}} // namespace Slic3r::GUI::Mcp
