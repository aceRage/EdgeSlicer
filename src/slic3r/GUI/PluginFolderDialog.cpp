// The GUI side of plugin/PluginUserFiles.hpp: "may this plugin save files in this folder?", "may it have a
// copy of the project?", that copy, the folder of the open project's sliced files, and the note about a
// folder Windows keeps the sandbox out of. Only built with EDGE_PYTHON_PLUGINS. What may be asked at all
// is decided before these run.

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "Plater.hpp"
#include "Widgets/Label.hpp"

#include "libslic3r/Model.hpp"

#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/host/PluginHostUiMarshal.hpp>

#include <boost/log/trivial.hpp>

#include <utility>

#include <wx/sizer.h>
#include <wx/stattext.h>

namespace Slic3r {
namespace GUI {

namespace {

namespace pf = plugin_files;

// A path has no spaces to wrap at: lines of at most `width` characters, broken after a "\" if there is one.
wxString in_lines(const wxString& path, std::size_t width)
{
    wxString out, rest = path;
    while (rest.length() > width) {
        const std::size_t slash = rest.Left(width).rfind('\\');
        const std::size_t cut   = slash == wxString::npos || slash + 1 < width / 2 ? width : slash + 1;
        out += rest.Left(cut) + "\n";
        rest = rest.Mid(cut);
    }
    return out + rest;
}

// "Don't allow" has the focus, and closing the window means the same.
class PluginQuestionDialog : public MsgDialog
{
protected:
    PluginQuestionDialog(wxWindow* parent, const wxString& title) : MsgDialog(parent, title, wxEmptyString, wxICON_WARNING) {}

    void add_answers(bool once, const wxString& always)
    {
        content_sizer->AddSpacer(FromDIP(8));
        if (once)
            add_button(wxID_YES, false, _L("Allow once"));
        add_button(wxID_APPLY, false, always);
        add_button(wxID_NO, true, _L("Don't allow"));
        SetEscapeId(wxID_NO);
        GetSizer()->SetSizeHints(this);
        Layout();
        finalize();
    }

    pf::FolderAnswer answer(bool once)
    {
        const int result = ShowModal();
        return result == wxID_APPLY ? pf::FolderAnswer::Always : result == wxID_YES && once ? pf::FolderAnswer::Once : pf::FolderAnswer::Deny;
    }

    void add_text(const wxString& text)
    {
        auto* t = new wxStaticText(this, wxID_ANY, wxEmptyString);
        t->SetFont(::Label::Body_13);
        t->SetLabelText(text); // a name with "&" shows as it is
        t->Wrap(FromDIP(460));
        content_sizer->Add(t, 0, wxBOTTOM | wxRIGHT, FromDIP(8));
    }

    void add_path(const wxString& path)
    {
        auto* t = new wxStaticText(this, wxID_ANY, wxEmptyString);
        t->SetFont(wxGetApp().code_font());
        t->SetLabelText(in_lines(path, 52));
        content_sizer->Add(t, 0, wxBOTTOM | wxLEFT | wxRIGHT, FromDIP(8));
    }
};

class PluginFolderDialog : public PluginQuestionDialog
{
public:
    PluginFolderDialog(wxWindow* parent, const pf::FolderQuestion& q) : PluginQuestionDialog(parent, _L("A plugin wants to save a file"))
    {
        const wxString plugin = from_u8(q.plugin_name);
        add_text(wxString::Format(q.new_folder ? _L("The plugin \"%s\" wants to make this folder and save files in it:") :
                                                 _L("The plugin \"%s\" wants to save files in this folder:"),
                                  plugin));
        add_path(from_u8(q.folder));
        if (!q.file.empty()) {
            add_text(_L("File it wants to save now:"));
            add_path(from_u8(q.file));
        }
        if (q.replaces)
            add_text(_L("A file with this name is already there. The plugin may replace it."));
        add_text(_L("If you allow it, the plugin can create and replace files in this folder and in the folders inside it. It cannot open the "
                    "files that are already there.") +
                 (q.once ? "\n\n" + _L("Allow once: until the plugin is run again. Always: until you remove the folder on the plugin's card in "
                                       "Home > Plugins.") :
                           "\n\n" + _L("The plugin can save there the next time it runs. You can remove the folder on the plugin's card in "
                                       "Home > Plugins.")));
        add_answers(q.once, _L("Always for this folder"));
    }

    static pf::FolderAnswer ask(wxWindow* parent, const pf::FolderQuestion& q)
    {
        return PluginFolderDialog(parent, q).answer(q.once);
    }
};

class PluginProjectDialog : public PluginQuestionDialog
{
public:
    PluginProjectDialog(wxWindow* parent, const pf::ProjectQuestion& q) : PluginQuestionDialog(parent, _L("A plugin wants a copy of the project"))
    {
        add_text(wxString::Format(_L("The plugin \"%s\" wants a copy of the project that is open, as a 3MF file."), from_u8(q.plugin_name)));
        add_text(_L("The copy has all models, filaments and print settings in it, and your notes and custom G-code."));
        add_text(_L("EdgeSlicer leaves out printer logins, access codes, addresses and serial numbers, account numbers, the folders on this "
                    "computer, the print history, and files attached to the project. The open project stays as it is."));
        add_text(_L("Allow once: until the plugin is run again. Always: until you turn it off on the plugin's card in Home > Plugins."));
        add_answers(true, _L("Always for this plugin"));
    }

