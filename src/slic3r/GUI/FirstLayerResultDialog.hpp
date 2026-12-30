#ifndef slic3r_GUI_FirstLayerResultDialog_hpp_
#define slic3r_GUI_FirstLayerResultDialog_hpp_

#include "GUI_Utils.hpp"
#include "libslic3r/FirstLayerTest.hpp"
#include "libslic3r/Preset.hpp"

#include <map>
#include <string>
#include <vector>

class Button;
class CheckBox;
class ComboBox;
class Label;
class RadioGroup;
class TextInput;

namespace Slic3r { namespace GUI {

// Edge: Calibration > First layer > Save result. Saves the Z offset and the flow of the best square of a printed test. The
// tests come from the list in the data folder, so it works long after the print was started, and the values are worked out
// from the presets as they were then.
class FirstLayerResultDialog : public DPIDialog
{
public:
    explicit FirstLayerResultDialog(wxWindow* parent);
    // Tells the user to run a test first when there is none; otherwise shows the dialog.
    static void show(wxWindow* parent);

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    // One of the two values of a square, and the preset it goes into.
    struct Value
    {
        ::CheckBox*  box{ nullptr };
        ::Label*     text{ nullptr };
        wxBoxSizer*  name_row{ nullptr };
        ::TextInput* name{ nullptr };
        std::string  named_for; // the stock preset `name` was filled in for
    };
    struct Change
    {
        const Preset* preset{ nullptr }; // as stored, without unsaved edits; null: deleted since
        double        base{ 0. }, now{ 0. }, next{ 0. };
        bool          picked{ false };

        bool needed() const;
    };
    struct Undo
    {
        Preset::Type                    type;
        std::string                     preset;
        std::vector<DynamicPrintConfig> before; // the copies update_user_preset() changed, in its order
    };

    const FirstLayerTestRecord* record() const;
    Preset::Type                z_type() const; // filament or printer
    const Preset*               target(Preset::Type type) const;
    Change                      z_change(Preset::Type type) const;
    Change                      flow_change() const;
    void                        select_test();
    void                        square_changed();
    void                        update();
    void                        show_value(Value& value, const Change& change);
    // False when nothing was saved; the user has been told.
    bool                        save_value(Value& value, const Change& change, Preset::Type type);
    void                        save();
    void                        undo();

    std::vector<FirstLayerTestRecord>                    m_records;
    std::map<std::pair<Preset::Type, std::string>, std::string> m_saved_as; // stock preset -> the one saved from it here
    std::vector<std::string>                             m_saved; // presets saved to, until the next edit
    std::vector<Undo>                                    m_undo;

    ::ComboBox*  m_test_box{ nullptr };
    ::ComboBox*  m_z_box{ nullptr };
    ::ComboBox*  m_flow_box{ nullptr };
    ::RadioGroup* m_z_target{ nullptr };
    Value        m_z, m_flow;
    ::Label*     m_note{ nullptr };
    ::Button*    m_save{ nullptr };
    ::Button*    m_undo_button{ nullptr };
    ::Button*    m_close{ nullptr };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_FirstLayerResultDialog_hpp_
