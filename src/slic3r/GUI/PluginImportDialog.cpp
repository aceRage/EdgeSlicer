#include "PluginImportDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "NotificationManager.hpp"
#include "Plater.hpp"
#include "PluginImportCleanup.hpp"

#include <libslic3r/AppConfig.hpp>
#include <libslic3r/CustomModels.hpp>
#include <libslic3r/ZipWorkCleaner.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginHostUiMarshal.hpp>

#include <boost/log/trivial.hpp>

#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/radiobut.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/thread.h>

#include <cstdio>

namespace Slic3r {
namespace GUI {

namespace {

namespace pi = plugin_import;

wxString size_text(std::uint64_t bytes)
{
    char buf[64];
    if (bytes >= 1024ull * 1024ull)
        std::snprintf(buf, sizeof(buf), "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    else if (bytes >= 1024ull)
        std::snprintf(buf, sizeof(buf), "%.1f KB", double(bytes) / 1024.0);
    else
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    return wxString::FromUTF8(buf);
}

} // namespace

PluginImportDialog::PluginImportDialog(wxWindow* parent, const pi::DialogRequest& request)
    : wxDialog(parent, wxID_ANY, _L("Add files from a plugin"), wxDefaultPosition, wxDefaultSize, wxDEFAULT_DIALOG_STYLE)
{
    SetBackgroundColour(*wxWHITE);
    auto* top    = new wxBoxSizer(wxVERTICAL);
    const int pad = FromDIP(12);

    const wxString plugin = from_u8(request.plugin_name);
    auto* head = new wxStaticText(this, wxID_ANY,
                                  wxString::Format(_L_PLURAL("The plugin \"%s\" wants to add %d file to the plate.",
                                                             "The plugin \"%s\" wants to add %d files to the plate.", unsigned(request.files.size())),
                                                   plugin, int(request.files.size())));
    head->SetFont(head->GetFont().Bold());
    top->Add(head, 0, wxALL, pad);
    if (!request.title.empty())
        top->Add(new wxStaticText(this, wxID_ANY, from_u8(request.title)), 0, wxLEFT | wxRIGHT | wxBOTTOM, pad);
    if (!request.source.empty()) {
        // Display only: never a link, never fetched.
        auto* src = new wxStaticText(this, wxID_ANY, wxString::Format(_L("From: %s"), from_u8(request.source)));
        src->SetForegroundColour(wxColour(110, 110, 110));
        top->Add(src, 0, wxLEFT | wxRIGHT | wxBOTTOM, pad);
    }

    wxString list;
    for (const pi::StagedFile& f : request.files)
        list += wxString::Format("%s    %s, %s\n", from_u8(f.name), pi::file_kind_label(f.kind), size_text(f.size));
    if (!request.skipped.empty()) {
        list += "\n" + _L("Not added:") + "\n";
        for (const pi::SkippedFile& s : request.skipped)
            list += wxString::Format("%s: %s\n", from_u8(s.name), from_u8(s.reason));
    }
    auto* files = new wxTextCtrl(this, wxID_ANY, list, wxDefaultPosition, wxSize(FromDIP(520), FromDIP(140)),
                                 wxTE_MULTILINE | wxTE_READONLY | wxTE_DONTWRAP);
    top->Add(files, 1, wxEXPAND | wxLEFT | wxRIGHT, pad);

    if (request.offer_open_project) {
        // D7: a 3MF from a model site is untrusted. Geometry only is the default; opening it as the
        // project is the user's choice here, and then the untrusted-settings questions follow.
        top->AddSpacer(pad);
        m_geometry = new wxRadioButton(this, wxID_ANY, _L("Import geometry only"), wxDefaultPosition, wxDefaultSize, wxRB_GROUP);
        m_geometry->SetValue(true);
        top->Add(m_geometry, 0, wxLEFT | wxRIGHT, pad);
        if (request.project_has_settings) {
            m_with_settings = new wxRadioButton(this, wxID_ANY, _L("Import geometry with object settings"));
            top->Add(m_with_settings, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(4));
        }
        m_project = new wxRadioButton(this, wxID_ANY, _L("Open as project (replaces the current project)"));
        top->Add(m_project, 0, wxLEFT | wxRIGHT | wxTOP, FromDIP(4));
    }

    if (request.offer_always_allow) {
        top->AddSpacer(pad);
        m_always = new wxCheckBox(this, wxID_ANY, _L("Always allow imports from this plugin"));
        m_always->SetToolTip(_L("STL, STEP and OBJ files from this plugin are then added without this question. "
                                "3MF and ZIP files are always asked about. You can revoke this on the plugin's card."));
        top->Add(m_always, 0, wxLEFT | wxRIGHT, pad);
    }

    auto* buttons = new wxBoxSizer(wxHORIZONTAL);
    buttons->AddStretchSpacer();
    auto* import = new wxButton(this, wxID_OK, _L("Import"));
    auto* cancel = new wxButton(this, wxID_CANCEL, _L("Cancel"));
    buttons->Add(import, 0, wxRIGHT, FromDIP(8));
    buttons->Add(cancel, 0);
    top->Add(buttons, 0, wxEXPAND | wxALL, pad);
    cancel->SetFocus();
    SetEscapeId(wxID_CANCEL);

    SetSizerAndFit(top);
    CentreOnParent();
    wxGetApp().UpdateDlgDarkUI(this);
}

pi::DialogAnswer PluginImportDialog::answer() const
{
    pi::DialogAnswer a;
    a.import       = true;
    a.always_allow = m_always != nullptr && m_always->GetValue();
    if (m_project != nullptr && m_project->GetValue())
        a.mode = pi::ProjectMode::OpenAsProject;
    else if (m_with_settings != nullptr && m_with_settings->GetValue())
        a.mode = pi::ProjectMode::GeometryWithObjectSettings;
    return a;
}

namespace {

class GuiImportUi : public pi::ImportUi
{
public:
    pi::UiState state() override
    {
        if (wxTheApp == nullptr)
            return {};
        return plugin_host::run_on_ui_blocking([]() {
            pi::UiState s;
            // Session records name this install (the ZIP work folder's id), before any commit.
            if (wxGetApp().app_config != nullptr)
                pi::set_install_id(wxGetApp().app_config->get(ZIP_WORK_INSTALL_ID_KEY));
            Plater*     plater = wxGetApp().plater();
            s.has_plater       = plater != nullptr;
            if (plater != nullptr)
                s.preview_only = plater->only_gcode_mode() || plater->using_exported_file();
            MainFrame* frame = wxGetApp().mainframe;
            s.window_shown   = frame != nullptr && frame->IsShown();
            for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
                const auto* dlg = dynamic_cast<const wxDialog*>(node->GetData());
                // A plugin's own window may be modal: the import question stacks on it.
                if (dlg != nullptr && dlg->IsModal() && !PluginHostUi::is_plugin_window(dlg))
                    s.modal_open = true;
            }
            return s;
        });
    }

