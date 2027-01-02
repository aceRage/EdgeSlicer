#ifndef slic3r_GUI_ExtruderSyncDialog_hpp_
#define slic3r_GUI_ExtruderSyncDialog_hpp_

#include <utility>
#include <vector>

#include <wx/string.h>

#include "ExtruderSync.hpp"
#include "GUI_Utils.hpp"

class CheckBox;
class wxScrolledWindow;

namespace Slic3r {

class DynamicPrintConfig;

namespace GUI {

// Asks which of an extruder's settings to copy to which other extruders. One row per setting, one column per extruder.
// wxID_YES: copy copies().
class ExtruderSyncDialog : public DPIDialog
{
public:
    // `names`: the extruders' names. `labels`: per row of the plan, the section and the setting as the page names them.
    ExtruderSyncDialog(wxWindow *parent, const DynamicPrintConfig &config, const ExtruderSyncPlan &plan, size_t source_extruder,
                       const std::vector<wxString> &names, const std::vector<std::pair<wxString, wxString>> &labels);

    std::vector<ExtruderSyncCopy> copies() const;
    // Why some differing values are not offered (ExtruderSyncPlan::withheld).
    static wxString               withheld_note();

protected:
    void on_dpi_changed(const wxRect &suggested_rect) override;

private:
    struct Cell
    {
        ::CheckBox      *check{ nullptr };
        ExtruderSyncCopy copy;
        size_t           extruder{ 0 };
        bool             modified{ false };
    };
    // A box that ticks all shown cells of one extruder, or (all_extruders) of every extruder.
    struct AllBox
    {
        ::CheckBox *check{ nullptr };
        size_t      extruder{ 0 };
        bool        all_extruders{ false };
    };
    ::CheckBox *add_all_box(wxWindow *parent, size_t extruder, bool all_extruders);
    void        update_all_boxes();
    void        show_modified_only(bool modified_only);

    wxScrolledWindow       *m_list{ nullptr };
    std::vector<Cell>       m_cells;
    std::vector<AllBox>     m_all_boxes;
    std::vector<wxWindow *> m_unmodified; // what "Only show modified values" hides
};

} // namespace GUI
} // namespace Slic3r

#endif
