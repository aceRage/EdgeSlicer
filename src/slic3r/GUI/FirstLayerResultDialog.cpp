#include "FirstLayerResultDialog.hpp"

#include "CalibPresetSave.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/RadioGroup.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <wx/datetime.h>
#include <wx/sizer.h>

#include <algorithm>
#include <cmath>
#include <functional>

namespace Slic3r { namespace GUI {

namespace {

PresetCollection& collection(Preset::Type type)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    return type == Preset::TYPE_FILAMENT ? bundle.filaments : type == Preset::TYPE_PRINT ? bundle.prints : bundle.printers;
}

bool stock(const Preset& preset) { return preset.is_system || preset.is_external; }

const char* value_key(Preset::Type type)
{
    return type == Preset::TYPE_FILAMENT ? "filament_z_offset" : type == Preset::TYPE_PRINTER ? "z_offset" : "bottom_solid_infill_flow_ratio";
}

double stored_value(const DynamicPrintConfig& config, Preset::Type type)
{
    if (type == Preset::TYPE_FILAMENT) {
        const auto* values = config.option<ConfigOptionFloats>(value_key(type));
        return values == nullptr || values->values.empty() ? 0. : values->values.front();
    }
    const auto* value = config.option<ConfigOptionFloat>(value_key(type));
    return value != nullptr ? value->value : type == Preset::TYPE_PRINT ? 1. : 0.;
}

void store_value(DynamicPrintConfig& config, Preset::Type type, double value)
{
    if (type == Preset::TYPE_FILAMENT) {
        auto* values = config.option<ConfigOptionFloats>(value_key(type), true);
        values->values.assign(std::max<size_t>(1, values->values.size()), value);
    } else
        config.set_key_value(value_key(type), new ConfigOptionFloat(value));
}

// At least two decimals: "0.00", "-0.02", "0.035".
wxString number(double value)
{
    const bool fine = std::abs(value * 100. - std::round(value * 100.)) > 1e-4;
    return wxString::FromCDouble(value, fine ? 3 : 2);
}

std::string name_for(const Preset& preset) { return calibrated_preset_name(preset, "- first layer"); }

} // namespace

bool FirstLayerResultDialog::Change::needed() const { return preset != nullptr && picked && std::abs(next - now) > 1e-6; }

FirstLayerResultDialog::FirstLayerResultDialog(wxWindow* parent)
    : DPIDialog(parent, wxID_ANY, _L("Save first layer result"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_records(load_first_layer_test_records(first_layer_test_records_file()))
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    const int gap = FromDIP(8), wide = FromDIP(420), narrow = FromDIP(110), side = FromDIP(15);

    auto* top  = new wxBoxSizer(wxVERTICAL);
    auto* grid = new wxFlexGridSizer(2, gap, FromDIP(12));
    grid->Add(new ::Label(this, _L("Test")), 0, wxALIGN_CENTER_VERTICAL);
    m_test_box = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(wide, -1), 0, nullptr, wxCB_READONLY);
    m_test_box->SetName(_L("Test"));
    for (const FirstLayerTestRecord& r : m_records)
        m_test_box->Append(wxDateTime(time_t(r.time)).Format("%d %b %H:%M") + ", " + from_u8(r.filament_preset) + ", " + from_u8(r.printer_preset));
    grid->Add(m_test_box, 0, wxALIGN_CENTER_VERTICAL);

    grid->Add(new ::Label(this, _L("Best square")), 0, wxALIGN_CENTER_VERTICAL);
    auto* square = new wxBoxSizer(wxHORIZONTAL);
    auto  pick   = [this, square, narrow, gap](const wxString& label) {
        square->Add(new ::Label(this, label), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(5));
        auto* box = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(narrow, -1), 0, nullptr, wxCB_READONLY);
        box->SetName(_L("Best square") + " " + label);
        square->Add(box, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2 * gap);
        return box;
    };
    m_z_box    = pick(_L("Z offset"));
    m_flow_box = pick(_L("Flow"));
    grid->Add(square, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(grid, 0, wxALL, side);

    auto* guide = new ::Label(this, Label::Body_13,
                              _L("Pick the row first: the lowest one whose lines are closed, with no gaps you can see through and no rough or "
                                 "ploughed surface. In that row pick the flow that is flat, without ridges or grooves. If two squares look alike, "
                                 "peel them and take the higher, lower-flow one that still held well."));
    guide->Wrap(FromDIP(540));
    top->Add(guide, 0, wxLEFT | wxRIGHT | wxBOTTOM, side);

    auto value_rows = [this, top, side, gap](Value& value, const wxString& label, wxWindow* extra) {
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        value.box = new ::CheckBox(this);
        value.box->SetName(label);
        row->Add(value.box, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        row->Add(new ::Label(this, label), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 2 * gap);
        if (extra != nullptr)
            row->Add(extra, 0, wxALIGN_CENTER_VERTICAL);
        top->Add(row, 0, wxLEFT | wxRIGHT, side);
        const int indent = side + FromDIP(26);
        value.text       = new ::Label(this, Label::Body_13, wxEmptyString);
        top->AddSpacer(FromDIP(4));
        top->Add(value.text, 0, wxLEFT, indent);
        top->AddSpacer(FromDIP(4));
        value.name_row = new wxBoxSizer(wxHORIZONTAL);
        value.name_row->Add(new ::Label(this, _L("Stock preset, save as")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
        value.name = new ::TextInput(this, wxEmptyString, "", "", wxDefaultPosition, wxSize(FromDIP(340), -1), wxTE_PROCESS_ENTER);
        value.name->SetName(label + ", " + _L("Stock preset, save as"));
        value.name_row->Add(value.name, 0, wxALIGN_CENTER_VERTICAL);
        top->Add(value.name_row, 0, wxLEFT | wxRIGHT, indent);
        top->AddSpacer(2 * gap);
    };
    m_z_target = new ::RadioGroup(this, { _L("Filament"), _L("Printer") }, wxHORIZONTAL);
    m_z_target->SetName(_L("Save the Z offset to"));
    m_z_target->SetToolTip(_L("Filament: only prints with this filament change. Printer: every print on this printer changes."));
    value_rows(m_z, _L("Z offset"), m_z_target);
    value_rows(m_flow, _L("Bottom surface flow ratio"), nullptr);

    m_note = new ::Label(this, Label::Head_14, wxEmptyString);
    top->Add(m_note, 0, wxLEFT | wxRIGHT, side);

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    auto  button  = [this, buttons](const wxString& label, ButtonStyle style, std::function<void()> action) {
        auto* b = new ::Button(this, label);
        b->SetStyle(style, ButtonType::Choice);
        b->Bind(wxEVT_BUTTON, [action = std::move(action)](wxCommandEvent&) { action(); });
        buttons->Add(b, 0, wxLEFT, FromDIP(10));
        return b;
    };
    buttons->AddStretchSpacer();
    m_undo_button = button(_L("Undo"), ButtonStyle::Regular, [this]() { undo(); });
    m_save        = button(_L("Save"), ButtonStyle::Confirm, [this]() { save(); });
    m_close       = button(_L("Close"), ButtonStyle::Regular, [this]() { EndModal(wxID_CANCEL); });
    top->Add(buttons, 0, wxEXPAND | wxALL, side);
    SetSizer(top);

    m_test_box->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
        e.Skip();
        select_test();
    });
    for (::ComboBox* box : { m_z_box, m_flow_box })
        box->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            e.Skip();
            square_changed();
        });
    m_z_target->Bind(wxEVT_COMMAND_RADIOBOX_SELECTED, [this](wxCommandEvent& e) {
        e.Skip();
        square_changed();
    });
    for (Value* value : { &m_z, &m_flow }) {
        value->box->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
            e.Skip();
            m_saved.clear();
            update();
        });
        value->name->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { save(); });
    }
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
        if (e.GetKeyCode() == WXK_ESCAPE)
            EndModal(wxID_CANCEL);
        else
            e.Skip();
    });

    m_test_box->SetSelection(0);
    wxGetApp().UpdateDlgDarkUI(this);
    select_test();
    CenterOnParent();
}