    pi::DialogAnswer ask(const pi::DialogRequest& request) override
    {
        if (wxTheApp == nullptr)
            return {};
        return plugin_host::run_on_ui_blocking([request]() {
            wxWindow* parent = wxGetApp().mainframe;
            for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
                auto* dlg = dynamic_cast<wxDialog*>(node->GetData());
                if (dlg != nullptr && dlg->IsModal() && dlg->IsShown())
                    parent = dlg; // above the plugin's own modal window
            }
            PluginImportDialog dlg(parent, request);
            if (dlg.ShowModal() != wxID_OK)
                return pi::DialogAnswer{};
            return dlg.answer();
        });
    }

    bool on_ui_thread() const override { return wxTheApp != nullptr && wxIsMainThread(); }

    void report_failure(const std::string& plugin_name, const std::string& reason) override
    {
        if (wxTheApp == nullptr)
            return;
        plugin_host::run_on_ui_blocking([plugin_name, reason]() {
            Plater* plater = wxGetApp().plater();
            if (NotificationManager* notifications = plater != nullptr ? plater->get_notification_manager() : nullptr; notifications != nullptr)
                notifications->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel,
                                                 into_u8(wxString::Format(_L("The plugin \"%s\" could not add a file. %s"), from_u8(plugin_name),
                                                                          from_u8(reason))));
            return true;
        });
    }

    bool project_has_object_settings(const boost::filesystem::path& path) override
    {
        try {
            return custom_models::project_3mf_has_object_settings(path);
        } catch (...) {
            return false;
        }
    }

