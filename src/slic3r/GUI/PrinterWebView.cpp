#include "PrinterWebView.hpp"

#include "I18N.hpp"
#include "slic3r/GUI/PrinterWebView.hpp"
#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/ElegooCanvasUI.hpp"
#include "slic3r/GUI/MultiAceDevicePanel.hpp"
#include "slic3r/Utils/MultiAceSend.hpp"
#include "slic3r/GUI/PrinterRowsBridge.hpp"
#include "slic3r/GUI/SkipObjectsDialog.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/AgentMenu.hpp"
#include "slic3r/GUI/PrintHostDevicesDialog.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/SnapmakerAccount.hpp"
#include "slic3r/GUI/SnapmakerLan.hpp"
#include "slic3r/GUI/U1DeviceTab.hpp"
#include "slic3r/GUI/U1PageBridge.hpp"
#include "slic3r/GUI/U1Printers.hpp"
#include "slic3r/GUI/AgentLaunch.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/RemoteControl.hpp"
#include "slic3r/Utils/ElegooCc2.hpp"
#include "slic3r/Utils/HubHomeLogic.hpp"
#include "slic3r/Utils/PrintersMonitor.hpp"
#include "common_func/common_func.hpp"

#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/toolbar.h>
#include <wx/textdlg.h>
#include <wx/choice.h>
#include <wx/menu.h>
#include <wx/stattext.h>

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AppConfig.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

#include <slic3r/GUI/Widgets/WebView.hpp>
#include <wx/webview.h>
#include <boost/algorithm/string.hpp>
#include "slic3r/GUI/SSWCP.hpp"
#include "slic3r/Utils/WebLoadRetry.hpp"
#include "sentry_wrapper/SentryWrapper.hpp"

namespace pt = boost::property_tree;

namespace Slic3r {
namespace GUI {

static int64_t device_page_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// What the log calls a page: our own pages by their path and route (no host, no token); anybody
// else's page (a print host's web UI, with its address) only by kind.
static std::string device_page_name(const std::string& url)
{
    if (!WebLoadRetry::is_loopback_url(url))
        return url.empty() ? std::string("(blank)") : std::string("a print host page");
    const std::string page = WebLoadRetry::page_of(url);
    const size_t      sep  = page.find("://");
    const size_t      path = sep == std::string::npos ? std::string::npos : page.find('/', sep + 3);
    std::string       name = path == std::string::npos ? page : page.substr(path);
    const size_t      route = url.find("path=");
    if (route != std::string::npos)
        name += "?" + url.substr(route, url.find_first_of("&#", route) - route);
    return name;
}

PrinterWebView::PrinterWebView(wxWindow *parent)
        : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
 {

    wxBoxSizer* topsizer = new wxBoxSizer(wxVERTICAL);

    wxString url      = wxString::FromUTF8(wxGetApp().page_url("/web/flutter_web/index.html?path=2"));
    auto     real_url = wxGetApp().get_international_url(url);
    if (const wxString by_ip = by_ip_page_url(); !by_ip.empty())
        real_url = by_ip;
    // During startup the view is made blank and the Flutter page is held until startup is over
    // (DevicePageLoad.hpp): booted now, its first requests would wait out the GUI thread's
    // post-init work and time out. A view made later (recreate_GUI) loads it straight away.
    // On macOS, WebViewWebKit holds a URL until the script-message handler is installed
    // (SM #857/#865).
    m_load_gate = DevicePageLoad::Gate(wxGetApp().startup_settled());
    const bool load_now = m_load_gate.released();
    m_browser = WebView::CreateWebView(this, load_now ? real_url : wxString());
    if (m_browser == nullptr) {
        wxLogError("Could not init m_browser");
        return;
    }
    const std::string initial_url = real_url.ToUTF8().data();
    if (load_now) {
        m_load_gate.started(initial_url, device_page_now_ms());
    } else {
        m_load_gate.request(initial_url, std::string(), DevicePageLoad::Kind::Show, device_page_now_ms());
        m_held_is_initial = true;
        BOOST_LOG_TRIVIAL(info) << "[DevicePage] holding " << device_page_name(initial_url) << " until startup is over";
    }
    // Opening the tab before startup is over loads it at once.
    Bind(wxEVT_SHOW, [this](wxShowEvent& evt) {
        evt.Skip();
        if (evt.IsShown())
            release_startup_hold("the Device tab was opened");
        if (evt.IsShown())
            read_u1_account(false);
        // The shared device page polls only while it is on screen.
        set_device_page_active(evt.IsShown() && m_view == View::Page);
        // The CANVAS card reads the printer when the tab is opened (at most every 10 s).
        if (evt.IsShown() && m_canvas && m_canvas->has_target())
            m_canvas->refresh(true);
        // The Storage tab reads the printer only while it is on screen.
        if (m_storage) {
            if (evt.IsShown() && m_storage_shown)
                m_storage->activate();
            else if (!evt.IsShown())
                m_storage->deactivate();
        }
        // So does the multiACE tab.
        if (m_multiace) {
            if (evt.IsShown() && m_view == View::MultiAce)
                m_multiace->activate();
            else if (!evt.IsShown())
                m_multiace->deactivate();
        }
    });

    // Panel bind so WebViewWebKit's navigation gate (also on the webview) still sees LOADED/ERROR.
    Bind(wxEVT_WEBVIEW_ERROR, &PrinterWebView::OnError, this, m_browser->GetId());
    Bind(wxEVT_WEBVIEW_LOADED, &PrinterWebView::OnLoaded, this, m_browser->GetId());
    m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PrinterWebView::OnScriptMessage, this, m_browser->GetId());
    m_retry_timer.SetOwner(this);
    Bind(wxEVT_TIMER, &PrinterWebView::OnRetryTimer, this, m_retry_timer.GetId());

