#ifndef slic3r_GUI_SelectMachine_hpp_
#define slic3r_GUI_SelectMachine_hpp_

#include <wx/wx.h>
#include <wx/intl.h>
#include <wx/collpane.h>
#include <wx/dataview.h>
#include <wx/artprov.h>
#include <wx/xrc/xmlres.h>
#include <wx/dataview.h>
#include <wx/gdicmn.h>
#include <wx/font.h>
#include <wx/colour.h>
#include <wx/settings.h>
#include <wx/string.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/hyperlink.h>
#include <wx/button.h>
#include <wx/dialog.h>
#include <wx/popupwin.h>
#include <wx/spinctrl.h>
#include <wx/artprov.h>
#include <wx/wrapsizer.h>
#include <wx/srchctrl.h>

#include "AmsMappingPopup.hpp"
#include "ReleaseNote.hpp"
#include "GUI_Utils.hpp"
#include "wxExtensions.hpp"
#include "DeviceManager.hpp"
#include "Plater.hpp"
#include "BBLStatusBar.hpp"
#include "BBLStatusBarSend.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/ScrolledWindow.hpp"
#include "Widgets/PopupWindow.hpp"
#include <wx/simplebook.h>
#include <wx/hashmap.h>
#include <map>

#include "Jobs/Worker.hpp"

namespace Slic3r { namespace GUI {

void        print_ams_mapping_result(std::vector<FilamentInfo> &result);
enum PrintFromType {
    FROM_NORMAL,
    FROM_SDCARD_VIEW,
};

enum PrintPageMode {
    PrintPageModePrepare = 0,
    PrintPageModeSending,
    PrintPageModeFinish
};

enum PrintDialogStatus {
    PrintStatusInit = 0,
    PrintStatusNoUserLogin,
    PrintStatusInvalidPrinter,
    PrintStatusConnectingServer,
    PrintStatusReading,
    PrintStatusReadingFinished,
    PrintStatusReadingTimeout,
    PrintStatusInUpgrading,
    PrintStatusNeedUpgradingAms,
    PrintStatusInSystemPrinting,
    PrintStatusInPrinting,
    PrintStatusDisableAms,
    PrintStatusAmsMappingSuccess,
    PrintStatusAmsMappingInvalid,
    PrintStatusAmsMappingU0Invalid,
    PrintStatusAmsMappingValid,
    PrintStatusAmsMappingByOrder,
    PrintStatusAmsMappingWrongExtruder,
    PrintStatusRefreshingMachineList,
    PrintStatusSending,
    PrintStatusSendingCanceled,
    PrintStatusLanModeNoSdcard,
    PrintStatusNoSdcard,
    PrintStatusTimelapseNoSdcard,
    PrintStatusNotOnTheSameLAN,
    PrintStatusNeedForceUpgrading,
    PrintStatusNeedConsistencyUpgrading,
    PrintStatusNotSupportedSendToSDCard,
    PrintStatusNotSupportedPrintAll,
    PrintStatusBlankPlate,
    PrintStatusUnsupportedPrinter,
    PrintStatusTimelapseWarning,
    // Two-extruder Bambu jobs: waiting for / refused by the printer's get_auto_nozzle_mapping answer
    // (BambuStudio PrintStatusRackNozzleMappingWaiting / PrintStatusRackNozzleMappingError).
    PrintStatusNozzleMappingWaiting,
    PrintStatusNozzleMappingFailed,
    // The plate changed, or the printer it was sliced for, while the dialog was open.
    PrintStatusSliceOutdated
};

class Material
{
public:
    int           id;
    MaterialItem *item;
};


enum class CloudTaskNozzleId : int
{
    NOZZLE_RIGHT    = 0,
    NOZZLE_LEFT     = 1,
};

/* The numbering used by project_config "filament_map" (1 based, the value stored per
 * filament). It is NOT the numbering the cloud/LAN task uses - see
 * s_convert_filament_map_nozzle_id_to_task_nozzle_id in SelectMachine.cpp. */
enum class FilamentMapNozzleId : int
{
    NOZZLE_LEFT     = 1,
    NOZZLE_RIGHT    = 2,
};

enum class ConfigNozzleIdx : int
{
    NOZZLE_LEFT      = 0,
    NOZZLE_RIGHT     = 1,
};

/* The flow-variant label a print task uses for one nozzle ("standard_flow", "high_flow", ...).
 * Takes the raw NozzleVolumeType value so this header needs no PrintConfig include. Shared by
 * the send dialog and the phone send path. */
std::string get_nozzle_volume_type_cloud_string(int nozzle_volume_type);


// Orca #14408: MaterialHash is keyed by material/extruder index and is iterated in key order in
// several places (the AMS override preview, the materials row), so it must be an ordered container.
// A hash map iterates in an unspecified, implementation-dependent order, which scrambled them.
using MaterialHash = std::map<int, Material *>;

#define SELECT_MACHINE_DIALOG_BUTTON_SIZE wxSize(FromDIP(68), FromDIP(23))
// The Send button on the prepare page is deliberately larger (about 1.6x) than the
// other dialog buttons and is centred in its row.
#define SELECT_MACHINE_DIALOG_SEND_BUTTON_SIZE wxSize(FromDIP(109), FromDIP(37))
#define SELECT_MACHINE_DIALOG_SIMBOOK_SIZE wxSize(FromDIP(370), FromDIP(64))
#define LIST_REFRESH_INTERVAL 200
static int get_brightness_value(wxImage image) {

    wxImage grayImage = image.ConvertToGreyscale();

    int width = grayImage.GetWidth();
    int height = grayImage.GetHeight();

    int totalLuminance = 0;
    unsigned char alpha;
    int num_none_transparent = 0;
    for (int y = 0; y < height; y += 2) {

        for (int x = 0; x < width; x += 2) {

            alpha = image.GetAlpha(x, y);
            if (alpha != 0) {
                wxColour pixelColor = grayImage.GetRed(x, y);
                totalLuminance += pixelColor.Red();
                num_none_transparent = num_none_transparent + 1;
            }
        }
    }
    if (totalLuminance <= 0 || num_none_transparent <= 0) {
        return 0;
    }
    return totalLuminance / num_none_transparent;
}

class ThumbnailPanel : public wxPanel
{
public:
    wxBitmap        m_bitmap;
    wxStaticBitmap *m_staticbitmap{nullptr};

