#ifndef slic3r_GUI_CompactColumn_hpp_
#define slic3r_GUI_CompactColumn_hpp_

#include "PressDrag.hpp"

#include <wx/colour.h>
#include <wx/panel.h>

#include <functional>

class wxDC;
class wxPaintEvent;
class wxSetCursorEvent;

namespace Slic3r { namespace GUI {

class SidebarColumn;

// The strip with the dots above a docked column of the sidebar.
void draw_column_grip(wxDC &dc, wxWindow *window, const wxRect &rect);

// A docked column of the sidebar that is only as high as its sections: a child window over the edge of the 3D view, which goes on
// below or above it. The grip at the top, the edge towards the view and a border of the same width where the view goes on are its own; wxAUI gives
// a docked pane the whole height of the window, so it has no part in this.
class CompactColumn : public wxPanel
{
public:
    // wxGTK: an OpenGL canvas is drawn over the other windows in its parent. Every docked column is full height there.
#ifdef __WXGTK__
    static constexpr bool SUPPORTED = false;
#else
    static constexpr bool SUPPORTED = true;
#endif

    CompactColumn(wxWindow *view, const wxString &name);

    SidebarColumn *column() const { return m_column; }

    // `rect`: the column without its edge, in the view.
    void place(const wxRect &rect, bool at_right, bool at_bottom, int grip, int edge);
    // Over the view's other windows, which do not draw into it from then on.
    void show_over_view();
    // On the screen, without the edge.
    wxRect column_rect() const;

    bool Layout() override;

    std::function<wxColour()>      edge_colour;
    // The edge is dragged: the width the column should have.
    std::function<void(int width)> on_width;
    PressDrag                      grip;

private:
    bool on_edge(const wxPoint &at) const;
    int  grip_top() const { return m_at_bottom ? m_edge_w : 0; }
    void on_paint(wxPaintEvent &event);
    void on_cursor(wxSetCursorEvent &event);
    void stop_sizing();

    SidebarColumn *m_column{ nullptr };
    bool           m_at_right{ false };
    bool           m_at_bottom{ false };
    bool           m_sizing{ false };
    int            m_size_from{ 0 }; // the pointer on the screen and the width as the drag began
    int            m_width_from{ 0 };
    int            m_grip_h{ 0 };
    int            m_edge_w{ 0 };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_CompactColumn_hpp_
