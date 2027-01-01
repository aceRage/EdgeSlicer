#pragma once

// The UI inspector: reads the wx window tree as an agent names it (widget_list, window_list).
//
// Edge, the MCP port (OrcaSlicer #17819). From upstream's UiInspector this keeps the names and the order of what
// it ports: what a window is (kind_of, label_of, value_of, checked_of), the rows of lists, the walk, the main menus,
// the list of top-level windows, and one action, click(), for a menu item, button, toggle or tab by its ref. Not
// ported, and absent rather than stubbed: every other action (input, key, mouse, reveal, popup menu capture), the
// canvas' GL toolbars, gizmos and plate icons, and the elements of web pages. A web view is listed as one node
// (Edge: Tools/WebTools.cpp reads what is in it).
// The 3D canvas is one node plus the ImGui items its last frame recorded (buttons, menus, sliders), listed by
// name; widget_click refuses those items, and widget_set types into the inputs among them (canvas_field_set).
//
// Reading changes nothing the app shows or holds, with two exceptions a person causes too: listing the main menus
// runs their update handlers first (update_menu_ui()), so each item is listed in the state it would show, and
// listing a shown 3D canvas draws one frame so the ImGui items match what is on screen (not while any canvas is
// inside render(), e.g. from a nested event loop: then its last published frame is listed).

#include "KeyRules.hpp"
#include "UiRefs.hpp"

#include <nlohmann/json.hpp>

#include <wx/dataview.h>
#include <wx/gdicmn.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class DropDown;
class wxAuiToolBar;
class wxMenu;
class wxMenuItem;
class wxNonOwnedWindow;
class wxTopLevelWindow;

namespace Slic3r { namespace GUI {

class GLCanvas3D;
struct AgentRegion;

namespace Mcp {

class ModalTracker;

// What a ref stands for. Upstream's other kinds (toolbar item, gizmo, plate icon, web element) come
// with the slices that list them. ImGuiItem is listed so widget_list can name canvas controls; the canvas commands
// work it (imgui_target()).
struct UiTarget
{
    enum class Kind { Window, MenuItem, Row, Tool, ImGuiItem, Region };
    Kind                kind = Kind::Window;
    wxWeakRef<wxWindow> window;       // Window: the window; MenuItem: the frame; Row: the list; Tool: the toolbar; ImGuiItem: the canvas
    int                 tool_id = -1; // Tool: the button's id in its toolbar
    int                 menu_id = -1; // MenuItem
    std::string         menu_path;    // "File>Export>Export G-code"
    std::string         name;         // Window: the text of the notebook page `page`; ImGuiItem: the recorded name; Region: "kind:label", or "kind:option:label"
    int                 page = -1;    // Window: a page of the notebook `window`
    GLCanvas3D*         canvas = nullptr; // ImGuiItem
    unsigned            imgui_id = 0;     // ImGuiItem
    // Row: the labels from the top of the list down to the row, and which of the rows with those labels.
    std::vector<std::string> row_path;
    int                      row_twin = 0; // Region: which of the parts with that kind and label
    // How to find it again in another session: {class, label?, name?, within?}, {option}, {menu}, {tab, within?}
    // or {row, within?}.
    nlohmann::json locator;
};

// A row of a list (a data view, a list box, a table or a list control).
struct ListRow
{
    std::vector<std::string> path;         // labels from the top: the row's own label last
    std::string              value;        // its other cells' text, joined with " | "
    int                      checked = -1; // its checkbox cell: 0/1; -1 for none
    bool                     enabled = true, selected = false;
    bool                     shown   = true; // every tree branch above it is expanded
    int                      depth   = 0;    // nesting below the list
    int                      twin    = 0;    // earlier rows of the list with the same path
    wxDataViewItem           item;           // a data view's row
    int                      index   = -1;   // the position of a row of any other list
};

// Input on its way to a control (UiInspector::turn_wheel(), press_key()): it runs after the call that asked for it
// returns to the event loop, and leaves its answer here. UI thread only.
struct SentInput
{
    bool           done = false;
    nlohmann::json result = nlohmann::json::object();
};

// A place for UiInspector::drag(): a point in an element (0 to 1 across and down it), or, without a ref, a pixel of the main
// window, counted as widget_list counts.
struct DragPlace
{
    std::string ref;
    double      across = 0.5, down = 0.5;
    int         x = 0, y = 0;
};

struct DragCall
{
    std::optional<DragPlace> from; // nothing: go on with the drag that `hold` left
    DragPlace                to;
    int                      steps = 8;
    bool                     shift = false, ctrl = false, alt = false;
    bool                     hold  = false; // leave the button down
};

struct SnapshotOptions
{
    std::string root = "all"; // all | main | dialog | popup
    int         max_nodes = 600;
    bool        include_menus = true;
    bool        visible_only  = true;
    std::string query; // case-insensitive substring filter on label/value/name/class/option, or a kind
};

class UiInspector
{
public:
    // `ui_generation` changes when the main window is rebuilt; refs from before are stale then.
    UiInspector(ModalTracker& modals, std::function<uint64_t()> ui_generation)
        : m_modals(modals), m_ui_generation(std::move(ui_generation))
    {}
    UiInspector(const UiInspector&)            = delete;
    UiInspector& operator=(const UiInspector&) = delete;