    // The bar above the page: the Storage tab's two buttons (the printer's page / its files) and
    // the device picker. Created empty and hidden; Sidebar::update_all_preset_comboboxes fills the
    // picker in for a print-host printer whose model has devices, and sets the Storage tab's printer.
    m_device_bar   = new wxPanel(this, wxID_ANY);
    auto* bar_sizer = new wxBoxSizer(wxHORIZONTAL);
    m_tab_page      = new ::Button(m_device_bar, _L("Printer page"));
    m_tab_page->SetToolTip(_L("The printer's own page"));
    m_tab_page->SetName(_L("Printer page"));
    m_tab_page->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { show_view(View::Page); });
    m_tab_storage = new ::Button(m_device_bar, _L("Storage"));
    m_tab_storage->SetToolTip(_L("The G-code files on the printer"));
    m_tab_storage->SetName(_L("Storage"));
    m_tab_storage->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { show_storage(true); });
    // The multiACE tabs (a U1 multiACE preset only, set_multiace): what multiACE reports, and its preflight page.
    m_tab_multiace = new ::Button(m_device_bar, "multiACE");
    m_tab_multiace->SetToolTip(_L("The multiACE units, slots and heads on the printer, and the file waiting for the preflight"));
    m_tab_multiace->SetName("multiACE");
    m_tab_multiace->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { show_view(View::MultiAce); });
    m_tab_preflight = new ::Button(m_device_bar, _L("multiACE preflight"));
    m_tab_preflight->SetToolTip(_L("multiACE's preflight page: check the filament swaps and start the print"));
    m_tab_preflight->SetName(_L("multiACE preflight"));
    m_tab_preflight->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { show_view(View::Preflight); });
    bar_sizer->Add(m_tab_page, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(4));
    bar_sizer->Add(m_tab_storage, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(4));
    bar_sizer->Add(m_tab_multiace, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(4));
    bar_sizer->Add(m_tab_preflight, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(4));
    m_tab_page->Hide();
    m_tab_storage->Hide();
    m_tab_multiace->Hide();
    m_tab_preflight->Hide();
    // A U1 preset's: the Snapmaker account its printers may come from (set_u1).
    m_account = new ::Button(m_device_bar, _L("Snapmaker account"), "drop_down", 0, 16);
    m_account->SetName("snapmaker_account");
    m_back_ours = new ::Button(m_device_bar, _L("Back to EdgeSlicer's page"));
    m_back_ours->SetName("edgeslicer_page");
    for (::Button* b : { m_account, m_back_ours }) {
        b->SetStyle(ButtonStyle::Regular, ButtonType::Window);
        b->Hide();
        bar_sizer->Add(b, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxTOP | wxBOTTOM, FromDIP(4));
    }
    m_account->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { open_account_menu(); });
    m_back_ours->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { account_entry(U1DeviceTab::Entry::OpenOurs); });
    m_device_label = new wxStaticText(m_device_bar, wxID_ANY, _L("Printer") + ":");
    bar_sizer->Add(m_device_label, 0, wxALIGN_CENTER_VERTICAL | wxLEFT | wxRIGHT, FromDIP(8));
    m_device_choice = new wxChoice(m_device_bar, wxID_ANY);
    bar_sizer->Add(m_device_choice, 0, wxALIGN_CENTER_VERTICAL | wxTOP | wxBOTTOM, FromDIP(4));
    m_open_browser = new ::Button(m_device_bar, _L("Open in browser"));
    m_open_browser->SetName("open_in_browser");
    m_open_browser->SetToolTip(_L("The printer's own web page, if its firmware has one"));
    m_open_browser->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_open_browser->Hide();
    m_open_browser->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        if (!m_browser_address.empty())
            launch_default_browser(from_u8("http://" + m_browser_address));
    });
    bar_sizer->Add(m_open_browser, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(4));
    // Skip objects P3: at the right of the bar, for the Moonraker printer the page shows (set_skip_*).
    bar_sizer->AddStretchSpacer();
    m_skip_objects = new ::Button(m_device_bar, _L("Skip objects"));
    m_skip_objects->SetName("skip_objects");
    m_skip_objects->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    m_skip_objects->Enable(false);
    m_skip_objects->Hide();
    m_skip_objects->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { open_skip_objects(); });
    bar_sizer->Add(m_skip_objects, 0, wxALIGN_CENTER_VERTICAL | wxALL, FromDIP(4));
    m_skip_watch = std::make_unique<SkipObjectsWatch>(
        [this](const std::string&, const SkipObjects::Desk::ButtonState& state) { apply_skip_objects(state); });
    m_skip_timer.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { poll_skip_objects(); }, m_skip_timer.GetId());
    m_device_bar->SetSizer(bar_sizer);
    m_device_bar->Hide();
    m_device_choice->Bind(wxEVT_CHOICE, [this](wxCommandEvent&) {
        if (!m_u1_rows) {
            load_picked_device();
            return;
        }
        SnapmakerLan::set_by_ip_pick(picked_device());
        // The page, Storage, Skip objects and the multiACE tabs follow from there, as for a preset change.
        CallAfter([]() {
            if (Plater* plater = wxGetApp().plater())
                plater->sidebar().update_all_preset_comboboxes(true);
        });
    });

    SetSizer(topsizer);

    topsizer->Add(m_device_bar, 0, wxEXPAND);
    // The CANVAS card, hidden until set_canvas_device() names a Centauri Carbon 1 on Elegoo Link.
    m_canvas = new ElegooCanvasPanel(this);
    topsizer->Add(m_canvas, 0, wxEXPAND);
    topsizer->Add(m_browser, wxSizerFlags().Expand().Proportion(1));

    update_mode();

    //Zoom
    m_zoomFactor = 100;

    //Connect the idle events
    Bind(wxEVT_CLOSE_WINDOW, &PrinterWebView::OnClose, this);

 }

PrinterWebView::~PrinterWebView()
{
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " Start";
    *m_alive = false;
    m_retry_timer.Stop();
    m_skip_timer.Stop();
    SetEvtHandlerEnabled(false);
    SSWCP::on_webview_delete(m_browser);
    U1PageBridge::stop();

    wxGetApp().fltviews().remove_printer_view(this);

    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << " End";
}


void PrinterWebView::load_url(wxString& url, wxString apikey, DevicePageLoad::Kind kind)
{
    if (m_browser == nullptr)
        return;
    const std::string            u = url.ToUTF8().data();
    const DevicePageLoad::Action a = m_load_gate.request(u, apikey.ToUTF8().data(), kind, device_page_now_ms());
    if (a != DevicePageLoad::Action::Load) {
        if (a == DevicePageLoad::Action::Hold)
            m_held_is_initial = false;
        BOOST_LOG_TRIVIAL(info) << "[DevicePage] " << DevicePageLoad::to_string(kind) << " " << device_page_name(u) << ": "
                                << DevicePageLoad::to_string(a);
        return;
    }
    navigate(url, apikey, true, kind);
}

void PrinterWebView::release_startup_hold(const char* why)
{
    if (m_browser == nullptr)
        return;
    DevicePageLoad::Request r;
    if (!m_load_gate.release(r))
        return;
    BOOST_LOG_TRIVIAL(info) << "[DevicePage] " << why << ": loading " << device_page_name(r.url) << ", held since startup";
    navigate(wxString::FromUTF8(r.url), wxString::FromUTF8(r.apikey), !m_held_is_initial, DevicePageLoad::Kind::Show);
    m_held_is_initial = false;
}

