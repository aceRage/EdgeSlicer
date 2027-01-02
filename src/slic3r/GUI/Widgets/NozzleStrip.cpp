#include "NozzleStrip.hpp"

#include <algorithm>
#include <cmath>

#include <wx/dcbuffer.h>
#include <wx/dcclient.h>
#include <wx/dcgraph.h>
#include <wx/image.h>
#include <wx/sizer.h>
#include <wx/stattext.h>

#include "libslic3r/PrinterSectionLayout.hpp"

#include "Label.hpp"
#include "SidebarColumn.hpp"
#include "StateColor.hpp"
#include "../GUI_App.hpp"
#include "../I18N.hpp"
#include "../wxExtensions.hpp"

namespace Slic3r { namespace GUI {

// ---- Sizes (DIP; tests/design_bambu29_mixed_nozzle_compare.md 4.2 / 4.4; the tiles': PrinterSectionLayout.hpp) --------------
namespace {
constexpr int NS_TILE_RADIUS    = 6;
constexpr double NS_DIM_ALPHA   = 0.3;

// The chips are as high as the sidebar's boxes (NozzleChipRow::chip_height).
constexpr int NS_CHIP_RADIUS    = 5;
constexpr int NS_CHIP_PAD       = 8;
constexpr int NS_CHIP_GAP       = SidebarLayout::ROW_GAP;
constexpr int NS_PILL_PAD       = 4;
constexpr int NS_PILL_RADIUS    = 3;

// 1.5 DIP accent border, at least one pixel.
int strip_border_width(const wxWindow *w) { return std::max(1, int(std::lround(1.5 * w->FromDIP(100) / 100.))); }

PrinterSection::TileSpacing tile_spacing(const wxWindow *w)
{
    using namespace PrinterSection;
    TileSpacing s;
    s.min_w        = w->FromDIP(TILE_MIN_W);
    s.pad_x        = w->FromDIP(TILE_PAD_X);
    s.pad_y        = w->FromDIP(TILE_PAD_Y);
    s.icon_gap     = w->FromDIP(TILE_ICON_GAP);
    s.line_overlap = w->FromDIP(TILE_LINE_OVERLAP);
    s.flow_gap     = w->FromDIP(TILE_FLOW_GAP);
    s.gap          = w->FromDIP(TILE_GAP);
    s.divider_w    = w->FromDIP(DIVIDER_W);
    return s;
}

// A tile's parts in the fonts of `dc`'s window.
PrinterSection::TileParts tile_parts(wxDC &dc, const wxWindow *w, const wxSize &icon, const wxString &label, const wxString &size,
                                     const wxString &flow, size_t dots)
{
    using namespace PrinterSection;
    TileParts p;
    p.icon_w = icon.x;
    p.icon_h = icon.y;
    dc.SetFont(NozzleStyle::tile_label_font());
    p.label_w = dc.GetTextExtent(label).x;
    p.label_h = dc.GetTextExtent("R1").y;
    dc.SetFont(NozzleStyle::size_font());
    p.size_w = dc.GetTextExtent(size).x;
    p.size_h = dc.GetTextExtent("0.4").y;
    dc.SetFont(NozzleStyle::flow_font());
    p.flow_w = flow.empty() ? 0 : dc.GetTextExtent(flow).x;
    p.flow_h = dc.GetTextExtent("Std").y;
    p.dots_w = dots_width(dots, w->FromDIP(TILE_DOT_D), w->FromDIP(TILE_DOT_GAP));
    return p;
}

wxFont strip_bold_font(wxFont f)
{
    f.MakeBold();
    return f;
}
} // namespace

namespace NozzleStyle {
wxColour tile_background() { return StateColor::darkModeColorFor(wxColour("#F4F4F4")); }
wxColour text() { return StateColor::darkModeColorFor(wxColour("#262E30")); }
wxColour secondary_text() { return StateColor::darkModeColorFor(wxColour("#6B6B6A")); }
wxColour accent() { return StateColor::darkModeColorFor(wxColour("#009688")); }
wxColour divider() { return StateColor::darkModeColorFor(wxColour("#DBDBDB")); }
wxColour error() { return StateColor::darkModeColorFor(wxColour("#D32F2F")); }
wxColour pill_background() { return StateColor::darkModeColorFor(wxColour("#E9E9E9")); }
wxColour hover_background() { return StateColor::darkModeColorFor(wxColour("#E8E8E8")); }
wxColour faded(const wxColour &c, const wxColour &bg, double alpha)
{
    auto mix = [alpha](unsigned char a, unsigned char b) { return (unsigned char) std::lround(a * alpha + b * (1. - alpha)); };
    return wxColour(mix(c.Red(), bg.Red()), mix(c.Green(), bg.Green()), mix(c.Blue(), bg.Blue()));
}
wxFont label_font() { return strip_bold_font(Label::Body_9); }
wxFont tile_label_font() { return strip_bold_font(Label::Body_12); }
wxFont size_font() { return Label::Body_14; }
wxFont flow_font() { return Label::Body_12; }
wxFont chip_font() { return Label::Body_14; } // the preset combos' text size, regular weight: bold distorts our font (owner, 2026-11-06)
wxFont chip_pill_font() { return Label::Body_12; }
} // namespace NozzleStyle

// ---- NozzleTileRow --------------------------------------------------------------------------------------------------

NozzleTileRow::NozzleTileRow(wxWindow *parent) : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    load_icons();
    update_metrics();
    Bind(wxEVT_PAINT, &NozzleTileRow::on_paint, this);
    Bind(wxEVT_SIZE, &NozzleTileRow::on_size, this);
    Bind(wxEVT_MOTION, &NozzleTileRow::on_motion, this);
    Bind(wxEVT_LEAVE_WINDOW, &NozzleTileRow::on_leave, this);
    // On the button press: a release left over from closing a menu or a dialog must not open a tile.
    Bind(wxEVT_LEFT_DOWN, &NozzleTileRow::on_click_event, this);
    Bind(wxEVT_RIGHT_DOWN, &NozzleTileRow::on_click_event, this);
}

void NozzleTileRow::load_icons()
{
    const bool dark = wxGetApp().dark_mode();
    m_icon          = create_scaled_bitmap(dark ? "edge_nozzle_tile_dark" : "edge_nozzle_tile", this, PrinterSection::TILE_ICON_H);
    wxImage img     = m_icon.ConvertToImage();
    if (!img.HasAlpha())
        img.InitAlpha();
    unsigned char *alpha = img.GetAlpha();
    for (int i = 0, n = img.GetWidth() * img.GetHeight(); alpha != nullptr && i < n; ++i)
        alpha[i] = (unsigned char) std::lround(alpha[i] * NS_DIM_ALPHA);
    m_icon_faded = wxBitmap(img, -1, m_icon.GetScaleFactor());
}

void NozzleTileRow::update_metrics()
{
    wxClientDC                        dc(this);
    const PrinterSection::TileSpacing spacing = tile_spacing(this);
    const wxSize                      icon    = ScalableBitmap::GetBmpSize(m_icon);
    // All tiles have the width the widest one needs (never clipped), and at least the usual one.
    const PrinterSection::TileParts usual = tile_parts(dc, this, icon, "R10", "0.4", "Std", 0);
    m_tile_w                              = PrinterSection::tile_width(usual, spacing);
    m_tile_h                              = PrinterSection::tile_height(usual, spacing);
    for (const NozzleTileView &t : m_tiles)
        m_tile_w = std::max(m_tile_w, PrinterSection::tile_width(tile_parts(dc, this, icon, t.label, t.size, t.flow, t.dots.size()), spacing));
}

void NozzleTileRow::set_tiles(const std::vector<NozzleTileView> &tiles)
{
    m_tiles = tiles;
    m_hover = -1;
    update_metrics();
    // Hidden, the row keeps an old size: the section's width is the one it gets when it is shown.
    layout_tiles(IsShown() ? GetClientSize().x : GetParent()->GetClientSize().x);
    Refresh();
}

wxRect NozzleTileRow::tile_rect(int index) const
{
    if (index < 0 || size_t(index) >= m_rects.size())
        return wxRect();
    wxRect r = m_rects[size_t(index)];
    r.SetPosition(ClientToScreen(r.GetPosition()));
    return r;
}

std::vector<AgentRegion> NozzleTileRow::agent_regions() const
{
    std::vector<AgentRegion> out;
    for (size_t i = 0; i < m_tiles.size() && i < m_rects.size(); ++i) {
        AgentRegion tile;
        tile.kind  = "nozzle_tile";
        tile.label = m_tiles[i].label;
        tile.value = m_tiles[i].flow.empty() ? m_tiles[i].size : m_tiles[i].size + " " + m_tiles[i].flow;
        tile.rect  = m_rects[i];
        tile.at    = wxPoint(tile.rect.x + tile.rect.width / 2, tile.rect.y + tile.rect.height / 2);
        out.push_back(tile);
    }
    return out;
}

void NozzleTileRow::layout_tiles(int width)
{
    m_rects.clear();
    m_dividers.clear();
    m_divider_y.clear();
    std::vector<bool> dividers;
    for (const NozzleTileView &t : m_tiles)
        dividers.push_back(t.divider_before);
    const PrinterSection::TileLayout layout = PrinterSection::layout_tiles(dividers, width, m_tile_w, m_tile_h, tile_spacing(this));
    for (const PrinterSection::TilePlace &place : layout.tiles) {
        if (place.divider_x >= 0) {
            m_dividers.push_back(place.divider_x);
            m_divider_y.push_back(place.y);
        }
        m_rects.emplace_back(place.x, place.y, m_tile_w, m_tile_h);
    }
    const int height = layout.height;
    if (height != m_height || GetMinSize().y != height) {
        m_height = height;
        SetMinSize(wxSize(m_tile_w, height));
        InvalidateBestSize();
        if (on_height_changed)
            CallAfter([this]() {
                if (on_height_changed)
                    on_height_changed();
            });
    }
}

wxSize NozzleTileRow::DoGetBestClientSize() const { return wxSize(m_tile_w, m_height > 0 ? m_height : m_tile_h); }

int NozzleTileRow::hit(const wxPoint &pt) const
{
    for (size_t i = 0; i < m_rects.size(); ++i)
        if (m_rects[i].Contains(pt))
            return int(i);
    return -1;
}

void NozzleTileRow::on_size(wxSizeEvent &evt)
{
    evt.Skip();
    layout_tiles(evt.GetSize().x);
    Refresh();
}

void NozzleTileRow::on_motion(wxMouseEvent &evt)
{
    const int h = hit(evt.GetPosition());
    if (h != m_hover) {
        m_hover = h;
        SetToolTip(h >= 0 ? m_tiles[size_t(h)].tooltip : wxString());
        SetCursor(h >= 0 ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
        Refresh();
    }
    evt.Skip();
}

void NozzleTileRow::on_leave(wxMouseEvent &evt)
{
    if (m_hover >= 0) {
        m_hover = -1;
        Refresh();
    }
    evt.Skip();
}

void NozzleTileRow::on_click_event(wxMouseEvent &evt)
{
    const int h = hit(evt.GetPosition());
    if (h >= 0 && on_click) {
        // After the mouse event: the handler opens a menu and may rebuild the strip.
        CallAfter([this, h]() {
            if (on_click)
                on_click(h);
        });
    }
}

void NozzleTileRow::on_paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC pdc(this);
    const wxColour        bg = GetParent()->GetBackgroundColour();
    pdc.SetBackground(wxBrush(bg));
    pdc.Clear();
    wxGCDC dc(pdc);
    for (size_t i = 0; i < m_dividers.size(); ++i) {
        dc.SetPen(wxPen(NozzleStyle::divider(), std::max(1, FromDIP(1))));
        const int top = m_divider_y[i] + m_tile_h / 5;
        dc.DrawLine(m_dividers[i], top, m_dividers[i], m_divider_y[i] + m_tile_h - m_tile_h / 5);
    }
    for (size_t i = 0; i < m_tiles.size() && i < m_rects.size(); ++i)
        paint_tile(dc, int(i), m_rects[i]);
}

void NozzleTileRow::paint_tile(wxDC &dc, int index, const wxRect &rect)
{
    const NozzleTileView &t   = m_tiles[size_t(index)];
    const wxColour        bg  = GetParent()->GetBackgroundColour();
    const double          a   = t.usable ? 1. : NS_DIM_ALPHA;
    auto                  col = [&](const wxColour &c) { return t.usable ? c : NozzleStyle::faded(c, bg, a); };
    const int             bw  = strip_border_width(this);
    wxRect                r   = rect;
    r.Deflate(bw / 2 + 1);

    // Background and border: accent when a filament of the plate prints here, a quiet outline on hover.
    const wxColour fill = col(m_hover == index ? NozzleStyle::hover_background() : NozzleStyle::tile_background());
    if (t.used)
        dc.SetPen(wxPen(col(NozzleStyle::accent()), bw));
    else if (m_hover == index)
        dc.SetPen(wxPen(col(NozzleStyle::secondary_text()), std::max(1, FromDIP(1))));
    else
        dc.SetPen(*wxTRANSPARENT_PEN);
    dc.SetBrush(wxBrush(fill));
    dc.DrawRoundedRectangle(r, FromDIP(NS_TILE_RADIUS));

    // The hotend icon, beside it the label over the size.
    using namespace PrinterSection;
    const TileSpacing sp    = tile_spacing(this);
    const wxBitmap   &icon  = t.usable ? m_icon : m_icon_faded;
    const TileParts   parts = tile_parts(dc, this, ScalableBitmap::GetBmpSize(icon), t.label, t.size, t.flow, t.dots.size());
    const int         upper = tile_upper_height(parts, sp);
    const int         text_w = std::max(parts.label_w, parts.size_w);
    int               x      = rect.x + (rect.width - parts.icon_w - sp.icon_gap - text_w) / 2;
    int               y      = rect.y + sp.pad_y;
    if (icon.IsOk())
        dc.DrawBitmap(icon, x, y + (upper - parts.icon_h) / 2, true);
    x += parts.icon_w + sp.icon_gap;
    const int text_y = y + (upper - (parts.label_h + parts.size_h - sp.line_overlap)) / 2;
    dc.SetFont(NozzleStyle::tile_label_font());
    dc.SetTextForeground(col(NozzleStyle::text()));
    dc.DrawText(t.label, x, text_y);
    dc.SetFont(NozzleStyle::size_font());
    dc.DrawText(t.size, x, text_y + parts.label_h - sp.line_overlap);
    y += upper;

    // The flow type, then up to four dots in the colours of the filaments printing here; a fourth "+" dot stands for more.
    x = rect.x + (rect.width - parts.flow_w - (parts.dots_w > 0 ? sp.flow_gap + parts.dots_w : 0)) / 2;
    dc.SetFont(NozzleStyle::flow_font());
    dc.SetTextForeground(col(NozzleStyle::secondary_text()));
    dc.DrawText(t.flow, x, y);
    x += parts.flow_w + sp.flow_gap;
    const int    d     = FromDIP(TILE_DOT_D);
    const size_t shown = std::min<size_t>(t.dots.size(), size_t(TILE_MAX_DOTS));
    for (size_t k = 0; k < shown; ++k, x += d + FromDIP(TILE_DOT_GAP)) {
        const bool more = k + 1 == size_t(TILE_MAX_DOTS) && t.dots.size() > size_t(TILE_MAX_DOTS);
        dc.SetPen(wxPen(col(NozzleStyle::divider()), 1));
        dc.SetBrush(wxBrush(more ? col(NozzleStyle::secondary_text()) : col(t.dots[k])));
        dc.DrawEllipse(x, y + (parts.flow_h - d + 1) / 2, d, d);
    }
}

void NozzleTileRow::sys_color_changed()
{
    load_icons();
    Refresh();
}

void NozzleTileRow::msw_rescale()
{
    load_icons();
    update_metrics();
    layout_tiles(IsShown() ? GetClientSize().x : GetParent()->GetClientSize().x);
    Refresh();
}

// ---- NozzleStrip ----------------------------------------------------------------------------------------------------

NozzleStrip::NozzleStrip(wxWindow *parent) : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE)
{
    SetBackgroundColour(parent->GetBackgroundColour());
    m_header  = new wxBoxSizer(wxHORIZONTAL);
    m_chevron = new ScalableButton(this, wxID_ANY, "chevron_down", wxEmptyString, wxDefaultSize, wxDefaultPosition,
                                   wxBU_EXACTFIT | wxNO_BORDER, false, 12);
    m_chevron->SetToolTip(_L("Click to collapse / expand"));
    m_title = new wxStaticText(this, wxID_ANY, _L("Nozzles"));
    m_title->SetFont(Label::Body_12);
    // Takes the room between the title and the buttons and shortens itself there; empty while the section is open.
    m_summary = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END | wxST_NO_AUTORESIZE);
    m_summary->SetFont(Label::Body_12);
    m_sync = new ScalableButton(this, wxID_ANY, "nozzle_sync");
    m_sync->SetToolTip(_L("Read the nozzles from the connected printer (the Device page's state; nothing is sent)."));
    m_sync->SetCursor(wxCURSOR_HAND);
    m_sync->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
        if (on_sync)
            CallAfter([this]() { on_sync(); });
    });
    m_settings = new wxStaticText(this, wxID_ANY, _L("Settings") + wxString::FromUTF8(" \xE2\x80\xBA"));
    m_settings->SetFont(Label::Body_12);
    m_settings->SetCursor(wxCURSOR_HAND);
    m_settings->SetToolTip(_L("Extruder settings: the nozzle size and type of every extruder and rack slot in this project."));
    m_settings->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &) {
        if (on_settings)
            CallAfter([this]() { on_settings(); });
    });
    m_settings->Bind(wxEVT_ENTER_WINDOW, [this](wxMouseEvent &e) {
        wxFont f = m_settings->GetFont();
        f.SetUnderlined(true);
        m_settings->SetFont(f);
        e.Skip();
    });
    m_settings->Bind(wxEVT_LEAVE_WINDOW, [this](wxMouseEvent &e) {
        wxFont f = m_settings->GetFont();
        f.SetUnderlined(false);
        m_settings->SetFont(f);
        e.Skip();
    });
    m_header->Add(m_chevron, 0, wxALIGN_CENTER_VERTICAL);
    m_header->Add(m_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(4));
    m_header->Add(m_summary, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(6));
    m_header->Add(m_sync, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(6));
    m_header->Add(m_settings, 0, wxALIGN_CENTER_VERTICAL);

    // The whole line folds the section, but for its two buttons. On the press, as the section titles: a release left over from a
    // dialog closing must not fold it.
    auto toggle = [this](wxMouseEvent &evt) {
        if (evt.GetEventObject() == this && evt.GetY() >= m_header->GetPosition().y + m_header->GetSize().y)
            return;
        if (on_toggle)
            CallAfter([this]() {
                if (on_toggle)
                    on_toggle();
            });
    };
    for (wxWindow *w : { static_cast<wxWindow *>(this), static_cast<wxWindow *>(m_chevron), static_cast<wxWindow *>(m_title), static_cast<wxWindow *>(m_summary) }) {
        w->Bind(wxEVT_LEFT_DOWN, toggle);
        w->Bind(wxEVT_LEFT_DCLICK, toggle);
    }
    for (wxWindow *w : { static_cast<wxWindow *>(m_chevron), static_cast<wxWindow *>(m_title), static_cast<wxWindow *>(m_summary) })
        w->SetCursor(wxCURSOR_HAND);
    // Space on the focused chevron.
    m_chevron->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
        if (on_toggle)
            on_toggle();
    });

    m_row     = new NozzleTileRow(this);
    auto *top = new wxBoxSizer(wxVERTICAL);
    top->Add(m_header, 0, wxEXPAND);
    top->Add(m_row, 0, wxEXPAND);
    SetSizer(top);
    m_row->Hide();
    apply_sizes();
    update_summary();
    sys_color_changed();
}

