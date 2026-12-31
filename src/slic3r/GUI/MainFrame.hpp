#ifndef slic3r_MainFrame_hpp_
#define slic3r_MainFrame_hpp_

#include "libslic3r/PrintConfig.hpp"

#include <wx/frame.h>
#include <wx/settings.h>
#include <wx/string.h>
#include <wx/filehistory.h>
#ifdef __APPLE__
#include <wx/taskbar.h>
#endif // __APPLE__

#include <string>
#include <map>
#include <chrono>
#include <set>
#include <vector>

#include "GUI_Utils.hpp"
#include "MainTabs.hpp"
#include "Event.hpp"
//BBS: GUI refactor
#include "ParamsPanel.hpp"
#include "Monitor.hpp"
#include "Auxiliary.hpp"
#include "Project.hpp"
#include "CalibrationPanel.hpp"
#include "UnsavedChangesDialog.hpp"
#include "Widgets/SideButton.hpp"
#include "Widgets/SideMenuPopup.hpp"

#include <boost/property_tree/ptree_fwd.hpp>

// BBS
#include "BBLTopbar.hpp"
#include "WindowAspect.hpp"
#include "PrinterWebView.hpp"
#include "StreamPanel.hpp"
#include "PrintersPanel.hpp"
#include "calib_dlg.hpp"
#include "MultiMachinePage.hpp"
#include "LazyPanelHolder.hpp"

#define ENABEL_PRINT_ALL 0

class Notebook;
class Button;
class wxBookCtrlBase;
class wxProgressDialog;
namespace Slic3r { namespace GUI { class ProgressDialog; } }

namespace Slic3r {

namespace GUI
{

class Tab;
class PrintHostQueueDialog;
class Plater;
class MainFrame;
class ProjectStrip;
class ParamsDialog;
class SliceModePopup;
class HomePanel;
class LayerlingPanel;
class WorkListPanel;
class TabVisibilityPopup;
#ifdef EDGE_PYTHON_PLUGINS
class PluginPageTabs;
#endif

enum QuickSlice
{
    qsUndef = 0,
    qsReslice = 1,
    qsSaveAs = 2,
    qsExportSVG = 4,
    qsExportPNG = 8
};

struct PresetTab {
    std::string       name;
    Tab*              panel;
    PrinterTechnology technology;
};

// ----------------------------------------------------------------------------
// SettingsDialog
// ----------------------------------------------------------------------------

class SettingsDialog : public DPIDialog//DPIDialog
{
    //wxNotebook* m_tabpanel { nullptr };
    Notebook* m_tabpanel{ nullptr };
    MainFrame*      m_main_frame { nullptr };
    wxMenuBar*      m_menubar{ nullptr };
public:
    SettingsDialog(MainFrame* mainframe);
    ~SettingsDialog() = default;
    //void set_tabpanel(wxNotebook* tabpanel) { m_tabpanel = tabpanel; }
    void set_tabpanel(Notebook* tabpanel) { m_tabpanel = tabpanel; }
    wxMenuBar* menubar() { return m_menubar; }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;
};

class MainFrame : public DPIFrame
{
    bool        m_loaded {false};
    wxTimer* m_reset_title_text_colour_timer{ nullptr };
    wxTimer* m_autosave_timer{ nullptr };
    // One-shot, armed by on_system_resume(): coalesces the wake messages and
    // gives the network a moment before the MQTT sessions are bounced.
    wxTimer* m_resume_reconnect_timer{ nullptr };
    // Device page status keep-alive (Moonraker_Mqtt::status_watch_tick), every few seconds.
    wxTimer* m_status_watch_timer{ nullptr };

    wxString    m_qs_last_input_file = wxEmptyString;
    wxString    m_qs_last_output_file = wxEmptyString;
    wxString    m_last_config = wxEmptyString;

    wxMenuBar*  m_menubar{ nullptr };
    wxMenu*     m_account_menubar_menu{ nullptr }; // macOS only: the menu bar's Account menu (owned by m_menubar)
    std::string m_account_menubar_sig;             // what that menu currently shows
    //wxMenu* publishMenu{ nullptr };
    wxMenu *    m_calib_menu{nullptr};
    // File > Export > Send plate / all plates to Bambu Connect: shown for Bambu printers only.
    wxMenu *                  m_export_menu{ nullptr };
    std::vector<wxMenuItem *> m_bambu_connect_items;
    int                       m_bambu_connect_anchor_id{ wxID_NONE };
    bool                      m_bambu_connect_items_shown{ true };
    bool        enable_multi_machine{ false };

#if 0
    wxMenuItem* m_menu_item_repeat { nullptr }; // doesn't used now
#endif
    wxMenuItem* m_menu_item_reslice_now { nullptr };
    wxSizer*    m_main_sizer{ nullptr };
    ProjectStrip* m_project_strip{ nullptr };

