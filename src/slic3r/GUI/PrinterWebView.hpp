#ifndef slic3r_PrinterWebView_hpp_
#define slic3r_PrinterWebView_hpp_


#include "wx/artprov.h"
#include "wx/cmdline.h"
#include "wx/notifmsg.h"
#include "wx/settings.h"
#include <wx/webview.h>
#include <wx/string.h>

#if wxUSE_WEBVIEW_EDGE
#include "wx/msw/webview_edge.h"
#endif

#include "wx/webviewarchivehandler.h"
#include "wx/webviewfshandler.h"
#include "wx/numdlg.h"
#include "wx/infobar.h"
#include "wx/filesys.h"
#include "wx/fs_arc.h"
#include "wx/fs_mem.h"
#include "wx/stdpaths.h"
#include <wx/panel.h>
#include <wx/tbarbase.h>
#include "wx/textctrl.h"
#include <wx/timer.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "../Utils/PrintHostDevices.hpp"
#include "../Utils/DevicePageLoad.hpp"
#include "PrinterStoragePanel.hpp"
#include "SkipObjectsDesk.hpp"

class wxChoice;
class wxStaticText;
class Button;


namespace Slic3r {
namespace GUI {

namespace U1DeviceTab { enum class Entry; }
class ElegooCanvasPanel;
class SkipObjectsWatch;
class MultiAceDevicePanel;
class MultiAcePreflightPanel;


class PrinterWebView : public wxPanel{
public:
    PrinterWebView(wxWindow *parent);
    virtual ~PrinterWebView();

    // Navigates the view. A Reload loads the page even when the view shows it already (only a
    // second request while that very URL is loading is dropped); a Show leaves our own page alone
    // when the view already shows it. Before startup is over every request is held and the last one
    // is loaded by release_startup_hold() (DevicePageLoad.hpp).
    void load_url(wxString& url, wxString apikey = "", DevicePageLoad::Kind kind = DevicePageLoad::Kind::Reload);
    // Startup is over, or the tab is being opened: load whatever was asked for meanwhile. `why`
    // goes to the log.
    void release_startup_hold(const char* why);
    void UpdateState();
    void OnClose(wxCloseEvent& evt);
    void OnError(wxWebViewEvent& evt);
    void OnLoaded(wxWebViewEvent& evt);
    void OnScriptMessage(wxWebViewEvent& evt);
    void reload();
    void update_mode();
    bool isSnapmakerPage();
    void sendMessage(const std::string& msg);
    wxWebView* get_browser() const { return m_browser; }

    // The printers of this model, by address. With more than nothing in the list the tab grows a
    // picker above the page and shows whichever device is chosen there, rather than always the one
    // address the preset happens to hold. An empty list hides the picker again (a Bambu or
    // Snapmaker printer, or a model with no devices), which is what the tab did before.
    void set_devices(const std::string& model_key, const std::vector<PrintHostDevices::Device>& devices, const std::string& select_id);
    // The device the picker is on, "" when there is none.
    std::string picked_device() const;

    // What the Device tab of a Snapmaker U1 preset is on (U1DeviceTab.hpp). GUI thread, as all about it.
    struct U1Shown
    {
        bool        snapmakers { false }; // Snapmaker's page, with its own connection
        std::string id;                   // else the printer, "sm:<serial>"; "" = none yet
    };
    // Looks again, and tells everything that follows the pick (U1Printers::device_pick).
    static U1Shown u1_shown();
    // The picker with one row per U1, and the account button beside it, for a U1 preset; `u1` false hides the button. A
    // choice is stored as the pick (SnapmakerLan::set_by_ip_pick) and the printer presets' row is brought up to date,
    // which loads that printer's page.
    void set_u1(bool u1);
    // Brings the Device tab to this printer, on EdgeSlicer's own page, without changing which page a person chose.
    static void show_u1(const std::string& row_id);
    // Somebody signed in to the Snapmaker account or out of it.
    static void u1_account_changed();
    // The account's printers are not known yet, or not any more.
    static bool u1_account_pending();
    // The "Open in browser" button beside the picker: the printer's own web page. Empty hides it.
    void set_browser_address(const std::string& address);
    // EdgeSlicer's page for the U1 the Device tab is on, for a U1 printer preset. Empty: Snapmaker's page is the one to show.
    static wxString by_ip_page_url();
    // A Snapmaker's row ("sm:<serial>") was renamed or removed elsewhere: brings the picker up to date for a U1
    // printer preset. Does nothing for another row or preset. GUI thread.
    static void refresh_u1_picker(const std::string& row_id);

