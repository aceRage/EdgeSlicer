#include "Preferences.hpp"
#include "OptionsGroup.hpp"
#include "GUI_App.hpp"
#include "GUI_Colors.hpp"
#include "GCodeViewer.hpp"
#include "Gizmos/GLGizmoBase.hpp"
#include "3DBed.hpp"
#include "SelectionHighlightStyle.hpp"
#include "CostsDialog.hpp"
#include "MainFrame.hpp"
#include "ParamsPanel.hpp"
#include "Plater.hpp"
#include "GLCanvas3D.hpp"
#include "FreeCADBridge.hpp"
#include "NotificationManager.hpp"
#include "MsgDialog.hpp"
#include "Theme.hpp"
#include "Widgets/TextSize.hpp"
#include "PresetMirror.hpp"
#include "I18N.hpp"
#include "GUI.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/InfillVibration.hpp"
#include "libslic3r/MemoryMode.hpp"
#include "libslic3r/RealisticEnvMaps.hpp"
#include "libslic3r/Utils.hpp"
#include <boost/filesystem/path.hpp>
#include <cmath>
#include <wx/language.h>
#include <wx/notebook.h>
#include "Notebook.hpp"
#include "OG_CustomCtrl.hpp"
#include "wx/graphics.h"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/RadioBox.hpp"
#include "Widgets/TextInput.hpp"
#include <wx/listimpl.cpp>
#include <wx/display.h>
#include <wx/hyperlink.h>
#include <wx/wrapsizer.h>
#include <wx/wupdlock.h>
#include <algorithm>
#include <map>
#include <memory>

#include "sentry_wrapper/SentryWrapper.hpp"
#include "SSWCP.hpp"
#include "HomePanel.hpp"
#include "HomeVaults.hpp"
#include "ZipCleanup.hpp"
#ifdef EDGE_PYTHON_PLUGINS
#include "PluginImportCleanup.hpp"
#include "PersonOnly.hpp"
#include "PluginSandboxDialog.hpp"
#include "slic3r/plugin/PluginPreferences.hpp"
#include "slic3r/plugin/ipc/PluginSandbox.hpp"
#endif
#include "format.hpp"
#include "libslic3r/ZipOpen.hpp"
#include "libslic3r/ZipWorkCleaner.hpp"
#include "ModelBrowserPanel.hpp"
#include "LayerlingPanel.hpp"
#include "WebViewDialog.hpp"
#include "slic3r/Utils/DiscordPresence.hpp"

#ifdef __WINDOWS__
#ifdef _MSW_DARK_MODE
#include "dark_mode.hpp"
#endif // _MSW_DARK_MODE
#endif //__WINDOWS__

namespace Slic3r { namespace GUI {

WX_DEFINE_LIST(RadioSelectorList);
wxDEFINE_EVENT(EVT_PREFERENCES_SELECT_TAB, wxCommandEvent);


class MyscrolledWindow : public wxScrolledWindow {
public:
    MyscrolledWindow(wxWindow* parent,
        wxWindowID id = wxID_ANY,
        const wxPoint& pos = wxDefaultPosition,
        const wxSize& size = wxDefaultSize,
        long style = wxVSCROLL) : wxScrolledWindow(parent, id, pos, size, style) {}

    bool ShouldScrollToChildOnFocus(wxWindow* child) override { return false; }
};


wxBoxSizer *PreferencesDialog::create_item_title(wxString title, wxWindow *parent, wxString tooltip)
{
    wxBoxSizer *m_sizer_title = new wxBoxSizer(wxHORIZONTAL);

    auto m_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    m_title->SetForegroundColour(DESIGN_GRAY800_COLOR);
    m_title->SetFont(::Label::Head_13);
    m_title->Wrap(-1);
    //m_title->SetToolTip(tooltip);

    auto m_line = new wxPanel(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
    m_line->SetBackgroundColour(DESIGN_GRAY400_COLOR);

    m_sizer_title->Add(m_title, 0, wxALIGN_CENTER | wxALL, 3);
    m_sizer_title->Add(0, 0, 0,  wxLEFT, 9);
    //m_sizer_title->Add(m_line, 0, wxEXPAND, 0);
    wxBoxSizer *sizer_line = new wxBoxSizer(wxVERTICAL);
    sizer_line->Add( m_line, 0, wxEXPAND, 0 );
    m_sizer_title->Add( sizer_line, 1, wxALIGN_CENTER, 0 );
    //m_sizer_title->Add( 0, 0, 0, wxEXPAND|wxLEFT, 80 );

    return m_sizer_title;
}

std::tuple<wxBoxSizer*, ComboBox*> PreferencesDialog::create_item_combobox_base(wxString title, wxWindow* parent, wxString tooltip, std::string param, std::vector<wxString> vlist, unsigned int current_index)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_LARGE_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);
    combobox->GetDropDown().SetFont(::Label::Body_13);

    std::vector<wxString>::iterator iter;
    for (iter = vlist.begin(); iter != vlist.end(); iter++) {
        combobox->Append(*iter);
    }

    combobox->SetSelection(current_index);

    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    return {m_sizer_combox, combobox};
}

wxBoxSizer* PreferencesDialog::create_item_combobox(wxString title, wxWindow* parent, wxString tooltip, std::string param, std::vector<wxString> vlist)
{
    unsigned int current_index = 0;

    auto current_setting = app_config->get(param);
    if (!current_setting.empty()) {
        current_index = atoi(current_setting.c_str());
    }

    auto [sizer, combobox] = create_item_combobox_base(title, parent, tooltip, param, vlist, current_index);

    //// save config
    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param](wxCommandEvent& e) {
        app_config->set(param, std::to_string(e.GetSelection()));
        e.Skip();
    });

    return sizer;
}

wxBoxSizer *PreferencesDialog::create_item_combobox(wxString title, wxWindow *parent, wxString tooltip, std::string param, std::vector<wxString> vlist, std::vector<std::string> config_name_index)
{
    assert(vlist.size() == config_name_index.size());
    unsigned int current_index = 0;

    auto current_setting = app_config->get(param);
    if (!current_setting.empty()) {
        auto compare  = [current_setting](string possible_setting) { return current_setting == possible_setting; };
        auto iterator = find_if(config_name_index.begin(), config_name_index.end(), compare);
        // Orca #13538: an unknown stored value keeps the first entry instead of indexing past the list.
        if (iterator != config_name_index.end())
            current_index = static_cast<unsigned int>(iterator - config_name_index.begin());
    }

    auto [sizer, combobox] = create_item_combobox_base(title, parent, tooltip, param, vlist, current_index);

    //// save config
    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, config_name_index](wxCommandEvent& e) {
        app_config->set(param, config_name_index[e.GetSelection()]);
        if (param == TextSize::CONFIG_KEY)
            CallAfter([this]() { offer_text_size_restart(); }); // after the drop-down has closed
        if (param == SETTING_SETTINGS_PAGES) {
            // After the drop-down list has closed.
            wxGetApp().CallAfter([]() {
                if (ParamsPanel *params = wxGetApp().params_panel(); params != nullptr)
                    params->update_page_strips();
            });
        }
        if (param == "ui_color_set") {
            set_ui_color_set(app_config->get(param));
            sync_ui_color_legacy();
            GLGizmoBase::load_render_colors();
            Bed3D::load_render_colors();
            if (Plater* plater = wxGetApp().plater()) {
                if (GLCanvas3D* canvas = plater->get_view3D_canvas3D()) {
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
                if (GLCanvas3D* canvas = plater->get_preview_canvas3D()) {
                    canvas->get_gcode_viewer().update_ranges_colors();
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
                if (GLCanvas3D* canvas = plater->get_assmeble_canvas3D()) {
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
            }
        }
        e.Skip();
    });

    return sizer;
}

void PreferencesDialog::offer_text_size_restart()
{
    // Every window holds copies of the fonts and sizes it was built with, so the text size is read once at start.
    const std::string chosen = app_config->get(TextSize::CONFIG_KEY);
    if (chosen == std::to_string(TextSize::percent()))
        return;
    RichMessageDialog ask(this,
                          wxString::Format(_L("A text size of %s%% shows after a restart: restart EdgeSlicer now?"), from_u8(chosen)) + "\n" +
                              _L("If the project has unsaved changes you will be asked to save it first."),
                          _L("Text size"), wxYES_NO | wxICON_QUESTION);
    ask.SetYesNoLabels(_L("Restart now"), _L("Later"));
    if (ask.ShowModal() != wxID_YES)
        return;
    // As on the Themes page: this dialog is modal, so close it first. The main window then closes the normal way.
    Close();
    wxGetApp().request_relaunch();
}

wxBoxSizer *PreferencesDialog::create_item_language_combobox(
    wxString title, wxWindow *parent, wxString tooltip, int padding_left, std::string param, std::vector<const wxLanguageInfo *> vlist)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);


    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_LARGE_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);
    combobox->GetDropDown().SetFont(::Label::Body_13);
    auto language = app_config->get(param);
    m_current_language_selected = -1;
    std::vector<wxString>::iterator iter;
    for (size_t i = 0; i < vlist.size(); ++i) {
        auto language_name = vlist[i]->Description;

        if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CHINESE_SIMPLIFIED)) {
            language_name = wxString::FromUTF8("\xe4\xb8\xad\xe6\x96\x87\x28\xe7\xae\x80\xe4\xbd\x93\x29");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CHINESE)) {
            language_name = wxString::FromUTF8("\xe4\xb8\xad\xe6\x96\x87\x28\xe7\xb9\x81\xe4\xbd\x93\x29");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_SPANISH)) {
            language_name = wxString::FromUTF8("\x45\x73\x70\x61\xc3\xb1\x6f\x6c");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_GERMAN)) {
            language_name = wxString::FromUTF8("Deutsch");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CZECH)) {
            language_name = wxString::FromUTF8("Czech");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_SWEDISH)) {
            language_name = wxString::FromUTF8("\x53\x76\x65\x6e\x73\x6b\x61"); //Svenska
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_DUTCH)) {
            language_name = wxString::FromUTF8("Nederlands");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_FRENCH)) {
            language_name = wxString::FromUTF8("\x46\x72\x61\x6E\xC3\xA7\x61\x69\x73");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_HUNGARIAN)) {
            language_name = wxString::FromUTF8("Magyar");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_JAPANESE)) {
            language_name = wxString::FromUTF8("\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_ITALIAN)) {
            language_name = wxString::FromUTF8("\x69\x74\x61\x6c\x69\x61\x6e\x6f");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_KOREAN)) {
            language_name = wxString::FromUTF8("\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_RUSSIAN)) {
            language_name = wxString::FromUTF8("\xd0\xa0\xd1\x83\xd1\x81\xd1\x81\xd0\xba\xd0\xb8\xd0\xb9");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_UKRAINIAN)) {
            language_name = wxString::FromUTF8("Ukrainian");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_TURKISH)) {
            language_name = wxString::FromUTF8("Turkish");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_POLISH)) {
            language_name = wxString::FromUTF8("Polski");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_CATALAN)) {
            language_name = wxString::FromUTF8("Catalan");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_PORTUGUESE_BRAZILIAN)) {
            language_name = wxString::FromUTF8("Português (Brasil)");
        }
        else if (vlist[i] == wxLocale::GetLanguageInfo(wxLANGUAGE_LITHUANIAN)) {
            language_name = wxString::FromUTF8("Lietuvių");
        }

        if (app_config->get(param) == vlist[i]->CanonicalName) {
            m_current_language_selected = i;
        }
        combobox->Append(language_name);
    }
    if (m_current_language_selected == -1 && language.size() >= 5) {
        language = language.substr(0, 2);
        for (size_t i = 0; i < vlist.size(); ++i) {
            if (vlist[i]->CanonicalName.StartsWith(language)) {
                m_current_language_selected = i;
                break;
            }
        }
    }
    combobox->SetSelection(m_current_language_selected);

    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    combobox->Bind(wxEVT_LEFT_DOWN, [this, combobox](wxMouseEvent &e) {
        m_current_language_selected = combobox->GetSelection();
        e.Skip();
    });

    combobox->Bind(wxEVT_COMBOBOX, [this, param, vlist, combobox](wxCommandEvent &e) {
        if (combobox->GetSelection() == m_current_language_selected)
            return;

        if (e.GetString().mb_str() != app_config->get(param)) {
            {
                //check if the project has changed
                if (wxGetApp().plater()->is_project_dirty()) {
                    auto result = MessageDialog(static_cast<wxWindow*>(this), _L("The current project has unsaved changes, save it before continue?"),
                        wxString(SLIC3R_APP_FULL_NAME) + " - " + _L("Save"), wxYES_NO | wxCANCEL | wxYES_DEFAULT | wxCENTRE).ShowModal();

                    if (result == wxID_YES) {
                        wxGetApp().plater()->save_project();
                    }
                }


                // the dialog needs to be destroyed before the call to switch_language()
                // or sometimes the application crashes into wxDialogBase() destructor
                // so we put it into an inner scope
                MessageDialog msg_wingow(nullptr, _L("Switching the language requires application restart.\n") + "\n" + _L("Do you want to continue?"),
                                         _L("Language selection"), wxICON_QUESTION | wxOK | wxCANCEL);
                if (msg_wingow.ShowModal() == wxID_CANCEL) {
                    combobox->SetSelection(m_current_language_selected);
                    return;
                }
            }

            auto check = [this](bool yes_or_no) {
                // if (yes_or_no)
                //    return true;
                int act_btns = ActionButtons::SAVE;
                return wxGetApp().check_and_keep_current_preset_changes(_L("Switching application language"),
                                                                        _L("Switching application language while some presets are modified."), act_btns);
            };

            m_current_language_selected = combobox->GetSelection();
            if (m_current_language_selected >= 0 && m_current_language_selected < vlist.size()) {
                m_pending_language = vlist[m_current_language_selected]->CanonicalName.ToUTF8().data();
                m_recreate_GUI = true;

                // The custom dropdown is still unwinding its selection event when this
                // handler runs. Ending the modal dialog now can destroy the dialog and
                // dropdown before their event handlers finish. GUI_App::open_preferences()
                // applies the language change after this stack dialog is destroyed.
                CallAfter([this]() {
                    EndModal(wxID_OK);
                });
            }
        }

        e.Skip();
    });

    return m_sizer_combox;
}

wxBoxSizer *PreferencesDialog::create_item_region_combobox(wxString title, wxWindow *parent, wxString tooltip, std::vector<wxString> vlist)
{
    std::vector<wxString> local_regions = {"Asia-Pacific", "Chinese Mainland", "Europe", "North America", "Others"};

    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_LARGE_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);
    combobox->GetDropDown().SetFont(::Label::Body_13);
    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    std::vector<wxString>::iterator iter;
    for (iter = vlist.begin(); iter != vlist.end(); iter++) { combobox->Append(*iter); }

    AppConfig * config       = GUI::wxGetApp().app_config;

    int         current_region = 0;
    if (!config->get("region").empty()) {
        std::string country_code = config->get("region");
        for (auto i = 0; i < vlist.size(); i++) {
            if (local_regions[i].ToStdString() == country_code) {
                combobox->SetSelection(i);
                current_region = i;
            }
        }
    }

    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, combobox, current_region, local_regions](wxCommandEvent &e) {
        auto region_index = e.GetSelection();
        auto region       = local_regions[region_index];

        // snapmaker
        AppConfig* config = GUI::wxGetApp().app_config;
        combobox->SetSelection(region_index);
        auto info = wxGetApp().sm_get_userinfo();
        if (info && info->is_user_login()) {
            MessageDialog msg_wingow(this, _L("Changing the region will log out your account and restart.\n") + "\n" + _L("Do you want to continue?"),
                                     _L("Region selection"), wxICON_QUESTION | wxOK | wxCANCEL);

            if (msg_wingow.ShowModal() == wxID_CANCEL) {
                combobox->SetSelection(current_region);
                return;
            }
            wxGetApp().sm_request_user_logout();
            config->set("region", region.ToStdString());
        } else {
            MessageDialog msg_wingow(nullptr,
                                     _L("Switching the region requires application restart.\n") + "\n" + _L("Do you want to continue?"),
                                     _L("Region selection"), wxICON_QUESTION | wxOK | wxCANCEL);
            if (msg_wingow.ShowModal() == wxID_CANCEL) {
                combobox->SetSelection(current_region);
                return;
            }
            config->set("region", region.ToStdString());
        }

        // Same shape as the language combobox (Snapmaker #1331): do not recreate while
        // this modal PreferencesDialog and its dropdown are still on the stack.
        // GUI_App::open_preferences() recreates after EndModal returns and dlg is destroyed.
        m_recreate_GUI = true;
        CallAfter([this]() {
            EndModal(wxID_OK);
        });
        e.Skip();
    });

    return m_sizer_combox;
}

wxBoxSizer *PreferencesDialog::create_item_loglevel_combobox(wxString title, wxWindow *parent, wxString tooltip, std::vector<wxString> vlist)
{
    wxBoxSizer *m_sizer_combox = new wxBoxSizer(wxHORIZONTAL);
    m_sizer_combox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    combo_title->SetFont(::Label::Body_13);
    combo_title->SetToolTip(tooltip);
    combo_title->Wrap(-1);
    m_sizer_combox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto                            combobox = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    combobox->SetFont(::Label::Body_13);
    combobox->GetDropDown().SetFont(::Label::Body_13);

    std::vector<wxString>::iterator iter;
    for (iter = vlist.begin(); iter != vlist.end(); iter++) { combobox->Append(*iter); }

    combobox->SetToolTip(tooltip);

    // Select by index, not by text: the entries are translated but the stored value is always English.
    auto severity_level = app_config->get("log_severity_level");
    for (unsigned i = 0; i < vlist.size(); ++i) {
        if (Slic3r::get_string_logging_level(i) == severity_level) {
            combobox->SetSelection(int(i));
            break;
        }
    }

    m_sizer_combox->Add(combobox, 0, wxALIGN_CENTER, 0);

    //// save config
    combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this](wxCommandEvent &e) {
        auto level = Slic3r::get_string_logging_level(e.GetSelection());
        Slic3r::set_logging_level(Slic3r::level_string_to_boost(level));
        app_config->set("log_severity_level",level);
        app_config->save();
        e.Skip();
     });
    return m_sizer_combox;
}


wxBoxSizer *PreferencesDialog::create_item_multiple_combobox(
    wxString title, wxWindow *parent, wxString tooltip, int padding_left, std::string param, std::vector<wxString> vlista, std::vector<wxString> vlistb)
{
    std::vector<wxString> params;
    Split(app_config->get(param), "/", params);

    std::vector<wxString>::iterator iter;

   wxBoxSizer *m_sizer_tcombox= new wxBoxSizer(wxHORIZONTAL);
   m_sizer_tcombox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

   auto combo_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
   combo_title->SetToolTip(tooltip);
   combo_title->Wrap(-1);
   combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
   combo_title->SetFont(::Label::Body_13);
   m_sizer_tcombox->Add(combo_title, 0, wxALIGN_CENTER | wxALL, 3);

   auto combobox_left = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
   combobox_left->SetFont(::Label::Body_13);
   combobox_left->GetDropDown().SetFont(::Label::Body_13);


   for (iter = vlista.begin(); iter != vlista.end(); iter++) { combobox_left->Append(*iter); }
   combobox_left->SetValue(std::string(params[0].mb_str()));
   m_sizer_tcombox->Add(combobox_left, 0, wxALIGN_CENTER, 0);

   auto combo_title_add = new wxStaticText(parent, wxID_ANY, wxT("+"), wxDefaultPosition, wxDefaultSize, 0);
   combo_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
   combo_title->SetFont(::Label::Body_13);
   combo_title_add->Wrap(-1);
   m_sizer_tcombox->Add(combo_title_add, 0, wxALIGN_CENTER | wxALL, 3);

   auto combobox_right = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
   combobox_right->SetFont(::Label::Body_13);
   combobox_right->GetDropDown().SetFont(::Label::Body_13);

   for (iter = vlistb.begin(); iter != vlistb.end(); iter++) { combobox_right->Append(*iter); }
   combobox_right->SetValue(std::string(params[1].mb_str()));
   m_sizer_tcombox->Add(combobox_right, 0, wxALIGN_CENTER, 0);

    // save config
    combobox_left->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, combobox_right](wxCommandEvent &e) {
        auto config = e.GetString() + wxString("/") + combobox_right->GetValue();
        app_config->set(param, std::string(config.mb_str()));
        e.Skip();
    });

    combobox_right->GetDropDown().Bind(wxEVT_COMBOBOX, [this, param, combobox_left](wxCommandEvent &e) {
        auto config = combobox_left->GetValue() + wxString("/") + e.GetString();
        app_config->set(param, std::string(config.mb_str()));
        e.Skip();
    });

    return m_sizer_tcombox;
}

// Free-text variant of create_item_input (no digits-only validator).
wxBoxSizer *PreferencesDialog::create_item_text_input(wxString title, wxWindow *parent, wxString tooltip, std::string param)
{
    wxBoxSizer *sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto        input_title = new wxStaticText(parent, wxID_ANY, title);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto       input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));

    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);

    std::function<void()> commit = [this, param, input]() {
        app_config->set(param, std::string(input->GetTextCtrl()->GetValue().ToUTF8().data()));
        app_config->save();
    };
    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [commit](wxCommandEvent &e) { commit(); e.Skip(); });
    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [commit](wxFocusEvent &e) { commit(); e.Skip(); });

    return sizer_input;
}