    size_t      m_last_selected_tab;

    std::string     get_base_name(const wxString &full_name, const char *extension = nullptr) const;
    std::string     get_dir_name(const wxString &full_name) const;

    void on_presets_changed(SimpleEvent&);
    void on_value_changed(wxCommandEvent&);

    bool can_start_new_project() const;
    bool can_open_project() const;
    bool can_add_models() const;
    bool can_export_model() const;
    bool can_export_toolpaths() const;
    bool can_export_supports() const;
    bool can_export_gcode() const;
    bool can_export_all_gcode() const;
    // Bambu printer selected and the plate (all plates) sliced: File > Export > Send ... to Bambu Connect.
    bool can_send_to_bambu_connect(bool all_plates) const;
    bool can_print_3mf() const;
    bool can_send_gcode() const;
    bool can_slice() const;
    bool can_change_view() const;
    bool can_select() const;
    bool can_deselect() const;
    bool can_clone() const;
    bool can_delete() const;
    bool can_delete_all() const;
    bool can_reslice() const;
    void bind_diff_dialog();

    // BBS
    wxBoxSizer* create_side_tools();

    // MenuBar items changeable in respect to printer technology
    enum MenuItems
    {                   //   FFF                  SLA
        miExport = 0,   // Export G-code        Export
        miSend,         // Send G-code          Send to print
        miMaterialTab,  // Filament Settings    Material Settings
        miPrinterTab,   // Different bitmap for Printer Settings
    };

    // vector of a MenuBar items changeable in respect to printer technology
    std::vector<wxMenuItem*> m_changeable_menu_items;

    struct FileHistory : wxFileHistory
    {
        FileHistory(int max) : wxFileHistory(max) {}
        std::wstring GetThumbnailUrl(int index) const;
        std::string  GetThumbnailUrl_str(int index) const;

        virtual void AddFileToHistory(const wxString &file);
        virtual void RemoveFileFromHistory(size_t i);
        size_t FindFileInHistory(const wxString &file);

        void LoadThumbnails();

        void SetMaxFiles(int max);
    private:
        std::deque<std::string> m_thumbnails;
        bool m_load_called = false;
    };

    FileHistory m_recent_projects;

    enum class ESettingsLayout
    {
        //BBS GUI refactor: remove unused layout
        Unknown,
        Old,
        //New,
        //Dlg,
        GCodeViewer
    };

    ESettingsLayout m_layout{ ESettingsLayout::Unknown };

    enum SliceSelectType
    {
        eSliceAll = 0,
        eSlicePlate = 1,
    };

    //jump to editor under preview only mode
    bool preview_only_to_editor = false;

protected:
    virtual void on_dpi_changed(const wxRect &suggested_rect) override;
    virtual void on_sys_color_changed() override;
    bool m_quit_requested { false }; // consumed by the next close attempt

#ifdef __WIN32__
    WXLRESULT MSWWindowProc(WXUINT nMsg, WXWPARAM wParam, WXLPARAM lParam) override;
#endif

    // View > Window size (presets for screen recording; tests/design_window_aspect_presets.md).
    // The lock and "Restore previous size" are session only (not saved).
    bool        m_aspect_locked { false };
    AspectRatio m_aspect { 16, 9 };
    bool        m_has_last_preset_ratio { false };
    AspectRatio m_last_preset_ratio { 16, 9 };
    bool        m_has_prev_window { false };
    wxRect      m_prev_window_rect;
    bool        m_prev_window_maximized { false };
    void        append_window_size_menu(wxMenu* viewMenu);
    // fixed = {0,0}: the largest size of `ratio` that fits the window's display.
    void        apply_window_size_preset(AspectRatio ratio, SizeWH fixed);
    void        set_aspect_lock(bool locked);
    void        restore_previous_window_size();
    bool        window_preset_fits(SizeWH capture) const;
    // Outer window rect minus the rect a window capture records (Windows: client area).
    Insets      capture_insets() const;
    SizeWH      capture_size() const;