void FirstLayerResultDialog::show(wxWindow* parent)
{
    if (load_first_layer_test_records(first_layer_test_records_file()).empty()) {
        MessageDialog(parent, _L("There is no first layer test to save yet. Start one with Calibration > First layer > Start test and print it first."),
                      _L("Save first layer result"), wxICON_INFORMATION | wxOK)
            .ShowModal();
        return;
    }
    FirstLayerResultDialog(parent).ShowModal();
}

void FirstLayerResultDialog::on_dpi_changed(const wxRect&)
{
    for (::ComboBox* box : { m_test_box, m_z_box, m_flow_box })
        box->Rescale();
    for (Value* value : { &m_z, &m_flow }) {
        value->box->Rescale();
        value->name->Rescale();
    }
    for (::Button* b : { m_undo_button, m_save, m_close })
        b->Rescale();
    Fit();
    Refresh();
}

const FirstLayerTestRecord* FirstLayerResultDialog::record() const
{
    const int i = m_test_box->GetSelection();
    return i >= 0 && size_t(i) < m_records.size() ? &m_records[size_t(i)] : nullptr;
}

Preset::Type FirstLayerResultDialog::z_type() const
{
    return m_z_target->IsShown() && m_z_target->GetSelection() == 1 ? Preset::TYPE_PRINTER : Preset::TYPE_FILAMENT;
}