void NozzleStrip::apply_sizes()
{
    m_header->SetMinSize(-1, Label::TextDIP(PrinterSection::NOZZLE_HEADER_H, this));
    m_summary->SetMinSize(wxSize(FromDIP(10), -1));
}

int NozzleStrip::min_width() const
{
    const int header = row_min_width(*m_header, FromDIP(10));
    return m_tiles_active ? std::max(header, m_row->GetMinSize().x) : header;
}

void NozzleStrip::set_controls(wxWindow *controls)
{
    m_controls = controls;
    GetSizer()->Add(controls, 0, wxEXPAND);
    update_body();
}

void NozzleStrip::use_tiles(bool tiles)
{
    m_tiles_active = tiles;
    update_body();
}

void NozzleStrip::update_body()
{
    // A control about to be hidden does not keep the keyboard.
    if (wxWindow *focus = wxWindow::FindFocus();
        m_collapsed && focus != nullptr && (focus == m_row || m_row->IsDescendant(focus) || (m_controls != nullptr && m_controls->IsDescendant(focus))))
        m_chevron->SetFocus();
    m_row->Show(m_tiles_active && !m_collapsed);
    if (m_controls != nullptr)
        m_controls->Show(!m_tiles_active && !m_collapsed);
    // Reading the nozzles and the Extruder Settings dialog belong to the tiles.
    m_sync->Show(m_tiles_active && m_sync_wanted);
    m_settings->Show(m_tiles_active);
    InvalidateBestSize();
    Layout();
}