    // The PC woke from sleep (WM_POWERBROADCAST resume on Windows): after a
    // short settle, ask every live MQTT client to re-establish its session,
    // so the Device page's Snapmaker comes back without a restart.
    void on_system_resume();

public:
    MainFrame();
    ~MainFrame() = default;

    // Ultra: populate the given menu contextually for the current printer's brand
    // (login/logout). Called by the topbar's Account button just before it pops the menu.
    void        refresh_account_menu(wxMenu* menu);
    // macOS: there is no custom title bar to carry the Account button, so the same contextual menu is
    // an entry in the native menu bar. AccountStatus::refresh() calls this when the sign-in state or
    // the selected printer changes; it rebuilds that menu only when what it shows would differ. A
    // no-op where there is no such menu (Windows / Linux).
    void        update_account_menubar();
    // The title bar's Mobile Hub button (Windows / Linux) and the macOS View menu entry: opens the
    // hub page in the browser, starting the hub first when it is not running.
    void        open_mobile_hub();

    // BBS: auto-save the project to its own file on a timer, in addition to auto-backup
    void update_autosave_timer();

    // Ultra: the only way a hub-managed (hidden-launch) instance really closes; a plain
    // close just hides it. discard = skip the unsaved-project handling (Close(true)).
    // Returns false when the close was cancelled (the unsaved-project prompt, say).
    bool request_quit(bool discard = false);

    //BBS GUI refactor
    // The values live in MainTabs.hpp (unit tested). Showcase (D1) sits after Preview, so Device
    // and everything after it moved up by one on 2026-10-18; nothing compares or stores these by
    // number (see MainTabs.hpp).
    enum TabPosition
    {
        tpHome          = MainTabs::Home,
        tp3DEditor      = MainTabs::Editor3D,
        tpPreview       = MainTabs::Preview,
        tpShowcase      = MainTabs::Showcase, // the third page hosting the plater
        tpMonitor       = MainTabs::Monitor,
        tpStream        = MainTabs::Stream,
        tpPrinters      = MainTabs::Printers, // the Printers tab (PrintersPanel); always present
        tpMultiDevice   = tpPrinters, // its old name: the Multi-device tab had this slot
        tpProject       = MainTabs::Project,
        tpCalibration   = MainTabs::Calibration,
        tpAuxiliary     = MainTabs::Auxiliary,
        toDebugTool     = MainTabs::DebugTool,
    };

    //BBS: add slice&&print status update logic
    enum SlicePrintEventType
    {
        eEventObjectUpdate = 0,
        eEventPlateUpdate = 1,
        eEventParamUpdate = 2,
        eEventSliceUpdate = 3,
        eEventPrintUpdate = 4
    };

    // BBS GUI refactor
    enum PrintSelectType {
        ePrintAll            = 0,
        ePrintPlate          = 1,
        eExportSlicedFile    = 2,
        eExportGcode         = 3,
        eSendGcode           = 4,
        eSendToPrinter       = 5,
        eSendToPrinterAll    = 6,
        eUploadGcode         = 7,
        eExportAllSlicedFile = 8,
        ePrintMultiMachine   = 9,
        eSendToBambuConnect  = 10 // Bambu printers: current plate, or all plates in the all-plates view
    };

    void update_layout();

	// Called when closing the application and when switching the application language.
	void 		shutdown(bool isRecreate = false);

    Plater*     plater() { return m_plater; }

    // BBS
    BBLTopbar* topbar() { return m_topbar; }

    // for cali to update tab when save new preset
    void update_filament_tab_ui();

    void        update_title();
    void        set_max_recent_count(int max);

    void        show_publish_button(bool show);

	void        update_title_colour_after_set_title();
    void        show_option(bool show);
    void        init_tabpanel();
    void        create_preset_tabs();
    //BBS: GUI refactor
    void        add_created_tab(Tab* panel, const std::string& bmp_name = "");
    bool        is_active_and_shown_tab(wxPanel* panel);

    // Register Win32 RawInput callbacks (3DConnexion) and removable media insert / remove callbacks.
    // Called from wxEVT_ACTIVATE, as wxEVT_CREATE was not reliable (bug in wxWidgets?).
    void        register_win32_callbacks();
    void        init_menubar_as_editor();
    // Edge: "First layer" with "Start test" and "Save result", for both Calibration menus.
    void        append_first_layer_calib_menu(wxMenu* calib_menu);
    void        init_menubar_as_gcodeviewer();
    void        update_menubar();
    // Open item in menu by menu and item name (in actual language)
    void        open_menubar_item(const wxString& menu_name,const wxString& item_name);
#ifdef _WIN32
    void        show_tabs_menu(bool show);
#endif
    //BBS
    void        show_log_window();
    void        export_logs();

