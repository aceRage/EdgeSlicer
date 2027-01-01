#ifndef slic3r_GUI_PressDrag_hpp_
#define slic3r_GUI_PressDrag_hpp_

#include "libslic3r/SidebarSections.hpp"

#include <wx/gdicmn.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <functional>
#include <vector>

class wxMouseEvent;

namespace Slic3r { namespace GUI {

// The left button on something that can be dragged (SidebarSections::TitlePress): a click counts on the release, a drag starts
// further away than the system's distance. All places are on the screen.
class PressDrag
{
public:
    std::function<void()> on_click;
    // `may_dock` false: Ctrl or Alt is held.
    std::function<void(const wxPoint &pressed, const wxPoint &at, bool may_dock)> on_move, on_drop;
    // The drag is over, dropped or not. Before on_drop.
    std::function<void()> on_end;

    // `window` takes the mouse until the release.
    void press(wxWindow *window, const wxPoint &at);
    // False: nothing was pressed here.
    bool move(const wxMouseEvent &event);
    bool release(const wxMouseEvent &event);
    bool lost();

    static wxPoint place_of(const wxMouseEvent &event);

private:
    void let_go();

    SidebarSections::TitlePress m_press;
    wxWeakRef<wxWindow>         m_window;
};

// A title with the parts of it that count as the title. `may_press`: whether a place in the title (its own coordinates) counts.
void make_draggable(wxWindow *title, const std::vector<wxWindow *> &parts, PressDrag drag, std::function<bool(const wxPoint &)> may_press = {});

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_PressDrag_hpp_
