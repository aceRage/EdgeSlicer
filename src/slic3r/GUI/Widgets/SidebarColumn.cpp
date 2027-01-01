#include "SidebarColumn.hpp"

#include "libslic3r/SidebarSections.hpp"
#include "../GUI_App.hpp"
#ifdef _WIN32
#include "../dark_mode.hpp"
#endif

#include <wx/event.h>
#include <wx/scrolbar.h>
#include <wx/sizer.h>

#include <algorithm>

namespace Slic3r { namespace GUI {

int row_min_width(const wxSizer &row, int giving)
{
    int width = 0;
    for (wxSizerItem *item : row.GetChildren())
        if (item->IsShown())
            width += item->GetProportion() == 0 ? item->CalcMin().x : giving + item->GetMinSizeWithBorder().x - item->GetMinSize().x;
    return width;
}

SidebarColumn::SidebarColumn(wxWindow *parent, const wxString &name)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE, name)
{
    SetBackgroundColour(*wxWHITE);
#ifdef _WIN32
    wxGetApp().UpdateDarkUI(this);
#endif
    SetSizer(new wxBoxSizer(wxVERTICAL));
#ifdef __WINDOWS__
    SetDoubleBuffered(true);
#endif
    Bind(wxEVT_MOUSEWHEEL, &SidebarColumn::on_wheel, this);
    Bind(wxEVT_CHILD_FOCUS, &SidebarColumn::on_child_focus, this);
}

void SidebarColumn::release()
{
    for (wxWindow *section : m_sections)
        GetSizer()->Detach(section);
    m_sections.clear();
    m_growing = nullptr;
}

void SidebarColumn::hold(const std::vector<wxWindow *> &sections, wxWindow *growing)
{
    release();
    m_sections = sections;
    m_growing  = growing;
    for (wxWindow *section : sections) {
        if (section->GetParent() != this)
            section->Reparent(this);
        GetSizer()->Add(section, section == growing ? 1 : 0, wxEXPAND);
    }
}

int SidebarColumn::fixed_height() const
{
    int height = 0;
    for (wxWindow *section : m_sections)
        if (section != m_growing && section->IsShown())
            height += section->GetEffectiveMinSize().GetHeight();
    return height;
}

bool SidebarColumn::Layout()
{
    const wxSize client = GetClientSize();
    if (before_layout && client.x > 0)
        before_layout(client.x);
    const int    content = grows() ? 0 : fixed_height();
    const int    range   = client.y > 0 ? SidebarSections::max_scroll(grows(), content, client.y) : 0;
    bool         done    = true;
    if (range == 0) {
        m_offset = 0;
        if (m_scroll != nullptr)
            m_scroll->Hide();
        done = wxPanel::Layout();
    } else {
        if (m_scroll == nullptr) {
            m_scroll = new wxScrollBar(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxSB_VERTICAL);
            m_scroll->DisableFocusFromKeyboard();
#ifdef _WIN32
            NppDarkMode::SetDarkExplorerTheme(m_scroll->GetHWND());
#endif
            for (const auto &type : {wxEVT_SCROLL_TOP, wxEVT_SCROLL_BOTTOM, wxEVT_SCROLL_LINEUP, wxEVT_SCROLL_LINEDOWN, wxEVT_SCROLL_PAGEUP,
                                     wxEVT_SCROLL_PAGEDOWN, wxEVT_SCROLL_THUMBTRACK, wxEVT_SCROLL_THUMBRELEASE, wxEVT_SCROLL_CHANGED})
                m_scroll->Bind(type, &SidebarColumn::on_scroll, this);
        }
        m_offset        = std::clamp(m_offset, 0, range);
        const int bar_w = m_scroll->GetBestSize().GetWidth();
        m_scroll->SetSize(client.x - bar_w, 0, bar_w, client.y);
        m_scroll->SetScrollbar(m_offset, client.y, content, client.y);
        m_scroll->Show();
        GetSizer()->SetDimension(0, -m_offset, client.x - bar_w, content);
    }
    if (on_layout)
        on_layout();
    return done;
}

void SidebarColumn::scroll_to(int offset)
{
    if (offset == m_offset)
        return;
    m_offset = offset;
    Layout();
    Refresh();
}

void SidebarColumn::on_wheel(wxMouseEvent &event)
{
    if (m_scroll == nullptr || !m_scroll->IsShown() || event.GetWheelAxis() != wxMOUSE_WHEEL_VERTICAL || event.GetWheelDelta() == 0) {
        event.Skip();
        return;
    }
    // A third of a notch from a touch pad adds up.
    m_wheel += event.GetWheelRotation() * FromDIP(60);
    const int pixels = m_wheel / event.GetWheelDelta();
    m_wheel -= pixels * event.GetWheelDelta();
    scroll_to(std::max(0, m_offset - pixels));
}

void SidebarColumn::on_scroll(wxScrollEvent &event) { scroll_to(event.GetPosition()); }

// With the Tab key into a part that is scrolled away.
void SidebarColumn::on_child_focus(wxChildFocusEvent &event)
{
    event.Skip();
    wxWindow *control = event.GetWindow();
    if (m_scroll == nullptr || !m_scroll->IsShown() || control == nullptr || control == m_scroll || control == this || !IsDescendant(control))
        return;
    const int top = ScreenToClient(control->GetScreenPosition()).y, bottom = top + control->GetSize().GetHeight();
    if (bottom - top > GetClientSize().GetHeight()) // a panel, not a control
        return;
    if (top < 0)
        scroll_to(m_offset + top);
    else if (bottom > GetClientSize().GetHeight())
        scroll_to(m_offset + bottom - GetClientSize().GetHeight());
}

}} // namespace Slic3r::GUI