    void        update_ui_from_settings();
    //BBS
    void        show_sync_dialog();
    void        update_side_preset_ui();
    void        on_select_default_preset(SimpleEvent& evt);

    bool        is_loaded() const { return m_loaded; }
    bool        is_last_input_file() const  { return !m_qs_last_input_file.IsEmpty(); }
    // True once the close/restart path entered MainFrame::shutdown(): children
    // must stop pumping the event loop (e.g. synchronous webview scripts whose
    // wxYield would run the pending frame deletion mid-handler and crash).
    bool        is_shutting_down() const { return m_shutting_down; }
    //BBS GUI refactor: remove unused layout new/dlg
    //bool        is_dlg_layout() const { return m_layout == ESettingsLayout::Dlg; }

    void        reslice_now();
    void        start_slice();
    void        export_config();
    // Query user for the config file and open it.
    void        load_config_file();
    void        import_config_from_gcode();
    // Open a config file. Return true if loaded.
    bool        load_config_file(const std::string &path);

    //BBS: export current config bundle as BBL default reference
    //void        export_current_configbundle();
    //BBS: export all the system preset configs to seperate files
    //void        export_system_configs();
    //void        export_configbundle(bool export_physical_printers = false);
    //void        load_configbundle(wxString file = wxEmptyString);
    void        load_config(const DynamicPrintConfig& config);
    //BBS: jump to monitor
    void        jump_to_monitor(std::string dev_id = "");
    // Ultra: Flashforge device stack (Orca-Flashforge port)
    void        jump_to_monitor(int evt_type, int conn_id = 0);
    void        show_flashforge_device();
    void        jump_to_monitor_exit(const std::string& dev_id = "");
    ProgressDialog* createLogProgress();
    // The old Multi-device pages (cloud "Send to Multi-device" queue and history), in a window of
    // their own since the Printers tab took their slot; landing on "Task Sending".
    void        jump_to_multipage();
    // Printers tab: open that printer's Device page (Bambu: the Device tab; Snapmaker / Moonraker:
    // its web UI in the Device tab's web view, or the system browser). false + why when it cannot.
    bool        open_printer_device_page(const std::string& id, const PrintersMonitor::Target& target, std::string& why);
    //BBS: hint when jump to 3Deditor under preview only mode
    bool        preview_only_hint();
    // Select tab in m_tabpanel
    // When tab == -1, will be selected last selected tab
    //BBS: GUI refactor
    void        select_tab(wxPanel* panel);
    void        select_tab(size_t tab = size_t(-1));
    void        request_select_tab(TabPosition pos);
    int         get_calibration_curr_tab();
    void        select_view(const std::string& direction);
        /**
     * @brief Fits the active canvas camera to the scene or selection.
     */
    void        ZoomCameraToFit() const;
    // Propagate changed configuration from the Tab to the Plater and save changes to the AppConfig
    void        on_config_changed(DynamicPrintConfig* cfg) const ;
    void        set_print_button_to_default(PrintSelectType select_type);
    // The print/export actions the current printer offers, in the order the dropdown lists them.
    // The dropdown is built from this, and a remembered action is only restored if it appears here.
    std::vector<PrintSelectType> available_print_actions() const;
    // Apply an action picked from the print dropdown to the print button and remember it.
    void        select_print_action(PrintSelectType select_type);
    // Remember the user's preferred print/export action across sessions (see "remember_print_action").
    void        remember_print_select(PrintSelectType select_type);
    bool        get_remembered_print_select(PrintSelectType &out) const;

private:
    // Label + m_print_select + always-recompute enable via get_enable_print_status() only.
    void        apply_print_select_state(PrintSelectType select_type);

public:

    bool can_save() const;
    bool can_save_as() const;
    //BBS
    bool can_upload() const;
    void save_project();
    bool save_project_as(const wxString& filename = wxString());

