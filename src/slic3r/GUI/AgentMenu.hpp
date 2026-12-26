#pragma once

// The one way EdgeSlicer opens a popup menu. Everywhere but in agent test mode these are wxWindow::PopupMenu() and
// wxWindow::GetPopupMenuSelectionFromUser(), unchanged. In agent test mode the system draws no menu: a drawn menu runs
// a loop of its own that no command can answer. The menu is held open instead, in an event loop of ours on the opener's
// stack, until a command picks an entry or dismisses it (menu_list, menu_choose); then the entry's own event goes where
// a click sends it, still before the call returns, so an opener whose menu lives on its stack works as before.
// No call site names wx's two functions directly; tests/automation checks that.

#include <wx/gdicmn.h>

class wxMenu;
class wxMenuItem;
class wxWindow;

namespace Slic3r { namespace GUI {

// As window->PopupMenu(menu, pos).
bool popup_menu(wxWindow* window, wxMenu* menu, const wxPoint& pos = wxDefaultPosition);
// As window->GetPopupMenuSelectionFromUser(menu, pos): the id of the entry picked, or wxID_NONE.
int popup_menu_selection(wxWindow* window, wxMenu& menu, const wxPoint& pos = wxDefaultPosition);

namespace AgentMenu {

// Who answers a held menu: the automation runtime (Mcp/ModalTracker). Without one a menu is dismissed as it opens.
class Host
{
public:
    virtual ~Host() = default;
    // Returns once the menu is answered: the entry picked, or nullptr for a menu dismissed.
    virtual wxMenuItem* hold_menu(wxWindow& window, wxMenu& menu) = 0;
};

// UI thread only. nullptr takes the host away.
void  set_host(Host* host);
Host* host();

// Whether a menu or a picker is held: an opener waits on the stack below, so its window must not be closed
// (any_modal_dialog_showing()). Never outside agent test mode.
bool holding();
void set_holding(int change); // +1 as one is held, -1 as it is let go

} // namespace AgentMenu

}} // namespace Slic3r::GUI
