#include "PluginPageTabs.hpp"

#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "Notebook.hpp"
#include "TabVisibility.hpp"
#include "Widgets/WebView.hpp"

#include <slic3r/Utils/HomePluginsLogic.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonPluginInterface.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginPages.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>

#include <nlohmann/json.hpp>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <functional>
#include <string>
#include <utility>

#include <wx/panel.h>
#include <wx/sizer.h>
#include <wx/timer.h>
#include <wx/webview.h>

namespace Slic3r::GUI {

using json = nlohmann::json;

// One plugin page: a panel whose web view is built the first time the tab is shown. The page is
// the plugin's HTML under the hosted-page rules of plugin windows (PluginHostUi): the policy of
// its grants, the theme variables and the window.orca bridge in front, no navigation away, no
// new windows.
class PluginPageTab : public wxPanel
{
public:
    PluginPageTab(wxWindow* parent, PluginCapabilityId id, std::string html)
        : wxPanel(parent, wxID_ANY), m_id(std::move(id)), m_html(std::move(html)), m_alive(std::make_shared<bool>(true))
    {
        SetSizer(new wxBoxSizer(wxVERTICAL));
        SetBackgroundColour(wxGetApp().get_window_default_clr());
        Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
            evt.Skip();
            if (evt.IsShown())
                on_shown();
        });
        m_page_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { issue_page_when_ready(); });
        // The page did not say it is up (a page that replaced the bridge, a lost first message):
        // hand over what waits anyway.
        m_ready_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { on_loaded(); });
    }

    ~PluginPageTab() override { teardown(); }

    const PluginCapabilityId& id() const { return m_id; }

    // The tab is shown: the first time the web view is built; a page left stale by a stopped
    // helper or changed grants starts over.
    void on_shown()
    {
        if (!*m_alive)
            return;
        if (m_browser == nullptr) {
            build();
            return;
        }
        if (m_stale)
            reload("it was left over from a stopped plugin helper or older permissions");
    }

    // The plugin was loaded again and its page returned other HTML.
    void set_html(const std::string& html)
    {
        if (html == m_html)
            return;
        m_html = html;
        if (m_browser == nullptr)
            return;
        if (IsShownOnScreen())
            reload("the plugin returned a new page");
        else
            m_stale = true;
    }

    void sys_color_changed()
    {
        SetBackgroundColour(wxGetApp().get_window_default_clr());
        Refresh();
        if (m_browser == nullptr || !m_loaded)
            return;
        // In place, as the plugin windows' variables: a reload would lose the page's state.
        const std::string css = PluginHostUi::theme_css();
        WebView::RunScript(m_browser, wxString::FromUTF8("(function(){var s=document.getElementById('orca-host-theme-vars');"
                                                         "if(s)s.textContent=" +
                                                         json(css).dump(-1, ' ', false, json::error_handler_t::replace) + ";})();"));
    }

    // Stops every callback into this tab. Before it is removed from the notebook and destroyed.
    void teardown()
    {
        if (m_view_token != 0) {
            plugin_pages::unregister_view(m_view_token);
            m_view_token = 0;
        }
        *m_alive = false;
        m_page_timer.Stop();
        m_ready_timer.Stop();
        m_pending_posts.clear();
    }

