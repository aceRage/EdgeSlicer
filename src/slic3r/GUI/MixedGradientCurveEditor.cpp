#include "MixedGradientCurveEditor.hpp"
#include "slic3r/GUI/AgentMenu.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

#include <wx/dcbuffer.h>
#include <wx/graphics.h>
#include <wx/menu.h>

#include <algorithm>
#include <cmath>
#include <memory>

namespace Slic3r { namespace GUI {

namespace {
constexpr int   k_samples        = 96;    // polyline segments per curve
constexpr float k_snap           = 0.01f; // 1% snapping of dragged points
constexpr int   k_point_radius   = 5;     // DIP
constexpr int   k_hit_radius     = 9;     // DIP

float snap(float v) { return std::round(v / k_snap) * k_snap; }
} // namespace

MixedGradientCurve MixedGradientCurveEditor::linear_curve(float start, float end)
{
    return { { 0.f, std::clamp(start, 0.f, 1.f) }, { 1.f, std::clamp(end, 0.f, 1.f) } };
}

MixedGradientCurveEditor::MixedGradientCurveEditor(wxWindow *parent, const wxColour &color_a, const wxColour &color_b,
                                                   const MixedGradientCurve &curve)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxBORDER_NONE | wxWANTS_CHARS)
    , m_color_a(color_a)
    , m_color_b(color_b)
{
    SetBackgroundStyle(wxBG_STYLE_PAINT);
    SetMinSize(wxSize(FromDIP(290), FromDIP(180)));
    set_curve(curve);
    SetToolTip(_L("Drag points to shape the gradient.\nDouble-click to add a point, double-click a point to remove it.\n"
                  "Right-click for more options."));

    Bind(wxEVT_PAINT, &MixedGradientCurveEditor::on_paint, this);
    Bind(wxEVT_LEFT_DOWN, &MixedGradientCurveEditor::on_left_down, this);
    Bind(wxEVT_LEFT_UP, &MixedGradientCurveEditor::on_left_up, this);
    Bind(wxEVT_LEFT_DCLICK, &MixedGradientCurveEditor::on_left_dclick, this);
    Bind(wxEVT_RIGHT_DOWN, &MixedGradientCurveEditor::on_right_down, this);
    Bind(wxEVT_MOTION, &MixedGradientCurveEditor::on_motion, this);
    Bind(wxEVT_LEAVE_WINDOW, &MixedGradientCurveEditor::on_leave, this);
    Bind(wxEVT_MOUSE_CAPTURE_LOST, &MixedGradientCurveEditor::on_capture_lost, this);
    Bind(wxEVT_SIZE, [this](wxSizeEvent &evt) { Refresh(); evt.Skip(); });
}

MixedGradientCurveEditor::~MixedGradientCurveEditor()
{
    if (HasCapture())
        ReleaseMouse();
}

void MixedGradientCurveEditor::set_curve(const MixedGradientCurve &curve)
{
    m_curve = normalize_mixed_gradient_curve(curve);
    if (m_curve.size() < 2)
        m_curve = linear_curve(MixedFilament::k_default_gradient_dominant, MixedFilament::k_default_gradient_minority);
    m_drag_idx  = -1;
    m_hover_idx = -1;
    Refresh();
}

void MixedGradientCurveEditor::set_labels(const wxString &x_axis, const wxString &name_a, const wxString &name_b)
{
    m_x_label = x_axis;
    m_name_a  = name_a.IsEmpty() ? wxString("A") : name_a;
    m_name_b  = name_b.IsEmpty() ? wxString("B") : name_b;
    Refresh();
}

void MixedGradientCurveEditor::set_colors(const wxColour &color_a, const wxColour &color_b)
{
    m_color_a = color_a;
    m_color_b = color_b;
    Refresh();
}

wxRect MixedGradientCurveEditor::plot_rect() const
{
    const wxSize sz     = GetClientSize();
    const int    left   = FromDIP(38);
    const int    right  = FromDIP(12);
    const int    top    = FromDIP(24);
    const int    bottom = FromDIP(26);
    return wxRect(left, top, std::max(10, sz.GetWidth() - left - right), std::max(10, sz.GetHeight() - top - bottom));
}

wxPoint MixedGradientCurveEditor::to_screen(const MixedGradientCurvePoint &p) const
{
    const wxRect r = plot_rect();
    return wxPoint(r.GetLeft() + int(std::lround(p.x * float(r.GetWidth()))),
                   r.GetBottom() - int(std::lround(p.y * float(r.GetHeight()))));
}

MixedGradientCurvePoint MixedGradientCurveEditor::from_screen(const wxPoint &pt) const
{
    const wxRect r = plot_rect();
    const float  x = float(pt.x - r.GetLeft()) / float(std::max(1, r.GetWidth()));
    const float  y = float(r.GetBottom() - pt.y) / float(std::max(1, r.GetHeight()));
    return { std::clamp(x, 0.f, 1.f), std::clamp(y, 0.f, 1.f) };
}

int MixedGradientCurveEditor::hit_test(const wxPoint &pt) const
{
    const int hit2 = FromDIP(k_hit_radius) * FromDIP(k_hit_radius);
    int       best = -1;
    int       best_d2 = hit2 + 1;
    for (size_t i = 0; i < m_curve.size(); ++i) {
        const wxPoint s  = to_screen(m_curve[i]);
        const int     dx = s.x - pt.x, dy = s.y - pt.y;
        const int     d2 = dx * dx + dy * dy;
        if (d2 <= hit2 && d2 < best_d2) {
            best    = int(i);
            best_d2 = d2;
        }
    }
    return best;
}

void MixedGradientCurveEditor::notify()
{
    Refresh();
    wxCommandEvent evt(wxEVT_SLIDER, GetId());
    evt.SetEventObject(this);
    ProcessWindowEvent(evt);
}

void MixedGradientCurveEditor::remove_point(int idx)
{
    if (idx <= 0 || idx >= int(m_curve.size()) - 1)
        return; // end points stay
    m_curve.erase(m_curve.begin() + idx);
    m_hover_idx = -1;
    notify();
}

void MixedGradientCurveEditor::on_paint(wxPaintEvent &)
{
    wxBufferedPaintDC dc(this);
    const bool        is_dark = wxGetApp().dark_mode();
    const wxColour    bg      = GetParent() ? GetParent()->GetBackgroundColour() : GetBackgroundColour();
    dc.SetBackground(wxBrush(bg));
    dc.Clear();

    std::unique_ptr<wxGraphicsContext> gc(wxGraphicsContext::Create(dc));
    if (!gc)
        return;
    gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);

