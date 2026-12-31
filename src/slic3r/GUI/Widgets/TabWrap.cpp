#include "TabWrap.hpp"
#include "Label.hpp"

#include <wx/dc.h>
#include <wx/dcbuffer.h>

// DIP
static constexpr int MARGIN_X      = 8; // SidebarLayout::SIDE_MARGIN
static constexpr int MARGIN_TOP    = 2; // the preset row above leaves its own space
static constexpr int MARGIN_BOTTOM = 1; // the settings panel leaves its own space below
static constexpr int FRAME         = 3; // the line round the tabs and the space inside it
static constexpr int GAP           = 2; // between two tabs and between two rows
static constexpr int TAB_HEIGHT    = 22; // at least; the text usually makes them higher
static constexpr int TAB_PADDING   = 6; // the least left and right of the text, the border included
static constexpr int COUNT_GAP     = 4; // between the name and the number
static constexpr int TAB_RADIUS    = 4;

TabWrap::TabWrap(wxWindow *parent, wxWindowID id, const wxPoint &pos, const wxSize &size, long style)
    : TabCtrl(parent, id, pos, size, style)
    , m_selected_background(wxColour("#FFF3EB"))
    , m_changes_colour("#F1754E")
{
    // The strip's sizer goes on holding the hidden buttons, but lays nothing out: without a sizer of its own this
    // window is asked for its best size.
    SetSizer(nullptr, false);
    updateMetrics();

    for (auto type : {wxEVT_MOTION, wxEVT_ENTER_WINDOW, wxEVT_LEAVE_WINDOW, wxEVT_LEFT_DOWN, wxEVT_LEFT_DCLICK, wxEVT_LEFT_UP})
        Bind(type, &TabWrap::onMouse, this);
    Bind(wxEVT_KEY_DOWN, &TabWrap::onKey, this);
    // Goes before StaticBox's own paint handler.
    Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
#ifdef __WXMSW__
        // The buffer starts unfilled, and square boxes (drawn without StaticBox's own bitmap) leave gaps.
        wxBufferedPaintDC dc(this);
        dc.SetBackground(wxBrush(GetBackgroundColour()));
        dc.Clear();
#else
        wxPaintDC dc(this);
#endif
        render(dc);
        drawTexts(dc);
    });
    Bind(wxEVT_SET_FOCUS, [this](wxFocusEvent &e) {
        m_focused = true;
        Refresh();
        e.Skip();
    });
    Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent &e) {
        m_focused = false;
        // The focus that comes back with the application's window is still the click's.
        if (e.GetWindow() != nullptr)
            m_by_mouse = false;
        Refresh();
        e.Skip();
    });
}

TabWrap::~TabWrap()
{
    delete sizer; // lets go of the buttons, which are deleted with this window
    sizer = nullptr;
}

bool TabWrap::SetFont(wxFont const &font)
{
    TabCtrl::SetFont(font);
    updateMetrics();
    itemsChanged();
    return true;
}

void TabWrap::Rescale()
{
    TabCtrl::Rescale();
    updateMetrics();
    itemsChanged();
}

void TabWrap::SetChangesColour(wxColour const &colour)
{
    if (m_changes_colour == colour) return;
    m_changes_colour = colour;
    Refresh();
}

void TabWrap::updateMetrics()
{
    m_margin_x      = FromDIP(MARGIN_X);
    m_margin_top    = FromDIP(MARGIN_TOP);
    m_margin_bottom = FromDIP(MARGIN_BOTTOM);
    m_frame         = FromDIP(FRAME);
    m_gap           = FromDIP(GAP);
    m_padding       = FromDIP(TAB_PADDING);
    m_count_gap     = FromDIP(COUNT_GAP);
    radius          = FromDIP(TAB_RADIUS);
    border_width    = std::max(1, FromDIP(1));

    m_font = Label::ThemedButtonFont(GetFont());
#ifdef __WXMSW__
    // Scaled() takes the main display's DPI, and this window may be on another one.
    m_count_font = m_font;
    m_count_font.SetPixelSize(wxSize(0, std::max(1, m_font.GetPixelSize().y * 9 / 10)));
#else
    m_count_font = m_font.Scaled(0.9f);
#endif
    // A language with taller letters gets taller tabs.
    int height = 0;
    GetTextExtent("Ag", nullptr, &height, nullptr, nullptr, &m_font);
    m_tab_height = std::max(Label::TextDIP(TAB_HEIGHT, this), height + 2 * border_width + FromDIP(4));
}

void TabWrap::measure()
{
    const unsigned count = GetCount();
    m_name_widths.assign(count, 0);
    m_count_widths.assign(count, 0);
    for (unsigned i = 0; i < count; ++i) {
        GetTextExtent(GetItemText(i), &m_name_widths[i], nullptr, nullptr, nullptr, &m_font);
        if (const int changes = GetItemChanges(i); changes > 0)
            GetTextExtent(wxString::Format("%d", changes), &m_count_widths[i], nullptr, nullptr, nullptr, &m_count_font);
    }
}