void PrinterWebView::navigate(const wxString& url, const wxString& apikey, bool register_view, DevicePageLoad::Kind kind)
{
    m_apikey = apikey;
    // A page asked for on purpose starts with a clean slate: no retry of whatever failed before.
    m_retry_timer.Stop();
    m_retry_url.clear();
    m_retry_page.clear();
    m_retry_count = 0;

    if (register_view) {
        if (url.find("path=2") != std::string::npos) {
            wxGetApp().fltviews().add_printer_view(this, url, apikey);
        } else {
            wxGetApp().fltviews().remove_printer_view(this);
        }
    }

    // The page loads behind the Storage tab when that is the one on screen.
    if (!m_storage_shown)
        m_browser->Show();
    m_browser->LoadURL(url);
    const std::string u = url.ToUTF8().data();
    m_load_gate.started(u, device_page_now_ms());
    BOOST_LOG_TRIVIAL(info) << "[DevicePage] " << DevicePageLoad::to_string(kind) << " " << device_page_name(u) << ": load";

    UpdateState();
}

void PrinterWebView::set_devices(const std::string& model_key, const std::vector<PrintHostDevices::Device>& devices, const std::string& select_id)
{
    if (!m_device_bar || !m_device_choice)
        return;
    const bool same = m_model_key == model_key && m_devices.size() == devices.size() &&
                      std::equal(m_devices.begin(), m_devices.end(), devices.begin(),
                                 [](const PrintHostDevices::Device& a, const PrintHostDevices::Device& b) {
                                     return a.id == b.id && a.alias == b.alias && a.address == b.address;
                                 });
    m_model_key = model_key;
    m_devices   = devices;
    m_u1_rows   = false;
    if (devices.empty()) {
        m_device_choice->Clear();
        update_bar();
        return;
    }
    if (!same) {
        m_bar_state = -1; // the choice is as wide as its longest row
        m_device_choice->Clear();
        for (const PrintHostDevices::Device& d : devices) {
            wxString label = from_u8(d.display_name());
            if (!d.alias.empty() && d.alias != d.address)
                label += "  " + from_u8(d.address);
            m_device_choice->Append(label);
        }
    }
    int sel = 0;
    for (size_t i = 0; i < devices.size(); ++i)
        if (!select_id.empty() && devices[i].id == select_id)
            sel = (int) i;
    m_device_choice->SetSelection(sel);
    update_bar();
}

void PrinterWebView::set_browser_address(const std::string& address)
{
    m_browser_address = address;
    update_bar();
}

static bool u1_preset_selected()
{
    const PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return false;
    const auto* model = bundle->printers.get_edited_preset().config.option<ConfigOptionString>("printer_model");
    return model != nullptr && PrintHostDevices::is_snapmaker_u1_model(model->value);
}

void PrinterWebView::refresh_u1_picker(const std::string& row_id)
{
    if (row_id.compare(0, 3, "sm:") == 0 && u1_preset_selected() && wxGetApp().plater() != nullptr)
        wxGetApp().plater()->sidebar().update_all_preset_comboboxes(true);
}

// ---- a Snapmaker U1's printers and account -------------------------------------------------------------------------

static const char* const U1_PAGE_KEY = "u1_device_page"; // "edge" (also when it is not there) or "snapmaker"

// GUI thread, as all that is kept here. There is one Device tab.
static bool        s_u1_ours_for_now { false }; // a send brought the tab to its printer: our page, until the other is asked for
static std::string s_u1_shown;                  // the printer the tab is on
static bool        s_u1_reading { false };      // the account's printers are being asked for
static std::string s_u1_account_drawn;
static std::weak_ptr<SnapmakerAccount::Account> s_u1_read_of; // the account they were asked of last, and when
static std::chrono::steady_clock::time_point    s_u1_read_at;

struct U1AccountNow { U1DeviceTab::AccountState state; std::string trouble, sign; };
static U1AccountNow u1_account_now()
{
    const std::shared_ptr<SnapmakerAccount::Account> account = SnapmakerAccount::current();
    SnapmakerAccount::Account::List                  list;
    if (account) {
        list = account->list();
        if (account->ended()) {
            list.asked        = true;
            list.trouble.kind = SnapmakerAccount::Trouble::Ended;
        }
    }
    U1AccountNow now;
    now.state   = U1DeviceTab::account_state(account != nullptr, wxGetApp().sm_silent_login_active(), list);
    now.trouble = SnapmakerAccount::words(list.trouble);
    if (now.state == U1DeviceTab::AccountState::Unreachable && s_u1_reading)
        now.state = U1DeviceTab::AccountState::Reading;
    now.sign = std::to_string(int(now.state)) + "|" + now.trouble;
    for (const SnapmakerAccount::CloudPrinter& p : list.printers)
        now.sign += "|" + p.serial + p.name + (p.online ? "1" : "0");
    return now;
}

static bool snapmakers_page()
{
    return !s_u1_ours_for_now && wxGetApp().app_config != nullptr && wxGetApp().app_config->get(U1_PAGE_KEY) == "snapmaker";
}

static U1DeviceTab::Picker u1_picker(U1DeviceTab::AccountState account)
{
    std::vector<U1Printers::Row> rows;
    std::string                  stored;
    try {
        rows = U1Printers::rows();
        U1Printers::add_addresses(rows);
        stored = SnapmakerLan::stored_pick();
    } catch (const std::exception&) {
        BOOST_LOG_TRIVIAL(error) << "[DevicePage] the list of printers could not be read";
    }
    return U1DeviceTab::picker(rows, stored, s_u1_shown, account);
}

wxString PrinterWebView::by_ip_page_url()
{
    if (!u1_preset_selected() || snapmakers_page())
        return wxString();
    const std::string id = u1_picker(u1_account_now().state).id;
    return shared_device_page_url(id.empty() ? std::string(U1DeviceTab::NO_PRINTER) : id);
}

PrinterWebView::U1Shown PrinterWebView::u1_shown()
{
    U1Shown out;
    out.snapmakers = snapmakers_page();
    if (!out.snapmakers) {
        out.id     = u1_picker(u1_account_now().state).id;
        s_u1_shown = out.id;
        U1PageBridge::picked(out.id);
    }
    U1Printers::set_device_pick(out.id);
    return out;
}

void PrinterWebView::set_u1(bool u1)
{
    if (m_account == nullptr)
        return;
    m_account_shown = u1;
    if (!u1) {
        update_bar();
        return;
    }
    const U1AccountNow                    now = u1_account_now();
    std::vector<PrintHostDevices::Device> rows;
    std::string                           on;
    // Snapmaker's page has a list of its own.
    if (!snapmakers_page()) {
        const U1DeviceTab::Picker picker = u1_picker(now.state);
        for (const U1DeviceTab::Choice& c : picker.rows) {
            PrintHostDevices::Device d;
            d.id    = c.id;
            d.alias = c.label;
            rows.push_back(d);
        }
        on = picker.id;
    }
    set_devices("u1", rows, on);
    m_u1_rows = !rows.empty();

    auto* const               user   = wxGetApp().sm_get_userinfo();
    const U1DeviceTab::Button button = U1DeviceTab::account_button(now.state, user ? user->get_user_name() : std::string(), now.trouble);
    const wxString            label  = from_u8(button.label);
    if (m_account->GetLabel() != label) {
        m_account->SetLabel(label);
        m_bar_state = -1;
    }
    m_account->SetToolTip(from_u8(button.tip));
    s_u1_account_drawn = now.sign;
    update_bar();
    if (IsShownOnScreen())
        read_u1_account(false);
}

