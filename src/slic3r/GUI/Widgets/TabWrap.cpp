#include "TabWrap.hpp"
#include "Label.hpp"
#include "../wxExtensions.hpp"

#include <wx/dc.h>
#include <wx/dcbuffer.h>

// DIP
static constexpr int MARGIN_X      = 12; // the sidebar's content margin (SidebarProps::ContentMargin())
static constexpr int MARGIN_TOP    = 6;
static constexpr int MARGIN_BOTTOM = 1; // the settings panel leaves its own space below
static constexpr int FRAME         = 3; // the line round the tabs and the space inside it
static constexpr int GAP           = 2; // between two tabs and between two rows
static constexpr int TAB_HEIGHT    = 26;
static constexpr int TAB_PADDING   = 6; // the least left and right of the text, the border included
static constexpr int COUNT_GAP     = 4; // between the name and the number
static constexpr int TAB_RADIUS    = 4;

// The icons, DIP.
static constexpr int ICON_CELL_WIDTH = 32; // with the line, 33 in all
static constexpr int ICON_CELL       = 34;
static constexpr int ICON_CELL_MIN   = 24;
static constexpr int ICON_SIZE       = 18;
static constexpr int BADGE_HEIGHT    = 11;
static constexpr int BADGE_TEXT      = 10; // the font's height
static constexpr int DOT_SIZE        = 5;
static constexpr int BADGE_GAP       = 1;
static constexpr int BOX_INSET       = 2; // the chosen page's box inside its cell, left and right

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

void TabWrap::SetLook(Look look)
{
    if (m_look == look)
        return;
    m_look    = look;
    m_hover   = -1;
    m_pressed = -1;
    m_height  = 0;
    updateMetrics();
    m_rail_width = railWidth(TabRailLayout::lay_out(int(GetCount()), 0, m_metrics));
    InvalidateBestSize();
    if (look == Look::Icons)
        SetSize(m_rail_width, std::max(1, int(GetCount())) * m_metrics.cell); // the size of the tabs would make more columns
    itemsChanged();
}

void TabWrap::SetIconLoader(IconLoader loader)
{
    m_load_icon = std::move(loader);
    m_icon_cache.clear();
    Refresh();
}