int TabWrap::room(int width) const { return width - 2 * (m_margin_x + m_frame); }

int TabWrap::heightFor(int rows) const
{
    rows = std::max(rows, 1);
    return m_margin_top + 2 * m_frame + rows * m_tab_height + (rows - 1) * m_gap + m_margin_bottom;
}

int TabWrap::nameRoom(unsigned int item) const
{
    return m_places[item].width - 2 * m_padding - (m_count_widths[item] > 0 ? m_count_gap + m_count_widths[item] : 0);
}

static std::vector<int> tab_widths(const std::vector<int> &names, const std::vector<int> &counts, int padding, int count_gap)
{
    std::vector<int> widths(names.size());
    for (size_t i = 0; i < names.size(); ++i)
        widths[i] = names[i] + (counts[i] > 0 ? count_gap + counts[i] : 0) + 2 * padding;
    return widths;
}

void TabWrap::place()
{
    m_places = TabWrapLayout::lay_out(tab_widths(m_name_widths, m_count_widths, m_padding, m_count_gap), room(GetSize().x), m_gap);
    if (const int height = heightFor(GetRowCount()); height != m_height) {
        m_height = height;
        InvalidateBestSize();
        // The panel around this one's parent lays itself out again, later. A drag of the sidebar does not come
        // here: InformFirstDirection() told the sizers already.
        if (GetParent() != nullptr)
            GetParent()->PostSizeEventToParent();
    }
    Refresh();
}

bool TabWrap::InformFirstDirection(int direction, int size, int)
{
    if (direction != wxHORIZONTAL || size <= 0 || m_name_widths.size() != GetCount())
        return false;
    const auto places = TabWrapLayout::lay_out(tab_widths(m_name_widths, m_count_widths, m_padding, m_count_gap), room(size), m_gap);
    const int  height = heightFor(TabWrapLayout::row_count(places));
    if (height == m_height)
        return false;
    m_height = height;
    InvalidateBestSize();
    return true;
}

wxSize TabWrap::DoGetBestClientSize() const { return wxSize(2 * (m_margin_x + m_frame) + m_tab_height, std::max(m_height, heightFor(1))); }

void TabWrap::relayout()
{
    sizer->ShowItems(false); // AppendItem() adds its button shown
    if (m_name_widths.size() != GetCount())
        measure();
    place();
}

void TabWrap::itemsChanged()
{
    measure();
    place();
    if (m_hover >= int(GetCount()))
        m_hover = -1;
    updateTooltip();
}

wxRect TabWrap::GetItemRect(unsigned int item) const
{
    if (item >= m_places.size())
        return {};
    const TabWrapLayout::Place &p = m_places[item];
    return {m_margin_x + m_frame + p.x, m_margin_top + m_frame + p.row * (m_tab_height + m_gap), p.width, m_tab_height};
}

int TabWrap::HitTest(wxPoint const &pt) const
{
    for (size_t i = 0; i < m_places.size(); ++i)
        if (GetItemRect(unsigned(i)).Contains(pt))
            return int(i);
    return -1;
}

bool TabWrap::IsItemCut(unsigned int item) const { return item < m_places.size() && m_name_widths[item] > nameRoom(item); }

wxString TabWrap::GetItemTooltip(unsigned int item) const
{
    if (item >= m_places.size())
        return {};
    wxString text;
    if (IsItemCut(item))
        text = GetItemText(item);
    if (const int changes = GetItemChanges(item); changes > 0 && m_changes_tooltip) {
        if (!text.empty())
            text += "\n";
        text += m_changes_tooltip(changes);
    }
    return text;
}

void TabWrap::updateTooltip()
{
    const wxString text = m_hover >= 0 ? GetItemTooltip(unsigned(m_hover)) : wxString();
    if (text == GetToolTipText())
        return;
    if (text.empty())
        UnsetToolTip();
    else
        SetToolTip(text);
}

void TabWrap::setHover(int item)
{
    if (item == m_hover)
        return;
    m_hover = item;
    updateTooltip();
    Refresh();
}

void TabWrap::onMouse(wxMouseEvent &event)
{
    event.Skip();
    const wxEventType type = event.GetEventType();
    if (type == wxEVT_LEAVE_WINDOW) {
        m_pressed = -1;
        setHover(-1);
        return;
    }
    const int item = HitTest(event.GetPosition());
    if (type == wxEVT_LEFT_DOWN || type == wxEVT_LEFT_DCLICK) {
        m_pressed  = item;
        m_by_mouse = true;
        SetFocus();
        Refresh();
    } else if (type == wxEVT_LEFT_UP) {
        // As a button does: pressed and released on the same tab.
        const int pressed = m_pressed;
        m_pressed         = -1;
        if (item >= 0 && item == pressed)
            SelectItem(item);
    } else
        setHover(item);
}