wxBoxSizer *PreferencesDialog::create_item_input(wxString title, wxString title2, wxWindow *parent, wxString tooltip, std::string param, std::function<void(wxString)> onchange)
{
    wxBoxSizer *sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto        input_title   = new wxStaticText(parent, wxID_ANY, title);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto       input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);

    auto second_title = new wxStaticText(parent, wxID_ANY, title2, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    sizer_input->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this, param, input, onchange](wxCommandEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        app_config->set(param, std::string(value.mb_str()));
        app_config->save();
        onchange(value);
        e.Skip();
    });

    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, param, input, onchange](wxFocusEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        app_config->set(param, std::string(value.mb_str()));
        onchange(value);
        e.Skip();
    });

    return sizer_input;
}

wxBoxSizer *PreferencesDialog::create_camera_orbit_mult_input(wxString title, wxWindow *parent, wxString tooltip)
{
    wxBoxSizer *sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto        input_title   = new wxStaticText(parent, wxID_ANY, title);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);
    auto param = "camera_orbit_mult";

    auto       input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_NUMERIC);
    input->GetTextCtrl()->SetValidator(validator);

    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);

    const double min = 0.05;
    const double max = 2.0;

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this, param, input, min, max](wxCommandEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        double conv = 1.0;
        if (value.ToCDouble(&conv)) {
            conv = conv < min ? min : conv > max ? max : conv;
            auto strval = std::string(wxString::FromCDouble(conv, 2).mb_str());
            input->GetTextCtrl()->SetValue(strval);
            app_config->set(param, strval);
            app_config->save();
        }
        e.Skip();
    });

    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this, param, input, min, max](wxFocusEvent &e) {
        auto value = input->GetTextCtrl()->GetValue();
        double conv = 1.0;
        if (value.ToCDouble(&conv)) {
            conv = conv < min ? min : conv > max ? max : conv;
            auto strval = std::string(wxString::FromCDouble(conv, 2).mb_str());
            input->GetTextCtrl()->SetValue(strval);
            app_config->set(param, strval);
        }
        e.Skip();
    });

    return sizer_input;
}

wxBoxSizer *PreferencesDialog::create_item_backup_input(wxString title, wxWindow *parent, wxString tooltip, std::string param)
{
    wxBoxSizer *m_sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto input_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);


    auto second_title = new wxStaticText(parent, wxID_ANY, _L("Second"), wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    m_sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    m_sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    m_sizer_input->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);


    input->GetTextCtrl()->Bind(wxEVT_COMMAND_TEXT_UPDATED, [this, param, input](wxCommandEvent &e) {
        m_backup_interval_time = input->GetTextCtrl()->GetValue();
        e.Skip();
    });

    std::function<void()> backup_interval = [this, param, input]() {
        m_backup_interval_time = input->GetTextCtrl()->GetValue();
        app_config->set("backup_interval", std::string(m_backup_interval_time.mb_str()));
        app_config->save();
        long backup_interval = 0;
        m_backup_interval_time.ToLong(&backup_interval);
        Slic3r::set_backup_interval(backup_interval);
    };

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [backup_interval](wxCommandEvent &e) {
        backup_interval();
        e.Skip();
    });

     input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [backup_interval](wxFocusEvent &e) {
        backup_interval();
        e.Skip();
    });

    if (app_config->get("backup_switch") == "true") {
        input->Enable(true);
        input->Refresh();
    } else {
        input->Enable(false);
        input->Refresh();
    }

    if (param == "backup_interval") { m_backup_interval_textinput = input; }
    return m_sizer_input;
}

// BBS: same layout as the backup interval row, but drives the project auto-save timer
wxBoxSizer *PreferencesDialog::create_item_auto_reslice(wxString title, wxWindow *parent, wxString checkbox_tooltip, wxString delay_tooltip)
{
    wxBoxSizer *sizer_row = new wxBoxSizer(wxHORIZONTAL);
    sizer_row->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue(app_config->get_bool("auto_slice_after_change"));
    checkbox->SetToolTip(checkbox_tooltip);
    sizer_row->Add(checkbox, 0, wxALIGN_CENTER, 0);
    sizer_row->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);
    checkbox_title->SetToolTip(checkbox_tooltip);
    checkbox_title->Wrap(-1);
    sizer_row->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    wxString delay_value = app_config->get("auto_slice_change_delay_seconds");
    if (delay_value.empty())
        delay_value = "0";

    auto input = new ::TextInput(parent, wxEmptyString, _L("s"), wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(delay_value);
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);
    input->SetToolTip(delay_tooltip);
    sizer_row->Add(0, 0, 0, wxEXPAND | wxLEFT, 5);
    sizer_row->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);

    auto commit_delay = [this, input]() {
        const int seconds   = AppConfig::auto_slice_delay_seconds(into_u8(input->GetTextCtrl()->GetValue()));
        const wxString sanitized = wxString::Format("%d", seconds);
        if (input->GetTextCtrl()->GetValue() != sanitized)
            input->GetTextCtrl()->SetValue(sanitized);
        app_config->set("auto_slice_change_delay_seconds", into_u8(sanitized));
        app_config->save();
    };
    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [commit_delay](wxCommandEvent &e) {
        commit_delay();
        e.Skip();
    });
    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [commit_delay](wxFocusEvent &e) {
        commit_delay();
        e.Skip();
    });

    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, input](wxCommandEvent &e) {
        const bool enabled = checkbox->GetValue();
        app_config->set_bool("auto_slice_after_change", enabled);
        app_config->save();
        input->Enable(enabled);
        input->Refresh();
        e.Skip();
    });

    input->Enable(checkbox->GetValue());
    input->Refresh();

    m_auto_reslice_checkbox = checkbox;
    m_auto_reslice_delay    = input;
    m_auto_reslice_title    = checkbox_title;
    m_auto_reslice_tooltip  = checkbox_tooltip;

    return sizer_row;
}

// Low RAM mode PR 3 (D5): in Low RAM the auto-slice row shows off and greyed, with a tooltip saying why. The stored
// choice is left alone, so it comes back when Memory use goes back to Normal.
void PreferencesDialog::update_auto_reslice_for_memory_mode(const std::string &memory_mode_value)
{
    if (m_auto_reslice_checkbox == nullptr || m_auto_reslice_delay == nullptr)
        return;
    const bool low_ram = low_memory_mode_for_config_value(memory_mode_value);
    const bool enabled = app_config->get_bool("auto_slice_after_change");
    const wxString tooltip = low_ram ?
        _L("Off in Low RAM mode (Preferences > Slicing > Memory use while slicing): a slice started by itself would keep "
           "a second result in memory next to the plate's last one. Press Slice when you are ready. "
           "Your choice here comes back in Normal mode.") :
        m_auto_reslice_tooltip;
    m_auto_reslice_checkbox->SetValue(low_ram ? false : enabled);
    m_auto_reslice_checkbox->Enable(!low_ram);
    m_auto_reslice_checkbox->SetToolTip(tooltip);
    if (m_auto_reslice_title != nullptr) {
        m_auto_reslice_title->SetToolTip(tooltip);
        m_auto_reslice_title->SetForegroundColour(low_ram ? DESIGN_GRAY400_COLOR : DESIGN_GRAY900_COLOR);
        m_auto_reslice_title->Refresh();
    }
    m_auto_reslice_delay->Enable(!low_ram && enabled);
    m_auto_reslice_checkbox->Refresh();
    m_auto_reslice_delay->Refresh();
}

wxBoxSizer *PreferencesDialog::create_item_autosave_input(wxString title, wxWindow *parent, wxString tooltip, std::string param)
{
    wxBoxSizer *m_sizer_input = new wxBoxSizer(wxHORIZONTAL);
    auto input_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    input_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    input_title->SetFont(::Label::Body_13);
    input_title->SetToolTip(tooltip);
    input_title->Wrap(-1);

    auto input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);

    auto second_title = new wxStaticText(parent, wxID_ANY, _L("Second"), wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    m_sizer_input->Add(input_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    m_sizer_input->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    m_sizer_input->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    m_sizer_input->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    std::function<void()> autosave_interval = [this, param, input]() {
        app_config->set(param, std::string(input->GetTextCtrl()->GetValue().mb_str()));
        app_config->save();
        wxGetApp().mainframe->update_autosave_timer();
    };

    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [autosave_interval](wxCommandEvent &e) {
        autosave_interval();
        e.Skip();
    });

    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [autosave_interval](wxFocusEvent &e) {
        autosave_interval();
        e.Skip();
    });

    input->Enable(app_config->get("autosave_switch") == "true");
    input->Refresh();

    if (param == "autosave_interval") { m_autosave_interval_textinput = input; }
    return m_sizer_input;
}

