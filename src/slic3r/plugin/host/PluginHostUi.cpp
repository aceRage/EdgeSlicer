#include "PluginHostUi.hpp"
#include "PluginHostUiMarshal.hpp"
#include "PluginHostBindings.hpp"
#include "PluginPages.hpp"

#include "slic3r/plugin/OrcaApiVersion.hpp"
#include "slic3r/plugin/PluginAuditManager.hpp"
#include "slic3r/plugin/PluginJsonPy.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginNetworkHosts.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"
#include "slic3r/plugin/ipc/PluginHostChild.hpp"
#include "slic3r/plugin/ipc/PluginHostClient.hpp"
#include "slic3r/plugin/ipc/PluginIpcProtocol.hpp"
#include "slic3r/plugin/ipc/PluginSandbox.hpp"
#include "slic3r/Utils/HomePluginsLogic.hpp"
#include "slic3r/plugin/pluginTypes/pages/PagesPluginCapability.hpp"

#include <slic3r/GUI/GUI.hpp>
#include <slic3r/GUI/GUI_App.hpp>
#include <slic3r/GUI/I18N.hpp>
#include <slic3r/GUI/MainFrame.hpp>
#include <slic3r/GUI/MsgDialog.hpp>
#include <slic3r/GUI/NotificationManager.hpp>
#include <slic3r/GUI/Plater.hpp>
#include <slic3r/GUI/PluginProgressDialog.hpp>
#include <slic3r/GUI/Widgets/WebView.hpp>

#include <nlohmann/json.hpp>
#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/cast.h>
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>

#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <future>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <wx/app.h>
#include <wx/dialog.h>
#include <wx/event.h>
#include <wx/progdlg.h>
#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/thread.h>
#include <wx/timer.h>
#include <wx/webview.h>
#include <wx/window.h>

namespace py = pybind11;
using json   = nlohmann::json;

namespace Slic3r {
namespace {

struct GilSafeCallable
{
    py::object       fn;
    std::atomic_bool active{true};
    explicit GilSafeCallable(py::object f) : fn(std::move(f)) {}
    void disable()
    {
        active.store(false, std::memory_order_release);
        PythonGILState gil;
        if (gil)
            fn = py::object();
        else
            (void) fn.release();
    }
    ~GilSafeCallable() { disable(); }
};
using CallablePtr = std::shared_ptr<GilSafeCallable>;

CallablePtr make_holder(py::object obj)
{
    if (!obj || obj.is_none())
        return nullptr;
    return std::make_shared<GilSafeCallable>(std::move(obj));
}

using MessageHandler = std::function<void(const json&)>;

MessageHandler make_message_adapter(py::object on_message, const char* what = "on_message")
{
    CallablePtr holder = make_holder(std::move(on_message));
    if (!holder)
        return nullptr;
    return [holder, what](const json& data) {
        PythonGILState gil;
        if (!gil)
            return;
        try {
            holder->fn(json_to_py(data));
        } catch (py::error_already_set& e) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui " << what << " handler raised: " << e.what();
            PyErr_Clear();
        }
    };
}

std::function<void()> make_close_adapter(const CallablePtr& holder)
{
    if (!holder)
        return nullptr;
    return [holder]() {
        PythonGILState gil;
        if (!gil)
            return;
        try {
            holder->fn();
        } catch (py::error_already_set& e) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui on_close handler raised: " << e.what();
            PyErr_Clear();
        }
    };
}

std::mutex                     g_notification_sink_mutex;
PluginHostUi::NotificationSink g_notification_sink;

// Every window, progress dialog and notification a plugin owns, in EdgeSlicer. A hosted entry
// (opened for a plugin that runs in edge-plugin-host) also remembers which helper process opened
// it, so its events go back to that helper only.
class UiRegistry
{
public:
    static UiRegistry& instance()
    {
        static UiRegistry r;
        return r;
    }

    int reserve_id()
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        return m_next_id++;
    }
    void bind(int id, wxWindow* window, const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_resources[id] = window;
        m_owners[id]    = plugin_key;
    }
    void bind_hosted(int id, std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_hosted[id] = generation;
    }
    void remove(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_resources.erase(id);
        m_owners.erase(id);
        m_hosted.erase(id);
    }

    template<typename T>
    T* get_as(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        auto it = m_resources.find(id);
        if (it == m_resources.end())
            return nullptr;
        return dynamic_cast<T*>(it->second);
    }
    bool is_open(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        return m_resources.count(id) > 0;
    }
    bool owned_by(int id, const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto it = m_owners.find(id);
        return it != m_owners.end() && it->second == plugin_key && m_hosted.count(id) != 0;
    }
    std::vector<wxWindow*> take_for_plugin(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::vector<wxWindow*>      out;
        for (auto it = m_owners.begin(); it != m_owners.end();) {
            if (it->second == plugin_key) {
                auto rit = m_resources.find(it->first);
                if (rit != m_resources.end()) {
                    out.push_back(rit->second);
                    m_resources.erase(rit);
                }
                m_hosted.erase(it->first);
                it = m_owners.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }
    // A hosted plugin's entries opened by the helper `generation` (or an earlier one).
    std::vector<wxWindow*> take_hosted(const std::string& plugin_key, std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::vector<wxWindow*>      out;
        for (auto it = m_hosted.begin(); it != m_hosted.end();) {
            const auto owner = m_owners.find(it->first);
            if (it->second <= generation && owner != m_owners.end() && owner->second == plugin_key) {
                auto rit = m_resources.find(it->first);
                if (rit != m_resources.end()) {
                    if (rit->second != nullptr)
                        out.push_back(rit->second);
                    m_resources.erase(rit);
                }
                m_owners.erase(owner);
                it = m_hosted.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }
    // The live windows a hosted plugin has open (not taken from the registry). UI thread.
    std::vector<wxWindow*> hosted_windows(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::vector<wxWindow*>      out;
        for (const auto& [id, generation] : m_hosted) {
            const auto owner = m_owners.find(id);
            const auto res   = m_resources.find(id);
            if (owner != m_owners.end() && owner->second == plugin_key && res != m_resources.end() && res->second != nullptr)
                out.push_back(res->second);
        }
        return out;
    }
    std::size_t hosted_count(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::size_t                 n = 0;
        for (const auto& [id, generation] : m_hosted) {
            const auto owner = m_owners.find(id);
            if (owner != m_owners.end() && owner->second == plugin_key && m_resources.count(id) != 0)
                ++n;
        }
        return n;
    }
    void bind_callback(const CallablePtr& callback, const std::string& plugin_key)
    {
        if (!callback)
            return;
        std::lock_guard<std::mutex> lk(m_mtx);
        m_callbacks[plugin_key].push_back(callback);
    }
    std::vector<CallablePtr> take_callbacks_for_plugin(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        auto                        it = m_callbacks.find(plugin_key);
        if (it == m_callbacks.end())
            return {};
        std::vector<CallablePtr> callbacks;
        callbacks.reserve(it->second.size());
        for (const std::weak_ptr<GilSafeCallable>& weak_callback : it->second) {
            if (auto callback = weak_callback.lock())
                callbacks.push_back(std::move(callback));
        }
        m_callbacks.erase(it);
        return callbacks;
    }

    // Notifications with an action whose click has not reached the helper yet (PluginHostUi.hpp).
    void add_pending_click(int id, const std::string& plugin_key, std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_clicks[id] = PendingClick{plugin_key, generation, std::chrono::steady_clock::now() + k_pending_click_park};
    }
    void clear_pending_click(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_clicks.erase(id);
    }
    std::size_t pending_click_count(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto                  now = std::chrono::steady_clock::now();
        std::size_t                 n   = 0;
        for (auto it = m_clicks.begin(); it != m_clicks.end();) {
            if (it->second.expires <= now) {
                it = m_clicks.erase(it);
                continue;
            }
            if (it->second.plugin_key == plugin_key)
                ++n;
            ++it;
        }
        return n;
    }
    // A stopped helper's clicks can never run: they no longer park anything.
    void drop_pending_clicks(const std::string& plugin_key, std::uint64_t generation)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (auto it = m_clicks.begin(); it != m_clicks.end();) {
            if (it->second.plugin_key == plugin_key && it->second.generation <= generation)
                it = m_clicks.erase(it);
            else
                ++it;
        }
    }

private:
    // Long enough for a person to read a warning that stays up (warnings do not fade) and click
    // its action; short enough that a forgotten notification does not hold a helper for good.
    static constexpr std::chrono::minutes k_pending_click_park{10};
    struct PendingClick
    {
        std::string                           plugin_key;
        std::uint64_t                         generation{0};
        std::chrono::steady_clock::time_point expires;
    };
    std::unordered_map<int, PendingClick>                                    m_clicks;
    std::mutex                                                               m_mtx;
    std::unordered_map<int, wxWindow*>                                       m_resources;
    std::unordered_map<int, std::string>                                     m_owners;
    std::unordered_map<int, std::uint64_t>                                   m_hosted;
    std::unordered_map<std::string, std::vector<std::weak_ptr<GilSafeCallable>>> m_callbacks;
    int                                                                      m_next_id{1};
};

// UI work a hosted plugin asks for while EdgeSlicer waits for the helper to import it (on_load:
// Spoolman Filaments opens its settings window there, owner hand test 2026-12-01). Orca allows
// it; its window appears once the main loop runs again. Here the window id is reserved at once
// (the handle is live), and the window itself, and any post/close/show/notification made for it
// during the load, run in order once the load has finished (PluginHostUi::finish_hosted_load).
class LoadDeferral
{
public:
    static LoadDeferral& instance()
    {
        static LoadDeferral d;
        return d;
    }
    void add(const std::string& plugin_key, int window_id, std::function<void()> fn)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        Pending& p = m_pending[plugin_key];
        p.actions.push_back(std::move(fn));
        if (window_id != 0)
            p.windows.push_back(window_id);
        ++m_counts[plugin_key].queued;
    }
    struct Pending
    {
        std::vector<std::function<void()>> actions;
        std::vector<int>                   windows;
    };
    Pending take(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        Pending    out;
        const auto it = m_pending.find(plugin_key);
        if (it != m_pending.end()) {
            out = std::move(it->second);
            m_pending.erase(it);
        }
        return out;
    }
    void count(const std::string& plugin_key, std::size_t flushed, std::size_t dropped)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_counts[plugin_key].flushed += flushed;
        m_counts[plugin_key].dropped += dropped;
    }
    PluginHostUi::DeferredLoadCounts counts(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto                  it = m_counts.find(plugin_key);
        return it == m_counts.end() ? PluginHostUi::DeferredLoadCounts{} : it->second;
    }

private:
    std::mutex                                                        m_mtx;
    std::unordered_map<std::string, Pending>                          m_pending;
    std::unordered_map<std::string, PluginHostUi::DeferredLoadCounts> m_counts;
};