    ThumbnailPanel(wxWindow *parent, wxWindowID winid = wxID_ANY, const wxPoint &pos = wxDefaultPosition, const wxSize &size = wxDefaultSize);
    ~ThumbnailPanel();

    void OnPaint(wxPaintEvent &event);
    void PaintBackground(wxDC &dc);
    void OnEraseBackground(wxEraseEvent &event);
    void set_thumbnail(wxImage &img);
    void render(wxDC &dc);

private:
    ScalableBitmap m_background_bitmap;
    wxBitmap       bitmap_with_background;
    int            m_brightness_value{-1};
};

class SelectMachineDialog : public DPIDialog
{
private:
    int                                 m_current_filament_id{0};
    int                                 m_print_plate_idx{0};
    SlicedPlate::Check                  m_outdated_slice; // kept until the dialog opens again: it shows the old slice
    int                                 m_print_plate_total{0};
    int                                 m_timeout_count{0};
    int                                 m_print_error_code{0};
    bool                                m_is_in_sending_mode{ false };
    bool                                m_ams_mapping_res{ false };
    bool                                m_ams_mapping_valid{ false };
    bool                                m_export_3mf_cancel{ false };
    bool                                m_is_canceled{ false };
    bool                                m_is_rename_mode{ false };
    PrintPageMode                       m_print_page_mode{PrintPageMode::PrintPageModePrepare};
    std::string                         m_print_error_msg;
    std::string                         m_print_error_extra;
    std::string                         m_printer_last_select;
    std::string                         m_print_info;
    wxString                            m_current_project_name;
    PrintDialogStatus                   m_print_status { PrintStatusInit };
    /* Nozzle mapping query the dialog runs for two-extruder jobs. Advisory only: a refusal or no
     * answer shows a note and Send stays enabled (BambuNozzleMapping::send_gate). */
    std::string                         m_nm_request;   // request last published
    std::string                         m_nm_dev;       // printer it went to
    std::string                         m_nm_seq;       // its sequence id
    long long                           m_nm_sent_ms{ 0 };
    bool                                m_nm_logged_result{ false };
    wxString                            m_nm_note;      // note shown with the ready-to-send status
    bool                                m_nm_note_warn{ false };
    bool                                m_nm_note_active{ false }; // status being shown carries the note
    bool                                m_confirmed_tray_dropped{ false }; // apply_confirmed_trays() left one out
    wxHyperlinkCtrl*                    m_link_change_arrangement{ nullptr };
    wxColour                            m_colour_def_color{wxColour(255, 255, 255)};
    wxColour                            m_colour_bold_color{wxColour(38, 46, 48)};
    StateColor                          m_btn_bg_enable;
    Label* m_text_bed_type;
    
