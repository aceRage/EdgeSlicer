#include "MixedGradientStopsEditor.hpp"
#include "slic3r/GUI/AgentMenu.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MixedGradientSelector.hpp"
#include "Widgets/Label.hpp"

#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/menu.h>

#include <algorithm>
#include <cmath>
#include <memory>

namespace Slic3r { namespace GUI {

namespace {
constexpr float k_stops_snap         = 0.01f; // 1% snapping
constexpr int   k_stops_handle_w     = 8;     // DIP
constexpr int   k_stops_hit_slop     = 6;     // DIP
constexpr int   k_stops_strip_h      = 22;    // DIP
constexpr int   k_stops_track_h      = 22;    // DIP

float stops_snap(float v) { return std::round(v / k_stops_snap) * k_stops_snap; }
int   stops_pct(float v) { return int(std::lround(v * 100.f)); }
} // namespace

void MixedGradientStopsEditor::spread_evenly(MixedGradientStops &stops, float hold_width)
{
    const size_t n = stops.size();
    if (n == 0)
        return;
    if (n == 1) {
        stops[0].hold_lo = 0.f;
        stops[0].hold_hi = 1.f;
        return;
    }
    const float half = std::clamp(hold_width, 0.f, 0.5f / float(n - 1)) * 0.5f;
    for (size_t i = 0; i < n; ++i) {
        const float c   = float(i) / float(n - 1);
        stops[i].hold_lo = i == 0 ? 0.f : stops_snap(c - half);
        stops[i].hold_hi = i + 1 == n ? 1.f : stops_snap(c + half);
    }
}

MixedGradientStopsEditor::MixedGradientStopsEditor(wxWindow *parent, const MixedGradientStops &stops,
                                                   const std::vector<MixedGradientCurve> &curves)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxWANTS_CHARS)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetMinSize(wxSize(FromDIP(290), FromDIP(104)));
    set_stops(stops, curves);
    SetToolTip(_L("Each bar is where that colour prints at 100%.\nDrag its ends or the whole bar along the model height; "
                  "the gaps between bars blend from one colour into the next.\nClick a gap to edit its blend curve below. "
                  "Right-click for more options."));

    Bind(wxEVT_PAINT, &MixedGradientStopsEditor::on_paint, this);
    Bind(wxEVT_LEFT_DOWN, &MixedGradientStopsEditor::on_left_down, this);
    Bind(wxEVT_LEFT_UP, &MixedGradientStopsEditor::on_left_up, this);
    Bind(wxEVT_RIGHT_DOWN, &MixedGradientStopsEditor::on_right_down, this);
    Bind(wxEVT_MOTION, &MixedGradientStopsEditor::on_motion, this);
    Bind(wxEVT_LEAVE_WINDOW, &MixedGradientStopsEditor::on_leave, this);
    Bind(wxEVT_MOUSE_CAPTURE_LOST, &MixedGradientStopsEditor::on_capture_lost, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &evt) { Refresh(); evt.Skip(); });
}

MixedGradientStopsEditor::~MixedGradientStopsEditor()
{
    if (HasCapture())
        ReleaseMouse();
}

void MixedGradientStopsEditor::set_stops(const MixedGradientStops &stops, const std::vector<MixedGradientCurve> &curves)
{
    m_stops  = stops;
    m_curves = curves;
    normalize_mixed_gradient_stops(m_stops, m_curves);
    m_selected = std::clamp(m_selected, 0, std::max(0, int(m_curves.size()) - 1));
    m_drag     = {};
    m_hover    = {};
    Refresh();
}

void MixedGradientStopsEditor::set_colors(const std::vector<wxColour> &colors)
{
    m_colors = colors;
    Refresh();
}

void MixedGradientStopsEditor::set_names(const std::vector<wxString> &names)
{
    m_names = names;
    Refresh();
}

