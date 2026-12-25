#include "FlowTableField.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "OG_CustomCtrl.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include "wxExtensions.hpp"

#include <wx/panel.h>
#include <wx/scrolwin.h>
#include <wx/sizer.h>

#include <algorithm>
#include <cmath>

namespace Slic3r { namespace GUI {

namespace {

// At most `precision` decimals, without trailing zeros, with a point.
wxString short_number(double value, int precision)
{
    std::string text = float_to_string_decimal_point(value, precision);
    if (text.find('.') != std::string::npos) {
        text.erase(text.find_last_not_of('0') + 1);
        if (text.back() == '.')
            text.pop_back();
    }
    return from_u8(text);
}

// What the user typed, with a point or a comma. False unless it is a number.
bool read_typed_number(const wxString& typed, double& value)
{
    std::string text = into_u8(typed);
    text.erase(std::remove(text.begin(), text.end(), ' '), text.end());
    std::replace(text.begin(), text.end(), ',', '.');
    size_t used = 0;
    value       = string_to_double_decimal_point(text, &used);
    return !text.empty() && used == text.size() && std::isfinite(value);
}

} // namespace

void FlowTableField::BUILD()
{
    window = new wxPanel(m_parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE);
    window->SetBackgroundColour(m_parent->GetBackgroundColour());
    m_sizer = new wxBoxSizer(wxVERTICAL);
    window->SetSizer(m_sizer);
    if (const auto* def = m_opt.get_default_value<ConfigOptionStrings>(); def != nullptr && !def->values.empty())
        m_text = def->values.front();
    m_table = AdaptiveFlowTable::parse(m_text);
    m_value = m_text;
    rebuild();
    m_built = true;
}

void FlowTableField::later(std::function<void()> call)
{
    window->CallAfter([call = std::move(call), alive = std::weak_ptr<bool>(m_alive)]() {
        if (!alive.expired())
            call();
    });
}

wxString FlowTableField::cell_text(size_t row, int column) const
{
    const AdaptiveFlowTable& table = shown();
    if (row >= table.rows.size())
        return {};
    const AdaptiveFlowTable::Row& r = table.rows[row];
    switch (column) {
    case ColHeight: return short_number(r.layer_height, 3);
    case ColFlow: return short_number(r.max_flow, 2);
    default: {
        const double area = extrusion_line_area(m_context.line_width, r.layer_height) * m_context.flow_ratio;
        return area > 0. ? short_number(r.max_flow / area, 1) : wxString();
    }
    }
}

void FlowTableField::rebuild()
{
    if (window == nullptr)
        return;
    window->Freeze();
    m_sizer->Clear(true);
    m_rows.clear();

    const int em   = m_em_unit;
    const int gap  = em / 2;
    auto*     grid = new wxFlexGridSizer(ColCount + 1, gap / 2, gap);
    auto      header = [this, grid](const wxString& text) {
        auto* label = new ::Label(window, Label::Body_12, text);
        label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
        grid->Add(label, 0, wxALIGN_CENTER_VERTICAL);
        return label;
    };
    header(_L("Layer height"));
    header(_L("Max flow"));
    m_speed_header = header(wxEmptyString);
    grid->AddSpacer(0);

    const std::array<wxString, ColCount> units{ _L("mm"), from_u8(u8"mm³/s"), _L("mm/s") };
    const std::array<int, ColCount>      widths{ 8, 10, 10 };
    const std::array<wxString, ColCount> names{ _L("Layer height"), _L("Max flow"), _L("Speed") }; // for screen readers and MCP
    const size_t                         count = shown().rows.size();
    for (size_t row = 0; row < count; ++row) {
        RowControls controls;
        for (int column = 0; column < ColCount; ++column) {
            auto* cell = new ::TextInput(window, wxEmptyString, units[size_t(column)], "", wxDefaultPosition,
                                         wxSize(widths[size_t(column)] * em, -1), wxTE_PROCESS_ENTER);
            cell->SetToolTip(_L(m_opt.tooltip));
            cell->SetName(names[size_t(column)]);
            cell->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this, row, column](wxCommandEvent&) { commit(row, column); });
            cell->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, row, column, alive = std::weak_ptr<bool>(m_alive)](wxFocusEvent& e) {
                e.Skip();
                if (!alive.expired())
                    later([this, row, column]() { commit(row, column); });
            });
            controls.cells[size_t(column)] = cell;
            grid->Add(cell, 0, wxALIGN_CENTER_VERTICAL);
        }
        controls.remove = new ScalableButton(window, wxID_ANY, "cross", wxEmptyString, wxDefaultSize, wxDefaultPosition,
                                             wxBU_EXACTFIT | wxNO_BORDER, true, 16);
        controls.remove->SetToolTip(_L("Remove this row"));
        controls.remove->Bind(wxEVT_BUTTON, [this, row](wxCommandEvent&) { remove_row(row); });
        grid->Add(controls.remove, 0, wxALIGN_CENTER_VERTICAL);
        m_rows.push_back(controls);
    }
    m_sizer->Add(grid, 0);

    m_add = new ::Button(window, _L("Add row"));
    m_add->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
    m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { add_row(); });
    m_from_test = new ::Button(window, _L("From a test") + dots);
    m_from_test->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
    m_from_test->SetToolTip(_L("Adds the result of a Calibration > Max flowrate print, for the layer height it was printed with."));
    m_from_test->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        // The dialog changes the preset, which rebuilds these rows.
        later([this]() {
            // Saving can rebuild the whole page, and this field with it.
            const std::weak_ptr<bool> alive = m_alive;
            if (const auto open = on_from_test)
                open();
            // The page scrolls to whatever has the focus, and a rebuilt button lost it.
            if (!alive.expired() && m_from_test != nullptr)
                m_from_test->SetFocus();
        });
    });
    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    buttons->Add(m_add, 0);
    buttons->Add(m_from_test, 0, wxLEFT, gap);
    m_sizer->Add(buttons, 0, wxTOP, gap);

    wxGetApp().UpdateDarkUIWin(window);
    refresh();
    window->Thaw();
    relayout();
}