void NozzleStrip::show_sync(bool show)
{
    m_sync_wanted = show;
    if (m_sync->IsShown() != (show && m_tiles_active)) {
        m_sync->Show(show && m_tiles_active);
        Layout();
    }
}

void NozzleStrip::set_title(const wxString &title)
{
    if (m_title->GetLabel() != title) {
        m_title->SetLabel(title);
        Layout();
    }
}

void NozzleStrip::set_summary(const wxString &summary, const wxString &tooltip, bool warning)
{
    if (m_summary_text == summary && m_summary_tooltip == tooltip && m_summary_warning == warning)
        return;
    m_summary_text    = summary;
    m_summary_tooltip = tooltip;
    m_summary_warning = warning;
    update_summary();
}

void NozzleStrip::update_summary()
{
    const wxString text = m_collapsed ? m_summary_text : wxString();
    if (m_summary->GetLabel() != text)
        m_summary->SetLabel(text);
    m_summary->SetForegroundColour(m_summary_warning ? NozzleStyle::error() : NozzleStyle::secondary_text());
    m_summary->Refresh();
    wxString tip = _L("Click to collapse / expand");
    if (m_collapsed && !m_summary_tooltip.empty())
        tip = m_summary_tooltip + "\n" + tip;
    for (wxWindow *w : { static_cast<wxWindow *>(m_title), static_cast<wxWindow *>(m_summary) })
        if (w->GetToolTipText() != tip)
            w->SetToolTip(tip);
}