    // All of these must be called on the UI thread.
    // {tree, nodes, omitted?, dialogs?}. Throws ToolFailure for a root that is not there.
    nlohmann::json snapshot(const SnapshotOptions& options);
    // The shown top-level windows, the main one first and the modal dialogs last in the order they opened:
    // [{title, kind, modal, ref, x, y, width, height, state, resizable}].
    nlohmann::json windows();
    nlohmann::json window_entry(wxTopLevelWindow& window, bool modal);
    // A popup open from `owner` (a drop-down list, a popup panel), listed after it: {title, kind: "popup",
    // modal: false, owner, ref, class, x, y, width, height}. A menu the system draws is no window and is not listed.
    nlohmann::json popup_entry(wxWindow& popup, wxTopLevelWindow& owner);

    // Clicks what `ref` (from snapshot()) stands for, inside the app: the element's own event is handed
    // to its handler, queued to run right after the call returns. Supported: a menu item, a button (wxButton, our
    // Button and SideButton), a toggle (checkbox, switch, toggle button), a notebook tab, and a static text /
    // Label that listens for a mouse click (e.g. the Nozzles row's "Settings ›"). Throws ToolFailure for
    // a stale ref, an element that is hidden, disabled or hidden from automation, and any other kind.
    nlohmann::json click(const std::string& ref);

    // A right-click on what `ref` stands for: a window, or a part of one that paints itself (AgentRegions.hpp). Its own
    // handlers get the press, the release and, when they take neither, the request for a context menu, queued as a click
    // is. A menu it opens is held (ModalTracker). Throws as click() does.
    nlohmann::json right_click(const std::string& ref);

    // Gives the control `ref` stands for a value, inside the app, the way a person's edit does: the control gets
    // the value and its own change events are handed to its handlers, queued to run right after the call returns
    // (a change may open a dialog). Nothing is focused and no key is sent. Supported: a text field (wxTextCtrl, our
    // TextInput) and a number field (SpinInput, wxSpinCtrl, wxSpinCtrlDouble), a checkbox, switch, toggle or radio
    // button, a RadioGroup, a combo box, choice or list box (one of its rows, by label or by index; an editable
    // combo also takes free text that is not a row — secrets stay refused), and a slider.
    // `commit`, for a text field: "focus" (the field is left, which is when our setting fields store the value),
    // "enter" (Enter, then left), "enter_stay" (Enter, and the field is not left) or "none" (the text only). Throws ToolFailure as click() does, and for a value
    // the control cannot take (invalid_arguments, with the rows of a list), a read-only field (read_only), a
    // field that holds a secret and any other control (unsupported, with its class).
    nlohmann::json set_value(const std::string& ref, const nlohmann::json& value, const std::string& commit = "focus");

