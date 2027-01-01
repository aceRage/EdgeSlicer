#include "PrintModePanel.hpp"

#include <algorithm>

#include <wx/sizer.h>
#include <wx/stattext.h>

#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/PrintMode.hpp"
#include "libslic3r/PrinterSectionLayout.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "Plater.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/RadioGroup.hpp"
#include "Widgets/StateColor.hpp"

namespace Slic3r { namespace GUI {

namespace {

// The radio buttons, in SovolSlicer's order.
constexpr PrintModeType PM_RADIO_MODES[] = { pmMirror, pmCopy, pmSingle, pmMulti };
constexpr int           PM_RADIO_COUNT   = 4;

int pm_radio_index(PrintModeType mode)
{
    for (int i = 0; i < PM_RADIO_COUNT; ++i)
        if (PM_RADIO_MODES[i] == mode)
            return i;
    return PM_RADIO_COUNT - 1;
}

// The colours of the row, as the nozzle strip under it takes them.
wxColour pm_text() { return StateColor::darkModeColorFor(wxColour("#262E30")); }
wxColour pm_secondary_text() { return StateColor::darkModeColorFor(wxColour("#6B6B6A")); }

// Tool 0 is the left nozzle, tools 1 and up the right nozzle's slots.
wxString pm_tool_label(int tool) { return tool <= 0 ? _L("Left nozzle") : wxString::Format(_L("Right %d"), tool); }

// What the row shows: the selected printer's support and counts, and the project's mode and tool (as stored).
struct PmModeView
{
    bool          support{ false };
    PrintModeType mode{ pmMulti };
    int           tool{ 0 };
    int           nozzles{ 1 };
    int           filaments{ 1 };
};

PmModeView pm_read_mode_view()
{
    PmModeView      v;
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return v;
    const DynamicPrintConfig &printer = bundle->printers.get_edited_preset().config;
    const ConfigOption       *support = printer.option("print_mode_support");
    v.support = support != nullptr && support->getBool();
    if (const auto *nozzles = printer.option<ConfigOptionFloats>("nozzle_diameter"); nozzles != nullptr)
        v.nozzles = std::max(1, int(nozzles->size()));
    v.filaments = std::max(1, int(bundle->filament_presets.size()));
    const DynamicPrintConfig &project = bundle->project_config;
    if (const ConfigOption *mode = project.option("print_mode"); mode != nullptr) {
        const int m = mode->getInt();
        if (m >= int(pmMulti) && m <= int(pmMirror))
            v.mode = PrintModeType(m);
    }
    if (const ConfigOption *tool = project.option("print_mode_tool"); tool != nullptr)
        v.tool = tool->getInt();
    return v;
}

bool pm_copy_or_mirror(PrintModeType mode) { return mode == pmCopy || mode == pmMirror; }

} // namespace

PrintModePanel::PrintModePanel(wxWindow *parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE)
{
    SetBackgroundColour(parent->GetBackgroundColour());

    auto *sizer = new wxBoxSizer(wxVERTICAL);

    // "Print mode  ( ) Mirror  ( ) Copy  ( ) Single  (o) Multi", its title lined up with the Bed type title.
    auto *mode_row = m_mode_row = new wxBoxSizer(wxHORIZONTAL);
    m_title        = new wxStaticText(this, wxID_ANY, _L("Print mode"));
    m_title->SetFont(Label::Body_14);
    m_title->SetToolTip(_L("Multi: every filament, with tool changes. Single: one nozzle or slot prints everything. "
                           "Copy: the left nozzle prints with filament 1 and the right nozzle prints a copy beside it. "
                           "Mirror: as Copy, the copy mirrored. Copy and Mirror keep the copy's part of the plate free."));
    m_modes = new RadioGroup(this, std::vector<wxString>{ _L("Mirror"), _L("Copy"), _L("Single"), _L("Multi") });
    m_modes->SetSelection(pm_radio_index(pmMulti));
    mode_row->Add(m_title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(PrinterSection::LABEL_GAP));
    mode_row->Add(m_modes, 0, wxALIGN_CENTER_VERTICAL);
    sizer->Add(mode_row, 0, wxEXPAND);

    // The nozzle / slot of Single, the copying slot of Copy and Mirror. Hidden in Multi.
    m_tool_row      = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTAB_TRAVERSAL | wxBORDER_NONE);
    m_tool_row->SetBackgroundColour(GetBackgroundColour());
    auto *tool_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_tool_title     = new wxStaticText(m_tool_row, wxID_ANY, _L("Nozzle / slot"));
    m_tool_title->SetFont(Label::Body_14);
    m_tools = new ComboBox(m_tool_row, wxID_ANY, wxEmptyString, wxDefaultPosition, { -1, SidebarProps::RowHeight(this) }, 0, nullptr, wxCB_READONLY);
    tool_sizer->Add(m_tool_title, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(PrinterSection::LABEL_GAP));
    tool_sizer->Add(m_tools, 1, wxEXPAND);
    m_tool_row->SetSizer(tool_sizer);
    m_tool_row->Hide();
    sizer->Add(m_tool_row, 0, wxEXPAND | wxTOP, FromDIP(4));

