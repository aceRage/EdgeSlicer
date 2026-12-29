#include "calib_dlg.hpp"
#include "GUI_App.hpp"
#include "MsgDialog.hpp"
#include "format.hpp"
#include "I18N.hpp"
#include <wx/dcgraph.h>
#include "MainFrame.hpp"
#include "Widgets/DialogButtons.hpp"
#include <string>
#include <vector>
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PresetFlowVariant.hpp"
#include "FlowTypeHelper.hpp"
#include "CalibPresetSave.hpp"
#include "MaxFlowResultDialog.hpp"
#include "Plater.hpp"
#include "libslic3r/LocalesUtils.hpp"
#include <algorithm>
#include <cmath>

namespace Slic3r { namespace GUI {

std::vector<InputShaperType> input_shaper_types_for_flavor(GCodeFlavor flavor);

namespace {

// The project a calibration is made in: the one shown when Start is pressed. MainFrame creates some of these dialogs
// once and shows them again later, and with the project strip the Plater that was shown then can be hidden or closed
// by now. Building the test in a hidden Plater loaded its objects into that project's model while the object list of
// the shown one indexed its own (crash in ObjectDataViewModel::AddObject); a closed one is freed memory.
Plater *calib_plater() { return wxGetApp().plater(); }

void ParseStringValues(std::string str, std::vector<double> &vec)
{
    vec.clear();
    std::replace(str.begin(), str.end(), ',', ' ');
    std::istringstream inss(str);
    std::copy_if(std::istream_iterator<int>(inss), std::istream_iterator<int>(), std::back_inserter(vec),
                 [](int x){ return x > 0; });
}

int GetTextMax(wxWindow* parent, const std::vector<wxString>& labels)
{
    wxSize text_size;
    for (wxString label : labels)
        text_size.IncTo(parent->GetTextExtent(label));
    return text_size.x + parent->FromDIP(10);
}

// Orca #14759: "Auto-scale for nozzle" row.
static CheckBox* add_scale_checkbox(wxWindow* parent, wxSizer* settings_sizer)
{
    auto row  = new wxBoxSizer(wxHORIZONTAL);
    auto cb   = new CheckBox(parent);
    cb->SetValue(true);
    auto text = new wxStaticText(parent, wxID_ANY, _L("Auto-scale for nozzle"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    cb->SetToolTip(_L("This model is designed around a 0.4 mm nozzle with a 0.2 mm layer height.\n"
                      "When the scaling option is enabled (recommended), it dynamically resizes to match your current nozzle diameter"
                      " and an appropriate layer height, making the test both accurate and easy to read.\n"
                      "Turn scaling off only if you wish to print the reference model exactly as-is."));
    text->SetToolTip(cb->GetToolTipText());
    row->Add(cb  , 0, wxALL | wxALIGN_CENTER_VERTICAL, parent->FromDIP(2));
    row->Add(text, 0, wxALL | wxALIGN_CENTER_VERTICAL, parent->FromDIP(2));
    settings_sizer->Add(row, 0, wxLEFT | wxTOP, parent->FromDIP(3));
    return cb;
}

std::vector<std::string> get_shaper_type_values()
{
    if (auto* preset_bundle = wxGetApp().preset_bundle) {
        auto printer_config = &preset_bundle->printers.get_edited_preset().config;
        const auto* gcode_flavor_option = printer_config->option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor");
        const ConfigOptionDef* def = printer_config->def()->get("input_shaping_type");
        if (gcode_flavor_option) {
            auto types = input_shaper_types_for_flavor(gcode_flavor_option->value);
            if (!types.empty()) {
                std::vector<std::string> values;
                values.reserve(types.size());
                for (InputShaperType type : types) {
                    if (type == InputShaperType::Disable)
                        continue;
                    const size_t idx = static_cast<size_t>(type);
                    if (def && idx < def->enum_values.size())
                        values.push_back(def->enum_values[idx]);
                    else
                        values.push_back(std::to_string(static_cast<int>(type)));
                }
                if (!values.empty())
                    return values;
            }
        }

        if (def && !def->enum_values.empty())
            return {def->enum_values.front()};
    }
    return {"Default"};
}

std::vector<wxString> make_shaper_type_labels()
{
    auto values = get_shaper_type_values();
    if (values.empty())
        values.emplace_back("");

    std::vector<wxString> labels;
    labels.reserve(values.size());
    for (const auto& label : values)
        labels.emplace_back(wxString::FromUTF8(label.c_str()));
    return labels;
}

}

PA_Calibration_Dlg::PA_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("PA Calibration"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Extruder type Radio Group
    auto labeled_box_type = new LabeledStaticBox(this, _L("Extruder type"));
    auto type_box = new wxStaticBoxSizer(labeled_box_type, wxHORIZONTAL);

    m_rbExtruderType = new RadioGroup(this, {_L("DDE"), _L("Bowden")}, wxHORIZONTAL);
    type_box->Add(m_rbExtruderType, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(type_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Method Radio Group
    auto labeled_box_method = new LabeledStaticBox(this, _L("Method"));
    auto method_box = new wxStaticBoxSizer(labeled_box_method, wxHORIZONTAL);

	m_rbMethod = new RadioGroup(this, { _L("PA Tower"), _L("PA Line"), _L("PA Pattern") }, wxHORIZONTAL);
    method_box->Add(m_rbMethod, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(method_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Settings
    wxString start_pa_str    = _L("Start PA: ");
    wxString end_pa_str      = _L("End PA: ");
    wxString PA_step_str     = _L("PA step: ");
    wxString sp_accel_str    = _L("Accelerations: ");
    wxString sp_speed_str    = _L("Speeds: ");
    wxString cb_print_no_str = _L("Print numbers");

    int text_max = GetTextMax(this, std::vector<wxString>{start_pa_str, end_pa_str, PA_step_str, sp_accel_str, sp_speed_str, cb_print_no_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // start PA
    auto start_PA_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_pa_text = new wxStaticText(this, wxID_ANY, start_pa_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStartPA = new TextInput(this, "", "", "", wxDefaultPosition, ti_size, wxTE_PROCESS_ENTER);
    m_tiStartPA->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
	start_PA_sizer->Add(start_pa_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_PA_sizer->Add(m_tiStartPA  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_PA_sizer, 0, wxLEFT, FromDIP(3));

    // end PA
    auto end_PA_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_pa_text = new wxStaticText(this, wxID_ANY, end_pa_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEndPA = new TextInput(this, "", "", "", wxDefaultPosition, ti_size, wxTE_PROCESS_ENTER);
    m_tiEndPA->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_PA_sizer->Add(end_pa_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_PA_sizer->Add(m_tiEndPA  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_PA_sizer, 0, wxLEFT, FromDIP(3));

    // PA step
    auto PA_step_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto PA_step_text = new wxStaticText(this, wxID_ANY, PA_step_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiPAStep = new TextInput(this, "", "", "", wxDefaultPosition, ti_size, wxTE_PROCESS_ENTER);
    m_tiPAStep->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    PA_step_sizer->Add(PA_step_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    PA_step_sizer->Add(m_tiPAStep  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(PA_step_sizer, 0, wxLEFT, FromDIP(3));

    // Print Numbers
    wxBoxSizer* cb_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto cb_title = new wxStaticText(this, wxID_ANY, cb_print_no_str, wxDefaultPosition, st_size, 0);
    m_cbPrintNum = new CheckBox(this);
    m_cbPrintNum->SetValue(false);
    m_cbPrintNum->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& e) {
        (m_params.print_numbers) = (m_params.print_numbers) ? false : true;
        e.Skip();
    });
    cb_sizer->Add(cb_title      , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    cb_sizer->Add(m_cbPrintNum  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(cb_sizer, 0, wxLEFT | wxTOP | wxBOTTOM, FromDIP(3));

    wxTextValidator val_list_validator(wxFILTER_INCLUDE_CHAR_LIST);
    val_list_validator.SetCharIncludes(wxString("0123456789,"));

    auto sp_accel_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto sp_accel_text = new wxStaticText(this, wxID_ANY, sp_accel_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiBMAccels = new TextInput(this, "", "", "", wxDefaultPosition, ti_size, wxTE_PROCESS_ENTER);
    m_tiBMAccels->SetToolTip(_L("Comma-separated list of printing accelerations"));
    m_tiBMAccels->GetTextCtrl()->SetValidator(val_list_validator);
    sp_accel_sizer->Add(sp_accel_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    sp_accel_sizer->Add(m_tiBMAccels , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(sp_accel_sizer, 0, wxLEFT, FromDIP(3));

    auto sp_speed_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto sp_speed_text = new wxStaticText(this, wxID_ANY, sp_speed_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiBMSpeeds = new TextInput(this, "", "", "", wxDefaultPosition, ti_size, wxTE_PROCESS_ENTER);
    m_tiBMSpeeds->SetToolTip(_L("Comma-separated list of printing speeds"));
    m_tiBMSpeeds->GetTextCtrl()->SetValidator(val_list_validator);
    sp_speed_sizer->Add(sp_speed_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    sp_speed_sizer->Add(m_tiBMSpeeds , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(sp_speed_sizer, 0, wxLEFT, FromDIP(3));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    // Help links
    auto help_sizer = new wxBoxSizer(wxVERTICAL);
    auto help_link_pa = new wxHyperlinkCtrl(this, wxID_ANY, _L("Pressure Advance Guide"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/pressure-advance-calib");
    help_link_pa->SetForegroundColour(wxColour("#1890FF"));
    help_sizer->Add(help_link_pa, 0, wxALL, FromDIP(5));

    auto help_link_apa = new wxHyperlinkCtrl(this, wxID_ANY, _L("Adaptive Pressure Advance Guide"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/adaptive-pressure-advance-calib");
    help_link_apa->SetForegroundColour(wxColour("#1890FF"));
    help_sizer->Add(help_link_apa, 0, wxALL, FromDIP(5));

    v_sizer->Add(help_sizer, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &PA_Calibration_Dlg::on_start, this);

    PA_Calibration_Dlg::reset_params();

    // Connect Events
    m_rbExtruderType->Connect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(PA_Calibration_Dlg::on_extruder_type_changed), NULL, this);
    m_rbMethod->Connect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(PA_Calibration_Dlg::on_method_changed), NULL, this);
    this->Connect(wxEVT_SHOW, wxShowEventHandler(PA_Calibration_Dlg::on_show));
    
    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

PA_Calibration_Dlg::~PA_Calibration_Dlg() {
    // Disconnect Events
    m_rbExtruderType->Disconnect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(PA_Calibration_Dlg::on_extruder_type_changed), NULL, this);
    m_rbMethod->Disconnect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(PA_Calibration_Dlg::on_method_changed), NULL, this);
}

void PA_Calibration_Dlg::reset_params() {
    bool isDDE = m_rbExtruderType->GetSelection() == 0 ? true : false;
    int method = m_rbMethod->GetSelection();

    m_tiStartPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.0));

    switch (method) {
        case 1:
            m_params.mode = CalibMode::Calib_PA_Line;
            m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.1));
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.002));
            m_cbPrintNum->SetValue(true);
            m_cbPrintNum->Enable(true);
            m_tiBMAccels->Enable(false);
            m_tiBMSpeeds->Enable(false);
            break;
        case 2:
            m_params.mode = CalibMode::Calib_PA_Pattern;
            m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.08));
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.005));
            m_cbPrintNum->SetValue(true);
            m_cbPrintNum->Enable(false);
            m_tiBMAccels->Enable(true);
            m_tiBMSpeeds->Enable(true);
            break;
        default:
            m_params.mode = CalibMode::Calib_PA_Tower;
            m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(0.1));
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.002));
            m_cbPrintNum->SetValue(false);
            m_cbPrintNum->Enable(false);
            m_tiBMAccels->Enable(false);
            m_tiBMSpeeds->Enable(false);
            break;
    }

    if (!isDDE) {
        m_tiEndPA->GetTextCtrl()->SetValue(wxString::FromDouble(1.0));
        
        if (m_params.mode == CalibMode::Calib_PA_Pattern) {
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.05));
        } else {
            m_tiPAStep->GetTextCtrl()->SetValue(wxString::FromDouble(0.02));
        }
    }
}

void PA_Calibration_Dlg::on_start(wxCommandEvent& event) { 
    bool read_double = false;
    read_double = m_tiStartPA->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEndPA->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiPAStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);
    if (!read_double || m_params.start < 0 || m_params.step < EPSILON || m_params.end < m_params.start + m_params.step) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nStart PA: >= 0.0\nEnd PA: > Start PA\nPA step: >= 0.001"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    switch (m_rbMethod->GetSelection()) {
        case 1:
            m_params.mode = CalibMode::Calib_PA_Line;
            break;
        case 2:
            m_params.mode = CalibMode::Calib_PA_Pattern;
            break;
        default:
            m_params.mode = CalibMode::Calib_PA_Tower;
    }

    m_params.print_numbers = m_cbPrintNum->GetValue();
    ParseStringValues(m_tiBMAccels->GetTextCtrl()->GetValue().ToStdString(), m_params.accelerations);
    ParseStringValues(m_tiBMSpeeds->GetTextCtrl()->GetValue().ToStdString(), m_params.speeds);

    // Orca #11493: guard against swapped inputs (accelerations must exceed speeds).
    if (!calib_pa_batch_values_plausible(m_params.accelerations, m_params.speeds)) {
        MessageDialog msg_dlg(nullptr,
            _L("Acceleration values must be greater than speed values.\nPlease verify the inputs."),
            wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    if (Plater *plater = calib_plater())
        plater->calib_pa(m_params);
    EndModal(wxID_OK);

}
void PA_Calibration_Dlg::on_extruder_type_changed(wxCommandEvent& event) { 
    PA_Calibration_Dlg::reset_params();
    event.Skip(); 
}
void PA_Calibration_Dlg::on_method_changed(wxCommandEvent& event) { 
    PA_Calibration_Dlg::reset_params();
    event.Skip(); 
}

void PA_Calibration_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh(); 
    Fit();
}

void PA_Calibration_Dlg::on_show(wxShowEvent& event) {
    PA_Calibration_Dlg::reset_params();
}

// Temp calib dlg
//
enum FILAMENT_TYPE : int
{
    tPLA = 0,
    tABS_ASA,
    tPETG,
    tPCTG,
    tTPU,
    tPA_CF,
    tPET_CF,
    tCustom
};

Temp_Calibration_Dlg::Temp_Calibration_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Temperature calibration"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Method Radio Group
    auto labeled_box_method = new LabeledStaticBox(this, _L("Filament type"));
    auto method_box = new wxStaticBoxSizer(labeled_box_method, wxHORIZONTAL);

	m_rbFilamentType = new RadioGroup(this, { _L("PLA"), _L("ABS/ASA"), _L("PETG"), _L("PCTG"), _L("TPU"), _L("PA-CF"), _L("PET-CF"), _L("Custom") }, wxVERTICAL, 2);
    method_box->Add(m_rbFilamentType, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(method_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Settings
    wxString start_temp_str = _L("Start temp: ");
    wxString end_temp_str   = _L("End temp: ");
    wxString temp_step_str  = _L("Temp step: ");
    int text_max = GetTextMax(this, std::vector<wxString>{start_temp_str, end_temp_str, temp_step_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // start temp
    auto start_temp_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_temp_text = new wxStaticText(this, wxID_ANY, start_temp_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStart = new TextInput(this, std::to_string(230), wxString::FromUTF8("\u2103") /* °C */, "", wxDefaultPosition, ti_size);
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    start_temp_sizer->Add(start_temp_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_temp_sizer->Add(m_tiStart      , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_temp_sizer, 0, wxLEFT, FromDIP(3));

    // end temp
    auto end_temp_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_temp_text = new wxStaticText(this, wxID_ANY, end_temp_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEnd = new TextInput(this, std::to_string(190), wxString::FromUTF8("\u2103") /* °C */, "", wxDefaultPosition, ti_size);
    m_tiEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_temp_sizer->Add(end_temp_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_temp_sizer->Add(m_tiEnd      , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_temp_sizer, 0, wxLEFT, FromDIP(3));

    // temp step
    auto temp_step_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto temp_step_text = new wxStaticText(this, wxID_ANY, temp_step_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStep = new TextInput(this, wxString::FromDouble(5), wxString::FromUTF8("\u2103") /* °C */, "", wxDefaultPosition, ti_size);
    m_tiStep->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiStep->Enable(false);
    temp_step_sizer->Add(temp_step_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    temp_step_sizer->Add(m_tiStep      , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(temp_step_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Temperature Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/temp-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &Temp_Calibration_Dlg::on_start, this);

    m_rbFilamentType->Connect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(Temp_Calibration_Dlg::on_filament_type_changed), NULL, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();

    auto validate_text = [](TextInput* ti){
        unsigned long t = 0;
        if(!ti->GetTextCtrl()->GetValue().ToULong(&t))
            return;
        if(t> 350 || t < 170){
            MessageDialog msg_dlg(nullptr, wxString::Format(_L("Supported range: 170%s - 350%s"),
                wxString::FromUTF8("\u2103") /* °C */, wxString::FromUTF8("\u2103") /* °C */),
                wxEmptyString, wxICON_WARNING | wxOK);
            msg_dlg.ShowModal();
            if(t > 350)
                t = 350;
            else
                t = 170;
        }
        t = (t / 5) * 5;
        ti->GetTextCtrl()->SetValue(std::to_string(t));
    };

    m_tiStart->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [&](wxFocusEvent &e) {
        validate_text(this->m_tiStart);
        e.Skip();
        });

    m_tiEnd->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [&](wxFocusEvent &e) {
        validate_text(this->m_tiEnd);
        e.Skip();
        });

    
}

Temp_Calibration_Dlg::~Temp_Calibration_Dlg() {
    // Disconnect Events
    m_rbFilamentType->Disconnect(wxEVT_COMMAND_RADIOBOX_SELECTED, wxCommandEventHandler(Temp_Calibration_Dlg::on_filament_type_changed), NULL, this);
}

void Temp_Calibration_Dlg::on_start(wxCommandEvent& event) {
    bool read_long = false;
    unsigned long start=0,end=0;
    read_long = m_tiStart->GetTextCtrl()->GetValue().ToULong(&start);
    read_long = read_long && m_tiEnd->GetTextCtrl()->GetValue().ToULong(&end);

    if (!read_long || start > 350 || end < 170  || end > (start - 5)) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nStart temp: <= 350\nEnd temp: >= 170\nStart temp > End temp + 5"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    m_params.start = start;
    m_params.end = end;
    m_params.mode = CalibMode::Calib_Temp_Tower;
    if (Plater *plater = calib_plater())
        plater->calib_temp(m_params);
    EndModal(wxID_OK);

}

void Temp_Calibration_Dlg::on_filament_type_changed(wxCommandEvent& event) {
    int selection = event.GetSelection();
    unsigned long start = 0, end = 0;
    switch(selection)
    {
        case tABS_ASA:
            start = 270;
            end = 230;
            break;
        case tPETG:
            start = 250;
            end = 230;
            break;
	case tPCTG:
            start = 280;
            end = 240;
            break;
        case tTPU:
            start = 240;
            end = 210;
            break;
        case tPA_CF:
            start = 320;
            end = 280;
            break;
        case tPET_CF:
            start = 320;
            end = 280;
            break;
        case tPLA:
        case tCustom:
            start = 230;
            end = 190;
            break;
    }
    
    m_tiEnd->GetTextCtrl()->SetValue(std::to_string(end));
    m_tiStart->GetTextCtrl()->SetValue(std::to_string(start));
    event.Skip();
}

void Temp_Calibration_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}


// MaxVolumetricSpeed_Test_Dlg
//

MaxVolumetricSpeed_Test_Dlg::MaxVolumetricSpeed_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Max volumetric speed test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Settings
    wxString start_vol_str = _L("Start volumetric speed: ");
    wxString end_vol_str   = _L("End volumetric speed: ");
    wxString vol_step_str  = _L("Step") + ": ";
    wxString layer_height_str = _L("Layer height") + ": ";
    int text_max = GetTextMax(this, std::vector<wxString>{start_vol_str, end_vol_str, vol_step_str, layer_height_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // Edge: layer height
    auto layer_height_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto layer_height_text  = new wxStaticText(this, wxID_ANY, layer_height_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiLayerHeight         = new TextInput(this, wxEmptyString, _L("mm"), "", wxDefaultPosition, ti_size);
    m_tiLayerHeight->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    layer_height_sizer->Add(layer_height_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    layer_height_sizer->Add(m_tiLayerHeight  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(layer_height_sizer, 0, wxLEFT, FromDIP(3));

    // start vol
    auto start_vol_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_vol_text = new wxStaticText(this, wxID_ANY, start_vol_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStart = new TextInput(this, std::to_string(5), wxString::FromUTF8("mm³/s"), "", wxDefaultPosition, ti_size);
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    start_vol_sizer->Add(start_vol_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_vol_sizer->Add(m_tiStart     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_vol_sizer, 0, wxLEFT, FromDIP(3));

    // end vol
    auto end_vol_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_vol_text = new wxStaticText(this, wxID_ANY, end_vol_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEnd = new TextInput(this, std::to_string(20), wxString::FromUTF8("mm³/s"), "", wxDefaultPosition, ti_size);
    m_tiEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_vol_sizer->Add(end_vol_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_vol_sizer->Add(m_tiEnd     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_vol_sizer, 0, wxLEFT, FromDIP(3));

    // vol step
    auto vol_step_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto vol_step_text = new wxStaticText(this, wxID_ANY, vol_step_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStep = new TextInput(this, wxString::FromDouble(0.5), wxString::FromUTF8("mm³/s"), "", wxDefaultPosition, ti_size);
    m_tiStep->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    vol_step_sizer->Add(vol_step_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    vol_step_sizer->Add(m_tiStep     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(vol_step_sizer, 0, wxLEFT, FromDIP(3));

    m_reach = new Label(this, Label::Body_13, wxEmptyString);
    settings_sizer->Add(m_reach, 0, wxALL, FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    // Edge: what to print and what to look for, and the way back once it is printed.
    auto help_text = new Label(this, Label::Body_13,
        _L("The flow rises with the height of the wall. Print it at two or three layer heights, for example 0.08, 0.2 and 0.28 mm. "
           "Where the filament cannot keep up, the wall turns rough and thin, with gaps or a dull surface. Measure the height where "
           "that starts, from the bed."));
    help_text->Wrap(FromDIP(380));
    v_sizer->Add(help_text, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(10));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Volumetric Speed Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/volumetric-speed-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto save_sizer = new wxBoxSizer(wxHORIZONTAL);
    save_sizer->Add(new Label(this, _L("Already printed?")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    auto save_btn = new Button(this, _L("Save result") + dots);
    save_btn->SetStyle(ButtonStyle::Regular, ButtonType::Parameter);
    save_btn->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { MaxFlowResultDialog::show(this); });
    save_sizer->Add(save_btn, 0, wxALIGN_CENTER_VERTICAL);
    v_sizer->Add(save_sizer, 0, wxLEFT | wxRIGHT, FromDIP(10));

    for (TextInput* field : { m_tiLayerHeight, m_tiStart, m_tiEnd, m_tiStep })
        field->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& e) {
            e.Skip();
            update_reach();
        });

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &MaxVolumetricSpeed_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

MaxVolumetricSpeed_Test_Dlg::~MaxVolumetricSpeed_Test_Dlg() {
    // Disconnect Events
}

void MaxVolumetricSpeed_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);

    if (!read_double || m_params.start <= 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step)) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0\nstep >= 0\nend > start + step"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    // Edge: the layer height, within what the nozzle and the printer print; and a start the printer reaches with it.
    wxString error;
    if (!read_layer_height(m_params.max_flow_layer_height))
        error = format_wxstr(_L("The layer height must be between %1% and %2% mm."), float_to_string_decimal_point(m_min_layer_height, 2),
                             float_to_string_decimal_point(max_flow_test_default_layer_height(m_nozzle), 2));
    else if (const MaxFlowTest test = plan(m_params.start, m_params.end, m_params.step, m_params.max_flow_layer_height);
             test.top_flow() < m_params.start + m_params.step)
        error = m_reach->GetLabel();
    if (!error.empty()) {
        MessageDialog(this, error, wxEmptyString, wxICON_WARNING | wxOK).ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Vol_speed_Tower;
    if (Plater *plater = calib_plater())
        plater->calib_max_vol_speed(m_params);
    EndModal(wxID_OK);

}

bool MaxVolumetricSpeed_Test_Dlg::Show(bool show)
{
    // The dialog is kept: the printer may have changed since it was last open.
    if (show && wxGetApp().preset_bundle != nullptr) {
        const DynamicPrintConfig& printer = wxGetApp().preset_bundle->printers.get_edited_preset().config;
        const auto*               nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter");
        const double              nozzle  = nozzles != nullptr && !nozzles->values.empty() ? nozzles->values.front() : 0.4;
        m_min_layer_height                = max_flow_test_min_layer_height(printer, nozzle);
        if (nozzle != m_nozzle) {
            m_nozzle = nozzle;
            m_tiLayerHeight->GetTextCtrl()->ChangeValue(wxString::FromCDouble(max_flow_test_default_layer_height(nozzle), 2));
        }
        update_reach();
    }
    return DPIDialog::Show(show);
}

bool MaxVolumetricSpeed_Test_Dlg::read_layer_height(double& layer_height) const
{
    wxString text = m_tiLayerHeight->GetTextCtrl()->GetValue();
    text.Replace(",", ".");
    return text.ToCDouble(&layer_height) && layer_height >= m_min_layer_height - 1e-6 &&
           layer_height <= max_flow_test_default_layer_height(m_nozzle) + 1e-6;
}

MaxFlowTest MaxVolumetricSpeed_Test_Dlg::plan(double start, double end, double step, double layer_height) const
{
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    // The test prints with filament slot 1, which need not be the preset open in the Filament tab.
    const Preset* filament = bundle.filament_presets.empty() ? nullptr : bundle.filaments.find_preset(bundle.filament_presets.front());
    if (filament == nullptr)
        filament = &bundle.filaments.get_edited_preset();
    return plan_max_flow_test(bundle.printers.get_edited_preset().config, bundle.prints.get_edited_preset().config,
                              filament->config, FlowType::synced_filament_volume_type(0), start, end, step, layer_height);
}

void MaxVolumetricSpeed_Test_Dlg::update_reach()
{
    double   layer_height = 0., start = 0., end = 0., step = 0.;
    wxString text;
    if (read_layer_height(layer_height) && m_tiStart->GetTextCtrl()->GetValue().ToDouble(&start) &&
        m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&end) && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&step) && start > 0. && step > 0.) {
        const MaxFlowTest test = plan(start, end, step, layer_height);
        const wxString    lh = wxString::FromCDouble(layer_height, 2), flow = wxString::FromCDouble(test.reachable, 0);
        if (!(test.reachable > 0.))
            text.clear();
        else if (test.top_flow() < start + step)
            text = format_wxstr(_L("At %1% mm layers this printer reaches about %2% mm³/s. Choose a lower start."), lh, flow);
        else if (test.capped)
            text = format_wxstr(_L("At %1% mm layers this printer reaches about %2% mm³/s. The test stops there."), lh, flow);
        else
            text = format_wxstr(_L("At %1% mm layers this printer reaches about %2% mm³/s."), lh, flow);
    }
    if (m_reach->GetLabel() == text)
        return;
    m_reach->SetLabel(text);
    m_reach->Wrap(FromDIP(360));
    Layout();
    Fit();
}

void MaxVolumetricSpeed_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}


// VFA_Test_Dlg
//

VFA_Test_Dlg::VFA_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("VFA test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Settings
    wxString start_str    = _L("Start speed: ");
    wxString end_vol_str  = _L("End speed: ");
    wxString vol_step_str = _L("Step") + ": ";
    int text_max = GetTextMax(this, std::vector<wxString>{start_str, end_vol_str, vol_step_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // start vol
    auto start_vol_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_vol_text = new wxStaticText(this, wxID_ANY, start_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStart = new TextInput(this, std::to_string(40), "mm/s", "", wxDefaultPosition, ti_size);
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    start_vol_sizer->Add(start_vol_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_vol_sizer->Add(m_tiStart     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_vol_sizer, 0, wxLEFT, FromDIP(3));

    // end vol
    auto end_vol_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_vol_text = new wxStaticText(this, wxID_ANY, end_vol_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEnd = new TextInput(this, std::to_string(200), "mm/s", "", wxDefaultPosition, ti_size);
    m_tiEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_vol_sizer->Add(end_vol_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_vol_sizer->Add(m_tiEnd     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_vol_sizer, 0, wxLEFT, FromDIP(3));

    // vol step
    auto vol_step_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto vol_step_text = new wxStaticText(this, wxID_ANY, vol_step_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStep = new TextInput(this, wxString::FromDouble(10), "mm/s", "", wxDefaultPosition, ti_size);
    m_tiStep->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    vol_step_sizer->Add(vol_step_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    vol_step_sizer->Add(m_tiStep     , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(vol_step_sizer, 0, wxLEFT, FromDIP(3));

    // Orca #14759: resize the model to the nozzle diameter (recommended)
    m_cbResize = add_scale_checkbox(this, settings_sizer);

    // Orca #14759: auto-adjust to the filament's max volumetric speed
    auto auto_adjust_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_cbAutoAdjust = new CheckBox(this);
    m_cbAutoAdjust->SetValue(true);
    auto auto_adjust_text = new wxStaticText(this, wxID_ANY, _L("Auto-adjust to max volumetric speed"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_cbAutoAdjust->SetToolTip(_L("If the end speed would exceed the filament's maximum volumetric speed, automatically lower the layer "
                                  "height (keeping standard values and staying within the machine's limits) to reach it. If even the "
                                  "minimum layer height is not enough, lower the end speed instead."));
    auto_adjust_text->SetToolTip(m_cbAutoAdjust->GetToolTipText());
    auto_adjust_sizer->Add(m_cbAutoAdjust  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    auto_adjust_sizer->Add(auto_adjust_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(auto_adjust_sizer, 0, wxLEFT | wxTOP, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: VFA"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/vfa-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &VFA_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

VFA_Test_Dlg::~VFA_Test_Dlg()
{
    // Disconnect Events
}

void VFA_Test_Dlg::on_start(wxCommandEvent& event)
{
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);

    if (!read_double || m_params.start <= 10 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step)) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 10\nstep >= 0\nend > start + step"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    // Orca #14759: if the requested end speed would exceed the filament's maximum volumetric speed, the slicer clamps
    // the outer wall speed, so the upper blocks would all print at the same (clamped) speed. Depending on
    // "Auto-adjust", fix it (lower the layer height, else the end speed) or just warn.
    m_params.vfa_layer_height    = 0.0; // 0 = auto (nozzle/2); set below when auto-adjusting
    m_params.nozzle_based_resize = m_cbResize->GetValue();
    if (const auto* preset_bundle = wxGetApp().preset_bundle) {
        const auto& printer_config  = preset_bundle->printers.get_edited_preset().config;
        const auto& print_config    = preset_bundle->prints.get_edited_preset().config;
        const auto& filament_config = preset_bundle->filaments.get_edited_preset().config;

        const int extruder_id = std::max(m_params.extruder_id, 0);
        auto get_at = [extruder_id](const ConfigOptionFloats* opt, double fallback) {
            if (opt == nullptr || opt->values.empty())
                return fallback;
            return opt->values[std::min(static_cast<size_t>(extruder_id), opt->values.size() - 1)];
        };

        const double nozzle_diameter = get_at(printer_config.option<ConfigOptionFloats>("nozzle_diameter"), vfa_base_nozzle_diameter);
        double preset_lh = nozzle_diameter / 2.0;
        if (const auto* lh_opt = print_config.option<ConfigOptionFloat>("layer_height"))
            if (lh_opt->value > 0.0)
                preset_lh = lh_opt->value;
        // Layer height the tower will actually print at: nozzle/2 when resizing, else the preset value.
        const double default_lh = m_params.nozzle_based_resize ? nozzle_diameter / 2.0 : preset_lh;
        // Edge: the filament's limit for the flow type the calibration slices with (flow variants).
        const double max_vol_speed  = calib_filament_flow_values(filament_config, FlowType::synced_filament_volume_type(0)).max_volumetric_speed;
        const double machine_min_lh = get_at(printer_config.option<ConfigOptionFloats>("min_layer_height"), 0.0);
        const double machine_max_lh = get_at(printer_config.option<ConfigOptionFloats>("max_layer_height"), 0.0);

        double line_width = print_config.get_abs_value("outer_wall_line_width", nozzle_diameter);
        if (line_width <= 0.0)
            line_width = print_config.get_abs_value("line_width", nozzle_diameter);
        if (line_width <= 0.0)
            line_width = nozzle_diameter;

        auto confirm_clamp = [&](const wxString& question) -> bool {
            MessageDialog msg_dlg(nullptr,
                wxString::Format(_L("The end speed (%.0f mm/s) exceeds the filament's maximum volumetric speed "
                                    "(%.1f mm³/s), which limits the outer wall to about %.0f mm/s at this line width and "
                                    "layer height.\nSpeeds above this will be clamped, so the upper blocks of the tower "
                                    "will not print at the requested speed.\n\n%s"),
                                 m_params.end, max_vol_speed, calib_vfa_speed_limit(max_vol_speed, line_width, default_lh, nozzle_diameter), question),
                _L("VFA test"), wxICON_WARNING | wxYES_NO | wxNO_DEFAULT);
            return msg_dlg.ShowModal() == wxID_YES;
        };

        if (max_vol_speed > 0.0 && nozzle_diameter > 0.0 &&
            m_params.end > calib_vfa_speed_limit(max_vol_speed, line_width, default_lh, nozzle_diameter)) {
            // The layer-height auto-adjust only applies when resizing is on (it changes the layer height).
            if (m_cbAutoAdjust->GetValue() && m_params.nozzle_based_resize) {
                // Candidates: the layer heights of the process profiles compatible with the current printer.
                std::vector<double> candidates;
                for (const auto& preset : preset_bundle->prints.get_presets()) {
                    if (!preset.is_compatible || preset.is_default)
                        continue;
                    if (const auto* lh_opt = preset.config.option<ConfigOptionFloat>("layer_height"); lh_opt != nullptr && lh_opt->value > 0.0)
                        candidates.push_back(lh_opt->value);
                }
                const CalibVfaPlan plan = calib_vfa_plan(m_params.start, m_params.end, m_params.step, default_lh, candidates,
                                                         machine_min_lh, machine_max_lh, max_vol_speed, line_width, nozzle_diameter);
                if (plan.result == CalibVfaPlan::Result::LayerHeightReduced) {
                    m_params.vfa_layer_height = plan.layer_height;
                    MessageDialog msg_dlg(nullptr,
                        wxString::Format(_L("The end speed (%.0f mm/s) exceeds the filament's maximum volumetric speed "
                                            "(%.1f mm³/s) at the default layer height (%.2f mm).\n\n"
                                            "The layer height has been reduced to %.2f mm (a value used by this printer's "
                                            "profiles) so the tower can reach the requested speed."),
                                         m_params.end, max_vol_speed, default_lh, plan.layer_height),
                        _L("VFA test"), wxICON_INFORMATION | wxOK);
                    msg_dlg.ShowModal();
                } else if (plan.result == CalibVfaPlan::Result::EndSpeedLowered) {
                    MessageDialog msg_dlg(nullptr,
                        wxString::Format(_L("Even at the smallest layer height used by this printer's profiles (%.2f mm) the "
                                            "end speed (%.0f mm/s) exceeds the filament's maximum volumetric speed "
                                            "(%.1f mm³/s).\n\n"
                                            "The layer height will be set to %.2f mm and the end speed lowered to %.0f mm/s.\n\n"
                                            "Continue?"),
                                         plan.layer_height, m_params.end, max_vol_speed, plan.layer_height, plan.end_speed),
                        _L("VFA test"), wxICON_WARNING | wxYES_NO | wxNO_DEFAULT);
                    if (msg_dlg.ShowModal() != wxID_YES)
                        return;
                    m_params.end              = plan.end_speed;
                    m_params.vfa_layer_height = plan.layer_height;
                } else if (plan.result == CalibVfaPlan::Result::NoCandidates) {
                    // No compatible process profiles to take layer heights from: warn and let the user decide.
                    if (!confirm_clamp(_L("Continue anyway?")))
                        return;
                }
            } else {
                // Auto-adjust off, or resizing off (which forbids changing the layer height): just warn.
                if (!confirm_clamp(m_params.nozzle_based_resize
                        ? _L("Enable \"Auto-adjust\" to fix this automatically, or continue anyway?")
                        : _L("Enable \"Auto-scale for nozzle\" and \"Auto-adjust\" to fix this automatically, or continue anyway?")))
                    return;
            }
        }
    }

    m_params.mode = CalibMode::Calib_VFA_Tower;
    if (Plater *plater = calib_plater())
        plater->calib_VFA(m_params);
    EndModal(wxID_OK);
}

void VFA_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect)
{
    this->Refresh();
    Fit();
}



// Retraction_Test_Dlg
//

Retraction_Test_Dlg::Retraction_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Retraction test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Settings
    wxString start_length_str = _L("Start retraction length: ");
    wxString end_length_str   = _L("End retraction length: ");
    wxString length_step_str  = _L("Step") + ": ";
    int text_max = GetTextMax(this, std::vector<wxString>{start_length_str, end_length_str, length_step_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // start length
    auto start_length_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_length_text = new wxStaticText(this, wxID_ANY, start_length_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStart = new TextInput(this, std::to_string(0), "mm", "", wxDefaultPosition, ti_size);
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    start_length_sizer->Add(start_length_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_length_sizer->Add(m_tiStart        , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_length_sizer, 0, wxLEFT, FromDIP(3));

    // end length
    auto end_length_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_length_text = new wxStaticText(this, wxID_ANY, end_length_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEnd = new TextInput(this, std::to_string(2), "mm", "", wxDefaultPosition, ti_size);
    m_tiEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_length_sizer->Add(end_length_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_length_sizer->Add(m_tiEnd        , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_length_sizer, 0, wxLEFT, FromDIP(3));

    // length step
    auto length_step_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto length_step_text = new wxStaticText(this, wxID_ANY, length_step_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStep = new TextInput(this, wxString::FromDouble(0.1), "mm", "", wxDefaultPosition, ti_size);
    m_tiStep->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    length_step_sizer->Add(length_step_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    length_step_sizer->Add(m_tiStep        , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(length_step_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Retraction Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/retraction-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &Retraction_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

Retraction_Test_Dlg::~Retraction_Test_Dlg() {
    // Disconnect Events
}

void Retraction_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    read_double = read_double && m_tiStep->GetTextCtrl()->GetValue().ToDouble(&m_params.step);

    if (!read_double || m_params.start < 0 || m_params.step <= 0 || m_params.end < (m_params.start + m_params.step)) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\nstart > 0\nstep >= 0\nend > start + step"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Retraction_tower;
    if (Plater *plater = calib_plater())
        plater->calib_retraction(m_params);
    EndModal(wxID_OK);

}

void Retraction_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();

}

// TempRetract_Calibration_Dlg
// Combined temperature × retraction stringing grid (single toolhead, v1).
//

TempRetract_Calibration_Dlg::TempRetract_Calibration_Dlg(wxWindow *parent, wxWindowID id, Plater *plater)
    : DPIDialog(parent, id, _L("Stringing (temp × retraction)"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE);
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    Calib_Params defaults;
    const bool   needs_range = filament_default_params(defaults);
    const unsigned long start_temp = (unsigned long) defaults.start;
    const unsigned long end_temp   = (unsigned long) defaults.end;

    wxBoxSizer *v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    wxString start_temp_str    = _L("Start temp: ");
    wxString end_temp_str      = _L("End temp: ");
    wxString temp_step_str     = _L("Temp step: ");
    wxString band_height_str   = _L("Band height: ");
    wxString retract_start_str = _L("Retraction min: ");
    wxString retract_end_str   = _L("Retraction max: ");
    wxString retract_step_str  = _L("Retraction step: ");
    wxString fillet_radius_str = _L("Fillet radius: ");
    int      text_max          = GetTextMax(this, std::vector<wxString>{start_temp_str, end_temp_str, temp_step_str, band_height_str,
                                                                       retract_start_str, retract_end_str, retract_step_str,
                                                                       fillet_radius_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox *stb            = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer *settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);
    settings_sizer->AddSpacer(FromDIP(5));

    auto add_row = [&](const wxString &label, TextInput *&ti, const wxString &value, const wxString &unit) {
        auto row  = new wxBoxSizer(wxHORIZONTAL);
        auto text = new wxStaticText(this, wxID_ANY, label, wxDefaultPosition, st_size, wxALIGN_LEFT);
        ti        = new TextInput(this, value, unit, "", wxDefaultPosition, ti_size);
        ti->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
        row->Add(text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
        row->Add(ti, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
        settings_sizer->Add(row, 0, wxLEFT, FromDIP(3));
    };

    add_row(start_temp_str, m_tiStartTemp, std::to_string(start_temp), wxString::FromUTF8("\u2103"));
    add_row(end_temp_str, m_tiEndTemp, std::to_string(end_temp), wxString::FromUTF8("\u2103"));
    add_row(temp_step_str, m_tiTempStep, wxString::FromDouble(5), wxString::FromUTF8("\u2103"));
    add_row(band_height_str, m_tiBandHeight, wxString::FromDouble(8), "mm");
    add_row(retract_start_str, m_tiRetractStart, wxString::FromDouble(0.2), "mm");
    add_row(retract_end_str, m_tiRetractEnd, wxString::FromDouble(1.6), "mm");
    add_row(retract_step_str, m_tiRetractStep, wxString::FromDouble(0.2), "mm");

    auto labels_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_cbLabels        = new CheckBox(this);
    m_cbLabels->SetValue(false);
    auto labels_text = new wxStaticText(this, wxID_ANY, _L("Raised labels"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_cbLabels->SetToolTip(_L("Emboss retraction values on each base and temperatures on a label tower. Off by default: the values are in the G-code comments."));
    labels_text->SetToolTip(m_cbLabels->GetToolTipText());
    labels_sizer->Add(m_cbLabels, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    labels_sizer->Add(labels_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(labels_sizer, 0, wxLEFT | wxTOP, FromDIP(3));

    auto wait_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_cbWaitTemp    = new CheckBox(this);
    m_cbWaitTemp->SetValue(true);
    auto wait_text = new wxStaticText(this, wxID_ANY, _L("Wait for temperature at each band (M109)"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_cbWaitTemp->SetToolTip(_L("Use M109 (wait) at each temperature band. Off writes M104 and keeps printing while the hotend settles."));
    wait_text->SetToolTip(m_cbWaitTemp->GetToolTipText());
    wait_sizer->Add(m_cbWaitTemp, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    wait_sizer->Add(wait_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(wait_sizer, 0, wxLEFT | wxTOP, FromDIP(3));

    // Owner: keep the user's z-hop unless asked (no z-hop can itself reduce stringing and makes the towers
    // easier to knock over). Unticked = "Keep my z-hop".
    auto zhop_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_cbNoZHop      = new CheckBox(this);
    m_cbNoZHop->SetValue(false);
    auto zhop_text = new wxStaticText(this, wxID_ANY, _L("Disable z-hop for this test"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_cbNoZHop->SetToolTip(_L("Off (default): keep your z-hop and lift settings. On: z-hop 0 for this test only."));
    zhop_text->SetToolTip(m_cbNoZHop->GetToolTipText());
    zhop_sizer->Add(m_cbNoZHop, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    zhop_sizer->Add(zhop_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(zhop_sizer, 0, wxLEFT | wxTOP, FromDIP(3));

    // Owner (real print): the towers snapped at the plate. Concave fillet foot under every pillar.
    auto fillet_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_cbFillet        = new CheckBox(this);
    m_cbFillet->SetValue(true);
    auto fillet_text = new wxStaticText(this, wxID_ANY, _L("Fillet tower base"), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_cbFillet->SetToolTip(_L("Add a concave fillet where each tower meets its base plate, so tall towers do not snap off at the joint."));
    fillet_text->SetToolTip(m_cbFillet->GetToolTipText());
    fillet_sizer->Add(m_cbFillet, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    fillet_sizer->Add(fillet_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(fillet_sizer, 0, wxLEFT | wxTOP, FromDIP(3));
    add_row(fillet_radius_str, m_tiFilletRadius, wxString::FromDouble(stringing_grid_max_fillet_radius()), "mm");
    m_tiFilletRadius->SetToolTip(wxString::Format(_L("0.5 to %.1f mm: the largest radius keeps the fillet on the base plate."),
                                                  stringing_grid_max_fillet_radius()));

    settings_sizer->AddSpacer(FromDIP(5));
    m_stSummary = new wxStaticText(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_stSummary->SetForegroundColour(wxColour(128, 128, 128));
    settings_sizer->Add(m_stSummary, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(5));
    // F17: shown when the filament range holds fewer than 2 bands, so the dialog opens on one temperature.
    m_stRangeNote = new wxStaticText(this, wxID_ANY,
                                     _L("The filament's temperature range fits only one band. Set a start and end temperature range to test."),
                                     wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_stRangeNote->SetForegroundColour(wxColour(230, 92, 92));
    m_stRangeNote->Wrap(FromDIP(360));
    m_stRangeNote->Show(needs_range);
    settings_sizer->Add(m_stRangeNote, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto note = new wxStaticText(this, wxID_ANY,
                                 _L("Single toolhead. Layer 1 keeps the first-layer temperature; band 0 starts at layer 2. Raft is disabled."),
                                 wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    note->SetForegroundColour(wxColour(128, 128, 128));
    note->Wrap(FromDIP(360));
    v_sizer->Add(note, 0, wxLEFT | wxRIGHT, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns, 0, wxEXPAND);
    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &TempRetract_Calibration_Dlg::on_start, this);

    auto on_edit = [this](wxFocusEvent &e) {
        this->update_summary();
        e.Skip();
    };
    for (TextInput *ti : {m_tiStartTemp, m_tiEndTemp, m_tiTempStep, m_tiBandHeight, m_tiRetractStart, m_tiRetractEnd, m_tiRetractStep,
                          m_tiFilletRadius})
        ti->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, on_edit);
    m_cbFillet->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent &e) {
        m_tiFilletRadius->Enable(m_cbFillet->GetValue());
        update_summary();
        e.Skip();
    });
    // Skip(): handlers bound later run first, and CheckBox's own wxEVT_TOGGLEBUTTON handler (bound in its
    // constructor) is what swaps the checked/unchecked bitmap. Without Skip() it never ran, so both boxes
    // looked locked (owner hand test).
    m_cbLabels->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent &e) { update_summary(); e.Skip(); });
    m_cbWaitTemp->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent &e) { update_summary(); e.Skip(); });
    m_cbNoZHop->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent &e) { update_summary(); e.Skip(); });

    wxGetApp().UpdateDlgDarkUI(this);
    update_summary();
    Layout();
    Fit();
}

TempRetract_Calibration_Dlg::~TempRetract_Calibration_Dlg() {}

const DynamicPrintConfig *TempRetract_Calibration_Dlg::slot1_filament_config()
{
    // The grid prints with filament slot 1 (Plater::calib_temp_retraction puts every column on extruder 1).
    // The Filament tab's edited preset is the slot the tab is editing, which can be another slot, so
    // reading it showed the defaults of whatever filament was selected last (owner hand test: PLA
    // defaults with PETG in slot 1). Use the edited copy only when it is slot 1's preset, so unsaved
    // edits to slot 1 still count.
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return nullptr;
    const Preset &edited = bundle->filaments.get_edited_preset();
    if (bundle->filament_presets.empty())
        return &edited.config;
    const std::string &slot1 = bundle->filament_presets.front();
    if (edited.name == slot1)
        return &edited.config;
    if (const Preset *preset = bundle->filaments.find_preset(slot1, false))
        return &preset->config;
    return &edited.config;
}

bool TempRetract_Calibration_Dlg::filament_default_params(Calib_Params &params)
{
    // F14: the printer preset has no max nozzle temperature option (PrintConfig defines none), so the
    // cap is the filament's nozzle_temperature_range_high and 350 C. Pass the printer max here if one is added.
    const double printer_max_nozzle_temp = 0.;
    if (const DynamicPrintConfig *fc = slot1_filament_config())
        return stringing_grid_default_params_from_filament(params, *fc, 5., printer_max_nozzle_temp);
    return stringing_grid_default_params(params, 0., 0., 0., 5., printer_max_nozzle_temp);
}

void TempRetract_Calibration_Dlg::reset_to_defaults()
{
    Calib_Params p;
    const bool   needs_range = filament_default_params(p);
    m_stRangeNote->Show(needs_range);
    m_tiStartTemp->GetTextCtrl()->SetValue(wxString::Format("%d", int(p.start)));
    m_tiEndTemp->GetTextCtrl()->SetValue(wxString::Format("%d", int(p.end)));
    m_tiTempStep->GetTextCtrl()->SetValue(wxString::FromDouble(p.step));
    m_tiBandHeight->GetTextCtrl()->SetValue(wxString::FromDouble(p.band_height));
    m_tiRetractStart->GetTextCtrl()->SetValue(wxString::FromDouble(p.retract_start));
    m_tiRetractEnd->GetTextCtrl()->SetValue(wxString::FromDouble(p.retract_end));
    m_tiRetractStep->GetTextCtrl()->SetValue(wxString::FromDouble(p.retract_step));
    m_cbLabels->SetValue(p.print_labels);
    m_cbWaitTemp->SetValue(p.wait_for_temperature);
    m_cbNoZHop->SetValue(p.disable_z_hop);
    m_cbFillet->SetValue(p.fillet_base);
    m_tiFilletRadius->GetTextCtrl()->SetValue(wxString::FromDouble(p.fillet_radius));
    m_tiFilletRadius->Enable(p.fillet_base);
    Layout();
}

int TempRetract_Calibration_Dlg::ShowModal()
{
    // F8: the dialog is cached by MainFrame; re-seed the defaults and re-validate against the
    // current printer (bed width) and filament every time it opens.
    reset_to_defaults();
    update_summary();
    Layout();
    Fit();
    return DPIDialog::ShowModal();
}

double TempRetract_Calibration_Dlg::bed_width() const
{
    if (const auto *bundle = wxGetApp().preset_bundle)
        return stringing_grid_bed_width(bundle->printers.get_edited_preset().config);
    return 270.;
}

bool TempRetract_Calibration_Dlg::read_params(Calib_Params &params, wxString *error) const
{
    bool ok = m_tiStartTemp->GetTextCtrl()->GetValue().ToDouble(&params.start);
    ok      = ok && m_tiEndTemp->GetTextCtrl()->GetValue().ToDouble(&params.end);
    ok      = ok && m_tiTempStep->GetTextCtrl()->GetValue().ToDouble(&params.step);
    ok      = ok && m_tiBandHeight->GetTextCtrl()->GetValue().ToDouble(&params.band_height);
    ok      = ok && m_tiRetractStart->GetTextCtrl()->GetValue().ToDouble(&params.retract_start);
    ok      = ok && m_tiRetractEnd->GetTextCtrl()->GetValue().ToDouble(&params.retract_end);
    ok      = ok && m_tiRetractStep->GetTextCtrl()->GetValue().ToDouble(&params.retract_step);
    params.fillet_base = m_cbFillet->GetValue();
    if (params.fillet_base) // the radius only matters (and is only checked) with the fillet on
        ok = ok && m_tiFilletRadius->GetTextCtrl()->GetValue().ToDouble(&params.fillet_radius);
    if (!ok) {
        if (error)
            *error = _L("Please input valid numbers.");
        return false;
    }
    params.band_count           = 0;
    params.retract_lengths.clear();
    params.print_labels         = m_cbLabels->GetValue();
    params.wait_for_temperature = m_cbWaitTemp->GetValue();
    params.disable_z_hop        = m_cbNoZHop->GetValue();
    params.mode                 = CalibMode::Calib_Temp_Retract_Grid;
    std::string err;
    if (!stringing_grid_params_valid(params, bed_width(), &err)) {
        if (error)
            *error = wxString::FromUTF8(err.c_str());
        return false;
    }
    return true;
}

void TempRetract_Calibration_Dlg::update_summary()
{
    Calib_Params params;
    wxString     err;
    if (!read_params(params, &err)) {
        m_stSummary->SetLabel(err);
        Layout();
        return;
    }
    const int cols  = stringing_grid_column_count(params);
    const int bands = stringing_grid_band_count(params);
    m_stSummary->SetLabel(wxString::Format(_L("%d columns × %d bands of %.0f mm  (max %d columns on this bed)"), cols, bands,
                                           params.band_height, std::min(17, stringing_grid_max_columns(bed_width()))));
    Layout();
}

void TempRetract_Calibration_Dlg::on_start(wxCommandEvent &event)
{
    wxString err;
    if (!read_params(m_params, &err)) {
        MessageDialog msg_dlg(nullptr, err, wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    if (Plater *plater = calib_plater())
        plater->calib_temp_retraction(m_params);
    EndModal(wxID_OK);
}

void TempRetract_Calibration_Dlg::on_dpi_changed(const wxRect &suggested_rect)
{
    this->Refresh();
    Fit();
}

// Input_Shaping_Freq_Test_Dlg
//

Input_Shaping_Freq_Test_Dlg::Input_Shaping_Freq_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Input shaping Frequency test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;
    const bool reprap_firmware = gcode_flavor_option && gcode_flavor_option->value == GCodeFlavor::gcfRepRapFirmware;

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Model selection
    auto labeled_box_model = new LabeledStaticBox(this, _L("Test model"));
    auto model_box = new wxStaticBoxSizer(labeled_box_model, wxHORIZONTAL);

    m_rbModel = new RadioGroup(this, { _L("Ringing Tower"), _L("Fast Tower") }, wxHORIZONTAL);
    model_box->Add(m_rbModel, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(model_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Input shaper type selection
    auto labeled_box_type = new LabeledStaticBox(this, _L("Input shaper type"));
    auto type_box = new wxStaticBoxSizer(labeled_box_type, wxVERTICAL);
    auto type_labels = make_shaper_type_labels();
    m_rbType = new RadioGroup(this, type_labels, wxVERTICAL, 3);
    type_box->Add(m_rbType, 0, wxALL | wxEXPAND, FromDIP(4));
    m_rbType->SetSelection(0);

    // Determine firmware-specific note
    wxString firmware_note = "Please ensure the selected type is compatible with your firmware version.";
    if (gcode_flavor_option) {
        switch (gcode_flavor_option->value) {
        case GCodeFlavor::gcfMarlinFirmware:
        case GCodeFlavor::gcfMarlinLegacy:
            firmware_note = "Marlin version => 2.1.2\nFixed-Time motion not yet implemented.";
            break;
        case GCodeFlavor::gcfKlipper:
            firmware_note = "Klipper version => 0.9.0";
            break;
        case GCodeFlavor::gcfRepRapFirmware:
            firmware_note = "RepRap firmware version => 3.4.0\nCheck your firmware documentation for supported shaper types.";
            break;
        default:
            break;
        }
    }

    auto type_note = new wxStaticText(this, wxID_ANY, firmware_note, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    type_note->SetForegroundColour(wxColour(128, 128, 128));
    type_box->Add(type_note, 0, wxALL, FromDIP(5));

    v_sizer->Add(type_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Settings
    wxString x_axis_str = reprap_firmware ? _L("Frequency (Start / End): ") : "X " + _L("Start / End") + ": ";
    wxString y_axis_str = "Y " + _L("Start / End") + ": ";
    int text_max = GetTextMax(this, std::vector<wxString>{x_axis_str, y_axis_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Frequency settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // X axis frequencies
    auto x_freq_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_x_text = new wxStaticText(this, wxID_ANY, x_axis_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiFreqStartX = new TextInput(this, std::to_string(15) , "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqStartX->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiFreqEndX   = new TextInput(this, std::to_string(110), "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqEndX->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    
    x_freq_sizer->Add(start_x_text  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    x_freq_sizer->Add(m_tiFreqStartX, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    x_freq_sizer->Add(m_tiFreqEndX  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(x_freq_sizer, 0, wxLEFT, FromDIP(3));

    // Y axis frequencies
    auto y_freq_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_y_text = new wxStaticText(this, wxID_ANY, y_axis_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiFreqStartY = new TextInput(this, std::to_string(15) , "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqStartY->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiFreqEndY =   new TextInput(this, std::to_string(110), "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqEndY->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));

    y_freq_sizer->Add(start_y_text  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    y_freq_sizer->Add(m_tiFreqStartY, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    y_freq_sizer->Add(m_tiFreqEndY  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(y_freq_sizer, 0, wxLEFT, FromDIP(3));

    if (reprap_firmware) {
        m_tiFreqStartY->GetTextCtrl()->SetValue(m_tiFreqStartX->GetTextCtrl()->GetValue());
        m_tiFreqEndY->GetTextCtrl()->SetValue(m_tiFreqEndX->GetTextCtrl()->GetValue());
        start_y_text->Hide();
        m_tiFreqStartY->Hide();
        m_tiFreqEndY->Hide();
        settings_sizer->Hide(y_freq_sizer);
        start_x_text->SetLabel(_L("Frequency (Start / End): "));
        m_tiFreqStartX->GetTextCtrl()->SetToolTip(_L("RepRap firmware uses the same frequency range for both axes."));
        m_tiFreqEndX->GetTextCtrl()->SetToolTip(_L("RepRap firmware uses the same frequency range for both axes."));
    }

    // Damping Factor
    wxString damping_factor_str = _L("Damp: ");
    auto damping_factor_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto damping_factor_text = new wxStaticText(this, wxID_ANY, damping_factor_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiDampingFactor = new TextInput(this, wxString::Format("%.3f", 0.15), "", "", wxDefaultPosition, ti_size);
    m_tiDampingFactor->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    
    damping_factor_sizer->Add(damping_factor_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    damping_factor_sizer->Add(m_tiDampingFactor  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(damping_factor_sizer, 0, wxLEFT, FromDIP(3));
    
    settings_sizer->AddSpacer(FromDIP(5));

    auto note_text = new wxStaticText(this, wxID_ANY, _L("Recommended: Set Damp to 0.\nThis will use the printer's default or saved value."), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    note_text->SetForegroundColour(wxColour(128, 128, 128));
    settings_sizer->Add(note_text, 0, wxALL, FromDIP(5));

    settings_sizer->AddSpacer(FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Input Shaping Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/input-shaping-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &Input_Shaping_Freq_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

Input_Shaping_Freq_Test_Dlg::~Input_Shaping_Freq_Test_Dlg() {
    // Disconnect Events
}

void Input_Shaping_Freq_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiFreqStartX->GetTextCtrl()->GetValue().ToDouble(&m_params.freqStartX);
    read_double = read_double && m_tiFreqEndX->GetTextCtrl()->GetValue().ToDouble(&m_params.freqEndX);

    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;
    const bool reprap_firmware = gcode_flavor_option && gcode_flavor_option->value == GCodeFlavor::gcfRepRapFirmware;

    if (!reprap_firmware) {
        read_double = read_double && m_tiFreqStartY->GetTextCtrl()->GetValue().ToDouble(&m_params.freqStartY);
        read_double = read_double && m_tiFreqEndY->GetTextCtrl()->GetValue().ToDouble(&m_params.freqEndY);
    } else {
        m_params.freqStartY = m_params.freqStartX;
        m_params.freqEndY   = m_params.freqEndX;
        m_tiFreqStartY->GetTextCtrl()->SetValue(m_tiFreqStartX->GetTextCtrl()->GetValue());
        m_tiFreqEndY->GetTextCtrl()->SetValue(m_tiFreqEndX->GetTextCtrl()->GetValue());
    }
    read_double = read_double && m_tiDampingFactor->GetTextCtrl()->GetValue().ToDouble(&m_params.start);

    if (!read_double ||
        m_params.freqStartX < 0 || m_params.freqEndX > 500 ||
        (!reprap_firmware && (m_params.freqStartY < 0 || m_params.freqEndY > 500)) ||
        m_params.freqStartX >= m_params.freqEndX ||
        (!reprap_firmware && m_params.freqStartY >= m_params.freqEndY)) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\n(0 < FreqStart < FreqEnd < 500)"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    if (m_params.start < 0 || m_params.start >= 1) {
        MessageDialog msg_dlg(nullptr, _L("Please input a valid damping factor (0 < Damping/zeta factor <= 1)"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    auto shaper_values = get_shaper_type_values();
    int type_selection = m_rbType->GetSelection();
    if (shaper_values.empty()) {
        m_params.shaper_type.clear();
    } else {
        if (type_selection < 0 || type_selection >= static_cast<int>(shaper_values.size()))
            type_selection = 0;
        m_params.shaper_type = shaper_values[static_cast<size_t>(type_selection)];
    }

    m_params.mode = CalibMode::Calib_Input_shaping_freq;
    
    // Set model type based on selection
    m_params.test_model = m_rbModel->GetSelection() == 0 ? 0 : 1; // 0 = Ringing Tower, 1 = Fast Tower
    
    if (Plater *plater = calib_plater())
        plater->calib_input_shaping_freq(m_params);
    EndModal(wxID_OK);
}

void Input_Shaping_Freq_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();
}

// Input_Shaping_Damp_Test_Dlg
//

Input_Shaping_Damp_Test_Dlg::Input_Shaping_Damp_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Input shaping Damp test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;
    const bool reprap_firmware = gcode_flavor_option && gcode_flavor_option->value == GCodeFlavor::gcfRepRapFirmware;

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Model selection
    auto labeled_box_model = new LabeledStaticBox(this, _L("Test model"));
    auto model_box = new wxStaticBoxSizer(labeled_box_model, wxHORIZONTAL);

    m_rbModel = new RadioGroup(this, { _L("Ringing Tower"), _L("Fast Tower") }, wxHORIZONTAL);
    model_box->Add(m_rbModel, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(model_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Input shaper type selection
    auto labeled_box_type = new LabeledStaticBox(this, _L("Input shaper type"));
    auto type_box = new wxStaticBoxSizer(labeled_box_type, wxVERTICAL);
    auto type_labels = make_shaper_type_labels();
    m_rbType = new RadioGroup(this, type_labels, wxVERTICAL, 3);
    type_box->Add(m_rbType, 0, wxALL | wxEXPAND, FromDIP(4));
    m_rbType->SetSelection(0);

    // Determine firmware-specific note
    wxString firmware_note = "Check firmware compatibility.";
    if (gcode_flavor_option) {
        switch (gcode_flavor_option->value) {
        case GCodeFlavor::gcfMarlinFirmware:
        case GCodeFlavor::gcfMarlinLegacy:
            firmware_note = "Marlin version => 2.1.2\nFixed-Time motion not yet implemented.";
            break;
        case GCodeFlavor::gcfKlipper:
            firmware_note = "Klipper version => 0.9.0";
            break;
        case GCodeFlavor::gcfRepRapFirmware:
            firmware_note = "RepRap firmware version => 3.4.0\nCheck your firmware documentation for supported shaper types.";
            break;
        default:
            break;
        }
    }

    auto type_note = new wxStaticText(this, wxID_ANY, firmware_note, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    type_note->SetForegroundColour(wxColour(128, 128, 128));
    type_box->Add(type_note, 0, wxALL, FromDIP(5));

    v_sizer->Add(type_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Settings
    wxString freq_str = reprap_firmware ? _L("Frequency: ") : _L("Frequency") + " X / Y: ";
    wxString damp_str = _L("Damp") + " " + _L("Start / End") + ": ";
    int text_max = GetTextMax(this, std::vector<wxString>{freq_str, damp_str});

    auto st_size = FromDIP(wxSize(text_max, -1));
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Frequency settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    auto freq_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto freq_text = new wxStaticText(this, wxID_ANY, freq_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiFreqX = new TextInput(this, std::to_string(30), "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqX->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiFreqY = new TextInput(this, std::to_string(30), "Hz", "", wxDefaultPosition, ti_size);
    m_tiFreqY->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    freq_sizer->Add(freq_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    freq_sizer->Add(m_tiFreqX, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    freq_sizer->Add(m_tiFreqY, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(freq_sizer, 0, wxLEFT, FromDIP(3));

    if (reprap_firmware) {
        m_tiFreqY->GetTextCtrl()->SetValue(m_tiFreqX->GetTextCtrl()->GetValue());
        m_tiFreqY->Hide();
        freq_text->SetLabel(freq_str);
        m_tiFreqX->GetTextCtrl()->SetToolTip(_L("RepRap firmware uses the same frequency for both axes."));
    }

    // Damping Factor Start and End
    auto damp_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto damp_text = new wxStaticText(this, wxID_ANY, damp_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiDampingFactorStart = new TextInput(this, wxString::Format("%.3f", 0.00), "", "", wxDefaultPosition, ti_size);
    m_tiDampingFactorStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    m_tiDampingFactorEnd   = new TextInput(this, wxString::Format("%.3f", 0.40), "", "", wxDefaultPosition, ti_size);
    m_tiDampingFactorEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    damp_sizer->Add(damp_text             , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    damp_sizer->Add(m_tiDampingFactorStart, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    damp_sizer->Add(m_tiDampingFactorEnd  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(damp_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    // Add a note to explain users to use their previously calculated frequency
    auto note_text = new wxStaticText(this, wxID_ANY, _L("Note: Use previously calculated frequencies."), wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    note_text->SetForegroundColour(wxColour(128, 128, 128));
    settings_sizer->Add(note_text, 0, wxALL, FromDIP(5));

    settings_sizer->AddSpacer(FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Input Shaping Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/input-shaping-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &Input_Shaping_Damp_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

Input_Shaping_Damp_Test_Dlg::~Input_Shaping_Damp_Test_Dlg() {
    // Disconnect Events
}

void Input_Shaping_Damp_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiFreqX->GetTextCtrl()->GetValue().ToDouble(&m_params.freqStartX);
    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;
    const bool reprap_firmware = gcode_flavor_option && gcode_flavor_option->value == GCodeFlavor::gcfRepRapFirmware;

    if (!reprap_firmware) {
        read_double = read_double && m_tiFreqY->GetTextCtrl()->GetValue().ToDouble(&m_params.freqStartY);
    } else {
        m_params.freqStartY = m_params.freqStartX;
        m_tiFreqY->GetTextCtrl()->SetValue(m_tiFreqX->GetTextCtrl()->GetValue());
    }
    read_double = read_double && m_tiDampingFactorStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiDampingFactorEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);

    if (!read_double ||
        m_params.freqStartX < 0 || m_params.freqStartX > 500 ||
        (!reprap_firmware && (m_params.freqStartY < 0 || m_params.freqStartY > 500))) {
        MessageDialog msg_dlg(nullptr, _L("Please input valid values:\n(0 < Freq < 500)"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    if (m_params.start < 0 || m_params.end > 1
        || m_params.start >= m_params.end) {
        MessageDialog msg_dlg(nullptr, _L("Please input a valid damping factor (0 <= DampingStart < DampingEnd <= 1)"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    auto shaper_values = get_shaper_type_values();
    int type_selection = m_rbType->GetSelection();
    if (shaper_values.empty()) {
        m_params.shaper_type.clear();
    } else {
        if (type_selection < 0 || type_selection >= static_cast<int>(shaper_values.size()))
            type_selection = 0;
        m_params.shaper_type = shaper_values[static_cast<size_t>(type_selection)];
    }

    m_params.mode = CalibMode::Calib_Input_shaping_damp;
    
    // Set model type based on selection
    m_params.test_model = m_rbModel->GetSelection() == 0 ? 0 : 1; // 0 = Ringing Tower, 1 = Fast Tower
    
    if (Plater *plater = calib_plater())
        plater->calib_input_shaping_damp(m_params);
    EndModal(wxID_OK);
}

void Input_Shaping_Damp_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();
}

// Cornering_Test_Dlg
//

Cornering_Test_Dlg::Cornering_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Cornering test"), wxDefaultPosition, parent->FromDIP(wxSize(-1, 280)), wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE); // make sure background color set for dialog
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    // Model selection
    auto labeled_box_model = new LabeledStaticBox(this, _L("Test model"));
    auto model_box = new wxStaticBoxSizer(labeled_box_model, wxHORIZONTAL);

    m_rbModel = new RadioGroup(this, { _L("Ringing Tower"), _L("Fast Tower"), _L("SCV-V2") }, wxHORIZONTAL);
    model_box->Add(m_rbModel, 0, wxALL | wxEXPAND, FromDIP(4));
    v_sizer->Add(model_box, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));

    // Settings
    wxString start_jd_str = _L("Start: ");
    wxString end_jd_str   = _L("End: ");

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Cornering settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    // Detect GCode Flavor and set appropriate values and units
    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;

    wxString start_value_str;
    wxString end_value_str;
    wxString units_str;

    if (gcode_flavor_option &&
        gcode_flavor_option->value == GCodeFlavor::gcfMarlinFirmware &&
        preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation") &&
        !preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation")->values.empty() &&
        preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation")->values[0] > 0) {
            // Using Junction Deviation (mm)
            start_value_str = wxString::Format("%.3f", 0.000);
            end_value_str   = wxString::Format("%.3f", 0.250);
            units_str = "mm";
        } else {
            // Using Classic Jerk (mm/s)
                start_value_str = wxString::Format("%.3f", 1.0);
                end_value_str   = wxString::Format("%.3f", 15.0);
                units_str = "mm/s";
        }

    auto ti_size = FromDIP(wxSize(120, -1));

    // Start and End cornering on same row
    auto cornering_row_sizer = new wxBoxSizer(wxHORIZONTAL);

    // Start cornering
    auto start_jd_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_jd_text = new wxStaticText(this, wxID_ANY, start_jd_str, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_tiJDStart = new TextInput(this, start_value_str, units_str, "", wxDefaultPosition, ti_size);
    m_tiJDStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    start_jd_sizer->Add(start_jd_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_jd_sizer->Add(m_tiJDStart  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    cornering_row_sizer->Add(start_jd_sizer, 0, wxLEFT, FromDIP(3));

    // End cornering
    auto end_jd_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_jd_text = new wxStaticText(this, wxID_ANY, end_jd_str, wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    m_tiJDEnd = new TextInput(this, end_value_str, units_str, "", wxDefaultPosition, ti_size);
    m_tiJDEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_jd_sizer->Add(end_jd_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
       end_jd_sizer->Add(m_tiJDEnd  , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    cornering_row_sizer->Add(end_jd_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->Add(cornering_row_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    // Add note about cornering based on GCode Flavor
    wxString note_msg = _L("Note: Lower values = sharper corners but slower speeds.\n");
    if (gcode_flavor_option) {
        switch (gcode_flavor_option->value) {
            case GCodeFlavor::gcfMarlinFirmware: {
                // Check if machine_max_junction_deviation is set and > 0
                const auto* max_jd_option = preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation");
                if (max_jd_option && !max_jd_option->values.empty() && max_jd_option->values[0] > 0) {
                    note_msg += _L("Marlin 2 Junction Deviation detected:\nTo test Classic Jerk, set 'Maximum Junction Deviation' in Motion ability to 0.");
                } else {
                    note_msg += _L("Marlin 2 Classic Jerk detected:\nTo test Junction Deviation, set 'Maximum Junction Deviation' in Motion ability to a value > 0.");
                }
                break;
            }
            case GCodeFlavor::gcfRepRapFirmware:
                note_msg += _L("RepRap detected: Jerk in mm/s.\nOrcaSlicer will convert the values to mm/min when necessary.");
                break;
            default:
                break;
        }
    }

    auto note_text = new wxStaticText(this, wxID_ANY, note_msg,
                                    wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    note_text->SetForegroundColour(wxColour(128, 128, 128));
    note_text->Wrap(FromDIP(300));
    settings_sizer->Add(note_text, 0, wxALL, FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto help_link = new wxHyperlinkCtrl(this, wxID_ANY, _L("Wiki Guide: Cornering Calibration"),
        "https://github.com/SoftFever/OrcaSlicer/wiki/cornering-calib");
    help_link->SetForegroundColour(wxColour("#1890FF"));
    v_sizer->Add(help_link, 0, wxALL, FromDIP(10));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns , 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &Cornering_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

Cornering_Test_Dlg::~Cornering_Test_Dlg() {
    // Disconnect Events
}

void Cornering_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiJDStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiJDEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);

    // Get max values based on GCode Flavor
    double max_end_value = 100.0;
    double warning_threshold = 20.0;
    const auto* preset_bundle = wxGetApp().preset_bundle;
    const auto* gcode_flavor_option = (preset_bundle != nullptr)
        ? preset_bundle->printers.get_edited_preset().config.option<ConfigOptionEnum<GCodeFlavor>>("gcode_flavor")
        : nullptr;

    if (gcode_flavor_option &&
        gcode_flavor_option->value == GCodeFlavor::gcfMarlinFirmware &&
        preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation") &&
        !preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation")->values.empty() &&
        preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("machine_max_junction_deviation")->values[0] > 0) {
            // Using Junction Deviation (mm)
            max_end_value = 1.0;
            warning_threshold = 0.3;
    }

    if (!read_double || m_params.start < 0 || m_params.end > max_end_value || m_params.start >= m_params.end) {
        wxString error_msg = wxString::Format(_L("Please input valid values:\n(0 <= Cornering <= %s)"), wxString::Format("%.3f", max_end_value));
        MessageDialog msg_dlg(nullptr, error_msg, wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    } else if (m_params.end > warning_threshold) {
        wxString warning_msg = wxString::Format(_L("NOTE: High values may cause Layer shift (>%s)"), wxString::Format("%.3f", warning_threshold));
        MessageDialog msg_dlg(nullptr, warning_msg, wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
    }

    m_params.mode = CalibMode::Calib_Cornering;

    // Set model type based on selection
    m_params.test_model = m_rbModel->GetSelection();

    if (Plater *plater = calib_plater())
        plater->Calib_Cornering(m_params);
    EndModal(wxID_OK);
}

void Cornering_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    this->Refresh();
    Fit();
}

// IroningFlow_Test_Dlg
//

IroningFlow_Test_Dlg::IroningFlow_Test_Dlg(wxWindow* parent, wxWindowID id, Plater* plater)
    : DPIDialog(parent, id, _L("Ironing flow test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE);
    SetForegroundColour(wxColour("#363636"));
    SetFont(Label::Body_14);

    wxBoxSizer* v_sizer = new wxBoxSizer(wxVERTICAL);
    SetSizer(v_sizer);

    wxString start_str  = _L("Minimum ironing flow: ");
    wxString end_str    = _L("Maximum ironing flow: ");
    wxString length_str = _L("Length: ");
    int text_max = GetTextMax(this, std::vector<wxString>{start_str, end_str, length_str});

    auto st_size = wxSize(text_max, -1);
    auto ti_size = FromDIP(wxSize(120, -1));

    LabeledStaticBox* stb = new LabeledStaticBox(this, _L("Settings"));
    wxStaticBoxSizer* settings_sizer = new wxStaticBoxSizer(stb, wxVERTICAL);

    settings_sizer->AddSpacer(FromDIP(5));

    auto start_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto start_text = new wxStaticText(this, wxID_ANY, start_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiStart = new TextInput(this, std::to_string(0), _L("%"), "", wxDefaultPosition, ti_size);
    m_tiStart->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    start_sizer->Add(start_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    start_sizer->Add(m_tiStart , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(start_sizer, 0, wxLEFT, FromDIP(3));

    auto end_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto end_text = new wxStaticText(this, wxID_ANY, end_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiEnd = new TextInput(this, std::to_string(70), _L("%"), "", wxDefaultPosition, ti_size);
    m_tiEnd->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    end_sizer->Add(end_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    end_sizer->Add(m_tiEnd , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(end_sizer, 0, wxLEFT, FromDIP(3));

    auto length_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto length_text = new wxStaticText(this, wxID_ANY, length_str, wxDefaultPosition, st_size, wxALIGN_LEFT);
    m_tiLength = new TextInput(this, std::to_string(140), _L("mm"), "", wxDefaultPosition, ti_size);
    m_tiLength->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
    length_sizer->Add(length_text, 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    length_sizer->Add(m_tiLength , 0, wxALL | wxALIGN_CENTER_VERTICAL, FromDIP(2));
    settings_sizer->Add(length_sizer, 0, wxLEFT, FromDIP(3));

    settings_sizer->AddSpacer(FromDIP(5));

    auto note_text = new wxStaticText(this, wxID_ANY,
        _L("The front band irons from the minimum flow on the left to the maximum on the right. A second band "
           "behind it ramps the other way so you can tell ironing flow from bed tilt: if the best-looking region "
           "is at the same flow % on both bands, trust that value. If they disagree, level the bed and reprint.\n\n"
           "The plate sits on extra solid layers so small bed height errors are less likely to show on the "
           "ironed surface. Run this after flow-ratio calibration. Check the result in reflected light: the "
           "optimum hides the surface lines without roughness from overextrusion. Lower values look matte; "
           "higher ones look glossier."),
        wxDefaultPosition, wxDefaultSize, wxALIGN_LEFT);
    note_text->SetForegroundColour(wxColour(128, 128, 128));
    note_text->Wrap(FromDIP(360));
    settings_sizer->Add(note_text, 0, wxALL, FromDIP(5));

    v_sizer->Add(settings_sizer, 0, wxTOP | wxRIGHT | wxLEFT | wxEXPAND, FromDIP(10));
    v_sizer->AddSpacer(FromDIP(5));

    auto dlg_btns = new DialogButtons(this, {"OK"});
    v_sizer->Add(dlg_btns, 0, wxEXPAND);

    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, &IroningFlow_Test_Dlg::on_start, this);

    wxGetApp().UpdateDlgDarkUI(this);

    Layout();
    Fit();
}

IroningFlow_Test_Dlg::~IroningFlow_Test_Dlg()
{
}

void IroningFlow_Test_Dlg::on_start(wxCommandEvent& event) {
    bool read_double = false;
    read_double = m_tiStart->GetTextCtrl()->GetValue().ToDouble(&m_params.start);
    read_double = read_double && m_tiEnd->GetTextCtrl()->GetValue().ToDouble(&m_params.end);
    // step holds the length of the ironed band
    read_double = read_double && m_tiLength->GetTextCtrl()->GetValue().ToDouble(&m_params.step);

    if (!read_double || m_params.start < 0 || m_params.end <= m_params.start || m_params.end > 100 || m_params.step < 10) {
        MessageDialog msg_dlg(this, _L("Please input valid values:\n0 <= minimum < maximum <= 100\nlength >= 10 mm"), wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    if (ironing_flow_calib_mark_step(m_params.start, m_params.end, m_params.step) == 0.) {
        // TRN: %1% is the minimum length of the ironed band, in mm.
        MessageDialog msg_dlg(this, format_wxstr(_L("Marks every 20%% would be less than 10 mm apart: use a length of at least %1% mm."),
                                                 int(std::ceil((m_params.end - m_params.start) / 2.))),
                              wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    // The band plus 5 mm at each end. In Y: two 15 mm bands and a 4 mm valley, then in front of them the
    // scale (2 mm marks, 1 mm gap, labels up to 15 mm long), a 1 mm gap, the dividing line (nozzle wide,
    // at least 0.5 mm) and the 7 mm name strip, as built by ironing_flow_calib_mesh().
    const double       length     = m_params.step + 10.;
    const double       line_width = std::max(0.5, wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter")->get_at(0));
    const double       depth      = 15. + 4. + 15. + (2. + 1. + 15.) + 1. + line_width + 7.;
    const BoundingBoxf bed    = get_extents(wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionPoints>("printable_area")->values);
    if (length > bed.size().x() - 10.) {
        // TRN: The placeholders are the length of the ironed band, the length of the whole test and the longest band that fits, in mm.
        MessageDialog msg_dlg(this, format_wxstr(_L("A band %1% mm long makes a test %2% mm long, which does not fit on the bed. Use at most %3% mm."),
                                                 int(m_params.step), int(length), int(bed.size().x() - 20.)),
                              wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }
    if (depth > bed.size().y() - 10.) {
        MessageDialog msg_dlg(this, _L("The two-band ironing flow test does not fit on the bed in Y. Use a printer with a deeper bed."),
                              wxEmptyString, wxICON_WARNING | wxOK);
        msg_dlg.ShowModal();
        return;
    }

    m_params.mode = CalibMode::Calib_Ironing_Flow;
    if (Plater *plater = calib_plater())
        plater->calib_ironing_flow(m_params);
    EndModal(wxID_OK);
}

void IroningFlow_Test_Dlg::on_dpi_changed(const wxRect& suggested_rect) {
    m_tiStart->Rescale();
    m_tiEnd->Rescale();
    m_tiLength->Rescale();
    GetSizer()->SetSizeHints(this);
    Refresh();
}

FirstLayer_Calibration_Dlg::FirstLayer_Calibration_Dlg(wxWindow* parent)
    : DPIDialog(parent, wxID_ANY, _L("First layer test"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);
    const int gap = FromDIP(8);

    auto* top  = new wxBoxSizer(wxVERTICAL);
    auto* grid = new wxFlexGridSizer(2, gap, FromDIP(12));
    auto  row  = [this, grid](const wxString& label, wxWindow* control, wxSizer* controls) {
        grid->Add(new ::Label(this, label), 0, wxALIGN_CENTER_VERTICAL);
        if (controls != nullptr)
            grid->Add(controls, 0, wxALIGN_CENTER_VERTICAL);
        else {
            grid->Add(control, 0, wxALIGN_CENTER_VERTICAL);
            control->SetName(label);
        }
    };
    auto range_row = [this, row, gap](const wxString& label, const wxString& unit, const wxString& tip) {
        Range range;
        auto* sizer = new wxBoxSizer(wxHORIZONTAL);
        auto  field = [this, &label, &unit, &tip, sizer, gap](const wxString& name) {
            auto* text = new ::Label(this, name);
            sizer->Add(text, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(4));
            auto* input = new TextInput(this, wxEmptyString, unit, "", wxDefaultPosition, wxSize(FromDIP(85), -1), wxTE_PROCESS_ENTER);
            input->GetTextCtrl()->SetValidator(wxTextValidator(wxFILTER_NUMERIC));
            input->SetToolTip(tip);
            input->SetName(label + " " + name);
            sizer->Add(input, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, gap);
            return input;
        };
        range.from = field(_L("Lowest"));
        range.to   = field(_L("Highest"));
        range.step = field(_L("Step size"));
        row(label, nullptr, sizer);
        return range;
    };
    m_z    = range_row(_L("Z offset"), _L("mm"), _L("One row of squares for each value. Lower prints closer to the plate."));
    m_flow = range_row(_L("First layer flow"), wxEmptyString,
                       _L("One column of squares for each value: the Bottom surface flow ratio. It changes the lines that fill a square, not "
                          "the wall around it."));

    const PresetBundle&    bundle      = *wxGetApp().preset_bundle;
    const ConfigOptionDef* pattern_def = print_config_def.get("bottom_surface_pattern");
    m_pattern = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(240), -1), 0, nullptr, wxCB_READONLY);
    const auto* current  = bundle.prints.get_edited_preset().config.option<ConfigOptionEnum<InfillPattern>>("bottom_surface_pattern");
    int         selected = 0;
    for (size_t i = 0; i < pattern_def->enum_values.size(); ++i) {
        const auto it = pattern_def->enum_keys_map->find(pattern_def->enum_values[i]);
        if (it == pattern_def->enum_keys_map->end())
            continue;
        if (current != nullptr && int(current->value) == it->second)
            selected = int(m_patterns.size());
        m_patterns.push_back(InfillPattern(it->second));
        m_pattern->Append(_(pattern_def->enum_labels[i]));
    }
    m_pattern->SetSelection(selected);
    row(_L("Bottom surface pattern"), m_pattern, nullptr);

    if (bundle.filament_presets.size() > 1) {
        m_filament = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(330), -1), 0, nullptr, wxCB_READONLY);
        for (size_t i = 0; i < bundle.filament_presets.size(); ++i)
            m_filament->Append(wxString::Format("%d: ", int(i) + 1) + from_u8(bundle.filament_presets[i]));
        m_filament->SetSelection(0);
        row(_L("Filament"), m_filament, nullptr);
    }
    top->Add(grid, 0, wxALL, FromDIP(15));

    m_error = new ::Label(this, Label::Head_14, wxEmptyString);
    m_error->SetForegroundColour(wxColour("#E14747"));
    top->Add(m_error, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(15));
    m_info = new ::Label(this, Label::Body_13, wxEmptyString);
    top->Add(m_info, 0, wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(15));

    auto* buttons = new DialogButtons(this, { "OK", "Cancel" });
    top->Add(buttons, 0, wxEXPAND);
    SetSizer(top);
    m_ok = buttons->GetOK();
    m_ok->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_start(); });
    buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

    const FirstLayerTestSetup now   = setup();
    const FirstLayerTestRange flows = first_layer_test_default_flows(now);
    m_flow.write(flows);
    m_z.write(first_layer_test_default_z_offsets(now, flows.to));

    for (const Range* range : { &m_z, &m_flow })
        for (TextInput* field : range->fields()) {
            wxTextCtrl* text = field->GetTextCtrl();
            text->Bind(wxEVT_TEXT, [this](wxCommandEvent& e) {
                e.Skip();
                m_snapped.clear();
                update();
            });
            text->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { on_start(); });
            text->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) {
                e.Skip();
                // OK snaps by itself, and then stays open so that the line is seen.
                if (e.GetWindow() != m_ok && IsShown() && snap())
                    update();
            });
        }
    m_pattern->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
        e.Skip();
        update();
    });
    if (m_filament != nullptr)
        m_filament->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            e.Skip();
            // The filaments have Z offsets of their own, so the limits move.
            m_snapped.clear();
            snap();
            update();
        });

    wxGetApp().UpdateDlgDarkUI(this);
    update();
    CenterOnParent();
}

void FirstLayer_Calibration_Dlg::on_dpi_changed(const wxRect&)
{
    for (const Range* range : { &m_z, &m_flow })
        for (TextInput* field : range->fields())
            field->Rescale();
    for (ComboBox* box : { m_pattern, m_filament })
        if (box != nullptr)
            box->Rescale();
    Fit();
    Refresh();
}

bool FirstLayer_Calibration_Dlg::Range::read(FirstLayerTestRange& range) const
{
    return read_number(from, range.from) && read_number(to, range.to) && read_number(step, range.step);
}

void FirstLayer_Calibration_Dlg::Range::write(const FirstLayerTestRange& range) const
{
    from->GetTextCtrl()->ChangeValue(wxString::FromCDouble(range.from, 2));
    to->GetTextCtrl()->ChangeValue(wxString::FromCDouble(range.to, 2));
    step->GetTextCtrl()->ChangeValue(wxString::FromCDouble(range.step, 2));
}

int FirstLayer_Calibration_Dlg::filament_slot() const { return m_filament != nullptr ? std::max(0, m_filament->GetSelection()) : 0; }

const DynamicPrintConfig& FirstLayer_Calibration_Dlg::filament_config() const
{
    return calibration_filament(*wxGetApp().preset_bundle, filament_slot()).config;
}

FirstLayerTestSetup FirstLayer_Calibration_Dlg::setup() const
{
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    return first_layer_test_setup(bundle.printers.get_edited_preset().config, bundle.prints.get_edited_preset().config, filament_config());
}

bool FirstLayer_Calibration_Dlg::snap()
{
    FirstLayerTestRange z, flow;
    if (!m_z.read(z) || !m_flow.read(flow))
        return false;
    wxString said;
    auto     clamp = [](double& value, double low, double high) {
        const double old = value;
        value            = std::clamp(value, low, high);
        return std::abs(value - old) > 1e-6;
    };
    const bool flow_from = clamp(flow.from, first_layer_test_min_flow, first_layer_test_max_flow);
    const bool flow_to   = clamp(flow.to, first_layer_test_min_flow, first_layer_test_max_flow);
    if (flow_from || flow_to)
        said = format_wxstr(_L("The flow was set back: this test goes from %1% to %2%."), wxString::FromCDouble(first_layer_test_min_flow, 2),
                            wxString::FromCDouble(first_layer_test_max_flow, 2));

    const FirstLayerTestSetup  now    = setup();
    const std::vector<double>  flows  = first_layer_test_values(flow);
    const FirstLayerTestLimits limits = first_layer_test_limits(now.layer_height, now.z_sum(), flows.empty() ? flow.to : flows.back());
    if (!limits.impossible()) {
        const double low = limits.lowest(), high = limits.highest();
        const bool   up   = z.from < low || z.to < low;
        const bool   down = z.from > high || z.to > high;
        clamp(z.from, low, high);
        clamp(z.to, low, high);
        auto add = [&said](const wxString& line) { said += (said.empty() ? wxString() : wxString("\n")) + line; };
        if (up && limits.rule == FirstLayerTestLimits::Rule::OverFill)
            add(format_wxstr(_L("Z offset set to %1% mm: lower would press too much plastic into the gap at a flow of %2%."),
                             wxString::FromCDouble(low, 2), wxString::FromCDouble(flows.empty() ? flow.to : flows.back(), 2)));
        else if (up && limits.rule == FirstLayerTestLimits::Rule::CommandedZ)
            add(format_wxstr(_L("Z offset set to %1% mm: the nozzle must stay at least %2% mm above the plate, your Z offsets included."),
                             wxString::FromCDouble(low, 2), wxString::FromCDouble(first_layer_test_min_z, 2)));
        else if (up && limits.rule == FirstLayerTestLimits::Rule::Depth)
            add(format_wxstr(_L("Z offset set to %1% mm: the test goes at most %2% mm lower than now."), wxString::FromCDouble(low, 2),
                             wxString::FromCDouble(first_layer_test_max_drop, 2)));
        else if (up)
            add(format_wxstr(_L("Z offset set to %1% mm: the test goes at most %2%%% of the first layer height lower than now."),
                             wxString::FromCDouble(low, 2), int(std::lround(first_layer_test_max_drop_share * 100.))));
        if (down)
            add(format_wxstr(_L("Z offset set to %1% mm, the highest this test prints."), wxString::FromCDouble(high, 2)));
    }
    if (said.empty())
        return false;
    m_z.write(z);
    m_flow.write(flow);
    m_snapped = said;
    return true;
}

void FirstLayer_Calibration_Dlg::update()
{
    const PresetBundle&       bundle   = *wxGetApp().preset_bundle;
    const DynamicPrintConfig& printer  = bundle.printers.get_edited_preset().config;
    const DynamicPrintConfig& process  = bundle.prints.get_edited_preset().config;
    const DynamicPrintConfig& filament = filament_config();
    const FirstLayerTestSetup now      = setup();
    auto                      number   = [](double value) { return wxString::FromCDouble(value, 2); };

    FirstLayerTestRange z, flow;
    const bool          readable = m_z.read(z) && m_flow.read(flow);
    const auto          rows     = first_layer_test_values(z);
    const auto          columns  = first_layer_test_values(flow);
    const auto          limits   = first_layer_test_limits(now.layer_height, now.z_sum(), columns.empty() ? first_layer_test_min_flow : columns.back());
    const auto          pattern  = m_patterns[size_t(std::max(0, m_pattern->GetSelection()))];
    m_test                       = readable ? plan_first_layer_test(now, z, flow, pattern, filament_slot() + 1) : FirstLayerTest();
    const FirstLayerTestLayout layout = first_layer_test_layout(m_test, first_layer_test_printable(printer));

    wxString error;
    if (limits.impossible())
        error = format_wxstr(_L("No test possible: with your Z offsets the first layer already prints at %1% mm."), number(now.layer_height + now.z_sum()));
    else if (!readable)
        error = _L("Enter a number in every field.");
    else if (z.to < z.from || flow.to < flow.from || (z.to > z.from && z.step < 0.01) || (flow.to > flow.from && flow.step < 0.01))
        error = _L("The lowest value must not be above the highest, and the step size must be at least 0.01.");
    else if (rows.empty() || columns.empty())
        error = format_wxstr(_L("At most %1% values each. Use a larger step or a smaller range."), first_layer_test_max_count);
    else if (m_test.valid() && !layout.fits())
        error = _L("The squares do not fit on the plate. Use fewer values.");
    m_ok->Enable(error.empty());
    if (!m_snapped.empty())
        error = m_snapped + (error.empty() ? wxString() : "\n" + error);

    wxString info;
    auto     line = [&info](const wxString& text) { info += (info.empty() ? wxString() : wxString("\n")) + text; };

    double fill_speed = 0.;
    if (const auto* opt = process.option<ConfigOptionFloats>("initial_layer_infill_speed"); opt != nullptr && !opt->values.empty())
        fill_speed = opt->values.front();
    const ConfigOptionDef* bed_def = print_config_def.get("curr_bed_type");
    const auto             bed     = std::find(bed_def->enum_values.begin(), bed_def->enum_values.end(), bundle.project_config.opt_serialize("curr_bed_type"));
    const wxString         plate   = bed == bed_def->enum_values.end() ? wxString() : _(bed_def->enum_labels[size_t(bed - bed_def->enum_values.begin())]) + ", ";
    line(format_wxstr(_L("First layer %1% mm, %2%%3% mm/s (from your settings)"), number(now.layer_height), plate, trimmed_number(fill_speed, 1)));

    if (m_test.valid() && layout.fits()) {
        double line_width = 0., density = 0.;
        if (const auto* opt = process.option<ConfigOptionFloatOrPercent>("initial_layer_line_width"))
            line_width = opt->get_abs_value(now.nozzle_diameter);
        if (line_width <= 0.)
            line_width = 1.125 * now.nozzle_diameter;
        if (const auto* opt = filament.option<ConfigOptionFloats>("filament_density"); opt != nullptr && !opt->values.empty())
            density = opt->values.front();
        double acceleration = 500.;
        if (const auto* opt = process.option<ConfigOptionFloats>("initial_layer_acceleration"); opt != nullptr && !opt->values.empty() && opt->values.front() > 0.)
            acceleration = opt->values.front();
        const FirstLayerTestEstimate takes = first_layer_test_estimate(m_test, layout, line_width, fill_speed, acceleration, density);
        line(format_wxstr(_L("%1% squares, %2% x %3% mm, about %4% min and %5% g (without heating and start G-code)"), m_test.rows() * m_test.columns(),
                          int(std::lround(layout.size.x())), int(std::lround(layout.size.y())), std::max(1, int(std::lround(takes.minutes))),
                          wxString::FromCDouble(takes.grams, 1)));
    }
    if (!limits.impossible() && !columns.empty())
        line(format_wxstr(_L("Lowest Z offset allowed here: %1% mm. 0 is how the printer prints now."), number(limits.lowest())));
    if (std::abs(now.z_sum()) > 1e-6)
        line(format_wxstr(_L("Your printer and filament already have a Z offset of %1% mm together. The test adds to it."), trimmed_number(now.z_sum(), 3)));
    if (const auto* opt = printer.option<ConfigOptionString>("machine_start_gcode"); opt != nullptr && start_gcode_moves_z(opt->value))
        line(_L("The printer's start G-code also shifts Z on some plates. The test adds to that too."));

    const int wrap = FromDIP(620);
    m_error->SetLabel(error);
    m_error->Wrap(wrap);
    m_error->Show(!error.empty());
    m_info->SetLabel(info);
    m_info->Wrap(wrap);
    Layout();
    Fit();
}

void FirstLayer_Calibration_Dlg::on_start()
{
    const bool snapped = snap();
    update();
    if (snapped || !m_ok->IsEnabled() || !m_test.valid())
        return;
    FirstLayerTestRange z, flow;
    if (!m_z.read(z) || !m_flow.read(flow))
        return;
    EndModal(wxID_OK);
    if (Plater* plater = calib_plater())
        plater->calib_first_layer(z, flow, m_test.pattern, m_test.filament);
}

}} // namespace Slic3r::GUI