void MixedGradientStopsEditor::select_transition(int idx)
{
    idx = std::clamp(idx, 0, std::max(0, int(m_curves.size()) - 1));
    if (idx != m_selected) {
        m_selected = idx;
        Refresh();
        notify_selected();
    }
}

void MixedGradientStopsEditor::set_transition_curve(int idx, const MixedGradientCurve &curve)
{
    if (idx < 0 || idx >= int(m_curves.size()))
        return;
    m_curves[size_t(idx)] = curve;
    normalize_mixed_gradient_stops(m_stops, m_curves);
    Refresh();
}

wxRect MixedGradientStopsEditor::strip_rect() const
{
    const wxSize sz   = GetClientSize();
    const int    side = FromDIP(14);
    return wxRect(side, FromDIP(20), std::max(10, sz.GetWidth() - 2 * side), FromDIP(k_stops_strip_h));
}

wxRect MixedGradientStopsEditor::track_rect() const
{
    const wxRect s = strip_rect();
    return wxRect(s.GetLeft(), s.GetBottom() + FromDIP(8), s.GetWidth(), FromDIP(k_stops_track_h));
}

int MixedGradientStopsEditor::x_of(float t) const
{
    const wxRect r = strip_rect();
    return r.GetLeft() + int(std::lround(std::clamp(t, 0.f, 1.f) * float(r.GetWidth())));
}

float MixedGradientStopsEditor::t_of(int x) const
{
    const wxRect r = strip_rect();
    return std::clamp(float(x - r.GetLeft()) / float(std::max(1, r.GetWidth())), 0.f, 1.f);
}

wxColour MixedGradientStopsEditor::color_of(size_t stop) const
{
    return stop < m_colors.size() && m_colors[stop].IsOk() ? m_colors[stop] : wxColour(128, 128, 128);
}

wxColour MixedGradientStopsEditor::color_at(float t) const
{
    const auto shares = evaluate_mixed_gradient_stops(m_stops, m_curves, t);
    int a = -1, b = -1;
    for (size_t i = 0; i < shares.size(); ++i)
        if (shares[i].second > 0.f) {
            if (a < 0)
                a = int(i);
            else
                b = int(i);
        }
    if (a < 0)
        return color_of(0);
    if (b < 0)
        return color_of(size_t(a));
    return blend_pair_filament_mixer(color_of(size_t(a)), color_of(size_t(b)), shares[size_t(b)].second);
}

MixedGradientStopsEditor::Hit MixedGradientStopsEditor::hit_test(const wxPoint &pt) const
{
    Hit          hit;
    const wxRect track = track_rect();
    const wxRect strip = strip_rect();
    const int    slop  = FromDIP(k_stops_hit_slop);
    const int    n     = int(m_stops.size());
    if (n == 0)
        return hit;

    if (pt.y >= track.GetTop() - slop && pt.y <= track.GetBottom() + slop) {
        // Handles first: the closest one within reach. The first stop has no low handle and the last no high one.
        int best_d = FromDIP(k_stops_handle_w) / 2 + slop + 1;
        for (int i = 0; i < n; ++i) {
            const int xl = x_of(m_stops[size_t(i)].hold_lo);
            const int xh = x_of(m_stops[size_t(i)].hold_hi);
            if (i > 0 && std::abs(pt.x - xl) < best_d) {
                best_d = std::abs(pt.x - xl);
                hit    = { Part::Lo, i, false };
            }
            if (i + 1 < n && std::abs(pt.x - xh) <= best_d) {
                const bool same_spot = i > 0 && xl == xh;
                best_d               = std::abs(pt.x - xh);
                hit                  = { Part::Hi, i, same_spot };
            }
        }
        if (hit.part != Part::None)
            return hit;
        for (int i = 0; i < n; ++i)
            if (pt.x >= x_of(m_stops[size_t(i)].hold_lo) && pt.x <= x_of(m_stops[size_t(i)].hold_hi) && i > 0 && i + 1 < n)
                return { Part::Body, i, false };
    }
    if (pt.y >= strip.GetTop() - slop && pt.y <= track.GetBottom() + slop) {
        const float t = t_of(pt.x);
        for (int i = 0; i + 1 < n; ++i)
            if (t > m_stops[size_t(i)].hold_hi && t < m_stops[size_t(i + 1)].hold_lo)
                return { Part::Transition, i, false };
        // A zero-width transition: pick the one at that boundary.
        for (int i = 0; i + 1 < n; ++i)
            if (std::abs(pt.x - x_of(m_stops[size_t(i)].hold_hi)) <= slop)
                return { Part::Transition, i, false };
    }
    return hit;
}