void TabWrap::onKey(wxKeyEvent &event)
{
    int dx = 0, dy = 0;
    switch (event.GetKeyCode()) {
    case WXK_LEFT: dx = -1; break;
    case WXK_RIGHT: dx = 1; break;
    case WXK_UP: dy = -1; break;
    case WXK_DOWN: dy = 1; break;
    default: event.Skip(); return;
    }
    m_by_mouse = false;
    if (GetSelection() < 0) {
        if (GetCount() > 0)
            SelectItem(0);
    } else
        SelectItem(TabWrapLayout::neighbour(m_places, GetSelection(), dx, dy));
    Refresh();
}

std::vector<Slic3r::GUI::AgentRegion> TabWrap::agent_regions() const
{
    std::vector<Slic3r::GUI::AgentRegion> out;
    for (unsigned i = 0; i < m_places.size(); ++i) {
        Slic3r::GUI::AgentRegion region;
        region.kind    = "tab";
        region.label   = GetItemText(i);
        region.value   = GetItemChanges(i) > 0 ? wxString::Format("%d changed", GetItemChanges(i)) : wxString();
        region.rect    = GetItemRect(i);
        region.checked = int(i) == GetSelection() ? 1 : 0;
        region.at      = wxPoint(region.rect.x + region.rect.width / 2, region.rect.y + region.rect.height / 2);
        out.push_back(std::move(region));
    }
    return out;
}

// The boxes' colours: light-mode ones, mapped for dark mode and themes as they are painted.
static wxColour shown(const char *colour) { return StateColor::darkModeColorFor(wxColour(colour)); }

void TabWrap::doRender(wxDC &dc)
{
    if (m_places.empty())
        return;
    const double corner = drawn_radius();
    auto         box    = [&dc, this](wxRect rc, double corner, const wxColour &border, const wxBrush &brush) {
        rc.Deflate(border_width / 2); // the pen is centred on the outline
        dc.SetPen(wxPen(border, border_width));
        dc.SetBrush(brush);
        if (corner <= 0)
            dc.DrawRectangle(rc);
        else
            dc.DrawRoundedRectangle(rc, corner);
    };

    const wxColour selected_border = m_selected_border.count() > 0 ? m_selected_border.colorForStates(0) : m_changes_colour;
    const int      rows            = GetRowCount();
    box({m_margin_x, m_margin_top, GetSize().x - 2 * m_margin_x, 2 * m_frame + rows * m_tab_height + (rows - 1) * m_gap},
        corner > 0 ? corner + m_gap : 0, shown("#F0F0F0"), *wxTRANSPARENT_BRUSH);

    for (unsigned i = 0; i < m_places.size(); ++i) {
        const wxRect rc       = GetItemRect(i);
        const bool   selected = int(i) == GetSelection();
        const bool   hovered  = int(i) == m_hover;
        box(rc, corner, selected ? selected_border : hovered ? shown("#ACACAC") : shown("#DBDBDB"),
            wxBrush(selected ? m_selected_background.colorForStates(0) : shown("#F8F8F8")));
        if (selected && m_focused && !m_by_mouse) {
            const int inset = 2 * border_width;
            box(wxRect(rc).Deflate(inset), std::max(0., corner - inset), shown("#262E30"), *wxTRANSPARENT_BRUSH);
        }
    }
}

void TabWrap::drawTexts(wxDC &dc)
{
    for (unsigned i = 0; i < m_places.size(); ++i) {
        const wxRect   rc   = GetItemRect(i);
        const wxColour text = int(i) == GetSelection() || int(i) == m_hover ? shown("#262E30") : shown("#4A4A4A");

        dc.SetFont(m_font);
        wxString name = GetItemText(i);
        int      width = 0, height = 0, descent = 0;
        dc.GetTextExtent(name, &width, &height, &descent);
        if (const int room = std::max(0, nameRoom(i)); width > room) {
            name = wxControl::Ellipsize(name, dc, wxELLIPSIZE_END, room);
            dc.GetTextExtent(name, &width, &height, &descent);
        }
        const int count_width = m_count_widths[i];
        const int content     = width + (count_width > 0 ? m_count_gap + count_width : 0);
        int       x           = rc.x + (rc.width - content) / 2;
        const int y           = rc.y + (rc.height - height) / 2;
        dc.SetTextForeground(text);
        dc.DrawText(name, x, y);
        if (count_width > 0) {
            // On the name's base line.
            x += width + m_count_gap;
            const wxString number = wxString::Format("%d", GetItemChanges(i));
            int            number_width = 0, number_height = 0, number_descent = 0;
            dc.SetFont(m_count_font);
            dc.GetTextExtent(number, &number_width, &number_height, &number_descent);
            dc.SetTextForeground(m_changes_colour);
            dc.DrawText(number, x, y + (height - descent) - (number_height - number_descent));
        }
    }
}
