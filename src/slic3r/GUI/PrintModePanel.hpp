#ifndef slic3r_GUI_PrintModePanel_hpp_
#define slic3r_GUI_PrintModePanel_hpp_

// EdgeSlicer print modes (Sovol M1D: tool 0 the left nozzle, tools 1-6 the right nozzle's filament slots). The Prepare
// sidebar's "Print mode" row under the printer: Mirror / Copy / Single / Multi, the nozzle or slot the mode uses and a
// line saying which filament prints. It writes print_mode / print_mode_tool into the project config (like the plate
// type), so the mode saves with the 3MF and never touches the process preset. Shown only when the selected printer has
// print_mode_support; hidden (no space taken) for every other printer. libslic3r/PrintMode.hpp has the mode itself.

#include <string>
#include <vector>

#include <wx/panel.h>

class wxStaticText;
class wxBoxSizer;
class RadioGroup;
class ComboBox;

namespace Slic3r { namespace GUI {

class PrintModePanel : public wxPanel
{
public:
    explicit PrintModePanel(wxWindow *parent);

    // Follows the selected printer and the project config: shows or hides the row, selects the mode and tool and
    // writes the hint. Reads only; never changes the project. Returns true when the row's size may have changed
    // (shown, hidden, the tool picker or hint changed), so the caller lays the printer section out again.
    bool refresh();

    // The title stands above the modes where they do not fit beside each other, and the hint wraps.
    void fit_width(int width);
    int  min_width() const;

    void sys_color_changed();
    void msw_rescale();

private:
    void on_mode_selected(int index);
    void on_tool_selected(int index);
    // Writes the mode and tool into the project config and lets the plater follow (plate, slice, dirty state).
    void apply(int mode, int tool);
    void update_colours();

    wxStaticText    *m_title{ nullptr };
    wxBoxSizer      *m_mode_row{ nullptr };
    RadioGroup      *m_modes{ nullptr };
    wxPanel         *m_tool_row{ nullptr };
    wxStaticText    *m_tool_title{ nullptr };
    ComboBox        *m_tools{ nullptr };
    wxStaticText    *m_hint{ nullptr };
    wxString         m_hint_text; // before it is wrapped
    int              m_hint_wrap{ 0 };
    // The print_mode_tool value of each row of m_tools.
    std::vector<int> m_tool_values;
    // Set while refresh() selects the controls: their selection events must not write the project.
    bool             m_syncing{ false };
    // What the row showed last (visibility, mode, tool, nozzle and filament counts): refresh() lays out only on change.
    std::string      m_shown;
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_PrintModePanel_hpp_
