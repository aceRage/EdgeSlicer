#include <catch2/catch.hpp>

// Edge: the window-less part of canvas_key, widget_key and the wheel (KeyRules.hpp): how a key is named, what is sent
// for it, and which keys are refused where.

#include "slic3r/GUI/Mcp/KeyRules.hpp"

#include <string>

using namespace Slic3r::GUI::Mcp;

namespace {

KeyPress key(const std::string& name, bool shift = false, bool ctrl = false, bool alt = false)
{
    KeyPress    out;
    std::string err;
    INFO(name);
    const bool ok = parse_key(name, shift, ctrl, alt, out, err);
    INFO(err);
    REQUIRE(ok);
    return out;
}

bool taken(const std::string& name, bool shift = false, bool ctrl = false, bool alt = false)
{
    KeyPress    out;
    std::string err;
    const bool  ok = parse_key(name, shift, ctrl, alt, out, err);
    CHECK(ok == err.empty());
    return ok;
}

// The code a key on a control is refused with; "" when it is pressed.
std::string refused(const std::string& kind, const KeyPress& k)
{
    std::string code;
    const std::string why = widget_key_refusal(kind, k, code);
    return why.empty() ? std::string() : code;
}

} // namespace

TEST_CASE("Mcp keys: a letter is sent as the system sends it", "[Mcp][McpKeys]")
{
    CHECK(key("a").code == 'A');
    CHECK(key("a").ch == 'a');
    CHECK_FALSE(key("a").shift);
    CHECK(key("A").shift); // Shift+a
    CHECK(key("A").ch == 'A');
    CHECK(key("a", true).ch == 'A');
    CHECK(key("z", false, true).code == 'Z');
    CHECK(key("z", false, true).ch == 26); // Ctrl+Z types a control character
    CHECK_FALSE(key("Z", false, true).shift);
    CHECK(key("5").ch == '5');
    CHECK(key("5", false, true).ch == 0); // Ctrl+5 types nothing
    CHECK(key("enter").ch == 13);
    CHECK(key("delete").unicode == 0);
    CHECK(key("left").ch == key("left").code);
    CHECK(key("shift").ch == 0);
    CHECK(key("shift").modifier);
}

TEST_CASE("Mcp keys: what is no key is refused", "[Mcp][McpKeys]")
{
    for (const char* name : {"", "ab", "Enter", "ctrl+z", "f0", "f13", " ", "\t", "\x7f", "\xc3\xa9"}) {
        INFO(name);
        CHECK_FALSE(taken(name));
    }
    CHECK_FALSE(taken("/", true));       // "?" is given as itself
    CHECK_FALSE(taken("shift", false, true));
    CHECK(taken("?"));
    CHECK(taken("f5"));                  // named, and refused below
}

TEST_CASE("Mcp keys: the 3D view gets its own keys and none of the window's", "[Mcp][McpKeys]")
{
    for (const char* name : {"a", "c", "d", "e", "k", "v", "x", "y", "z", "0", "7", "left", "enter", "delete"}) {
        INFO(name);
        CHECK(canvas_key_refusal(key(name, false, true), false).empty());
    }
    for (const char* name : {"m", "s", "?", "1", "delete", "escape", "tab", "space", "pageup", "home", "shift"}) {
        INFO(name);
        CHECK(canvas_key_refusal(key(name), false).empty());
    }
    // Every other Ctrl key, with and without Shift: what a new shortcut of the window would be is refused too.
    for (const char* name : {"b", "f", "g", "h", "i", "j", "l", "m", "n", "o", "p", "q", "r", "s", "t", "u", "w", "8", "9", ",", "tab", "pageup",
                             "pagedown", "space", "escape"}) {
        INFO(name);
        CHECK_FALSE(canvas_key_refusal(key(name, false, true), true).empty());
        if (std::string(name) != ",")
            CHECK_FALSE(canvas_key_refusal(key(std::string(name) == "8" || std::string(name) == "9" ? "g" : name, true, true), true).empty());
    }
    CHECK_FALSE(canvas_key_refusal(key("f4", false, false, true), true).empty()); // Alt+F4
    CHECK_FALSE(canvas_key_refusal(key("f5"), true).empty());
    CHECK_FALSE(canvas_key_refusal(key("space", false, false, true), true).empty());
    CHECK_FALSE(canvas_key_refusal(key("tab", false, false, true), true).empty());
    CHECK_FALSE(canvas_key_refusal(key("z"), false).empty()); // the window's
    CHECK(canvas_key_refusal(key("z"), true).empty());        // an open tool may take it
    CHECK(canvas_key_refusal(key("left", false, false, true), true).empty());
}