// Ultra (G-code archive): the folder the copies go to. Same shape as create_item_downloads - the
// current path, then a Browse button - but with its own label, and it follows the checkbox above.
wxWindow *PreferencesDialog::create_item_gcode_archive_dir(wxWindow *parent, wxString tooltip)
{
    auto item_panel = new wxWindow(parent, wxID_ANY);
    item_panel->SetBackgroundColour(*wxWHITE);
    wxBoxSizer *sizer = new wxBoxSizer(wxHORIZONTAL);

    sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto label = new wxStaticText(item_panel, wxID_ANY, _L("Storage folder"));
    label->SetForegroundColour(DESIGN_GRAY900_COLOR);
    label->SetFont(::Label::Body_13);
    label->SetToolTip(tooltip);
    label->Wrap(-1);

    auto path_text = new wxStaticText(item_panel, wxID_ANY, wxString::FromUTF8(app_config->get("ultra_gcode_archive_dir")),
                                      wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    path_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    path_text->SetFont(::Label::Body_13);
    path_text->SetToolTip(tooltip);
    path_text->Wrap(-1);

    auto browse = new Button(item_panel, _L("Browse"));
    browse->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    browse->Bind(wxEVT_BUTTON, [this, path_text, item_panel](wxCommandEvent &e) {
        wxString    current = wxString::FromUTF8(app_config->get("ultra_gcode_archive_dir"));
        wxDirDialog dialog(this, _L("Choose the folder for stored G-code files"), current, wxDD_NEW_DIR_BUTTON);
        if (dialog.ShowModal() == wxID_OK) {
            wxString picked = dialog.GetPath();
            app_config->set("ultra_gcode_archive_dir", std::string(picked.ToUTF8().data()));
            app_config->save();
            path_text->SetLabelText(picked);
            item_panel->Layout();
        }
        e.Skip();
    });

    sizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer->Add(path_text, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    sizer->Add(browse, 0, wxALL, FromDIP(5));

    item_panel->SetSizer(sizer);
    item_panel->Layout();
    item_panel->Enable(app_config->get_bool("ultra_gcode_archive"));
    m_gcode_archive_dir_item = item_panel;
    return item_panel;
}

// Home > Vaults: where vault downloads go. Unset, it shows (and uses) the default, <Downloads>/EdgeSlicer
// Vaults; a vault's own setting wins over this one.
wxWindow *PreferencesDialog::create_item_vault_downloads_dir(wxWindow *parent, wxString tooltip)
{
    auto item_panel = new wxWindow(parent, wxID_ANY);
    item_panel->SetBackgroundColour(*wxWHITE);
    wxBoxSizer *sizer = new wxBoxSizer(wxHORIZONTAL);

    sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto label = new wxStaticText(item_panel, wxID_ANY, _L("Vault downloads"));
    label->SetForegroundColour(DESIGN_GRAY900_COLOR);
    label->SetFont(::Label::Body_13);
    label->SetToolTip(tooltip);
    label->Wrap(-1);

    auto path_text = new wxStaticText(item_panel, wxID_ANY, wxString::FromUTF8(HomeVaults::downloads_dir()), wxDefaultPosition,
                                      wxDefaultSize, wxST_ELLIPSIZE_END);
    path_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    path_text->SetFont(::Label::Body_13);
    path_text->SetToolTip(tooltip);
    path_text->Wrap(-1);

    auto browse = new Button(item_panel, _L("Browse"));
    browse->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    browse->Bind(wxEVT_BUTTON, [this, path_text, item_panel](wxCommandEvent &e) {
        wxDirDialog dialog(this, _L("Choose the folder for vault downloads"), wxString::FromUTF8(HomeVaults::downloads_dir()), wxDD_NEW_DIR_BUTTON);
        if (dialog.ShowModal() == wxID_OK) {
            app_config->set("vault_downloads_dir", std::string(dialog.GetPath().ToUTF8().data()));
            app_config->save();
            path_text->SetLabelText(dialog.GetPath());
            item_panel->Layout();
        }
        e.Skip();
    });
    auto reset = new Button(item_panel, _L("Default"));
    reset->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    reset->SetToolTip(wxString::FromUTF8(HomeVaults::default_downloads_dir()));
    reset->Bind(wxEVT_BUTTON, [this, path_text, item_panel](wxCommandEvent &e) {
        app_config->set("vault_downloads_dir", "");
        app_config->save();
        path_text->SetLabelText(wxString::FromUTF8(HomeVaults::default_downloads_dir()));
        item_panel->Layout();
        e.Skip();
    });

    sizer->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer->Add(path_text, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    sizer->Add(browse, 0, wxALL, FromDIP(5));
    sizer->Add(reset, 0, wxALL, FromDIP(5));
    item_panel->SetSizer(sizer);
    item_panel->Layout();
    return item_panel;
}

// ZIP files (PR C): where opened ZIPs are extracted, how much is there, Open folder and Clean now.
// The size is measured on the clean-up worker, never on the UI thread; the label is updated
// through the ZipCleanup listener, which is removed when this row is destroyed.
wxWindow *PreferencesDialog::create_item_zip_work_folder(wxWindow *parent, wxString tooltip)
{
    auto item_panel = new wxWindow(parent, wxID_ANY);
    item_panel->SetBackgroundColour(*wxWHITE);
    wxBoxSizer *outer = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer *row   = new wxBoxSizer(wxHORIZONTAL);

    row->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto label = new wxStaticText(item_panel, wxID_ANY, _L("Extracted files"));
    label->SetForegroundColour(DESIGN_GRAY900_COLOR);
    label->SetFont(::Label::Body_13);
    label->SetToolTip(tooltip);
    label->Wrap(-1);

    const wxString root = from_path(ZipCleanup::work_root());
    auto path_text = new wxStaticText(item_panel, wxID_ANY, root, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_MIDDLE);
    path_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    path_text->SetFont(::Label::Body_13);
    path_text->SetToolTip(root);

    auto open = new Button(item_panel, _L("Open folder"));
    open->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    open->Bind(wxEVT_BUTTON, [](wxCommandEvent &e) {
        const boost::filesystem::path dir = ZipCleanup::work_root();
        boost::system::error_code     ec;
        boost::filesystem::create_directories(dir, ec);
        desktop_open_folder(into_u8(from_path(dir)));
        e.Skip();
    });

    auto clean = new Button(item_panel, _L("Clean now"));
    clean->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    clean->SetToolTip(_L("Delete every extracted ZIP folder except the ones the open project uses."));

    row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    row->Add(path_text, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    row->Add(open, 0, wxALL, FromDIP(5));
    row->Add(clean, 0, wxALL, FromDIP(5));

    wxBoxSizer *size_row = new wxBoxSizer(wxHORIZONTAL);
    size_row->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto size_text = new wxStaticText(item_panel, wxID_ANY, _L("Size: calculating..."));
    size_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    size_text->SetFont(::Label::Body_13);
    size_row->Add(size_text, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    outer->Add(row, 0, wxEXPAND);
    outer->Add(size_row, 0, wxEXPAND);
    item_panel->SetSizer(outer);
    item_panel->Layout();

    ZipCleanup::set_listener([size_text, item_panel](const ZipWorkCleaner::Usage &usage, const ZipWorkCleaner::Result *result) {
        wxString text = format_wxstr(_L("Size: %1% in %2% folder(s)"), format_zip_size(usage.bytes), usage.sessions);
        if (result != nullptr && result->root_ok)
            text += " - " + format_wxstr(_L("%1% removed, %2% kept"), result->removed,
                                         result->kept_young + result->kept_in_use + result->untrusted + result->failed);
        size_text->SetLabelText(text);
        item_panel->Layout();
    });
    item_panel->Bind(wxEVT_DESTROY, [item_panel](wxWindowDestroyEvent &e) {
        if (e.GetEventObject() == item_panel)
            ZipCleanup::set_listener({});
        e.Skip();
    });

    clean->Bind(wxEVT_BUTTON, [this, size_text](wxCommandEvent &e) {
        MessageDialog dlg(this,
                          _L("Delete all extracted ZIP files now? Folders used by the open project are kept. "
                             "The ZIP files themselves are not touched."),
                          _L("Clean now"), wxYES_NO | wxICON_QUESTION);
        if (dlg.ShowModal() == wxID_YES) {
            size_text->SetLabelText(_L("Cleaning..."));
            ZipCleanup::start(ZipCleanup::Mode::Now);
        }
        e.Skip();
    });

    ZipCleanup::start(ZipCleanup::Mode::UsageOnly);
    return item_panel;
}

#ifdef EDGE_PYTHON_PLUGINS
// Plugin imports (tests/design_plugin_downloads.md PR 3): files plugins added to the plate are kept
// in <cache>/EdgeSlicer/PluginImports for Reload from disk. Same shape as the ZIP row above; the
// size comes from the clean-up worker.
wxWindow *PreferencesDialog::create_item_plugin_imports_folder(wxWindow *parent, wxString tooltip)
{
    auto item_panel = new wxWindow(parent, wxID_ANY);
    item_panel->SetBackgroundColour(*wxWHITE);
    wxBoxSizer *outer = new wxBoxSizer(wxVERTICAL);
    wxBoxSizer *row   = new wxBoxSizer(wxHORIZONTAL);

    row->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto label = new wxStaticText(item_panel, wxID_ANY, _L("Files from plugins"));
    label->SetForegroundColour(DESIGN_GRAY900_COLOR);
    label->SetFont(::Label::Body_13);
    label->SetToolTip(tooltip);
    label->Wrap(-1);

    const wxString root = from_path(plugin_import::imports_root());
    auto path_text = new wxStaticText(item_panel, wxID_ANY, root, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_MIDDLE);
    path_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    path_text->SetFont(::Label::Body_13);
    path_text->SetToolTip(root);

    auto open = new Button(item_panel, _L("Open folder"));
    open->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    open->Bind(wxEVT_BUTTON, [](wxCommandEvent &e) {
        const boost::filesystem::path dir = plugin_import::imports_root();
        boost::system::error_code     ec;
        boost::filesystem::create_directories(dir, ec);
        desktop_open_folder(into_u8(from_path(dir)));
        e.Skip();
    });

    auto clean = new Button(item_panel, _L("Clean now"));
    clean->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    clean->SetToolTip(_L("Delete every file plugins added except the ones the objects on the plate use."));

    row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    row->Add(path_text, 1, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    row->Add(open, 0, wxALL, FromDIP(5));
    row->Add(clean, 0, wxALL, FromDIP(5));

    wxBoxSizer *size_row = new wxBoxSizer(wxHORIZONTAL);
    size_row->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto size_text = new wxStaticText(item_panel, wxID_ANY, _L("Size: calculating..."));
    size_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    size_text->SetFont(::Label::Body_13);
    size_row->Add(size_text, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    outer->Add(row, 0, wxEXPAND);
    outer->Add(size_row, 0, wxEXPAND);
    item_panel->SetSizer(outer);
    item_panel->Layout();

    const int listener = PluginImportCleanup::add_listener(
        [size_text, item_panel](const PluginImportCleanup::Usage &usage, const plugin_import::CleanResult *result) {
            wxString text = format_wxstr(_L("Size: %1%"), format_zip_size(usage.imports_bytes));
            if (result != nullptr)
                text += " - " + format_wxstr(_L("%1% removed, %2% kept"), result->removed, result->kept + result->failed);
            size_text->SetLabelText(text);
            item_panel->Layout();
        });
    item_panel->Bind(wxEVT_DESTROY, [item_panel, listener](wxWindowDestroyEvent &e) {
        if (e.GetEventObject() == item_panel)
            PluginImportCleanup::remove_listener(listener);
        e.Skip();
    });

    clean->Bind(wxEVT_BUTTON, [this, size_text](wxCommandEvent &e) {
        MessageDialog dlg(this,
                          _L("Delete all files plugins added to the plate? Files the objects on the plate came from are kept. "
                             "Objects already on the plate and saved projects are not affected."),
                          _L("Clean now"), wxYES_NO | wxICON_QUESTION);
        if (dlg.ShowModal() == wxID_YES) {
            size_text->SetLabelText(_L("Cleaning..."));
            PluginImportCleanup::start(PluginImportCleanup::Mode::Now);
        }
        e.Skip();
    });

    PluginImportCleanup::start(PluginImportCleanup::Mode::UsageOnly);
    return item_panel;
}
#endif

// Ultra (G-code archive): how many sends to keep. Digits only, and clamped to 1..10000 when the
// field is left, so a stray value never makes the archive grow without bound or delete everything.
wxBoxSizer *PreferencesDialog::create_item_gcode_archive_max(wxWindow *parent, wxString tooltip)
{
    const std::string param = "ultra_gcode_archive_max";
    wxBoxSizer *sizer = new wxBoxSizer(wxHORIZONTAL);
    auto        title = new wxStaticText(parent, wxID_ANY, _L("Maximum Retention"));
    title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    title->SetFont(::Label::Body_13);
    title->SetToolTip(tooltip);
    title->Wrap(-1);

    auto       input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor input_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    input->SetBackgroundColor(input_bg);
    input->GetTextCtrl()->SetValue(app_config->get(param));
    wxTextValidator validator(wxFILTER_DIGITS);
    input->GetTextCtrl()->SetValidator(validator);

    auto second_title = new wxStaticText(parent, wxID_ANY, _L("files"), wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    second_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    second_title->SetFont(::Label::Body_13);
    second_title->SetToolTip(tooltip);
    second_title->Wrap(-1);

    sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer->Add(input, 0, wxALIGN_CENTER_VERTICAL, 0);
    sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 3);
    sizer->Add(second_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    std::function<void()> commit = [this, param, input]() {
        long value = 100;
        if (!input->GetTextCtrl()->GetValue().ToLong(&value)) value = 100;
        value = std::max(1L, std::min(10000L, value));
        input->GetTextCtrl()->SetValue(wxString::Format("%ld", value));
        app_config->set(param, std::to_string(value));
        app_config->save();
    };
    input->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [commit](wxCommandEvent &e) { commit(); e.Skip(); });
    input->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [commit](wxFocusEvent &e) { commit(); e.Skip(); });

    input->Enable(app_config->get_bool("ultra_gcode_archive"));
    input->Refresh();
    m_gcode_archive_max_textinput = input;
    return sizer;
}

// Tool panels on the 3D view (Move/Rotate/Scale, paint palettes, Text, ...): background
// opacity, 30-100 %. Stored in AppConfig as "gizmo_panel_opacity" (0.3-1.0); read every
// frame by GLGizmoBase::gizmo_panel_opacity(), so no restart is needed.
//
// Slider + a manual numeric entry kept in sync both ways (owner request, alongside PR #85's
// glow-strength slider getting the same treatment): the entry commits on Enter/focus-loss and
// clamps to the slider's 30-100 range. Kept self-contained rather than sharing a helper with
// PR #85's create_item_selection_highlight() to avoid a merge dependency between the two
// branches; worth a shared "slider with numeric entry" helper once both land.
wxBoxSizer *PreferencesDialog::create_item_gizmo_panel_opacity(wxWindow *parent, wxString tooltip)
{
    const std::string param = "gizmo_panel_opacity";
    const int         min_percent = 30;
    const int         max_percent = 100;
    wxBoxSizer *sizer = new wxBoxSizer(wxHORIZONTAL);
    auto        title = new wxStaticText(parent, wxID_ANY, _L("Gizmo panel opacity"));
    title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    title->SetFont(::Label::Body_13);
    title->SetToolTip(tooltip);
    title->Wrap(-1);

    float opacity = 1.0f;
    try {
        opacity = std::clamp(std::stof(app_config->get(param)), 0.3f, 1.0f);
    } catch (...) {
        opacity = 1.0f;
    }
    const int start_percent = int(opacity * 100.0f + 0.5f);

    auto slider = new wxSlider(parent, wxID_ANY, start_percent, min_percent, max_percent,
                               wxDefaultPosition, FromDIP(wxSize(180, -1)), wxSL_HORIZONTAL);
    slider->SetToolTip(tooltip);

    auto entry = new ::TextInput(parent, wxString::Format("%d", start_percent), "%", wxEmptyString,
                                 wxDefaultPosition, DESIGN_INPUT_SIZE, wxTE_PROCESS_ENTER);
    StateColor entry_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled), std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    entry->SetBackgroundColor(entry_bg);
    entry->GetTextCtrl()->SetValue(wxString::Format("%d", start_percent));
    wxTextValidator entry_validator(wxFILTER_DIGITS);
    entry->GetTextCtrl()->SetValidator(entry_validator);
    entry->SetToolTip(tooltip);

    sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    sizer->Add(title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    sizer->Add(slider, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(8));
    sizer->Add(entry, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);

    // Applies the (already clamped) percent everywhere but back into whichever control just
    // produced it: AppConfig, canvas refresh, and the other control's displayed value.
    auto apply_percent = [this, param](int percent) {
        app_config->set(param, wxString::Format("%.2f", percent / 100.0).ToStdString());
        app_config->save();
        if (wxGetApp().plater() != nullptr)
            wxGetApp().plater()->get_current_canvas3D()->set_as_dirty();
    };

    slider->Bind(wxEVT_SLIDER, [slider, entry, apply_percent](wxCommandEvent &e) {
        const int percent = slider->GetValue();
        entry->GetTextCtrl()->ChangeValue(wxString::Format("%d", percent));
        apply_percent(percent);
        e.Skip();
    });

    auto commit_entry = [slider, entry, apply_percent, min_percent, max_percent]() {
        long value = 0;
        int  percent;
        if (entry->GetTextCtrl()->GetValue().ToLong(&value))
            percent = std::clamp(int(value), min_percent, max_percent);
        else
            percent = slider->GetValue();
        entry->GetTextCtrl()->ChangeValue(wxString::Format("%d", percent));
        slider->SetValue(percent);
        apply_percent(percent);
    };

    wxTextCtrl *entry_ctrl = entry->GetTextCtrl();
    entry_ctrl->Bind(wxEVT_TEXT_ENTER, [commit_entry, entry_ctrl](wxCommandEvent &e) {
        commit_entry();
        entry_ctrl->SelectAll();
        e.Skip();
    });
    entry_ctrl->Bind(wxEVT_KILL_FOCUS, [commit_entry](wxFocusEvent &e) {
        commit_entry();
        e.Skip();
    });
    // Focusing the box selects its text, so typing replaces the value instead of appending to it.
    // A click on the box's frame (outside the inner edit) also focuses the edit.
    entry_ctrl->Bind(wxEVT_SET_FOCUS, [entry_ctrl](wxFocusEvent &e) {
        entry_ctrl->CallAfter([entry_ctrl]() { entry_ctrl->SelectAll(); });
        e.Skip();
    });
    entry->Bind(wxEVT_LEFT_DOWN, [entry_ctrl](wxMouseEvent &e) {
        entry_ctrl->SetFocus();
        e.Skip();
    });

    return sizer;
}

// Selected-object highlight. "selection_highlight_style": "glow" (default: white/yellow edge with
// a soft halo that stays off neighbouring parts), "thin" (a crisp 1-2 px outline, no halo) or
// "none" (no outline and no halo; only the faint fill over the selection). Unknown = glow.
// "selection_glow_strength": 0-200 % of the default halo. Both are read by GLCanvas3D every
// highlighted frame, so redrawing the 3D views is all a change needs.
wxBoxSizer *PreferencesDialog::create_item_selection_highlight(wxWindow *parent)
{
    const std::string style_param    = "selection_highlight_style";
    const std::string strength_param = "selection_glow_strength";

    auto redraw_3d_views = []() {
        Plater *plater = wxGetApp().plater();
        if (plater == nullptr)
            return;
        for (GLCanvas3D *canvas : { plater->get_view3D_canvas3D(), plater->get_assmeble_canvas3D() }) {
            if (canvas != nullptr) {
                canvas->set_as_dirty();
                canvas->request_extra_frame();
            }
        }
    };

    // Rows built here rather than with create_item_combobox_base(): its fixed 100 DIP title
    // column cuts "Selection highlight" off.
    auto make_title = [parent](const wxString &text, const wxString &tooltip) {
        auto title = new wxStaticText(parent, wxID_ANY, text);
        title->SetForegroundColour(DESIGN_GRAY900_COLOR);
        title->SetFont(::Label::Body_13);
        title->SetToolTip(tooltip);
        title->Wrap(-1);
        return title;
    };

    const SelectionHighlightKind kind = parse_selection_highlight_kind(app_config->get(style_param));
    const wxString style_tooltip = _L("How selected objects and parts are outlined in the 3D view.\nGlow: a white edge (yellow in the assembly view) with a soft halo over the background; the halo never covers neighbouring parts.\nThin outline: a crisp thin line around the selection, no halo - best for assemblies with touching parts.\nNo outline: no line and no halo at all, only a faint grey tint over the selection - best for colour views where an outline would cover touching parts.");
    wxBoxSizer *style_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto style_combo = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, DESIGN_LARGE_COMBOBOX_SIZE, 0, nullptr, wxCB_READONLY);
    style_combo->SetFont(::Label::Body_13);
    style_combo->GetDropDown().SetFont(::Label::Body_13);
    style_combo->Append(_L("Glow"));
    style_combo->Append(_L("Thin outline"));
    style_combo->Append(_L("No outline"));
    style_combo->SetSelection(kind == SelectionHighlightKind::None ? 2 : (kind == SelectionHighlightKind::Thin ? 1 : 0));
    style_combo->SetToolTip(style_tooltip);
    style_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    style_sizer->Add(make_title(_L("Selection highlight"), style_tooltip), 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    style_sizer->Add(style_combo, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));

    const wxString strength_tooltip = _L("Strength of the Glow halo around the selection, in percent of the default. 0 % leaves only the edge line. Only used by the Glow style (the box stays editable for the other styles; the value is kept).");
    float strength = 100.0f;
    try {
        strength = std::clamp(std::stof(app_config->get(strength_param)), 0.0f, 200.0f);
    } catch (...) {
        strength = 100.0f;
    }

    wxBoxSizer *strength_sizer = new wxBoxSizer(wxHORIZONTAL);
    auto        strength_title = make_title(_L("Selection glow strength"), strength_tooltip);

    auto slider = new wxSlider(parent, wxID_ANY, int(strength + 0.5f), 0, 200, wxDefaultPosition, FromDIP(wxSize(180, -1)), wxSL_HORIZONTAL);
    slider->SetToolTip(strength_tooltip);
    // Exact value box next to the slider (same TextInput as "Orbit speed multiplier"): whole
    // percent 0-200, committed on Enter or when the box loses focus, kept in sync with the slider.
    auto value_input = new ::TextInput(parent, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition,
                                       wxSize(FromDIP(72), -1), wxTE_PROCESS_ENTER);
    StateColor value_bg(std::pair<wxColour, int>(wxColour("#F0F0F1"), StateColor::Disabled),
                        std::pair<wxColour, int>(*wxWHITE, StateColor::Enabled));
    value_input->SetBackgroundColor(value_bg);
    wxTextCtrl *value_ctrl = value_input->GetTextCtrl();
    value_ctrl->SetValue(wxString::Format("%d", slider->GetValue()));
    value_ctrl->SetValidator(wxTextValidator(wxFILTER_DIGITS));
    value_input->SetToolTip(strength_tooltip);
    auto percent_label = make_title("%", strength_tooltip);

    strength_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    strength_sizer->Add(strength_title, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    strength_sizer->Add(slider, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(8));
    strength_sizer->Add(value_input, 0, wxALIGN_CENTER_VERTICAL, 0);
    strength_sizer->Add(percent_label, 0, wxALIGN_CENTER_VERTICAL | wxALL, 3);
    // Both stay editable in Thin mode too (the value is kept for when Glow is picked again): a
    // greyed-out box read as "the box does not take input".

    // Saves a strength (already clamped) and redraws; shared by the slider and the value box.
    auto apply_strength = [this, strength_param, redraw_3d_views](int percent) {
        app_config->set(strength_param, std::to_string(percent));
        app_config->save();
        redraw_3d_views();
    };

    // Bound on the combo itself: it re-sends both a drop-down pick and an arrow-key change there.
    style_combo->Bind(wxEVT_COMBOBOX, [this, style_param, style_combo, redraw_3d_views](wxCommandEvent &e) {
        const int  selected = style_combo->GetSelection();
        const auto picked   = selected == 2 ? SelectionHighlightKind::None :
                              (selected == 1 ? SelectionHighlightKind::Thin : SelectionHighlightKind::Glow);
        app_config->set(style_param, selection_highlight_kind_value(picked));
        app_config->save();
        redraw_3d_views();
        e.Skip();
    });

    // Soft detent at the default: a move that lands within 3 % of 100 snaps to it, unless it
    // starts from 100 (so arrow keys can still step to 99 or 101).
    auto last_percent = std::make_shared<int>(slider->GetValue());
    slider->Bind(wxEVT_SLIDER, [slider, value_ctrl, apply_strength, last_percent](wxCommandEvent &e) {
        int percent = slider->GetValue();
        if (percent != 100 && *last_percent != 100 && std::abs(percent - 100) <= 3) {
            percent = 100;
            slider->SetValue(percent);
        }
        *last_percent = percent;
        value_ctrl->ChangeValue(wxString::Format("%d", percent)); // ChangeValue: no wxEVT_TEXT
        apply_strength(percent);
        e.Skip();
    });

    // Typing applies live: every in-range entry moves the slider and redraws at once, so the box
    // visibly "takes" the value; out-of-range or empty text waits for the commit below.
    value_ctrl->Bind(wxEVT_TEXT, [slider, value_ctrl, apply_strength, last_percent](wxCommandEvent &e) {
        long typed = 0;
        if (value_ctrl->GetValue().ToLong(&typed) && typed >= 0 && typed <= 200 && int(typed) != slider->GetValue()) {
            slider->SetValue(int(typed));
            *last_percent = int(typed);
            apply_strength(int(typed));
        }
        e.Skip();
    });

    // Commit on Enter or focus loss: digits only; empty or unparsable falls back to the slider's
    // value, anything else is clamped to 0-200 and written back so the box shows what is applied.
    auto commit_typed = [slider, value_ctrl, apply_strength, last_percent]() {
        long typed = slider->GetValue();
        if (!value_ctrl->GetValue().ToLong(&typed))
            typed = slider->GetValue();
        const int percent = int(std::clamp(typed, 0L, 200L));
        value_ctrl->ChangeValue(wxString::Format("%d", percent));
        if (percent != slider->GetValue()) {
            slider->SetValue(percent);
            *last_percent = percent;
            apply_strength(percent);
        }
    };
    value_ctrl->Bind(wxEVT_TEXT_ENTER, [commit_typed, value_ctrl](wxCommandEvent &e) {
        commit_typed();
        value_ctrl->SelectAll();
        e.Skip();
    });
    value_ctrl->Bind(wxEVT_KILL_FOCUS, [commit_typed](wxFocusEvent &e) { commit_typed(); e.Skip(); });
    // Focusing the box selects its text, so typing replaces "100" instead of appending to it
    // ("100" + "80" = "10080", clamped to 200, looked like the typing was ignored). A click on
    // the box's frame (outside the inner edit) also focuses the edit.
    value_ctrl->Bind(wxEVT_SET_FOCUS, [value_ctrl](wxFocusEvent &e) {
        value_ctrl->CallAfter([value_ctrl]() { value_ctrl->SelectAll(); });
        e.Skip();
    });
    value_input->Bind(wxEVT_LEFT_DOWN, [value_ctrl](wxMouseEvent &e) {
        value_ctrl->SetFocus();
        e.Skip();
    });

    wxBoxSizer *sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(style_sizer, 0, 0, 0);
    sizer->Add(strength_sizer, 0, wxTOP, FromDIP(3));
    return sizer;
}


wxBoxSizer *PreferencesDialog::create_item_switch(wxString title, wxWindow *parent, wxString tooltip ,std::string param)
{
    wxBoxSizer *m_sizer_switch = new wxBoxSizer(wxHORIZONTAL);
    auto switch_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, DESIGN_TITLE_SIZE, 0);
    switch_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    switch_title->SetFont(::Label::Body_13);
    switch_title->SetToolTip(tooltip);
    switch_title->Wrap(-1);
    auto switchbox = new ::SwitchButton(parent, wxID_ANY);

    /*auto index = app_config->get(param);
    if (!index.empty()) { combobox->SetSelection(atoi(index.c_str())); }*/

    m_sizer_switch->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    m_sizer_switch->Add(switch_title, 0, wxALIGN_CENTER | wxALL, 3);
    m_sizer_switch->Add( 0, 0, 1, wxEXPAND, 0 );
    m_sizer_switch->Add(switchbox, 0, wxALIGN_CENTER, 0);
    m_sizer_switch->Add( 0, 0, 0, wxEXPAND|wxLEFT, 40 );

    //// save config
    switchbox->Bind(wxEVT_TOGGLEBUTTON, [this, param](wxCommandEvent &e) {
        /* app_config->set(param, std::to_string(e.GetSelection()));
         app_config->save();*/
         e.Skip();
    });
    return m_sizer_switch;
}

wxBoxSizer* PreferencesDialog::create_item_darkmode_checkbox(wxString title, wxWindow* parent, wxString tooltip, int padding_left, std::string param)
{
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue((app_config->get(param) == "1") ? true : false);
    m_dark_mode_ckeckbox = checkbox;

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    auto size = checkbox_title->GetTextExtent(title);
    checkbox_title->SetMinSize(wxSize(size.x + FromDIP(40), -1));
    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);


    //// save config
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param](wxCommandEvent& e) {
        app_config->set(param, checkbox->GetValue() ? "1" : "0");
        app_config->save();
        wxGetApp().Update_dark_mode_flag();

        //dark mode
#ifdef _MSW_DARK_MODE
        wxGetApp().force_colors_update();
        wxGetApp().update_ui_from_settings();
        set_dark_mode();
#endif
        SimpleEvent evt = SimpleEvent(EVT_GLCANVAS_COLOR_MODE_CHANGED);
        wxPostEvent(wxGetApp().plater(), evt);
        e.Skip();
        });

    checkbox->SetToolTip(tooltip);
    return m_sizer_checkbox;
}

void PreferencesDialog::set_dark_mode()
{
#ifdef __WINDOWS__
#ifdef _MSW_DARK_MODE
    NppDarkMode::SetDarkExplorerTheme(this->GetHWND());
    NppDarkMode::SetDarkTitleBar(this->GetHWND());
    wxGetApp().UpdateDlgDarkUI(this);
    SetActiveWindow(wxGetApp().mainframe->GetHWND());
    SetActiveWindow(GetHWND());
#endif
#endif
}

wxBoxSizer *PreferencesDialog::create_item_checkbox(wxString title, wxWindow *parent, wxString tooltip, int padding_left, std::string param,
                                                  std::function<bool(bool new_val, bool old_val)> confirm_cb)
{
    wxBoxSizer *m_sizer_checkbox  = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    auto checkbox = new ::CheckBox(parent);
    checkbox->SetValue(app_config->get_bool(param));

    m_sizer_checkbox->Add(checkbox, 0, wxALIGN_CENTER, 0);
    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, 0);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);

    auto size = checkbox_title->GetTextExtent(title);
    checkbox_title->SetMinSize(wxSize(size.x + FromDIP(5), -1));
    checkbox_title->Wrap(-1);
    m_sizer_checkbox->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);


     //// save config 
#ifdef EDGE_PYTHON_PLUGINS
    // Turned on by the person at the computer only; off by anyone.
    if (param == plugin_prefs::k_allow_unconfined)
        mark_person_only(checkbox,
                         "Allowing plugins to run without the sandbox is a choice for the person at the computer; it cannot be made "
                         "through this endpoint. Turning it off can.",
                         [checkbox] { return !checkbox->GetValue(); });