// Runs fn on the UI thread later (CallAfter), or, for a call made while the plugin is being
// loaded, once that load has finished.
void schedule_ui(const std::string& plugin_key, bool during_load, int window_id, std::function<void()> fn)
{
    if (during_load) {
        LoadDeferral::instance().add(plugin_key, window_id, std::move(fn));
        return;
    }
    if (wxTheApp == nullptr)
        return;
    GUI::wxGetApp().CallAfter(std::move(fn));
}

using plugin_host::app_closing;
using plugin_host::run_on_ui_blocking;

wxWindow* ui_parent()
{
    return wxTheApp == nullptr ? nullptr : dynamic_cast<wxWindow*>(GUI::wxGetApp().mainframe);
}

long message_style(const std::string& buttons, const std::string& icon)
{
    long style = wxOK;
    if (buttons == "ok_cancel")
        style = wxOK | wxCANCEL;
    else if (buttons == "yes_no")
        style = wxYES_NO;
    else if (buttons == "yes_no_cancel")
        style = wxYES_NO | wxCANCEL;

    if (icon == "warning")
        style |= wxICON_WARNING;
    else if (icon == "error")
        style |= wxICON_ERROR;
    else if (icon == "question")
        style |= wxICON_QUESTION;
    else
        style |= wxICON_INFORMATION;
    return style;
}

std::string button_to_string(int rc)
{
    switch (rc) {
    case wxID_OK:  return "ok";
    case wxID_YES: return "yes";
    case wxID_NO:  return "no";
    default:       return "cancel";
    }
}

std::string ui_message_in_app(const std::string& text, const std::string& title, const std::string& buttons, const std::string& icon)
{
    const long style = message_style(buttons, icon);
    return run_on_ui_blocking([&]() -> std::string {
        GUI::MessageDialog dlg(nullptr, wxString::FromUTF8(text), wxString::FromUTF8(title), style);
        return button_to_string(dlg.ShowModal());
    });
}

constexpr long WINDOW_MODELESS = 0L;
constexpr long WINDOW_MODAL    = 1L << 0;
constexpr long PLUGIN_WX_STYLE = wxSYSTEM_MENU | wxCAPTION | wxCLOSE_BOX | wxMAXIMIZE_BOX | wxRESIZE_BORDER;
constexpr long DOCK_WX_STYLE   = wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER | wxFRAME_TOOL_WINDOW | wxFRAME_FLOAT_ON_PARENT;

constexpr const char* DOCK_POSITIONS[] = {"left", "right", "bottom", "float"};

bool valid_dock(const std::string& dock)
{
    return std::find(std::begin(DOCK_POSITIONS), std::end(DOCK_POSITIONS), dock) != std::end(DOCK_POSITIONS);
}

// window.orca, OrcaSlicer's page bridge (WebHosting.cpp): postMessage / submit / close /
// onMessage over the app's "wx" script channel. EdgeSlicer delivers a post through
// window.__orcaDispatch.
constexpr const char* ORCA_BRIDGE_JS = R"JS(
(function () {
  if (window.top !== window.self) return;
  if (window.orca) return;
  var handlers = [];
  function channel() {
    // window.wx is installed asynchronously (WebView2: an alias of window.chrome.webview); a page
    // that posts at load may run before it, so fall back to the runtime's own channel.
    if (window.wx && window.wx.postMessage) return window.wx;
    if (window.chrome && window.chrome.webview && window.chrome.webview.postMessage) return window.chrome.webview;
    return null;
  }
  function send(kind, data) {
    try {
      channel().postMessage(JSON.stringify({
        channel: 'orca', kind: kind, data: (data === undefined ? null : data)
      }));
    } catch (e) { }
  }
  window.orca = {
    postMessage: function (d) { send('message', d); },
    submit:      function (d) { send('submit', d); },
    close:       function ()  { send('close'); },
    onMessage:   function (cb) { if (typeof cb === 'function') handlers.push(cb); }
  };
  window.__orcaDispatch = function (payload) {
    var data = payload ? payload.data : null;
    for (var i = 0; i < handlers.length; i++) {
      try { handlers[i](data); } catch (e) {}
    }
  };
  // EdgeSlicer: tells a plugin page tab its document is up, so posts made while it loaded reach
  // its handlers (windows ignore it).
  function ready() { send('ready'); }
  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', ready); else ready();
})();
)JS";

// A hosted plugin's page loads nothing from anywhere: no network, no files, no frames, no form
// posts. Inline script and style (the page itself) and data: images and fonts only, plus https
// images from the registrable domains of the plugin's network grants (owner 2026-12-02: Model
// Search thumbnails; api.printables.com allows https://*.printables.com). Built when the page
// loads and again whenever the plugin's grants change while it is open (a grant or a revoke, an
// audit prompt or the permission section): PluginHtmlWindow::refresh_page_rule reloads the page
// with the new rule.
std::string hosted_page_csp_for(const std::string& plugin_key)
{
    PluginPermissions  permissions;
    PluginInstallState state;
    if (!plugin_key.empty() && PluginManager::instance().get_install_state(plugin_key, state))
        permissions = state.permissions;
    return plugin_net::hosted_page_csp_for_grants(permissions);
}

std::string css_color(const wxColour& c) { return c.GetAsString(wxC2S_HTML_SYNTAX).ToStdString(); }

// OrcaSlicer's theme contract (--orca-bg / -fg / -muted / -border / -accent), so a sample page
// that styles itself from these variables follows the app theme. UI thread.
std::string theme_vars_css()
{
    GUI::GUI_App& app = GUI::wxGetApp();
    std::string   s   = ":root{";
    s += "--orca-bg:" + css_color(app.get_window_default_clr()) + ";";
    s += "--orca-fg:" + css_color(app.get_label_clr_default()) + ";";
    s += "--orca-muted:" + css_color(app.get_label_clr_sys()) + ";";
    s += "--orca-border:" + css_color(app.get_highlight_default_clr()) + ";";
    s += "--orca-accent:#009688;--orca-accent-fg:#ffffff;";
    s += "--orca-font:system-ui,-apple-system,'Segoe UI',Roboto,sans-serif;";
    s += std::string("color-scheme:") + (GUI::GUI_App::dark_mode() ? "dark" : "light") + ";}";
    s += "html,body{background:var(--orca-bg);color:var(--orca-fg);font-family:var(--orca-font);font-size:13px;}";
    s += "button{font:inherit;color:var(--orca-accent-fg);background:var(--orca-accent);border:1px solid var(--orca-accent);"
         "border-radius:4px;padding:5px 14px;cursor:pointer;}";
    s += "th,td{text-align:left;padding:6px 10px;border-bottom:1px solid var(--orca-border);}";
    return s;
}

// What goes in front of the plugin's HTML: the hosted page policy, the theme and the bridge. In
// front of <html> the parser puts them in the document head.
std::string page_prefix(bool hosted, const std::string& csp)
{
    std::string out;
    if (hosted)
        out += "<meta http-equiv=\"Content-Security-Policy\" content=\"" + csp + "\">";
    out += "<style id=\"orca-host-theme-vars\">" + theme_vars_css() + "</style>";
    out += std::string("<script>") + ORCA_BRIDGE_JS + "</script>";
    return out;
}

struct WindowOptions
{
    bool        hosted{false}; // the page belongs to a plugin in edge-plugin-host: locked down
    std::string plugin_key;    // hosted: whose network grants decide the page's image sources
    std::string dock;          // "" = a window; left / right / bottom / float = a panel beside the 3D view
};

class PluginHtmlWindow : public wxDialog
{
public:
    using CloseHandler = std::function<void()>;

    PluginHtmlWindow(wxWindow*             parent,
                     const wxString&       title,
                     const std::string&    html,
                     const wxSize&         size,
                     MessageHandler        on_message,
                     MessageHandler        on_submit,
                     CloseHandler          on_close,
                     std::function<void()> on_destroyed,
                     WindowOptions         options)
        : wxDialog(parent, wxID_ANY, title, wxDefaultPosition, size, options.dock.empty() ? PLUGIN_WX_STYLE : DOCK_WX_STYLE)
        , m_on_message(std::move(on_message))
        , m_on_submit(std::move(on_submit))
        , m_on_close(std::move(on_close))
        , m_on_destroyed(std::move(on_destroyed))
        , m_options(std::move(options))
    {
        auto* sizer = new wxBoxSizer(wxVERTICAL);
        m_browser   = WebView::CreateWebView(this, wxString("about:blank"));
        if (m_browser == nullptr)
            throw std::runtime_error("Failed to create a WebView for orca.host.ui.create_window");
        sizer->Add(m_browser, 1, wxEXPAND);
        SetSizer(sizer);

        m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginHtmlWindow::on_script_message, this);
        if (m_options.hosted) {
            m_browser->Bind(wxEVT_WEBVIEW_NAVIGATING, &PluginHtmlWindow::on_navigating, this);
            m_browser->Bind(wxEVT_WEBVIEW_NEWWINDOW, [](wxWebViewEvent& evt) {
                BOOST_LOG_TRIVIAL(info) << "orca.host.ui: a hosted plugin page asked for a new window; refused";
                evt.Veto();
            });
        }
        m_browser->Bind(wxEVT_WEBVIEW_ERROR, [](wxWebViewEvent& evt) {
            BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: the plugin page failed to load: " << evt.GetString().ToUTF8().data();
            evt.Skip();
        });
        Bind(wxEVT_CLOSE_WINDOW, &PluginHtmlWindow::on_close_window, this);