void MixedGradientStopsEditor::notify_changed()
{
    Refresh();
    wxCommandEvent evt(wxEVT_SLIDER, GetId());
    evt.SetEventObject(this);
    ProcessWindowEvent(evt);
}

void MixedGradientStopsEditor::notify_selected()
{
    wxCommandEvent evt(wxEVT_CHOICE, GetId());
    evt.SetEventObject(this);
    evt.SetInt(m_selected);
    ProcessWindowEvent(evt);
}

void MixedGradientStopsEditor::on_paint(wxPaintEvent &)
{
    wxBufferedPaintDC dc(this);
    const bool        is_dark = wxGetApp().dark_mode();
    const wxColour    bg      = GetParent() ? GetParent()->GetBackgroundColour() : GetBackgroundColour();
    dc.SetBackground(wxBrush(bg));
    dc.Clear();

    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc || m_stops.empty())
        return;
    gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

    const wxColour text_col   = is_dark ? wxColour(210, 210, 210) : wxColour(90, 90, 90);
    const wxColour frame_col  = is_dark ? wxColour(110, 110, 110) : wxColour(180, 180, 180);
    const wxColour select_col = wxColour(0, 150, 136);
    const wxColour handle_bg  = is_dark ? wxColour(45, 45, 49) : wxColour(255, 255, 255);
    const wxRect   strip      = strip_rect();
    const wxRect   track      = track_rect();
    const int      n          = int(m_stops.size());

    // Result strip, one column per pixel.
    for (int x = strip.GetLeft(); x <= strip.GetRight(); ++x) {
        const wxColour c = color_at(t_of(x));
        gc->SetPen(wxPen(c, 1));
        gc->StrokeLine(x + 0.5, strip.GetTop(), x + 0.5, strip.GetBottom() + 1);
    }
    gc->SetBrush(*wxTRANSPARENT_BRUSH);
    gc->SetPen(wxPen(frame_col, 1));
    gc->DrawRectangle(strip.GetLeft(), strip.GetTop(), strip.GetWidth(), strip.GetHeight());

    // Selected transition: bracket over the strip and a tinted gap in the track.
    if (m_selected >= 0 && m_selected + 1 < n) {
        const int x0 = x_of(m_stops[size_t(m_selected)].hold_hi);
        const int x1 = std::max(x0 + 2, x_of(m_stops[size_t(m_selected + 1)].hold_lo));
        gc->SetPen(wxPen(select_col, FromDIP(2)));
        gc->SetBrush(*wxTRANSPARENT_BRUSH);
        gc->DrawRectangle(x0, strip.GetTop() - FromDIP(2), x1 - x0, strip.GetHeight() + FromDIP(4));
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(wxColour(select_col.Red(), select_col.Green(), select_col.Blue(), 40)));
        gc->DrawRectangle(x0, track.GetTop(), x1 - x0, track.GetHeight());
    }

    // Track baseline.
    gc->SetPen(wxPen(frame_col, 1, wxPENSTYLE_SHORT_DASH));
    const double mid_y = track.GetTop() + track.GetHeight() / 2.0;
    gc->StrokeLine(track.GetLeft(), mid_y, track.GetRight(), mid_y);

    // Hold bars with their handles.
    const double bar_h = track.GetHeight() * 0.55;
    const double hw    = FromDIP(k_stops_handle_w);
    for (int i = 0; i < n; ++i) {
        const MixedGradientStop &s  = m_stops[size_t(i)];
        const wxColour           c  = color_of(size_t(i));
        const int                xl = x_of(s.hold_lo);
        const int                xh = x_of(s.hold_hi);
        gc->SetPen(wxPen(frame_col, 1));
        gc->SetBrush(wxBrush(c));
        gc->DrawRoundedRectangle(xl, mid_y - bar_h / 2, std::max(2, xh - xl), bar_h, FromDIP(3));
        auto draw_handle = [&](int x, bool active) {
            gc->SetPen(wxPen(active ? select_col : frame_col, FromDIP(active ? 2 : 1)));
            gc->SetBrush(wxBrush(active ? c : handle_bg));
            gc->DrawRoundedRectangle(x - hw / 2, track.GetTop(), hw, track.GetHeight(), FromDIP(2));
        };
        auto is_active = [&](Part p) {
            return (m_drag.stop == i && (m_drag.part == p || m_drag.part == Part::Body)) ||
                   (m_drag.part == Part::None && m_hover.stop == i && (m_hover.part == p || m_hover.part == Part::Body));
        };
        if (i > 0)
            draw_handle(xl, is_active(Part::Lo));
        if (i + 1 < n)
            draw_handle(xh, is_active(Part::Hi));
    }

    // Labels: title, axis ends, and a readout of what is under the mouse or being dragged.
    gc->SetFont(Label::Body_10, text_col);
    double tw = 0, th = 0;
    gc->DrawText(_L("Colour stops"), strip.GetLeft(), FromDIP(2));
    const double axis_y = track.GetBottom() + FromDIP(4);
    gc->DrawText("0%", strip.GetLeft(), axis_y);
    gc->GetTextExtent(_L("Model height"), &tw, &th);
    gc->DrawText(_L("Model height"), strip.GetLeft() + (strip.GetWidth() - tw) / 2, axis_y);
    gc->GetTextExtent("100%", &tw, &th);
    gc->DrawText("100%", strip.GetRight() - tw, axis_y);

    const Hit &show = m_drag.part != Part::None ? m_drag : m_hover;
    wxString   readout;
    auto       name_of = [this](int i) {
        return i >= 0 && i < int(m_names.size()) && !m_names[size_t(i)].IsEmpty() ? m_names[size_t(i)]
                                                                                 : wxString::Format(_L("Colour %d"), i + 1);
    };
    if (show.stop >= 0 && show.stop < n && show.part != Part::Transition && show.part != Part::None) {
        const MixedGradientStop &s = m_stops[size_t(show.stop)];
        readout = wxString::Format(_L("%s: 100%% from %d%% to %d%%"), name_of(show.stop), stops_pct(s.hold_lo), stops_pct(s.hold_hi));
    } else {
        const int sel = show.part == Part::Transition ? show.stop : m_selected;
        if (sel >= 0 && sel + 1 < n)
            readout = wxString::Format(_L("%s → %s: %d%% to %d%%"), name_of(sel), name_of(sel + 1),
                                       stops_pct(m_stops[size_t(sel)].hold_hi), stops_pct(m_stops[size_t(sel + 1)].hold_lo));
    }
    if (!readout.IsEmpty()) {
        gc->GetTextExtent(readout, &tw, &th);
        gc->DrawText(readout, strip.GetRight() - tw, FromDIP(2));
    }
}

