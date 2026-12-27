#include "MaxFlowResultDialog.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "SavePresetDialog.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/TextInput.hpp"
#include "format.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PresetFlowVariant.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include <wx/datetime.h>
#include <wx/sizer.h>

#include <algorithm>

#include <boost/algorithm/string/trim.hpp>

namespace Slic3r { namespace GUI {

namespace {

wxString number(double value, int precision)
{
    wxString text = wxString::FromCDouble(value, precision);
    if (text.Contains(".")) {
        while (text.EndsWith("0"))
            text.RemoveLast();
        if (text.EndsWith("."))
            text.RemoveLast();
    }
    return text;
}

bool read_number(const TextInput* field, double& value)
{
    wxString text = field->GetTextCtrl()->GetValue();
    text.Replace(",", ".");
    text.Trim().Trim(false);
    return !text.empty() && text.ToCDouble(&value);
}

wxString flow_text(double flow) { return number(flow, 1) + " " + from_u8(u8"mm³/s"); }

// "Generic PLA @U1" -> "Generic PLA Max Flow @U1": the same filament on another printer needs a preset of its own.
std::string calibrated_name(const Preset& stock)
{
    const size_t at = stock.name.find('@');
    if (at == std::string::npos || at == 0)
        return stock.name + " Max Flow";
    std::string filament = stock.name.substr(0, at);
    boost::trim(filament);
    return filament + " Max Flow " + stock.name.substr(at);
}

} // namespace

MaxFlowResultDialog::MaxFlowResultDialog(wxWindow* parent, const std::string& filament_preset)
    : DPIDialog(parent, wxID_ANY, _L("Save max flowrate result"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
    , m_records(load_max_flow_test_records(max_flow_test_records_file()))
    , m_wanted_filament(filament_preset)
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    const int gap = FromDIP(5), wide = FromDIP(330), narrow = FromDIP(120);

    auto* top  = new wxBoxSizer(wxVERTICAL);
    auto* grid = new wxFlexGridSizer(2, FromDIP(8), FromDIP(10));
    auto  row  = [this, grid](const wxString& label, wxWindow* control) {
        grid->Add(new ::Label(this, label), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(control, 0, wxALIGN_CENTER_VERTICAL);
        control->SetName(label);
    };

    m_test_box = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(wide, -1), 0, nullptr, wxCB_READONLY);
    for (const MaxFlowTestRecord& r : m_records)
        m_test_box->Append(format_wxstr("%1% mm, %2%%3%, %4%", number(r.test.layer_height, 3), wxDateTime(time_t(r.time)).Format("%d %b %H:%M"),
                                        r.flow_type == fvtHighFlow ? ", " + _L("High flow") : wxString(), from_u8(r.filament_preset)));
    row(_L("Test"), m_test_box);

    m_filament_box = new ::ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(wide, -1), 0, nullptr, wxCB_READONLY);
    for (const Preset& preset : wxGetApp().preset_bundle->filaments.get_presets())
        if (!preset.is_default && ((preset.is_visible && preset.is_compatible) || preset.name == m_wanted_filament ||
                                   std::any_of(m_records.begin(), m_records.end(),
                                               [&preset](const MaxFlowTestRecord& r) { return r.filament_preset == preset.name; }))) {
            m_filaments.push_back(preset.name);
            m_filament_box->Append(from_u8(preset.name));
        }
    row(_L("Save to filament"), m_filament_box);

    m_height = new ::TextInput(this, wxEmptyString, _L("mm"), "", wxDefaultPosition, wxSize(narrow, -1), wxTE_PROCESS_ENTER);
    m_height->SetToolTip(_L("Measure from the bed to where the wall first turns rough, thin or gappy."));
    row(_L("Height where the wall starts to fail"), m_height);

    m_good_to_top = new ::CheckBox(this);
    m_good_to_top->SetToolTip(_L("The very last line always thins out. That is how the wall ends, not a failure."));
    row(_L("The wall is good up to the top"), m_good_to_top);

    m_margin = new ::TextInput(this, number(MAX_FLOW_DEFAULT_MARGIN, 0), "%", "", wxDefaultPosition, wxSize(narrow, -1), wxTE_PROCESS_ENTER);
    m_margin->SetToolTip(_L("Saved below the flow where the wall fails. The first bad spot is easy to miss, and spools, temperature and "
                            "long prints vary."));
    row(_L("Safety margin"), m_margin);
    top->Add(grid, 0, wxALL, FromDIP(15));

    m_result = new ::Label(this, Label::Head_14, wxEmptyString);
    top->Add(m_result, 0, wxLEFT | wxRIGHT, FromDIP(15));
    m_note = new ::Label(this, Label::Body_13, wxEmptyString);
    top->Add(m_note, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(15));

    m_max_row = new wxBoxSizer(wxHORIZONTAL);
    m_set_max = new ::CheckBox(this);
    m_set_max->SetName(_L("Max volumetric speed"));
    m_set_max_text = new ::Label(this, wxEmptyString);
    m_max_row->Add(m_set_max, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
    m_max_row->Add(m_set_max_text, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(m_max_row, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(15));

    m_name_row = new wxBoxSizer(wxHORIZONTAL);
    m_name_row->Add(new ::Label(this, _L("Stock preset, save as")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    m_name = new ::TextInput(this, wxEmptyString, "", "", wxDefaultPosition, wxSize(wide, -1), wxTE_PROCESS_ENTER);
    m_name->SetName(_L("Stock preset, save as"));
    m_name_row->Add(m_name, 0, wxALIGN_CENTER_VERTICAL);
    top->Add(m_name_row, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(15));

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
    top->Add(buttons, 0, wxEXPAND | wxALL, FromDIP(15));
    SetSizer(top);

    auto edited = [this]() {
        m_saved_text.clear();
        update();
    };
    m_test_box->Bind(wxEVT_COMBOBOX, [this, edited](wxCommandEvent& e) {
        e.Skip();
        select_test_filament();
        // What was measured on the other wall does not hold for this one.
        m_height->GetTextCtrl()->ChangeValue(wxEmptyString);
        m_good_to_top->SetValue(false);
        edited();
    });
    m_filament_box->Bind(wxEVT_COMBOBOX, [edited](wxCommandEvent& e) {
        e.Skip();
        edited();
    });
    for (::TextInput* field : { m_height, m_margin }) {
        field->GetTextCtrl()->Bind(wxEVT_TEXT, [edited](wxCommandEvent& e) {
            e.Skip();
            edited();
        });
        field->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { save(); });
    }
    for (::CheckBox* box : { m_good_to_top, m_set_max })
        box->Bind(wxEVT_TOGGLEBUTTON, [edited](wxCommandEvent& e) {
            e.Skip();
            edited();
        });
    Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& e) {
        if (e.GetKeyCode() == WXK_ESCAPE)
            EndModal(wxID_CANCEL);
        else
            e.Skip();
    });

    // The newest test of the filament it was opened for, else the newest of all.
    int test = 0;
    if (!m_wanted_filament.empty())
        for (size_t i = 0; i < m_records.size(); ++i)
            if (m_records[i].filament_preset == m_wanted_filament) {
                test = int(i);
                break;
            }
    m_test_box->SetSelection(test);
    select_test_filament();
    wxGetApp().UpdateDlgDarkUI(this);
    update();
    CenterOnParent();
    m_height->GetTextCtrl()->SetFocus();
}

void MaxFlowResultDialog::show(wxWindow* parent, const std::string& filament_preset)
{
    if (load_max_flow_test_records(max_flow_test_records_file()).empty()) {
        MessageDialog(parent, _L("There is no max flowrate test to save yet. Start one with Calibration > Max flowrate and print it first."),
                      _L("Save max flowrate result"), wxICON_INFORMATION | wxOK)
            .ShowModal();
        return;
    }
    MaxFlowResultDialog(parent, filament_preset).ShowModal();
}

void MaxFlowResultDialog::on_dpi_changed(const wxRect&)
{
    for (::ComboBox* box : { m_test_box, m_filament_box })
        box->Rescale();
    for (::TextInput* field : { m_height, m_margin, m_name })
        field->Rescale();
    for (::Button* b : { m_undo_button, m_save, m_close })
        b->Rescale();
    Fit();
    Refresh();
}

const MaxFlowTestRecord* MaxFlowResultDialog::record() const
{
    const int i = m_test_box->GetSelection();
    return i >= 0 && size_t(i) < m_records.size() ? &m_records[size_t(i)] : nullptr;
}

const Preset* MaxFlowResultDialog::filament() const
{
    const int i = m_filament_box->GetSelection();
    return i >= 0 && size_t(i) < m_filaments.size() ? wxGetApp().preset_bundle->filaments.find_preset(m_filaments[size_t(i)], false, true) : nullptr;
}

void MaxFlowResultDialog::select_test_filament()
{
    const MaxFlowTestRecord* test = record();
    for (const std::string& name : { m_wanted_filament, test != nullptr ? test->filament_preset : std::string(),
                                     wxGetApp().preset_bundle->filaments.get_edited_preset().name })
        if (auto it = std::find(m_filaments.begin(), m_filaments.end(), name); !name.empty() && it != m_filaments.end()) {
            // A stock filament's first result made a preset of its own. The next heights of that filament belong in it too.
            PresetCollection& filaments = wxGetApp().preset_bundle->filaments;
            if (const Preset* stock = filaments.find_preset(name, false, true); stock != nullptr && stock->is_system)
                if (const Preset* own = filaments.find_preset(calibrated_name(*stock), false, true); own != nullptr && own->inherits() == name)
                    if (const auto own_it = std::find(m_filaments.begin(), m_filaments.end(), own->name); own_it != m_filaments.end())
                        it = own_it;
            m_filament_box->SetSelection(int(it - m_filaments.begin()));
            return;
        }
}

MaxFlowResult MaxFlowResultDialog::result() const
{
    const MaxFlowTestRecord* test = record();
    if (test == nullptr)
        return {};
    double height = 0., margin = 0.;
    if (!m_good_to_top->GetValue() && (!read_number(m_height, height) || !read_number(m_margin, margin)))
        return {};
    return max_flow_result(test->test, height, m_good_to_top->GetValue(), margin);
}

void MaxFlowResultDialog::update()
{
    const MaxFlowTestRecord* test   = record();
    const Preset*            preset = filament();
    const bool               top    = m_good_to_top->GetValue();
    const MaxFlowResult      found  = result();
    const bool               ok     = found.valid && test != nullptr && preset != nullptr;
    m_height->Enable(!top);
    m_margin->Enable(!top);

    wxString text, note;
    bool     offer_max = false;
    if (!m_saved_text.empty())
        text = from_u8(m_saved_text);
    else if (test == nullptr)
        text = wxEmptyString;
    else if (!ok)
        text = format_wxstr(_L("This wall is %1% mm high."), number(test->test.height, 1));
    else {
        const DynamicPrintConfig& process = wxGetApp().preset_bundle->prints.get_edited_preset().config;
        const double width = process_outer_wall_line_width(process, test->test.nozzle_diameter);
        const double area  = extrusion_line_area(width, test->test.layer_height) *
                            calib_filament_flow_values(preset->config, test->flow_type).flow_ratio;
        const wxString speed = area > 0. ? format_wxstr(_L(" (%1% mm/s for a %2% mm line)"), number(found.saved_flow / area, 0), number(width, 2)) :
                                           wxString();
        text = found.at_least ? format_wxstr(_L("Good up to at least %1%%2%"), flow_text(found.saved_flow), speed) :
                                format_wxstr(_L("Fails at %1%, saves %2%%3%"), flow_text(found.failed_flow), flow_text(found.saved_flow), speed);
        if (found.at_least)
            note = test->test.capped ? _L("The printer was the limit here, not the filament, so the filament may take more.") :
                                       _L("The filament may take more. A test with a higher end shows how much.");
        const double max_flow = filament_max_flow(preset->config, test->flow_type);
        const bool   nominal  = std::abs(test->test.layer_height - max_flow_test_default_layer_height(test->test.nozzle_diameter)) < 1e-6;
        // Worth offering where the result is a flow limit for thick layers, or where the old limit would hide it.
        offer_max = max_flow > 0. && (found.saved_flow > max_flow + 0.05 || (nominal && !found.at_least && found.saved_flow < max_flow - 0.05));
        if (offer_max)
            m_set_max_text->SetLabel(found.saved_flow > max_flow ?
                                         format_wxstr(_L("Also raise Max volumetric speed to this (it is %1% and still applies)"), flow_text(max_flow)) :
                                         format_wxstr(_L("Also lower Max volumetric speed to this (it is %1%)"), flow_text(max_flow)));
        DynamicPrintConfig after = preset->config;
        if (save_filament_flow_row(after, test->flow_type, test->test.layer_height, found.saved_flow, false, test->test.nozzle_diameter,
                                   test->test.line_width)) {
            const size_t idx = get_preset_flow_variant_idx(after, ConfigFlowDomain::Filament, test->flow_type);
            if (AdaptiveFlowTable::parse(after.option<ConfigOptionStrings>("filament_adaptive_flow_table")->get_at(idx)).rows.size() == 1)
                note += (note.empty() ? wxString() : wxString("\n")) +
                        _L("As the only row it applies at every layer height. A second test at another height adds the next row.");
        }
    }
    const int wrap = FromDIP(560);
    m_result->SetLabel(text);
    m_result->Wrap(wrap);
    m_note->SetLabel(note);
    m_note->Wrap(wrap);
    m_note->Show(!note.empty());
    if (!offer_max)
        m_set_max->SetValue(false);
    m_max_row->ShowItems(offer_max);
    const bool stock = preset != nullptr && (preset->is_system || preset->is_external) && m_saved_text.empty();
    if (stock && m_name->GetTextCtrl()->GetValue().empty())
        m_name->GetTextCtrl()->ChangeValue(from_u8(calibrated_name(*preset)));
    if (!stock)
        m_name->GetTextCtrl()->ChangeValue(wxEmptyString);
    m_name_row->ShowItems(stock);
    m_save->Enable(ok && m_saved_text.empty());
    m_undo_button->Show(!m_saved_text.empty() && !m_undo.empty());
    Layout();
    Fit();
}

void MaxFlowResultDialog::save()
{
    const MaxFlowTestRecord* test   = record();
    const Preset*            preset = filament();
    const MaxFlowResult      found  = result();
    if (test == nullptr || preset == nullptr || !found.valid || !m_saved_text.empty())
        return;
    const double height = test->test.layer_height;
    if (const double old = filament_flow_row(preset->config, test->flow_type, height); old > 0.) {
        MessageDialog ask(this, format_wxstr(_L("%1% already has a row for %2% mm layers: %3%. Replace it with %4%?"), from_u8(preset->name),
                                             number(height, 3), flow_text(old), flow_text(found.saved_flow)),
                          _L("Save max flowrate result"), wxICON_QUESTION | wxYES_NO);
        if (ask.ShowModal() != wxID_YES)
            return;
    }
    const bool set_max = m_set_max->GetValue();
    const auto change  = [test, height, found, set_max](DynamicPrintConfig& config) {
        save_filament_flow_row(config, test->flow_type, height, found.saved_flow, set_max, test->test.nozzle_diameter, test->test.line_width);
    };
    PresetBundle&     bundle    = *wxGetApp().preset_bundle;
    PresetCollection& filaments = bundle.filaments;
    m_undo.clear();
    std::string name = preset->name;
    if (preset->is_system || preset->is_external) {
        // As the other calibrations save a stock filament: a new user preset, which takes the stock one's place.
        const std::string stock    = preset->name;
        const std::string new_name = into_u8(m_name->GetTextCtrl()->GetValue().Trim().Trim(false));
        if (const PresetNameCheck check = validate_preset_name(filaments, new_name, std::string(), PresetNameUse::Rename);
            check.level != PresetNameCheck::Level::Ok) {
            MessageDialog(this, preset_name_check_message(check, new_name), _L("Save max flowrate result"), wxICON_WARNING | wxOK).ShowModal();
            return;
        }
        Preset       copy      = *preset;
        const Preset open      = filaments.get_edited_preset();
        const auto   unsaved   = open.name == stock ? open.config.diff(copy.config) : t_config_option_keys();
        change(copy.config);
        filaments.save_current_preset(new_name, false, false, &copy, &bundle.printers.get_selected_preset_base());
        Preset* created = filaments.find_preset(new_name, false, true);
        if (created == nullptr) {
            MessageDialog(this, _L("create new preset failed."), _L("Save max flowrate result"), wxICON_WARNING | wxOK).ShowModal();
            return;
        }
        created->sync_info = "create";
        if (wxGetApp().is_user_login())
            created->user_id = wxGetApp().getAgent()->get_user_id();
        created->save_info();
        bundle.update_compatible(PresetSelectCompatibleType::Never);
        wxGetApp().sidebar().update_presets_from_to(Preset::TYPE_FILAMENT, stock, new_name);
        // Saving opened the new preset. Unsaved edits of the one that was open stay.
        if (open.name != stock) {
            filaments.select_preset_by_name(open.name, true);
            filaments.get_edited_preset().config = open.config;
        } else if (!unsaved.empty()) {
            filaments.get_edited_preset().config.apply_only(open.config, unsaved);
            change(filaments.get_edited_preset().config);
        }
        name = new_name;
        refresh_presets(true);
    } else {
        if (!filaments.update_user_preset(name, [this, &change](DynamicPrintConfig& config) {
                m_undo.push_back(config);
                change(config);
            })) {
            m_undo.clear();
            MessageDialog(this, format_wxstr(_L("%1% could not be saved."), from_u8(name)), _L("Save max flowrate result"), wxICON_WARNING | wxOK).ShowModal();
            return;
        }
        m_undo_preset = name;
        refresh_presets(false);
    }
    m_saved_text = into_u8(format_wxstr(found.at_least ? _L("Saved to %1%: at least %2% at %3% mm layers") : _L("Saved to %1%: %2% at %3% mm layers"),
                                        from_u8(name), flow_text(found.saved_flow), number(height, 3)));
    if (std::find(m_filaments.begin(), m_filaments.end(), name) == m_filaments.end()) {
        m_filaments.push_back(name);
        m_filament_box->Append(from_u8(name));
        m_filament_box->SetSelection(int(m_filaments.size()) - 1);
        // The next test of this filament goes there too.
        m_wanted_filament = name;
    }
    update();
    m_close->SetFocus();
}

void MaxFlowResultDialog::undo()
{
    size_t i = 0;
    wxGetApp().preset_bundle->filaments.update_user_preset(m_undo_preset, [this, &i](DynamicPrintConfig& config) {
        if (i < m_undo.size())
            config = m_undo[i++];
    });
    m_undo.clear();
    m_saved_text.clear();
    refresh_presets(false);
    update();
}

void MaxFlowResultDialog::refresh_presets(bool new_preset)
{
    if (Tab* tab = wxGetApp().get_tab(Preset::TYPE_FILAMENT)) {
        if (new_preset)
            tab->load_current_preset();
        else
            tab->reload_config();
        tab->update_dirty();
        tab->update();
    }
    wxGetApp().sidebar().update_presets(Preset::TYPE_FILAMENT);
    if (wxGetApp().mainframe != nullptr)
        wxGetApp().mainframe->update_side_preset_ui();
    if (wxGetApp().plater() != nullptr)
        wxGetApp().plater()->update_project_dirty_from_presets();
}

}} // namespace Slic3r::GUI