    void        add_to_recent_projects(const wxString& filename);
    // Project strip (tests/design_multi_project_sidebar.md): the open projects of this window; null in the G-code viewer.
    ProjectStrip* project_strip() const { return m_project_strip; }
    // Project strip P4: one live Plater per open project. m_plater (and wxGetApp().plater()) is the one shown; the others
    // keep their model, undo history, slice and preview out of sight.
    // A new hidden Plater for another project (built as the first one is at startup).
    Plater*     create_project_plater();
    // Shows that project's Plater in place of the shown one (the Prepare, Preview and Showcase tabs). The caller puts its
    // presets back (ProjectStrip).
    void        activate_plater(Plater *plater);
    // Closes a hidden project's Plater: stops its slice and jobs, frees its GL data and its backup folder.
    void        destroy_project_plater(Plater *plater);
    const std::vector<Plater*>& project_platers() const { return m_platers; }
    // The active project's name, file or unsaved state changed.
    void        on_active_project_changed();
    // Project strip P2 "Send...": the print / send action of Ctrl+Shift+G for the active project's plate. False when the plate
    // cannot be printed yet (not sliced).
    bool        send_current_plate();
    void        get_recent_projects(boost::property_tree::wptree &tree, int images);
    void        get_recent_projects(nlohmann::json& data, int images);
    void        open_recent_project(size_t file_id, wxString const & filename);
    void        remove_recent_project(size_t file_id, wxString const &filename);
    void        sm_remove_recent_project(wxString const& filename);

    void        technology_changed();

    //BBS
    void        load_url(wxString url);
    // Shows `url` in the Device tab's web view. `reload` loads it again even when the view shows
    // it already (a connect made from another page); otherwise our own page is left as it is.
    void        load_printer_url(wxString url, wxString apikey = "", bool reload = false);
    void        load_printer_url();
    // GUI_App: startup is over, the Device tab may load its page now.
    void        on_startup_settled();
    bool        is_printer_view() const;
    void        refresh_plugin_tips();
    void        RunScript(wxString js);

    void        downloadOpenProject(const std::string& fileUrl, 
                                    const std::string& fileName, 
                                    std::string completeFilePath = "");

    //SoftFever
    void show_device(bool bBBLPrinter);
    // The notebook index the Device page is inserted at (see the .cpp).
    int  device_page_position() const;
    // The Layerling tab (LayerlingPanel): added or removed to follow Preferences > "Show the Layerling
    // tab". It is the last built-in page (plugin page tabs follow it) and has no TabPosition: it is found
    // by pointer, never by index.
    void update_layerling_tab();
    // The Work List tab (WorkListPanel, tests/design_work_list_queue.md PR 3): shown while Developer
    // mode is on (D22, until PR 5). Like Layerling it has no TabPosition and is found by pointer: it
    // goes after Calibration, before Layerling.
    void update_worklist_tab();
    // "Open Work List" (an add's notification): selects the Work List tab when it is in.
    void show_worklist_tab();
    // The Layerling tab's panel, null before the tab was first shown.
    LayerlingPanel *layerling_panel() const { return m_layerling; }
    // Where Calibration goes back in (show_device): the end of the built-in tabs, or just before the
    // Layerling page. Plugin page tabs always come after every built-in tab.
    int  calibration_page_position() const;
    // Where a built-in tab added after start-up goes (Layerling): before the plugin page tabs.
    int  builtin_pages_end() const;

    // Hidden tabs (the gear at the end of the tab row; rules in TabVisibility.hpp). The page stays in
    // the notebook at its index, only its button is hidden; selecting it shows it again.
    // The stable key of the tab at notebook index idx ("" for a page that cannot be hidden or named).
    std::string tab_key_at(size_t idx) const;
    bool        is_tab_hidden(size_t idx) const;
    // Hide or show the tab named key, then save. Locked tabs (Prepare, Preview, Device) never hide.
    void        set_tab_hidden(const std::string& key, bool hide);
    void        show_all_tabs();
    // Re-applies the saved set to every page (after pages come and go).
    void        apply_hidden_tabs();
    // The startup selection: Prepare instead of a hidden tab, so a start-up never shows it again.
    void        select_startup_tab(size_t tab);
    // The gear's popup: a checkbox per tab (Prepare, Preview, Device checked and locked), "Show all
    // tabs". It stays open while tabs are toggled; each toggle applies and saves at once.
    void        show_tab_visibility_menu();
    // Attach / detach the File > Export "Send ... to Bambu Connect" items (Bambu printers only).
    void show_bambu_connect_menu_items(bool show);