    // "Prints with: ...", which filament prints in the mode. Hidden in Multi.
    m_hint = new wxStaticText(this, wxID_ANY, wxEmptyString);
    m_hint->SetFont(Label::Body_12);
    m_hint->Hide();
    sizer->Add(m_hint, 0, wxTOP, FromDIP(PrinterSection::ROW_GAP));

    SetSizer(sizer);
    update_colours();

    // Both selections write the project after the control's own event is over: the write refreshes this row (the
    // tool list is rebuilt), which must not happen inside the control's handler.
    m_modes->Bind(wxEVT_COMMAND_RADIOBOX_SELECTED, [this](wxCommandEvent &evt) {
        if (m_syncing)
            return;
        const int index = evt.GetInt();
        CallAfter([this, index]() { on_mode_selected(index); });
    });
    // Not skipped: the Plater's own wxEVT_COMBOBOX handler (the plate type) must not see this combo.
    m_tools->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &) {
        if (m_syncing)
            return;
        const int index = m_tools->GetSelection();
        CallAfter([this, index]() { on_tool_selected(index); });
    });
}

bool PrintModePanel::refresh()
{
    const PmModeView v = pm_read_mode_view();
    std::string    shown = "hidden";
    if (v.support)
        shown = std::to_string(int(v.mode)) + "/" + std::to_string(v.tool) + "/" + std::to_string(v.nozzles) + "/" +
                std::to_string(v.filaments);
    if (shown == m_shown)
        return false;
    m_shown = shown;

    if (!v.support) {
        // Every other printer: no row at all. The project keeps its mode; resolve_print_mode() makes it Multi.
        if (!IsShown())
            return false;
        Hide();
        return true;
    }

    m_syncing = true;
    // Copy and Mirror need the right nozzle.
    m_modes->SetItemEnabled(pm_radio_index(pmMirror), v.nozzles > 1);
    m_modes->SetItemEnabled(pm_radio_index(pmCopy), v.nozzles > 1);
    m_modes->SetSelection(pm_radio_index(v.mode));

    // The tool picker: Single lists the left nozzle and each right slot that has a filament; Copy and Mirror list the
    // right slots (a slot without a filament heats with filament 1's preset, PrintMode.hpp).
    m_tools->Clear();
    m_tool_values.clear();
    int tool = v.tool;
    if (v.mode == pmSingle) {
        m_tool_title->SetLabel(_L("Nozzle / slot"));
        for (int t = 0; t < v.nozzles && t < v.filaments; ++t) {
            m_tools->Append(pm_tool_label(t));
            m_tool_values.push_back(t);
        }
    } else if (pm_copy_or_mirror(v.mode)) {
        m_tool_title->SetLabel(_L("Copy on"));
        tool = std::max(1, tool);
        for (int t = 1; t < v.nozzles; ++t) {
            m_tools->Append(pm_tool_label(t));
            m_tool_values.push_back(t);
        }
    }
    const auto it = std::find(m_tool_values.begin(), m_tool_values.end(), tool);
    if (it != m_tool_values.end())
        m_tools->SetSelection(int(it - m_tool_values.begin()));
    else
        m_tools->SetValue(wxEmptyString); // Clear() keeps the old text; a tool not in the list shows none
    m_tool_row->Show(v.mode != pmMulti);

    // Which filament prints.
    wxString hint;
    switch (v.mode) {
    case pmSingle:
        if (tool < 0 || tool >= v.nozzles || tool >= v.filaments)
            hint = wxString::Format(_L("Filament %d is not in the project: pick another nozzle / slot."), tool + 1);
        else if (tool == 0)
            hint = _L("Prints with: Left nozzle (filament 1) only");
        else
            hint = wxString::Format(_L("Prints with: Right %d (filament %d) only"), tool, tool + 1);
        break;
    case pmCopy: hint = wxString::Format(_L("Prints with: Left nozzle (filament 1); copy on Right %d"), tool); break;
    case pmMirror: hint = wxString::Format(_L("Prints with: Left nozzle (filament 1); mirrored copy on Right %d"), tool); break;
    default: break;
    }
    m_hint_text = hint;
    m_hint_wrap = 0;
    int wrap = GetParent() != nullptr ? GetParent()->GetClientSize().GetWidth() - FromDIP(2 * PrinterSection::SIDE_MARGIN) : 0;
    if (wrap < FromDIP(150))
        wrap = FromDIP(300);
    fit_width(wrap);
    m_hint->Show(!hint.empty());
    m_syncing = false;

    update_colours();
    Show();
    Layout();
    return true;
}