    static pf::FolderAnswer ask(wxWindow* parent, const pf::ProjectQuestion& q) { return PluginProjectDialog(parent, q).answer(true); }
};

wxWindow* question_parent()
{
    wxWindow* parent = wxGetApp().mainframe;
    for (wxWindowList::compatibility_iterator node = wxTopLevelWindows.GetFirst(); node; node = node->GetNext()) {
        auto* dlg = dynamic_cast<wxDialog*>(node->GetData());
        if (dlg != nullptr && dlg->IsModal() && dlg->IsShown())
            parent = dlg; // above the plugin's own modal window
    }
    return parent;
}

class GuiFilesUi : public pf::FilesUi
{
public:
    bool can_ask() override
    {
        if (wxTheApp == nullptr)
            return false;
        // A slicing step must not wait for the UI, and a question for it is only posted.
        if (wxGetApp().mainframe == nullptr || wxGetApp().is_closing())
            return false;
        return true;
    }

    pf::FolderAnswer ask(const pf::FolderQuestion& question) override
    {
        try {
            return plugin_host::run_on_ui_blocking([question]() {
                const MainFrame* frame = wxGetApp().mainframe;
                if (frame == nullptr || !frame->IsShown() || wxGetApp().is_closing())
                    return pf::FolderAnswer::Deny;
                return PluginFolderDialog::ask(question_parent(), question);
            });
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin folder question not shown: " << ex.what();
            return pf::FolderAnswer::Deny;
        }
    }

    void ask_later(const pf::FolderQuestion& question, std::function<void(pf::FolderAnswer)> done) override
    {
        wxGetApp().CallAfter([question, done = std::move(done)]() {
            const MainFrame* frame = wxGetApp().mainframe;
            const bool       shown = frame != nullptr && frame->IsShown() && !wxGetApp().is_closing();
            done(shown ? PluginFolderDialog::ask(question_parent(), question) : pf::FolderAnswer::Deny);
        });
    }

    pf::FolderAnswer ask_project(const pf::ProjectQuestion& question) override
    {
        try {
            return plugin_host::run_on_ui_blocking([question]() {
                const MainFrame* frame = wxGetApp().mainframe;
                if (frame == nullptr || !frame->IsShown() || wxGetApp().is_closing())
                    return pf::FolderAnswer::Deny;
                return PluginProjectDialog::ask(question_parent(), question);
            });
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin project question not shown: " << ex.what();
            return pf::FolderAnswer::Deny;
        }
    }

    bool write_project_copy(const std::string& path, const std::string& work_folder, std::string& error) override
    {
        error = "EdgeSlicer's window is not open";
        if (wxTheApp == nullptr)
            return false;
        try {
            const std::pair<bool, std::string> result = plugin_host::run_on_ui_blocking([path, work_folder]() {
                const MainFrame* frame  = wxGetApp().mainframe;
                Plater*          plater = wxGetApp().plater();
                if (frame == nullptr || !frame->IsShown() || wxGetApp().is_closing() || plater == nullptr)
                    return std::make_pair(false, std::string("EdgeSlicer's window is not open"));
                std::string why;
                const bool  ok = plater->write_shared_project_copy(into_path(from_u8(path)), into_path(from_u8(work_folder)), why);
                return std::make_pair(ok, why);
            });
            error = result.second;
            return result.first;
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin project copy: " << ex.what();
            error = "EdgeSlicer is busy; try again";
            return false;
        }
    }

    std::string slice_folder() override
    {
        if (wxTheApp == nullptr)
            return {};
        try {
            return plugin_host::run_on_ui_blocking([]() {
                Plater* plater = wxGetApp().plater();
                return plater == nullptr || wxGetApp().is_closing() ? std::string() : plater->model().get_backup_path() + "/Metadata";
            });
        } catch (...) {
            return {};
        }
    }

    void report_left_out(const std::string& plugin_name, const std::vector<std::string>& folders) override
    {
        if (wxTheApp == nullptr || folders.empty())
            return;
        wxGetApp().CallAfter([plugin_name, folders]() {
            Plater*              plater        = wxGetApp().plater();
            NotificationManager* notifications = plater != nullptr ? plater->get_notification_manager() : nullptr;
            if (notifications == nullptr)
                return;
            wxString list;
            for (const std::string& folder : folders)
                list += "\n" + from_u8(folder);
            notifications->push_notification(
                NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel,
                into_u8(wxString::Format(_L("The plugin \"%s\" can save files in the folder below, but it cannot list or open what is already "
                                            "there: Windows does not let you change who may use this folder."),
                                         from_u8(plugin_name)) +
                        list));
        });
    }
};

} // namespace

} // namespace GUI

namespace plugin_files {
FilesUi& gui_files_ui()
{
    static GUI::GuiFilesUi ui;
    return ui;
}
} // namespace plugin_files

} // namespace Slic3r