    PA_Calibration_Dlg* m_pa_calib_dlg{ nullptr };
    Temp_Calibration_Dlg* m_temp_calib_dlg{ nullptr };
    MaxVolumetricSpeed_Test_Dlg* m_vol_test_dlg { nullptr };
    VFA_Test_Dlg* m_vfa_test_dlg { nullptr };
    Retraction_Test_Dlg* m_retraction_calib_dlg{ nullptr };
    TempRetract_Calibration_Dlg* m_temp_retract_calib_dlg{ nullptr };
    Input_Shaping_Freq_Test_Dlg* m_IS_freq_calib_dlg{ nullptr };
    Input_Shaping_Damp_Test_Dlg* m_IS_damp_calib_dlg{ nullptr };
    Cornering_Test_Dlg* m_cornering_calib_dlg{ nullptr };

    // BBS. Replace title bar and menu bar with top bar.
    BBLTopbar*            m_topbar{ nullptr };
    wxPanel*              m_mac_topbar_panel{ nullptr }; // macOS: the plain bar the UI theme's title bar colour goes on
    PrintHostQueueDialog* printhost_queue_dlg() { return m_printhost_queue_dlg; }
    Plater*               m_plater { nullptr };
    // Project strip P4: every open project's Plater (m_plater among them), and the hidden ones that missed a window-wide
    // refresh (DPI, colours, preferences) or were never shown yet: done when they are shown.
    std::vector<Plater*>  m_platers;
    // Hidden parent new project Platers are built in (create_project_plater), then reparented to the notebook.
    wxPanel*              m_plater_nursery{ nullptr };
    std::set<Plater*>     m_platers_fresh;
    std::set<Plater*>     m_platers_need_rescale;
    std::set<Plater*>     m_platers_need_recolour;
    std::set<Plater*>     m_platers_need_settings;
    //BBS: GUI refactor
    // Lazily constructed tabs: the m_*_holder placeholders are the actual Notebook pages
    // (so the TabPosition indices and select_tab() are unaffected) and build the panel
    // below on first Show(true). The raw pointers stay null until then - go through the
    // monitor()/calibration()/multi_machine()/project() getters when you need the object,
    // and test the raw member only where a null panel genuinely means "nothing to do".
    MonitorPanel*         m_monitor{ nullptr };
    LazyPanelHolder*      m_monitor_holder{ nullptr };
    StreamPanel*          m_stream{ nullptr };
    LayerlingPanel*       m_layerling{ nullptr };
    WorkListPanel*        m_worklist{ nullptr };
    // The gear at the end of the tab row and the keys of the hidden tabs (saved as "hidden_tabs").
    ::Button*             m_tab_gear{ nullptr };
    // The gear's popup while it is open, and when it last closed (a gear click that closed it must
    // not open it again).
    TabVisibilityPopup*   m_tab_popup{ nullptr };
    long long             m_tab_popup_closed_ms{ 0 };
    std::set<std::string> m_hidden_tabs;
#ifdef EDGE_PYTHON_PLUGINS
    // Tabs for the pages (orca.pages) of hosted plugins, after every built-in tab. shared_ptr: the
    // type is incomplete here and ~MainFrame is defaulted in this header.
    std::shared_ptr<PluginPageTabs> m_plugin_pages;
#endif

    //AuxiliaryPanel*       m_auxiliary{ nullptr };
    // The old Multi-device pages, built on first use inside m_multi_machine_dlg (jump_to_multipage).
    MultiMachinePage*     m_multi_machine{ nullptr };
    wxDialog*             m_multi_machine_dlg{ nullptr };
    PrintersPanel*        m_printers{ nullptr };
    LazyPanelHolder*      m_printers_holder{ nullptr };
    ProjectPanel*         m_project{ nullptr };
    LazyPanelHolder*      m_project_holder{ nullptr };

    CalibrationPanel*     m_calibration{ nullptr };
    LazyPanelHolder*      m_calibration_holder{ nullptr };

    // On-demand accessors for the deferred tabs. Each builds its panel if it has not been
    // built yet, and returns nullptr only when the tab is not part of this layout at all
    // (any of them before init_tabpanel has run). multi_machine() builds the old Multi-device
    // pages in their window without showing it.
    MonitorPanel*     monitor();
    CalibrationPanel* calibration();
    MultiMachinePage* multi_machine();
    ProjectPanel*     project();
    // Fresh placeholders for the deferred tabs (show_device() re-creates pages).
    LazyPanelHolder*  make_monitor_holder();
    LazyPanelHolder*  make_calibration_holder();
    LazyPanelHolder*  make_printers_holder();
    LazyPanelHolder*  make_project_holder();
    // Dark-mode/DPI treatment for a panel built after the startup theme pass.
    void              apply_theme_to_lazy_panel(wxWindow* panel);