void PrintModePanel::fit_width(int width)
{
    const int beside = m_title->GetBestSize().x + FromDIP(PrinterSection::LABEL_GAP) + m_modes->GetBestSize().x;
    m_mode_row->SetOrientation(beside > width ? wxVERTICAL : wxHORIZONTAL);
    if (width == m_hint_wrap)
        return;
    m_hint_wrap = width;
    m_hint->SetLabel(m_hint_text);
    m_hint->Wrap(width);
}

int PrintModePanel::min_width() const
{
    return std::max(m_modes->GetBestSize().x, m_tool_title->GetBestSize().x + FromDIP(PrinterSection::LABEL_GAP) + 10 * wxGetApp().room_em_unit());
}

void PrintModePanel::on_mode_selected(int index)
{
    if (index < 0 || index >= PM_RADIO_COUNT)
        return;
    const PmModeView      v    = pm_read_mode_view();
    const PrintModeType mode = PM_RADIO_MODES[index];
    if (!v.support || mode == v.mode)
        return;
    // Owner decision taken on their behalf: Single starts on the left nozzle; Copy and Mirror keep a right slot already
    // chosen, else Right 1; Multi keeps the stored tool (it ignores it).
    int tool = v.tool;
    if (mode == pmSingle)
        tool = 0;
    else if (pm_copy_or_mirror(mode))
        tool = tool >= 1 && tool < v.nozzles ? tool : 1;
    apply(int(mode), tool);
}

void PrintModePanel::on_tool_selected(int index)
{
    if (index < 0 || index >= int(m_tool_values.size()))
        return;
    const PmModeView v = pm_read_mode_view();
    if (!v.support || v.mode == pmMulti || m_tool_values[size_t(index)] == v.tool)
        return;
    apply(int(v.mode), m_tool_values[size_t(index)]);
}

void PrintModePanel::apply(int mode, int tool)
{
    PresetBundle *bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return;
    DynamicPrintConfig &project = bundle->project_config;
    project.set_key_value("print_mode", new ConfigOptionEnum<PrintModeType>(PrintModeType(mode)));
    project.set_key_value("print_mode_tool", new ConfigOptionInt(tool));
    // The plate (Copy / Mirror exclusion area), the slice, the dirty state and this row follow.
    if (Plater *plater = wxGetApp().plater(); plater != nullptr)
        plater->on_print_mode_changed();
    else
        refresh();
}

void PrintModePanel::update_colours()
{
    const wxColour bg = GetParent() != nullptr ? GetParent()->GetBackgroundColour() : GetBackgroundColour();
    SetBackgroundColour(bg);
    m_tool_row->SetBackgroundColour(bg);
    m_title->SetForegroundColour(pm_text());
    m_tool_title->SetForegroundColour(pm_text());
    m_hint->SetForegroundColour(pm_secondary_text());
    // RadioGroup copies its parent's background once, when it is made: follow the theme here.
    m_modes->SetBackgroundColour(bg);
    for (wxWindow *child : m_modes->GetChildren()) {
        if (auto *label = dynamic_cast<Button *>(child); label != nullptr) {
            label->SetBackgroundColor(bg);
            label->SetTextColor(StateColor(std::pair<wxColour, int>(pm_secondary_text(), int(StateColor::Disabled)),
                                           std::pair<wxColour, int>(pm_text(), int(StateColor::Enabled))));
        } else
            child->SetBackgroundColour(bg);
    }
    Refresh();
}

void PrintModePanel::sys_color_changed()
{
    update_colours();
    m_tools->Rescale();
}

void PrintModePanel::msw_rescale()
{
    m_tools->Rescale();
    m_tools->SetMinSize({ -1, SidebarProps::RowHeight(this) });
    Layout();
}

}} // namespace Slic3r::GUI