const Preset* FirstLayerResultDialog::target(Preset::Type type) const
{
    const FirstLayerTestRecord* test = record();
    if (test == nullptr)
        return nullptr;
    const std::string& name = type == Preset::TYPE_FILAMENT ? test->filament_preset :
                              type == Preset::TYPE_PRINT    ? test->process_preset :
                                                              test->printer_preset;
    PresetCollection&  presets = collection(type);
    const Preset*      preset  = presets.find_preset(name, false, true);
    if (preset == nullptr || !stock(*preset))
        return preset;
    // A stock preset's first result made a preset of its own. The next ones belong in it too.
    const auto    saved_as = m_saved_as.find({ type, name });
    const Preset* own      = presets.find_preset(saved_as != m_saved_as.end() ? saved_as->second : name_for(*preset), false, true);
    return own != nullptr && !stock(*own) && own->inherits() == name ? own : preset;
}

FirstLayerResultDialog::Change FirstLayerResultDialog::z_change(Preset::Type type) const
{
    Change                      change;
    const FirstLayerTestRecord* test = record();
    const int                   row  = m_z_box->GetSelection();
    change.preset                    = target(type);
    if (test == nullptr || change.preset == nullptr)
        return change;
    change.base   = type == Preset::TYPE_PRINTER ? test->setup.z_offset : test->setup.filament_z_offset;
    change.now    = stored_value(change.preset->config, type);
    change.picked = row >= 0 && size_t(row) < test->z_offsets.size();
    change.next   = change.picked ? first_layer_test_saved_z(change.base, test->z_offsets[size_t(row)]) : change.now;
    return change;
}

FirstLayerResultDialog::Change FirstLayerResultDialog::flow_change() const
{
    Change                      change;
    const FirstLayerTestRecord* test   = record();
    const int                   column = m_flow_box->GetSelection();
    change.preset                      = target(Preset::TYPE_PRINT);
    if (test == nullptr || change.preset == nullptr)
        return change;
    change.base   = test->setup.flow;
    change.now    = stored_value(change.preset->config, Preset::TYPE_PRINT);
    change.picked = column >= 0 && size_t(column) < test->flows.size();
    change.next   = change.picked ? test->flows[size_t(column)] : change.now;
    return change;
}

void FirstLayerResultDialog::select_test()
{
    m_z_box->Clear();
    m_flow_box->Clear();
    if (const FirstLayerTestRecord* test = record()) {
        for (const double dz : test->z_offsets)
            m_z_box->Append((dz > 0. ? "+" : "") + number(dz));
        for (const double flow : test->flows)
            m_flow_box->Append(number(flow));
        // A printer Z offset is one value for all its nozzles, which one filament's test does not settle.
        const Preset* printer = target(Preset::TYPE_PRINTER);
        const auto*   nozzles = printer != nullptr ? printer->config.option<ConfigOptionFloats>("nozzle_diameter") : nullptr;
        m_z_target->Show(nozzles != nullptr && nozzles->values.size() == 1);
    }
    // Nothing is picked until the user has looked at the print. Clear() keeps the text shown.
    m_z_box->SetLabel(wxEmptyString);
    m_flow_box->SetLabel(wxEmptyString);
    square_changed();
}

void FirstLayerResultDialog::square_changed()
{
    m_saved.clear();
    m_undo.clear();
    m_z.box->SetValue(z_change(z_type()).needed());
    m_flow.box->SetValue(flow_change().needed());
    update();
}