private:
    void build()
    {
        m_browser = WebView::CreateWebView(this, wxString("about:blank"));
        if (m_browser == nullptr) {
            BOOST_LOG_TRIVIAL(error) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key << ": no web view could be created";
            return;
        }
        // A theme switch re-themes the page in place (sys_color_changed); a reload of a SetPage
        // document would lose it.
        WebView::SetReloadOnThemeChange(m_browser, false);
        GetSizer()->Add(m_browser, 1, wxEXPAND);
        Layout();

        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginPageTab::on_script_message, this);
        m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &PluginPageTab::on_navigating, this);
        m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, [this](wxWebViewEvent& evt) {
            BOOST_LOG_TRIVIAL(info) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key << " asked for a new window; refused";
            evt.Veto();
        });
        m_browser->Bind(wxEVT_WEBVIEW_ERROR, [this](wxWebViewEvent& evt) {
            BOOST_LOG_TRIVIAL(warning) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key
                                       << " failed to load: " << evt.GetString().ToUTF8().data();
            evt.Skip();
        });

        // The live view: the plugin's posts, a stopped helper and changed grants reach it from
        // any thread and run here on the UI thread while the tab exists.
        std::weak_ptr<bool>             alive = m_alive;
        plugin_pages::PageViewCallbacks callbacks;
        auto                            on_ui = [this, alive](std::function<void(PluginPageTab&)> fn) {
            if (wxTheApp == nullptr)
                return;
            wxGetApp().CallAfter([this, alive, fn = std::move(fn)]() {
                const auto token = alive.lock();
                if (!token || !*token || wxGetApp().is_closing())
                    return;
                fn(*this);
            });
        };
        callbacks.post           = [on_ui](const json& data) { on_ui([data](PluginPageTab& tab) { tab.post(data); }); };
        callbacks.helper_stopped = [on_ui]() { on_ui([](PluginPageTab& tab) { tab.on_helper_stopped(); }); };
        callbacks.grants_changed = [on_ui]() { on_ui([](PluginPageTab& tab) { tab.on_grants_changed(); }); };
        m_view_token             = plugin_pages::register_view(m_id, std::move(callbacks));

        BOOST_LOG_TRIVIAL(info) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key << " shown (" << m_html.size()
                                << " bytes)";
        load_page();
    }

    // Sets the page (the first time, once the web view's backend exists: wxWebViewEdge drops a
    // SetPage made before WebView2 is up).
    void load_page()
    {
        m_gate   = PluginPageGate{};
        m_loaded = false;
        m_stale  = false;
        m_polls  = 0;
        m_csp    = PluginHostUi::hosted_page_csp(m_id.plugin_key);
        m_page   = PluginHostUi::hosted_page_document(m_csp, m_html);
        issue_page_when_ready();
        if (!m_gate.page_issued)
            m_page_timer.Start(k_page_poll_ms);
    }

    void reload(const char* why)
    {
        if (m_browser == nullptr)
            return;
        BOOST_LOG_TRIVIAL(info) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key << " reloads: " << why;
        m_pending_posts.clear(); // for the page that is going
        if (!m_gate.page_issued) {
            load_page();
            return;
        }
        m_stale  = false;
        m_loaded = false;
        m_csp    = PluginHostUi::hosted_page_csp(m_id.plugin_key);
        m_gate.begin_reload();
        m_browser->SetPage(wxString::FromUTF8(PluginHostUi::hosted_page_document(m_csp, m_html)), wxString("about:blank"));
        m_ready_timer.StartOnce(k_ready_fallback_ms);
    }

    void issue_page_when_ready()
    {
        if (m_gate.page_issued || m_browser == nullptr)
            return;
        const bool ready   = m_browser->GetNativeBackend() != nullptr;
        const bool give_up = !ready && ++m_polls > k_page_max_polls;
        if (!m_gate.should_issue(ready) && !give_up)
            return;
        m_page_timer.Stop();
        m_gate.mark_issued();
        if (give_up)
            BOOST_LOG_TRIVIAL(warning) << "plugin page '" << m_id.name << "': the web view backend did not start; setting the page anyway";
        m_browser->SetPage(wxString::FromUTF8(m_page), wxString("about:blank"));
        m_page.clear();
        m_page.shrink_to_fit();
        m_ready_timer.StartOnce(k_ready_fallback_ms);
    }

    void on_navigating(wxWebViewEvent& evt)
    {
        const std::string url = evt.GetURL().ToStdString(wxConvUTF8);
        if (m_gate.allow_hosted_navigation(url)) {
            evt.Skip();
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "plugin page '" << m_id.name << "' of " << m_id.plugin_key << " tried to navigate away; refused";
        evt.Veto();
    }

    // The page's document is up (the bridge's "ready", its first message, or the fallback timer):
    // the posts that waited go in now.
    void on_loaded()
    {
        m_ready_timer.Stop();
        m_loaded = true;
        while (!m_pending_posts.empty()) {
            dispatch(m_pending_posts.front());
            m_pending_posts.pop_front();
        }
    }

    void on_script_message(wxWebViewEvent& evt)
    {
        json payload;
        try {
            payload = json::parse(evt.GetString().ToUTF8().data());
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "plugin page '" << m_id.name << "' sent a non-JSON script message";
            return;
        }
        json data;
        if (payload.is_object() && payload.value("channel", std::string()) == "orca") {
            const std::string kind = payload.value("kind", std::string());
            if (!m_loaded && (kind == "ready" || kind == "message"))
                on_loaded();
            // A tab cannot be submitted or closed by its page (Orca: only "message").
            if (kind != "message")
                return;
            data = payload.contains("data") ? payload["data"] : json();
        } else {
            data = std::move(payload); // a page posting on the "wx" channel itself
        }
        plugin_pages::send_message(m_id, data);
    }

    // The plugin's post_message, for the page's window.orca.onMessage handlers.
    void post(const json& data)
    {
        if (m_browser == nullptr)
            return;
        if (!m_loaded) {
            // The page is still loading: keep the newest few and hand them over once it has.
            if (m_pending_posts.size() >= k_max_pending_posts)
                m_pending_posts.pop_front();
            m_pending_posts.push_back(data);
            return;
        }
        dispatch(data);
    }

    void dispatch(const json& data)
    {
        const std::string payload = json{{"data", data}}.dump(-1, ' ', false, json::error_handler_t::replace);
        WebView::RunScript(m_browser, "window.__orcaDispatch && window.__orcaDispatch(" + wxString::FromUTF8(payload) + ");");
    }

    // The plugin's helper stopped (a reset, an eviction, a grant taken back): its Python side of
    // this page is gone. The page starts over now when it is on screen (at most once a minute, so
    // a plugin that keeps failing cannot loop), otherwise the next time it is shown.
    void on_helper_stopped()
    {
        if (m_browser == nullptr)
            return;
        const auto now = std::chrono::steady_clock::now();
        if (IsShownOnScreen() && now - m_last_auto_reload > k_auto_reload_gap) {
            m_last_auto_reload = now;
            reload("its plugin helper stopped");
            return;
        }
        m_stale = true;
    }

    // The plugin's network grants changed: a page whose image rule differs starts over with the new
    // rule (a meta policy cannot be changed in place).
    void on_grants_changed()
    {
        if (m_browser == nullptr || PluginHostUi::hosted_page_csp(m_id.plugin_key) == m_csp)
            return;
        if (IsShownOnScreen())
            reload("its image rule changed");
        else
            m_stale = true;
    }

    static constexpr int         k_page_poll_ms{25};
    static constexpr int         k_page_max_polls{400};
    static constexpr std::size_t k_max_pending_posts{64};
    static constexpr std::chrono::seconds k_auto_reload_gap{60};
    static constexpr int         k_ready_fallback_ms{3000};

    PluginCapabilityId    m_id;
    std::string           m_html;
    std::shared_ptr<bool> m_alive;
    wxWebView*            m_browser{nullptr};
    PluginPageGate        m_gate;
    std::string           m_page; // the document waiting for the backend
    std::string           m_csp;  // the policy the current page was built with
    wxTimer               m_page_timer;
    wxTimer               m_ready_timer;
    int                   m_polls{0};
    bool                  m_loaded{false};
    bool                  m_stale{false};
    int                   m_view_token{0};
    std::deque<json>      m_pending_posts;
    std::chrono::steady_clock::time_point m_last_auto_reload{};
};