        // The page goes in once the web view's backend exists: wxWebViewEdge creates WebView2
        // asynchronously and drops a SetPage() made before that, which left the window blank.
        m_html = html;
        if (m_options.hosted)
            m_csp = hosted_page_csp_for(m_options.plugin_key);
        m_page = page_prefix(m_options.hosted, m_csp) + m_html;
        m_page_timer.Bind(wxEVT_TIMER, [this](wxTimerEvent&) { issue_page_when_ready(); });
        issue_page_when_ready();
        if (!m_gate.page_issued)
            m_page_timer.Start(k_page_poll_ms);
        if (!m_options.dock.empty())
            place_docked(size);
    }

    ~PluginHtmlWindow() override
    {
        if (m_on_destroyed)
            m_on_destroyed();
    }

    void post_message(const json& data)
    {
        if (m_browser == nullptr || !m_open)
            return;
        const std::string payload = json{{"data", data}}.dump();
        WebView::RunScript(m_browser, "window.__orcaDispatch && window.__orcaDispatch(" + wxString::FromUTF8(payload) + ");");
    }

    static void post_message(PluginHtmlWindow* window, const json& data)
    {
        if (window != nullptr)
            window->post_message(data);
    }
    // The plugin's grants changed: when the image rule they give differs from the one this page
    // was loaded with, load the page again with the new rule (a meta policy cannot be changed or
    // lifted in place, so a revoke needs a fresh document). The page's own state is lost, as on
    // any reload. UI thread.
    void refresh_page_rule()
    {
        if (!m_options.hosted || m_browser == nullptr || !m_open)
            return;
        const std::string csp = hosted_page_csp_for(m_options.plugin_key);
        if (csp == m_csp)
            return;
        m_csp = csp;
        if (!m_gate.page_issued) {
            m_page = page_prefix(true, m_csp) + m_html; // not shown yet: the pending page gets the new rule
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "orca.host.ui: the image rule of a hosted plugin page changed; reloading it";
        m_gate.begin_reload();
        m_browser->SetPage(wxString::FromUTF8(page_prefix(true, m_csp) + m_html), wxString("about:blank"));
    }

    static void request_close(PluginHtmlWindow* window)
    {
        if (window != nullptr)
            window->Close();
    }
    static void show_panel(PluginHtmlWindow* window, bool show)
    {
        if (window == nullptr)
            return;
        if (show) {
            window->Show(true);
            window->Raise();
        } else {
            window->Hide();
        }
    }
    // Teardown that must not run Python (plugin unload, a helper that is gone).
    static void destroy_silently(PluginHtmlWindow* window)
    {
        if (window == nullptr)
            return;
        window->m_open = false;
        window->m_on_close = nullptr;
        window->m_on_submit = nullptr;
        if (window->IsModal())
            window->EndModal(wxID_CANCEL);
        window->Destroy();
    }

private:
    // A panel "beside the 3D view": EdgeSlicer has no dock area for plugins, so it is a tool
    // window kept above the main window, placed at that edge of it.
    void place_docked(const wxSize& size)
    {
        wxWindow* main = GetParent();
        if (main == nullptr || m_options.dock == "float") {
            CentreOnParent();
            return;
        }
        const wxRect r = main->GetScreenRect();
        wxPoint      pos;
        if (m_options.dock == "left")
            pos = wxPoint(r.GetLeft() + 16, r.GetTop() + 96);
        else if (m_options.dock == "bottom")
            pos = wxPoint(r.GetLeft() + (r.GetWidth() - size.GetWidth()) / 2, r.GetBottom() - size.GetHeight() - 16);
        else
            pos = wxPoint(r.GetRight() - size.GetWidth() - 16, r.GetTop() + 96);
        SetPosition(pos);
    }

    void issue_page_when_ready()
    {
        if (m_gate.page_issued || m_browser == nullptr)
            return;
        const bool ready = m_browser->GetNativeBackend() != nullptr;
        // About 10 s without a backend: set the page anyway (and say so) rather than wait forever.
        const bool give_up = !ready && ++m_page_polls > k_page_max_polls;
        if (!m_gate.should_issue(ready) && !give_up)
            return;
        m_page_timer.Stop();
        m_gate.mark_issued();
        if (give_up)
            BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: the web view backend did not start; setting the plugin page anyway";
        m_browser->SetPage(wxString::FromUTF8(m_page), wxString("about:blank"));
        m_page.clear();
        m_page.shrink_to_fit();
    }

    void on_navigating(wxWebViewEvent& evt)
    {
        // A hosted page loads about:blank and its own page once; after that it stays where it is.
        const std::string url = evt.GetURL().ToStdString(wxConvUTF8);
        if (m_gate.allow_hosted_navigation(url)) {
            evt.Skip();
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "orca.host.ui: a hosted plugin page tried to navigate away; refused";
        evt.Veto();
    }

    void on_script_message(wxWebViewEvent& evt)
    {
        json payload;
        try {
            payload = json::parse(evt.GetString().ToUTF8().data());
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "orca.host.ui window received a non-JSON script message";
            return;
        }
        if (payload.is_object() && payload.value("channel", std::string()) == "orca") {
            const std::string kind = payload.value("kind", std::string());
            const json        data = payload.contains("data") ? payload["data"] : json();
            if (kind == "message") {
                if (m_on_message && m_open)
                    m_on_message(data);
            } else if (kind == "submit") {
                finish(true, data);
            } else if (kind == "close") {
                finish(false, json());
            }
            return;
        }
        // A page that posts on the "wx" channel itself (EdgeSlicer before the bridge).
        if (m_on_message && m_open)
            m_on_message(payload);
    }

    void finish(bool submitted, const json& data)
    {
        if (!m_open)
            return;
        m_open = false;
        if (submitted) {
            if (m_on_submit) {
                MessageHandler cb = std::move(m_on_submit);
                cb(data);
            }
        } else {
            fire_close();
        }
        if (IsModal())
            EndModal(submitted ? wxID_OK : wxID_CANCEL);
        else
            Close();
    }

    void fire_close()
    {
        if (m_close_fired)
            return;
        m_close_fired = true;
        if (m_on_close)
            m_on_close();
    }

    void on_close_window(wxCloseEvent&)
    {
        if (m_open) {
            m_open = false;
            fire_close();
        }
        if (IsModal()) {
            EndModal(wxID_CANCEL);
            return;
        }
        Destroy();
    }

    wxWebView*            m_browser{nullptr};
    MessageHandler        m_on_message;
    MessageHandler        m_on_submit;
    CloseHandler          m_on_close;
    std::function<void()> m_on_destroyed;
    WindowOptions         m_options;
    bool                  m_open{true};
    bool                  m_close_fired{false};
    static constexpr int  k_page_poll_ms{25};
    static constexpr int  k_page_max_polls{400};
    PluginPageGate        m_gate;
    std::string           m_page;
    std::string           m_html; // the plugin's own HTML, kept to rebuild the page
    std::string           m_csp;  // the policy the current page was built with (hosted)
    wxTimer               m_page_timer;
    int                   m_page_polls{0};
};

// Creates the window on the UI thread (later, CallAfter: a page message must never create a
// window from inside the web view's own callback). The id is bound at once so the handle is live.
int open_html_window(const std::string& plugin_key,
                     const std::string& html,
                     const std::string& title,
                     int                w,
                     int                h,
                     bool               modal,
                     MessageHandler     on_message,
                     MessageHandler     on_submit,
                     std::function<void()> on_close,
                     WindowOptions      options,
                     std::uint64_t      hosted_generation,
                     bool               defer_until_loaded = false)
{
    if (options.hosted && options.plugin_key.empty())
        options.plugin_key = plugin_key;
    const int new_id = UiRegistry::instance().reserve_id();
    UiRegistry::instance().bind(new_id, nullptr, plugin_key);
    if (options.hosted)
        UiRegistry::instance().bind_hosted(new_id, hosted_generation);

    schedule_ui(plugin_key, defer_until_loaded, new_id,
                [new_id, plugin_key, html, title, w, h, modal, on_message = std::move(on_message),
                               on_submit = std::move(on_submit), on_close = std::move(on_close), options = std::move(options),
                               hosted_generation]() mutable {
        if (!UiRegistry::instance().is_open(new_id))
            return;
        auto on_destroyed = [new_id]() { UiRegistry::instance().remove(new_id); };
        PluginHtmlWindow* dlg = nullptr;
        try {
            dlg = new PluginHtmlWindow(ui_parent(), wxString::FromUTF8(title), html, wxSize(w, h), std::move(on_message),
                                       std::move(on_submit), std::move(on_close), std::move(on_destroyed), options);
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui: " << ex.what();
            UiRegistry::instance().remove(new_id);
            return;
        }
        UiRegistry::instance().bind(new_id, dlg, plugin_key);
        if (options.hosted)
            UiRegistry::instance().bind_hosted(new_id, hosted_generation);
        if (modal) {
            dlg->ShowModal();
            if (UiRegistry::instance().is_open(new_id))
                dlg->Destroy();
        } else {
            dlg->Show();
        }
    });
    return new_id;
}

struct UiWindowHandle
{
    int id{0};
};

struct UiProgressHandle
{
    int id{0};
};

struct UiDockPanelHandle
{
    int id{0};
};

// ---- In the helper: every call goes to EdgeSlicer -----------------------------------------
//
// edge-plugin-host has no wx application: each orca.host.ui call becomes a host_call that
// EdgeSlicer checks and performs (handle_bridge_call below). The Python callbacks stay here,
// keyed by the window id EdgeSlicer returned; EdgeSlicer sends the page's messages back as
// ui_event batches (PluginHostUi::deliver_hosted_events).

bool in_helper() { return plugin_ipc::in_child_process(); }

struct ChildEntry
{
    std::string plugin_key;
    std::string capability;
    CallablePtr on_message;
    CallablePtr on_submit;
    CallablePtr on_close;
    CallablePtr on_click;
    bool        open{true};
};

class ChildUi
{
public:
    static ChildUi& instance()
    {
        static ChildUi c;
        return c;
    }
    void add(int id, ChildEntry entry)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_entries[id] = std::move(entry);
    }
    bool is_open(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto                  it = m_entries.find(id);
        return it != m_entries.end() && it->second.open;
    }
    void mark_closed(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto                  it = m_entries.find(id);
        if (it != m_entries.end())
            it->second.open = false;
    }
    bool find(int id, ChildEntry& out)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        const auto                  it = m_entries.find(id);
        if (it == m_entries.end())
            return false;
        out = it->second;
        return true;
    }
    void erase(int id)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_entries.erase(id);
    }
    std::vector<ChildEntry> take_for_plugin(const std::string& plugin_key)
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        std::vector<ChildEntry>     out;
        for (auto it = m_entries.begin(); it != m_entries.end();) {
            if (it->second.plugin_key == plugin_key) {
                out.push_back(std::move(it->second));
                it = m_entries.erase(it);
            } else {
                ++it;
            }
        }
        return out;
    }