#endif
    auto reentry_guard = std::make_shared<bool>(false);
    checkbox->Bind(wxEVT_TOGGLEBUTTON, [this, checkbox, param, confirm_cb, reentry_guard](wxCommandEvent &e) {
        if (*reentry_guard)
        {
            e.Skip();
            return;
        }
        if (confirm_cb) {
            bool old_val = !checkbox->GetValue();
            bool new_val = checkbox->GetValue();
            bool final_val = confirm_cb(new_val, old_val);
            if (final_val != new_val) {
                *reentry_guard = true;
                checkbox->SetValue(final_val);
                *reentry_guard = false;
            }
        }
        app_config->set_bool(param, checkbox->GetValue());
        app_config->save();

#ifdef EDGE_PYTHON_PLUGINS
        // Off takes effect at once: helpers running without the sandbox are stopped.
        if (param == plugin_prefs::k_allow_unconfined)
            PluginSandboxUi::allow_changed(checkbox->GetValue());
        // Turning these off stops the helpers that must not run any more; the rest waits for the restart.
        if (param == plugin_prefs::k_enable_python_plugins)
            PluginSandboxUi::plugins_enabled_changed(checkbox->GetValue());
        if (param == plugin_prefs::k_allow_unsigned_plugins)
            PluginSandboxUi::allow_unsigned_changed(checkbox->GetValue());
#endif

        if (param == "allow_filament_temp_mixing" && wxGetApp().plater())
            wxGetApp().plater()->notify_filament_usage_changed();

        if (param == "hide_generic_filament_dupes" && wxGetApp().plater())
            wxGetApp().plater()->sidebar().update_all_preset_comboboxes(false);

        // OrcaSlicer #14705: apply the preview dimming change immediately to the loaded preview
        if (param == "preview_dim_previous_layers") {
            if (Plater* plater = wxGetApp().plater()) {
                if (GLCanvas3D* canvas = plater->get_preview_canvas3D()) {
                    canvas->get_gcode_viewer().set_dim_previous_layers(checkbox->GetValue());
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
            }
        }

        if (param == SETTING_OPENGL_REALISTIC_PHONG)
            update_env_map_rows();

        // Opt-in crash reports: takes effect at once, through Sentry's consent switch.
        if (param == "send_crash_reports") {
            setSentryUserConsent(checkbox->GetValue());
            BOOST_LOG_TRIVIAL(warning) << "crash reports switched " << (checkbox->GetValue() ? "on" : "off") << " in Preferences";
        }

        if (param == PRIVACY_POLICY_FLAGS)
            {
            app_config->set("app", PRIVACY_POLICY_FLAGS, checkbox->GetValue());
                BOOST_LOG_TRIVIAL(warning) <<"create_item_checkbox changed the privacy policy with: "<<(checkbox->GetValue()?"true" : "false");
                wxGetApp().user_update_privacy_notify(checkbox->GetValue());
            }
        // if (param == "staff_pick_switch") {
        //     bool pbool = app_config->get("staff_pick_switch") == "true";
        //     wxGetApp().switch_staff_pick(pbool);
        // }

         // backup
        if (param == "backup_switch") {
            bool pbool = app_config->get("backup_switch") == "true" ? true : false;
            std::string backup_interval = "10";
            app_config->get("backup_interval", backup_interval);
            Slic3r::set_backup_interval(pbool ? boost::lexical_cast<long>(backup_interval) : 0);
            if (m_backup_interval_textinput != nullptr) { m_backup_interval_textinput->Enable(pbool); }
        }

        // auto-save
        if (param == "autosave_switch") {
            bool pbool = app_config->get("autosave_switch") == "true" ? true : false;
            wxGetApp().mainframe->update_autosave_timer();
            if (m_autosave_interval_textinput != nullptr) { m_autosave_interval_textinput->Enable(pbool); }
        }

        // Filament prices in G-code: every plate's G-code is out of date. The next slice of each plate
        // re-runs only its G-code export (BackgroundSlicingProcess::apply()).
        if (param == "gcode_include_filament_prices" && wxGetApp().plater())
            wxGetApp().plater()->post_slice_state_change_update();
        // Post-processing after slicing: the same, for plates of non-Bambu printers with scripts or plugins.
        if (param == "post_process_after_slicing" && wxGetApp().plater())
            wxGetApp().plater()->post_slice_state_change_update();

        // Print-by-object advisory notices: take effect immediately rather than waiting for the
        // next plate switch / slice attempt to re-evaluate.
        if (param == "show_print_by_object_caution" && wxGetApp().plater()) {
            if (checkbox->GetValue())
                wxGetApp().plater()->sync_print_seq_warning_notification();
            else
                wxGetApp().plater()->get_notification_manager()->bbl_close_seqprintinfo_notification();
        }

        // Infill vibration notice: shown or closed at once for the plate sliced last.
        if (param == INFILL_VIBRATION_WARN_CONFIG_KEY && wxGetApp().plater())
            wxGetApp().plater()->sync_infill_vibration_notification();

        // Ultra: the archive's folder and retention only mean anything while it is on.
        if (param == "ultra_gcode_archive") {
            bool pbool = checkbox->GetValue();
            if (m_gcode_archive_dir_item != nullptr) { m_gcode_archive_dir_item->Enable(pbool); }
            if (m_gcode_archive_max_textinput != nullptr) { m_gcode_archive_max_textinput->Enable(pbool); }
        }

        if (param == "sync_user_preset") {
            bool sync = app_config->get("sync_user_preset") == "true" ? true : false;
            if (sync) {
                wxGetApp().start_sync_user_preset();
            } else {
                wxGetApp().stop_sync_user_preset();
            }
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " sync_user_preset: " << (sync ? "true" : "false");
        }

        if (param == "discord_rich_presence") {
            // Takes effect immediately: enabling starts publishing, disabling
            // clears the presence from the user's profile.
            wxGetApp().apply_discord_presence_setting();
        }

        // The Layerling tab appears or goes at once.
        if (param == "show_layerling_tab") {
            if (MainFrame* mf = wxGetApp().mainframe; mf != nullptr)
                mf->update_layerling_tab();
        }

        // Home > Models appears or goes at once.
        if (param == "model_browser_beta") {
            if (MainFrame* mf = wxGetApp().mainframe; mf != nullptr && mf->m_home != nullptr)
                mf->m_home->refresh_models_entry();
        }

        // Recent-project timestamps on the start page follow the clock format.
        if (param == "use_12h_time_format") {
            if (MainFrame* mf = wxGetApp().mainframe; mf != nullptr && mf->m_webview != nullptr)
                mf->m_webview->SendRecentList(-1);
        }

        #ifdef __WXMSW__
        if (param == "associate_3mf") {
             bool pbool = app_config->get("associate_3mf") == "true" ? true : false;
             if (pbool) {
                 wxGetApp().associate_files(L"3mf");
             } else {
                 wxGetApp().disassociate_files(L"3mf");
             }
        }

        if (param == "associate_stl") {
            bool pbool = app_config->get("associate_stl") == "true" ? true : false;
            if (pbool) {
                wxGetApp().associate_files(L"stl");
            } else {
                wxGetApp().disassociate_files(L"stl");
            }
        }

        if (param == "associate_step") {
            bool pbool = app_config->get("associate_step") == "true" ? true : false;
            if (pbool) {
                wxGetApp().associate_files(L"step");
            } else {
                wxGetApp().disassociate_files(L"step");
            }
        }

        if (param == "installed_networking") {
            bool pbool = app_config->get_bool("installed_networking");
            // Turning the network plug-in on used to offer Bambu's download. EdgeSlicer never
            // downloads it: with UltraNet installed this is silent, otherwise the user is told the
            // plug-in is missing from this install.
            if (pbool && GUI::wxGetApp().getAgent() == nullptr) {
                GUI::wxGetApp().CallAfter([] { GUI::wxGetApp().ShowNetworkPluginMissing(/*user_requested*/ true); });
            }
            if (m_legacy_networking_ckeckbox != nullptr) { m_legacy_networking_ckeckbox->Enable(pbool); }
        }

#endif // __WXMSW__

        if (param == "developer_mode") {
            m_developer_mode_def = app_config->get("developer_mode");
            // Settings views (owner, 2026-11-25): Developer mode is a flag on top of the chosen view
            // (Basic / Advanced / Bambu); toggling it no longer writes user_mode. update_mode() re-reads
            // the level (Advanced and Bambu reach comDevelop) and the curved tops developer gate.
            Slic3r::GUI::wxGetApp().update_mode();
            // The Work List tab comes and goes with Developer mode (D22, until PR 5).
            if (MainFrame* mf = Slic3r::GUI::wxGetApp().mainframe)
                mf->update_worklist_tab();
        }

        // webview  dump_vedio
        if (param == "internal_developer_mode") {
            m_internal_developer_mode_def = app_config->get("internal_developer_mode");
            if (m_internal_developer_mode_def == "true") {
                Slic3r::GUI::wxGetApp().update_internal_development();
                Slic3r::GUI::wxGetApp().mainframe->show_log_window();
            } else {
                Slic3r::GUI::wxGetApp().update_internal_development();
            }
        }

        e.Skip();
    });

    //// for debug mode
    if (param == "developer_mode") { m_developer_mode_ckeckbox = checkbox; }
    if (param == "internal_developer_mode") { m_internal_developer_mode_ckeckbox = checkbox; }

    if (param == "legacy_networking") {
        m_legacy_networking_ckeckbox = checkbox;
        bool pbool = app_config->get_bool("installed_networking");
        checkbox->Enable(pbool);
    }


    checkbox->SetToolTip(tooltip);
    return m_sizer_checkbox;
}

wxBoxSizer* PreferencesDialog::create_item_button(
    wxString title, wxString title2, wxWindow* parent, wxString tooltip, wxString tooltip2, std::function<void()> onclick, bool button_on_left/* = false*/)
{
    wxBoxSizer *m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto m_staticTextPath = new wxStaticText(parent, wxID_ANY, title, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    m_staticTextPath->SetMaxSize(wxSize(FromDIP(240), -1));
    m_staticTextPath->SetForegroundColour(DESIGN_GRAY900_COLOR);
    m_staticTextPath->SetFont(::Label::Body_13);
    m_staticTextPath->Wrap(-1);
    m_staticTextPath->SetToolTip(tooltip);

    auto m_button_download = new Button(parent, title2);
    m_button_download->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_button_download->SetToolTip(tooltip2);

    m_button_download->Bind(wxEVT_BUTTON, [this, onclick](auto &e) { onclick(); });

    if (button_on_left) {
        m_sizer_checkbox->Add(m_button_download, 0, wxALL, FromDIP(5));
        m_sizer_checkbox->Add(m_staticTextPath, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    } else {
        m_sizer_checkbox->Add(m_staticTextPath, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
        m_sizer_checkbox->Add(m_button_download, 0, wxALL, FromDIP(5));
    }

    return m_sizer_checkbox;
}

wxWindow* PreferencesDialog::create_item_downloads(wxWindow* parent, int padding_left, std::string param)
{
    wxString download_path = wxString::FromUTF8(app_config->get("download_path"));
    auto item_panel = new wxWindow(parent, wxID_ANY);
    item_panel->SetBackgroundColour(*wxWHITE);
    wxBoxSizer* m_sizer_checkbox = new wxBoxSizer(wxHORIZONTAL);

    m_sizer_checkbox->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);
    auto m_staticTextPath = new wxStaticText(item_panel, wxID_ANY, download_path, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
    //m_staticTextPath->SetMaxSize(wxSize(FromDIP(440), -1));
    m_staticTextPath->SetForegroundColour(DESIGN_GRAY600_COLOR);
    m_staticTextPath->SetFont(::Label::Body_13);
    m_staticTextPath->Wrap(-1);

    auto m_button_download = new Button(item_panel, _L("Browse"));
    m_button_download->SetStyle(ButtonStyle::Regular, ButtonType::Window);

    m_button_download->Bind(wxEVT_BUTTON, [this, m_staticTextPath, item_panel](auto& e) {
        wxString defaultPath = wxT("/");
        wxDirDialog dialog(this, _L("Choose Download Directory"), defaultPath, wxDD_NEW_DIR_BUTTON);

        if (dialog.ShowModal() == wxID_OK) {
            wxString download_path = dialog.GetPath();
            std::string download_path_str = download_path.ToUTF8().data();
            app_config->set("download_path", download_path_str);
            m_staticTextPath->SetLabelText(download_path);
            item_panel->Layout();
        }
        });

    m_sizer_checkbox->Add(m_staticTextPath, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(5));
    m_sizer_checkbox->Add(m_button_download, 0, wxALL, FromDIP(5));

    item_panel->SetSizer(m_sizer_checkbox);
    item_panel->Layout();

    return item_panel;
}

wxWindow *PreferencesDialog ::create_item_radiobox(wxString title, wxWindow *parent, wxString tooltip, int padding_left, int groupid, std::string param)
{
    wxWindow *item = new wxWindow(parent, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(28)));
    item->SetBackgroundColour(*wxWHITE);

    RadioBox *radiobox = new RadioBox(item);
    radiobox->SetPosition(wxPoint(padding_left, (item->GetSize().GetHeight() - radiobox->GetSize().GetHeight()) / 2));
    radiobox->Bind(wxEVT_LEFT_DOWN, &PreferencesDialog::OnSelectRadio, this);

    RadioSelector *rs = new RadioSelector;
    rs->m_groupid     = groupid;
    rs->m_param_name  = param;
    rs->m_radiobox    = radiobox;
    rs->m_selected    = false;
    m_radio_group.Append(rs);

    wxStaticText *text = new wxStaticText(item, wxID_ANY, title, wxDefaultPosition, wxDefaultSize);
    text->SetPosition(wxPoint(padding_left + radiobox->GetSize().GetWidth() + 10, (item->GetSize().GetHeight() - text->GetSize().GetHeight()) / 2));

    radiobox->SetToolTip(tooltip);
    text->SetToolTip(tooltip);
    return item;
}

#ifdef WIN32
wxBoxSizer* PreferencesDialog::create_item_link_association(wxWindow* parent, wxString url_prefix, wxString website_name)
{
    wxString title = _L("Associate") + (boost::format(" %1%://") % url_prefix.c_str()).str();
    wxString tooltip = _L("Associate") + " " + url_prefix + ":// " + _L("with EdgeSlicer so that Orca can open models from") + " " + website_name;

    std::wstring registered_bin; // not used, just here to provide a ref to check fn
    bool reg_to_current_instance = wxGetApp().check_url_association(url_prefix.ToStdWstring(), registered_bin);

    auto* h_sizer = new wxBoxSizer(wxHORIZONTAL); // contains checkbox and other elements on the first line
    h_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 23);

    // build checkbox
    auto checkbox = new ::CheckBox(parent);
    checkbox->SetToolTip(tooltip);
    checkbox->SetValue(reg_to_current_instance); // If registered to the current instance, checkbox should be checked

    h_sizer->Add(checkbox, 0, wxALIGN_CENTER, 0);
    h_sizer->Add(0, 0, 0, wxEXPAND | wxLEFT, 8);

    // build text next to checkbox
    auto checkbox_title = new wxStaticText(parent, wxID_ANY, title);
    checkbox_title->SetToolTip(tooltip);
    checkbox_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    checkbox_title->SetFont(::Label::Body_13);
    auto size = checkbox_title->GetTextExtent(title);
    checkbox_title->SetMinSize({ size.x + FromDIP(5), -1 });
    checkbox_title->Wrap(-1);
    h_sizer->Add(checkbox_title, 0, wxALIGN_CENTER | wxALL, 3);

    auto* v_sizer = new wxBoxSizer(wxVERTICAL);
    v_sizer->Add(h_sizer);

    // build text below checkbox that indicates the instance currently registered to handle the link type
    auto* registered_instance_title = new wxStaticText(parent, wxID_ANY, "");
    registered_instance_title->SetForegroundColour(DESIGN_GRAY900_COLOR);
    registered_instance_title->SetFont(::Label::Body_13);
    registered_instance_title->Wrap(-1);

    // update the text below checkbox
    auto update_current_association_str = [=, &reg_to_current_instance](){
        // get registered binary for given link type
        std::wstring registered_bin;
        reg_to_current_instance = wxGetApp().check_url_association(url_prefix.wc_str(), registered_bin);

        // format registered binary to get only the path and remove excess chars
        if (!registered_bin.empty())
            // skip idx 0 because it is the first quotation mark
            registered_bin = registered_bin.substr(1, registered_bin.find(L'\"', 1) - 1);

        wxString current_association_str = _L("Current Association: ");
        if (reg_to_current_instance) {
            current_association_str += _L("Current Instance");
            registered_instance_title->SetToolTip(_L("Current Instance Path: ") + registered_bin);
        } else if (registered_bin.empty())
            current_association_str += _L("None");
        else
            current_association_str += registered_bin;

        registered_instance_title->SetLabel(current_association_str);
        auto size = registered_instance_title->GetTextExtent(current_association_str);
        registered_instance_title->SetMinSize({ size.x + FromDIP(5), -1 });
    };
    update_current_association_str();

    v_sizer->Add(registered_instance_title, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 60);

    checkbox->Bind(wxEVT_TOGGLEBUTTON, [=](wxCommandEvent& e) {
        // ORCA: allow unchecking to remove the association
        if (checkbox->GetValue())
            wxGetApp().associate_url(url_prefix.ToStdWstring());
        else
            wxGetApp().disassociate_url(url_prefix.ToStdWstring());
        update_current_association_str();
        e.Skip();
    });

    return v_sizer;
}
#endif // WIN32

PreferencesDialog::PreferencesDialog(wxWindow *parent, wxWindowID id, const wxString &title, const wxPoint &pos, const wxSize &size, long style)
    : DPIDialog(parent, id, _L("Preferences"), pos, size, style)
{
    SetBackgroundColour(*wxWHITE);
    create();
    wxGetApp().UpdateDlgDarkUI(this);
    Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent& event) {
        try {
            NetworkAgent* agent = GUI::wxGetApp().getAgent();
            if (agent) {
                json j;
                std::string value;
                value = wxGetApp().app_config->get("auto_calculate");
                j["auto_flushing"] = value;
                value = wxGetApp().app_config->get("auto_calculate_when_filament_change");
                j["auto_calculate_when_filament_change"] = value;
                agent->track_event("preferences_changed", j.dump());
            }
        } catch(...) {}
        event.Skip();
        });
}

// ---------------------------------------------------------------------------------------------
// Layout: tabs -> collapsible sections -> table rows (tests/mockups/preferences_layout.html).
//
// The create_item_*() helpers above still build each setting's controls, unchanged, so upstream
// ports keep applying to them. The functions below only place what they return: add_row() puts a
// helper's sizer on a striped row panel and re-flows it so the label leads and stretches while the
// controls sit at the right edge.
// ---------------------------------------------------------------------------------------------
#define PREF_ROW_ALT_COLOR wxColour(248, 248, 248)
#define PREF_SECTION_COLOR wxColour(238, 238, 238)

static const char *PREF_SECTIONS_KEY = "preferences_sections";

static wxString pref_chevron(bool open)
{
    // U+25BE (down) when open, U+25B8 (right) when collapsed.
    return wxString::FromUTF8(open ? "\xE2\x96\xBE" : "\xE2\x96\xB8");
}

// A row's controls were created for a white page; give them the row's own colour. StaticBox
// widgets (TextInput, ComboBox, Button) paint their corners with it; their fill is separate.
static void pref_paint_row(wxWindow *parent, const wxColour &colour)
{
    for (wxWindow *child : parent->GetChildren()) {
        if (dynamic_cast<wxTextCtrl *>(child) != nullptr)
            continue;
        child->SetBackgroundColour(colour);
        if (dynamic_cast<StaticBox *>(child) == nullptr)
            pref_paint_row(child, colour);
    }
}

// The text a row is found by: its labels and tooltips, lower case.
static void pref_collect_row_text(wxWindow *parent, wxString &text)
{
    for (wxWindow *child : parent->GetChildren()) {
        if (auto *label = dynamic_cast<wxStaticText *>(child))
            text += label->GetLabel() + "\n";
        text += child->GetToolTipText() + "\n";
        if (dynamic_cast<StaticBox *>(child) == nullptr)
            pref_collect_row_text(child, text);
    }
}

static void pref_strip_edge_spacers(wxBoxSizer *box)
{
    while (box->GetItemCount() > 0 && box->GetItem(size_t(0))->IsSpacer())
        box->Remove(0);
    while (box->GetItemCount() > 0 && box->GetItem(box->GetItemCount() - 1)->IsSpacer())
        box->Remove(int(box->GetItemCount() - 1));
}

// The helpers give unit labels ("Second", "%", "files") the fixed title width; let them be as
// wide as their text so the controls end at the row's right edge.
static void pref_release_fixed_width(wxStaticText *text)
{
    text->SetMinSize(wxDefaultSize);
    text->InvalidateBestSize();
}

