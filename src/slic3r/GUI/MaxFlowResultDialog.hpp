#ifndef slic3r_GUI_MaxFlowResultDialog_hpp_
#define slic3r_GUI_MaxFlowResultDialog_hpp_

#include "GUI_Utils.hpp"
#include "libslic3r/MaxFlowTest.hpp"

#include <string>
#include <vector>

class Button;
class CheckBox;
class ComboBox;
class Label;
class TextInput;

namespace Slic3r {

class Preset;

namespace GUI {

// Edge: Calibration > Max flowrate > Save result, and "From a test" next to the table on the filament page. Turns the
// height where the printed wall starts to fail into a row of a filament's adaptive flow table. The tests come from the list
// in the data folder, so it works long after the print was started.
class MaxFlowResultDialog : public DPIDialog
{
public:
    // filament_preset: the one to save into, empty = the one the test was made with.
    MaxFlowResultDialog(wxWindow* parent, const std::string& filament_preset = {});
    // Tells the user to run a test first when there is none; otherwise shows the dialog.
    static void show(wxWindow* parent, const std::string& filament_preset = {});

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    const MaxFlowTestRecord* record() const;
    const Preset*            filament() const; // as stored, without unsaved edits
    MaxFlowResult            result() const;
    void                     select_test_filament();
    void                     update();
    void                     save();
    void                     undo();
    void                     refresh_presets(bool new_preset);

    std::vector<MaxFlowTestRecord> m_records;
    std::vector<std::string>       m_filaments; // rows of m_filament_box
    std::string                    m_wanted_filament;
    std::string                    m_saved_text;  // set once saved, until the next edit
    std::string                    m_undo_preset;
    std::vector<DynamicPrintConfig> m_undo;       // the copies update_user_preset() changed, in its order

    ::ComboBox*  m_test_box{ nullptr };
    ::ComboBox*  m_filament_box{ nullptr };
    ::TextInput* m_height{ nullptr };
    ::CheckBox*  m_good_to_top{ nullptr };
    ::TextInput* m_margin{ nullptr };
    ::Label*     m_result{ nullptr };
    ::Label*     m_note{ nullptr };
    wxBoxSizer*  m_max_row{ nullptr };
    ::CheckBox*  m_set_max{ nullptr };
    ::Label*     m_set_max_text{ nullptr };
    wxBoxSizer*  m_name_row{ nullptr };
    ::TextInput* m_name{ nullptr };
    ::Button*    m_save{ nullptr };
    ::Button*    m_undo_button{ nullptr };
    ::Button*    m_close{ nullptr };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_MaxFlowResultDialog_hpp_