void NozzleStrip::set_collapsed(bool collapsed)
{
    if (m_collapsed == collapsed)
        return;
    m_collapsed = collapsed;
    m_chevron->SetBitmap_(collapsed ? "chevron_right" : "chevron_down");
    update_summary();
    update_body();
}

void NozzleStrip::sys_color_changed()
{
    SetBackgroundColour(GetParent()->GetBackgroundColour());
    m_title->SetForegroundColour(NozzleStyle::text());
    m_settings->SetForegroundColour(NozzleStyle::accent());
    m_chevron->msw_rescale();
    m_sync->msw_rescale();
    m_row->sys_color_changed();
    update_summary();
    Refresh();
}

void NozzleStrip::msw_rescale()
{
    m_chevron->msw_rescale();
    m_sync->msw_rescale();
    apply_sizes();
    m_row->msw_rescale();
    Layout();
}

// ---- NozzleChipRow --------------------------------------------------------------------------------------------------

NozzleChipRow::NozzleChipRow(wxWindow *parent) : wxWindow(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxFULL_REPAINT_ON_RESIZE)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    Bind(wxEVT_PAINT, &NozzleChipRow::on_paint, this);
    Bind(wxEVT_SIZE, &NozzleChipRow::on_size, this);
    Bind(wxEVT_MOTION, &NozzleChipRow::on_motion, this);
    Bind(wxEVT_LEAVE_WINDOW, &NozzleChipRow::on_leave, this);
    Bind(wxEVT_LEFT_DOWN, &NozzleChipRow::on_click_event, this);
}