    // Turns the mouse wheel over what `ref` stands for: `notches` away from the hand (scrolls up) or, negative, towards
    // it. Queued, as a click is. The control under the middle of its visible part gets the wheel message the system
    // sends, in this process, and passes on what it does not use to the windows above it, as with a real wheel. `sent`
    // then holds what scrolled (`scrolled`: class, before, after) and the control's value before and after. Throws as
    // right_click() does.
    nlohmann::json turn_wheel(const std::string& ref, int notches, const std::shared_ptr<SentInput>& sent);
    // Presses a key on what `ref` stands for, `repeat` times with one release: the control's own key handlers get it, as
    // if it had the keyboard. Which keys on which kind: widget_key_refusal(). The window's shortcuts and a dialog's
    // default button are not reached. Queued, with its answer in `sent`. Throws as click() does.
    nlohmann::json press_key(const std::string& ref, const KeyPress& key, int repeat, const std::shared_ptr<SentInput>& sent);
    // Edge (mcp gaps 21): puts the keyboard focus on what `ref` stands for, as a person's Tab or click there would, and
    // so takes it from the control that has it: that one's own handlers run, and an open drop-down list closes. Queued,
    // with its answer in `sent`: `focused`, and `focus_on` when another window ended up with it. Throws as click() does,
    // and for a control that takes no focus (unsupported).
    nlohmann::json take_focus(const std::string& ref, const std::shared_ptr<SentInput>& sent);
    // Edge (mcp gaps 22): presses the button `ref` stands for and releases it only after the events the press caused have
    // run, as with a real mouse, where click() does both in one go: the control that had the focus is left, and a message
    // that opens over it comes between the two and takes the release. Our own Button and SideButton only (unsupported).
    // Queued, with its answer in `sent`: `pressed`, then `released` and `acted` (its click was raised). Throws as click() does.
    nlohmann::json press_then_release(const std::string& ref, const std::shared_ptr<SentInput>& sent);
    // Presses the left button at a place, moves in steps to another and lets go there: the window under the first place gets
    // the events, or the one that takes the mouse meanwhile. Only in this process: the real pointer and the real button do
    // not change, so code that asks the system for them does not see the drag. Queued, with its answer in `sent`. Throws as
    // click() does; the 3D view and web pages have tools of their own (unsupported).
    nlohmann::json drag(const DragCall& call, const std::shared_ptr<SentInput>& sent);
    // The canvas and the ImGui id of an item in the 3D view, or nothing for a ref of any other kind or a stale one.
    std::optional<std::pair<GLCanvas3D*, unsigned>> imgui_target(const std::string& ref) const;

    // The top-level window a ref from windows() or snapshot() stands for. Throws ToolFailure for a stale
    // ref (stale_ref), a ref of anything but a top-level window (unsupported) and a window hidden from
    // automation (hidden).
    wxTopLevelWindow* top_level(const std::string& ref);
    // top_level(), or the open popup (a drop-down list) the ref names.
    wxNonOwnedWindow* window_or_popup(const std::string& ref);

private:
    void walk(wxWindow* window, int depth, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& options);
    void add_imgui_items(GLCanvas3D& canvas, int depth, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& options);
    std::vector<wxWindow*> snapshot_roots(const SnapshotOptions& options);
    void add_menus(wxMenu* menu, const std::string& path, wxWindow* frame, int depth, std::vector<UiNode>& nodes, std::size_t& omitted,
                   const SnapshotOptions& options);
    bool push(UiNode node, UiTarget target, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& options);
    std::string add_ref(UiTarget target);
    // What a ref stands for, for an action on it. Throws for a stale ref (stale_ref) and, while a modal dialog is
    // open, for anything outside that dialog (dialog_open).
    const UiTarget& input_target(const std::string& ref);
    nlohmann::json  click_region(const UiTarget& target, bool right);