void FirstLayerResultDialog::show_value(Value& value, const Change& change)
{
    const FirstLayerTestRecord* test = record();
    wxString                    text;
    if (change.preset == nullptr) {
        if (test != nullptr)
            text = format_wxstr(_L("%1% is not there any more."), from_u8(&value == &m_flow                 ? test->process_preset :
                                                                          z_type() == Preset::TYPE_PRINTER ? test->printer_preset :
                                                                                                             test->filament_preset));
    } else {
        const wxString name = from_u8(change.preset->name);
        if (!change.picked)
            text = name + ": " + number(change.now);
        else if (!change.needed())
            text = format_wxstr(_L("%1%: %2%, no change"), name, number(change.now));
        else {
            const wxString step = number(change.base) + from_u8(u8" \u2192 ") + number(change.next);
            if (std::abs(change.next - change.base) < 1e-6)
                text = name + ": " + number(change.now) + from_u8(u8" \u2192 ") + number(change.next); // back to what the test started from
            else if (std::abs(change.now - change.base) > 1e-6)
                text = format_wxstr(_L("%1%: %2% (it is %3% now)"), name, step, number(change.now));
            else
                text = name + ": " + step;
            if (&value == &m_z) {
                // The printer's and the filament's offsets add up, so a result saved to both would count twice.
                const Change other = z_change(z_type() == Preset::TYPE_PRINTER ? Preset::TYPE_FILAMENT : Preset::TYPE_PRINTER);
                if (other.preset != nullptr && std::abs(other.now - other.base) > 1e-6)
                    text += "\n" + format_wxstr(_L("Careful: %1% also changed since this test, from %2% to %3%. The two Z offsets add up."),
                                                from_u8(other.preset->name), number(other.base), number(other.now));
            }
        }
    }
    value.text->SetLabel(text);
    value.text->Wrap(FromDIP(500));
    value.box->Enable(change.needed());
    if (!change.needed())
        value.box->SetValue(false);
    const bool ask_name = change.needed() && value.box->GetValue() && stock(*change.preset);
    if (ask_name && value.named_for != change.preset->name) {
        value.named_for = change.preset->name;
        value.name->GetTextCtrl()->ChangeValue(from_u8(name_for(*change.preset)));
    }
    value.name_row->ShowItems(ask_name);
}

void FirstLayerResultDialog::update()
{
    const Change z = z_change(z_type()), flow = flow_change();
    show_value(m_z, z);
    show_value(m_flow, flow);
    wxString note;
    if (!m_saved.empty())
        for (const std::string& name : m_saved)
            note += (note.empty() ? wxString() : wxString("\n")) + format_wxstr(_L("Saved to %1%"), from_u8(name));
    else if (z.picked && flow.picked && !z.needed() && !flow.needed())
        note = _L("Your presets already print like this square.");
    m_note->SetLabel(note);
    m_note->Wrap(FromDIP(540));
    m_note->Show(!note.empty());
    m_save->Enable(m_z.box->GetValue() || m_flow.box->GetValue());
    m_undo_button->Show(!m_undo.empty());
    Layout();
    Fit();
}

bool FirstLayerResultDialog::save_value(Value& value, const Change& change, Preset::Type type)
{
    const double      next  = change.next;
    const auto        store = [type, next](DynamicPrintConfig& config) { store_value(config, type, next); };
    const std::string name  = change.preset->name;
    if (stock(*change.preset)) {
        const std::string new_name = into_u8(value.name->GetTextCtrl()->GetValue().Trim().Trim(false));
        if (!save_stock_preset_as(this, _L("Save first layer result"), type, name, new_name, store))
            return false;
        m_saved_as[{ type, name }] = new_name;
        m_saved.push_back(new_name);
        return true;
    }
    Undo undo { type, name, {} };
    if (!collection(type).update_user_preset(name, [&undo, &store](DynamicPrintConfig& config) {
            undo.before.push_back(config);
            store(config);
        })) {
        MessageDialog(this, format_wxstr(_L("%1% could not be saved."), from_u8(name)), _L("Save first layer result"), wxICON_WARNING | wxOK).ShowModal();
        return false;
    }
    refresh_saved_presets(type, false);
    m_undo.push_back(std::move(undo));
    m_saved.push_back(name);
    return true;
}

void FirstLayerResultDialog::save()
{
    const Change z = z_change(z_type());
    if (!m_save->IsEnabled())
        return;
    const bool with_flow = m_flow.box->GetValue();
    m_saved.clear();
    m_undo.clear();
    if (m_z.box->GetValue() && z.needed() && !save_value(m_z, z, z_type())) {
        update();
        return;
    }
    // Looked up only now: saving the first preset can move the others in memory.
    if (const Change flow = flow_change(); with_flow && flow.needed())
        save_value(m_flow, flow, Preset::TYPE_PRINT);
    update();
    if (!m_save->IsEnabled())
        m_close->SetFocus();
}

void FirstLayerResultDialog::undo()
{
    for (const Undo& undo : m_undo) {
        size_t i = 0;
        collection(undo.type).update_user_preset(undo.preset, [&undo, &i](DynamicPrintConfig& config) {
            if (i < undo.before.size())
                config = undo.before[i++];
        });
        refresh_saved_presets(undo.type, false);
    }
    square_changed();
}

}} // namespace Slic3r::GUI