static wxString strip_chip_label_text(const NozzleChipView &c) { return c.edited ? c.label + "*" : c.label; }

int NozzleChipRow::chip_width(int index) const
{
    const NozzleChipView &c = m_chips[size_t(index)];
    wxClientDC            dc(const_cast<NozzleChipRow *>(this));
    dc.SetFont(NozzleStyle::chip_font());
    int w = FromDIP(2 * NS_CHIP_PAD) + dc.GetTextExtent(strip_chip_label_text(c)).x;
    if (!c.tools.empty()) {
        dc.SetFont(NozzleStyle::chip_pill_font());
        w += FromDIP(5) + dc.GetTextExtent(c.tools).x + FromDIP(2 * NS_PILL_PAD);
    }
    return w;
}

void NozzleChipRow::set_chips(const std::vector<NozzleChipView> &chips, int selected)
{
    m_chips    = chips;
    m_selected = selected;
    m_hover    = -1;
    layout_chips(GetClientSize().x);
    Refresh();
}

void NozzleChipRow::set_selected(int index)
{
    if (index != m_selected) {
        m_selected = index;
        Refresh();
    }
}

int NozzleChipRow::chip_height() const
{
    wxClientDC dc(const_cast<NozzleChipRow *>(this));
    dc.SetFont(NozzleStyle::chip_font());
    return SidebarLayout::row_height(dc.GetTextExtent("Ag").y, FromDIP(SidebarLayout::ROW_TEXT_PAD), FromDIP(SidebarLayout::ROW_MIN_H));
}