    bool load(const pi::LoadRequest& request, std::string& error) override
    {
        if (wxTheApp == nullptr) {
            error = "EdgeSlicer is not running";
            return false;
        }
        const std::pair<bool, std::string> result = plugin_host::run_on_ui_blocking([request]() -> std::pair<bool, std::string> {
            Plater* plater = wxGetApp().plater();
            if (plater == nullptr)
                return {false, "no plater"};
            if (plater->only_gcode_mode() || plater->using_exported_file())
                return {false, "Cannot add models when in preview mode"};

            namespace fs = boost::filesystem;
            std::vector<fs::path> projects, models, zips;
            for (size_t i = 0; i < request.files.size(); ++i) {
                const pi::FileKind kind = i < request.kinds.size() ? request.kinds[i] : pi::FileKind::Stl;
                (kind == pi::FileKind::Zip ? zips : kind == pi::FileKind::ThreeMf ? projects : models).push_back(request.files[i]);
            }
            if (request.mode == pi::ProjectMode::OpenAsProject && projects.size() == 1 && request.files.size() == 1) {
                // The normal Open path: unsaved-changes question, then the untrusted-settings guard.
                plater->load_project(from_path(projects.front()));
                // Did it become the project (the user may cancel the unsaved-changes question)?
                bool became_project = false;
                if (!plater->get_project_filename().IsEmpty()) {
                    boost::system::error_code ec;
                    became_project = fs::equivalent(into_path(plater->get_project_filename()).parent_path(), projects.front().parent_path(), ec) && !ec;
                }
                if (!became_project)
                    return {false, std::string("the project was not opened")};
                // As for a project opened from a ZIP: the next Save is a Save As, so the user's
                // project never stays in the imports folder the clean-up empties.
                plater->set_opened_from_zip(true);
                PluginImportCleanup::start(PluginImportCleanup::Mode::Auto);
                return {true, std::string()};
            }

            const std::string label  = "Import from plugin " + request.plugin_name;
            bool              loaded = false;
            if (!projects.empty() || !models.empty()) {
                // One undo step for the models and 3MFs (geometry only: no LoadConfig, so a 3MF's
                // presets, post-processing and plugin settings are never applied).
                Plater::TakeSnapshot snapshot(plater, label);
                if (!projects.empty()) {
                    LoadStrategy strategy = LoadStrategy::LoadModel;
                    if (request.mode == pi::ProjectMode::GeometryWithObjectSettings)
                        strategy = strategy | LoadStrategy::KeepObjectSettings;
                    loaded = !plater->load_files(projects, strategy, false).empty() || loaded;
                }
                if (!models.empty())
                    loaded = !plater->load_files(models, LoadStrategy::LoadModel, false).empty() || loaded;
            }
            // A ZIP goes through the confined extraction with its own picker and undo step.
            for (const fs::path& zip : zips)
                loaded = plater->preview_zip_archive(zip) || loaded;

            if (NotificationManager* notifications = plater->get_notification_manager(); notifications != nullptr && loaded) {
                const std::string text = into_u8(wxString::Format(_L_PLURAL("Added %d file from the plugin \"%s\".",
                                                                            "Added %d files from the plugin \"%s\".", unsigned(request.files.size())),
                                                                  int(request.files.size()), from_u8(request.plugin_name)));
                if (request.asked) {
                    notifications->push_notification(NotificationType::CustomNotification,
                                                      NotificationManager::NotificationLevel::RegularNotificationLevel, text);
                } else {
                    // D6: added without a question, so the notification can take it back.
                    notifications->push_notification(
                        NotificationType::CustomNotification, NotificationManager::NotificationLevel::RegularNotificationLevel, text + " ",
                        into_u8(_L("Undo")), [label](wxEvtHandler*) {
                            if (Plater* p = wxGetApp().plater()) {
                                std::string top;
                                p->undo_redo_topmost_string_getter(true, top);
                                if (top == label)
                                    p->undo();
                            }
                            return true;
                        });
                }
            }
            // Keep the imports folder within its age and size limits (on the worker thread).
            PluginImportCleanup::start(PluginImportCleanup::Mode::Auto);
            return {loaded, loaded ? std::string() : std::string("nothing was loaded")};
        });
        error = result.second;
        return result.first;
    }
};

} // namespace

} // namespace GUI

namespace plugin_import {
ImportUi& gui_import_ui()
{
    static GUI::GuiImportUi ui;
    return ui;
}
} // namespace plugin_import

} // namespace Slic3r