TEST_CASE("Mcp keys: the clipboard keys of a text field are known", "[Mcp][McpKeys]")
{
    for (const char* name : {"c", "v", "x"}) {
        CHECK(clipboard_key(key(name, false, true)));
        CHECK_FALSE(clipboard_key(key(name)));
    }
    CHECK(clipboard_key(key("delete", true)));
    CHECK_FALSE(clipboard_key(key("delete")));
    CHECK_FALSE(clipboard_key(key("a", false, true)));
}

TEST_CASE("Mcp keys: the tree of Customize view takes the keys it uses", "[Mcp][McpKeys]")
{
    for (const char* name : {"left", "right", "up", "down", "home", "end", "pageup", "pagedown", "space"}) {
        INFO(name);
        CHECK(refused("check_tree", key(name)).empty());
        CHECK(refused("check_tree", key(name, true)) == "unsupported");
    }
    for (const char* name : {"enter", "a", "delete", "tab", "escape"}) {
        INFO(name);
        CHECK(refused("check_tree", key(name)) == "unsupported");
    }
    CHECK(refused("check_tree", key("z", false, true)) == "refused_shortcut");
}

TEST_CASE("Mcp keys: a key is no way around a refused click", "[Mcp][McpKeys]")
{
    for (const char* kind : {"button", "checkbox", "switch", "toggle", "radio", "tab", "label", "slider", "choice", "canvas", "dialog", "window", "panel"})
        for (const char* name : {"enter", "space", "y", "tab", "escape", "down"}) {
            INFO(kind << " " << name);
            CHECK(refused(kind, key(name)) == "unsupported");
        }
    // Enter stores what is typed: widget_set, with its refusals.
    for (const char* kind : {"text", "spin"})
        for (const char* name : {"enter", "a", "5", "delete", "backspace", "space"}) {
            INFO(kind << " " << name);
            CHECK(refused(kind, key(name)) == "unsupported");
        }
    for (const char* kind : {"combo", "text", "list", "object_list", "button"}) {
        INFO(kind);
        CHECK(refused(kind, key("g", true, true)) == "refused_shortcut");
        CHECK(refused(kind, key("a", false, true)) == "refused_shortcut");
        CHECK(refused(kind, key("f", false, false, true)) == "refused_shortcut");
        CHECK(refused(kind, key("f5")) == "refused_shortcut");
    }
}

TEST_CASE("Mcp keys: what each control takes", "[Mcp][McpKeys]")
{
    CHECK(refused("combo", key("down")).empty());
    CHECK(refused("combo", key("enter")).empty());
    CHECK(refused("combo", key("p")).empty());
    CHECK(refused("combo", key("P")).empty()); // a capital is Shift and the letter
    CHECK(refused("combo", key("delete")) == "unsupported");
    CHECK(refused("selector", key("right")).empty());
    CHECK(refused("spin", key("up")).empty());
    CHECK(refused("spin", key("left")) == "unsupported");
    CHECK(refused("text", key("pagedown")).empty());
    CHECK(refused("list", key("end", true)).empty());
    CHECK(refused("list", key("delete")) == "unsupported");
    CHECK(refused("object_list", key("delete")).empty());
    CHECK(refused("object_list", key("2")).empty());
    CHECK(refused("object_list", key("a")) == "unsupported");
}

TEST_CASE("Mcp wheel: notches are a small whole number and not 0", "[Mcp][McpKeys]")
{
    CHECK(valid_notches(1));
    CHECK(valid_notches(-50));
    CHECK_FALSE(valid_notches(0));
    CHECK_FALSE(valid_notches(51));
    CHECK_FALSE(valid_notches(-51));
}