    std::shared_ptr<int>                m_token = std::make_shared<int>(0);
    std::map<std::string, CheckBox *>   m_checkbox_list;
    //std::map<std::string, bool>         m_checkbox_state_list;
    std::vector<wxString>               m_bedtype_list;
    std::vector<MachineObject*>         m_list;
    std::vector<FilamentInfo>           m_filaments;
    std::vector<FilamentInfo>           m_ams_mapping_result;
    bool                                m_maps_spool_holders{ false }; // m_ams_mapping_result names spool holders: the job goes
                                                                       // without the AMS, on a printer that still needs a mapping
    std::shared_ptr<BBLStatusBarSend>   m_status_bar;
    std::unique_ptr<Worker>             m_worker;

    Slic3r::DynamicPrintConfig          m_required_data_config;
    Slic3r::Model                       m_required_data_model; 
    Slic3r::PlateDataPtrs               m_required_data_plate_data_list;
    std::string                         m_required_data_file_name;
    std::string                         m_required_data_file_path;

protected:
    PrintFromType                       m_print_type{FROM_NORMAL};
    AmsMapingPopup                      m_mapping_popup{ nullptr };
    AmsMapingTipPopup                   m_mapping_tip_popup{ nullptr };
    AmsTutorialPopup                    m_mapping_tutorial_popup{ nullptr };
    MaterialHash                        m_materialList;
    Plater *                            m_plater{nullptr};
    wxBoxSizer*                         m_sizer_options{ nullptr };
    wxBoxSizer*                         m_sizer_options_nozzles{ nullptr }; // the option of two-nozzle printers
    wxBoxSizer*                         m_sizer_thumbnail{ nullptr };
    
    wxBoxSizer*                         m_sizer_main{ nullptr };
    wxBoxSizer*                         m_basicl_sizer{ nullptr };
    wxBoxSizer*                         rename_sizer_v{ nullptr };
    wxBoxSizer*                         rename_sizer_h{ nullptr };
    wxBoxSizer*                         m_sizer_autorefill{ nullptr };
    Button*                             m_button_refresh{ nullptr };
    Button*                             m_button_ensure{ nullptr };
    // Work List (PR 4): queue this plate for the selected printer instead of sending it now.
    Button*                             m_button_worklist{ nullptr };
    wxStaticBitmap *                    m_rename_button{nullptr};
    ComboBox*                           m_comboBox_printer{ nullptr };
    wxStaticBitmap*                     m_staticbitmap{ nullptr };
    wxStaticBitmap*                     m_bitmap_last_plate{ nullptr };
    wxStaticBitmap*                     m_bitmap_next_plate{ nullptr };
    wxStaticBitmap*                     img_amsmapping_tip{nullptr};
    ThumbnailPanel*                     m_thumbnailPanel{ nullptr };
    wxWindow*                           select_bed{ nullptr };
    wxWindow*                           select_flow{ nullptr };
    wxWindow*                           select_timelapse{ nullptr };
    /* Dual-nozzle machines only (H2D / H2D Pro / H2C): nozzle offset calibration. */
    wxWindow*                           select_nozzle_offset_cali{ nullptr };
    wxWindow*                           select_use_ams{ nullptr };
    wxPanel*                            m_panel_status{ nullptr };
    wxPanel*                            m_basic_panel;
    wxPanel*                            m_rename_normal_panel{nullptr};
    wxPanel*                            m_panel_sending{nullptr};
    wxPanel*                            m_panel_prepare{nullptr};
    wxPanel*                            m_panel_finish{nullptr};
    wxPanel*                            m_line_top{ nullptr };
    Label*                              m_st_txt_error_code{nullptr};
    Label*                              m_st_txt_error_desc{nullptr};
    Label*                              m_st_txt_extra_info{nullptr};
    Label*                              m_ams_backup_tip{nullptr};
    wxHyperlinkCtrl*                    m_link_network_state{ nullptr };
    // EdgeSlicer: "Re-enter access code" under the printer combo, shown while the selected LAN
    // printer's last dial was refused (DeviceManager::lan_access_code_refused).
    wxHyperlinkCtrl*                    m_link_access_code{ nullptr };
    wxSimplebook*                       m_rename_switch_panel{nullptr};
    wxSimplebook*                       m_simplebook{nullptr};
    wxStaticText*                       m_rename_text{nullptr};
    Label*                              m_stext_printer_title{nullptr};
    Label*                              m_stext_time{ nullptr };
    Label*                              m_stext_weight{ nullptr };
    wxStaticText*                       m_statictext_ams_msg{ nullptr };
    wxStaticText*                       m_text_printer_msg{ nullptr };
    wxStaticText*                       m_staticText_bed_title{ nullptr };
    wxStaticText*                       m_stext_sending{ nullptr };
    wxStaticText*                       m_statictext_finish{nullptr};
    TextInput*                          m_rename_input{nullptr};
    wxTimer*                            m_refresh_timer{ nullptr };
    wxScrolledWindow*                   m_sw_print_failed_info{nullptr};
    ScalableBitmap *                    rename_editable{nullptr};
    ScalableBitmap *                    rename_editable_light{nullptr};
    wxStaticBitmap *                    timeimg{nullptr};
    ScalableBitmap *                    print_time{nullptr};
    wxStaticBitmap *                    weightimg{nullptr};
    ScalableBitmap *                    print_weight{nullptr};
    ScalableBitmap *                    ams_mapping_help_icon{nullptr};
    wxStaticBitmap *                    img_use_ams_tip{nullptr};
    wxStaticBitmap *                    img_ams_backup{nullptr};
    ScalableBitmap *                    enable_ams{nullptr};
    ThumbnailData                       m_cur_input_thumbnail_data;
    ThumbnailData                       m_cur_no_light_thumbnail_data;
    ThumbnailData                       m_preview_thumbnail_data;//when ams map change
    std::vector<wxColour>               m_preview_colors_in_thumbnail;
    std::vector<wxColour>               m_cur_colors_in_thumbnail;
    std::vector<bool>                   m_edge_pixels;