private:
    std::mutex                          m_mtx;
    std::unordered_map<int, ChildEntry> m_entries;
};

int id_from(const json& value)
{
    if (!value.is_object() || !value.contains("id") || !value["id"].is_number_integer())
        throw std::runtime_error("EdgeSlicer did not return a window id");
    return value["id"].get<int>();
}

ChildEntry child_entry()
{
    ChildEntry entry;
    entry.plugin_key = PluginAuditManager::instance().current_plugin();
    entry.capability = PluginAuditManager::instance().current_capability();
    return entry;
}

json child_call(const std::string& method, json args)
{
    // The call blocks on EdgeSlicer: never with the GIL held (call_host's round trip releases it).
    return plugin_ipc::call_host(method, args);
}

// ---- orca.host.ui ----------------------------------------------------------------------------

std::string ui_message(const std::string& text, const std::string& title, const std::string& buttons, const std::string& icon)
{
    if (in_helper()) {
        const json reply = child_call("host.ui.message", {{"text", text}, {"title", title}, {"buttons", buttons}, {"icon", icon}});
        return reply.value("button", std::string("cancel"));
    }
    return ui_message_in_app(text, title, buttons, icon);
}

py::object ui_create_window(const std::string& html, const std::string& title, int width, int height,
                            py::object on_message, py::object on_close, long style, py::object on_submit)
{
    if ((style & ~WINDOW_MODAL) != 0)
        throw std::invalid_argument("unsupported orca.host.ui.create_window style flags");
    const bool modal = (style & WINDOW_MODAL) != 0;
    const int  w     = width > 0 ? width : 820;
    const int  h     = height > 0 ? height : 600;

    if (in_helper()) {
        ChildEntry entry = child_entry();
        entry.on_message = make_holder(std::move(on_message));
        entry.on_submit  = make_holder(std::move(on_submit));
        entry.on_close   = make_holder(std::move(on_close));
        const int id     = id_from(child_call("host.ui.create_window",
                                              {{"html", html}, {"title", title}, {"width", w}, {"height", h}, {"modal", modal}}));
        ChildUi::instance().add(id, std::move(entry));
        return py::cast(UiWindowHandle{id});
    }

    auto              msg_adapter    = make_message_adapter(std::move(on_message));
    auto              submit_adapter = make_message_adapter(std::move(on_submit), "on_submit");
    CallablePtr       close_holder   = make_holder(std::move(on_close));
    const std::string plugin_key     = PluginAuditManager::instance().current_plugin();
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    const int id = open_html_window(plugin_key, html, title, w, h, modal, std::move(msg_adapter), std::move(submit_adapter),
                                    make_close_adapter(close_holder), WindowOptions{}, 0);
    return py::cast(UiWindowHandle{id});
}

py::object ui_create_dock_panel(const std::string& html, const std::string& title, int width, int height,
                                py::object on_message, py::object on_close, const std::string& dock)
{
    if (!valid_dock(dock))
        throw std::invalid_argument("orca.host.ui.create_dock_panel dock must be \"left\", \"right\", \"bottom\" or \"float\"");
    const int w = width > 0 ? width : 320;
    const int h = height > 0 ? height : 480;

    if (in_helper()) {
        ChildEntry entry = child_entry();
        entry.on_message = make_holder(std::move(on_message));
        entry.on_close   = make_holder(std::move(on_close));
        const int id     = id_from(child_call("host.ui.create_dock_panel",
                                              {{"html", html}, {"title", title}, {"width", w}, {"height", h}, {"dock", dock}}));
        ChildUi::instance().add(id, std::move(entry));
        return py::cast(UiDockPanelHandle{id});
    }

    auto              msg_adapter  = make_message_adapter(std::move(on_message));
    CallablePtr       close_holder = make_holder(std::move(on_close));
    const std::string plugin_key   = PluginAuditManager::instance().current_plugin();
    if (wxTheApp == nullptr)
        throw std::runtime_error("OrcaSlicer application is not initialized");
    WindowOptions options;
    options.dock = dock;
    const int id = open_html_window(plugin_key, html, title, w, h, false, std::move(msg_adapter), nullptr, make_close_adapter(close_holder),
                                    options, 0);
    return py::cast(UiDockPanelHandle{id});
}

void handle_post(int id, py::object data)
{
    json j = py_to_json(data);
    if (in_helper()) {
        child_call("host.ui.post", {{"id", id}, {"data", std::move(j)}});
        return;
    }
    if (wxTheApp == nullptr)
        return;
    GUI::wxGetApp().CallAfter([id, j = std::move(j)]() {
        PluginHtmlWindow::post_message(UiRegistry::instance().get_as<PluginHtmlWindow>(id), j);
    });
}

void handle_close(int id)
{
    if (in_helper()) {
        ChildUi::instance().mark_closed(id);
        child_call("host.ui.close", {{"id", id}});
        return;
    }
    if (wxTheApp == nullptr)
        return;
    GUI::wxGetApp().CallAfter([id]() { PluginHtmlWindow::request_close(UiRegistry::instance().get_as<PluginHtmlWindow>(id)); });
}

void handle_show(int id, bool show)
{
    if (in_helper()) {
        child_call(show ? "host.ui.show" : "host.ui.hide", {{"id", id}});
        return;
    }
    if (wxTheApp == nullptr)
        return;
    GUI::wxGetApp().CallAfter([id, show]() { PluginHtmlWindow::show_panel(UiRegistry::instance().get_as<PluginHtmlWindow>(id), show); });
}

bool handle_is_open(int id)
{
    if (in_helper())
        return ChildUi::instance().is_open(id);
    return UiRegistry::instance().is_open(id);
}

UiProgressHandle progress_create_in_app(const std::string& plugin_key, const std::string& title, const std::string& message, int maximum,
                                        int style, std::uint64_t hosted_generation, bool hosted)
{
    const int max_value = maximum > 0 ? maximum : 100;
    return run_on_ui_blocking([&]() -> UiProgressHandle {
        const int new_id       = UiRegistry::instance().reserve_id();
        auto      on_destroyed = [new_id]() { UiRegistry::instance().remove(new_id); };
        auto*     dlg          = GUI::PluginProgressDialog::create_dialog(ui_parent(), wxString::FromUTF8(title), wxString::FromUTF8(message),
                                                                          max_value, style, std::move(on_destroyed));
        UiRegistry::instance().bind(new_id, dlg, plugin_key);
        if (hosted)
            UiRegistry::instance().bind_hosted(new_id, hosted_generation);
        return UiProgressHandle{new_id};
    });
}

json progress_op_in_app(int id, const std::string& op, int value, const std::string& message, int interval_ms)
{
    return run_on_ui_blocking([&]() -> json {
        auto* d = UiRegistry::instance().get_as<GUI::PluginProgressDialog>(id);
        if (op == "pulse")
            return json{{"continue", GUI::PluginProgressDialog::pulse(d, wxString::FromUTF8(message))}};
        if (op == "update")
            return json{{"continue", GUI::PluginProgressDialog::update(d, value, wxString::FromUTF8(message))}};
        if (op == "start_pulse")
            GUI::PluginProgressDialog::start_pulse(d, interval_ms, wxString::FromUTF8(message));
        else if (op == "stop_pulse")
            GUI::PluginProgressDialog::stop_pulse(d);
        else if (op == "close")
            GUI::PluginProgressDialog::request_close(d);
        return json{{"continue", true}, {"open", UiRegistry::instance().is_open(id)}};
    });
}

UiProgressHandle ui_create_progress_dialog(const std::string& title, const std::string& message, int maximum, int style)
{
    if (in_helper()) {
        const int id = id_from(child_call("host.ui.progress",
                                          {{"op", "create"}, {"title", title}, {"message", message}, {"maximum", maximum}, {"style", style}}));
        return UiProgressHandle{id};
    }
    return progress_create_in_app(PluginAuditManager::instance().current_plugin(), title, message, maximum, style, 0, false);
}

