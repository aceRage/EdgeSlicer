#pragma once

#include "libslic3r/MixedFilament.hpp"

#include <wx/panel.h>
#include <wx/colour.h>

namespace Slic3r { namespace GUI {

// Interactive "Material Ratio vs Model Height" editor for a two-filament
// Z-gradient (MixedFilament::gradient_curve).
//
//   x axis: model height inside the gradient run, 0% (bottom) .. 100% (top)
//   y axis: share of a filament, 0% .. 100%
//
// The curve of component A is drawn in A's colour with draggable control
// points; component B's complementary share (100% - A) is drawn in B's colour.
//
// Mouse:
//   drag a point            move it (the end points move vertically only)
//   double-click empty      add a point there
//   double-click a point    remove it (not the end points)
//   right-click             menu: remove point / reset to linear / flip
//
// Every change emits wxEVT_SLIDER so the owner can refresh its preview.
class MixedGradientCurveEditor : public wxPanel
{
public:
    MixedGradientCurveEditor(wxWindow *parent, const wxColour &color_a, const wxColour &color_b, const MixedGradientCurve &curve);
    ~MixedGradientCurveEditor() override;

    // Always normalized, always at least two points (x = 0 and x = 1).
    const MixedGradientCurve &curve() const { return m_curve; }
    void                      set_curve(const MixedGradientCurve &curve);
    void                      set_colors(const wxColour &color_a, const wxColour &color_b);
    // Text under the x axis (default "Model height") and the names in the readout (default "A" / "B").
    void                      set_labels(const wxString &x_axis, const wxString &name_a, const wxString &name_b);

    // Straight line from `start` (share of A at the bottom) to `end` (at the top).
    static MixedGradientCurve linear_curve(float start, float end);

private:
    wxRect  plot_rect() const;
    wxPoint to_screen(const MixedGradientCurvePoint &p) const;
    MixedGradientCurvePoint from_screen(const wxPoint &pt) const;
    int     hit_test(const wxPoint &pt) const;
    void    notify();
    void    remove_point(int idx);

    void on_paint(wxPaintEvent &);
    void on_left_down(wxMouseEvent &evt);
    void on_left_up(wxMouseEvent &evt);
    void on_left_dclick(wxMouseEvent &evt);
    void on_right_down(wxMouseEvent &evt);
    void on_motion(wxMouseEvent &evt);
    void on_leave(wxMouseEvent &evt);
    void on_capture_lost(wxMouseCaptureLostEvent &);

    wxColour           m_color_a;
    wxColour           m_color_b;
    MixedGradientCurve m_curve;
    wxString           m_x_label;
    wxString           m_name_a { "A" };
    wxString           m_name_b { "B" };
    int                m_drag_idx  { -1 };
    int                m_hover_idx { -1 };
};

}} // namespace Slic3r::GUI