    ModalTracker&             m_modals;
    std::function<uint64_t()> m_ui_generation;
    RefTable<UiTarget>        m_refs;
    // drag() with `hold`: the window that gets the next events, and where the pointer is on the screen.
    wxWeakRef<wxWindow>       m_drag_window;
    wxPoint                   m_drag_at;
};

// The top-level window a window belongs to; for one in a popup, the window the popup opened from.
wxWindow* owning_window(wxWindow* w);
// Whether `w` or a window above it, up to its top-level window, is hidden from automation (kHiddenFromAutomation).
bool hidden_from_automation(const wxWindow* w);
// Whether a walk of the window tree leaves `w` and what is under it out.
bool skipped_by_walks(const wxWindow* w);
// The title of the window `w` belongs to, as a locator's `within`; "" in the main window.
std::string within_of(wxWindow* w);
// The shown popup windows that opened from `top` or from a window in it, in the order the window tree holds them.
std::vector<wxWindow*> popups_of(wxWindow* top);

// Whether a person could see `w` in its window (Shown): every window above it, up to its top-level window or
// popup, lets some of it through. A window or popup itself is Visible. Says nothing of IsShownOnScreen().
Shown shown_of(wxWindow* w);
// Throws unless `w` may be worked from here: a control on the Bambu Device tab, or in a popup or dialog opened from it, gives
// a printer its command, so it takes one only in agent test mode and while the pretend printer is selected.
void refuse_real_device(wxWindow* w);
// The same for a rectangle in screen coordinates that `parent` draws or holds.
Shown shown_in(wxWindow* parent, const wxRect& on_screen);
// Scrolls the panels above `w` that scroll so `w` lies inside them, by their own scrolling (no pointer, no key).
// Whether any moved.
bool scroll_into_view(wxWindow* w);
// The same for a part of `w`, in its client coordinates: `w` may be taller than the panel shows.
bool scroll_into_view(wxWindow* w, const wxRect& part);
// What a ref to a part of a self-painted window keeps of it: with the setting it belongs to, for two rows of one page can
// have one label.
std::string region_name(const AgentRegion& region);
// The parts of an open drop-down list, for widget_list and widget_click: each row it has now (`row`, checked when it is the
// picked one; `heading` for a group's title), then the favourite star of a row that has one (`favorite_star`, checked when it
// is a favourite). A row scrolled out of the list has its click point outside the window.
std::vector<AgentRegion> drop_down_regions(const ::DropDown& list);
// Picks a row of a combo box, choice or list as a person does by a click on it in the open list. Nothing for a row it
// does not have.
void pick_row(wxWindow* w, int index);

// A button of a toolbar that draws its own items (the title bar's File, Account, Calibration...).
struct ToolbarItem
{
    int         id = 0;
    std::string label;          // as shown; "" for a button that is an icon only
    std::string name;           // for a button without a label: "save", "undo", "close"..., else "tool<id>"
    std::string tip;            // its tooltip
    bool        enabled = true; // as the bar draws it
    int         checked = -1;   // a check or radio button: 0/1
    int         x = 0, y = 0, w = 0, h = 0; // in the bar's client coordinates; no size before the bar is laid out
};
// The bar's buttons in their order. Left out: separators, spacers, labels, controls (windows of their own) and
// buttons a laid-out bar gives no room.
std::vector<ToolbarItem> toolbar_items(wxAuiToolBar& bar);

// What a window is to an agent: "button", "checkbox", "text", ... or "" for plain containers.
std::string kind_of(wxWindow* w);
// What it shows as its value. A field that holds a secret (holds_secret()) shows none.
std::string value_of(wxWindow* w);
// Whether value_of() withholds the window's text.
bool holds_secret(wxWindow* w);
// Whether a text field called `label`, editing the setting `option`, holds a secret by what it is called: a
// password, an access code, an API key, a token, a serial number.
bool secret_by_name(const std::string& label, const std::string& option);
// The same for a text field of a panel in the 3D view (ImGuiWrapper::RecordedItem): drawn as a password, or called one.
bool secret_input(const std::string& kind, const std::string& name, const std::string& label);
// 1/0 for a control with an on/off state, 2 for a checkbox that shows neither, -1 for one without.
int checked_of(wxWindow* w);
std::string label_of(wxWindow* w);
// Config option key of a setting field ("parameter name: <key>" tooltip line), or "".
std::string option_key_of(wxWindow* w);
// A setting's label as its tab shows it, translated; "" for an unknown key.
std::string option_label(const std::string& key);
// The window's wx name, or "" when it is one wx gives every window of its class.
std::string meaningful_name(wxWindow* w);

// The options a selector lets pick one of, and which is picked; nothing for a window that is no selector. Here: a
// RadioGroup, a TabCtrl and a notebook with page titles.
struct SelectorChoices
{
    std::vector<std::string> options;
    int                      selected = -1;
    std::vector<int>         changes; // the sidebar's settings pages: how many settings are changed on each
};
std::optional<SelectorChoices> selector_choices(wxWindow* w);
// What widget_list says about it: its options and, of settings pages, how many settings are changed on those with any.
std::string selector_note(const SelectorChoices& choices);

// The rows of a control a person picks one of from a list: a combo box (wxComboBox, our ComboBox and the preset
// lists), a choice, a list box. Nothing for any other window.
struct Choices
{
    std::vector<std::string> labels;
    std::vector<bool>        blocked;       // a heading, a disabled row, a preset list's row that starts the wizard
    int                      selected = -1; // -1 for none, and for a list box that takes several
};
std::optional<Choices> choices_of(wxWindow* w);
// How many rows of a combo box a snapshot line names; the rest are counted ("+7 more").
constexpr std::size_t kListedOptions = 12;

// The rows of a list in the order it shows them, at most `limit`.
std::vector<ListRow> list_rows(wxWindow* list, std::size_t limit = std::numeric_limits<std::size_t>::max());
// Whether `w` lists rows (list_rows()).
bool is_row_list(wxWindow* w);
// The names of a list's shown columns; a data view column without a title is "#<position>".
std::vector<std::string> list_columns(wxWindow* list);

// Runs the update handlers a menu's opening runs, for the menu tree `menu` is in.
void update_menu_ui(wxMenu& menu, wxWindow& frame);
// Whether a person could pick the item: it and every submenu above it enabled.
bool menu_item_reachable(const wxMenuItem& item);

}}} // namespace Slic3r::GUI::Mcp