static void refresh_u1_tab()
{
    if (u1_preset_selected() && wxGetApp().plater() != nullptr)
        wxGetApp().plater()->sidebar().update_all_preset_comboboxes(true);
}

void PrinterWebView::show_u1(const std::string& row_id)
{
    SnapmakerLan::set_by_ip_pick(row_id);
    s_u1_ours_for_now = true;
    wxGetApp().CallAfter([]() { refresh_u1_tab(); });
}

void PrinterWebView::u1_account_changed()
{
    wxGetApp().CallAfter([]() { refresh_u1_tab(); });
}

bool PrinterWebView::u1_account_pending()
{
    using State       = U1DeviceTab::AccountState;
    const State state = u1_account_now().state;
    return state != State::Out && state != State::Ready;
}

// Asks Snapmaker's service for the account's printers: for the tab somebody looks at, and not more often than every few
// minutes unless a person wants it `now`.
void PrinterWebView::read_u1_account(bool now)
{
    if (s_u1_reading || !u1_preset_selected())
        return;
    const std::shared_ptr<SnapmakerAccount::Account> account = SnapmakerAccount::current();
    if (!account)
        return;
    const auto age = std::chrono::steady_clock::now() - s_u1_read_at;
    if (!now && s_u1_read_of.lock() == account && (account->ended() || age < std::chrono::seconds(U1DeviceTab::LIST_KEEPS_S)))
        return;
    s_u1_reading = true;
    s_u1_read_of = account;
    s_u1_read_at = std::chrono::steady_clock::now();
    std::thread([account]() {
        try {
            account->refresh();
        } catch (const std::exception&) {
            BOOST_LOG_TRIVIAL(error) << "[DevicePage] reading the account's printers failed";
        }
        RemoteAccess::post_to_app([]() {
            s_u1_reading = false;
            refresh_u1_tab();
        });
    }).detach();
}

void PrinterWebView::open_account_menu()
{
    using Entry = U1DeviceTab::Entry;
    wxMenu menu;
    for (const Entry entry : U1DeviceTab::account_menu(u1_account_now().state, snapmakers_page())) {
        const wxString text = entry == Entry::LogIn      ? _L("Log in") :
                              entry == Entry::Refresh    ? _L("Refresh") :
                              entry == Entry::OpenTheirs ? _L("Open Snapmaker's page") :
                              entry == Entry::OpenOurs   ? _L("Back to EdgeSlicer's page") :
                                                           _L("Log out");
        const int      id   = menu.Append(wxID_ANY, text)->GetId();
        menu.Bind(wxEVT_MENU, [this, entry](wxCommandEvent&) { CallAfter([this, entry]() { account_entry(entry); }); }, id);
    }
    popup_menu(m_account, &menu, wxPoint(0, m_account->GetSize().GetHeight()));
}

void PrinterWebView::account_entry(U1DeviceTab::Entry entry)
{
    using Entry = U1DeviceTab::Entry;
    switch (entry) {
    case Entry::LogIn:
        if (AgentTestMode::refuse("Snapmaker sign-in"))
            return;
        wxGetApp().sm_request_login(true);
        SnapmakerAccount::forget(); // whatever became of the sign-in before
        break;
    case Entry::LogOut:
        if (AgentTestMode::refuse("Snapmaker sign-out"))
            return;
        wxGetApp().sm_request_user_logout();
        break;
    case Entry::Refresh: read_u1_account(true); break;
    case Entry::OpenTheirs:
    case Entry::OpenOurs:
        s_u1_ours_for_now = false;
        wxGetApp().app_config->set(U1_PAGE_KEY, entry == Entry::OpenTheirs ? "snapmaker" : "edge");
        show_view(View::Page);
        break;
    }
    u1_account_changed();
}

void PrinterWebView::add_u1_by_address()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr || !u1_preset_selected())
        return;
    DynamicPrintConfig& config = bundle->printers.get_edited_preset().config;
    const std::string   model  = config.opt_string("printer_model");
    PrintHostDevicesDialog(wxGetApp().mainframe, &config, model, from_u8(model)).ShowModal();
    u1_account_changed();
}

std::string PrinterWebView::picked_device() const
{
    if (!m_device_choice)
        return {};
    const int sel = m_device_choice->GetSelection();
    if (sel < 0 || sel >= (int) m_devices.size())
        return {};
    return m_devices[sel].id;
}

void PrinterWebView::load_picked_device()
{
    const int sel = m_device_choice ? m_device_choice->GetSelection() : -1;
    if (sel < 0 || sel >= (int) m_devices.size())
        return;
    const PrintHostDevices::Device& d = m_devices[sel];
    PresetBundle*                   bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return;
    const DynamicPrintConfig& cfg = bundle->printers.get_edited_preset().config;
    std::string               url = d.address;
    // print_host_webui is an override for the preset's own address, so it only applies to whichever
    // device carries that address; every other device is reached at its own.
    const std::string webui = cfg.opt_string("print_host_webui");
    if (!webui.empty() &&
        PrintHostDevices::normalize_address(cfg.opt_string("print_host")) == PrintHostDevices::normalize_address(d.address))
        url = webui;
    if (url.empty())
        return;
    if (url.find("http://") != 0 && url.find("https://") != 0)
        url = "http://" + url;
    // Ultra: remember which device the tab is on, so the next Print preselects the same one.
    try {
        if (!m_model_key.empty())
            PrintHostDevices::set_last_used(m_model_key, d.id);
    } catch (...) {}
    wxString wurl   = from_u8(url);
    wxString apikey = from_u8(d.apikey);
    // A printer with no page of its own (the Centauri Carbon 2) gets the shared device page.
    const wxString shared = shared_device_page_url(d, m_canvas_model, "ph:" + d.id);
    if (!shared.empty()) {
        wurl   = shared;
        apikey = wxString();
    }
    load_url(wurl, apikey);
    // The Storage tab, the CANVAS card and Skip objects follow the picker.
    set_storage_device(d, "ph:" + d.id, m_canvas_model);
    set_canvas_device(d, m_canvas_model);
    set_skip_printhost(d);
}

void PrinterWebView::set_canvas_device(const PrintHostDevices::Device& device, const std::string& preset_model)
{
    if (!m_canvas)
        return;
    m_canvas_model          = preset_model;
    const std::string model = device.printer_model.empty() ? preset_model : device.printer_model;
    const bool        was   = m_canvas->IsShown();
    // A Centauri Carbon 2's CANVAS is on its shared device page: no second card above it.
    const bool        own_page = device.host_type == "elegoolink" && !ElegooCc2::is_cc2_model(model);
    const bool        shown = m_canvas->set_target(own_page ? device.address : std::string(), model, device.apikey);
    if (was != shown)
        Layout();
}

