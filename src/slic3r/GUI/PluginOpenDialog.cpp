// The GUI side of the open shim (plugin/PluginOpenApi.hpp): the link question, and the browser,
// file manager and default-app launches. Only built with EDGE_PYTHON_PLUGINS. Every rule (what may
// be opened, what is only revealed) is decided before these run; nothing here takes a command line.

#include "GUI.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"

#include <slic3r/plugin/PluginOpenApi.hpp>
#include <slic3r/plugin/host/PluginHostUiMarshal.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/log/trivial.hpp>

#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/utils.h>

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace Slic3r {
namespace GUI {

namespace {

namespace po = plugin_open;

// "Open a link from a plugin": Open (once) / Don't open (the default, focused), and an unticked
// "Always open links from this plugin" box. Same frame as the plugin permission questions.
class PluginLinkDialog : public MsgDialog
{
public:
    explicit PluginLinkDialog(wxWindow* parent, const po::UrlQuestion& q)
        : MsgDialog(parent, _L("Open a link from a plugin"), wxEmptyString, wxYES_NO | wxICON_WARNING)
    {
        wxString text = wxString::Format(_L("The plugin \"%s\" wants to open this link in your web browser:"), from_u8(q.plugin_name));
        auto*    head = new wxStaticText(this, wxID_ANY, text);
        head->SetFont(::Label::Body_13);
        head->Wrap(FromDIP(460));
        content_sizer->Add(head, 0, wxBOTTOM, FromDIP(8));

        // The exact text that is opened, wrapped, never shortened.
        auto* url = new wxStaticText(this, wxID_ANY, from_u8(q.url));
        url->SetFont(GUI::wxGetApp().code_font());
        url->Wrap(FromDIP(460));
        content_sizer->Add(url, 0, wxBOTTOM | wxLEFT, FromDIP(8));

        wxString host = wxString::Format(_L("Site: %s"), from_u8(q.host));
        if (q.has_userinfo)
            host += "\n" + _L("Careful: the text before \"@\" is not the site. The link goes to the site named above.");
        auto* site = new wxStaticText(this, wxID_ANY, host);
        site->SetFont(::Label::Body_13);
        site->Wrap(FromDIP(460));
        content_sizer->Add(site, 0, wxBOTTOM, FromDIP(10));

        const wxString tip = _L("Links from this plugin open without this question until you turn it off on the plugin's card in "
                                "Home > Plugins. A new version of the plugin asks again.");
        m_always           = new ::CheckBox(this);
        m_always->SetValue(false);
        m_always->SetToolTip(tip);
        auto* label = new wxStaticText(this, wxID_ANY, _L("Always open links from this plugin"));
        label->SetFont(::Label::Body_13);
        label->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#323A3D")));
        label->SetToolTip(tip);
        label->SetCursor(wxCursor(wxCURSOR_HAND));
        label->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) { m_always->SetValue(!m_always->GetValue()); });
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(m_always, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        content_sizer->Add(row, 0, wxTOP | wxBOTTOM, FromDIP(2));
        content_sizer->AddSpacer(FromDIP(8));

        SetButtonLabel(wxID_YES, _L("Open"));
        SetButtonLabel(wxID_NO, _L("Don't open"), /*set_focus=*/true);
        GetSizer()->SetSizeHints(this);
        Layout();
        finalize();
    }

    bool always() const { return m_always != nullptr && m_always->GetValue(); }

private:
    ::CheckBox* m_always{nullptr};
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

class GuiOpenUi : public po::OpenUi
{
public:
    po::UiState state() override
    {
        if (wxTheApp == nullptr)
            return {};
        try {
            return plugin_host::run_on_ui_blocking([]() {
                po::UiState s;
                MainFrame*  frame = wxGetApp().mainframe;
                s.window_shown    = frame != nullptr && frame->IsShown() && !wxGetApp().is_closing();
                return s;
            });
        } catch (...) {
            return {};
        }
    }

    po::UrlAnswer ask_url(const po::UrlQuestion& question) override
    {
        if (wxTheApp == nullptr)
            return {};
        try {
            return plugin_host::run_on_ui_blocking([question]() {
                PluginLinkDialog dlg(question_parent(), question);
                po::UrlAnswer    a;
                a.open   = dlg.ShowModal() == wxID_YES;
                a.always = a.open && dlg.always();
                return a;
            });
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin link question not shown: " << ex.what();
            return {};
        }
    }

    bool launch_url(const std::string& url, std::string& error) override
    {
        return on_ui(error, [url]() { return Slic3r::GUI::launch_default_browser(from_u8(url)); });
    }

    bool open_folder(const boost::filesystem::path& dir, std::string& error) override
    {
        // desktop_open_folder runs the file manager on the path; only ever a folder here.
        boost::system::error_code ec;
        if (!boost::filesystem::is_directory(dir, ec) || ec) {
            error = "not a folder";
            return false;
        }
        return on_ui(error, [dir]() {
            desktop_open_folder(into_u8(from_path(dir)));
            return true;
        });
    }

    bool open_file(const boost::filesystem::path& file, std::string& error) override
    {
        boost::system::error_code ec;
        if (!boost::filesystem::is_regular_file(file, ec) || ec) {
            error = "not a file";
            return false;
        }
        return on_ui(error, [file]() {
#ifdef _WIN32
            // The "open" verb on a document type the rules allow; no arguments, no working folder.
            const HINSTANCE r = ::ShellExecuteW(nullptr, L"open", file.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return reinterpret_cast<INT_PTR>(r) > 32;
#else
            return Slic3r::GUI::launch_default_application(from_path(file));
#endif
        });
    }

    bool reveal(const boost::filesystem::path& item, std::string& error) override
    {
        return on_ui(error, [item]() {
            // The quoted "explorer /select," form (Windows); Finder / the file manager elsewhere.
            desktop_open_any_folderEx(into_u8(from_path(item)));
            return true;
        });
    }

private:
    template<typename Fn> static bool on_ui(std::string& error, Fn fn)
    {
        if (wxTheApp == nullptr) {
            error = "EdgeSlicer is not running";
            return false;
        }
        try {
            const bool ok = plugin_host::run_on_ui_blocking(std::move(fn));
            if (!ok)
                error = "the system refused";
            return ok;
        } catch (const std::exception& ex) {
            error = ex.what();
            return false;
        }
    }
};

} // namespace

} // namespace GUI

namespace plugin_open {
OpenUi& gui_open_ui()
{
    static GUI::GuiOpenUi ui;
    return ui;
}
} // namespace plugin_open

} // namespace Slic3r