UiProgressHandle* new_progress_dialog(const std::string& title, const std::string& message, int maximum, int style)
{
    return new UiProgressHandle(ui_create_progress_dialog(title, message, maximum, style));
}

json progress_op(int id, const std::string& op, int value = 0, const std::string& message = std::string(), int interval_ms = 100)
{
    if (in_helper())
        return child_call("host.ui.progress", {{"op", op}, {"id", id}, {"value", value}, {"message", message}, {"interval_ms", interval_ms}});
    return progress_op_in_app(id, op, value, message, interval_ms);
}

bool progress_is_open(int id)
{
    if (in_helper())
        return progress_op(id, "is_open").value("open", false);
    return UiRegistry::instance().is_open(id);
}

void plater_notification(GUI::NotificationManager::NotificationLevel notification_level, const std::string& text,
                         const std::string& hypertext, py::object on_click)
{
    if (in_helper()) {
        ChildEntry  entry = child_entry();
        entry.on_click    = make_holder(std::move(on_click));
        const bool  click = static_cast<bool>(entry.on_click);
        const int   id    = id_from(child_call("host.ui.notify", {{"level", static_cast<int>(notification_level)},
                                                                  {"text", text},
                                                                  {"hypertext", hypertext},
                                                                  {"click", click}}));
        if (click)
            ChildUi::instance().add(id, std::move(entry));
        return;
    }

    const std::string plugin_key = PluginAuditManager::instance().current_plugin();
    CallablePtr       holder     = make_holder(std::move(on_click));
    if (holder)
        UiRegistry::instance().bind_callback(holder, plugin_key);

    std::function<bool(wxEvtHandler*)> callback;
    if (holder) {
        callback = [holder](wxEvtHandler*) -> bool {
            if (!holder->active.load(std::memory_order_acquire))
                return false;
            PythonGILState gil;
            if (!gil)
                return false;
            try {
                py::object result = holder->fn();
                return result.is_none() || result.cast<bool>();
            } catch (py::error_already_set& e) {
                BOOST_LOG_TRIVIAL(error) << "orca.host.ui notification callback raised: " << e.what();
                PyErr_Clear();
                return false;
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(error) << "orca.host.ui notification callback raised: " << e.what();
                return false;
            } catch (...) {
                BOOST_LOG_TRIVIAL(error) << "orca.host.ui notification callback raised an unknown exception";
                return false;
            }
        };
    }

    run_on_ui_blocking([notification_level, text, hypertext, callback = std::move(callback)]() mutable {
        GUI::Plater* plater = GUI::wxGetApp().plater();
        if (plater == nullptr || plater->get_notification_manager() == nullptr)
            throw std::runtime_error("Plater is not available");
        plater->get_notification_manager()->push_notification(GUI::NotificationType::CustomNotification, notification_level, text,
                                                              hypertext, std::move(callback));
    });
}

// ---- In EdgeSlicer: the helper's UI host calls ------------------------------------------------

plugin_ipc::HostResult deny(std::string message)
{
    plugin_ipc::HostResult r;
    r.ok    = false;
    r.error = std::move(message);
    return r;
}

plugin_ipc::HostResult ok_value(json value)
{
    plugin_ipc::HostResult r;
    r.ok    = true;
    r.value = std::move(value);
    return r;
}

// The title of a window a helper opens. Fixed for the window's life: it closes with that helper.
std::string marked_title(const std::string& plugin_key, const std::string& title)
{
    const std::string clean = HomeTab::plugin_title(plugin_ipc::plugin_text_for_dialog(title, 120),
                                                    plugin_ipc::PluginHostClient::instance().helper_runs_without_sandbox(plugin_key),
                                                    _u8L("No sandbox"));
    return clean.empty() ? plugin_ipc::plugin_text_for_dialog(plugin_key) : clean;
}

// Strict argument readers: the helper is untrusted. Each throws std::invalid_argument.
std::string arg_string(const json& args, const char* key, std::size_t max_bytes, const std::string& fallback = std::string())
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return fallback;
    if (!it->is_string())
        throw std::invalid_argument(std::string("'") + key + "' must be a string");
    const std::string& s = it->get_ref<const std::string&>();
    if (s.size() > max_bytes)
        throw std::invalid_argument(std::string("'") + key + "' is too long");
    return s;
}

int arg_int(const json& args, const char* key, int lo, int hi, int fallback)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return fallback;
    if (!it->is_number_integer())
        throw std::invalid_argument(std::string("'") + key + "' must be an integer");
    const auto v = it->get<std::int64_t>();
    if (v < lo || v > hi)
        throw std::invalid_argument(std::string("'") + key + "' is out of range");
    return static_cast<int>(v);
}

bool arg_bool(const json& args, const char* key, bool fallback)
{
    const auto it = args.find(key);
    if (it == args.end() || it->is_null())
        return fallback;
    if (!it->is_boolean())
        throw std::invalid_argument(std::string("'") + key + "' must be true or false");
    return it->get<bool>();
}

int arg_owned_id(const plugin_ipc::HostCall& call)
{
    const int id = arg_int(call.args, "id", 1, (std::numeric_limits<int>::max)(), 0);
    if (id == 0 || !UiRegistry::instance().owned_by(id, call.plugin_key))
        throw std::invalid_argument("not a window of this plugin");
    return id;
}

void check_payload(const json& data)
{
    if (data.dump().size() > plugin_ipc::k_max_ui_payload_bytes)
        throw std::invalid_argument("the message is larger than 1 MiB");
}

// A window event for the helper that opened the window (never a later one).
MessageHandler forward_to_helper(const std::string& plugin_key, std::uint64_t generation, std::shared_ptr<int> id, const char* kind)
{
    return [plugin_key, generation, id, kind](const json& data) {
        if (data.dump().size() > plugin_ipc::k_max_ui_payload_bytes) {
            BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: dropped a page message over 1 MiB from " << plugin_key;
            return;
        }
        plugin_ipc::PluginHostClient::UiEvent e;
        e.generation = generation;
        e.window     = *id;
        e.kind       = kind;
        e.data       = data;
        plugin_ipc::PluginHostClient::instance().post_ui_event(plugin_key, std::move(e));
    };
}

std::string project_path_for(const std::string& plugin_key, const std::string& path)
{
    // Same rule as a lifecycle event that names a path: only a path the plugin's grants cover,
    // never a secret store.
    if (path.empty())
        return path;
    try {
        const boost::filesystem::path p(path);
        PluginAuditManager&           audit = PluginAuditManager::instance();
        if (audit.is_denied_path(p))
            return std::string();
        PluginInstallState state;
        if (PluginManager::instance().get_install_state(plugin_key, state) && state.permissions.full_access)
            return path;
        return audit.check_hosted_path_access(p, /*is_write=*/false).allowed ? path : std::string();
    } catch (...) {
        return std::string();
    }
}

// host.ui.notify, checked. With an action, the click goes back to the helper that pushed the
// notification (its on_click runs there), and until then that helper is parked like one with a
// window open: an event listener running after an export no longer stops it and makes the click
// a silent no-op (OrcaBricks "Show bricks", owner hand test 2026-12-01).
struct HostedNotification
{
    int                   id{0};
    int                   level{0};
    std::string           text;
    std::string           hypertext;
    std::function<void()> click; // empty without an action
};

HostedNotification parse_notify(const plugin_ipc::HostCall& call)
{
    const json&        args = call.args;
    HostedNotification n;
    n.level     = arg_int(args, "level", static_cast<int>(GUI::NotificationManager::NotificationLevel::ProgressBarNotificationLevel),
                          static_cast<int>(GUI::NotificationManager::NotificationLevel::ErrorNotificationLevel),
                          static_cast<int>(GUI::NotificationManager::NotificationLevel::RegularNotificationLevel));
    n.text      = arg_string(args, "text", plugin_ipc::k_max_message_bytes);
    n.hypertext = arg_string(args, "hypertext", 4096);
    n.id        = UiRegistry::instance().reserve_id();
    if (arg_bool(args, "click", false)) {
        UiRegistry::instance().add_pending_click(n.id, call.plugin_key, call.helper_generation);
        auto forward = forward_to_helper(call.plugin_key, call.helper_generation, std::make_shared<int>(n.id), plugin_ipc::k_ui_kind_click);
        n.click      = [forward, plugin_key = call.plugin_key, label = n.hypertext]() {
            BOOST_LOG_TRIVIAL(info) << "orca.host.ui: notification action \"" << label << "\" of " << plugin_key
                                    << " clicked; sending it to the plugin";
            forward(json());
        };
    }
    return n;
}