    const wxRect   r          = plot_rect();
    const wxColour grid_col   = is_dark ? wxColour(70, 70, 74) : wxColour(232, 232, 232);
    const wxColour axis_col   = is_dark ? wxColour(170, 170, 170) : wxColour(110, 110, 110);
    const wxColour text_col   = is_dark ? wxColour(210, 210, 210) : wxColour(90, 90, 90);
    const wxColour point_fill = is_dark ? wxColour(45, 45, 49) : wxColour(255, 255, 255);

    // Grid: 10% steps.
    gc->SetPen(wxPen(grid_col, 1));
    for (int i = 1; i < 10; ++i) {
        const double gx = r.GetLeft() + r.GetWidth() * i / 10.0;
        const double gy = r.GetBottom() - r.GetHeight() * i / 10.0;
        gc->StrokeLine(gx, r.GetTop(), gx, r.GetBottom());
        gc->StrokeLine(r.GetLeft(), gy, r.GetRight(), gy);
    }

    // Axes with arrow heads.
    const double ah = FromDIP(4);
    gc->SetPen(wxPen(axis_col, FromDIP(2)));
    gc->StrokeLine(r.GetLeft(), r.GetBottom(), r.GetLeft(), r.GetTop() - FromDIP(8));
    gc->StrokeLine(r.GetLeft(), r.GetBottom(), r.GetRight() + FromDIP(8), r.GetBottom());
    gc->SetBrush(wxBrush(axis_col));
    {
        wxGraphicsPath up = gc->CreatePath();
        up.MoveToPoint(r.GetLeft(), r.GetTop() - FromDIP(12));
        up.AddLineToPoint(r.GetLeft() - ah, r.GetTop() - FromDIP(5));
        up.AddLineToPoint(r.GetLeft() + ah, r.GetTop() - FromDIP(5));
        up.CloseSubpath();
        gc->FillPath(up);
        wxGraphicsPath right = gc->CreatePath();
        right.MoveToPoint(r.GetRight() + FromDIP(12), r.GetBottom());
        right.AddLineToPoint(r.GetRight() + FromDIP(5), r.GetBottom() - ah);
        right.AddLineToPoint(r.GetRight() + FromDIP(5), r.GetBottom() + ah);
        right.CloseSubpath();
        gc->FillPath(right);
    }