void PrinterWebView::set_storage_device(const PrintHostDevices::Device& device, const std::string& key, const std::string& preset_model)
{
    const std::string model = device.printer_model.empty() ? preset_model : device.printer_model;
    // An Elegoo CC1 starts a stored file with the Elegoo send dialog's remembered choices
    // (ElegooPrintHostSendDialog's "recent" keys; the plate side falls back to the project's bed).
    std::map<std::string, std::string> start_options;
    if (device.host_type == "elegoolink") {
        if (const AppConfig* cfg = wxGetApp().app_config) {
            start_options["timeLapse"]         = cfg->get("recent", "elegoolink_timelapse");
            start_options["heatedBedLeveling"] = cfg->get("recent", "elegoolink_heated_bed_leveling");
            std::string bed                    = cfg->get("recent", "elegoolink_bed_type");
            start_options["bedType"]           = bed.empty() ? cfg->get("curr_bed_type") : bed;
        }
    }
    const PrinterStorage::Target t = PrinterStorage::target_for_host(device.host_type, device.address, device.apikey,
                                                                     device.display_name(), key, model, start_options);
    set_storage_source(t.kind == PrinterStorage::Target::Kind::None ? PrinterStoragePanel::Source() :
                                                                     PrinterStoragePanel::fixed_source(t));
}

void PrinterWebView::set_storage_source(PrinterStoragePanel::Source source)
{
    const bool has       = (bool) source;
    m_storage_has_source = has;
    if (has && !m_storage) {
        m_storage = new PrinterStoragePanel(this);
        m_storage->Hide();
        GetSizer()->Add(m_storage, wxSizerFlags().Expand().Proportion(1));
    }
    if (m_storage)
        m_storage->set_source(has ? std::move(source) : PrinterStoragePanel::Source());
    if (!has && m_storage_shown)
        show_storage(false);
    else
        update_bar();
}

void PrinterWebView::show_storage(bool show) { show_view(show ? View::Storage : View::Page); }

void PrinterWebView::show_view(View view)
{
    if (view == View::Storage && (!m_storage || !m_storage_has_source))
        view = View::Page;
    if ((view == View::MultiAce || view == View::Preflight) && (!m_multiace || !m_multiace_enabled))
        view = View::Page;
    m_view          = view;
    m_storage_shown = view == View::Storage;
    if (m_storage) {
        m_storage->Show(m_storage_shown);
        if (m_storage_shown && IsShownOnScreen())
            m_storage->activate();
        else if (!m_storage_shown)
            m_storage->deactivate();
    }
    if (m_multiace) {
        m_multiace->Show(view == View::MultiAce);
        if (view == View::MultiAce && IsShownOnScreen())
            m_multiace->activate();
        else if (view != View::MultiAce)
            m_multiace->deactivate();
    }
    if (m_preflight)
        m_preflight->Show(view == View::Preflight);
    if (m_browser)
        m_browser->Show(view == View::Page);
    set_device_page_active(view == View::Page && IsShownOnScreen());
    update_bar();
    Layout();
    if (m_storage_shown && m_storage)
        m_storage->SetFocus();
}

void PrinterWebView::ensure_multiace_panels()
{
    if (m_multiace)
        return;
    m_multiace = new MultiAceDevicePanel(this, [this](const std::string& origin) {
        open_multiace_preflight(MultiAce::preflight_page_url(origin), false);
    });
    m_multiace->Hide();
    GetSizer()->Add(m_multiace, wxSizerFlags().Expand().Proportion(1));
    m_preflight = new MultiAcePreflightPanel(this);
    m_preflight->Hide();
    GetSizer()->Add(m_preflight, wxSizerFlags().Expand().Proportion(1));
}

void PrinterWebView::set_multiace(bool enabled, const std::vector<std::string>& addresses)
{
    if (!enabled && !m_multiace)
        return;
    if (enabled)
        ensure_multiace_panels();
    m_multiace_enabled = enabled;
    // The preset comboboxes call in here often: hand the panel its addresses only when they changed.
    if (enabled && addresses != m_multiace_addresses) {
        m_multiace_addresses = addresses;
        m_multiace->set_addresses(addresses);
    }
    if (!enabled && (m_view == View::MultiAce || m_view == View::Preflight))
        show_view(View::Page);
    else
        update_bar();
}

void PrinterWebView::open_multiace_preflight(const std::string& page_url, bool reload)
{
    if (page_url.empty())
        return;
    ensure_multiace_panels();
    m_multiace_enabled = true;
    if (reload || !m_preflight->opened() || m_preflight->url() != page_url)
        m_preflight->open(page_url);
    show_view(View::Preflight);
}

void PrinterWebView::update_bar()
{
    if (!m_device_bar)
        return;
    const bool has_devices = !m_devices.empty();
    const bool storage_tab = m_storage != nullptr && m_storage_has_source;
    const bool multiace_tabs = m_multiace != nullptr && m_multiace_enabled;
    // The preset comboboxes call in here often: lay out only when something changed.
    const bool skip_btn      = m_skip_objects != nullptr && m_skip_mode != SkipMode::None;
    const bool browser_btn   = m_open_browser != nullptr && !m_browser_address.empty();
    const bool back_btn      = m_account_shown && snapmakers_page();
    const int state = (has_devices ? 1 : 0) | (storage_tab ? 2 : 0) | (multiace_tabs ? 4 : 0) | (skip_btn ? 8 : 0) | (int(m_view) << 4) |
                      (browser_btn ? 256 : 0) | (m_account_shown ? 512 : 0) | (back_btn ? 1024 : 0);
    if (state == m_bar_state)
        return;
    m_bar_state = state;
    m_device_label->Show(has_devices);
    m_device_choice->Show(has_devices);
    m_tab_page->Show(storage_tab || multiace_tabs);
    m_tab_storage->Show(storage_tab);
    m_tab_multiace->Show(multiace_tabs);
    m_tab_preflight->Show(multiace_tabs);
    // The tab on screen is the highlighted one.
    auto style = [this](View v) { return m_view == v ? ButtonStyle::Confirm : ButtonStyle::Regular; };
    m_tab_page->SetStyle(style(View::Page), ButtonType::Window);
    m_tab_storage->SetStyle(style(View::Storage), ButtonType::Window);
    m_tab_multiace->SetStyle(style(View::MultiAce), ButtonType::Window);
    m_tab_preflight->SetStyle(style(View::Preflight), ButtonType::Window);
    if (m_skip_objects != nullptr)
        m_skip_objects->Show(skip_btn);
    if (m_open_browser != nullptr)
        m_open_browser->Show(browser_btn);
    m_account->Show(m_account_shown);
    m_back_ours->Show(back_btn);
    m_device_bar->Show(has_devices || storage_tab || multiace_tabs || skip_btn || browser_btn || m_account_shown);
    m_device_bar->Layout();
    Layout();
}

