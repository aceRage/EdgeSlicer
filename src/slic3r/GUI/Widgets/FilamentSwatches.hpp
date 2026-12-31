#ifndef slic3r_GUI_FilamentSwatches_hpp_
#define slic3r_GUI_FilamentSwatches_hpp_

// The project's filament colours in one line, for the Prepare sidebar's folded Filaments section: the numbered swatches of the
// filament rows (several colours, gradients and glow included), and "+3" for those that do not fit.

#include <vector>

#include <wx/bitmap.h>
#include <wx/window.h>

#include "slic3r/GUI/AgentRegions.hpp"

namespace Slic3r { namespace GUI {

class FilamentSwatches : public wxWindow, public HasAgentRegions
{
public:
    explicit FilamentSwatches(wxWindow *parent);
    void set_swatches(std::vector<wxBitmap> swatches);
    // The width that shows them all.
    int  full_width() const;
    // For the automation: how many are drawn, of how many.
    std::vector<AgentRegion> agent_regions() const override;

protected:
    wxSize DoGetBestClientSize() const override;

private:
    int  shown_in(int width) const;
    void on_paint(wxPaintEvent &evt);

    std::vector<wxBitmap> m_swatches;
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_FilamentSwatches_hpp_
