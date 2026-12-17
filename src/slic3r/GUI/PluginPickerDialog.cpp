#include "PluginPickerDialog.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"

#include <boost/log/trivial.hpp>

#include <wx/sizer.h>
#include <wx/stattext.h>

namespace Slic3r { namespace GUI {

PluginPickerDialog::PluginPickerDialog(wxWindow* parent, const wxString& type_label, std::vector<plugin_picker::Choice> choices)
    : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY,
                wxString::Format(_L("Select %s Plugin"), type_label), wxDefaultPosition, wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    , m_choices(std::move(choices))
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);

    const bool has_choices = !m_choices.empty();

    auto* top_sizer = new wxBoxSizer(wxVERTICAL);
    auto* info_text = new ::Label(this, Label::Body_14, wxString::Format(_L("Choose a %s plugin from the list below."), type_label));
    top_sizer->Add(info_text, 0, wxALL | wxEXPAND, FromDIP(10));

    m_choice = new ComboBox(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(360), -1), 0, nullptr, wxCB_READONLY);
    for (const plugin_picker::Choice& choice : m_choices)
        m_choice->Append(from_u8(choice.label));
    if (has_choices) {
        m_choice->SetSelection(0);
        m_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& evt) { update_description(evt.GetSelection()); });
    } else {
        m_choice->Enable(false);
    }
    top_sizer->Add(m_choice, 0, wxLEFT | wxRIGHT | wxEXPAND, FromDIP(10));

    m_description = new ::Label(this, Label::Body_14, wxEmptyString);
    top_sizer->Add(m_description, 0, wxALL | wxEXPAND, FromDIP(10));
    if (has_choices)
        update_description(0);
    else
        m_description->SetLabel(_L("No plugins found for this type."));

    auto dlg_btns = new DialogButtons(this, {"OK", "Cancel"});
    dlg_btns->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    dlg_btns->GetOK()->Enable(has_choices);
    dlg_btns->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
    top_sizer->Add(dlg_btns, 0, wxEXPAND);

    SetSizerAndFit(top_sizer);
    wxGetApp().UpdateDlgDarkUI(this);
    CenterOnParent();
}

plugin_picker::Choice PluginPickerDialog::selected() const
{
    if (m_choice == nullptr || !m_choice->IsEnabled())
        return {};
    const int sel = m_choice->GetSelection();
    if (sel < 0 || static_cast<size_t>(sel) >= m_choices.size())
        return {};
    return m_choices[static_cast<size_t>(sel)];
}

void PluginPickerDialog::update_description(int selection)
{
    if (m_description == nullptr)
        return;
    if (selection < 0 || static_cast<size_t>(selection) >= m_choices.size()) {
        m_description->SetLabel(wxEmptyString);
        return;
    }
    const plugin_picker::Choice& choice = m_choices[static_cast<size_t>(selection)];
    m_description->SetLabel(wxString::Format(_L("Provided by: %s"), from_u8(choice.description)));
    m_description->Wrap(FromDIP(360));
    Layout();
}

std::string pick_plugin_capability(wxWindow* parent, const ConfigOptionDef& opt, const std::vector<std::string>& selected)
{
    const PluginCapabilityType type = plugin_capability_type_from_string(opt.plugin_type);
    if (type == PluginCapabilityType::Unknown) {
        MessageDialog dlg(parent, _L("This setting does not name a known plugin capability type."), _L("Plugin Selection"), wxOK | wxICON_WARNING);
        dlg.ShowModal();
        return {};
    }

    std::vector<plugin_picker::Choice> choices = plugin_picker::choices_for(plugin_picker::rows_from_plugin_manager(), type, selected);
    if (choices.empty()) {
        MessageDialog dlg(parent,
                          _L("No other installed and enabled plugin provides this capability.\n"
                             "Install or enable one in Home > Plugins, then try again."),
                          _L("Plugin Selection"), wxOK | wxICON_INFORMATION);
        dlg.ShowModal();
        return {};
    }

    PluginPickerDialog dlg(parent, from_u8(opt.plugin_type), std::move(choices));
    if (dlg.ShowModal() != wxID_OK)
        return {};
    const plugin_picker::Choice choice = dlg.selected();
    if (choice.name.empty())
        return {};
    // Only the bare capability name is stored; the "name;uuid;capability" manifest entry is derived
    // from it (ConfigBase::update_plugin_manifest / save_to_json).
    BOOST_LOG_TRIVIAL(info) << "Plugin picker: " << opt.opt_key << " <- capability '" << choice.name << "' of " << choice.plugin_key;
    return choice.name;
}

}} // namespace Slic3r::GUI