    // Labels.
    gc->SetFont(Label::Body_10, text_col);
    double tw = 0, th = 0;
    gc->GetTextExtent(_L("Material ratio"), &tw, &th);
    gc->DrawText(_L("Material ratio"), r.GetLeft() + FromDIP(8), r.GetTop() - FromDIP(22));
    gc->GetTextExtent("100%", &tw, &th);
    gc->DrawText("100%", r.GetLeft() - tw - FromDIP(5), r.GetTop() - th / 2);
    gc->DrawText("0%", r.GetLeft() - FromDIP(18), r.GetBottom() - th / 2);
    const wxString x_label = m_x_label.IsEmpty() ? _L("Model height") : m_x_label;
    gc->GetTextExtent(x_label, &tw, &th);
    gc->DrawText(x_label, r.GetRight() - tw, r.GetBottom() + FromDIP(6));
    gc->DrawText("0%", r.GetLeft() - FromDIP(4), r.GetBottom() + FromDIP(6));
    gc->GetTextExtent("100%", &tw, &th);

    // Curves: B (complement) first so A's draggable curve sits on top.
    auto stroke_curve = [&](const wxColour &col, bool complement) {
        wxGraphicsPath path = gc->CreatePath();
        for (int i = 0; i <= k_samples; ++i) {
            const float t = float(i) / float(k_samples);
            float       y = evaluate_mixed_gradient_curve(m_curve, t);
            if (complement)
                y = 1.f - y;
            const wxPoint s = to_screen({ t, y });
            if (i == 0)
                path.MoveToPoint(s.x, s.y);
            else
                path.AddLineToPoint(s.x, s.y);
        }
        gc->SetPen(wxPen(col.IsOk() ? col : axis_col, FromDIP(complement ? 2 : 3)));
        gc->StrokePath(path);
    };
    stroke_curve(m_color_b, true);
    stroke_curve(m_color_a, false);

    // Control points.
    const double pr = FromDIP(k_point_radius);
    for (size_t i = 0; i < m_curve.size(); ++i) {
        const wxPoint s      = to_screen(m_curve[i]);
        const bool    active = int(i) == m_drag_idx || int(i) == m_hover_idx;
        gc->SetPen(wxPen(m_color_a.IsOk() ? m_color_a : axis_col, FromDIP(active ? 2 : 1)));
        gc->SetBrush(wxBrush(active ? (m_color_a.IsOk() ? m_color_a : axis_col) : point_fill));
        gc->DrawEllipse(s.x - pr, s.y - pr, pr * 2, pr * 2);
    }

    // Readout of the point being dragged or hovered.
    const int show = m_drag_idx >= 0 ? m_drag_idx : m_hover_idx;
    if (show >= 0 && show < int(m_curve.size())) {
        const MixedGradientCurvePoint &p = m_curve[size_t(show)];
        const wxString txt = wxString::Format(_L("%d%%: %s %d%% / %s %d%%"), int(std::lround(p.x * 100.f)), m_name_a,
                                              int(std::lround(p.y * 100.f)), m_name_b, 100 - int(std::lround(p.y * 100.f)));
        gc->SetFont(Label::Body_10, text_col);
        gc->GetTextExtent(txt, &tw, &th);
        gc->DrawText(txt, r.GetRight() - tw, r.GetTop() - FromDIP(22));
    }
}

