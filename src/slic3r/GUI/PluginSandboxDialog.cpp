#include "PluginSandboxDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "HomePanel.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "NotificationManager.hpp"
#include "PersonOnly.hpp"
#include "Plater.hpp"
#include "PluginPageTabs.hpp"
#include "PluginsInspectorDialog.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"
#include "format.hpp"

#include "slic3r/Utils/HomePluginsLogic.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginPreferences.hpp"
#include "slic3r/plugin/PluginPrivatePackages.hpp"
#include "slic3r/plugin/PluginTrust.hpp"
#include "slic3r/plugin/ipc/PluginHostClient.hpp"
#include "slic3r/plugin/ipc/PluginSandbox.hpp"

#include "libslic3r/AppConfig.hpp"

#include <boost/log/trivial.hpp>

#include <set>
#include <thread>
#include <utility>

#include <wx/sizer.h>
#include <wx/stattext.h>

namespace Slic3r {
namespace GUI {
namespace PluginSandboxUi {

namespace {

// The plugin's own text must not become a mnemonic or markup.
wxString plain_label(const std::string& utf8) { return wxControl::EscapeMnemonics(from_u8(utf8)); }

std::string person_only_text()
{
    return "Running a plugin without the sandbox is a choice for the person at the computer; it cannot be made through this endpoint. "
           "Closing the question or keeping the sandbox can.";
}

// Plugins whose packages are being installed for a choice just made. UI thread.
std::set<std::string>& preparing_keys()
{
    static std::set<std::string> keys;
    return keys;
}

// "Run <plugin> without the sandbox?": Keep the sandbox (the default, focused; also Esc and the close
// button) / Run without the sandbox (enabled by the tick box).
class RunWithoutSandboxDialog : public MsgDialog
{
public:
    RunWithoutSandboxDialog(wxWindow* parent, const plugin_ipc::UnconfinedWarning& warning, const std::string& trust_line, bool is_signed)
        : MsgDialog(parent, _L("Run without the sandbox"), wxEmptyString, wxICON_WARNING)
    {
        const wxColour text_colour = StateColor::darkModeColorFor(wxColour("#323A3D"));
        const int      width       = FromDIP(460);
        auto*          body        = new wxBoxSizer(wxVERTICAL);
        content_sizer->Add(body, 1, wxEXPAND | wxRIGHT, FromDIP(20));
        const auto add_text = [this, width, body](const wxString& text, const wxFont& font, const wxColour& colour, int gap) {
            auto* label = new wxStaticText(this, wxID_ANY, text);
            label->SetFont(font);
            label->SetForegroundColour(colour);
            label->Wrap(width);
            body->Add(label, 0, wxBOTTOM, FromDIP(gap));
        };

        add_text(plain_label(warning.question), ::Label::Head_14, text_colour, 6);
        add_text(plain_label(warning.identity), ::Label::Body_13, text_colour, 0);
        // An unsigned plugin's line is in the warning colour.
        add_text(plain_label(trust_line), ::Label::Body_13, is_signed ? text_colour : wxColour("#E14747"), 10);
        add_text(from_u8(warning.intro), ::Label::Body_13, text_colour, 4);
        for (const std::string& point : warning.points) {
            auto* row  = new wxBoxSizer(wxHORIZONTAL);
            auto* dot  = new wxStaticText(this, wxID_ANY, wxString::FromUTF8("\xE2\x80\xA2"));
            auto* text = new wxStaticText(this, wxID_ANY, from_u8(point));
            for (wxStaticText* t : {dot, text}) {
                t->SetFont(::Label::Body_13);
                t->SetForegroundColour(text_colour);
            }
            text->Wrap(width - FromDIP(16));
            row->Add(dot, 0, wxLEFT | wxRIGHT, FromDIP(5));
            row->Add(text, 1);
            body->Add(row, 0, wxBOTTOM, FromDIP(4));
        }
        body->AddSpacer(FromDIP(4));
        add_text(from_u8(warning.outro), ::Label::Body_13, text_colour, 10);

        m_understood = new ::CheckBox(this);
        m_understood->SetValue(false);
        m_understood->SetName(from_u8(warning.consent));
        auto* label = new wxStaticText(this, wxID_ANY, from_u8(warning.consent));
        label->SetFont(::Label::Body_13);
        label->SetForegroundColour(text_colour);
        label->Wrap(width - FromDIP(28));
        label->SetCursor(wxCursor(wxCURSOR_HAND));
        label->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent&) {
            m_understood->SetValue(!m_understood->GetValue());
            update_buttons();
        });
        m_understood->Bind(wxEVT_TOGGLEBUTTON, [this](wxCommandEvent& evt) {
            evt.Skip(); // the box draws its new state
            update_buttons();
        });
        auto* row = new wxBoxSizer(wxHORIZONTAL);
        row->Add(m_understood, 0, wxALIGN_CENTER_VERTICAL);
        row->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(6));
        body->Add(row, 0, wxTOP | wxBOTTOM, FromDIP(2));
        body->AddSpacer(FromDIP(12));