void PreferencesDialog::tabulate_row(wxSizer *sizer)
{
    auto *box = dynamic_cast<wxBoxSizer *>(sizer);
    if (box == nullptr)
        return;

    if (box->GetOrientation() == wxVERTICAL) {
        // Several lines in one row (selection highlight, link associations): each line is a table line.
        for (wxSizerItem *child : box->GetChildren()) {
            if (child->IsSizer()) {
                child->SetFlag((child->GetFlag() & ~wxALIGN_MASK) | wxEXPAND);
                tabulate_row(child->GetSizer());
            }
        }
        return;
    }

    pref_strip_edge_spacers(box);

    wxStaticText *label         = nullptr;
    bool          other_stretch = false;
    for (wxSizerItem *child : box->GetChildren()) {
        if (child->IsSizer()) {
            // A second control group on the same line ("every [10] Second" after a checkbox).
            if (auto *inner = dynamic_cast<wxBoxSizer *>(child->GetSizer()); inner != nullptr && inner->GetOrientation() == wxHORIZONTAL) {
                pref_strip_edge_spacers(inner);
                for (wxSizerItem *inner_child : inner->GetChildren())
                    if (auto *text = dynamic_cast<wxStaticText *>(inner_child->GetWindow()))
                        pref_release_fixed_width(text);
            }
            continue;
        }
        auto *text = dynamic_cast<wxStaticText *>(child->GetWindow());
        if (text != nullptr && label == nullptr) {
            label = text;
            continue;
        }
        if (child->GetProportion() > 0)
            other_stretch = true;
        else if (text != nullptr)
            pref_release_fixed_width(text);
    }
    if (label == nullptr)
        return;

    // The label leads. It takes the free width unless the row has a stretching value of its own
    // (a folder path), in which case it becomes a fixed first column.
    label->SetMaxSize(wxDefaultSize);
    pref_release_fixed_width(label);
    const int best = label->GetBestSize().x + FromDIP(5);
    box->Detach(label);
    if (other_stretch) {
        label->SetMinSize(wxSize(std::max(best, FromDIP(150)), -1));
        box->Insert(0, label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    } else {
        label->SetMinSize(wxSize(std::min(best, FromDIP(380)), -1));
        box->Insert(0, label, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    }
}

wxWindow *PreferencesDialog::new_page()
{
    auto *page = new wxWindow(m_scrolledWindow, wxID_ANY);
    page->SetBackgroundColour(*wxWHITE);
    page->SetSizer(new wxBoxSizer(wxVERTICAL));
    return page;
}

PreferencesDialog::PrefSection *PreferencesDialog::begin_section(wxWindow *page, const std::string &id, const wxString &title, bool open_by_default)
{
    const size_t index = m_sections.size();
    m_sections.emplace_back();
    PrefSection &sec = m_sections.back();
    sec.id    = id;
    sec.index = index;
    sec.page  = page;
    auto state = m_section_open.find(id);
    sec.open   = state != m_section_open.end() ? state->second : open_by_default;

    auto *header = new wxPanel(page, wxID_ANY);
    header->SetBackgroundColour(PREF_SECTION_COLOR);
    header->SetMinSize(wxSize(-1, ::Label::TextDIP(30, this)));
    header->SetCursor(wxCursor(wxCURSOR_HAND));
    header->SetToolTip(_L("Click to collapse or expand this section"));

    auto *chevron = new wxStaticText(header, wxID_ANY, pref_chevron(sec.open), wxDefaultPosition, wxSize(FromDIP(16), -1),
                                     wxALIGN_CENTRE_HORIZONTAL | wxST_NO_AUTORESIZE);
    chevron->SetFont(::Label::Head_13);
    chevron->SetForegroundColour(DESIGN_GRAY800_COLOR);
    auto *label = new wxStaticText(header, wxID_ANY, title);
    label->SetFont(::Label::Head_13);
    label->SetForegroundColour(DESIGN_GRAY800_COLOR);

    auto *header_sizer = new wxBoxSizer(wxHORIZONTAL);
    header_sizer->Add(chevron, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(8));
    header_sizer->Add(label, 1, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(6));
    header->SetSizer(header_sizer);

    auto *body = new wxPanel(page, wxID_ANY);
    body->SetBackgroundColour(*wxWHITE);
    sec.sizer = new wxBoxSizer(wxVERTICAL);
    body->SetSizer(sec.sizer);
    body->Show(sec.open);

    sec.header  = header;
    sec.body    = body;
    sec.chevron = chevron;

    wxSizer *page_sizer = page->GetSizer();
    page_sizer->Add(header, 0, wxEXPAND | wxTOP, page_sizer->IsEmpty() ? 0 : FromDIP(10));
    page_sizer->Add(body, 0, wxEXPAND);

    auto toggle = [this, index](wxMouseEvent &) { set_section_open(m_sections[index], !m_sections[index].open, true); };
    header->Bind(wxEVT_LEFT_DOWN, toggle);
    chevron->Bind(wxEVT_LEFT_DOWN, toggle);
    label->Bind(wxEVT_LEFT_DOWN, toggle);

    return &sec;
}

wxWindow *PreferencesDialog::row(PrefSection *sec)
{
    auto *panel = new wxPanel(sec->body, wxID_ANY);
    panel->SetBackgroundColour(sec->rows % 2 == 0 ? *wxWHITE : PREF_ROW_ALT_COLOR);
    sec->pending = panel;
    return panel;
}

void PreferencesDialog::finish_row(PrefSection *sec, wxSizer *content, bool indent)
{
    wxWindow *panel = sec->pending;
    assert(panel != nullptr);
    if (panel == nullptr)
        return;
    sec->pending = nullptr;

    auto *line = new wxBoxSizer(wxHORIZONTAL);
    line->AddSpacer(FromDIP(indent ? 34 : 12));
    line->Add(content, 1, wxALIGN_CENTER_VERTICAL);
    line->AddSpacer(FromDIP(12));
    auto *outer = new wxBoxSizer(wxVERTICAL);
    outer->Add(line, 1, wxEXPAND | wxTOP | wxBOTTOM, FromDIP(3));
    panel->SetSizer(outer);
    // At least 36 DIP, but never less than the content: a row with two lines (selection highlight)
    // needs both, and a fixed minimum height hides everything below the first line.
    panel->SetMinSize(wxSize(-1, std::max(::Label::TextDIP(36, this), outer->CalcMin().y)));

    pref_paint_row(panel, panel->GetBackgroundColour());

    PrefRow entry;
    entry.panel   = panel;
    entry.section = sec->index;
    pref_collect_row_text(panel, entry.text);
    entry.text.MakeLower();
    m_rows.push_back(entry);

    sec->sizer->Add(panel, 0, wxEXPAND);
    ++sec->rows;
}

void PreferencesDialog::add_row(PrefSection *sec, wxSizer *item, bool indent)
{
    tabulate_row(item);
    finish_row(sec, item, indent);
}

void PreferencesDialog::add_row(PrefSection *sec, wxWindow *item, bool indent)
{
    tabulate_row(item->GetSizer());
    auto *content = new wxBoxSizer(wxHORIZONTAL);
    content->Add(item, 1, wxALIGN_CENTER_VERTICAL);
    finish_row(sec, content, indent);
}

void PreferencesDialog::load_section_states()
{
    m_section_open.clear();
    std::vector<wxString> entries;
    Split(app_config->get(PREF_SECTIONS_KEY), ";", entries);
    for (const wxString &entry : entries) {
        const int eq = entry.Find('=');
        if (eq > 0)
            m_section_open[into_u8(entry.Left(size_t(eq)))] = entry.Mid(size_t(eq) + 1) == "1";
    }
}

void PreferencesDialog::save_section_states()
{
    std::string value;
    for (const auto &[id, open] : m_section_open) {
        if (!value.empty())
            value += ";";
        value += id + (open ? "=1" : "=0");
    }
    app_config->set(PREF_SECTIONS_KEY, value);
}

void PreferencesDialog::set_section_open(PrefSection &sec, bool open, bool remember)
{
    sec.open = open;
    sec.body->Show(open);
    sec.chevron->SetLabel(pref_chevron(open));
    if (remember) {
        m_section_open[sec.id] = open;
        save_section_states();
        relayout();
    }
}

void PreferencesDialog::set_page_sections_open(bool open)
{
    if (m_current_page >= m_pages.size())
        return;
    wxWindow *page = m_pages[m_current_page].second;
    for (PrefSection &sec : m_sections) {
        if (sec.page != page)
            continue;
        set_section_open(sec, open, false);
        m_section_open[sec.id] = open;
    }
    save_section_states();
    relayout();
}

void PreferencesDialog::relayout()
{
    m_scrolledWindow->FitInside();
    m_scrolledWindow->Layout();
    // A page or section whose own size did not change gets no size event, so lay them out by hand.
    for (auto &page : m_pages)
        if (page.second->IsShown())
            page.second->Layout();
    for (PrefSection &sec : m_sections)
        if (sec.body->IsShown())
            sec.body->Layout();
    m_scrolledWindow->FitInside();
    m_scrolledWindow->Refresh();
}

void PreferencesDialog::select_page(size_t index)
{
    if (index >= m_pages.size())
        return;
    m_current_page = index;
    if (m_search_input != nullptr && !m_search_input->GetTextCtrl()->IsEmpty())
        m_search_input->GetTextCtrl()->ChangeValue(wxEmptyString);
    apply_search(wxEmptyString);
    m_scrolledWindow->Scroll(0, 0);
}

// An empty query shows the current tab as it was; anything else shows the matching rows of every tab.
void PreferencesDialog::apply_search(const wxString &query)
{
    wxString q = query;
    q.Trim(true).Trim(false);
    q.MakeLower();
    const bool searching = !q.empty();

    wxWindowUpdateLocker freeze(this);

    std::vector<int> hits(m_sections.size(), 0);
    for (PrefRow &entry : m_rows) {
        const bool show = !searching || entry.text.Contains(q);
        entry.panel->Show(show);
        if (show)
            ++hits[entry.section];
    }

    bool                      any = false;
    std::vector<wxWindow *>   pages_with_hits;
    for (size_t i = 0; i < m_sections.size(); ++i) {
        PrefSection &sec     = m_sections[i];
        const bool   visible = hits[i] > 0;
        sec.header->Show(visible);
        sec.body->Show(visible && (searching || sec.open));
        if (visible) {
            any = true;
            pages_with_hits.push_back(sec.page);
        }
    }

    for (size_t i = 0; i < m_pages.size(); ++i) {
        wxWindow *page = m_pages[i].second;
        const bool show = searching ? std::find(pages_with_hits.begin(), pages_with_hits.end(), page) != pages_with_hits.end()
                                    : i == m_current_page;
        page->Show(show);
        m_tab_buttons[i]->SetStyle(!searching && i == m_current_page ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Compact);
    }
    if (m_no_results != nullptr)
        m_no_results->Show(searching && !any);

    relayout();
}

void PreferencesDialog::create()
{
    app_config             = get_app_config();
    m_backup_interval_time = app_config->get("backup_interval");
    load_section_states();

    // set icon for dialog
    std::string icon_path = (boost::format("%1%/images/EdgeSlicerTitle.ico") % resources_dir()).str();
    SetIcon(wxIcon(encode_path(icon_path.c_str()), wxBITMAP_TYPE_ICO));
    SetSizeHints(wxDefaultSize, wxDefaultSize);

    auto main_sizer = new wxBoxSizer(wxVERTICAL);

    auto top_line = new wxPanel(this, wxID_ANY, wxDefaultPosition, wxSize(-1, 1), wxTAB_TRAVERSAL);
    top_line->SetBackgroundColour(DESIGN_GRAY400_COLOR);
    main_sizer->Add(top_line, 0, wxEXPAND, 0);

    // Search across every tab, and expand / collapse for the sections of the current one.
    m_search_input = new ::TextInput(this, wxEmptyString, wxEmptyString, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(260), -1), wxTE_PROCESS_ENTER);
    m_search_input->GetTextCtrl()->SetHint(_L("Search all settings"));
    m_search_input->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent &e) {
        apply_search(m_search_input->GetTextCtrl()->GetValue());
        e.Skip();
    });
    auto *expand_all = new Button(this, _L("Expand all"));
    expand_all->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    expand_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { set_page_sections_open(true); });
    auto *collapse_all = new Button(this, _L("Collapse all"));
    collapse_all->SetStyle(ButtonStyle::Regular, ButtonType::Compact);
    collapse_all->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { set_page_sections_open(false); });

    auto *tools = new wxBoxSizer(wxHORIZONTAL);
    tools->Add(m_search_input, 0, wxALIGN_CENTER_VERTICAL);
    tools->AddStretchSpacer(1);
    tools->Add(expand_all, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    tools->Add(collapse_all, 0, wxALIGN_CENTER_VERTICAL);

    m_scrolledWindow = new MyscrolledWindow(this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxVSCROLL);
    m_scrolledWindow->SetScrollRate(5, 5);
    m_scrolledWindow->SetBackgroundColour(*wxWHITE);
    m_sizer_body = new wxBoxSizer(wxVERTICAL);

    m_pages = {
        { _L("General"), create_page_general() },
        { _L("3D View"), create_page_view() },
        { _L("Projects & Files"), create_page_projects() },
        { _L("Slicing & Presets"), create_page_slicing() },
        { _L("Printers & Network"), create_page_devices() },
        { _L("Apps & Advanced"), create_page_advanced() },
    };
#if !BBL_RELEASE_TO_PUBLIC
    m_pages.emplace_back(_L("Develop"), create_debug_page());
#endif

    // Tab bar. It wraps, so translated tab names cannot push the dialog wider.
    auto *tab_bar = new wxWrapSizer(wxHORIZONTAL);
    for (size_t i = 0; i < m_pages.size(); ++i) {
        auto *btn = new Button(this, m_pages[i].first);
        btn->SetStyle(i == 0 ? ButtonStyle::Confirm : ButtonStyle::Regular, ButtonType::Compact);
        m_tab_buttons.push_back(btn);
        tab_bar->Add(btn, 0, wxRIGHT | wxBOTTOM, FromDIP(6));
        btn->Bind(wxEVT_BUTTON, [this, i](wxCommandEvent &) { select_page(i); });
    }

    m_no_results = new wxStaticText(m_scrolledWindow, wxID_ANY, _L("No settings match that search."));
    m_no_results->SetFont(::Label::Body_13);
    m_no_results->SetForegroundColour(DESIGN_GRAY600_COLOR);
    m_no_results->Hide();

    for (auto &page : m_pages)
        m_sizer_body->Add(page.second, 0, wxEXPAND | wxLEFT | wxRIGHT, FromDIP(16));
    m_sizer_body->Add(m_no_results, 0, wxALL, FromDIP(24));
    m_sizer_body->Add(0, 0, 0, wxBOTTOM, FromDIP(20));
    m_scrolledWindow->SetSizer(m_sizer_body);

    main_sizer->Add(tools, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
    main_sizer->Add(tab_bar, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(16));
    main_sizer->Add(0, 0, 0, wxTOP, FromDIP(4));
    main_sizer->Add(m_scrolledWindow, 1, wxEXPAND);
    SetSizer(main_sizer);

    // One size for every tab: the widest page sets the width, the sections scroll.
    int width = FromDIP(720);
    for (auto &page : m_pages)
        width = std::max(width, page.second->GetBestSize().x + FromDIP(60));
    const int screen_height = wxDisplay(m_parent).GetClientArea().GetHeight();
    SetSize(wxSize(width, std::min(FromDIP(760), screen_height * 4 / 5)));

    select_page(0);
    Layout();

    CenterOnParent();
    wxPoint start_pos = this->GetPosition();
    if (start_pos.y < 0) { this->SetPosition(wxPoint(start_pos.x, 0)); }

    //select first
    auto event = wxCommandEvent(EVT_PREFERENCES_SELECT_TAB);
    event.SetInt(0);
    event.SetEventObject(this);
    wxPostEvent(this, event);
}

PreferencesDialog::~PreferencesDialog()
{
    m_radio_group.DeleteContents(true);
    m_hash_selector.clear();
}

void PreferencesDialog::on_dpi_changed(const wxRect &suggested_rect)
{
    this->Refresh();
}

void PreferencesDialog::Split(const std::string &src, const std::string &separator, std::vector<wxString> &dest)
{
    std::string            str = src;
    std::string            substring;
    std::string::size_type start = 0, index;
    dest.clear();
    index = str.find_first_of(separator, start);
    do {
        if (index != std::string::npos) {
            substring = str.substr(start, index - start);
            dest.push_back(substring);
            start = index + separator.size();
            index = str.find(separator, start);
            if (start == std::string::npos) break;
        }
    } while (index != std::string::npos);

    substring = str.substr(start);
    dest.push_back(substring);
}

// The six pages. Each setting keeps its create_item_*() call (label, tooltip and config key as
// before); only the page and section it sits in changed.
wxWindow* PreferencesDialog::create_page_general()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "general.language", _L("Language and region"));

    // bbs supported languages
    wxLanguage supported_languages[]{
        wxLANGUAGE_ENGLISH,
        wxLANGUAGE_CHINESE_SIMPLIFIED,
        wxLANGUAGE_CHINESE,
        wxLANGUAGE_GERMAN,
        wxLANGUAGE_CZECH,
        wxLANGUAGE_FRENCH,
        wxLANGUAGE_SPANISH,
        wxLANGUAGE_SWEDISH,
        wxLANGUAGE_DUTCH,
        wxLANGUAGE_HUNGARIAN,
        wxLANGUAGE_JAPANESE,
        wxLANGUAGE_ITALIAN,
        wxLANGUAGE_KOREAN,
        wxLANGUAGE_RUSSIAN,
        wxLANGUAGE_UKRAINIAN,
        wxLANGUAGE_TURKISH,
        wxLANGUAGE_POLISH,
        wxLANGUAGE_CATALAN,
        wxLANGUAGE_PORTUGUESE_BRAZILIAN,
        wxLANGUAGE_LITHUANIAN,
    };

    auto translations = wxTranslations::Get()->GetAvailableTranslations(SLIC3R_APP_KEY);
    std::vector<const wxLanguageInfo *> language_infos;
    language_infos.emplace_back(wxLocale::GetLanguageInfo(wxLANGUAGE_ENGLISH));
    for (size_t i = 0; i < translations.GetCount(); ++i) {
        const wxLanguageInfo *langinfo = wxLocale::FindLanguageInfo(translations[i]);

        if (langinfo == nullptr) continue;
        int language_num = sizeof(supported_languages) / sizeof(supported_languages[0]);
        for (auto si = 0; si < language_num; si++) {
            if (langinfo == wxLocale::GetLanguageInfo(supported_languages[si])) {
                language_infos.emplace_back(langinfo);
            }
        }
    }
    sort_remove_duplicates(language_infos);
    std::sort(language_infos.begin(), language_infos.end(), [](const wxLanguageInfo *l, const wxLanguageInfo *r) { return l->Description < r->Description; });
    add_row(sec, create_item_language_combobox(_L("Language"), row(sec), _L("Language"), 50, "language", language_infos));

    std::vector<wxString> Regions = {_L("Asia-Pacific"), _L("Chinese Mainland"), _L("Europe"), _L("North America"), _L("Others")};
    add_row(sec, create_item_region_combobox(_L("Login Region"), row(sec), _L("Login Region"), Regions));

    std::vector<wxString> Units = {_L("Metric") + " (mm, g)", _L("Imperial") + " (in, oz)"};
    add_row(sec, create_item_combobox(_L("Units"), row(sec), _L("Units"), "use_inches", Units));

    sec = begin_section(page, "general.startup", _L("Startup"));
    std::vector<wxString> DefaultPage = {_L("Home"), _L("Prepare")};
    add_row(sec, create_item_combobox(_L("Default Page"), row(sec), _L("Set the page opened on startup."), "default_page", DefaultPage));
    add_row(sec, create_item_checkbox(_L("Show splash screen"), row(sec), _L("Show the splash screen during startup."), 50, "show_splash_screen"));
    add_row(sec, create_item_checkbox(_L("Use 12-hour time format"), row(sec),
        _L("Show clock times (estimated finish time, recent project dates) in 12-hour format with AM/PM instead of "
           "24-hour format."),
        50, "use_12h_time_format"));
    add_row(sec, create_item_checkbox(_L("Show \"Tip of the day\" notification after start"), row(sec), _L("If enabled, useful hints are displayed at startup."), 50, "show_hints"));
    add_row(sec, create_item_checkbox(_L("Allow only one EdgeSlicer instance"), row(sec),
    #if __APPLE__
            _L("On OSX there is always only one instance of app running by default. However it is allowed to run multiple instances "
                "of same app from the command line. In such case this settings will allow only one instance."),
    #else
            _L("If this is enabled, when starting EdgeSlicer and another instance of the same EdgeSlicer is already running, that instance will be reactivated instead."),
    #endif
            50, "single_instance"));
    // Project strip P3: session restore (opt-in).
    add_row(sec, create_item_checkbox(_L("Reopen the open projects at the next start"), row(sec),
                                      _L("When EdgeSlicer closes with several projects in the project strip, they come back at the next start as they were, unsaved changes included."),
                                      50, "project_strip_restore_session"));

    sec = begin_section(page, "general.updates", _L("Updates"));
    add_row(sec, create_item_checkbox(_L("Check for new versions on startup"), row(sec),
        _L("If enabled, EdgeSlicer asks GitHub once per start whether a newer release has been published and offers it. "
           "Help > Check for Update works either way."),
        50, "check_for_updates_on_startup"));
    std::vector<wxString>    UpdateChannels      = { _L("Stable"), _L("Nightly") };
    std::vector<std::string> UpdateChannelValues = { "stable", "nightly" };
    add_row(sec, create_item_combobox(_L("Update channel"), row(sec),
        _L("Stable: offer new EdgeSlicer releases.\n"
           "Nightly: offer the nightly build, made automatically from the latest source whenever it changed. "
           "Nightly builds are untested and may be broken; switch back to Stable and install the latest release to return."),
        "update_channel", UpdateChannels, UpdateChannelValues), true);
    add_row(sec, create_item_checkbox(_L("Update built-in Presets automatically."), row(sec), _L("System Sync"), 50, "sync_system_preset"));
    // User presets are never synced with a cloud account (PresetSyncPolicy.hpp): no checkbox for it.
    if (PresetSync::cloud_sync_enabled())
        add_row(sec, create_item_checkbox(_L("Auto sync user presets (Printer/Filament/Process)"), row(sec), _L("User Sync"), 50, "sync_user_preset"));

    //dark mode
    sec = begin_section(page, "general.appearance", _L("Appearance"));
#ifdef _WIN32
    add_row(sec, create_item_darkmode_checkbox(_L("Enable Dark mode"), row(sec), _L("Enable dark mode"), 50, "dark_color_mode"));
    if (Theme::base_dark() >= 0 && m_dark_mode_ckeckbox != nullptr) {
        // The running theme picks light or dark itself.
        m_dark_mode_ckeckbox->Enable(false);
        m_dark_mode_ckeckbox->SetToolTip(_L("The current theme chooses light or dark (main menu > Themes...)."));
    }