    // The Home tab (HomePanel): Recent and Print History, with the old flutter start page kept behind
    // it. m_webview IS that start page. It is built only when something asks for it (File > Start
    // page, EVT_LOAD_URL), so test it for null before use - or go through start_page(), which builds it.
    HomePanel*            m_home { nullptr };
    WebViewPanel*         m_webview { nullptr };
    WebViewPanel*         start_page();
    void                  show_start_page();
    PrinterWebView*       m_printer_view{nullptr};
    ProgressDialog*       m_log_progress_dlg{nullptr}; // Ultra: Flashforge log-export progress
    wxPanel*              m_ff_device{nullptr};        // Ultra: Flashforge device tab (FFDeviceTab)
    wxLogWindow*          m_log_window { nullptr };
    // BBS
    //wxBookCtrlBase*       m_tabpanel { nullptr };
    Notebook*             m_tabpanel{ nullptr };
    wxBoxSizer*           m_side_tools{ nullptr };
    ParamsPanel*          m_param_panel{ nullptr };
    ParamsDialog*         m_param_dialog{ nullptr };
    //BBS
    SettingsDialog        m_settings_dialog;
    // "Compare presets": built on first use (startup round 2). Its constructor copies the whole
    // preset bundle twice, ~1 s of the main window's construction with a large preset library.
    DiffPresetDialog&     diff_dialog();
    // The dialog when it has been built, else null (nothing to keep up to date yet).
    DiffPresetDialog*     diff_dialog_if_built() { return m_diff_dialog.get(); }
    wxWindow*             m_plater_page{ nullptr };
    PrintHostQueueDialog* m_printhost_queue_dlg;

    
    mutable int m_print_select{ ePrintAll };
    mutable int m_slice_select{ eSliceAll };
    // Button* m_publish_btn{ nullptr };
    SideButton* m_slice_btn{ nullptr };
    SideButton* m_slice_option_btn{ nullptr };
    SliceModePopup* m_slice_mode_popup{ nullptr };
    SideButton* m_print_btn{ nullptr };
    SideButton* m_print_option_btn{ nullptr };
    mutable bool          m_slice_enable{ true };
    mutable bool          m_print_enable{ true };
    bool                  m_shutting_down{ false };
    bool get_enable_slice_status();
    bool get_enable_print_status();
    //BBS
    void update_side_button_style();
    void update_slice_print_status(SlicePrintEventType event, bool can_slice = true, bool can_print = true);

#ifdef __APPLE__
    std::unique_ptr<wxTaskBarIcon> m_taskbar_icon;
#endif // __APPLE__

#ifdef _WIN32
    void*				m_hDeviceNotify { nullptr };
    uint32_t  			m_ulSHChangeNotifyRegister { 0 };
	static constexpr int WM_USER_MEDIACHANGED { 0x7FFF }; // WM_USER from 0x0400 to 0x7FFF, picking the last one to not interfere with wxWidgets allocation
#endif // _WIN32

private:
    // Initial button state path for the MainFrame constructor; bypasses the
    // teardown guard in update_slice_print_status (wxGetApp().mainframe does
    // not point at this frame yet during construction).
    void update_slice_print_status_impl(SlicePrintEventType event, bool can_slice, bool can_print);
    // See diff_dialog(). Destroyed with the frame's members, before wx destroys the frame's children,
    // as the by-value member it replaces was.
    std::unique_ptr<DiffPresetDialog> m_diff_dialog;
};

wxDECLARE_EVENT(EVT_HTTP_ERROR, wxCommandEvent);
wxDECLARE_EVENT(EVT_SHOW_IP_DIALOG, wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_MACHINE_LIST, wxCommandEvent);
wxDECLARE_EVENT(EVT_UPDATE_PRESET_CB, SimpleEvent);
wxDECLARE_EVENT(EVT_NETWORK_TEST_LOG_UPDATE, wxCommandEvent);



} // GUI
} //Slic3r

#endif // slic3r_MainFrame_hpp_