        // Neither the box nor the button takes an answer from the MCP endpoint.
        const std::string why = person_only_text();
        mark_person_only(m_understood, why);
        mark_person_only(label, why);

        Button* keep = add_button(wxID_NO, /*set_focus=*/true, _L("Keep the sandbox"));
        Button* run  = add_button(wxID_YES, /*set_focus=*/false, _L("Run without the sandbox"));
        keep->SetStyle(ButtonStyle::Confirm, ButtonType::Choice);
        run->SetStyle(ButtonStyle::Regular, ButtonType::Choice);
        mark_person_only(run, why);
        update_buttons();

        Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& evt) {
            if (evt.GetKeyCode() == WXK_ESCAPE)
                EndModal(wxID_NO);
            else
                evt.Skip();
        });
        Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) { EndModal(wxID_NO); });

        GetSizer()->SetSizeHints(this);
        Layout();
        finalize();
        keep->SetFocus();
    }

    bool understood() const { return m_understood != nullptr && m_understood->GetValue(); }

private:
    void update_buttons()
    {
        if (Button* run = get_button(wxID_YES))
            run->Enable(understood());
    }

    ::CheckBox* m_understood{nullptr};
};

// Whether a question may be shown now (never from a worker, a hidden or hub-driven window, or while
// EdgeSlicer closes).
bool may_ask()
{
    HomeTab::SandboxQuestionContext ctx;
    ctx.ui_thread = wxTheApp != nullptr && wxIsMainThread();
    if (ctx.ui_thread) {
        const MainFrame* frame = wxGetApp().mainframe;
        ctx.window_shown       = frame != nullptr && frame->IsShown();
        ctx.hub_managed        = wxGetApp().is_hub_managed();
        ctx.closing            = wxGetApp().is_closing();
    }
    return HomeTab::may_ask_about_sandbox(ctx);
}

void refresh_views(const std::string& plugin_key)
{
    MainFrame* frame = wxGetApp().mainframe;
    if (frame == nullptr)
        return;
    if (frame->m_home != nullptr)
        frame->m_home->refresh_plugins();
    if (frame->m_plugin_pages)
        frame->m_plugin_pages->update_sandbox_marks();
    PluginsInspectorDialog::notify_permissions_changed(plugin_key);
}

} // namespace