int NozzleChipRow::one_row_width() const
{
    int width = 0;
    for (size_t i = 0; i < m_chips.size(); ++i)
        width += (i > 0 ? FromDIP(NS_CHIP_GAP) : 0) + chip_width(int(i));
    return width;
}

void NozzleChipRow::layout_chips(int width)
{
    m_rects.clear();
    const int h   = chip_height();
    const int gap = FromDIP(NS_CHIP_GAP);
    int       x = 0, y = 0, widest = 0;
    for (size_t i = 0; i < m_chips.size(); ++i) {
        const int w = chip_width(int(i));
        widest      = std::max(widest, w);
        // Wrap onto another row instead of becoming a drop-down list.
        if (x > 0 && width > 0 && x + gap + w > width) {
            x = 0;
            y += h + gap;
        } else if (x > 0) {
            x += gap;
        }
        m_rects.emplace_back(x, y, w, h);
        x += w;
    }
    const int height = m_chips.empty() ? 0 : y + h;
    if (height != m_height || GetMinSize().x != widest) {
        m_height = height;
        SetMinSize(wxSize(widest, height));
        InvalidateBestSize();
        if (on_height_changed)
            CallAfter([this]() {
                if (on_height_changed)
                    on_height_changed();
            });
    }
}

wxSize NozzleChipRow::DoGetBestClientSize() const { return wxSize(GetMinSize().x > 0 ? GetMinSize().x : FromDIP(60), m_height > 0 ? m_height : chip_height()); }

