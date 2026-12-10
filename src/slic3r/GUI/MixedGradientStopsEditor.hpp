#pragma once

#include "libslic3r/MixedFilament.hpp"

#include <wx/panel.h>
#include <wx/colour.h>

#include <vector>

namespace Slic3r { namespace GUI {

// Drag-and-drop editor for a multi-colour Z gradient (MixedGradientStop).
//
//   The strip on top is the result along the model height (0% left .. 100% right).
//   Under it every colour stop has a bar over the height range where it holds at 100%,
//   with a handle at each end; the gaps between bars are the transitions.
//
// Mouse:
//   drag a handle         move that end of the hold
//   drag a bar            move the whole hold (keeps its width)
//   click a transition    select it (the owner edits its curve)
//   right-click           menu: reset transition curve / spread colours evenly
//
// Every change of the holds emits wxEVT_SLIDER; a new transition selection emits wxEVT_CHOICE.
class MixedGradientStopsEditor : public wxPanel
{
public:
    MixedGradientStopsEditor(wxWindow *parent, const MixedGradientStops &stops, const std::vector<MixedGradientCurve> &curves);
    ~MixedGradientStopsEditor() override;

    const MixedGradientStops              &stops() const { return m_stops; }
    const std::vector<MixedGradientCurve> &curves() const { return m_curves; }
    // Replace everything (normalized); the selected transition is kept when it still exists.
    void set_stops(const MixedGradientStops &stops, const std::vector<MixedGradientCurve> &curves);
    // One colour / name per stop, aligned with stops().
    void set_colors(const std::vector<wxColour> &colors);
    void set_names(const std::vector<wxString> &names);

    int  selected_transition() const { return m_selected; }
    void select_transition(int idx);
    // The curve of one transition (y = share of the lower stop), from the owner's curve editor.
    void set_transition_curve(int idx, const MixedGradientCurve &curve);

    // Evenly spaced holds, `hold_width` wide (the first and last reach the ends of the run).
    static void spread_evenly(MixedGradientStops &stops, float hold_width = 0.1f);

private:
    enum class Part { None, Lo, Hi, Body, Transition };
    struct Hit
    {
        Part part { Part::None };
        int  stop { -1 };
        // A zero-width hold has both handles on one spot: the first drag direction picks one.
        bool ambiguous { false };
    };

    wxRect strip_rect() const;
    wxRect track_rect() const;
    int    x_of(float t) const;
    float  t_of(int x) const;
    Hit    hit_test(const wxPoint &pt) const;
    wxColour color_of(size_t stop) const;
    wxColour color_at(float t) const;
    void   notify_changed();
    void   notify_selected();

    void on_paint(wxPaintEvent &);
    void on_left_down(wxMouseEvent &evt);
    void on_left_up(wxMouseEvent &evt);
    void on_right_down(wxMouseEvent &evt);
    void on_motion(wxMouseEvent &evt);
    void on_leave(wxMouseEvent &evt);
    void on_capture_lost(wxMouseCaptureLostEvent &);

    MixedGradientStops              m_stops;
    std::vector<MixedGradientCurve> m_curves;
    std::vector<wxColour>           m_colors;
    std::vector<wxString>           m_names;
    int                             m_selected { 0 };
    Hit                             m_drag;
    Hit                             m_hover;
    int                             m_drag_start_x { 0 };
    float                           m_drag_lo { 0.f };
    float                           m_drag_hi { 0.f };
};

}} // namespace Slic3r::GUI