void FlowTableField::refresh()
{
    if (window == nullptr)
        return;
    if (m_rows.size() != shown().rows.size()) {
        rebuild();
        return;
    }
    const wxString header = m_context.line_width > 0. ?
                                format_wxstr(_L("Speed at %1% mm line"), short_number(m_context.line_width, 2)) :
                                _L("Speed");
    if (m_speed_header->GetLabel() != header) {
        m_speed_header->SetLabel(header);
        relayout();
    }
    for (size_t row = 0; row < m_rows.size(); ++row)
        for (int column = 0; column < ColCount; ++column) {
            wxTextCtrl*    ctrl = m_rows[row].cells[size_t(column)]->GetTextCtrl();
            const wxString text = cell_text(row, column);
            if (ctrl->GetValue() != text)
                ctrl->ChangeValue(text);
        }
    apply_enabled();
}

void FlowTableField::apply_enabled()
{
    for (RowControls& row : m_rows) {
        for (::TextInput* cell : row.cells)
            if (cell->IsThisEnabled() != m_enabled)
                cell->Enable(m_enabled);
        // The one row shown without a table is the flow limit itself: there is nothing to remove.
        row.remove->Enable(m_enabled && (m_rows.size() > 1 || !m_table.empty()));
    }
    for (::Button* button : { m_add, m_from_test })
        if (button != nullptr)
            button->Enable(m_enabled);
}

void FlowTableField::relayout()
{
    window->SetMinSize(m_sizer->CalcMin());
    window->SetSize(window->GetMinSize());
    window->Layout();
    if (!m_built)
        return; // the group's lines are not all there yet
    if (auto* ctrl = dynamic_cast<OG_CustomCtrl*>(window->GetParent())) {
        ctrl->refit_lines();
        for (wxWindow* parent = ctrl->GetParent(); parent != nullptr; parent = parent->GetParent())
            if (auto* scrolled = dynamic_cast<wxScrolledWindow*>(parent)) {
                scrolled->FitInside();
                break;
            }
    }
}