    // The Storage tab (PrinterStoragePanel) beside the printer's page: the files on the printer the
    // page is for. A print host device (`key` "host" for the preset's own address, "ph:<id>" for a
    // device of the model's list) gets one when it has an address; whether that printer speaks a
    // file API the tab knows is the tab's business (it says so when it does not). An empty source
    // hides the tab and goes back to the page.
    // `preset_model` stands in for a device that does not name its printer_model (an Elegoo
    // Centauri Carbon 1's files are read over SDCP, other models' are not).
    void set_storage_device(const PrintHostDevices::Device& device, const std::string& key, const std::string& preset_model = std::string());
    void set_storage_source(PrinterStoragePanel::Source source);

    // The read-only CANVAS card above the page (ElegooCanvasUI.hpp): shown for a Centauri Carbon 1
    // on Elegoo Link, hidden for everything else. `preset_model` is the printer preset's
    // printer_model, for a device saved without one.
    void set_canvas_device(const PrintHostDevices::Device& device, const std::string& preset_model);

    // The shared, vendor-neutral device page (resources/web/orca/device.html, owner D6 2026-10-26)
    // for a printer that has no device page of its own, as a full URL of our page server; empty for
    // every other printer, which keeps its own web page. `row_id` is the printer's /api/printers id
    // ("ph:<device id>", or "host" for the preset's own address). Today: the Elegoo Centauri Carbon 2.
    static wxString shared_device_page_url(const PrintHostDevices::Device& device, const std::string& preset_model,
                                           const std::string& row_id);
    // The same page for any row id (the Printers tab's "Open Device page").
    static wxString shared_device_page_url(const std::string& row_id);

    // The multiACE and multiACE preflight tabs (MultiAceDevicePanel.hpp) for a U1 multiACE printer preset
    // (has_virtual_tools); `enabled` false hides them. `addresses`: where multiACE may be, best first
    // (MultiAce::address_candidates).
    void set_multiace(bool enabled, const std::vector<std::string>& addresses);
    // Shows multiACE's preflight page (MultiAce::preflight_page_url) in its tab and switches to that tab. `reload`
    // false leaves a page that already shows that URL as it is (opening it again would take the next waiting file out
    // of multiACE's inbox and lose a preflight in progress).
    void open_multiace_preflight(const std::string& page_url, bool reload);

    // Skip objects P3 (SkipObjectsDialog.hpp): the "Skip objects" button at the right of the bar above
    // the page, for the Moonraker printer the page shows. It is there whenever the page is such a
    // printer's, enabled when the phone's row for it says available, else disabled with the row's
    // message as its tooltip (not printing, labels off, no [exclude_object], offline...).
    //   set_skip_printhost: a print-host page - the picked device, or the preset's own print host when
    //     `picked` has no address; only a host type that may be Klipper (PrintHostDevices::speaks_moonraker)
    //     gets the button. The preset's own address is "host", another device its read-only "ph:<id>".
    //   set_skip_snapmaker: the Snapmaker U1 page (the Device tab's connect, or its LAN twin sm:<sn>).
    //   set_skip_lan: a Snapmaker on the LAN by its own row id, "sm:<serial>".
    //   set_skip_none: any other page.
    void set_skip_printhost(const PrintHostDevices::Device& picked);
    void set_skip_snapmaker();
    void set_skip_lan(const std::string& row_id, const std::string& name);
    void set_skip_none();