plugin_ipc::HostResult bridge_call(const plugin_ipc::HostCall& call)
{
    const json&       args   = call.args;
    const std::string method = call.method;
    // During the plugin's import nothing is shown yet: windows, panels, their posts and
    // notifications are queued and run once the load has finished (finish_hosted_load). The
    // queue does not need the GUI; the load's end decides whether it runs.
    const bool deferred = call.during_load;
    // A page's post_message (orca.pages): to the plugin's own page tab, if it is shown. Needs no
    // GUI here (the tab moves it to the UI thread); while the plugin is being loaded no tab exists.
    if (method == "host.ui.page_post") {
        const std::string page = arg_string(args, "page", plugin_ipc::k_max_capability_name_bytes);
        if (page.empty())
            throw std::invalid_argument("'page' is missing");
        json data = args.contains("data") ? args["data"] : json();
        check_payload(data);
        if (deferred)
            return ok_value({{"delivered", false}});
        const PluginCapabilityId id{PluginCapabilityType::Pages, page, call.plugin_key};
        if (!plugin_pages::is_hosted_page(id))
            throw std::invalid_argument("not a page of this plugin");
        return ok_value({{"delivered", plugin_pages::deliver_post(id, data)}});
    }
    if (method == "host.ui.notify") {
        PluginHostUi::NotificationSink sink;
        {
            std::lock_guard<std::mutex> lock(g_notification_sink_mutex);
            sink = g_notification_sink;
        }
        if (sink) {
            HostedNotification n = parse_notify(call);
            sink(n.level, n.text, n.hypertext, n.click);
            return ok_value({{"id", n.id}});
        }
    }
    // Tests: the plater state under the test model seam, without a wx application.
    if (!deferred && method == "host.plater.state" && wxTheApp == nullptr && host_bindings::plater_set_for_testing())
        return ok_value({{"project_dirty", false}, {"presets_dirty", false}, {"inside_snapshot_capture", false}, {"project_path", ""}});
    if (!deferred && wxTheApp == nullptr)
        return deny("EdgeSlicer has no window to show this in (it runs without its GUI)");
    if (wxTheApp != nullptr && app_closing())
        return deny("OrcaSlicer is closing");

    if (method == "host.ui.message") {
        const std::string buttons = arg_string(args, "buttons", 32, "ok");
        const std::string icon    = arg_string(args, "icon", 32, "info");
        if (buttons != "ok" && buttons != "ok_cancel" && buttons != "yes_no" && buttons != "yes_no_cancel")
            throw std::invalid_argument("unknown buttons");
        if (icon != "info" && icon != "warning" && icon != "error" && icon != "question")
            throw std::invalid_argument("unknown icon");
        return ok_value({{"button", ui_message_in_app(arg_string(args, "text", plugin_ipc::k_max_message_bytes),
                                                      marked_title(call.plugin_key, arg_string(args, "title", 256, "OrcaSlicer")), buttons, icon)}});
    }
    if (method == "host.ui.create_window" || method == "host.ui.create_dock_panel") {
        const bool        dock_panel = method == "host.ui.create_dock_panel";
        const std::string html       = arg_string(args, "html", plugin_ipc::k_max_config_ui_bytes);
        const std::string title      = marked_title(call.plugin_key, arg_string(args, "title", 256, "OrcaSlicer"));
        const int         w          = arg_int(args, "width", 0, 4096, 0);
        const int         h          = arg_int(args, "height", 0, 4096, 0);
        WindowOptions     options;
        options.hosted = true;
        bool modal     = false;
        if (dock_panel) {
            options.dock = arg_string(args, "dock", 16, "right");
            if (!valid_dock(options.dock))
                throw std::invalid_argument("unknown dock position");
        } else {
            modal = arg_bool(args, "modal", false);
        }
        // The id is only known once reserved; the handlers read it through this cell.
        auto      id_cell = std::make_shared<int>(0);
        const int width   = w > 0 ? std::max(w, 160) : (dock_panel ? 320 : 820);
        const int height  = h > 0 ? std::max(h, 120) : (dock_panel ? 480 : 600);
        const auto close  = forward_to_helper(call.plugin_key, call.helper_generation, id_cell, plugin_ipc::k_ui_kind_close);
        *id_cell          = open_html_window(call.plugin_key, html, title, width, height, modal,
                                             forward_to_helper(call.plugin_key, call.helper_generation, id_cell, plugin_ipc::k_ui_kind_message),
                                             dock_panel ? MessageHandler() :
                                                          forward_to_helper(call.plugin_key, call.helper_generation, id_cell, plugin_ipc::k_ui_kind_submit),
                                             [close]() { close(json()); }, options, call.helper_generation, deferred);
        if (deferred)
            BOOST_LOG_TRIVIAL(info) << "orca.host.ui: " << call.plugin_key << " asked for a " << (dock_panel ? "panel" : "window")
                                    << " while loading; it opens once the load has finished (id " << *id_cell << ")";
        return ok_value({{"id", *id_cell}});
    }
    if (method == "host.ui.post") {
        const int id = arg_owned_id(call);
        json      data = args.contains("data") ? args["data"] : json();
        check_payload(data);
        schedule_ui(call.plugin_key, deferred, 0, [id, plugin_key = call.plugin_key, data = std::move(data)]() {
            auto* window = UiRegistry::instance().get_as<PluginHtmlWindow>(id);
            if (window == nullptr) {
                // Closed (or never opened) before the message got there: say so instead of
                // dropping it silently (3D Model Search stayed at "searching...", 2026-12-01).
                BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: window.post from " << plugin_key << " dropped: window " << id
                                           << " is not open";
                return;
            }
            PluginHtmlWindow::post_message(window, data);
        });
        return ok_value(json::object());
    }
    if (method == "host.ui.close" || method == "host.ui.show" || method == "host.ui.hide") {
        const int id = arg_owned_id(call);
        if (method == "host.ui.close")
            schedule_ui(call.plugin_key, deferred, 0,
                        [id]() { PluginHtmlWindow::request_close(UiRegistry::instance().get_as<PluginHtmlWindow>(id)); });
        else
            schedule_ui(call.plugin_key, deferred, 0, [id, show = method == "host.ui.show"]() {
                PluginHtmlWindow::show_panel(UiRegistry::instance().get_as<PluginHtmlWindow>(id), show);
            });
        return ok_value(json::object());
    }
    if (method == "host.ui.is_open") {
        const int id = arg_int(args, "id", 0, (std::numeric_limits<int>::max)(), 0);
        return ok_value({{"open", UiRegistry::instance().owned_by(id, call.plugin_key) && UiRegistry::instance().is_open(id)}});
    }
    if (deferred && (method == "host.ui.progress" || method == "host.plater.state"))
        return deny(method + " is not available while the plugin is being loaded; call it from a script or a window callback");
    if (method == "host.ui.progress") {
        const std::string op = arg_string(args, "op", 32);
        if (op == "create") {
            constexpr int allowed = wxPD_APP_MODAL | wxPD_AUTO_HIDE | wxPD_CAN_ABORT | wxPD_CAN_SKIP | wxPD_ELAPSED_TIME |
                                    wxPD_ESTIMATED_TIME | wxPD_REMAINING_TIME | wxPD_SMOOTH;
            const int style = arg_int(args, "style", 0, (std::numeric_limits<int>::max)(), wxPD_APP_MODAL | wxPD_AUTO_HIDE);
            if ((style & ~allowed) != 0)
                throw std::invalid_argument("unsupported progress dialog style flags");
            const UiProgressHandle h = progress_create_in_app(call.plugin_key, marked_title(call.plugin_key, arg_string(args, "title", 256)),
                                                              arg_string(args, "message", plugin_ipc::k_max_message_bytes),
                                                              arg_int(args, "maximum", 0, 1000000000, 100), style,
                                                              call.helper_generation, true);
            return ok_value({{"id", h.id}});
        }
        if (op != "pulse" && op != "update" && op != "start_pulse" && op != "stop_pulse" && op != "close" && op != "is_open")
            throw std::invalid_argument("unknown progress operation");
        const int id = arg_int(args, "id", 0, (std::numeric_limits<int>::max)(), 0);
        if (!UiRegistry::instance().owned_by(id, call.plugin_key))
            return ok_value({{"continue", false}, {"open", false}});
        if (op == "is_open")
            return ok_value({{"open", UiRegistry::instance().is_open(id)}});
        return ok_value(progress_op_in_app(id, op, arg_int(args, "value", 0, 1000000000, 0),
                                           arg_string(args, "message", plugin_ipc::k_max_message_bytes),
                                           arg_int(args, "interval_ms", 10, 60000, 100)));
    }
    if (method == "host.ui.notify") {
        HostedNotification n = parse_notify(call);
        std::function<bool(wxEvtHandler*)> callback;
        if (n.click)
            callback = [click = n.click](wxEvtHandler*) -> bool {
                click();
                return true;
            };
        const int level = n.level, id = n.id;
        const std::string text = n.text, hypertext = n.hypertext;
        auto push = [level, text, hypertext, callback = std::move(callback)]() mutable {
            GUI::Plater* plater = GUI::wxGetApp().plater();
            if (plater == nullptr || plater->get_notification_manager() == nullptr)
                throw std::runtime_error("Plater is not available");
            plater->get_notification_manager()->push_notification(GUI::NotificationType::CustomNotification,
                                                                  static_cast<GUI::NotificationManager::NotificationLevel>(level), text,
                                                                  hypertext, std::move(callback));
        };
        if (deferred) {
            // Asked for in on_load: shown once the load has finished.
            schedule_ui(call.plugin_key, true, 0, [push = std::move(push), id]() mutable {
                try {
                    push();
                } catch (const std::exception& ex) {
                    UiRegistry::instance().clear_pending_click(id);
                    BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: notification after load not shown: " << ex.what();
                }
            });
            return ok_value({{"id", id}});
        }
        try {
            run_on_ui_blocking(std::move(push));
        } catch (...) {
            UiRegistry::instance().clear_pending_click(id); // never shown: nothing to wait for
            throw;
        }
        return ok_value({{"id", id}});
    }
    if (method == "host.plater.state") {
        json state = run_on_ui_blocking([]() -> json {
            GUI::Plater* plater = GUI::wxGetApp().plater();
            if (plater == nullptr)
                throw std::runtime_error("Plater is not available");
            return json{{"project_dirty", plater->is_project_dirty()},
                        {"presets_dirty", plater->is_presets_dirty()},
                        {"inside_snapshot_capture", plater->inside_snapshot_capture()},
                        {"project_path", GUI::into_u8(plater->get_project_filename(".3mf"))}};
        });
        state["project_path"] = project_path_for(call.plugin_key, state.value("project_path", std::string()));
        return ok_value(std::move(state));
    }
    return deny("unknown host method: " + method);
}

} // namespace

void PluginHostUi::run_on_ui_thread(std::function<void()> fn)
{
    run_on_ui_blocking(std::move(fn));
}

std::string PluginHostUi::path_visible_to_plugin(const std::string& plugin_key, const std::string& path)
{
    return project_path_for(plugin_key, path);
}