void announce_updated_plugins()
{
    // First, so that the notice is true: the old version may still be running without the sandbox.
    plugin_ipc::PluginHostClient::instance().stop_stale_unconfined_helpers();
    Plater*              plater        = wxGetApp().plater();
    NotificationManager* notifications = plater != nullptr ? plater->get_notification_manager() : nullptr;
    if (notifications == nullptr)
        return; // at the next call
    for (const plugin_ipc::UnconfinedPlugin& plugin : plugin_ipc::take_updated_unconfined_plugins()) {
        const std::string key = plugin.plugin_key;
        notifications->push_notification(
            NotificationType::CustomNotification, NotificationManager::NotificationLevel::ImportantNotificationLevel,
            // TRN %1% is a plugin's name.
            GUI::format(_u8L("%1% was updated and runs in the sandbox again."), plugin.name), _u8L("Run without the sandbox..."),
            [key](wxEvtHandler*) {
                // Out of the 3D view's drawing code first.
                wxGetApp().CallAfter([key]() {
                    ask_run_without_sandbox(nullptr, key, [](const std::string& error) {
                        if (!error.empty())
                            show_error(nullptr, from_u8(error));
                    });
                });
                return true;
            });
    }
}

// Another EdgeSlicer on this data folder turned the mode off (trust.json): the preference of this one
// follows, or its next save would write it back as on.
static void sync_preference()
{
    AppConfig* config = wxGetApp().app_config;
    if (config == nullptr || !config->get_bool(plugin_prefs::k_allow_unconfined) || plugin_trust::unconfined_allowed())
        return;
    BOOST_LOG_TRIVIAL(warning) << "[AUDIT] running plugins without the sandbox is off in trust.json; the preference follows";
    config->set_bool(plugin_prefs::k_allow_unconfined, false);
    config->save();
}

void start()
{
    sync_preference();
    // Packages folders of plugins that are back in the sandbox or gone, left by an earlier run.
    plugin_private::sweep();
    plugin_ipc::PluginHostClient::set_sandbox_status_listener([](const std::string& plugin_key) {
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([plugin_key]() {
            if (wxTheApp == nullptr || wxGetApp().is_closing())
                return;
            sync_preference();
            announce_updated_plugins();
            refresh_views(plugin_key);
        });
    });
}

bool preparing(const std::string& plugin_key) { return preparing_keys().count(plugin_key) != 0; }

void ask_run_without_sandbox(wxWindow* parent, const std::string& plugin_key, std::function<void(const std::string& error)> done)
{
    const auto finish = [plugin_key, done](const std::string& error) {
        refresh_views(plugin_key);
        if (done)
            done(error);
    };
    static bool asking = false; // one question at a time
    if (asking || !may_ask() || preparing(plugin_key))
        return finish({});
    PluginDescriptor descriptor;
    if (!plugin_ipc::unconfined_switch_available(plugin_key) ||
        !PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor)) {
        return finish(_u8L("This plugin cannot run without the sandbox: it is not approved, or the option is off in Preferences."));
    }
    const plugin_trust::TrustState trust = plugin_trust::evaluate(descriptor);
    if (!trust.allowed() || trust.sha256.empty())
        return finish(trust.error);
    const bool        is_signed = trust.kind == plugin_trust::TrustKind::Signed;
    const std::string trust_line =
        // TRN %1% is the publisher that signed a plugin.
        is_signed ? GUI::format(_u8L("Signed by %1%"), plugin_ipc::plugin_text_for_dialog(trust.publisher)) :
                    _u8L("Approved on this computer, not signed");
    const plugin_ipc::UnconfinedWarning warning =
        plugin_ipc::unconfined_warning(descriptor.name.empty() ? plugin_key : descriptor.name,
                                       descriptor.installed_version.empty() ? descriptor.version : descriptor.installed_version);

    bool accepted = false;
    {
        asking = true;
        struct Asked
        {
            ~Asked() { asking = false; }
        } asked;
        RunWithoutSandboxDialog dialog(parent != nullptr ? parent : wxGetApp().mainframe, warning, trust_line, is_signed);
        accepted = dialog.ShowModal() == wxID_YES && dialog.understood();
    }
    if (!accepted)
        return finish({});
    // For exactly the files the question was about. The sandboxed helper stops after what it is doing;
    // the next use starts one without the sandbox.
    const auto choose = [plugin_key, sha256 = trust.sha256](std::string& error) {
        if (!plugin_ipc::choose_unconfined(plugin_key, error, sha256))
            return false;
        plugin_ipc::PluginHostClient::instance().drop_helper(plugin_key);
        return true;
    };
    if (descriptor.dependencies.empty()) {
        std::string error;
        choose(error);
        return finish(error);
    }
    // Its packages first: uv may take a while, so not here. The choice is stored once they are in place.
    preparing_keys().insert(plugin_key);
    refresh_views(plugin_key);
    std::thread([descriptor, sha256 = trust.sha256, choose, finish]() {
        std::string error, choice_error;
        const bool  ok = plugin_private::prepare(descriptor, sha256, error, [&] { return choose(choice_error); });
        if (!ok && error.empty())
            error = choice_error;
        if (!ok)
            BOOST_LOG_TRIVIAL(warning) << "[AUDIT] plugin=" << descriptor.plugin_key
                                       << " stays in the sandbox: its packages could not be installed into its own folder: " << error;
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([key = descriptor.plugin_key, ok, error, finish]() {
            preparing_keys().erase(key);
            if (wxTheApp == nullptr || wxGetApp().is_closing())
                return;
            finish(ok ? std::string() :
                        // TRN %1% is the reason.
                        GUI::format(_u8L("The plugin stays in the sandbox: its Python packages could not be installed for it alone: %1%"), error));
        });
    }).detach();
}

