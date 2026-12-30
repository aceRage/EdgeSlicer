#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// The part of a label ImGui shows, as text: "Move##gizmo" -> "Move", "###id" -> "", and Orca's
// icon glyphs and color markers left out.
std::string clean_imgui_label(const std::string& label);
// The id part of a label, which names a control whose shown label is empty or says little:
// "##cursor_radius" -> "cursor_radius", "Select##select_source_volume" -> "select_source_volume",
// "N###extruder_color_N" -> "extruder_color_N", "Move" -> "".
std::string imgui_label_name(const std::string& label);
// A text a panel draws, as text: all its lines, without the icon glyphs and color markers; what may be a secret is
// masked. `cut` says whether it was longer than a reply gives of one text and lost its end.
std::string clean_imgui_text(const std::string& text, bool& cut);
// An ImGui window as locators name it: the shown title of its top window, so a panel's child
// windows ("Move##gizmo/##body_1A2B3C4D") count as the panel.
std::string imgui_window_label(const std::string& window);

// One line of widget_list's reply.
struct UiNode
{
    std::string ref;     // "w12", "m3", "t5", "z2", "g7"
    std::string kind;    // button, checkbox, text, menu_item, gltoolbar, gizmo, imgui, canvas, dialog, ...
    std::string cls;     // C++ class without namespaces, for wx windows
    std::string label;
    std::string value;
    std::string name;    // wx name, when it is not a default one
    std::string option;  // config option key of a setting field
    std::string window;  // the ImGui window an ImGui item or text is in
    std::string note;    // anything else worth saying, e.g. "clipped"
    std::string shown;   // "" for one a person can see; else "scrolled out" or "off-screen" (Shown)
    bool        enabled = true;
    bool        focused = false;
    int         checked = -1; // -1 not checkable, 0/1 state, 2 neither (checked_of())
    // Selected row of a combo / choice / RadioGroup (0-based); -1 when none or not a list control.
    // Edges agents disambiguate rows that share a label (e.g. every filament "PLA").
    int         selection = -1;
    int         depth   = 0;
    int         x = 0, y = 0, w = 0, h = 0; // client coordinates in the parent window / canvas
};

// Compact indented text, one node per line, e.g. `  [w12] button "Slice plate"`.
std::string format_snapshot(const std::vector<UiNode>& nodes, std::size_t omitted);

// ---- whether a control can be seen in its window -------------------------------------------------

// A rectangle; every rectangle of one question is in the same coordinates (the screen's).
struct UiRect
{
    int x = 0, y = 0, w = 0, h = 0;
};

// The part two rectangles share; one without area when they share none.
UiRect intersection(const UiRect& a, const UiRect& b);

// A window above a control, by what it lets through: its client area, and whether it scrolls its content.
struct ClipStep
{
    UiRect client;
    bool   scrolls_x = false, scrolls_y = false;
};

// Whether a person could see a control and click it:
// Visible: some of it lies inside every window above it.
// ScrolledOut: none of it lies inside a window above it that scrolls the way the control is out: scrolling
//   brings it back.
// OffScreen: it has no size (no room for it in its row), or it lies outside a window above it that does not
//   scroll that way (past the window's edge).
enum class Shown { Visible, ScrolledOut, OffScreen };

// `above`: the windows above the control, the nearest first, up to its top-level window or popup.
Shown shown_within(const UiRect& control, const std::vector<ClipStep>& above);
// The mark a snapshot line carries: "", "scrolled out", "off-screen".
std::string shown_mark(Shown shown);

// How far, in pixels, a scrolled area has to move along one axis so a control at `pos` (from the start of the
// area's client part) of `size` lies inside `client_size`: negative towards the start. A control longer than the
// area is brought to its start. 0 when it is inside already.
int scroll_delta(int pos, int size, int client_size);
// That distance in scroll units of `pixels_per_unit`, rounded away from 0 so the control is wholly inside; 0 for
// an axis that does not scroll.
int scroll_units(int delta, int pixels_per_unit);

// ---- a value for a control (widget_set) ---------------------------------------------------------

// What a value says for a checkbox or switch: true / false, on / off, yes / no, 1 / 0, checked / unchecked, in
// any case; a JSON boolean, or the number 0 or 1. Nothing for anything else.
std::optional<bool> wanted_checked(const nlohmann::json& value);
// The text of a value for a text field: a string as it is, a number as JSON writes it (0.2, 3), a boolean as 1
// or 0. Nothing for null, an array or an object.
std::optional<std::string> wanted_text(const nlohmann::json& value);