bool PluginHostUi::is_plugin_window(const wxWindow* window) { return dynamic_cast<const PluginHtmlWindow*>(window) != nullptr; }

namespace {
const char* const k_bridge_methods[] = {"host.ui.message",  "host.ui.create_window", "host.ui.create_dock_panel",
                                        "host.ui.post",     "host.ui.close",         "host.ui.show",
                                        "host.ui.hide",     "host.ui.is_open",       "host.ui.progress",
                                        "host.ui.notify",   "host.plater.state",     "host.ui.page_post"};
} // namespace

bool PluginHostUi::is_bridge_method(const std::string& method)
{
    return std::find(std::begin(k_bridge_methods), std::end(k_bridge_methods), method) != std::end(k_bridge_methods);
}

std::vector<std::string> PluginHostUi::bridge_methods() { return {std::begin(k_bridge_methods), std::end(k_bridge_methods)}; }

plugin_ipc::HostResult PluginHostUi::handle_bridge_call(const plugin_ipc::HostCall& call)
{
    if (!is_bridge_method(call.method))
        return deny("unknown host method: " + call.method);
    plugin_ipc::HostResult result;
    try {
        result = bridge_call(call);
    } catch (const std::invalid_argument& ex) {
        result = deny(std::string("bad ") + call.method + " call: " + ex.what());
    } catch (const std::exception& ex) {
        result = deny(ex.what());
    } catch (...) {
        result = deny(call.method + " failed");
    }
    // A plugin may swallow the exception the refusal raises (OrcaBricks' "Show bricks" does), so
    // say here what went wrong.
    if (!result.ok)
        BOOST_LOG_TRIVIAL(warning) << "orca.host.ui: " << call.method << " from " << call.plugin_key << " refused: " << result.error;
    return result;
}

void PluginHostUi::refresh_hosted_page_rules(const std::string& plugin_key)
{
    if (plugin_key.empty() || in_helper())
        return;
    // The plugin's page tabs reload with the new rule too (they move to the UI thread themselves).
    plugin_pages::notify_grants_changed(plugin_key);
    if (wxTheApp == nullptr)
        return;
    auto refresh = [plugin_key]() {
        for (wxWindow* window : UiRegistry::instance().hosted_windows(plugin_key))
            if (auto* dialog = dynamic_cast<PluginHtmlWindow*>(window))
                dialog->refresh_page_rule();
    };
    if (wxIsMainThread())
        refresh();
    else
        GUI::wxGetApp().CallAfter(refresh);
}

void PluginHostUi::close_hosted_windows(const std::string& plugin_key, std::uint64_t generation)
{
    if (plugin_key.empty())
        return;
    UiRegistry::instance().drop_pending_clicks(plugin_key, generation);
    if (wxTheApp == nullptr)
        return;
    auto teardown = [plugin_key, generation]() {
        for (auto* window : UiRegistry::instance().take_hosted(plugin_key, generation)) {
            if (auto* dialog = dynamic_cast<PluginHtmlWindow*>(window))
                PluginHtmlWindow::destroy_silently(dialog);
            else if (auto* progress = dynamic_cast<GUI::PluginProgressDialog*>(window))
                GUI::PluginProgressDialog::request_close(progress);
            else if (window != nullptr)
                window->Destroy();
        }
    };
    if (wxIsMainThread())
        teardown();
    else
        GUI::wxGetApp().CallAfter(teardown);
}

std::size_t PluginHostUi::hosted_window_count(const std::string& plugin_key) { return UiRegistry::instance().hosted_count(plugin_key); }

std::size_t PluginHostUi::hosted_pending_click_count(const std::string& plugin_key)
{
    return UiRegistry::instance().pending_click_count(plugin_key);
}

void PluginHostUi::clear_pending_click(int id) { UiRegistry::instance().clear_pending_click(id); }

std::string PluginHostUi::hosted_page_csp(const std::string& plugin_key) { return hosted_page_csp_for(plugin_key); }

std::string PluginHostUi::hosted_page_document(const std::string& csp, const std::string& html) { return page_prefix(true, csp) + html; }

std::string PluginHostUi::theme_css() { return wxTheApp == nullptr ? std::string() : theme_vars_css(); }

nlohmann::json PluginHostUi::config_page_theme()
{
    if (wxTheApp == nullptr)
        return json{{"theme", "light"}, {"css", ""}};
    return json{{"theme", GUI::GUI_App::dark_mode() ? "dark" : "light"}, {"css", theme_vars_css()}};
}

void PluginHostUi::set_notification_sink_for_testing(NotificationSink sink)
{
    std::lock_guard<std::mutex> lock(g_notification_sink_mutex);
    g_notification_sink = std::move(sink);
}

std::vector<int> PluginHostUi::finish_hosted_load(const std::string& plugin_key, bool loaded, bool open_windows)
{
    LoadDeferral::Pending pending = LoadDeferral::instance().take(plugin_key);
    if (pending.actions.empty())
        return {};
    if (loaded && open_windows) {
        const std::size_t n = pending.actions.size();
        if (wxTheApp != nullptr) {
            for (auto& fn : pending.actions)
                GUI::wxGetApp().CallAfter(std::move(fn));
        } else {
            // No GUI (tests, a command-line run): nothing to show them in.
            for (const int id : pending.windows)
                UiRegistry::instance().remove(id);
        }
        LoadDeferral::instance().count(plugin_key, n, 0);
        BOOST_LOG_TRIVIAL(info) << "orca.host.ui: " << plugin_key << " loaded; " << n << " queued UI action(s) run now";
        return {};
    }
    // A failed load (its helper is reset, which closes the reserved ids) or a re-import of a
    // plugin already loaded once (a new helper after a reset or an eviction): what on_load asked
    // for is not shown again. The reserved windows are released; the caller tells the helper they
    // closed, so the plugin's handles report closed.
    for (const int id : pending.windows)
        UiRegistry::instance().remove(id);
    LoadDeferral::instance().count(plugin_key, 0, pending.actions.size());
    BOOST_LOG_TRIVIAL(info) << "orca.host.ui: " << plugin_key << (loaded ? " re-imported" : " did not load") << "; "
                            << pending.actions.size() << " UI action(s) from on_load not shown";
    return loaded ? pending.windows : std::vector<int>{};
}

PluginHostUi::DeferredLoadCounts PluginHostUi::deferred_load_counts_for_testing(const std::string& plugin_key)
{
    return LoadDeferral::instance().counts(plugin_key);
}

std::pair<std::uint64_t, std::uint64_t> PluginHostUi::deliver_hosted_events(const std::string&    plugin_key,
                                                                             const nlohmann::json& events,
                                                                             std::string*          first_error)
{
    // A callback that raises is written to the helper log and its text goes back to EdgeSlicer
    // (3D Model Search's on_message raised three times, 2026-12-01, and nothing said why).
    auto note = [&](const std::string& what) {
        plugin_ipc::child_diag("window callback of " + plugin_key + " raised: " + what);
        if (first_error != nullptr && first_error->empty())
            *first_error = what;
    };
    std::uint64_t delivered = 0;
    std::uint64_t failed    = 0;
    if (!events.is_array())
        return {0, 0};
    for (const json& e : events) {
        if (!e.is_object() || !e.contains("window") || !e["window"].is_number_integer() || !e.contains("kind") || !e["kind"].is_string()) {
            ++failed;
            continue;
        }
        const int         id   = e["window"].get<int>();
        const std::string kind = e["kind"].get<std::string>();
        if (kind == plugin_ipc::k_ui_kind_page) {
            // A message from one of the plugin's page tabs: its page capability's on_message (the
            // trampoline decodes the JSON as Orca does). Pages are found by name, not window id.
            const json& d = e.contains("data") ? e["data"] : json();
            if (!d.is_object() || !d.contains("page") || !d["page"].is_string()) {
                ++failed;
                continue;
            }
            const std::string page = d["page"].get<std::string>();
            auto cap = std::dynamic_pointer_cast<PagesPluginCapability>(
                PluginManager::instance().get_plugin_capability({PluginCapabilityType::Pages, page, plugin_key}, /*only_enabled=*/false));
            if (!cap) {
                note("page_message: page '" + page + "' is not loaded");
                ++failed;
                continue;
            }
            const json payload = d.contains("data") ? d["data"] : json();
            ScopedPluginAuditContext audit(plugin_key, page);
            try {
                cap->on_message(payload.dump(-1, ' ', false, json::error_handler_t::replace));
                ++delivered;
            } catch (py::error_already_set& ex) {
                BOOST_LOG_TRIVIAL(error) << "orca.pages on_message of " << plugin_key << "/" << page << " raised: " << ex.what();
                note("page_message: " + std::string(ex.what()));
                ++failed;
            } catch (const std::exception& ex) {
                BOOST_LOG_TRIVIAL(error) << "orca.pages on_message of " << plugin_key << "/" << page << " failed: " << ex.what();
                note("page_message: " + std::string(ex.what()));
                ++failed;
            }
            continue;
        }
        ChildEntry        entry;
        if (!ChildUi::instance().find(id, entry) || entry.plugin_key != plugin_key) {
            ++failed;
            continue;
        }
        CallablePtr fn;
        bool        with_data = true;
        if (kind == plugin_ipc::k_ui_kind_message) {
            if (!entry.open)
                continue;
            fn = entry.on_message;
        } else if (kind == plugin_ipc::k_ui_kind_submit) {
            ChildUi::instance().mark_closed(id);
            fn = entry.on_submit;
        } else if (kind == plugin_ipc::k_ui_kind_close) {
            ChildUi::instance().mark_closed(id);
            fn        = entry.on_close;
            with_data = false;
        } else if (kind == plugin_ipc::k_ui_kind_click) {
            fn        = entry.on_click;
            with_data = false;
        } else {
            ++failed;
            continue;
        }
        if (!fn) {
            ++delivered;
            continue;
        }
        // The callback may call back into EdgeSlicer (window.post): it does so as this plugin.
        ScopedPluginAuditContext audit(plugin_key, entry.capability);
        PythonGILState           gil;
        if (!gil) {
            ++failed;
            continue;
        }
        try {
            if (with_data)
                fn->fn(json_to_py(e.contains("data") ? e["data"] : json()));
            else
                fn->fn();
            ++delivered;
        } catch (py::error_already_set& ex) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui " << kind << " handler of " << plugin_key << " raised: " << ex.what();
            note(kind + ": " + ex.what());
            PyErr_Clear();
            ++failed;
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "orca.host.ui " << kind << " handler of " << plugin_key << " failed: " << ex.what();
            note(kind + ": " + ex.what());
            ++failed;
        }
    }
    return {delivered, failed};
}