    wxPanel*                            m_filament_panel;
    wxPanel*                            m_filament_left_panel;
    wxPanel*                            m_filament_right_panel;

    wxBoxSizer*                         m_filament_panel_sizer;
    wxBoxSizer*                         m_filament_panel_left_sizer;
    wxBoxSizer*                         m_filament_panel_right_sizer;
    wxBoxSizer*                         m_sizer_filament_2extruder;

    wxGridSizer*                        m_sizer_ams_mapping{ nullptr };
    wxGridSizer*                        m_sizer_ams_mapping_left{ nullptr };
    wxGridSizer*                        m_sizer_ams_mapping_right{ nullptr };

public:
    SelectMachineDialog(Plater *plater = nullptr);
    ~SelectMachineDialog();

    void init_bind();
    void init_timer();
    void check_focus(wxWindow* window);
    void show_print_failed_info(bool show, int code = 0, wxString description = wxEmptyString, wxString extra = wxEmptyString);
    void check_fcous_state(wxWindow* window);
    void popup_filament_backup();
    void update_select_layout(MachineObject *obj);
    void prepare_mode(bool refresh_button = true);
    void sending_mode();
    void finish_mode();
	void sync_ams_mapping_result(std::vector<FilamentInfo>& result);
    void prepare(int print_plate_idx);
    void show_status(PrintDialogStatus status, std::vector<wxString> params = std::vector<wxString>());
    void sys_color_changed();
    void reset_timeout();
    void update_user_printer();
    void reset_ams_material();
    void update_show_status();
    // Keeps m_maps_spool_holders, and the mapping onto the spool holders it stands for, up to date.
    void update_spool_holder_mapping(MachineObject* obj_, bool without_ams);
    void update_ams_check(MachineObject* obj);
    void on_rename_click(wxMouseEvent& event);
    void on_rename_enter();
    void update_printer_combobox(wxCommandEvent& event);
    void on_cancel(wxCloseEvent& event);
    void show_errors(wxString& info);
    void on_ok_btn(wxCommandEvent& event);
    void on_worklist_btn(wxCommandEvent& event);
    void Enable_Auto_Refill(bool enable);
    void connect_printer_mqtt();
    void on_send_print();
    void clear_ip_address_config(wxCommandEvent& e);
    void on_refresh(wxCommandEvent& event);
    void on_set_finish_mapping(wxCommandEvent& evt);
    void on_print_job_cancel(wxCommandEvent& evt);
    void set_default();
    void reset_and_sync_ams_list();
    void clone_thumbnail_data();
    void record_edge_pixels_data();
    wxColour adjust_color_for_render(const wxColour& color);
    void final_deal_edge_pixels_data(ThumbnailData& data);
    void updata_thumbnail_data_after_connected_printer();
    void unify_deal_thumbnail_data(ThumbnailData &input_data, ThumbnailData &no_light_data);
    void change_default_normal(int old_filament_id, wxColour temp_ams_color);
    void set_default_normal(const ThumbnailData&);
    void set_default_from_sdcard();
    void update_page_turn_state(bool show);
    void on_timer(wxTimerEvent& event);
    void on_selection_changed(wxCommandEvent& event);
    void update_flow_cali_check(MachineObject* obj);
    void Enable_Refresh_Button(bool en);
    void Enable_Send_Button(bool en);
    void on_dpi_changed(const wxRect& suggested_rect) override;
    void update_user_machine_list();
    void update_lan_machine_list();
    void stripWhiteSpace(std::string& str);
    void update_ams_status_msg(wxString msg, bool is_warning = false);
    void update_priner_status_msg(wxString msg, bool is_warning = false);
    void update_print_status_msg(wxString msg, bool is_warning = false, bool is_printer = true);
    void update_print_error_info(int code, std::string msg, std::string extra);
    void set_flow_calibration_state(bool state, bool show_tips = true);
    bool has_timelapse_warning();
    void update_timelapse_enable_status();
    bool is_same_printer_model();
    bool is_blocking_printing(MachineObject* obj_);
    // tag_nozzle_diameter / printer_nozzle_diameter: the preset's and the printer's diameter of the
    // first used extruder that differs. A diameter the printer has not reported counts as a match.
    bool is_same_nozzle_diameters(float& tag_nozzle_diameter, float& printer_nozzle_diameter) const;
    bool is_same_nozzle_type(const Extder& extruder, std::string& filament_type) const;
    bool has_tips(MachineObject* obj);
    bool is_timeout();
    int  update_print_required_data(Slic3r::DynamicPrintConfig config, Slic3r::Model model, Slic3r::PlateDataPtrs plate_data_list, std::string file_name, std::string file_path);
    void set_print_type(PrintFromType type) {m_print_type = type;};
    bool Show(bool show);
    bool do_ams_mapping(MachineObject* obj_);
    /* Two-extruder Bambu jobs (H2D/H2D Pro/H2C): the sliced filament -> extruder map of the plate
     * being sent (1 = left, 2 = right), empty for any other job; the printer profile's
     * physical_extruder_map; and the filaments whose mapped AMS tray feeds the other extruder. */
    std::vector<int> sliced_filament_map() const;
    std::vector<int> printer_physical_extruder_map() const;
    // Physical extruder the sliced plate prints this filament with; -1 on a one-extruder job.
    int filament_physical_extruder(int filament_id) const;
    std::vector<int> filaments_mapped_to_wrong_extruder(MachineObject* obj_) const;
    bool get_ams_mapping_result(std::string& mapping_array_str, std::string& mapping_array_str2, std::string& ams_mapping_info);
    bool build_nozzles_info(std::string& nozzles_info);
    /* Ultra (dual-nozzle): BambuStudio's DevNozzleMappingCtrl::CtrlGetAutoNozzleMappingV0/V1
     * equivalent. Fills `request` with the get_auto_nozzle_mapping command JSON; empty when
     * the handshake does not apply (single-nozzle, no slicing data, left-nozzle-only job). */
    bool build_nozzle_mapping_request(std::string& request);
    /* 0 = not needed / answered with a mapping, 1 = waiting for the answer, 2 = the printer refused
     * (reason filled), 3 = no answer within the timeout. Publishes the request once per printer
     * and request content, like BambuStudio's CheckErrorSyncNozzleMappingResultV0
     * (SelectMachine.cpp:6111-6192). None of them blocks Send: the network agent asks again while
     * sending and sends without "nozzle_mapping" when the printer refuses. */
    int  check_nozzle_mapping(MachineObject* obj_, wxString& reason);
    /* Shows or hides the "Change filament arrangement..." link for this status. */
    void show_nozzle_mapping_note(PrintDialogStatus status);
    /* Closes the dialog and reopens the pre-slice filament arrangement for this plate. */
    void on_change_arrangement();
    /* The plate's confirmed trays (pre-slice confirmation) as the initial AMS mapping, where each
     * tray is still loaded and feeds the extruder the plate was sliced for. */
    void apply_confirmed_trays(MachineObject* obj_);

    std::string get_print_status_info(PrintDialogStatus status);

    PrintFromType get_print_type() {return m_print_type;};
    wxString    format_steel_name(NozzleType type);
    wxString    format_text(wxString &m_msg);
    wxWindow*   create_ams_checkbox(wxString title, wxWindow* parent, wxString tooltip);
    wxWindow*   create_item_checkbox(wxString title, wxWindow* parent, wxString tooltip, std::string param);
    wxImage *   LoadImageFromBlob(const unsigned char *data, int size);
    PrintDialogStatus  get_status() { return m_print_status; }
    std::vector<std::string> sort_string(std::vector<std::string> strArray);
};

}} // namespace Slic3r::GUI

#endif