void PrinterWebView::sys_color_changed()
{
    if (m_canvas)
        m_canvas->sys_color_changed();
    if (m_tab_page) {
        m_tab_page->Rescale();
        m_tab_storage->Rescale();
        m_tab_multiace->Rescale();
        m_tab_preflight->Rescale();
        if (m_skip_objects)
            m_skip_objects->Rescale();
        if (m_open_browser)
            m_open_browser->Rescale();
        m_account->Rescale();
        m_back_ours->Rescale();
        m_bar_state = -1;
        update_bar();
    }
    if (m_storage)
        m_storage->sys_color_changed();
    if (m_multiace)
        m_multiace->sys_color_changed();
    if (m_preflight)
        m_preflight->sys_color_changed();
    // The shared device page switches in place (window.__edgeTheme also updates its ?theme=).
    if (m_browser != nullptr && !PrintersMonitor::device_page_id(m_browser->GetCurrentURL().ToUTF8().data()).empty())
        WebView::RunScript(m_browser, wxString::FromUTF8(HubHome::theme_script(wxGetApp().dark_mode())));
}

void PrinterWebView::msw_rescale()
{
    if (m_canvas)
        m_canvas->msw_rescale();
    if (m_tab_page) {
        m_tab_page->Rescale();
        m_tab_storage->Rescale();
        m_tab_multiace->Rescale();
        m_tab_preflight->Rescale();
        if (m_skip_objects) {
            m_skip_objects->SetStyle(ButtonStyle::Regular, ButtonType::Window);
            m_skip_objects->Rescale();
        }
        if (m_open_browser) {
            m_open_browser->SetStyle(ButtonStyle::Regular, ButtonType::Window);
            m_open_browser->Rescale();
        }
        for (::Button* b : { m_account, m_back_ours }) {
            b->SetStyle(ButtonStyle::Regular, ButtonType::Window);
            b->Rescale();
        }
        m_bar_state = -1;
        update_bar();
    }
    if (m_storage)
        m_storage->msw_rescale();
    if (m_multiace)
        m_multiace->msw_rescale();
    if (m_preflight)
        m_preflight->msw_rescale();
}

void PrinterWebView::reload()
{
    m_browser->Reload();
    m_load_gate.started(m_browser->GetCurrentURL().ToUTF8().data(), device_page_now_ms());
}

bool PrinterWebView::isSnapmakerPage()
{
    if (m_browser == nullptr)
        return false;
    auto url = m_browser->GetCurrentURL();
    return (url.find("flutter_web") != std::string::npos);
}

void PrinterWebView::sendMessage(const std::string& msg) {
    WebView::RunScript(m_browser, msg);
}

void PrinterWebView::update_mode()
{
    // m_browser->EnableAccessToDevTools(wxGetApp().app_config->get_bool("developer_mode"));
    m_browser->EnableAccessToDevTools(true);
}

/**
 * Method that retrieves the current state from the web control and updates the
 * GUI the reflect this current state.
 */
void PrinterWebView::UpdateState() {
  // SetTitle(m_browser->GetCurrentTitle());

}

void PrinterWebView::OnClose(wxCloseEvent& evt)
{
    this->Hide();
}

void PrinterWebView::SendAPIKey()
{
    if (m_apikey.IsEmpty())
        return;

    // Re-inject on every document load (e.g. context-menu Reload). Idempotent
    // JS-level marker avoids stacking fetch/XHR wrappers if LOADED fires more than once.
    wxString script = wxString::Format(R"(
    (function() {
        if (window.__sm_apikey_hooked) return;
        window.__sm_apikey_hooked = true;
        var apiKey = '%s';
        // Override fetch to inject X-API-Key header
        if (window.fetch) {
            var originalFetch = window.fetch;
            window.fetch = function(input, init) {
                init = init || {};
                init.headers = init.headers || {};
                if (!init.headers['X-API-Key']) {
                    init.headers['X-API-Key'] = apiKey;
                }
                return originalFetch(input, init);
            };
        }
        // Override XMLHttpRequest to inject X-API-Key header.
        // Preserves prototype chain and static constants for compatibility
        // with libraries that check instanceof or readyState constants.
        var OrigXHR = window.XMLHttpRequest;
        var newXHR = function() {
            var xhr = new OrigXHR();
            var origOpen = xhr.open;
            var headersSet = false;
            xhr.open = function(method, url) {
                origOpen.apply(xhr, arguments);
                if (!headersSet) {
                    xhr.setRequestHeader('X-API-Key', apiKey);
                    headersSet = true;
                }
            };
            return xhr;
        };
        newXHR.prototype = OrigXHR.prototype;
        newXHR.DONE = OrigXHR.DONE;
        newXHR.UNSENT = OrigXHR.UNSENT;
        newXHR.OPENED = OrigXHR.OPENED;
        newXHR.HEADERS_RECEIVED = OrigXHR.HEADERS_RECEIVED;
        newXHR.LOADING = OrigXHR.LOADING;
        window.XMLHttpRequest = newXHR;
    })();
)",
                                       m_apikey);

    // Inject immediately into the current page on all platforms.
    WebView::RunScript(m_browser, script);

#ifndef __WXMAC__
    // On Windows/Linux: also install a persistent user script so the
    // API key is injected at document start on future navigations.
    // AddUserScript works correctly on these platforms (Edge WebView2, WebKitGTK).
    // Do NOT call Reload() — the current page is already handled by RunScript above.
    m_browser->RemoveAllUserScripts();
    m_browser->AddUserScript(script);
#endif
}

