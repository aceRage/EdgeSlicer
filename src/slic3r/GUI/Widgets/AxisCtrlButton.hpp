#ifndef slic3r_GUI_AxisCtrlButton_hpp_
#define slic3r_GUI_AxisCtrlButton_hpp_

#include <wx/stattext.h>
#include <wx/vlbox.h>
#include <wx/combo.h>
#include "../wxExtensions.hpp"
#include "StateHandler.hpp"
#include "../AgentRegions.hpp"

// The dial's rings and which of its nine parts a point is in. No window in here: the unit tests run it as it is.
namespace AxisDial {

struct Rings
{
    double outer, inner, blank, home; // radii, the largest first
    double gap;                       // half the width of the two diagonal gaps
};

constexpr int PARTS = 9;     // 0-3 the outer ring (up, left, down, right), 4-7 the inner one, 8 home
constexpr int NONE  = 9;     // outside the dial, or in a gap
constexpr int KEEP  = -1;    // the thin ring around home: the part stays the one it was

int         part_at(const Rings& rings, double x, double y); // from the dial's centre, y down
wxPoint     part_centre(const Rings& rings, int part);       // from the dial's centre
const char* part_name(int part);                             // "Y +10", "X -1", "home"

} // namespace AxisDial

class AxisCtrlButton : public wxWindow, public Slic3r::GUI::HasAgentRegions
{
    wxSize minSize;
    double stretch;
    double r_outer;
    double r_inner;
    double r_home;
    double r_blank;
    double gap;
	wxPoint center;

    StateHandler    state_handler;
    StateColor      text_color;
    StateColor      border_color;
    StateColor      background_color;
	StateColor      inner_background_color;

    ScalableBitmap m_icon;

	bool pressedDown = false;

    unsigned char last_pos;
    unsigned char current_pos;
    enum CurrentPos {
        OUTER_UP = 0,
        OUTER_LEFT = 1,
        OUTER_DOWN = 2,
        OUTER_RIGHT = 3,
        INNER_UP = 4,
        INNER_LEFT = 5,
        INNER_DOWN = 6,
        INNER_RIGHT = 7,
        INNER_HOME = 8,
        UNDEFINED = 9
    };

public:
    AxisCtrlButton(wxWindow *parent, ScalableBitmap &icon, long style = 0);

    void SetMinSize(const wxSize& size) override;

    void SetTextColor(StateColor const& color);

    void SetBorderColor(StateColor const& color);

    void SetBackgroundColor(StateColor const& color);

    void SetInnerBackgroundColor(StateColor const& color);

    void SetBitmap(ScalableBitmap &bmp);

    void Rescale();

    // The nine parts of the dial, for the automation.
    std::vector<Slic3r::GUI::AgentRegion> agent_regions() const override;

private:
    void updateParams();

    void paintEvent(wxPaintEvent& evt);

    void render(wxDC& dc);

    void mouseDown(wxMouseEvent& event);
    void mouseReleased(wxMouseEvent& event);
    void mouseMoving(wxMouseEvent& event);

    void sendButtonEvent();

    DECLARE_EVENT_TABLE()
};
#endif // !slic3r_GUI_Button_hpp_