// Which row of a list of choices a value names.
struct OptionPick
{
    int            index = -1; // the row, or -1 with `error` saying why not
    std::string    error;
    nlohmann::json details;    // for a failure: {options: [{index, label}...], omitted?}
};
// A whole number is the row's index, from 0. A string is the row's label: as shown, else without regard to case
// and outer spaces. A label more than one row has is no pick: the error lists their indexes. `blocked` rows
// (headings, separators, rows that open something else) cannot be picked.
OptionPick pick_option(const std::vector<std::string>& options, const nlohmann::json& value, const std::vector<bool>& blocked = {});
// The note of a combo's line in a snapshot: "options: A | B | C", and for a list longer than `cap`
// "options: A | B (+7 more)". Rows are in order, so a row's place is its index from 0; a row without a label
// shows as "-".
std::string options_note(const std::vector<std::string>& options, std::size_t cap);
// The rows as a failure lists them, at most `cap`: {options: [{index, label}], omitted?}.
nlohmann::json options_listing(const std::vector<std::string>& options, std::size_t cap);

// One item of a popup menu, from a walk that lists a submenu before its items.
struct MenuEntry
{
    std::string label;          // as shown, without mnemonic and accelerator
    int         parent  = -1;   // the entry of the submenu holding it; -1 at the top
    int         id      = 0;
    bool        enabled = true; // false under a disabled submenu too
    bool        checkable = false, checked = false, submenu = false;
    std::string path;           // set by name_menu_entries()
};

// Gives each entry its path: the labels from the top, joined with '>'. A label repeated among its
// siblings is numbered from its second time on ("Change Filament>Generic PLA #2"), so each path
// names one item. `current` is the marker a menu appends to the item in use (" (current)"); the
// numbering leaves it out, so the numbers stay when another item is in use.
void name_menu_entries(std::vector<MenuEntry>& entries, const std::string& current);
// {items, disabled?, checked?}: the paths of the items that run something (under the submenu entry
// `under`, or all of them for -1), then those of them that are disabled and those checked.
nlohmann::json menu_listing(const std::vector<MenuEntry>& entries, int under = -1);
// The entry `path` names. Labels match case-insensitively, `current` and a trailing "..." may be
// left out, and "#2" picks a label's second time among its siblings. A submenu or a disabled item
// can't run: null then, as with no match, with `err` saying why and `details` what there is to pick.
const MenuEntry* find_menu_entry(const std::vector<MenuEntry>& entries, const std::string& path, const std::string& current,
                                 std::string& err, nlohmann::json& details);

// The labels a row locator names, from the top: {row: "Cube>Cylinder"}, or an array of labels, which
// the journal writes when a label holds '>'. Throws ToolFailure for anything else.
std::vector<std::string> row_segments(const nlohmann::json& row);
// What a locator records for a row's labels from the top: joined with '>', or the array when one
// holds '>'.
nlohmann::json row_locator(const std::vector<std::string>& path);
// Whether `wanted` names a row whose labels from the top are `path`: it matches the path's last
// segments, so the plate an object is on may be left out. A label matches as shown or without
// `current`, the marker a list appends to the item in use.
bool row_matches(const std::vector<std::string>& path, const std::vector<std::string>& wanted, const std::string& current);

// A plate's icons in the Prepare view, by the picking action PartPlate gives each: "plate" (0, the
// plate itself), "delete", "orient", "arrange", "lock", "settings", "name", "move_to_front",
// "filament_map", "imex_mode". The bed picking id of plate p's icon a is p * kPlateIconCount + a.
constexpr int kPlateIconCount = 10;
// The action an icon name stands for, or -1.
int plate_icon_action(const std::string& name);
// The name of an action, or "" outside 0..kPlateIconCount-1.
std::string plate_icon_name(int action);
// {plate, action} of a bed picking id.
std::pair<int, int> plate_icon_of(int picking_id);

// The refs widget_list hands out. Ids are never reused, so two clients can't confuse each other's
// refs; each stores what it points at and how to tell whether that still exists, plus the UI
// generation it was taken in (a rebuilt main window invalidates every ref).
template<class Payload> class RefTable
{
public:
    static constexpr std::size_t kMaxRefs = 20000;

    std::string add(char kind, uint64_t generation, Payload payload, std::function<bool()> alive)
    {
        std::string ref = std::string(1, kind) + std::to_string(++m_next);
        m_entries.emplace(ref, Entry{generation, std::move(payload), std::move(alive)});
        m_order.push_back(ref);
        while (m_order.size() > kMaxRefs) {
            m_entries.erase(m_order.front());
            m_order.pop_front();
        }
        return ref;
    }

    // The payload of a live ref, or nullptr with `err` saying why not.
    const Payload* resolve(const std::string& ref, uint64_t generation, std::string& err) const
    {
        auto it = m_entries.find(ref);
        if (it == m_entries.end()) {
            err = "Unknown ref " + ref + "; call widget_list again";
            return nullptr;
        }
        if (it->second.generation != generation || (it->second.alive && !it->second.alive())) {
            err = "Stale ref " + ref + ": the element is gone or the window was rebuilt; call widget_list again";
            return nullptr;
        }
        return &it->second.payload;
    }

private:
    struct Entry
    {
        uint64_t              generation;
        Payload               payload;
        std::function<bool()> alive;
    };
    std::map<std::string, Entry> m_entries;
    std::deque<std::string>      m_order;
    uint64_t                     m_next = 0;
};

}}} // namespace Slic3r::GUI::Mcp