void PrinterWebView::OnError(wxWebViewEvent &evt)
{
    evt.Skip();
    auto e = "unknown error";
    WebLoadRetry::Failure failure = WebLoadRetry::Failure::Other;
    switch (evt.GetInt()) {
      case wxWEBVIEW_NAV_ERR_CONNECTION:
        e = "wxWEBVIEW_NAV_ERR_CONNECTION";
        failure = WebLoadRetry::Failure::Connection;
        break;
      case wxWEBVIEW_NAV_ERR_CERTIFICATE:
        e = "wxWEBVIEW_NAV_ERR_CERTIFICATE";
        break;
      case wxWEBVIEW_NAV_ERR_AUTH:
        e = "wxWEBVIEW_NAV_ERR_AUTH";
        break;
      case wxWEBVIEW_NAV_ERR_SECURITY:
        e = "wxWEBVIEW_NAV_ERR_SECURITY";
        break;
      case wxWEBVIEW_NAV_ERR_NOT_FOUND:
        e = "wxWEBVIEW_NAV_ERR_NOT_FOUND";
        break;
      case wxWEBVIEW_NAV_ERR_REQUEST:
        e = "wxWEBVIEW_NAV_ERR_REQUEST";
        break;
      case wxWEBVIEW_NAV_ERR_USER_CANCELLED:
        e = "wxWEBVIEW_NAV_ERR_USER_CANCELLED";
        failure = WebLoadRetry::Failure::Cancelled;
        break;
      case wxWEBVIEW_NAV_ERR_OTHER:
        e = "wxWEBVIEW_NAV_ERR_OTHER";
        break;
      }
    const std::string url  = evt.GetURL().ToUTF8().data();
    const std::string page = WebLoadRetry::page_of(url);
    // Another load has replaced this one since: nothing anybody is looking at failed.
    const std::string current = m_browser ? std::string(m_browser->GetCurrentURL().ToUTF8().data()) : std::string();
    if (page != m_retry_page) {
        m_retry_page  = page;
        m_retry_count = 0;
    }
    WebLoadRetry::Facts facts;
    facts.failure        = failure;
    facts.loopback       = WebLoadRetry::is_loopback_url(url);
    facts.superseded     = !current.empty() && WebLoadRetry::page_of(current) != page;
    facts.retries_so_far = m_retry_count;
    const WebLoadRetry::Decision d = WebLoadRetry::decide(facts);
    // A cancelled load was replaced by another one, which is the load that counts.
    if (failure != WebLoadRetry::Failure::Cancelled)
        m_load_gate.finished(url, false);
    // Never fatal: a page that does not load is not the application failing.
    const auto what = boost::format(":PrinterWebView error loading page %1% %2% %3% %4%") % evt.GetURL() % evt.GetTarget() % e % evt.GetString();
    if (d.retry) {
        BOOST_LOG_TRIVIAL(warning) << __FUNCTION__ << what << "; retrying in " << d.delay_ms << " ms (" << (m_retry_count + 1) << "/"
                                   << WebLoadRetry::MAX_RETRIES << ")";
        ++m_retry_count;
        m_retry_url = url;
        m_retry_timer.StartOnce(d.delay_ms);
    } else if (d.log == WebLoadRetry::Log::Info) {
        BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << what << (facts.superseded ? " (replaced by another page)" : "");
    } else {
        BOOST_LOG_TRIVIAL(error) << __FUNCTION__ << what << (m_retry_count > 0 ? " (gave up after retrying)" : "");
    }
}

void PrinterWebView::OnRetryTimer(wxTimerEvent&)
{
    if (m_browser == nullptr || m_retry_url.empty())
        return;
    // Only if the view is still on that page; a page chosen since wins.
    const std::string current = m_browser->GetCurrentURL().ToUTF8().data();
    if (!current.empty() && WebLoadRetry::page_of(current) != m_retry_page)
        return;
    BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": loading " << WebLoadRetry::page_of(m_retry_url) << " again";
    m_browser->LoadURL(wxString::FromUTF8(m_retry_url));
    m_load_gate.started(m_retry_url, device_page_now_ms());
}

void PrinterWebView::OnLoaded(wxWebViewEvent &evt)
{
    evt.Skip();
    // The web view's initial empty document (about:blank on WebKit) is not the requested page.
    if (evt.GetURL().IsEmpty() || evt.GetURL() == "about:blank")
        return;
    if (evt.GetURL() != m_browser->GetCurrentURL())
        return;
    m_load_gate.finished(evt.GetURL().ToUTF8().data(), true);
    if (WebLoadRetry::page_of(evt.GetURL().ToUTF8().data()) == m_retry_page) {
        if (m_retry_count > 0)
            BOOST_LOG_TRIVIAL(info) << __FUNCTION__ << ": " << m_retry_page << " loaded after " << m_retry_count << " retr" << (m_retry_count == 1 ? "y" : "ies");
        m_retry_count = 0;
    }
    SendAPIKey();
}

wxString PrinterWebView::shared_device_page_url(const PrintHostDevices::Device& device, const std::string& preset_model,
                                               const std::string& row_id)
{
    if (!ElegooCc2::wants_shared_device_page(device.host_type, device.address, device.printer_model, preset_model))
        return wxString();
    return shared_device_page_url(row_id);
}

wxString PrinterWebView::shared_device_page_url(const std::string& row_id)
{
    const std::string path = PrintersMonitor::device_page_path(row_id, wxGetApp().dark_mode());
    return path.empty() ? wxString() : wxString::FromUTF8(wxGetApp().page_url(path));
}

// ---- Skip objects P3 ----------------------------------------------------------------------------------------------

void PrinterWebView::set_skip_printhost(const PrintHostDevices::Device& picked)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr) {
        set_skip_none();
        return;
    }
    const DynamicPrintConfig&       cfg    = bundle->printers.get_edited_preset().config;
    const PrintHostDevices::Device  preset = PrintHostDevices::from_config(cfg);
    const bool                      has    = !picked.address.empty();
    const PrintHostDevices::Device& d      = has ? picked : preset;
    // Only a host type that may be a Klipper printer: Octo/Klipper is the fork's key for both.
    if (d.address.empty() || !PrintHostDevices::speaks_moonraker(d.host_type)) {
        set_skip_none();
        return;
    }
    const std::string target = SkipObjects::Desk::printhost_target(PrintHostDevices::normalize_address(cfg.opt_string("print_host")),
                                                                   has ? picked.id : std::string(),
                                                                   has ? PrintHostDevices::normalize_address(picked.address) : std::string());
    set_skip_mode(SkipMode::PrintHost, target, from_u8(d.display_name()));
}

void PrinterWebView::set_skip_snapmaker() { set_skip_mode(SkipMode::Snapmaker, std::string(), _L("Snapmaker U1")); }

void PrinterWebView::set_skip_lan(const std::string& row_id, const std::string& name)
{
    set_skip_mode(SkipMode::PrintHost, row_id, from_u8(name));
}

void PrinterWebView::set_skip_none() { set_skip_mode(SkipMode::None, std::string(), wxString()); }

void PrinterWebView::set_skip_mode(SkipMode mode, const std::string& host_target, const wxString& name)
{
    if (m_skip_objects == nullptr)
        return;
    const bool changed = mode != m_skip_mode || host_target != m_skip_host_target;
    m_skip_mode        = mode;
    m_skip_host_target = host_target;
    m_skip_name        = name;
    if (!changed)
        return;
    m_skip_target.clear();
    m_skip_watch->clear();
    // Until the row is read: disabled, saying so.
    m_skip_objects->Enable(false);
    m_skip_objects->SetToolTip(_L("Checking whether objects can be skipped..."));
    update_bar();
    if (mode == SkipMode::None) {
        m_skip_timer.Stop();
        return;
    }
    if (!m_skip_timer.IsRunning())
        m_skip_timer.Start(3000);
    poll_skip_objects();
}