void MixedGradientCurveEditor::on_left_down(wxMouseEvent &evt)
{
    SetFocus();
    m_drag_idx = hit_test(evt.GetPosition());
    if (m_drag_idx >= 0 && !HasCapture())
        CaptureMouse();
    Refresh();
}

void MixedGradientCurveEditor::on_left_up(wxMouseEvent &)
{
    if (HasCapture())
        ReleaseMouse();
    if (m_drag_idx >= 0) {
        m_drag_idx = -1;
        // Tidy up (merges points dropped on top of each other) once the drag ends.
        m_curve = normalize_mixed_gradient_curve(m_curve);
        notify();
    }
}

void MixedGradientCurveEditor::on_left_dclick(wxMouseEvent &evt)
{
    const int idx = hit_test(evt.GetPosition());
    if (idx >= 0) {
        remove_point(idx);
        return;
    }
    if (m_curve.size() >= kMixedGradientCurveMaxPoints)
        return;
    MixedGradientCurvePoint p = from_screen(evt.GetPosition());
    p.x = snap(p.x);
    p.y = snap(p.y);
    if (p.x <= 0.f || p.x >= 1.f)
        return;
    m_curve.push_back(p);
    m_curve = normalize_mixed_gradient_curve(m_curve);
    notify();
}

void MixedGradientCurveEditor::on_right_down(wxMouseEvent &evt)
{
    const int idx = hit_test(evt.GetPosition());
    wxMenu    menu;
    const int id_remove = wxWindow::NewControlId();
    const int id_reset  = wxWindow::NewControlId();
    const int id_flip   = wxWindow::NewControlId();
    if (idx > 0 && idx < int(m_curve.size()) - 1)
        menu.Append(id_remove, _L("Remove point"));
    menu.Append(id_reset, _L("Reset to linear"));
    menu.Append(id_flip, _L("Flip vertically (swap A/B shares)"));
    menu.Bind(wxEVT_MENU, [this, idx](wxCommandEvent &) { remove_point(idx); }, id_remove);
    menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
        m_curve = linear_curve(m_curve.front().y, m_curve.back().y);
        notify();
    }, id_reset);
    menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
        for (MixedGradientCurvePoint &p : m_curve)
            p.y = 1.f - p.y;
        notify();
    }, id_flip);
    popup_menu(this, &menu, evt.GetPosition());
}

void MixedGradientCurveEditor::on_motion(wxMouseEvent &evt)
{
    if (m_drag_idx >= 0 && evt.Dragging() && evt.LeftIsDown()) {
        MixedGradientCurvePoint p    = from_screen(evt.GetPosition());
        const size_t            idx  = size_t(m_drag_idx);
        const size_t            last = m_curve.size() - 1;
        p.y                          = snap(p.y);
        if (idx == 0 || idx == last) {
            p.x = m_curve[idx].x; // end points stay at 0% / 100% height
        } else {
            // Stay between the neighbours so the point order (and its index) never changes mid-drag.
            const float lo = m_curve[idx - 1].x + kMixedGradientCurveMinDx;
            const float hi = m_curve[idx + 1].x - kMixedGradientCurveMinDx;
            p.x            = std::clamp(snap(p.x), lo, std::max(lo, hi));
        }
        if (p != m_curve[idx]) {
            m_curve[idx] = p;
            notify();
        }
        return;
    }
    const int hover = hit_test(evt.GetPosition());
    if (hover != m_hover_idx) {
        m_hover_idx = hover;
        SetCursor(hover >= 0 ? wxCursor(wxCURSOR_HAND) : wxNullCursor);
        Refresh();
    }
}

void MixedGradientCurveEditor::on_leave(wxMouseEvent &)
{
    if (m_hover_idx >= 0 && m_drag_idx < 0) {
        m_hover_idx = -1;
        Refresh();
    }
}

void MixedGradientCurveEditor::on_capture_lost(wxMouseCaptureLostEvent &)
{
    m_drag_idx = -1;
    Refresh();
}

}} // namespace Slic3r::GUI