void MixedGradientStopsEditor::on_left_down(wxMouseEvent &evt)
{
    SetFocus();
    Hit hit = hit_test(evt.GetPosition());
    if (hit.part == Part::Transition) {
        select_transition(hit.stop);
        return;
    }
    if (hit.part == Part::None)
        return;
    m_drag         = hit;
    m_drag_start_x = evt.GetPosition().x;
    m_drag_lo      = m_stops[size_t(hit.stop)].hold_lo;
    m_drag_hi      = m_stops[size_t(hit.stop)].hold_hi;
    if (!HasCapture())
        CaptureMouse();
    Refresh();
}

void MixedGradientStopsEditor::on_left_up(wxMouseEvent &)
{
    if (HasCapture())
        ReleaseMouse();
    if (m_drag.part != Part::None) {
        m_drag = {};
        normalize_mixed_gradient_stops(m_stops, m_curves);
        notify_changed();
    }
}

void MixedGradientStopsEditor::on_right_down(wxMouseEvent &evt)
{
    const Hit hit = hit_test(evt.GetPosition());
    if (hit.part == Part::Transition)
        select_transition(hit.stop);
    wxMenu    menu;
    const int id_reset_curve = wxWindow::NewControlId();
    const int id_spread      = wxWindow::NewControlId();
    if (m_selected >= 0 && m_selected < int(m_curves.size()))
        menu.Append(id_reset_curve, _L("Reset this blend to linear"));
    menu.Append(id_spread, _L("Spread colours evenly"));
    menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
        if (m_selected >= 0 && m_selected < int(m_curves.size())) {
            m_curves[size_t(m_selected)].clear();
            notify_changed();
            notify_selected(); // the owner reloads the curve editor
        }
    }, id_reset_curve);
    menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
        spread_evenly(m_stops);
        normalize_mixed_gradient_stops(m_stops, m_curves);
        notify_changed();
    }, id_spread);
    popup_menu(this, &menu, evt.GetPosition());
}

