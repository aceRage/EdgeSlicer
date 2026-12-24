#ifndef slic3r_GUI_FlowTableField_hpp_
#define slic3r_GUI_FlowTableField_hpp_

#include "Field.hpp"
#include "libslic3r/AdaptiveFlowTable.hpp"

#include <array>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class Label;
class TextInput;
class Button;
class ScalableButton;

namespace Slic3r { namespace GUI {

// Edge, GUIType::flow_table (filament_adaptive_flow_table): rows of layer height, max flow and the speed that flow gives
// for one line width. Typing the flow or the speed fills in the other. The value is the table's text
// (AdaptiveFlowTable); without a table of its own the preset's formula, or its one flow limit, is shown, and nothing is
// stored until the user changes a row. Values that cannot be a row are put back, without a message.
class FlowTableField : public Field
{
    using Field::Field;

public:
    // What the rows are read against; the filament tab keeps it up to date (set_context).
    struct Context
    {
        AdaptiveFlowTable fallback;         // the rows shown without a table
        double            line_width = 0.;  // mm, of the speed column
        double            flow_ratio = 1.;  // the filament's
    };

    FlowTableField(const ConfigOptionDef& opt, const t_config_option_key& id) : Field(opt, id) {}
    FlowTableField(wxWindow* parent, const ConfigOptionDef& opt, const t_config_option_key& id) : Field(parent, opt, id) {}
    ~FlowTableField() {}

    void        BUILD() override;
    void        set_value(const boost::any& value, bool change_event = false) override;
    boost::any& get_value() override;
    void        enable() override;
    void        disable() override;
    void        msw_rescale() override;
    void        sys_color_changed() override;
    wxWindow*   getWindow() override { return window; }

    void        set_context(const Context& context);
    // "From a test": opens the max flowrate result, which writes the row into the preset itself.
    std::function<void()> on_from_test;

private:
    enum Column { ColHeight, ColFlow, ColSpeed, ColCount };
    struct RowControls
    {
        std::array<::TextInput*, ColCount> cells{};
        ScalableButton*                    remove{ nullptr };
    };

    const AdaptiveFlowTable& shown() const { return m_table.empty() ? m_context.fallback : m_table; }
    wxString cell_text(size_t row, int column) const;
    void     rebuild();
    void     refresh();                       // the texts, and the rows when their number changed
    void     apply_enabled();
    void     commit(size_t row, int column);  // the text of a cell, on Enter or when it loses the focus
    void     store(AdaptiveFlowTable table);  // an edit by the user
    void     add_row();
    void     remove_row(size_t row);
    void     relayout();
    // Runs after the current event, which may come from a control the call destroys.
    void     later(std::function<void()> call);

    wxWindow*                window{ nullptr };
    wxBoxSizer*              m_sizer{ nullptr };
    ::Label*                 m_speed_header{ nullptr };
    ::Button*                m_add{ nullptr };
    ::Button*                m_from_test{ nullptr };
    std::vector<RowControls> m_rows;
    std::string              m_text;           // the option's text as it is in the preset, malformed or not
    AdaptiveFlowTable        m_table;          // m_text read
    Context                  m_context;
    bool                     m_enabled{ true };
    bool                     m_built{ false };
    // The window outlives the field for a moment when the page is cleared; what is still queued then must not run.
    std::shared_ptr<bool>    m_alive{ std::make_shared<bool>(true) };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_FlowTableField_hpp_