#endif
    std::vector<wxString>    TextSizes;
    std::vector<std::string> TextSizeValues;
    for (int percent : TextSize::PERCENTS) {
        TextSizeValues.push_back(std::to_string(percent));
        TextSizes.push_back(wxString::Format(percent == TextSize::DEFAULT_PERCENT ? _L("%d%% (default)") : wxString("%d%%"), percent));
    }
    add_row(sec, create_item_combobox(_L("Text size"), row(sec),
        _L("Makes the text of EdgeSlicer smaller or larger. Rows and buttons that hold text follow, icons keep their size. "
           "It adds to the display scaling of the system and shows after a restart."),
        TextSize::CONFIG_KEY, TextSizes, TextSizeValues));
    add_row(sec, create_item_combobox(_L("Color set"), row(sec),
        _L("Colors of the color scales of the sliced preview (speed, flow, layer time, etc.), the axes, the two-color "
           "pairs of the measure, assembly and cut tools, and the brushes and overhang highlight of the painting tools "
           "(supports, seam, fuzzy skin, etc.).\n"
           "The colorblind friendly sets keep these colors easier to tell apart:\n"
           "Green-weak: deuteranopia and deuteranomaly\n"
           "Red-weak: protanopia and protanomaly\n"
           "Blue-weak: tritanopia and tritanomaly"),
        "ui_color_set",
        {_L("Default"), _L("Colorblind friendly (Green-weak)"), _L("Colorblind friendly (Red-weak)"), _L("Colorblind friendly (Blue-weak)")},
        {"default", "deutan", "protan", "tritan"}));
    add_row(sec, create_item_combobox(_L("Settings pages"), row(sec),
        _L("How the sidebar shows the pages of the process, object and plate settings (Quality, Strength, Speed...).\n"
           "Text tabs: tabs with names above the settings.\n"
           "Icons beside the sidebar: small icons that stick out of the sidebar into the 3D view, which leaves more room for the settings. "
           "Point at an icon to see its name. While the Process section floats or does not touch the 3D view, the tabs with names "
           "are shown."),
        SETTING_SETTINGS_PAGES, {_L("Text tabs"), _L("Icons beside the sidebar")}, {OPTION_SETTINGS_PAGES_TABS, OPTION_SETTINGS_PAGES_ICONS}));

    // The "User Experience" section ("Join Customer Experience Improvement Program", linking to
    // Snapmaker's privacy policy) is gone: EdgeSlicer runs no such program. What replaced it is
    // what EdgeSlicer can send, all opt-in: crash reports and Discord activity (docs/privacy.md).
    sec = begin_section(page, "general.privacy", _L("Privacy"));
    const wxString crash_reports_what =
        _L("When EdgeSlicer crashes, send a crash report to its developers (via Sentry): the crash stack trace, "
           "the app version, your operating system and the last warning and error lines of the app log. IP addresses, "
           "host names, printer serial numbers, access codes, passwords, tokens, e-mail addresses and the user name in "
           "file paths are removed from the log lines first. Nothing is sent while this is off, and EdgeSlicer sends no "
           "usage statistics either way.");
    wxWindow* crash_row = row(sec);
    auto item_crash_reports = create_item_checkbox(_L("Send crash reports"), crash_row, crash_reports_what, 50, "send_crash_reports");
    auto crash_reports_link = new wxHyperlinkCtrl(crash_row, wxID_ANY, _L("What is sent (privacy note)"),
                                                  "https://github.com/aceRage/EdgeSlicer/blob/main/docs/privacy.md");
    crash_reports_link->SetFont(Label::Head_13);
    auto crash_reports_text = new wxStaticText(crash_row, wxID_ANY, crash_reports_what);
    crash_reports_text->SetForegroundColour(DESIGN_GRAY600_COLOR);
    crash_reports_text->SetFont(::Label::Body_12);
    crash_reports_text->Wrap(FromDIP(560));
    if (!sentryCrashReportsAvailable()) {
        // A local or fork build has no destination: say so rather than offer a switch that
        // could not send anything. (Item 1 is the checkbox; add_row() re-orders the sizer later.)
        if (wxSizerItem* cb = item_crash_reports->GetItem(size_t(1)); cb != nullptr && cb->GetWindow() != nullptr)
            cb->GetWindow()->Disable();
        crash_reports_text->SetLabel(crash_reports_what + "\n" +
                                     _L("This build was made without a crash-report destination, so it cannot send any."));
        crash_reports_text->Wrap(FromDIP(560));
    }
    auto crash_sizer = new wxBoxSizer(wxVERTICAL);
    crash_sizer->Add(item_crash_reports, 0, wxEXPAND);
    crash_sizer->Add(crash_reports_link, 0, wxTOP, FromDIP(2));
    crash_sizer->Add(crash_reports_text, 0, wxTOP | wxBOTTOM, FromDIP(4));
    add_row(sec, crash_sizer);

    // Discord Rich Presence: talks only to the local Discord app (named pipe / unix socket).
    auto item_discord = create_item_checkbox(_L("Show current activity on Discord"), row(sec),
        _L("Publish what you are working on to your Discord profile: the current project, slicing progress, "
           "and print progress when a printer is connected. Nothing is sent when Discord is not running."),
        50, "discord_rich_presence");
    if (Slic3r::discord_default_application_id().empty() && app_config->get("discord_rich_presence_app_id").empty()) {
        // No Discord application to publish as: grey the switch out rather than offer one that does nothing.
        // (Item 1 is the checkbox, as for the crash-report row above.)
        if (wxSizerItem* cb = item_discord->GetItem(size_t(1)); cb != nullptr && cb->GetWindow() != nullptr) {
            cb->GetWindow()->Disable();
            cb->GetWindow()->SetToolTip(_L("This build has no Discord application id, so it cannot show activity on Discord."));
        }
    }
    add_row(sec, item_discord);
    add_row(sec, create_item_checkbox(_L("Hide project and print job names on Discord"), row(sec),
        _L("Replace project and print job names with generic wording, while still showing progress and status."),
        50, "discord_rich_presence_hide_names"));

    return page;
}

wxWindow* PreferencesDialog::create_page_view()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "view.camera", _L("Camera and mouse"));
    std::vector<wxString> CameraNavStyle = {_L("Default"), _L("Touchpad")};
    add_row(sec, create_item_combobox(_L("Camera style"), row(sec), _L("Select camera navigation style.\nDefault: LMB+move for rotation, RMB/MMB+move for panning.\nTouchpad: Alt+move for rotation, Shift+move for panning."), "camera_navigation_style", CameraNavStyle));
    add_row(sec, create_camera_orbit_mult_input(_L("Orbit speed multiplier"), row(sec), _L("Multiplies the orbit speed for finer or coarser camera movement.")));
    add_row(sec, create_item_checkbox(_L("Zoom to mouse position"), row(sec), _L("Zoom in towards the mouse pointer's position in the 3D view, rather than the 2D window center."), 50, "zoom_to_mouse"));
    add_row(sec, create_item_checkbox(_L("Use free camera"), row(sec), _L("If enabled, use free camera. If not enabled, use constrained camera."), 50, "use_free_camera"));
    add_row(sec, create_item_checkbox(_L("Swap pan and rotate mouse buttons"), row(sec), _L("If enabled, swaps the left and right mouse buttons pan and rotate functions."), 50, "swap_mouse_buttons"));
    add_row(sec, create_item_checkbox(_L("Reverse mouse zoom"), row(sec), _L("If enabled, reverses the direction of zoom with mouse wheel."), 50, "reverse_mouse_wheel_zoom"));

    sec = begin_section(page, "view.selection", _L("Selection and tool panels"));
    add_row(sec, create_item_selection_highlight(row(sec)));
    // AppConfig["gizmo_panel_opacity"] is read live by GLGizmoBase::gizmo_panel_opacity().
    add_row(sec, create_item_gizmo_panel_opacity(row(sec),
        _L("Background opacity of the tool panels on the 3D view. Lower values let you see the model behind a docked panel. Applies immediately.")));
    add_row(sec, create_item_checkbox(_L("Bottom-referenced Z position"), row(sec),
        _L("Show and edit the Move panel's Z as the height of the object's bottom above the bed (world coordinates), instead of the object center."), 50, "bottom_referenced_z"));
    add_row(sec, create_item_checkbox(_L("Move arrows follow the view"), row(sec),
        _L("When a part bigger than the view is seen up close and its center is near or off the edge of the 3D view, the Move arrows start from a point of the part that is on screen, with a grey line back to the center. Moving works the same; the position shown is still the center's."), 50, "move_arrows_follow_view"));
    add_row(sec, create_item_checkbox(_L("Hide other plates while moving"), row(sec),
        _L("While the Move tool is open, show only the plate you are working on. The other plates and their objects come back when the Move tool closes, and a plate you drag onto reappears when you release."), 50, "hide_other_plates_on_move"));

    sec = begin_section(page, "view.preview", _L("G-code preview"));
    // OrcaSlicer #15769 (libvgcode stage 3): the view type the sliced preview opens with.
    std::vector<wxString>    preview_view_type_labels;
    std::vector<std::string> preview_view_type_values;
    for (const auto& [value, label] : GCodeViewer::default_view_type_choices()) {
        preview_view_type_values.push_back(value);
        preview_view_type_labels.push_back(from_u8(label));
    }
    add_row(sec, create_item_combobox(_L("Default preview view type"), row(sec),
        _L("The color scheme the sliced preview opens with.\n"
           "Automatic: Filament for multi material prints, Line Type for single material ones.\n"
           "Last used: the view type you selected last.\n"
           "Any other value always opens that view type.\n"
           "You can still switch the view type in the preview afterwards."),
        "preview_default_view_type", preview_view_type_labels, preview_view_type_values));
    // OrcaSlicer #14705 / #15001 (libvgcode stage 3): darken the layers below the one the layer slider shows.
    add_row(sec, create_item_checkbox(_L("Dim lower layers in the G-code preview"), row(sec),
        _L("When scrubbing the layer slider in the sliced preview, render the layers below the current one darkened so that only the layer being viewed is shown at full brightness."),
        50, "preview_dim_previous_layers"));
    add_row(sec, create_item_input(_L("Dimmed layer brightness"), _L("%"), row(sec),
        _L("How brightly the dimmed layers are rendered when \"Dim lower layers\" is on: 99% is barely darkened, 0% renders them black."),
        "preview_dim_previous_layers_brightness", [this](wxString value) {
            long brightness = 40;
            if (!value.ToLong(&brightness))
                brightness = 40;
            brightness = std::clamp(brightness, 0L, 99L);
            app_config->set("preview_dim_previous_layers_brightness", std::to_string(brightness));
            if (Plater* plater = wxGetApp().plater()) {
                if (GLCanvas3D* canvas = plater->get_preview_canvas3D()) {
                    canvas->get_gcode_viewer().set_dim_previous_layers_brightness(0.01f * float(brightness));
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
            }
        }), true);

    // Orca #13538: Graphics (Orca's own Graphics tab).
    sec = begin_section(page, "view.rendering", _L("Rendering quality"));
    add_row(sec, create_item_combobox(_L("MSAA Multiplier"), row(sec),
        _L("Set the Multi-Sample Anti-Aliasing level.\n"
           "Higher values result in smoother edges, but the impact on performance is exponential.\n"
           "Lower values improve performance, at the cost of jagged edges.\n"
           "If disabled, it is recommended to enable FXAA to reduce jagged edges with minimal performance impact.\n\n"
           "Requires application restart."),
        SETTING_OPENGL_AA_SAMPLES, { _L("Disabled"), "2x", "4x", "8x", "16x" }, { "0", "2", "4", "8", "16" }));
    add_row(sec, create_item_checkbox(_L("FXAA post-processing"), row(sec),
        _L("Applies Fast Approximate Anti-Aliasing as a screen-space pass.\n"
           "Useful for disabling or reducing the MSAA setting to improve performance.\n\n"
           "Takes effect immediately."),
        50, SETTING_OPENGL_FXAA_ENABLED));
    // Orca #14080 / #14724: smooth normals, for the model whether or not the realistic view is on.
    add_row(sec, create_item_checkbox(_L("Smooth normals"), row(sec),
        _L("Applies smooth normals to the model.\n\nRequires manual scene reload to take effect "
           "(right-click on 3D view > \"Reload All\")."),
        50, SETTING_OPENGL_PHONG_SMOOTH_NORMALS));
    add_row(sec, create_item_input(_L("FPS cap"), _L("FPS (0 = unlimited)"), row(sec),
        _L("Limits viewport frame rate to reduce GPU load and power usage.\n"
           "Set to 0 for unlimited frame rate."),
        SETTING_OPENGL_FPS_CAP, [this](wxString value) {
            long fps_cap = 0;
            if (!value.ToLong(&fps_cap))
                fps_cap = 0;
            fps_cap = std::clamp(fps_cap, 0L, 240L);
            app_config->set(SETTING_OPENGL_FPS_CAP, std::to_string(fps_cap));
        }));
    add_row(sec, create_item_checkbox(_L("Show FPS overlay"), row(sec),
        _L("Displays current viewport FPS in the top-right corner."), 50, SETTING_OPENGL_SHOW_FPS_OVERLAY));

    // Orca #13704: realistic view (also View > Realistic View).
    sec = begin_section(page, "view.realistic", _L("Realistic view"));
    add_row(sec, create_item_checkbox(_L("Realistic view"), row(sec),
        _L("Renders the objects of the 3D view more realistically, with the options below. Also in View > Realistic View."),
        50, SETTING_OPENGL_REALISTIC_MODE));
    add_row(sec, create_item_checkbox(_L("Phong shading"), row(sec),
        _L("Uses Phong shading inside realistic view."), 50, SETTING_OPENGL_REALISTIC_PHONG), true);
    {
        const std::vector<boost::filesystem::path> files =
            realistic_env_map_files(boost::filesystem::path(resources_dir()), boost::filesystem::path(data_dir()));
        std::vector<wxString>     labels{ _L("Disabled") };
        std::vector<std::string>  ids{ SETTING_OPENGL_REALISTIC_ENV_MAP_DISABLED };
        for (const boost::filesystem::path &file : files) {
            ids.push_back(file.filename().string());
            labels.push_back(wxString::FromUTF8(file.stem().string()));
        }
        unsigned int current_index = 0;
        const std::string stored   = app_config->get(SETTING_OPENGL_REALISTIC_ENV_MAP);
        if (!stored.empty()) {
            auto it = std::find(ids.begin(), ids.end(), stored);
            if (it != ids.end())
                current_index = static_cast<unsigned int>(it - ids.begin());
            else if (ids.size() > 1)
                current_index = 1; // a map no longer there draws the first one
        }
        auto [sizer, combobox] = create_item_combobox_base(_L("Environment map"), row(sec),
            _L("Reflects a studio environment on the objects in realistic view, which shows the curvature and finish of their "
               "surfaces. The environment stays fixed in the scene, so the reflections move as the camera turns.\n"
               "Requires Phong shading, and looks best with Smooth normals on.\n"
               "To add your own images, copy them to the env_maps folder inside the configuration folder (Help > Show "
               "Configuration Folder) and reopen Preferences. Use equirectangular PNG or JPG images, ideally about twice as wide "
               "as they are high, with the sky at the top and left and right edges that meet."),
            SETTING_OPENGL_REALISTIC_ENV_MAP, labels, current_index);
        m_env_map_combobox = combobox;
        combobox->GetDropDown().Bind(wxEVT_COMBOBOX, [this, ids](wxCommandEvent &e) {
            const int sel = e.GetSelection();
            if (sel >= 0 && size_t(sel) < ids.size())
                app_config->set(SETTING_OPENGL_REALISTIC_ENV_MAP, ids[size_t(sel)]);
            if (Plater *plater = wxGetApp().plater())
                if (GLCanvas3D *canvas = plater->get_current_canvas3D()) {
                    canvas->set_as_dirty();
                    canvas->request_extra_frame();
                }
            e.Skip();
        });
        // The maps' names are longer than the usual combo box: wide enough for them, the user's own files up to a limit.
        int text_width = 0;
        for (const wxString &label : labels)
            text_width = std::max(text_width, combobox->GetTextExtent(label).x);
        combobox->SetMinSize(wxSize(std::clamp(text_width + FromDIP(40), FromDIP(160), FromDIP(260)), combobox->GetMinSize().y));
        combobox->GetDropDown().SetUseContentWidth(true);
        add_row(sec, sizer, true);
        update_env_map_rows();
    }
    add_row(sec, create_item_checkbox(_L("SSAO ambient occlusion"), row(sec),
        _L("Applies SSAO in realistic view."), 50, SETTING_OPENGL_PHONG_SSAO), true);
    add_row(sec, create_item_checkbox(_L("Shadows"), row(sec),
        _L("Renders cast shadows on the plate, other objects, and each object onto itself in realistic view."), 50, SETTING_OPENGL_PHONG_BASIC_PLATE_SHADOWS), true);

    return page;
}

void PreferencesDialog::update_env_map_rows()
{
    if (m_env_map_combobox)
        m_env_map_combobox->Enable(app_config->get_bool(SETTING_OPENGL_REALISTIC_PHONG));
}

wxWindow* PreferencesDialog::create_page_projects()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "projects.opening", _L("Opening projects"));
    std::vector<wxString> projectLoadSettingsBehaviourOptions = {_L("Load All"), _L("Ask When Relevant"), _L("Always Ask"), _L("Load Geometry Only"), _L("Load Geometry With Object Settings")};
    std::vector<string> projectLoadSettingsConfigOptions = { OPTION_PROJECT_LOAD_BEHAVIOUR_LOAD_ALL, OPTION_PROJECT_LOAD_BEHAVIOUR_ASK_WHEN_RELEVANT, OPTION_PROJECT_LOAD_BEHAVIOUR_ALWAYS_ASK, OPTION_PROJECT_LOAD_BEHAVIOUR_LOAD_GEOMETRY, OPTION_PROJECT_LOAD_BEHAVIOUR_LOAD_GEOMETRY_WITH_SETTINGS };
    add_row(sec, create_item_combobox(_L("Load Behaviour"), row(sec), _L("Should printer/filament/process settings be loaded when opening a .3mf? \"Load Geometry Only\" adds the models without their object settings; \"Load Geometry With Object Settings\" adds the models and keeps the settings set on each object, part and modifier."), SETTING_PROJECT_LOAD_BEHAVIOUR, projectLoadSettingsBehaviourOptions, projectLoadSettingsConfigOptions));

    // Project strip P3 (D7): a project file double-clicked in Explorer / Finder while EdgeSlicer runs ("Allow only one
    // instance" on) opens as another project in the strip, or in place of the current one as before.
    std::vector<wxString>    shellOpenOptions       = { _L("New project tab"), _L("The current project") };
    std::vector<std::string> shellOpenConfigOptions = { "strip", "replace" };
    add_row(sec, create_item_combobox(_L("Open project files from Explorer / Finder in"), row(sec),
                                      _L("Where a project file opened from Explorer or Finder goes while EdgeSlicer is running (with \"Allow only one EdgeSlicer instance\" on)."),
                                      "project_strip_shell_open", shellOpenOptions, shellOpenConfigOptions));
    add_row(sec, create_item_checkbox(_L("Keep my printer when opening project files"), row(sec),
        _L("When opening a project made for another printer, switch back to the last printer you selected or sliced with, instead of the printer embedded in the file."), 50, "keep_printer_on_open"));
    add_row(sec, create_item_checkbox(_L("Auto-Drop imported models"), row(sec),
        _L("Imported models start with Auto-Drop on, so they rest on the build plate. When off, they start with Auto-Drop off and keep the Z position stored in the file. Each object's Auto-Drop can be changed later from its right-click menu."), 50, "auto_drop_on_import"));
    add_row(sec, create_item_checkbox(_L("Show the step mesh parameter setting dialog."), row(sec), _L("If enabled,a parameter settings dialog will appear during STEP file import."), 50, "enable_step_mesh_setting"));

    sec = begin_section(page, "projects.warnings", _L("Warnings when loading"));
    add_row(sec, create_item_checkbox(_L("Skip Settings Mapping Warnings"), row(sec),
        _L("Don't show warnings about unrecognized or invalid settings replaced while loading project files; the defaults or automatic fixes are applied silently."), 50, "skip_settings_mapping_warnings"));
    add_row(sec, create_item_checkbox(_L("No warnings when loading 3MF with modified G-code"), row(sec), _L("No warnings when loading 3MF with modified G-code"), 50, "no_warn_when_modified_gcodes"));
    add_row(sec, create_item_button(_L("Clear my choice on the unsaved projects."), _L("Clear"), row(sec), L"", _L("Clear my choice on the unsaved projects."), []() {
        wxGetApp().app_config->set("save_project_choise", "");
    }));

    sec = begin_section(page, "projects.recent", _L("Project strip and recent files"));
    // Project strip P4: each open project keeps a live Plater (its model, slice and preview), so the count bounds memory.
    add_row(sec, create_item_input(_L("Maximum open projects"), "", row(sec),
                                   _L("How many projects the project strip keeps open (2 to 16, 8 by default). Each one stays loaded, sliced "
                                      "results included, so more open projects use more memory. At the limit you are asked which one to close."),
                                   "project_strip_max_open", [](wxString) {}));
    add_row(sec, create_item_input(_L("Maximum recent files"), "", row(sec), _L("Maximum count of recent files"), "max_recent_count", [](wxString value) {
        long max = 0;
        if (value.ToLong(&max))
            wxGetApp().mainframe->set_max_recent_count(max);
    }));
    add_row(sec, create_item_checkbox(_L("Add model files (stl/step) to recent file list."), row(sec), _L("Add model files (stl/step) to recent file list."), 50, "recent_models"));

    sec = begin_section(page, "projects.saving", _L("Saving and backup"));
    {
        wxWindow* parent = row(sec);
        auto item_autosave = create_item_checkbox(_L("Auto-Save project"), parent,
            _L("Periodically save the project to its own file. Only projects that have already been saved once are auto-saved."), 50, "autosave_switch");
        item_autosave->Add(create_item_autosave_input(_L("every"), parent, _L("The period of auto-save in seconds."), "autosave_interval"), 0, wxLEFT, 0);
        add_row(sec, item_autosave);
    }
    {
        wxWindow* parent = row(sec);
        auto item_backup = create_item_checkbox(_L("Auto-Backup"), parent, _L("Backup your project periodically for restoring from the occasional crash."), 50, "backup_switch");
        item_backup->Add(create_item_backup_input(_L("every"), parent, _L("The period of backup in seconds."), "backup_interval"), 0, wxLEFT, 0);
        add_row(sec, item_backup);
    }

    sec = begin_section(page, "projects.folders", _L("Folders"));
    add_row(sec, create_item_downloads(row(sec), 50, "download_path"));
    add_row(sec, create_item_vault_downloads_dir(row(sec),
        _L("Where files you download from a vault on the Home tab go. A vault can have its own folder in its settings. "
           "The folder is added to your Library the first time a file lands in it.")));
    // ZIP files (PR C): extraction folder clean-up.
    add_row(sec, create_item_zip_work_folder(row(sec),
        _L("Where files opened from a ZIP are extracted. Set zip_work_dir in the configuration file to use another folder.")));
    add_row(sec, create_item_checkbox(_L("Delete extracted ZIP files automatically"), row(sec),
        _L("Files you open from a ZIP are extracted to a local folder. When this is on, extraction folders older than the "
           "number of days below are deleted in the background at startup and after a ZIP is opened. Folders used by the "
           "open project are never deleted."),
        50, ZIP_WORK_CLEANUP_KEY));
    add_row(sec, create_item_input(_L("Delete after"), _L("days"), row(sec),
        _L("How old an extraction folder must be before it is deleted automatically (1 to 3650 days)."), ZIP_WORK_CLEANUP_DAYS_KEY,
        [this](wxString value) {
            app_config->set(ZIP_WORK_CLEANUP_DAYS_KEY, std::to_string(zip_cleanup_days_from_value(into_u8(value))));
        }), true);