    void sys_color_changed();
    void msw_rescale();

private:
    // What the panel shows under the bar.
    enum class View { Page, Storage, MultiAce, Preflight };
    void show_view(View view);
    void ensure_multiace_panels();
    void SendAPIKey();
    // Loads the picked device's web UI. Uses the preset's print_host_webui only for the device that
    // carries the preset's own address: that override is a property of that one machine's URL.
    void load_picked_device();
    // A loopback page that failed to load comes back on this timer (WebLoadRetry.hpp).
    void OnRetryTimer(wxTimerEvent& evt);
    // The actual navigation behind load_url() and release_startup_hold().
    void navigate(const wxString& url, const wxString& apikey, bool register_view, DevicePageLoad::Kind kind);
    // Page or Storage, and the bar above them: tab buttons when there is a Storage tab, the
    // device picker when the model has devices, nothing at all when neither.
    void show_storage(bool show);
    void update_bar();

    wxWebView* m_browser;
    long m_zoomFactor;
    wxString m_apikey;
    wxPanel*      m_device_bar { nullptr };
    wxStaticText* m_device_label { nullptr };
    wxChoice*     m_device_choice { nullptr };
    ::Button*     m_open_browser { nullptr };
    std::string   m_browser_address;
    bool          m_u1_rows { false }; // the picker holds the U1s
    // The Snapmaker account's button, its menu, and the way back from Snapmaker's page.
    void account_entry(U1DeviceTab::Entry entry);
    void open_account_menu();
    void add_u1_by_address();
    void read_u1_account(bool now);
    ::Button*     m_account { nullptr };
    ::Button*     m_back_ours { nullptr };
    bool          m_account_shown { false };
    ::Button*     m_tab_page { nullptr };
    ::Button*     m_tab_storage { nullptr };
    ::Button*     m_tab_multiace { nullptr };
    ::Button*     m_tab_preflight { nullptr };
    MultiAceDevicePanel*    m_multiace { nullptr };
    MultiAcePreflightPanel* m_preflight { nullptr };
    bool                    m_multiace_enabled { false };
    std::vector<std::string> m_multiace_addresses;
    View          m_view { View::Page };
    PrinterStoragePanel* m_storage { nullptr };
    ElegooCanvasPanel*   m_canvas { nullptr };
    std::string          m_canvas_model; // the preset's printer_model the card was last set for
    bool          m_storage_shown { false };
    bool          m_storage_has_source { false };
    int           m_bar_state { 0 }; // what update_bar() last laid out (all hidden at first)
    std::string   m_model_key;
    std::vector<PrintHostDevices::Device> m_devices;
    wxTimer       m_retry_timer;
    // The shared device page's channel (PrinterRowsBridge): one read in flight, and whether this
    // view still exists when a worker answers.
    std::shared_ptr<bool>              m_alive { std::make_shared<bool>(true) };
    std::shared_ptr<std::atomic<bool>> m_rows_reading { std::make_shared<std::atomic<bool>>(false) };
    // Tells the shared device page whether it is on screen (it polls only then).
    void set_device_page_active(bool active);

    // Skip objects P3.
    enum class SkipMode { None, PrintHost, Snapmaker };
    void set_skip_mode(SkipMode mode, const std::string& host_target, const wxString& name);
    void poll_skip_objects();
    void apply_skip_objects(const SkipObjects::Desk::ButtonState& state);
    void open_skip_objects();
    ::Button*                         m_skip_objects { nullptr };
    SkipMode                          m_skip_mode { SkipMode::None };
    std::string                       m_skip_host_target; // PrintHost: "host" or "ph:<id>"
    std::string                       m_skip_target;      // the hub id the last row was read for
    wxString                          m_skip_name;
    wxTimer                           m_skip_timer;
    std::unique_ptr<SkipObjectsWatch> m_skip_watch;
    std::string   m_retry_url;      // the URL to load again when the timer fires
    std::string   m_retry_page;     // its page (no query), which the retry count belongs to
    int           m_retry_count { 0 };
    // Startup hold and load-once bookkeeping (DevicePageLoad.hpp).
    DevicePageLoad::Gate m_load_gate { true };
    // The held load is the constructor's own page, which load_url() never registered with
    // fltviews(); keep it that way when it is finally loaded.
    bool          m_held_is_initial { false };

    // DECLARE_EVENT_TABLE()
};

} // GUI
} // Slic3r

#endif /* slic3r_Tab_hpp_ */
