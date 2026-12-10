#pragma once

// The UI inspector: reads the wx window tree as an agent names it (widget_list, window_list).
//
// Edge, phase 3 of the MCP port (OrcaSlicer #17819), first slice: the read side only. From upstream's UiInspector
// this keeps the names and the order of what it ports: what a window is (kind_of, label_of, value_of, checked_of),
// the rows of lists, the walk, the main menus and the list of top-level windows. Left for the later slices, and
// absent rather than stubbed so they slot in: resolve() and every action (click, input, key, mouse, reveal, popup
// menu capture), the canvas' own items (toolbars, gizmos, ImGui, plate icons) and the elements of web pages. A
// canvas and a web view are each listed as one node.
//
// Nothing here changes what the app shows or holds, with one exception a person causes too by opening a menu:
// listing the main menus runs their update handlers first (update_menu_ui()), so each item is listed in the state
// it would show.

#include "UiRefs.hpp"

#include <nlohmann/json.hpp>

#include <wx/dataview.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

class wxMenu;
class wxMenuItem;
class wxTopLevelWindow;

namespace Slic3r { namespace GUI { namespace Mcp {

class ModalTracker;

// What a ref stands for. Upstream's other kinds (toolbar item, gizmo, ImGui item, plate icon, web element) come
// with the slices that list them.
struct UiTarget
{
    enum class Kind { Window, MenuItem, Row };
    Kind                kind = Kind::Window;
    wxWeakRef<wxWindow> window;       // Window: the window; MenuItem: the frame; Row: the list
    int                 menu_id = -1; // MenuItem
    std::string         menu_path;    // "File>Export>Export G-code"
    std::string         name;         // Window: the text of the notebook page `page`
    int                 page = -1;    // Window: a page of the notebook `window`
    // Row: the labels from the top of the list down to the row, and which of the rows with those labels.
    std::vector<std::string> row_path;
    int                      row_twin = 0;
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

struct SnapshotOptions
{
    std::string root = "all"; // all | main | dialog | popup
    int         max_nodes = 400;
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

    // Phase 3c. Clicks what `ref` (from snapshot()) stands for, inside the app: the element's own event is handed
    // to its handler, queued to run right after the call returns. Supported: a menu item, a button (wxButton, our
    // Button and SideButton), a toggle (checkbox, switch, toggle button) and a notebook tab. Throws ToolFailure for
    // a stale ref, an element that is hidden, disabled or hidden from automation, and any other kind.
    nlohmann::json click(const std::string& ref);

    // Phase 4. The top-level window a ref from windows() or snapshot() stands for. Throws ToolFailure for a stale
    // ref (stale_ref), a ref of anything but a top-level window (unsupported) and a window hidden from
    // automation (hidden).
    wxTopLevelWindow* top_level(const std::string& ref);

private:
    void walk(wxWindow* window, int depth, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& options);
    std::vector<wxWindow*> snapshot_roots(const SnapshotOptions& options);
    void add_menus(wxMenu* menu, const std::string& path, wxWindow* frame, int depth, std::vector<UiNode>& nodes, std::size_t& omitted,
                   const SnapshotOptions& options);
    bool push(UiNode node, UiTarget target, std::vector<UiNode>& nodes, std::size_t& omitted, const SnapshotOptions& options);
    std::string add_ref(UiTarget target);

    ModalTracker&             m_modals;
    std::function<uint64_t()> m_ui_generation;
    RefTable<UiTarget>        m_refs;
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

// What a window is to an agent: "button", "checkbox", "text", ... or "" for plain containers.
std::string kind_of(wxWindow* w);
// What it shows as its value. A field that holds a secret (holds_secret()) shows none.
std::string value_of(wxWindow* w);
// Whether value_of() withholds the window's text.
bool holds_secret(wxWindow* w);
// Whether a text field called `label`, editing the setting `option`, holds a secret by what it is called: a
// password, an access code, an API key, a token, a serial number.
bool secret_by_name(const std::string& label, const std::string& option);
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
};
std::optional<SelectorChoices> selector_choices(wxWindow* w);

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
