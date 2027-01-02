#include "CompactColumn.hpp"

#include "SidebarColumn.hpp"
#include "StateColor.hpp"
#include "../GUI_App.hpp"

#include <wx/brush.h>
#include <wx/cursor.h>
#include <wx/dcbuffer.h>
#include <wx/event.h>
#include <wx/pen.h>

#include <algorithm>

#ifdef __WXMSW__
#include <wx/msw/wrapwin.h>
#endif

namespace Slic3r { namespace GUI {

void draw_column_grip(wxDC &dc, wxWindow *window, const wxRect &rect)
{
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#F1F1F1"))));
    dc.DrawRectangle(rect);
    const int dot  = window->FromDIP(2);
    const int step = window->FromDIP(6);
    dc.SetBrush(wxBrush(StateColor::darkModeColorFor(wxColour("#ACACAC"))));
    for (int i = -2; i <= 2; ++i)
        dc.DrawRectangle(rect.x + rect.width / 2 + i * step - dot / 2, rect.y + (rect.height - dot) / 2, dot, dot);
}

CompactColumn::CompactColumn(wxWindow *view, const wxString &name)
    : wxPanel(view, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE, name)
{
    Hide();
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    m_column = new SidebarColumn(this, name + "_sections");
    m_column->SetFont(wxGetApp().normal_font());

    Bind(wxEVT_PAINT, &CompactColumn::on_paint, this);
    Bind(wxEVT_SET_CURSOR, &CompactColumn::on_cursor, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &event) {
        event.Skip();
        Layout();
        Refresh();
    });
    const auto press = [this](wxMouseEvent &event) {
        const wxPoint at = event.GetPosition();
        if (on_edge(at)) {
            m_sizing     = true;
            m_size_from  = ClientToScreen(at).x;
            m_width_from = GetClientSize().GetWidth() - m_edge_w;
            if (!HasCapture())
                CaptureMouse();
        } else if (at.y < grip_top() + m_grip_h)
            grip.press(this, ClientToScreen(at));
    };
    Bind(wxEVT_LEFT_DOWN, press);
    Bind(wxEVT_LEFT_DCLICK, press);
    Bind(wxEVT_MOTION, [this](wxMouseEvent &event) {
        if (m_sizing) {
            const int moved = ClientToScreen(event.GetPosition()).x - m_size_from;
            if (on_width)
                on_width(m_width_from + (m_at_right ? -moved : moved));
        } else
            event.Skip(!grip.move(event));
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &event) {
        if (m_sizing)
            stop_sizing();
        else
            event.Skip(!grip.release(event));
    });
    Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &event) {
        if (m_sizing)
            stop_sizing();
        else
            event.Skip(!grip.lost());
    });
}

void CompactColumn::stop_sizing()
{
    m_sizing = false;
    if (HasCapture())
        ReleaseMouse();
}

void CompactColumn::place(const wxRect &rect, bool at_right, bool at_bottom, int grip_h, int edge)
{
    const bool other = at_right != m_at_right || at_bottom != m_at_bottom || grip_h != m_grip_h || edge != m_edge_w;
    m_at_right       = at_right;
    m_at_bottom      = at_bottom;
    m_grip_h         = grip_h;
    m_edge_w         = edge;
    const wxRect window(at_right ? rect.x - edge : rect.x, rect.y, rect.width + edge, rect.height);
    if (window != GetRect())
        SetSize(window); // lays out
    else if (other) {
        Layout();
        Refresh();
    }
}

void CompactColumn::show_over_view()
{
#ifdef __WXMSW__
    // wxWidgets leaves WS_CLIPSIBLINGS out, and wxWindow::Raise() of a child would activate the main window.
    for (wxWindow *sibling : GetParent()->GetChildren()) {
        const HWND     hwnd  = static_cast<HWND>(sibling->GetHWND());
        const LONG_PTR style = ::GetWindowLongPtr(hwnd, GWL_STYLE);
        if ((style & WS_CLIPSIBLINGS) == 0)
            ::SetWindowLongPtr(hwnd, GWL_STYLE, style | WS_CLIPSIBLINGS);
    }
    ::SetWindowPos(static_cast<HWND>(GetHWND()), HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    Show();
#else
    Show();
    Raise();
#endif
}

wxRect CompactColumn::column_rect() const
{
    wxRect rect = GetScreenRect();
    rect.width -= m_edge_w;
    if (m_at_right)
        rect.x += m_edge_w;
    return rect;
}

bool CompactColumn::Layout()
{
    const wxSize size = GetClientSize();
    m_column->SetSize(m_at_right ? m_edge_w : 0, grip_top() + m_grip_h, std::max(0, size.x - m_edge_w), std::max(0, size.y - m_grip_h - m_edge_w));
    return true;
}

bool CompactColumn::on_edge(const wxPoint &at) const
{
    return m_at_right ? at.x < m_edge_w : at.x >= GetClientSize().GetWidth() - m_edge_w;
}

void CompactColumn::on_cursor(wxSetCursorEvent &event)
{
    const wxPoint at(event.GetX(), event.GetY());
    if (on_edge(at))
        event.SetCursor(wxCursor(wxCURSOR_SIZEWE));
    else if (at.y < grip_top() + m_grip_h)
        event.SetCursor(wxCursor(wxCURSOR_SIZING));
    else
        event.Skip();
}

void CompactColumn::on_paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC dc(this);
    const wxSize          size = GetClientSize();
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(edge_colour ? edge_colour() : GetBackgroundColour()));
    dc.DrawRectangle(wxPoint(0, 0), size);
    draw_column_grip(dc, this, wxRect(m_at_right ? m_edge_w : 0, grip_top(), size.x - m_edge_w, m_grip_h));
}

}} // namespace Slic3r::GUI