#ifdef EDGE_PYTHON_PLUGINS
    // Plugin imports (PR 3): kept for Reload from disk, cleaned like the ZIP work folder.
    PluginImportCleanup::ensure_defaults(app_config);
    add_row(sec, create_item_plugin_imports_folder(row(sec),
        _L("Where files a plugin adds to the plate are kept, so Reload from disk works. Plugins cannot read or change this folder.")));
    add_row(sec, create_item_checkbox(_L("Delete files from plugins automatically"), row(sec),
        _L("When this is on, files plugins added are deleted in the background after the number of days below, and the "
           "oldest go first once a plugin's files pass 2 GB. Files the objects on the plate came from are never deleted."),
        50, PluginImportCleanup::CLEANUP_KEY));
    add_row(sec, create_item_input(_L("Delete after"), _L("days"), row(sec),
        _L("How old a plugin's files must be before they are deleted automatically (1 to 3650 days)."), PluginImportCleanup::CLEANUP_DAYS_KEY,
        [this](wxString value) {
            app_config->set(PluginImportCleanup::CLEANUP_DAYS_KEY, std::to_string(zip_cleanup_days_from_value(into_u8(value))));
        }), true);
#endif

#ifdef _WIN32
    sec = begin_section(page, "projects.associations", _L("Associate files to EdgeSlicer"));
    add_row(sec, create_item_checkbox(_L("Associate .3mf files to EdgeSlicer"), row(sec),
                                      _L("If enabled, sets EdgeSlicer as default application to open .3mf files"), 50, "associate_3mf"));
    add_row(sec, create_item_checkbox(_L("Associate .stl files to EdgeSlicer"), row(sec),
                                      _L("If enabled, sets EdgeSlicer as default application to open .stl files"), 50, "associate_stl"));
    add_row(sec, create_item_checkbox(_L("Associate .step/.stp files to EdgeSlicer"), row(sec),
                                      _L("If enabled, sets EdgeSlicer as default application to open .step files"), 50, "associate_step"));

    sec = begin_section(page, "projects.links", _L("Associate web links to EdgeSlicer"), false);
    add_row(sec, create_item_link_association(row(sec), L"orcaslicer", "Printables.com (Orca links)"));
    add_row(sec, create_item_link_association(row(sec), L"prusaslicer", "Printables.com"));
    add_row(sec, create_item_link_association(row(sec), L"bambustudio", "Makerworld.com"));
    add_row(sec, create_item_link_association(row(sec), L"cura", "Thingiverse.com"));
#endif // _WIN32

    return page;
}

wxWindow* PreferencesDialog::create_page_slicing()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "slicing.slicing", _L("Slicing"));
    add_row(sec, create_item_auto_reslice(_L("Auto slice after changes"), row(sec),
        _L("If enabled, EdgeSlicer slices again by itself whenever a slicing-related setting changes."),
        _L("Delay in seconds before auto slicing starts, allowing multiple edits to be grouped. Use 0 to slice immediately.")));
    add_row(sec, create_item_checkbox(_L("Warn when memory is low during slicing"), row(sec),
        _L("When the PC is nearly out of free memory during slicing, pause and ask whether to continue. "
           "Turn this off to keep slicing without asking (a notice and a log line are still shown). "
           "The trade-off: if the PC really runs out of memory, the slicer may freeze or crash and unsaved work can be lost. "
           "Slicing started from the phone or hub is always stopped when memory runs out, regardless of this setting."),
        50, "warn_low_memory_slicing"));
    add_row(sec, create_item_checkbox(_L("Run post-processing after slicing (the preview shows the result)"), row(sec),
        _L("Run the process's post-processing scripts and post-processing plugins right after each slice, on the plate's G-code, "
           "so the preview's toolpaths and G-code view, and every export, upload or sliced 3MF, show exactly what the "
           "scripts made (the time and filament estimates stay those of the slice). The export then uses that G-code as it "
           "is and does not run the scripts again.\n"
           "At slice time the scripts see SLIC3R_PP_HOST=File and, as SLIC3R_PP_OUTPUT_NAME, the default export file name "
           "in a temporary folder (the real folder and a print host are not known yet). A file name a script asks for "
           "(the .output_name file) is applied when you export or upload.\n"
           "Turn this off for a script that misbehaves when run on every slice, needs the print host's name, or needs the "
           "final export path: the scripts then run when you export or upload, and the preview shows the G-code from before them.\n"
           "Bambu Lab printers always run post-processing after slicing, whatever this setting says: their send path needs it."),
        50, "post_process_after_slicing"));
    {
        // Low RAM slicing mode (design_low_memory_slicing.md D1/D2). Applied when the next slice starts.
        std::vector<wxString>    memoryModeOptions       = { _L("Auto"), _L("Normal"), _L("Low RAM") };
        std::vector<std::string> memoryModeConfigOptions = { "auto", "normal", "low" };
        unsigned int memoryModeIndex = 0;
        {
            const std::string current = app_config->get("memory_mode");
            auto it = std::find(memoryModeConfigOptions.begin(), memoryModeConfigOptions.end(), current);
            if (it != memoryModeConfigOptions.end())
                memoryModeIndex = unsigned(it - memoryModeConfigOptions.begin());
        }
        auto [memoryModeSizer, memoryModeCombo] = create_item_combobox_base(_L("Memory use while slicing"), row(sec),
            _L("Low RAM keeps less in memory so big and multi-plate projects slice on PCs with 8 GB of RAM or less. "
               "It slices with fewer threads at once, so slicing is slower, and it warns earlier when memory runs low. "
               "A sliced plate you leave keeps only its G-code: going back to it re-reads its preview from the G-code, "
               "and editing it slices it again from the start. "
               "The preview leaves travel moves out until you show them, undo keeps fewer steps after heavy mesh edits, "
               "and auto slicing is off. "
               "The G-code is exactly the same.\n"
               "Auto: Low RAM on PCs with 8 GB of RAM or less, Normal otherwise."),
            "memory_mode", memoryModeOptions, memoryModeIndex);
        memoryModeCombo->GetDropDown().Bind(wxEVT_COMBOBOX, [this, memoryModeConfigOptions](wxCommandEvent &e) {
            const int sel = e.GetSelection();
            if (sel >= 0 && size_t(sel) < memoryModeConfigOptions.size()) {
                app_config->set("memory_mode", memoryModeConfigOptions[sel]);
                // Low RAM mode PR 3 (D5): grey or restore "Auto slice after changes" at once.
                update_auto_reslice_for_memory_mode(memoryModeConfigOptions[sel]);
            }
            e.Skip();
        });
        add_row(sec, memoryModeSizer);
        update_auto_reslice_for_memory_mode(app_config->get("memory_mode"));
    }
    add_row(sec, create_item_checkbox(_L("Auto arrange plate after cloning"), row(sec), _L("Auto arrange plate after object cloning"), 50, "auto_arrange"));
    add_row(sec, create_item_checkbox(_L("Show options when adding a primitive"), row(sec),
        _L("If enabled, a dialog asks for the dimensions of a primitive shape before it is added."), 50, "enable_primitive_size_dialog"));
    add_row(sec, create_item_checkbox(_L("Show print-by-object caution notices"), row(sec),
        _L("Show the advisory notices suggesting auto-arrange, and the pre-slice caution, when Print sequence is set to \"By object\". Turn off here or via \"Do not show again\" on the notice itself."), 50, "show_print_by_object_caution"));
    add_row(sec, create_item_checkbox(_L("Warn when infill can make the printer vibrate"), row(sec),
        _L("After slicing, show a notice when Gyroid, Honeycomb or 3D Honeycomb sparse infill prints at 10000 mm/s² or more, "
           "which can make the printer vibrate and get noisy. It is advice only and never stops a slice or a print."),
        50, INFILL_VIBRATION_WARN_CONFIG_KEY));
    add_row(sec, create_item_checkbox(_L("Allow high/low temperature filament mixing"), row(sec), _L("If enabled, allows printing with both high-temperature and low-temperature filaments simultaneously."), 50, "allow_filament_temp_mixing",
        [this](bool new_val, bool old_val) -> bool {
            // Only confirm when turning ON; allow turning OFF without dialog.
            if (!new_val)
                return false;

            wxString msg = _L("Mixing materials with significantly different printing temperatures may result in:\n"
                              "· Extruder clogging\n"
                              "· Nozzle damage\n"
                              "· Layer adhesion issues\n\n"
                              "Do you want to enable this feature?");
            MessageDialog dlg(this, msg, _L("High and Low Temperature Material Mixing Risk"), wxICON_WARNING | wxOK | wxCANCEL);
            dlg.SetButtonLabel(wxID_OK, _L("Confirm"));
            dlg.SetButtonLabel(wxID_CANCEL, _L("Cancel"));
            return dlg.ShowModal() == wxID_OK;
        }));

    sec = begin_section(page, "slicing.flushing", _L("Flushing volumes"));
    add_row(sec, create_item_checkbox(_L("Flushing volumes: Auto-calculate every time the color changed."), row(sec), _L("If enabled, auto-calculate every time the color changed."), 50, "auto_calculate"));
    add_row(sec, create_item_checkbox(_L("Flushing volumes: Auto-calculate every time when the filament is changed."), row(sec), _L("If enabled, auto-calculate every time when filament is changed"), 50, "auto_calculate_when_filament_change"));

    sec = begin_section(page, "slicing.presets", _L("Presets"));
    add_row(sec, create_item_checkbox(_L("Remember printer configuration"), row(sec), _L("If enabled, Orca will remember and switch filament/process configuration for each printer automatically."), 50, "remember_printer_config"));
    add_row(sec, create_item_checkbox(_L("Remember last print action"), row(sec),
        _L("If enabled, EdgeSlicer will remember the last selected option in the print button's dropdown (for example Print, Print plate, Export plate sliced file, or Export G-code file) and restore it on the next startup and when the printer or preset changes, when the current printer still offers it."),
        50, "remember_print_action"));
    add_row(sec, create_item_checkbox(_L("Hide generic filaments when the printer has its own"), row(sec),
        _L("Leave a generic library filament (\"<name> @System\") out of the sidebar filament lists and Apply All when the printer has its own preset of the same filament installed, so the printer's tuned preset is the one you pick. The filament you have selected always stays in the list, and the Filament settings tab still lists every preset."),
        50, "hide_generic_filament_dupes"));
    add_row(sec, create_item_checkbox(_L("Prefer Last Used Print Profile"), row(sec),
        _L("When a project's print profile is not available, pick the profile you last used at the same layer height instead of the first compatible one."), 50, "prefer_last_print_profile"));
    add_row(sec, create_item_checkbox(_L("Apply clean G-code updates to copied printers and filaments automatically"), row(sec),
        _L("When EdgeSlicer updates a system printer's machine G-code (or a system filament's filament G-code) and your copy has its "
           "own edited G-code, the update is merged into your G-code at startup when the two do not overlap. The preset file keeps "
           "your old text until you save the preset. Off: you are told about the update and review it yourself (Printer settings > "
           "Machine G-code, Filament settings > Advanced). Updates that overlap your edits are never applied automatically. "
           "Takes effect at the next start."),
        50, "gcode_sync_auto_apply"));
    add_row(sec, create_item_button(_L("Clear my choice on the unsaved presets."), _L("Clear"), row(sec), L"", _L("Clear my choice on the unsaved presets."), []() {
        wxGetApp().app_config->set("save_preset_choise", "");
    }));

    sec = begin_section(page, "slicing.bambu_presets", _L("Bambu Studio presets"));
    add_row(sec, create_item_checkbox(_L("Import Bambu Studio user presets"), row(sec),
        _L("At startup, mirror your custom Bambu Studio print & filament presets into EdgeSlicer so they are usable here too. One-way (Bambu Studio stays the source); your own presets and deletions are preserved. Takes effect after restart."), 50, "sync_bambu_user_presets"));
    add_row(sec, create_item_button(_L("Import from Bambu Studio now"), _L("Sync now"), row(sec),
        _L("Import from Bambu Studio now"),
        _L("Re-run the one-way import of your Bambu Studio custom print/filament/machine presets and refresh the lists immediately."),
        []() { wxGetApp().sync_bambu_user_presets(true); }));
    // Recovery affordance: an earlier build could delete mirrored presets it had copied (a Bambu
    // preset the loader could not parse was removed from disk and flagged deleted in the manifest,
    // so it was never pulled again). Clearing the flags makes the next sync restore them from
    // Bambu Studio, which still has every one of them.
    add_row(sec, create_item_button(_L("Re-import presets removed earlier"), _L("Re-pull all"), row(sec),
        _L("Re-import presets removed earlier"),
        _L("Forget which mirrored presets were removed from this slicer, so the next import pulls them "
           "back from Bambu Studio. Your own presets are untouched."),
        []() {
            int cleared = repull_mirrored_presets();
            wxGetApp().sync_bambu_user_presets(true);
            MessageDialog(nullptr,
                wxString::Format(_L("Re-imported %d preset(s) that had been removed from this slicer."), cleared),
                _L("Import from Bambu Studio"), wxICON_INFORMATION | wxOK).ShowModal();
        }));

    sec = begin_section(page, "slicing.cost", _L("Cost"));
    // The key keeps its first name (gcode_include_filament_prices) so existing settings carry over.
    add_row(sec, create_item_checkbox(_L("Include costs in exported G-code"), row(sec),
        _L("Write your costs into G-code you export or send to a printer, and into the settings of an exported "
           "3MF with G-code: the filament prices (the \"; filament cost\" and \"; total filament cost\" lines, "
           "filament_cost) and the machine rate (time_cost). Off by default, so a file you share does not tell "
           "anyone what you pay for filament or charge per hour; the rest of the file is the same either way. "
           "With it off, the cost of a G-code opened on its own reads \"not in file\"; projects and sliced plates "
           "still show their cost here."), 50, "gcode_include_filament_prices"));
    currency_symbol(); // the locale's symbol becomes the stored default the first time
    add_row(sec, create_item_text_input(_L("Currency symbol"), row(sec),
        _L("Shown before every price and cost (filament prices, machine rates, the cost after slicing). A label only: prices are never "
           "converted. Leave it empty for plain numbers."), "cost_currency_symbol"));
    add_row(sec, create_item_button(_L("Your own costs"), _L("Costs") + dots, row(sec),
        _L("Filament prices per kilogram and machine rates per hour that apply over the presets' values"),
        _L("Open the Costs window"), [this]() { show_costs_dialog(this); }));

    return page;
}

wxWindow* PreferencesDialog::create_page_devices()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "devices.bambu", _L("Bambu Network"));
    add_row(sec, create_item_checkbox(_L("Enable Bambu network plugin"), row(sec),
        _L("Connect to Bambu Lab printers (cloud login or LAN). The plug-in is downloaded from Bambu on first use; takes effect after restarting."), 50, "installed_networking"));
    add_row(sec, create_item_checkbox(_L("Stealth mode (no Bambu cloud telemetry)"), row(sec),
        _L("Stops data transmission to Bambu's cloud services. Safe to enable for LAN-only use; disable it to sign in to a Bambu account."), 50, "stealth_mode"), true);
    // "New Bambu LiveView" (tests/plan_own_camera_view.md): on by default (AppConfig::set_defaults).
    // Read at every Play, so it applies without a restart.
    add_row(sec, create_item_checkbox(_L("New Bambu LiveView"), row(sec),
        _L("Play Bambu printer cameras on the Device tab through EdgeSlicer's own camera relay (go2rtc, the one the phone uses) "
           "instead of Bambu's camera files. Used for printers on the LAN with an access code; others keep the Bambu player. "
           "Turn it off to use Bambu's camera files instead. Applies the next time you press Play; no restart needed."),
        50, "liveview_go2rtc"), true);
    add_row(sec, create_item_checkbox(_L("Allow Abnormal Storage"), row(sec),
        _L("This allows the use of Storage that is marked as abnormal by the Printer.\nUse at your own risk, can cause issues!"), 50, "allow_abnormal_storage"), true);
    // The "Use legacy network plugin" switch is gone: EdgeSlicer ships one network plug-in and
    // ignores the legacy_networking setting (GUI_App resets it at start-up).

    sec = begin_section(page, "devices.accounts", _L("Accounts and devices"));
    add_row(sec, create_item_checkbox(_L("Sign in to my Snapmaker account automatically at startup"), row(sec),
        _L("If enabled, EdgeSlicer quietly reuses the Snapmaker account session saved from your last sign-in when it starts, "
           "so you do not have to sign in again. Nothing is shown; if there is no saved session you simply stay signed out."),
        50, "snapmaker_auto_login"));
    add_row(sec, create_item_checkbox(_L("Multi-device Management (Take effect after restarting EdgeSlicer)."), row(sec), _L("With this option enabled, you can send a task to multiple devices at the same time and manage multiple devices."), 50, "enable_multi_machine"));

    sec = begin_section(page, "devices.spoolman", _L("Spool Manager"));
    add_row(sec, create_item_checkbox(_L("Enable Spoolman integration"), row(sec),
        _L("Connect to a self-hosted Spoolman server for spool inventory and filament-usage tracking."), 50, "spoolman_enabled"));
    add_row(sec, create_item_text_input(_L("Server URL"), row(sec),
        _L("Spoolman server address, e.g. http://10.0.0.5:7912"), "spoolman_url"), true);
    add_row(sec, create_item_checkbox(_L("Deduct filament usage when sending a print"), row(sec),
        _L("After a job is sent to the printer, subtract the sliced filament weight from the spools bound to each slot in the Spool Manager."), 50, "spoolman_deduct"), true);

    // Ultra: hidden service mode. The hub passes SNORCA_HIDDEN explicitly for the slicers it starts,
    // so this only decides slicers started by hand (double-click, file association, command line).
    sec = begin_section(page, "devices.phone", _L("Phone access"));
    add_row(sec, create_item_checkbox(_L("Start hidden (serve the phone without a window)"), row(sec),
        _L("Slicers you start by hand run without a window and serve the phone in the background. Bring a window back from the hub's tray icon (Slicer windows > Show), the hub page, or the phone's \"Show on PC\". Slicers started from the phone are always hidden, and a hidden slicer shows itself when it needs a person at the PC."), 50, "start_hidden"));
    // Ultra (phone Snapmaker connect): a Snapmaker printer only answers a client holding the certificate it
    // issued at pairing, which the Device tab keeps in the web page alone. With this on, a connect made on
    // this PC leaves a copy under <datadir>/hub/snapmaker_keys.json so the phone can connect the printer
    // later. Off by default: it is a private key at rest.
    add_row(sec, create_item_checkbox(_L("Remember Snapmaker printer certificates so the phone can connect them"), row(sec),
        _L("After you connect a Snapmaker printer on the Device tab, keep its pairing certificate on this PC (under the data folder's hub\snapmaker_keys.json) so the phone's Devices tab can connect that printer without you at the PC. The certificate never leaves this PC. Off by default because it is a private key stored on disk."), 50, "snapmaker_remember_keys"));

    // Ultra (G-code archive): every file this PC uploads is kept, with the printer it went to, so
    // the phone can send it again later without the project being open.
    sec = begin_section(page, "devices.archive", _L("G-Code Archive"));
    add_row(sec, create_item_checkbox(_L("Store G-Code Files"), row(sec),
        _L("Keep a copy of every G-code file this PC sends to a printer - from here or from the phone - together with which printer it went to, so it can be sent again later without opening the project."), 50, "ultra_gcode_archive"));
    add_row(sec, create_item_gcode_archive_dir(row(sec),
        _L("Where the copies are kept. The default is a gcode_archive folder inside the data folder; the folder is created the first time a file is stored.")), true);
    add_row(sec, create_item_gcode_archive_max(row(sec),
        _L("How many stored files to keep. When a new file takes the count past this, the oldest ones are deleted with their details and previews.")), true);

    return page;
}