int NozzleChipRow::hit(const wxPoint &pt) const
{
    for (size_t i = 0; i < m_rects.size(); ++i)
        if (m_rects[i].Contains(pt))
            return int(i);
    return -1;
}

void NozzleChipRow::on_size(wxSizeEvent &evt)
{
    evt.Skip();
    layout_chips(evt.GetSize().x);
    Refresh();
}

void NozzleChipRow::on_motion(wxMouseEvent &evt)
{
    const int h = hit(evt.GetPosition());
    if (h != m_hover) {
        m_hover = h;
        SetToolTip(h >= 0 ? m_chips[size_t(h)].tooltip : wxString());
        SetCursor(h >= 0 ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
        Refresh();
    }
    evt.Skip();
}

void NozzleChipRow::on_leave(wxMouseEvent &evt)
{
    if (m_hover >= 0) {
        m_hover = -1;
        Refresh();
    }
    evt.Skip();
}

void NozzleChipRow::on_click_event(wxMouseEvent &evt)
{
    const int h = hit(evt.GetPosition());
    if (h < 0)
        return;
    m_selected = h;
    Refresh();
    if (on_pick)
        CallAfter([this, h]() {
            if (on_pick)
                on_pick(h);
        });
}

void NozzleChipRow::on_paint(wxPaintEvent &)
{
    wxAutoBufferedPaintDC pdc(this);
    const wxColour        bg = GetParent()->GetBackgroundColour();
    pdc.SetBackground(wxBrush(bg));
    pdc.Clear();
    wxGCDC    dc(pdc);
    const int bw = strip_border_width(this);
    for (size_t i = 0; i < m_chips.size() && i < m_rects.size(); ++i) {
        const NozzleChipView &c   = m_chips[i];
        const bool            sel = int(i) == m_selected;
        wxRect                r   = m_rects[i];
        r.Deflate(bw / 2 + 1);
        const wxColour edge = c.missing ? NozzleStyle::error() : sel ? NozzleStyle::accent() : NozzleStyle::divider();
        dc.SetPen(wxPen(edge, sel || c.missing ? bw : std::max(1, FromDIP(1))));
        dc.SetBrush(wxBrush(int(i) == m_hover ? NozzleStyle::hover_background() : bg));
        dc.DrawRoundedRectangle(r, FromDIP(NS_CHIP_RADIUS));
        dc.SetFont(NozzleStyle::chip_font());
        const wxString label = strip_chip_label_text(c);
        const wxSize   lsz   = dc.GetTextExtent(label);
        int            x     = m_rects[i].x + FromDIP(NS_CHIP_PAD);
        dc.SetTextForeground(sel ? NozzleStyle::accent() : NozzleStyle::text());
        dc.DrawText(label, x, m_rects[i].y + (m_rects[i].height - lsz.y) / 2);
        x += lsz.x + FromDIP(5);
        if (!c.tools.empty()) {
            dc.SetFont(NozzleStyle::chip_pill_font());
            const wxSize psz = dc.GetTextExtent(c.tools);
            const wxRect pill(x, m_rects[i].y + (m_rects[i].height - psz.y) / 2 - FromDIP(1), psz.x + FromDIP(2 * NS_PILL_PAD), psz.y + FromDIP(2));
            dc.SetPen(*wxTRANSPARENT_PEN);
            dc.SetBrush(wxBrush(NozzleStyle::pill_background()));
            dc.DrawRoundedRectangle(pill, FromDIP(NS_PILL_RADIUS));
            dc.SetTextForeground(NozzleStyle::secondary_text());
            dc.DrawText(c.tools, pill.x + FromDIP(NS_PILL_PAD), pill.y + FromDIP(1));
        }
    }
}

void NozzleChipRow::msw_rescale()
{
    layout_chips(GetClientSize().x);
    Refresh();
}

}} // namespace Slic3r::GUI
