#include "AgentMenu.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <wx/menu.h>
#include <wx/weakref.h>
#include <wx/window.h>

namespace Slic3r { namespace GUI {

namespace {

AgentMenu::Host*& current_host()
{
    static AgentMenu::Host* host = nullptr;
    return host;
}

// Holds the menu for an answer. nullptr: dismissed, or nobody is there to answer.
wxMenuItem* held_choice(wxWindow& window, wxMenu& menu)
{
    if (current_host() == nullptr) {
        AgentTestMode::refuse("opening a menu with nobody to answer it");
        return nullptr;
    }
    return current_host()->hold_menu(window, menu);
}

} // namespace

namespace AgentMenu {

void  set_host(Host* host) { current_host() = host; }
Host* host() { return current_host(); }

namespace {
int g_holding = 0;
}

bool holding() { return g_holding > 0; }
void set_holding(int change) { g_holding += change; }

} // namespace AgentMenu

bool popup_menu(wxWindow* window, wxMenu* menu, const wxPoint& pos)
{
    if (!AgentTestMode::enabled())
        return window->PopupMenu(menu, pos);
    if (window == nullptr || menu == nullptr)
        return false;
    const wxWeakRef<wxWindow>        alive(window);
    const wxMenuInvokingWindowSetter invoking(*menu, window);
    menu->UpdateUI(); // as the system's popup does before it shows
    wxMenuItem* const item = held_choice(*window, *menu);
    if (item == nullptr || alive.get() == nullptr)
        return true;
    // What wx does with a click (wxMenu::MSWCommand): a radio entry already picked does nothing, a check entry turns.
    int checked = -1;
    if (item->IsCheckable()) {
        if (item->GetKind() == wxITEM_RADIO && item->IsChecked())
            return true;
        item->Check(!item->IsChecked());
        checked = item->IsChecked() ? 1 : 0;
    }
    item->GetMenu()->SendEvent(item->GetId(), checked);
    return true;
}

int popup_menu_selection(wxWindow* window, wxMenu& menu, const wxPoint& pos)
{
    if (!AgentTestMode::enabled())
        return window->GetPopupMenuSelectionFromUser(menu, pos);
    if (window == nullptr)
        return wxID_NONE;
    const wxWeakRef<wxWindow> alive(window);
    wxMenuItem*               item = nullptr;
    {
        // No update handlers: wx suspends them for this kind of menu, whose ids may be used elsewhere.
        const wxMenuInvokingWindowSetter invoking(menu, window);
        item = held_choice(*window, menu);
    }
    if (item == nullptr || alive.get() == nullptr || (item->GetKind() == wxITEM_RADIO && item->IsChecked()))
        return wxID_NONE;
    return item->GetId();
}

}} // namespace Slic3r::GUI