bool use_sandbox_again(const std::string& plugin_key, std::string& error)
{
    error.clear();
    const bool saved = plugin_ipc::choose_sandboxed(plugin_key, error);
    // Also when it could not be saved: the person asked for the plugin to stop having full access.
    plugin_ipc::PluginHostClient::instance().stop_unconfined_helpers(plugin_key);
    refresh_views(plugin_key);
    if (!saved && error.empty())
        error = _u8L("The sandbox setting could not be saved.");
    return saved;
}

bool confirm_allow(wxWindow* parent)
{
    if (!may_ask())
        return false;
    wxString text = _L("Each plugin still runs in the sandbox until you choose \"Run without the sandbox\" for it in Home > Plugins. "
                       "A plugin you switch can then read and change any of your files and use the network, like any program you run.");
    const std::vector<plugin_ipc::UnconfinedPlugin> stored = plugin_ipc::stored_unconfined_plugins();
    if (!stored.empty()) {
        std::string names;
        for (const plugin_ipc::UnconfinedPlugin& plugin : stored)
            names += "\n    " + plugin.name;
        text += "\n\n" + _L("You chose this before for these plugins, so they run without the sandbox again:") + from_u8(names);
    }
    MessageDialog dialog(parent, text, _L("Allow plugins to run without the sandbox?"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    dialog.SetButtonLabel(wxID_YES, _L("Allow"));
    dialog.SetButtonLabel(wxID_NO, _L("Don't allow"), /*set_focus=*/true);
    mark_person_only(wxWindow::FindWindowById(wxID_YES, &dialog), person_only_text());
    return dialog.ShowModal() == wxID_YES;
}

void plugins_enabled_changed(bool enabled)
{
    plugin_ipc::PluginHostClient::instance().set_turned_off(!enabled);
    refresh_views(std::string());
}

void allow_unsigned_changed(bool allowed)
{
    if (!allowed)
        plugin_ipc::PluginHostClient::instance().stop_untrusted_helpers();
    refresh_views(std::string());
}

void allow_changed(bool allowed)
{
    BOOST_LOG_TRIVIAL(warning) << "[AUDIT] Preferences: running plugins without the sandbox is now " << (allowed ? "allowed" : "off");
    // Also where another EdgeSlicer on this data folder reads it; its helpers stop within seconds.
    std::string error;
    if (!plugin_trust::set_unconfined_allowed(allowed, error))
        BOOST_LOG_TRIVIAL(error) << "the no-sandbox preference could not be written to trust.json: " << error;
    if (!allowed)
        plugin_ipc::PluginHostClient::instance().stop_unconfined_helpers();
    refresh_views(std::string());
}

} // namespace PluginSandboxUi
} // namespace GUI
} // namespace Slic3r