// The page's own name (never its "No sandbox"), with the mark in front when it applies.
static wxString tab_text(const std::string& page_name, bool no_sandbox)
{
    const std::string own = plugin_pages::tab_label(HomeTab::plugin_title(page_name, false, _u8L("No sandbox")));
    return wxString::FromUTF8(HomeTab::plugin_title(own.empty() ? std::string("...") : own, no_sandbox, _u8L("No sandbox")));
}

PluginPageTabs::PluginPageTabs(Notebook* book) : m_book(book), m_alive(std::make_shared<bool>(true))
{
    // PluginManager has no unsubscribe: every callback checks this token, and the tabs follow on
    // the UI thread.
    std::weak_ptr<bool> alive      = m_alive;
    auto                queue_sync = [this, alive]() {
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, alive]() {
            const auto token = alive.lock();
            if (!token || !*token || wxGetApp().is_closing())
                return;
            sync();
        });
    };
    PluginManager& mgr = PluginManager::instance();
    mgr.subscribe_on_load_callback([queue_sync](const std::string&) { queue_sync(); });
    mgr.subscribe_on_unload_callback([queue_sync](const std::string&) { queue_sync(); });
    mgr.subscribe_on_capability_load_callback([queue_sync](const PluginCapabilityId&) { queue_sync(); });
    mgr.subscribe_on_capability_unload_callback([queue_sync](const PluginCapabilityId&) { queue_sync(); });
}

PluginPageTabs::~PluginPageTabs()
{
    // The notebook may already be gone with its pages (each tab unregistered itself then).
    *m_alive = false;
    m_tabs.clear();
}

