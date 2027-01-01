#ifndef slic3r_GUI_StaticLine_hpp_
#define slic3r_GUI_StaticLine_hpp_

#include "../AgentRegions.hpp"
#include "../wxExtensions.hpp"
#include "wx/window.h"

#include <functional>
#include <vector>

class StaticLine : public wxWindow, public Slic3r::GUI::HasAgentRegions
{
public:
    StaticLine(wxWindow *parent, bool vertical = false, const wxString &label = {}, const wxString &icon = {});

public:
    void SetLabel(const wxString& label) override;

    void SetIcon(const wxString& icon);

    void SetLineColour(wxColour color);
    
    void Rescale();

    // A title that folds what is below it: an arrow comes before the icon, and a click on the arrow, the icon or the
    // text (not on the line) calls `on_click`. A title too long for its place is cut then.
    void SetFoldable(std::function<void()> on_click);
    // Folded, the arrow points right, the text is dimmer and `count`, unless 0, follows it in `count_colour`.
    void SetFolded(bool folded, int count = 0, const wxColour &count_colour = wxColour());

    std::vector<Slic3r::GUI::AgentRegion> agent_regions() const override;

private:
    wxColour       lineColor;
    bool vertical;
    ScalableBitmap icon;

    std::function<void()> on_fold_click; // set: the title can be folded
    ScalableBitmap        arrow_open;
    ScalableBitmap        arrow_folded;
    bool                  folded  = false;
    bool                  hovered = false;
    int                   count   = 0;
    wxColour              count_colour;

    // Where the parts of a title that folds are.
    struct FoldTitle
    {
        int      icon_x = 0, text_x = 0, count_x = 0;
        int      end    = 0; // of what takes the click
        wxString text;       // cut to fit
    };
    FoldTitle fold_title() const;
    void      hover(bool on);

private:
    void paintEvent(wxPaintEvent& evt);

    void messureSize();

    void render(wxDC &dc);

    DECLARE_EVENT_TABLE()
};

#endif // !slic3r_GUI_StaticLine_hpp_