void MixedGradientStopsEditor::on_motion(wxMouseEvent &evt)
{
    const int n = int(m_stops.size());
    if (m_drag.part != Part::None && evt.Dragging() && evt.LeftIsDown() && m_drag.stop >= 0 && m_drag.stop < n) {
        const int x = evt.GetPosition().x;
        if (m_drag.ambiguous) {
            if (x == m_drag_start_x)
                return;
            m_drag.part      = x < m_drag_start_x ? Part::Lo : Part::Hi;
            m_drag.ambiguous = false;
        }
        const size_t i      = size_t(m_drag.stop);
        const float  min_lo = i > 0 ? m_stops[i - 1].hold_hi : 0.f;
        const float  max_hi = i + 1 < size_t(n) ? m_stops[i + 1].hold_lo : 1.f;
        MixedGradientStop &s = m_stops[i];
        const float t = stops_snap(t_of(x));
        if (m_drag.part == Part::Lo) {
            s.hold_lo = std::clamp(t, min_lo, s.hold_hi);
        } else if (m_drag.part == Part::Hi) {
            s.hold_hi = std::clamp(t, s.hold_lo, max_hi);
        } else if (m_drag.part == Part::Body) {
            const float width = m_drag_hi - m_drag_lo;
            float       lo    = stops_snap(m_drag_lo + (t_of(x) - t_of(m_drag_start_x)));
            lo                = std::clamp(lo, min_lo, std::max(min_lo, max_hi - width));
            s.hold_lo         = lo;
            s.hold_hi         = std::min(max_hi, lo + width);
        }
        notify_changed();
        return;
    }
    const Hit hover = hit_test(evt.GetPosition());
    if (hover.part != m_hover.part || hover.stop != m_hover.stop) {
        m_hover = hover;
        wxCursor cursor = wxNullCursor;
        if (hover.part == Part::Lo || hover.part == Part::Hi || hover.part == Part::Body)
            cursor = wxCursor(wxCURSOR_SIZEWE);
        else if (hover.part == Part::Transition)
            cursor = wxCursor(wxCURSOR_HAND);
        SetCursor(cursor);
        Refresh();
    }
}

void MixedGradientStopsEditor::on_leave(wxMouseEvent &)
{
    if (m_hover.part != Part::None && m_drag.part == Part::None) {
        m_hover = {};
        Refresh();
    }
}

void MixedGradientStopsEditor::on_capture_lost(wxMouseCaptureLostEvent &)
{
    m_drag = {};
    Refresh();
}

}} // namespace Slic3r::GUI