void PrinterWebView::poll_skip_objects()
{
    if (m_skip_mode == SkipMode::None || m_skip_objects == nullptr) {
        m_skip_timer.Stop();
        return;
    }
    // Only while somebody can see the button: a Moonraker printer is read over HTTP each time.
    if (!IsShownOnScreen())
        return;
    if (m_skip_mode == SkipMode::PrintHost) {
        m_skip_watch->poll_printer(m_skip_host_target);
        return;
    }
    // The U1 page: the Device tab's connect when the PC reaches it on the LAN, else the LAN list's
    // twin of the printer the Device tab connected (looked up on the worker: the list is a file).
    std::shared_ptr<PrintHost> host;
    wxGetApp().get_connect_host(host);
    const bool  on_lan = host && !SnapmakerLan::is_cloud_host(host->get_host());
    std::string sn;
    if (!on_lan && wxGetApp().app_config)
        for (const DeviceInfo& d : wxGetApp().app_config->get_devices())
            if (d.connected && !d.sn.empty()) {
                sn = d.sn;
                break;
            }
    m_skip_watch->poll(on_lan ? std::string("u1:lan") : "u1:" + sn, [on_lan, sn]() {
        std::string lan_id;
        SnapmakerLan::Device found;
        if (!on_lan && !sn.empty() && SnapmakerLan::find(sn, found))
            lan_id = "sm:" + sn;
        const std::string target = SkipObjects::Desk::snapmaker_target(on_lan, lan_id);
        return std::make_pair(target, RemoteControl::skip_row(target));
    });
}

void PrinterWebView::apply_skip_objects(const SkipObjects::Desk::ButtonState& state)
{
    if (m_skip_objects == nullptr || m_skip_mode == SkipMode::None)
        return;
    m_skip_target = state.target;
    m_skip_objects->Enable(state.enable);
    if (state.enable)
        m_skip_objects->SetToolTip(state.skipped > 0 ? format_wxstr(_L("Pick objects of this print to skip (%1% of %2% skipped)."),
                                                                    state.skipped, state.total) :
                                                       _L("Pick objects of this print to skip."));
    else
        m_skip_objects->SetToolTip(skip_objects_text(state.message));
}

void PrinterWebView::open_skip_objects()
{
    if (m_skip_target.empty())
        return;
    SkipObjectsDialog dlg(wxGetApp().mainframe, m_skip_target, m_skip_name);
    dlg.ShowModal();
    // A skip may have gone out: read the row again now.
    m_skip_watch->invalidate();
    poll_skip_objects();
}

void PrinterWebView::set_device_page_active(bool active)
{
    if (m_browser == nullptr || PrintersMonitor::device_page_id(m_browser->GetCurrentURL().ToUTF8().data()).empty())
        return;
    WebView::RunScript(m_browser, wxString::Format("if (window.__printersActive) window.__printersActive(%s);", active ? "true" : "false"));
}

void PrinterWebView::OnScriptMessage(wxWebViewEvent& evt) {
    // BOOST_LOG_TRIVIAL(trace) << __FUNCTION__ << ": " << evt.GetString().ToUTF8().data();
    const std::string raw = evt.GetString().ToUTF8().data();
    if (raw.compare(0, 9, "printers_") == 0) {
        // The shared device page (device.html) - only our own page, and only for the printer it is
        // about: it reads the rows, and pauses / resumes / stops that one printer (PrinterRowsBridge,
        // the Printers tab's own answers).
        const std::string url = m_browser ? std::string(m_browser->GetCurrentURL().ToUTF8().data()) : std::string();
        const std::string id  = PrintersMonitor::device_page_id(url);
        if (id.empty() || !wxGetApp().is_own_page_url(url)) {
            BOOST_LOG_TRIVIAL(warning) << "PrinterWebView: ignored a printers_ message from a page that is not the device page";
            return;
        }
        const PrintersMonitor::Message m = PrintersMonitor::parse_message(raw);
        if (m.kind == PrintersMonitor::Message::Kind::Control && m.id != id) {
            BOOST_LOG_TRIVIAL(warning) << "PrinterWebView: the device page asked to control another printer; refused";
            return;
        }
        wxWebView* browser = m_browser;
        PrinterRowsBridge::Reply reply = [browser](const std::string& fn, const nlohmann::json& arg) {
            const std::string js = PrintersMonitor::script_call(fn, arg);
            if (browser != nullptr && !js.empty())
                WebView::RunScript(browser, wxString::FromUTF8(js));
        };
        if (!PrinterRowsBridge::handle(m, m_alive, m_rows_reading, reply))
            BOOST_LOG_TRIVIAL(warning) << "PrinterWebView: refused message \"" << raw.substr(0, 80) << "\"";
        return;
    }

    if (raw.compare(0, 8, "u1_call:") == 0) {
        // The U1 page (u1.html): our own page only, and only about the printer its address names.
        const auto shown = [this]() {
            const std::string url = m_browser ? std::string(m_browser->GetCurrentURL().ToUTF8().data()) : std::string();
            return wxGetApp().is_own_page_url(url) ? PrintersMonitor::device_page_id(url) : std::string();
        };
        const std::string  id = shown();
        U1PageBridge::View view;
        view.reply = [this, shown, id](const nlohmann::json& answer) {
            const std::string js = shown() == id ? PrintersMonitor::script_call("__u1Answer", answer) : std::string();
            if (!js.empty())
                WebView::RunScript(m_browser, wxString::FromUTF8(js));
        };
        view.is_shown = [this]() { return m_view == View::Page && IsShownOnScreen(); };
        // The Storage tab follows the picker, which may be on another printer than a page opened from the Printers tab.
        view.has_storage  = [this, id]() { return m_storage_has_source && u1_preset_selected() && U1Printers::device_pick() == id; };
        view.show_storage = [this, view]() {
            if (view.has_storage())
                show_storage(true);
        };
        view.start = [id]() {
            const U1AccountNow now = u1_account_now();
            return U1DeviceTab::start_page(id, now.state, now.trouble);
        };
        view.account = [this](const std::string& what) {
            using Entry = U1DeviceTab::Entry;
            CallAfter([this, what]() { // a window of its own may follow, and the page is waiting for its answer
                if (what == "add")
                    add_u1_by_address();
                else if (what == "login" || what == "again" || what == "theirs")
                    account_entry(what == "login" ? Entry::LogIn : what == "again" ? Entry::Refresh : Entry::OpenTheirs);
            });
        };
        view.answered = [this]() {
            if (m_account_shown && u1_account_now().sign != s_u1_account_drawn)
                u1_account_changed();
        };
        if (id.empty() || !U1PageBridge::handle(raw, id, m_alive, view))
            BOOST_LOG_TRIVIAL(warning) << "PrinterWebView: refused a u1_call message";
        return;
    }

    // if (wxGetApp().get_mode() == comDevelop)
    //     wxLogMessage("Script message received; value = %s, handler = %s", evt.GetString(), evt.GetMessageHandler());

    // test
    SSWCP::handle_web_message(evt.GetString().ToUTF8().data(), m_browser);
}


} // GUI
} // Slic3r
