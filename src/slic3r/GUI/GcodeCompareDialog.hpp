#pragma once

// Side-by-side G-code compare for printer G-code sync (tests/design_printer_gcode_sync.md): two or
// three read-only Scintilla panes with the G-code editor's highlighting, changed lines marked
// (yours / system / conflict), scrolling together, next / previous change. Theme and DPI aware.

#include "GUI_Utils.hpp"

#include "libslic3r/PresetGcodeSync.hpp"

#include <string>
#include <vector>

class wxStyledTextCtrl;
class wxStaticText;

namespace Slic3r {
namespace GUI {

class GcodeCompareDialog : public DPIDialog
{
public:
    struct Pane
    {
        wxString                          header;
        std::string                       text;       // normalised (GcodeSync::normalise): line numbers match the ranges
        std::vector<GcodeSync::LineRange> highlights;
    };

    // `reference`: the pane next / previous change steps through.
    GcodeCompareDialog(wxWindow *parent, const wxString &title, std::vector<Pane> panes, size_t reference);

    // Yours | System.
    static void show_two_way(wxWindow *parent, const wxString &title, const std::string &yours, const std::string &system,
                             const wxString &yours_header, const wxString &system_header);
    // Yours | Result of the update (conflicts included) | System, from the merge base.
    static void show_three_way(wxWindow *parent, const wxString &title, const std::string &base, const std::string &yours,
                               const std::string &system);

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;
    void on_sys_color_changed() override;

private:
    void apply_theme();
    void sync_from(size_t pane);
    void go_to_change(int step);
    void update_change_label();

    std::vector<Pane>                             m_panes;
    std::vector<wxStyledTextCtrl *>               m_views;
    std::vector<std::vector<std::vector<size_t>>> m_maps; // [from][to] line maps
    std::vector<size_t>                           m_changes; // first lines of the reference pane's highlights
    size_t                                        m_reference   = 0;
    int                                           m_change      = -1;
    bool                                          m_syncing     = false;
    wxStaticText                                 *m_change_label = nullptr;
    std::vector<wxWindow *>                       m_swatches; // legend colour boxes, by Highlight - 1
};

} // namespace GUI
} // namespace Slic3r