wxWindow* PreferencesDialog::create_page_advanced()
{
    wxWindow* page = new_page();

    PrefSection* sec = begin_section(page, "advanced.apps", _L("External apps"));
    // "Export & Open in Bambu Studio" looks for an installed Bambu Studio automatically
    // (registry / file association / default path); this lets a user whose install it cannot
    // find point at bambu-studio.exe directly. Left blank, discovery runs as usual.
    add_row(sec, create_item_text_input(_L("Bambu Studio path"), row(sec),
        _L("Only needed if \"Export & Open in Bambu Studio\" cannot find your Bambu Studio installation automatically. "
           "Full path to bambu-studio.exe (Windows), the BambuStudio.app bundle (macOS), or the executable (Linux)."),
        "bambu_studio_path"));
    // "Edit in Blender" finds Blender on its own (file association, usual install folders, PATH,
    // Snap, Flatpak); this is for an install it cannot find.
    add_row(sec, create_item_text_input(_L("Blender path"), row(sec),
        _L("Only needed if \"Edit in Blender\" cannot find Blender automatically. "
           "Full path to blender.exe (Windows), the Blender.app bundle (macOS), or the blender executable (Linux)."),
        "blender_path"));
    // "Edit in FreeCAD" finds FreeCAD on its own (file association, installed-programs list, usual
    // install folders, PATH, Snap, Flatpak); this is for an install it cannot find. The add-on adds
    // "Send to EdgeSlicer" and "Update EdgeSlicer" to FreeCAD for every document.
    add_row(sec, create_item_text_input(_L("FreeCAD path"), row(sec),
        _L("Only needed if \"Edit in FreeCAD\" cannot find FreeCAD automatically. "
           "Full path to FreeCAD.exe or its install folder (Windows), the FreeCAD.app bundle (macOS), or the FreeCAD executable or AppImage (Linux)."),
        "freecad_path"));
    add_row(sec, create_item_button(_L("FreeCAD add-on"), _L("Install FreeCAD add-on"), row(sec),
        _L("FreeCAD add-on"),
        _L("Copy the EdgeSlicer add-on into FreeCAD's user Mod folder (FreeCAD 0.21 and 1.x), so \"Send to EdgeSlicer\" "
           "and \"Update EdgeSlicer\" are on a toolbar in every FreeCAD document. Restart FreeCAD afterwards."),
        [this]() { FreeCADBridge::install_addon(this); }));

    // Home > Models (ModelBrowserPanel): Windows, and macOS versions that have what its isolation needs.
    // The Layerling tab (LayerlingPanel): an optional download, never bundled.
    bool model_browser = false;
#if defined(_WIN32) || defined(__APPLE__)
    model_browser = model_browser_supported();
#endif
    const bool layerling = layerling_supported();
    if (model_browser || layerling) {
        sec = begin_section(page, "advanced.tabs", _L("Optional tabs"));
        if (model_browser)
            add_row(sec, create_item_checkbox(_L("Model browser (beta)"), row(sec),
                                              _L("Adds Models to the Home tab: browse Printables, MakerWorld and Snapmaker Space inside "
                                                 "EdgeSlicer. It is a separate browser with its own logins and no access to EdgeSlicer; "
                                                 "model files you download there open here."),
                                              50, "model_browser_beta"));
        if (layerling)
            add_row(sec, create_item_checkbox(_L("Show the Layerling tab"), row(sec),
                                              _L("Adds a Layerling tab: a free CAD for 3D printing by henmedia (AGPL-3.0) that "
                                                 "EdgeSlicer can download from its GitHub releases and run on this computer. "
                                                 "What you export there goes onto the plate. Hiding the tab keeps Layerling "
                                                 "and your designs."),
                                              50, "show_layerling_tab"));
    }

#ifdef EDGE_PYTHON_PLUGINS
    // D10 / H7: Python plugins stay off until the user turns them on here (restart).
    sec = begin_section(page, "advanced.python", _L("Python plugins (experimental)"));
    add_row(sec, create_item_checkbox(
        _L("Enable Python plugins (takes effect after restarting EdgeSlicer)"), row(sec),
        _L("Runs Python plugins you install from Home > Plugins. Plugin code runs in a separate, sandboxed helper; "
           "installing or enabling a plugin still loads it into EdgeSlicer, so only install plugins you trust."),
        50, "enable_python_plugins"));
    add_row(sec, create_item_checkbox(
        _L("Allow plugins on the early slicing steps (unsandboxed)"), row(sec),
        _L("Lets slicing-pipeline plugins run on the slicing steps before G-code export. Those steps run inside "
           "EdgeSlicer with full access to your files, not in the sandbox. Off: such plugins only post-process "
           "the G-code, in the sandbox."),
        50, "python_plugins_in_process_steps",
        // Edge: agent test mode: no command switches the sandbox off, not even in a preference the test copy itself
        // ignores (plugin_prefs::enabled), for its data folder may be opened by a normal start later.
        [](bool want, bool) { return want && !AgentTestMode::refuse("letting plugins run without the sandbox"); }), true);
    add_row(sec, create_item_checkbox(
        _L("Allow plugins that are not signed by a known publisher"), row(sec),
        _L("A plugin you approved on this computer but that no shipped publisher key signs. Only applies to signed "
           "release builds; developer builds always allow them."),
        50, "python_plugins_allow_unsigned"), true);
    if (plugin_ipc::unconfined_platform_supported())
        add_row(sec, create_item_checkbox(
            _L("Allow plugins to run without the sandbox"), row(sec),
            _L("Adds \"Run without the sandbox\" to each plugin's menu in Home > Plugins. A plugin you switch runs like a normal "
               "program on this computer: it can read and change your files, your printers' access codes and your sign-in data, use "
               "the network, and start other programs. Off: every plugin runs in the sandbox."),
            50, plugin_prefs::k_allow_unconfined,
            [this](bool new_val, bool) { return new_val && PluginSandboxUi::confirm_allow(this); }), true);
#endif

    // Support: lets a user raise the log level without a developer build. Same app_config key and the
    // same combobox as the internal Develop page; the level is applied immediately and persisted.
    sec = begin_section(page, "advanced.troubleshooting", _L("Troubleshooting"));
    auto log_level_list = std::vector<wxString>{_L("fatal"), _L("error"), _L("warning"), _L("info"), _L("debug"), _L("trace")};
    add_row(sec, create_item_loglevel_combobox(_L("Log level"), row(sec),
        _L("How much detail goes into the log files in %APPDATA%\\EdgeSlicer\\log (Help > Show Configuration Folder). "
           "Use 'info' or 'debug' when sending a log for support; 'warning' is the default. "
           "Verbose levels (debug, trace) make the log files grow quickly, so set it back afterwards."),
        log_level_list));

    sec = begin_section(page, "advanced.develop", _L("Develop mode"), false);
    add_row(sec, create_item_checkbox(_L("Develop mode"), row(sec), _L("Develop mode"), 50, "developer_mode"));
    add_row(sec, create_item_checkbox(_L("Skip AMS blacklist check"), row(sec), _L("Skip AMS blacklist check"), 50, "skip_ams_blacklist_check"), true);
#ifdef _WIN32
    // Rust worker P1 (tests/design_paint_split_rust_worker.md D2): opt-in until the worker matches the built-in engine.
    add_row(sec, create_item_checkbox(_L("Paint Split: external engine"), row(sec),
        _L("Develop mode only. Paint Split computes Show cut and Apply in a separate process (edgeslicer-paint-split.exe next to "
           "EdgeSlicer.exe). When that process is missing, crashes or stops answering, the built-in engine is used instead. "
           "Takes effect the next time Paint Split opens."),
        50, "paint_split_worker"), true);
#endif

    return page;
}

// NOTE: this page is still never added to create()'s `pages` tab list (create_gui_page() itself
// is never called), so it remains unreachable from the UI. The one working control it built,
// the gizmo panel opacity slider, has been moved to create_page_view() (see
// create_item_gizmo_panel_opacity() usage there). "show_home_page" is left here unexposed: it is
// only ever set to a default in AppConfig::set_defaults() and is not read anywhere else, so a
// checkbox for it would not do anything yet.
void PreferencesDialog::create_gui_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

    auto title_index_and_tip = create_item_title(_L("Home page and daily tips"), page, _L("Home page and daily tips"));
    auto item_home_page      = create_item_checkbox(_L("Show home page on startup"), page, _L("Show home page on startup"), 50, "show_home_page");
    //auto item_daily_tip      = create_item_checkbox(_L("Show daily tip on startup"), page, _L("Show daily tip on startup"), 50, "show_daily_tips");

    auto title_tool_panels = create_item_title(_L("3D view tool panels"), page, _L("3D view tool panels"));
    auto item_panel_opacity = create_item_gizmo_panel_opacity(page,
        _L("Background opacity of the tool panels on the 3D view. Lower values let you see the model behind a docked panel. Applies immediately."));

    sizer_page->Add(title_index_and_tip, 0, wxTOP, 26);
    sizer_page->Add(item_home_page, 0, wxTOP, 6);
    //sizer_page->Add(item_daily_tip, 0, wxTOP, 6);
    sizer_page->Add(title_tool_panels, 0, wxTOP | wxEXPAND, FromDIP(20));
    sizer_page->Add(item_panel_opacity, 0, wxTOP, 6);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

void PreferencesDialog::create_sync_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

     auto title_sync_settingy   = create_item_title(_L("Sync settings"), page, _L("Sync settings"));
    auto item_user_sync        = create_item_checkbox(_L("User sync"), page, _L("User sync"), 50, "user_sync_switch");
    auto item_preset_sync      = create_item_checkbox(_L("Preset sync"), page, _L("Preset sync"), 50, "preset_sync_switch");
    auto item_preferences_sync = create_item_checkbox(_L("Preferences sync"), page, _L("Preferences sync"), 50, "preferences_sync_switch");

    sizer_page->Add(title_sync_settingy, 0, wxTOP, 26);
    sizer_page->Add(item_user_sync, 0, wxTOP, 6);
    sizer_page->Add(item_preset_sync, 0, wxTOP, 6);
    sizer_page->Add(item_preferences_sync, 0, wxTOP, 6);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

void PreferencesDialog::create_shortcuts_page()
{
    auto page = new wxWindow(this, wxID_ANY);
    wxBoxSizer *sizer_page = new wxBoxSizer(wxVERTICAL);

    auto title_view_control = create_item_title(_L("View control settings"), page, _L("View control settings"));
    std::vector<wxString> keyboard_supported;
    Split(app_config->get("keyboard_supported"), "/", keyboard_supported);

    std::vector<wxString> mouse_supported;
    Split(app_config->get("mouse_supported"), "/", mouse_supported);

    auto item_rotate_view = create_item_multiple_combobox(_L("Rotate of view"), page, _L("Rotate of view"), 10, "rotate_view", keyboard_supported,
                                                               mouse_supported);
    auto item_move_view   = create_item_multiple_combobox(_L("Move of view"), page, _L("Move of view"), 10, "move_view", keyboard_supported, mouse_supported);
    auto item_zoom_view   = create_item_multiple_combobox(_L("Zoom of view"), page, _L("Zoom of view"), 10, "rotate_view", keyboard_supported, mouse_supported);

    auto title_other = create_item_title(_L("Other"), page, _L("Other"));
    auto item_other  = create_item_checkbox(_L("Mouse wheel reverses when zooming"), page, _L("Mouse wheel reverses when zooming"), 50, "mouse_wheel");

    sizer_page->Add(title_view_control, 0, wxTOP, 26);
    sizer_page->Add(item_rotate_view, 0, wxTOP, 8);
    sizer_page->Add(item_move_view, 0, wxTOP, 8);
    sizer_page->Add(item_zoom_view, 0, wxTOP, 8);
    // sizer_page->Add(item_precise_control, 0, wxTOP, 0);
    sizer_page->Add(title_other, 0, wxTOP, 20);
    sizer_page->Add(item_other, 0, wxTOP, 5);

    page->SetSizer(sizer_page);
    page->Layout();
    sizer_page->Fit(page);
}

wxWindow* PreferencesDialog::create_debug_page()
{
    auto page = new wxWindow(m_scrolledWindow, wxID_ANY);
    page->SetBackgroundColour(*wxWHITE);

    m_internal_developer_mode_def = app_config->get("internal_developer_mode");
    m_websocket_debug_def = app_config->get("websocket_debug");
    m_backup_interval_def = app_config->get("backup_interval");
    m_iot_environment_def = app_config->get("iot_environment");

    wxBoxSizer *bSizer = new wxBoxSizer(wxVERTICAL);


    auto enable_ssl_for_mqtt = create_item_checkbox(_L("Enable SSL(MQTT)"), page, _L("Enable SSL(MQTT)"), 50, "enable_ssl_for_mqtt");
    auto enable_ssl_for_ftp = create_item_checkbox(_L("Enable SSL(FTP)"), page, _L("Enable SSL(MQTT)"), 50, "enable_ssl_for_ftp");
    auto item_internal_developer = create_item_checkbox(_L("Internal developer mode"), page, _L("Internal developer mode"), 50, "internal_developer_mode");

    auto title_log_level = create_item_title(_L("Log Level"), page, _L("Log Level"));
    auto log_level_list  = std::vector<wxString>{_L("fatal"), _L("error"), _L("warning"), _L("info"), _L("debug"), _L("trace")};
    auto loglevel_combox = create_item_loglevel_combobox(_L("Log Level"), page, _L("Log Level"), log_level_list);

    auto title_host = create_item_title(_L("Host Setting"), page, _L("Host Setting"));
    auto radio1     = create_item_radiobox(_L("DEV host: api-dev.bambu-lab.com/v1"), page, wxEmptyString, 50, 1, "dev_host");
    auto radio2     = create_item_radiobox(_L("QA  host: api-qa.bambu-lab.com/v1"), page, wxEmptyString, 50, 1, "qa_host");
    auto radio3     = create_item_radiobox(_L("PRE host: api-pre.bambu-lab.com/v1"), page, wxEmptyString, 50, 1, "pre_host");
    auto radio4     = create_item_radiobox(_L("Product host"), page, wxEmptyString, 50, 1, "product_host");

    if (m_iot_environment_def == ENV_DEV_HOST) {
        on_select_radio("dev_host");
    } else if (m_iot_environment_def == ENV_QAT_HOST) {
        on_select_radio("qa_host");
    } else if (m_iot_environment_def == ENV_PRE_HOST) {
        on_select_radio("pre_host");
    } else if (m_iot_environment_def == ENV_PRODUCT_HOST) {
        on_select_radio("product_host");
    }


    StateColor btn_bg_white(std::pair<wxColour, int>(AMS_CONTROL_DISABLE_COLOUR, StateColor::Disabled), std::pair<wxColour, int>(AMS_CONTROL_DISABLE_COLOUR, StateColor::Pressed),
        std::pair<wxColour, int>(AMS_CONTROL_DEF_BLOCK_BK_COLOUR, StateColor::Hovered),
        std::pair<wxColour, int>(AMS_CONTROL_WHITE_COLOUR, StateColor::Normal));
    StateColor btn_bd_white(std::pair<wxColour, int>(AMS_CONTROL_WHITE_COLOUR, StateColor::Disabled), std::pair<wxColour, int>(wxColour(38, 46, 48), StateColor::Enabled));

    Button* debug_button = new Button(page, _L("debug save button"));
    debug_button->SetStyle(ButtonStyle::Regular, ButtonType::Window);

    debug_button->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &e) {
        // success message box
        MessageDialog dialog(this, _L("save debug settings"), _L("DEBUG settings have been saved successfully!"), wxNO_DEFAULT | wxYES_NO | wxICON_INFORMATION);
        dialog.SetSize(400,-1);
        switch (dialog.ShowModal()) {
        case wxID_NO: {
            //if (m_developer_mode_def != app_config->get("developer_mode")) {
            //    app_config->set_bool("developer_mode", m_developer_mode_def == "true" ? true : false);
            //    m_developer_mode_ckeckbox->SetValue(m_developer_mode_def == "true" ? true : false);
            //}
            //if (m_internal_developer_mode_def != app_config->get("internal_developer_mode")) {
            //    app_config->set_bool("internal_developer_mode", m_internal_developer_mode_def == "true" ? true : false);
            //    m_internal_developer_mode_ckeckbox->SetValue(m_internal_developer_mode_def == "true" ? true : false);
            //}

            if (m_backup_interval_def != m_backup_interval_time) { m_backup_interval_textinput->GetTextCtrl()->SetValue(m_backup_interval_def); }

            if (m_iot_environment_def == ENV_DEV_HOST) {
                on_select_radio("dev_host");
            } else if (m_iot_environment_def == ENV_QAT_HOST) {
                on_select_radio("qa_host");
            } else if (m_iot_environment_def == ENV_PRE_HOST) {
                on_select_radio("pre_host");
            } else if (m_iot_environment_def == ENV_PRODUCT_HOST) {
                on_select_radio("product_host");
            }

            break;
        }

        case wxID_YES: {
            // bbs  domain changed
            auto param = get_select_radio(1);

            std::map<wxString, wxString> iot_environment_map;
            iot_environment_map["dev_host"] = ENV_DEV_HOST;
            iot_environment_map["qa_host"]  = ENV_QAT_HOST;
            iot_environment_map["pre_host"] = ENV_PRE_HOST;
            iot_environment_map["product_host"] = ENV_PRODUCT_HOST;

            //if (iot_environment_map[param] != m_iot_environment_def) {
            if (true) {
                NetworkAgent* agent = wxGetApp().getAgent();
                if (param == "dev_host") {
                    app_config->set("iot_environment", ENV_DEV_HOST);
                }
                else if (param == "qa_host") {
                    app_config->set("iot_environment", ENV_QAT_HOST);
                }
                else if (param == "pre_host") {
                    app_config->set("iot_environment", ENV_PRE_HOST);
                }
                else if (param == "product_host") {
                    app_config->set("iot_environment", ENV_PRODUCT_HOST);
                }



                AppConfig* config = GUI::wxGetApp().app_config;
                std::string country_code = config->get_country_code();
                if (agent) {
                    wxGetApp().request_user_logout();
                    agent->set_country_code(country_code);
                }
                ConfirmBeforeSendDialog confirm_dlg(this, wxID_ANY, _L("Warning"), ConfirmBeforeSendDialog::ButtonStyle::ONLY_CONFIRM);
                confirm_dlg.update_text(_L("Cloud environment switched, please login again!"));
                confirm_dlg.on_show();
            }

            // bbs  backup
            //app_config->set("backup_interval", std::string(m_backup_interval_time.mb_str()));
            app_config->save();
            Slic3r::set_backup_interval(boost::lexical_cast<long>(app_config->get("backup_interval")));

            this->Close();
            break;
        }
        }
    });


    bSizer->Add(enable_ssl_for_mqtt, 0, wxTOP, FromDIP(3));
    bSizer->Add(enable_ssl_for_ftp, 0, wxTOP, FromDIP(3));
    bSizer->Add(item_internal_developer, 0, wxTOP, FromDIP(3));
    bSizer->Add(title_log_level, 0, wxTOP| wxEXPAND, FromDIP(20));
    bSizer->Add(loglevel_combox, 0, wxTOP, FromDIP(3));
    bSizer->Add(title_host, 0, wxTOP| wxEXPAND, FromDIP(20));
    bSizer->Add(radio1, 0, wxEXPAND | wxTOP, FromDIP(3));
    bSizer->Add(radio2, 0, wxEXPAND | wxTOP, FromDIP(3));
    bSizer->Add(radio3, 0, wxEXPAND | wxTOP, FromDIP(3));
    bSizer->Add(radio4, 0, wxEXPAND | wxTOP, FromDIP(3));
    bSizer->Add(debug_button, 0, wxALIGN_CENTER_HORIZONTAL | wxTOP, FromDIP(15));

    page->SetSizer(bSizer);
    page->Layout();
    bSizer->Fit(page);
    return page;
}

void PreferencesDialog::on_select_radio(std::string param)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    auto                     groupid = 0;

    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_param_name == param) groupid = rs->m_groupid;
        it = it->GetNext();
    }

    it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_param_name == param) rs->m_radiobox->SetValue(true);
        if (rs->m_groupid == groupid && rs->m_param_name != param) rs->m_radiobox->SetValue(false);
        it = it->GetNext();
    }
}

wxString PreferencesDialog::get_select_radio(int groupid)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_radiobox->GetValue()) { return rs->m_param_name; }
        it = it->GetNext();
    }

    return wxEmptyString;
}

void PreferencesDialog::OnSelectRadio(wxMouseEvent &event)
{
    RadioSelectorList::compatibility_iterator it = m_radio_group.GetFirst();
    auto                     groupid = 0;

    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_radiobox->GetId() == event.GetId()) groupid = rs->m_groupid;
        it = it->GetNext();
    }

    it = m_radio_group.GetFirst();
    while (it) {
        RadioSelector *rs = it->GetData();
        if (rs->m_groupid == groupid && rs->m_radiobox->GetId() == event.GetId()) rs->m_radiobox->SetValue(true);
        if (rs->m_groupid == groupid && rs->m_radiobox->GetId() != event.GetId()) rs->m_radiobox->SetValue(false);
        it = it->GetNext();
    }
}


}} // namespace Slic3r::GUI
