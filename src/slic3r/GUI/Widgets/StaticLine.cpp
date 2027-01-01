#include "StaticLine.hpp"
#include "Label.hpp"
#include "StateColor.hpp"
#include "../I18N.hpp"

#include <wx/control.h>
#include <wx/cursor.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/dcmemory.h>

#include <algorithm>
#include <utility>

BEGIN_EVENT_TABLE(StaticLine, wxWindow)

// catch paint events
EVT_PAINT(StaticLine::paintEvent)

END_EVENT_TABLE()

StaticLine::StaticLine(wxWindow *parent, bool vertical, const wxString &label, const wxString &icon)
    : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE)
    , vertical(vertical)
{
    wxWindow::SetBackgroundColour(parent->GetBackgroundColour());
    this->lineColor = wxColour("#EEEEEE");
    DisableFocusFromKeyboard();
    SetFont(Label::Body_14);
    wxWindow::SetLabel(label);
    SetIcon(icon);
}

void StaticLine::SetLabel(const wxString& label)
{
    wxWindow::SetLabel(label);
    messureSize();
    Refresh();
}

void StaticLine::SetIcon(const wxString &icon)
{
    this->icon = icon.IsEmpty() ? ScalableBitmap() 
        : ScalableBitmap(this, icon.ToStdString(), 18);
    messureSize();
    Refresh();
}

void StaticLine::SetLineColour(wxColour color)
{
    this->lineColor = color;
}

void StaticLine::Rescale()
{
    if (this->icon.bmp().IsOk())
        this->icon.msw_rescale();
    if (on_fold_click) {
        arrow_open.msw_rescale();
        arrow_folded.msw_rescale();
    }
    messureSize();
}

void StaticLine::SetFoldable(std::function<void()> on_click)
{
    const bool first = !on_fold_click;
    on_fold_click    = std::move(on_click);
    if (!first || !on_fold_click)
        return;
    arrow_open   = ScalableBitmap(this, "chevron_down", 12);
    arrow_folded = ScalableBitmap(this, "chevron_right", 12);
    Bind(wxEVT_MOTION, [this](wxMouseEvent &event) {
        hover(event.GetX() < fold_title().end);
        event.Skip();
    });
    Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent &event) {
        hover(false);
        event.Skip();
    });
    Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &event) {
        event.Skip();
        if (wxRect(0, 0, fold_title().end, GetSize().y).Contains(event.GetPosition()))
            on_fold_click();
    });
    messureSize();
    Refresh();
}

void StaticLine::SetFolded(bool fold, int changed, const wxColour &colour)
{
    if (folded == fold && count == changed && count_colour == colour)
        return;
    folded       = fold;
    count        = changed;
    count_colour = colour;
    Refresh();
}