void TabWrap::updateMetrics()
{
    m_icon_cache.clear(); // another scale or theme
    m_line             = std::max(1, FromDIP(1));
    m_metrics.width    = FromDIP(ICON_CELL_WIDTH);
    m_metrics.cell     = FromDIP(ICON_CELL);
    m_metrics.cell_min = FromDIP(ICON_CELL_MIN);
    m_metrics.icon     = FromDIP(ICON_SIZE);
    m_metrics.badge    = FromDIP(BADGE_HEIGHT);
    m_metrics.dot      = FromDIP(DOT_SIZE);
    m_metrics.gap      = std::max(1, FromDIP(BADGE_GAP));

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
    m_badge_font = m_count_font;
    m_badge_font.SetPixelSize(wxSize(0, std::max(1, FromDIP(BADGE_TEXT))));
    // A language with taller letters gets taller tabs.
    int height = 0;
    GetTextExtent("Ag", nullptr, &height, nullptr, nullptr, &m_font);
    m_tab_height = std::max(FromDIP(TAB_HEIGHT), height + 2 * border_width + FromDIP(4));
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

int TabWrap::railWidth(const TabRailLayout::Rail &rail) const { return rail.columns * m_metrics.width + m_line; }

void TabWrap::placeIcons()
{
    m_rail_items = int(GetCount());
    m_rail       = TabRailLayout::lay_out(m_rail_items, GetSize().y, m_metrics);
    if (const int width = railWidth(m_rail); width != m_rail_width) {
        m_rail_width = width;
        InvalidateBestSize();
        if (GetParent() != nullptr)
            GetParent()->PostSizeEvent(); // it lays itself out again, later
    }
    Refresh();
}

void TabWrap::place()
{
    if (m_look == Look::Icons) {
        placeIcons();
        return;
    }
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
    if (m_look == Look::Icons) {
        if (direction != wxVERTICAL || size <= 0)
            return false;
        const int width = railWidth(TabRailLayout::lay_out(int(GetCount()), size, m_metrics));
        if (width == m_rail_width)
            return false;
        m_rail_width = width;
        InvalidateBestSize();
        return true;
    }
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

wxSize TabWrap::DoGetBestClientSize() const
{
    if (m_look == Look::Icons) // as high as its place is; it asks for no height of its own
        return wxSize(m_rail_width, m_metrics.cell_min);
    return wxSize(2 * (m_margin_x + m_frame) + m_tab_height, std::max(m_height, heightFor(1)));
}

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
    updateLabel();
}

int TabWrap::itemCount() const { return m_look == Look::Icons ? m_rail_items : int(m_places.size()); }

TabRailLayout::Box TabWrap::cellOf(unsigned int item) const { return TabRailLayout::cell_box(m_rail, int(item), m_metrics); }

static wxRect to_rect(const TabRailLayout::Box &box) { return {box.x, box.y, box.width, box.height}; }

TabRailLayout::Mark TabWrap::GetItemMark(unsigned int item) const
{
    return TabRailLayout::mark_for(GetItemChanges(item), m_rail.cell, m_metrics);
}

wxRect TabWrap::GetItemIconRect(unsigned int item) const
{
    if (m_look != Look::Icons || int(item) >= itemCount())
        return {};
    return to_rect(TabRailLayout::icon_box(cellOf(item), GetItemMark(item), m_metrics));
}

wxRect TabWrap::GetItemMarkRect(unsigned int item) const
{
    if (m_look != Look::Icons || int(item) >= itemCount())
        return {};
    const TabRailLayout::Mark mark  = GetItemMark(item);
    int                       width = 0;
    if (mark == TabRailLayout::Mark::Number)
        GetTextExtent(TabRailLayout::badge_text(GetItemChanges(item)), &width, nullptr, nullptr, nullptr, &m_badge_font);
    return to_rect(TabRailLayout::mark_box(cellOf(item), mark, width, m_metrics));
}

wxRect TabWrap::GetItemRect(unsigned int item) const
{
    if (int(item) >= itemCount())
        return {};
    if (m_look == Look::Icons)
        return to_rect(cellOf(item));
    const TabWrapLayout::Place &p = m_places[item];
    return {m_margin_x + m_frame + p.x, m_margin_top + m_frame + p.row * (m_tab_height + m_gap), p.width, m_tab_height};
}

int TabWrap::HitTest(wxPoint const &pt) const
{
    for (int i = 0; i < itemCount(); ++i)
        if (GetItemRect(unsigned(i)).Contains(pt))
            return i;
    return -1;
}

bool TabWrap::IsItemCut(unsigned int item) const
{
    return m_look == Look::Tabs && item < m_places.size() && m_name_widths[item] > nameRoom(item);
}

wxString TabWrap::GetItemTooltip(unsigned int item) const
{
    if (int(item) >= itemCount())
        return {};
    wxString text;
    if (m_look == Look::Icons || IsItemCut(item))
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

// An icon says nothing to a screen reader: the window's label, which Windows hands to it, names the page chosen and what
// is changed on it. It is never painted.
void TabWrap::updateLabel()
{
    wxString text;
    if (m_look == Look::Icons && GetSelection() >= 0) {
        text = GetItemTooltip(unsigned(GetSelection()));
        text.Replace("\n", ", ");
    }
    if (text != GetLabel())
        SetLabel(text);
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
        SelectItem(m_look == Look::Icons ? TabRailLayout::neighbour(m_rail, m_rail_items, GetSelection(), dx, dy) :
                                           TabWrapLayout::neighbour(m_places, GetSelection(), dx, dy));
    Refresh();
}

std::vector<Slic3r::GUI::AgentRegion> TabWrap::agent_regions() const
{
    std::vector<Slic3r::GUI::AgentRegion> out;
    for (unsigned i = 0; i < unsigned(itemCount()); ++i) {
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

static wxColour ink_on(const wxColour &ground)
{
    return TabRailLayout::dark_ink_on(ground.Red(), ground.Green(), ground.Blue()) ? wxColour(38, 46, 48) : wxColour(254, 254, 254);
}

const wxBitmap &TabWrap::iconOf(unsigned int item, const wxColour &ink)
{
    const std::string name = GetItemIcon(item);
    std::string       key  = name + (StateColor::IsDarkMode() ? "|dark" : "|light");
    if (ink.IsOk())
        key += "|" + std::string(ink.GetAsString(wxC2S_HTML_SYNTAX).ToUTF8());
    const auto it = m_icon_cache.find(key);
    if (it != m_icon_cache.end())
        return it->second;
    return m_icon_cache.emplace(key, name.empty() || !m_load_icon ? wxBitmap() : m_load_icon(name, ICON_SIZE, ink)).first->second;
}

void TabWrap::renderIcons(wxDC &dc)
{
    const wxSize size = GetSize();
    dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(shown("#EEEEEE")));
    dc.DrawRectangle(size.x - m_line, 0, m_line, size.y);

    auto fill = [&dc](const wxRect &rc, double corner, const wxColour &colour) {
        dc.SetBrush(wxBrush(colour));
        if (corner <= 0)
            dc.DrawRectangle(rc);
        else
            dc.DrawRoundedRectangle(rc, corner);
    };
    const double corner = drawn_radius();
    const int    inset  = FromDIP(BOX_INSET);
    for (unsigned i = 0; i < unsigned(itemCount()); ++i) {
        wxRect rc = GetItemRect(i);
        rc.Deflate(inset, inset / 2);
        const bool selected = int(i) == GetSelection();
        if (selected || int(i) == m_hover)
            fill(rc, corner, shown(selected ? "#009688" : "#EEEEEE"));
        if (selected && m_focused && !m_by_mouse) {
            dc.SetPen(wxPen(ink_on(shown("#009688")), border_width));
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            const wxRect ring = wxRect(rc).Deflate(2 * border_width);
            if (corner <= 0)
                dc.DrawRectangle(ring);
            else
                dc.DrawRoundedRectangle(ring, std::max(1., corner - 2 * border_width));
            dc.SetPen(*wxTRANSPARENT_PEN);
        }
        if (GetItemMark(i) != TabRailLayout::Mark::None) {
            const wxRect mark = GetItemMarkRect(i);
            fill(mark, corner <= 0 ? 0. : mark.height / 2., m_changes_colour);
        }
    }
}

void TabWrap::drawIcons(wxDC &dc)
{
    for (unsigned i = 0; i < unsigned(itemCount()); ++i) {
        const bool      selected = int(i) == GetSelection();
        const wxRect    place    = GetItemIconRect(i);
        const wxBitmap &icon     = iconOf(i, selected ? ink_on(shown("#009688")) : wxColour());
        auto            centred  = [&dc](const wxString &text, const wxRect &rc) {
            const wxSize extent = dc.GetTextExtent(text);
            dc.DrawText(text, rc.x + (rc.width - extent.x) / 2, rc.y + (rc.height - extent.y) / 2);
        };
        if (icon.IsOk()) {
            const wxSize size = ScalableBitmap::GetBmpSize(icon);
            dc.DrawBitmap(icon, place.x + (place.width - size.x) / 2, place.y + (place.height - size.y) / 2, true);
        } else {
            dc.SetFont(m_font);
            dc.SetTextForeground(selected ? ink_on(shown("#009688")) : shown("#262E30"));
            centred(GetItemText(i).Left(1).Upper(), place);
        }
        if (GetItemMark(i) == TabRailLayout::Mark::Number) {
            dc.SetFont(m_badge_font);
            dc.SetTextForeground(ink_on(m_changes_colour));
            centred(TabRailLayout::badge_text(GetItemChanges(i)), GetItemMarkRect(i));
        }
    }
}

void TabWrap::doRender(wxDC &dc)
{
    if (m_look == Look::Icons) {
        renderIcons(dc);
        return;
    }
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
    if (m_look == Look::Icons) {
        drawIcons(dc);
        return;
    }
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