void PluginHostUi::RegisterBindings(pybind11::module_& host)
{
    auto ui = host.def_submodule(
        "ui",
        "Host UI: native dialogs and interactive HTML windows. Calls run on the main/UI "
        "thread (marshaled from the plugin thread). Do not call these from a slicing pipeline hook.");

    ui.def("message", &ui_message, py::arg("text"), py::arg("title") = "OrcaSlicer", py::arg("buttons") = "ok",
           py::arg("icon") = "info",
           "Show a native modal message box; returns the clicked button id "
           "(\"ok\"/\"cancel\"/\"yes\"/\"no\"). buttons: \"ok\"|\"ok_cancel\"|\"yes_no\"|\"yes_no_cancel\"; "
           "icon: \"info\"|\"warning\"|\"error\"|\"question\".");

    ui.attr("PD_APP_MODAL")      = py::int_(wxPD_APP_MODAL);
    ui.attr("PD_AUTO_HIDE")      = py::int_(wxPD_AUTO_HIDE);
    ui.attr("PD_CAN_ABORT")      = py::int_(wxPD_CAN_ABORT);
    ui.attr("PD_CAN_SKIP")       = py::int_(wxPD_CAN_SKIP);
    ui.attr("PD_ELAPSED_TIME")   = py::int_(wxPD_ELAPSED_TIME);
    ui.attr("PD_ESTIMATED_TIME") = py::int_(wxPD_ESTIMATED_TIME);
    ui.attr("PD_REMAINING_TIME") = py::int_(wxPD_REMAINING_TIME);
    ui.attr("WINDOW_MODELESS")   = py::int_(WINDOW_MODELESS);
    ui.attr("WINDOW_MODAL")      = py::int_(WINDOW_MODAL);

    py::class_<UiWindowHandle>(ui, "UiWindow", "Handle to a plugin HTML window or modal dialog created by create_window().")
        .def_property_readonly("id", [](const UiWindowHandle& h) { return h.id; })
        .def("post", [](const UiWindowHandle& h, py::object data) { handle_post(h.id, std::move(data)); },
             py::arg("data"), "Send a payload to the page (orca.onMessage).")
        .def("close", [](const UiWindowHandle& h) { handle_close(h.id); }, "Close the window (fires on_close).")
        .def("is_open", [](const UiWindowHandle& h) { return handle_is_open(h.id); },
             "Return True while the window is open.");

    ui.def("create_window", &ui_create_window, py::arg("html"), py::arg("title") = "OrcaSlicer", py::arg("width") = 820,
           py::arg("height") = 600, py::arg("on_message") = py::none(), py::arg("on_close") = py::none(),
           py::arg("style") = WINDOW_MODELESS, py::arg("on_submit") = py::none(),
           "Open a persistent HTML window or modal dialog and return a UiWindow. on_message(data) runs when the page "
           "posts (orca.postMessage), on_submit(data) when it submits (orca.submit, which also closes it).");

    py::class_<UiDockPanelHandle>(ui, "UiDockPanel",
                                  "Handle to an HTML panel beside the 3D view (create_dock_panel). In EdgeSlicer the panel is a "
                                  "tool window kept above the main window at the requested edge.")
        .def_property_readonly("id", [](const UiDockPanelHandle& h) { return h.id; })
        .def("post", [](const UiDockPanelHandle& h, py::object data) { handle_post(h.id, std::move(data)); }, py::arg("data"))
        .def("show", [](const UiDockPanelHandle& h) { handle_show(h.id, true); })
        .def("hide", [](const UiDockPanelHandle& h) { handle_show(h.id, false); })
        .def("close", [](const UiDockPanelHandle& h) { handle_close(h.id); })
        .def("is_open", [](const UiDockPanelHandle& h) { return handle_is_open(h.id); });

    ui.def("create_dock_panel", &ui_create_dock_panel, py::arg("html"), py::arg("title") = "OrcaSlicer",
           py::arg("width") = 320, py::arg("height") = 480, py::arg("on_message") = py::none(),
           py::arg("on_close") = py::none(), py::arg("dock") = "right",
           "Open an HTML panel beside the 3D view (dock: \"left\", \"right\", \"bottom\" or \"float\") and return a UiDockPanel.");

    py::class_<UiProgressHandle>(ui, "ProgressDialog", "Handle to a native progress dialog.")
        .def(py::init(&new_progress_dialog), py::arg("title"), py::arg("message"), py::arg("maximum") = 100,
             py::arg("style") = wxPD_APP_MODAL | wxPD_AUTO_HIDE)
        .def_property_readonly("id", [](const UiProgressHandle& h) { return h.id; })
        .def("pulse", [](const UiProgressHandle& h, const std::string& message) { return progress_op(h.id, "pulse", 0, message).value("continue", false); },
             py::arg("message") = "")
        .def("update",
             [](const UiProgressHandle& h, int value, const std::string& message) {
                 return progress_op(h.id, "update", value, message).value("continue", false);
             },
             py::arg("value"), py::arg("message") = "")
        .def("start_pulse",
             [](const UiProgressHandle& h, int interval_ms, const std::string& message) {
                 progress_op(h.id, "start_pulse", 0, message, interval_ms);
             },
             py::arg("interval_ms") = 100, py::arg("message") = "")
        .def("stop_pulse", [](const UiProgressHandle& h) { progress_op(h.id, "stop_pulse"); })
        .def("close", [](const UiProgressHandle& h) { progress_op(h.id, "close"); })
        .def("is_open", [](const UiProgressHandle& h) { return progress_is_open(h.id); })
        .def("__enter__", [](UiProgressHandle& h) -> UiProgressHandle& { return h; }, py::return_value_policy::reference_internal)
        .def("__exit__", [](const UiProgressHandle& h, py::object, py::object, py::object) {
            progress_op(h.id, "close");
            return false;
        });

    ui.def("create_progress_dialog", &ui_create_progress_dialog, py::arg("title"), py::arg("message"),
           py::arg("maximum") = 100, py::arg("style") = wxPD_APP_MODAL | wxPD_AUTO_HIDE,
           "Create a native progress dialog and return a ProgressDialog handle.");

    py::enum_<GUI::NotificationManager::NotificationLevel>(ui, "NotificationLevel")
        .value("ProgressBarNotificationLevel", GUI::NotificationManager::NotificationLevel::ProgressBarNotificationLevel)
        .value("HintNotificationLevel", GUI::NotificationManager::NotificationLevel::HintNotificationLevel)
        .value("RegularNotificationLevel", GUI::NotificationManager::NotificationLevel::RegularNotificationLevel)
        .value("PrintInfoNotificationLevel", GUI::NotificationManager::NotificationLevel::PrintInfoNotificationLevel)
        .value("PrintInfoShortNotificationLevel", GUI::NotificationManager::NotificationLevel::PrintInfoShortNotificationLevel)
        .value("ImportantNotificationLevel", GUI::NotificationManager::NotificationLevel::ImportantNotificationLevel)
        .value("WarningNotificationLevel", GUI::NotificationManager::NotificationLevel::WarningNotificationLevel)
        .value("SeriousWarningNotificationLevel", GUI::NotificationManager::NotificationLevel::SeriousWarningNotificationLevel)
        .value("ErrorNotificationLevel", GUI::NotificationManager::NotificationLevel::ErrorNotificationLevel)
        .export_values();

    ui.def("push_notification", &plater_notification, py::arg("notification_level"), py::arg("text"),
           py::arg("hyper_text") = "", py::arg("on_click") = py::none(),
           "Push a plater notification. hyper_text is an underlined label; on_click() is called when it is clicked "
           "and may return True to close the notification (a plugin in the sandboxed helper: the notification "
           "always closes, and on_click runs in the helper).");
}

void PluginHostUi::close_windows_for_plugin(const std::string& plugin_key)
{
    if (in_helper()) {
        // The helper's half: drop the callbacks (under the GIL, GilSafeCallable::disable).
        for (ChildEntry& entry : ChildUi::instance().take_for_plugin(plugin_key))
            for (CallablePtr* fn : {&entry.on_message, &entry.on_submit, &entry.on_close, &entry.on_click})
                if (*fn)
                    (*fn)->disable();
        return;
    }
    if (wxTheApp == nullptr)
        return;

    auto teardown = [plugin_key]() {
        for (auto& callback : UiRegistry::instance().take_callbacks_for_plugin(plugin_key))
            callback->disable();

        for (auto* window : UiRegistry::instance().take_for_plugin(plugin_key)) {
            if (auto* dialog = dynamic_cast<PluginHtmlWindow*>(window))
                PluginHtmlWindow::destroy_silently(dialog);
            else if (auto* progress = dynamic_cast<GUI::PluginProgressDialog*>(window))
                GUI::PluginProgressDialog::request_close(progress);
            else if (window != nullptr)
                window->Destroy();
        }
    };

    if (wxIsMainThread())
        teardown();
    else
        GUI::wxGetApp().CallAfter(teardown);
}

} // namespace Slic3r