void FlowTableField::commit(size_t row, int column)
{
    if (row >= m_rows.size() || row >= shown().rows.size())
        return;
    const wxString typed = m_rows[row].cells[size_t(column)]->GetTextCtrl()->GetValue();
    if (typed == cell_text(row, column))
        return;

    double                       value = 0.;
    AdaptiveFlowTable            table = shown();
    const AdaptiveFlowTable::Row old   = table.rows[row];
    bool                         ok    = read_typed_number(typed, value);
    if (ok && column == ColHeight) {
        table.rows.erase(table.rows.begin() + row);
        ok = table.find(value) < 0 && table.set_row(value, old.max_flow);
    } else if (ok) {
        const double flow = column == ColFlow ? value :
                                                value * extrusion_line_area(m_context.line_width, old.layer_height) * m_context.flow_ratio;
        ok = table.set_row(old.layer_height, flow);
    }
    if (ok && !(table.rows == shown().rows))
        store(std::move(table));
    else
        refresh(); // refused, or the same value written another way: the cell shows the row again
}

void FlowTableField::store(AdaptiveFlowTable table)
{
    m_table = std::move(table);
    m_text  = m_table.serialize();
    m_value = m_text;
    refresh();
    on_change_field();
}

void FlowTableField::add_row()
{
    if (!m_enabled || shown().rows.empty())
        return;
    // Above the highest row, a step like the last one, with that row's flow: the table still says the same.
    AdaptiveFlowTable table = shown();
    const size_t      count = table.rows.size();
    const double      last  = table.rows.back().layer_height;
    const double      step  = count > 1 ? std::max(0.01, last - table.rows[count - 2].layer_height) : 0.04;
    if (!table.set_row(last + step, table.rows.back().max_flow) || table.rows.size() == count)
        return;
    later([this, table]() {
        store(table);
        if (!m_rows.empty()) {
            wxTextCtrl* ctrl = m_rows.back().cells[ColHeight]->GetTextCtrl();
            ctrl->SetFocus();
            ctrl->SelectAll();
        }
    });
}

void FlowTableField::remove_row(size_t row)
{
    if (!m_enabled || row >= shown().rows.size() || (m_table.empty() && shown().rows.size() < 2))
        return;
    AdaptiveFlowTable table = shown();
    table.rows.erase(table.rows.begin() + row);
    later([this, table, row]() {
        store(table); // no rows left: no table, so the profile's values again
        if (!m_rows.empty())
            m_rows[std::min(row, m_rows.size() - 1)].remove->SetFocus();
    });
}

void FlowTableField::set_context(const Context& context)
{
    if (context.fallback.rows == m_context.fallback.rows && context.line_width == m_context.line_width &&
        context.flow_ratio == m_context.flow_ratio)
        return;
    m_context = context;
    refresh();
}

void FlowTableField::set_value(const boost::any& value, bool change_event)
{
    m_disable_change_event = !change_event;
    if (value.empty())
        m_text.clear();
    else if (value.type() == typeid(wxString))
        m_text = into_u8(boost::any_cast<wxString>(value));
    else if (value.type() == typeid(std::string))
        m_text = boost::any_cast<std::string>(value);
    m_table = AdaptiveFlowTable::parse(m_text);
    m_value = m_text;
    refresh();
    m_disable_change_event = false;
    if (change_event)
        on_change_field();
}

boost::any& FlowTableField::get_value()
{
    // std::string: change_opt_value casts an entry of a coStrings to it.
    m_value = m_text;
    return m_value;
}

void FlowTableField::enable()
{
    m_enabled = true;
    apply_enabled();
}

void FlowTableField::disable()
{
    m_enabled = false;
    apply_enabled();
}

void FlowTableField::msw_rescale()
{
    Field::msw_rescale();
    rebuild();
}

void FlowTableField::sys_color_changed()
{
    Field::sys_color_changed();
    window->SetBackgroundColour(m_parent->GetBackgroundColour());
    rebuild();
}

}} // namespace Slic3r::GUI