void PluginPageTabs::sync()
{
    if (m_book == nullptr || !*m_alive)
        return;
    const std::vector<plugin_pages::HostedPage> pages = plugin_pages::list_hosted_pages();

    for (PluginPageTab* tab : std::vector<PluginPageTab*>(m_tabs)) {
        const bool wanted = std::any_of(pages.begin(), pages.end(), [&](const plugin_pages::HostedPage& p) { return p.id == tab->id(); });
        if (!wanted)
            remove_tab(tab);
    }

    bool added = false;
    for (const plugin_pages::HostedPage& page : pages) {
        const auto it = std::find_if(m_tabs.begin(), m_tabs.end(), [&](const PluginPageTab* t) { return t->id() == page.id; });
        if (it != m_tabs.end()) {
            (*it)->set_html(page.html);
            continue;
        }
        auto* tab = new PluginPageTab(m_book, page.id, page.html);
        tab->Hide();
        // Listed before it is added: the notebook asks MainFrame (hide_key_for) whether a page it
        // inserts starts hidden.
        m_tabs.push_back(tab);
        m_book->AddPage(tab, tab_text(page.id.name, false), std::string("tab_plugin_page_active"),
                        std::string("tab_plugin_page_active"), false);
        added = true;
        BOOST_LOG_TRIVIAL(info) << "plugin page '" << page.id.name << "' of " << page.id.plugin_key << ": tab added";
    }
#ifdef _MSW_DARK_MODE
    if (added && wxGetApp().mainframe != nullptr)
        wxGetApp().UpdateDarkUIWin(wxGetApp().mainframe);
#else
    (void) added;
#endif
    update_sandbox_marks();
}

void PluginPageTabs::update_sandbox_marks()
{
    if (m_book == nullptr || !*m_alive)
        return;
    for (const PluginPageTab* tab : m_tabs) {
        const int idx = m_book->FindPage(tab);
        if (idx == wxNOT_FOUND)
            continue;
        const bool none = plugin_ipc::PluginHostClient::instance().helper_runs_without_sandbox(tab->id().plugin_key);
        const wxString text = tab_text(tab->id().name, none);
        if (m_book->GetPageText(size_t(idx)) != text)
            m_book->SetPageText(size_t(idx), text);
        m_book->GetBtnsListCtrl()->SetPageTooltip(size_t(idx), none ? _L("No sandbox") : wxString());
    }
}

void PluginPageTabs::remove_tab(PluginPageTab* tab)
{
    m_tabs.erase(std::remove(m_tabs.begin(), m_tabs.end(), tab), m_tabs.end());
    tab->teardown();
    if (m_book != nullptr) {
        const int idx = m_book->FindPage(tab);
        if (idx != wxNOT_FOUND) {
            // As for the Layerling tab: leave a removed selected tab for the 3D editor (or Home).
            if (m_book->GetSelection() == idx)
                m_book->SetSelection(int(m_book->GetPageCount()) > int(MainFrame::tp3DEditor) + 1 ? int(MainFrame::tp3DEditor) : 0);
            m_book->RemovePage(idx);
        }
    }
    BOOST_LOG_TRIVIAL(info) << "plugin page '" << tab->id().name << "' of " << tab->id().plugin_key << ": tab removed";
    tab->Destroy();
}

std::string PluginPageTabs::hide_key_for(const wxWindow* page) const
{
    for (const PluginPageTab* tab : m_tabs)
        if (tab == page)
            return TabVisibility::plugin_page_key(tab->id().plugin_key, tab->id().name);
    return std::string();
}

int PluginPageTabs::first_index() const
{
    if (m_book == nullptr)
        return 0;
    int first = int(m_book->GetPageCount());
    for (const PluginPageTab* tab : m_tabs) {
        const int idx = m_book->FindPage(tab);
        if (idx != wxNOT_FOUND)
            first = std::min(first, idx);
    }
    return first;
}

void PluginPageTabs::on_page_selected(wxWindow* page)
{
    for (PluginPageTab* tab : m_tabs)
        if (tab == page)
            tab->on_shown();
}

void PluginPageTabs::sys_color_changed()
{
    for (PluginPageTab* tab : m_tabs)
        tab->sys_color_changed();
}

void PluginPageTabs::shutdown()
{
    // The main window is going: the tabs stop taking callbacks and go with the notebook (removing
    // pages now would change the selection while the frame is torn down).
    *m_alive = false;
    for (PluginPageTab* tab : m_tabs)
        tab->teardown();
    m_tabs.clear();
}

} // namespace Slic3r::GUI