void StaticLine::hover(bool on)
{
    if (hovered == on)
        return;
    hovered = on;
    SetCursor(on ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
    if (on) {
        const wxString hint = _L("Click to collapse / expand");
        SetToolTip(fold_title().text == GetLabel() ? hint : GetLabel() + "\n" + hint);
    } else
        UnsetToolTip();
    Refresh();
}

StaticLine::FoldTitle StaticLine::fold_title() const
{
    FoldTitle      t;
    const wxString number = folded && count > 0 ? wxString::Format("%d", count) : wxString();
    const int      gap    = 5; // as between the icon and the text
    t.icon_x = arrow_open.GetBmpWidth() + FromDIP(2);
    t.text_x = t.icon_x + (icon.bmp().IsOk() ? icon.GetBmpWidth() + gap : 0);
    const int after = number.empty() ? 0 : gap + GetTextExtent(number).x;
    const int room  = GetSize().x - t.text_x - after;
    t.text = GetLabel();
    int width = GetTextExtent(t.text).x;
    if (width > room) {
        wxBitmap   bitmap(1, 1);
        wxMemoryDC dc(bitmap);
        dc.SetFont(GetFont());
        t.text = wxControl::Ellipsize(t.text, dc, wxELLIPSIZE_END, std::max(1, room));
        width  = GetTextExtent(t.text).x;
    }
    t.count_x = t.text_x + width + gap;
    t.end     = t.text_x + width + after;
    return t;
}

std::vector<Slic3r::GUI::AgentRegion> StaticLine::agent_regions() const
{
    std::vector<Slic3r::GUI::AgentRegion> regions;
    if (on_fold_click) {
        Slic3r::GUI::AgentRegion title;
        title.kind  = "setting_group";
        title.label = GetLabel();
        title.value = !folded ? wxString("open") : count > 0 ? wxString::Format("folded, %d changed", count) : wxString("folded");
        title.rect  = wxRect(0, 0, fold_title().end, GetSize().y);
        title.at    = wxPoint(arrow_open.GetBmpWidth() / 2, GetSize().y / 2);
        regions.push_back(std::move(title));
    }
    return regions;
}

void StaticLine::paintEvent(wxPaintEvent& evt)
{
    // depending on your system you may need to look at double-buffered dcs
    wxPaintDC dc(this);
    render(dc);
}

void StaticLine::messureSize()
{
    wxClientDC dc(this);
    wxSize textSize = dc.GetTextExtent(GetLabel());
    wxSize szContent = textSize;
    if (this->icon.bmp().IsOk()) {
        if (szContent.y > 0) {
            // BBS norrow size between text and icon
            szContent.x += 5;
        }
        wxSize szIcon = this->icon.GetBmpSize();
        szContent.x += szIcon.x;
        if (szIcon.y > szContent.y) szContent.y = szIcon.y;
    }
    if (vertical)
        szContent.y += 10;
    else
        szContent.x += 10;
    if (on_fold_click) // a long title is cut off: it does not widen the page
        szContent.x = std::min(szContent.x, FromDIP(160));
    SetMinSize(szContent);
}

/*
 * Here we do the actual rendering. I put it in a separate
 * method so that it can work no matter what type of DC
 * (e.g. wxPaintDC or wxClientDC) is used.
 */
void StaticLine::render(wxDC& dc)
{
    wxSize size = GetSize();
    if (on_fold_click && !vertical) {
        const FoldTitle       t      = fold_title();
        const ScalableBitmap &arrow  = folded ? arrow_folded : arrow_open;
        const wxColour        colour = hovered ? wxColour("#009688") : folded ? wxColour("#6B6B6B") : GetForegroundColour();
        dc.DrawBitmap(arrow.bmp(), {0, (size.y - arrow.GetBmpHeight()) / 2});
        if (icon.bmp().IsOk())
            dc.DrawBitmap(icon.bmp(), {t.icon_x, (size.y - icon.GetBmpHeight()) / 2});
        const int text_y = (size.y - dc.GetTextExtent(t.text).y) / 2;
        dc.SetTextForeground(StateColor::darkModeColorFor(colour));
        dc.DrawText(t.text, t.text_x, text_y);
        if (folded && count > 0) {
            dc.SetTextForeground(count_colour);
            dc.DrawText(wxString::Format("%d", count), t.count_x, text_y);
        }
        dc.SetPen(wxPen(StateColor::darkModeColorFor(lineColor)));
        dc.DrawLine(t.end + 5, size.y / 2, size.x, size.y / 2);
        return;
    }
    wxSize textSize;
    auto   label = GetLabel();
    if (!label.IsEmpty()) textSize = dc.GetTextExtent(label);
    wxRect titleRect{{0, 0}, size};
    titleRect.height = wxMax(icon.GetBmpHeight(), textSize.GetHeight());
    int contentWidth = icon.GetBmpWidth() + ((icon.bmp().IsOk() && textSize.GetWidth() > 0) ? 5 : 0) +
                textSize.GetWidth();
    if (vertical) titleRect.Deflate((size.GetWidth() - contentWidth) / 2, 0);
    if (icon.bmp().IsOk()) {
        dc.DrawBitmap(icon.bmp(), {0, (size.y - icon.GetBmpHeight()) / 2});
        titleRect.x += icon.GetBmpWidth() + 5;
    }
    if (!label.IsEmpty()) {
        dc.SetTextForeground(StateColor::darkModeColorFor(GetForegroundColour()));
        dc.DrawText(label, titleRect.x, (size.GetHeight() - textSize.GetHeight()) / 2);
        titleRect.x += textSize.GetWidth() + 5;
    }
    dc.SetPen(wxPen(StateColor::darkModeColorFor(lineColor)));
    if (vertical) {
        size.x /= 2;
        if (titleRect.y > 0) titleRect.y += 5;
        dc.DrawLine(size.x, titleRect.y, size.x, size.y);
    } else {
        size.y /= 2;
        dc.DrawLine(titleRect.x, size.y, size.x, size.y);
    }
}
