#ifndef slic3r_DeviceManager_hpp_
#define slic3r_DeviceManager_hpp_

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <vector>
#include <string>
#include <memory>
#include <chrono>
#include <boost/thread.hpp>
#include <boost/nowide/fstream.hpp>
#include "nlohmann/json.hpp"
#include "libslic3r/ProjectTask.hpp"
#include "slic3r/Utils/json_diff.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "boost/bimap/bimap.hpp"
#include "CameraPopup.hpp"
#include "LanReconnectLadder.hpp"
#include "LanAccessCodeWatch.hpp"
#include "BambuCloudWatch.hpp"
#include "FirstRequestGate.hpp"
#include "SsdpConnectType.hpp"
#include "BindListRefresh.hpp"
#include "AmsDrying.hpp"
#include "AmsTypes.hpp"
#include "PrintErrorCommands.hpp"
#include "BambuFans.hpp"
#include "BirdsEyeCamera.hpp"
#include "NozzleInfo.hpp"
#include "libslic3r/calib.hpp"
#include "libslic3r/Utils.hpp"
#define USE_LOCAL_SOCKET_BIND 0

#define DISCONNECT_TIMEOUT      30000.f     // milliseconds
#define PUSHINFO_TIMEOUT        15000.f     // milliseconds
#define TIMEOUT_FOR_STRAT       20000.f     // milliseconds
#define TIMEOUT_FOR_KEEPALIVE   5* 60 * 1000.f     // milliseconds
#define REQUEST_PUSH_MIN_TIME   3000.f     // milliseconds
#define REQUEST_START_MIN_TIME  15000.f     // milliseconds
#define EXTRUSION_OMIT_TIME     20000.f     // milliseconds
#define HOLD_TIMEOUT            10000.f     // milliseconds

#define FILAMENT_MAX_TEMP       300
#define FILAMENT_DEF_TEMP       220
#define FILAMENT_MIN_TEMP       120
#define BED_TEMP_LIMIT          120

#define HOLD_COUNT_MAX          3
#define HOLD_COUNT_CAMERA       6
#define GET_VERSION_RETRYS      10
#define RETRY_INTERNAL          2000

#define MAIN_NOZZLE_ID          0

#define VIRTUAL_TRAY_ID         254
#define START_SEQ_ID            20000
#define END_SEQ_ID              30000

inline int correct_filament_temperature(int filament_temp)
{
    int temp = std::min(filament_temp, FILAMENT_MAX_TEMP);
    temp     = std::max(temp, FILAMENT_MIN_TEMP);
    return temp;
}

wxString get_stage_string(int stage);

using namespace nlohmann;

namespace Slic3r {

struct BBLocalMachine;
class SecondaryCheckDialog;
// The window MachineObject opens for a command the printer refused. Only the pointer is needed
// here; ReleaseNote.hpp includes this header, so naming the type is all that can be done.
namespace GUI { class PrintErrorDialog; }
enum PrinterArch {
    ARCH_CORE_XY,
    ARCH_I3,
};

enum PrinterSeries {
    SERIES_X1 = 0,
    SERIES_P1P,
    SERIES_UNKNOWN,
};

enum PrinterFunction {
    FUNC_MAX
};


enum PrintingSpeedLevel {
    SPEED_LEVEL_INVALID = 0,
    SPEED_LEVEL_SILENCE = 1,
    SPEED_LEVEL_NORMAL = 2,
    SPEED_LEVEL_RAPID = 3,
    SPEED_LEVEL_RAMPAGE = 4,
    SPEED_LEVEL_COUNT
};

class NetworkAgent;


enum AmsRfidState {
    AMS_RFID_INIT,
    AMS_RFID_LOADING,
    AMS_REID_DONE,
};

enum AmsStep {
    AMS_STEP_INIT,
    AMS_STEP_HEAT_EXTRUDER,
    AMS_STEP_LOADING,
    AMS_STEP_COMPLETED,
};

enum AmsRoadPosition {
    AMS_ROAD_POSITION_TRAY,     // filament at tray
    AMS_ROAD_POSITION_TUBE,     // filament at tube
    AMS_ROAD_POSITION_HOTEND,   // filament at hotend
};

enum AmsStatusMain {
    AMS_STATUS_MAIN_IDLE                = 0x00,
    AMS_STATUS_MAIN_FILAMENT_CHANGE     = 0x01,
    AMS_STATUS_MAIN_RFID_IDENTIFYING    = 0x02,
    AMS_STATUS_MAIN_ASSIST              = 0x03,
    AMS_STATUS_MAIN_CALIBRATION         = 0x04,
    AMS_STATUS_MAIN_SELF_CHECK          = 0x10,
    AMS_STATUS_MAIN_DEBUG               = 0x20,
    AMS_STATUS_MAIN_UNKNOWN             = 0xFF,
};

enum AmsRfidStatus {
    AMS_RFID_IDLE           = 0,
    AMS_RFID_READING        = 1,
    AMS_RFID_GCODE_TRANS    = 2,
    AMS_RFID_GCODE_RUNNING  = 3,
    AMS_RFID_ASSITANT       = 4,
    AMS_RFID_SWITCH_FILAMENT= 5,
    AMS_RFID_HAS_FILAMENT   = 6
};

enum AmsOptionType {
    AMS_OP_STARTUP_READ,
    AMS_OP_TRAY_READ,
    AMS_OP_CALIBRATE_REMAIN
};

enum ManualPaCaliMethod {
    PA_LINE = 0,
    PA_PATTERN,
};


struct AmsSlot
{
    std::string ams_id;
    std::string slot_id;
};

struct Nozzle
{
    int   id;
    NozzleType      nozzle_type;       // 0-stainless_steel 1-hardened_steel
    float diameter = {0.4f}; // 0-0.2mm  1-0.4mm 2-0.6 mm3-0.8mm
    bool  diameter_reported{true}; // false: the report named no size and diameter is the 0.4 stand-in
    int   max_temp = 0;
    int   wear = 0;
    NozzleVolumeType nozzle_flow{NozzleVolumeType::nvtStandard}; // Ultra: Standard / High Flow
    // Dual-nozzle sync (BambuStudio DevNozzleSystemParser::ParseV2_0, DevNozzleSystem.cpp:772-806):
    // the exact flow type ('S' Standard, 'H' High Flow, 'U' TPU High Flow, 'E' E3D High Flow),
    // the status bits ("stat"; bits 1-2 == 0 is DevNozzle::IsNormal), and what was last printed
    // with it. id is the raw report id: 0/1 = extruder nozzle, 0x10 + n = rack slot n (H2C).
    NozzleVolumeType volume_exact{NozzleVolumeType::nvtStandard};
    int              stat{0};
    std::string      fila_id;
    std::string      color_m;
    // H3C rack nozzle temperature ("temp", "stat" bits 3-4; GUI::BambuRackTemps). Read-only.
    int              temp{0};
    int              target_temp{0};
    bool             has_temp{false}; // "temp" was reported
    int              temp_state{-1};  // 0 idle / 1 heating / 2 keeping / 3 cooling, -1 = no "stat"
    int              addr_id{-1}; // rack position 0..8 (H3C), -1 = not reported
    int              snow{-1};    // slot feeding it now: ams_id << 8 | slot_id, -1 = not reported
    bool             exist{true}; // its bit in device.nozzle.exist (bit n = report id n); true when not reported
    bool on_rack() const { return ((id >> 4) & 0xF) == 1; }
    bool is_normal() const { return ((stat >> 1) & 0x3) == 0; }
};

struct NozzleData
{
    int extder_exist;  //0- none exist 1-exist
    int cut_exist;
    int state; //0-idle 1-checking
    std::vector<Nozzle> nozzles;
};

struct Extder
{
    int id{0}; // 0-right 1-left (initialised: the default extruder pushed when none is reported is the main one)

    int ext_has_filament{0};
    int buffer_has_filament{0};
    int nozzle_exist{0};

    std::vector<int> filam_bak;// the refill filam

    int  temp{0};
    int target_temp{0};

    AmsSlot spre; // tray_pre
    AmsSlot snow; // tray_now
    AmsSlot star; // tray_tar
    int     ams_stat{0};

    int rfid_stat{0};

    int nozzle_id;        // nozzle id now
    int target_nozzle_id; // target nozzle id

    //current nozzle
    NozzleType     current_nozzle_type{NozzleType::ntUndefine};            // 0-hardened_steel 1-stainless_steel
    // 0 = unknown until the printer reports it (Orca #12814; NozzleInfo.hpp). Was 0.4, which made a
    // printer that never reports its nozzle look like a 0.4 mm one.
    float current_nozzle_diameter = {0.0f};
    // Ultra: reported nozzle flow variant (nvtStandard=Standard, nvtBigTraffic=High Flow),
    // used to auto-match the sliced nozzle_volume_type to the installed nozzle.
    NozzleVolumeType current_nozzle_flow{NozzleVolumeType::nvtStandard};
};

struct ExtderData
{
    int current_extder_id{0};
    int target_extder_id{0};
    int total_extder_count {0};
    std::vector<Extder> extders;
};

struct RatingInfo {
    bool        request_successful;
    int         http_code;
    int         rating_id;
    int         start_count;
    bool        success_printed;
    std::string content;
    std::vector<std::string>  image_url_paths;
};

class AmsTray {
public:
    AmsTray(std::string tray_id) {
        is_bbl          = false;
        id              = tray_id;
        road_position   = AMS_ROAD_POSITION_TRAY;
        step_state      = AMS_STEP_INIT;
        rfid_state      = AMS_RFID_INIT;
    }

    static int hex_digit_to_int(const char c)
    {
        return (c >= '0' && c <= '9') ? int(c - '0') : (c >= 'A' && c <= 'F') ? int(c - 'A') + 10 : (c >= 'a' && c <= 'f') ? int(c - 'a') + 10 : -1;
    }

    static wxColour decode_color(const std::string &color)
    {
        std::array<int, 4> ret = {0, 0, 0, 0};
        const char *       c   = color.data();
        if (color.size() == 8) {
            for (size_t j = 0; j < 4; ++j) {
                int digit1 = hex_digit_to_int(*c++);
                int digit2 = hex_digit_to_int(*c++);
                if (digit1 == -1 || digit2 == -1) break;
                ret[j] = float(digit1 * 16 + digit2);
            }
        } else {
            return wxColour(255, 255, 255, 255);
        }
        return wxColour(ret[0], ret[1], ret[2], ret[3]);
    }

    bool operator==(AmsTray const &o) const
    {
        return id == o.id && type == o.type && filament_setting_id == o.filament_setting_id && color == o.color;
    }
    bool operator!=(AmsTray const &o) const { return !operator==(o); }

    std::string     id;
    std::string     tag_uid;     // tag_uid
    std::string     setting_id;  // tray_info_idx
    std::string     filament_setting_id;    // setting_id
    std::string     type;
    std::string     sub_brands;
    std::string     color;
    std::vector<std::string> cols;
    std::string     weight;
    std::string     diameter;
    std::string     temp;
    std::string     time;
    std::string     bed_temp_type;
    std::string     bed_temp;
    std::string     nozzle_temp_max;
    std::string     nozzle_temp_min;
    std::string     xcam_info;
    std::string     uuid;
    int             ctype = 0;
    float           k = 0.0f;       // k range: 0 ~ 0.5
    float           n = 0.0f;       // k range: 0.6 ~ 2.0
    int             cali_idx = 0;

    wxColour        wx_color;
    bool            is_bbl;
    bool            is_exists = false;
    int             hold_count = 0;
    int             remain = 0;         // filament remain: 0 ~ 100
    int             remain_g = -1;      // grams left as the printer counts them, -1 = not reported
    int             state = -1;         // the tray's "state" (H3C: 27 loaded, 160 empty), -1 = not reported

    AmsRoadPosition road_position;
    AmsStep         step_state;
    AmsRfidState    rfid_state;

    void set_hold_count() { hold_count = HOLD_COUNT_MAX; }
    void update_color_from_str(std::string color);
    wxColour get_color();

    void reset();

    bool is_tray_info_ready();
    bool is_unset_third_filament();
    std::string get_display_filament_type();
    std::string get_filament_type();
};

#define INVALID_AMS_TEMPERATURE std::numeric_limits<float>::min()

class Ams
{
public:
    Ams(std::string ams_id, int nozzle_id, int type_id)
    {
        id     = ams_id;
        nozzle = nozzle_id;
        type   = type_id;
    }
    std::string                      id;
    int                              left_dry_time       = 0;
    int                              humidity            = 5;
    int                              humidity_raw        = -1;                      // the percentage, -1 means invalid. eg. 100 means 100%
    float                            current_temperature = INVALID_AMS_TEMPERATURE; // the temperature
    bool                             startup_read_opt{true};
    bool                             tray_read_opt{false};
    bool                             is_exists{false};
    std::map<std::string, AmsTray *> trayList;

    int nozzle;
    int type{1}; // GUI::AmsTypes: 0 dummy, 1 AMS, 2 AMS Lite, 3 AMS 2 Pro, 4 AMS HT, 5 AMS Lite (N9), 6 AMS 3H, 7 AMS 3P
    // Remote drying state (AMS 2 Pro / AMS HT): info bits 4-7/18-23, dry_setting, dry_sf_reason.
    GUI::AmsDrying::DryState dry;

    // The drying zones of an AMS 3H (zone_info[]): each has its own slots, humidity and temperature,
    // and the unit itself reports neither (Bambu Studio DevAms::DevAmsZone).
    struct Zone
    {
        int              id{-1};
        std::vector<int> slots;
        int              humidity{-1};     // level 1..5, larger is drier; -1 = not reported
        int              humidity_raw{-1}; // percent, -1 = not reported
        float            temperature{INVALID_AMS_TEMPERATURE};
        int              left_dry_time{0};
    };
    std::vector<Zone> zones;

    bool is_rack() const { return GUI::AmsTypes::is_rack_ams(type); }
};

enum PrinterFirmwareType {
    FIRMWARE_TYPE_ENGINEER = 0,
    FIRMWARE_TYPE_PRODUCTION,
    FIRMEARE_TYPE_UKNOWN,
};


class FirmwareInfo
{
public:
    std::string module_type;    // ota or ams
    std::string version;
    std::string url;
    std::string name;
    std::string description;
};

enum ModuleID {
    MODULE_UKNOWN       = 0x00,
    MODULE_01           = 0x01,
    MODULE_02           = 0x02,
    MODULE_MC           = 0x03,
    MODULE_04           = 0x04,
    MODULE_MAINBOARD    = 0x05,
    MODULE_06           = 0x06,
    MODULE_AMS          = 0x07,
    MODULE_TH           = 0x08,
    MODULE_09           = 0x09,
    MODULE_10           = 0x0A,
    MODULE_11           = 0x0B,
    MODULE_XCAM         = 0x0C,
    MODULE_13           = 0x0D,
    MODULE_14           = 0x0E,
    MODULE_15           = 0x0F,
    MODULE_MAX          = 0x10
};

enum HMSMessageLevel {
    HMS_UNKNOWN = 0,
    HMS_FATAL   = 1,
    HMS_SERIOUS = 2,
    HMS_COMMON  = 3,
    HMS_INFO    = 4,
    HMS_MSG_LEVEL_MAX,
};

class HMSItem
{
public:
    ModuleID        module_id;
    unsigned        module_num;
    unsigned        part_id;
    unsigned        reserved;
    HMSMessageLevel msg_level = HMS_UNKNOWN;
    int             msg_code = 0;
    bool            already_read = false;
    bool parse_hms_info(unsigned attr, unsigned code);
    std::string get_long_error_code();

    static wxString get_module_name(ModuleID module_id);
    static wxString get_hms_msg_level_str(HMSMessageLevel level);
};


#define UpgradeNoError          0
#define UpgradeDownloadFailed   -1
#define UpgradeVerfifyFailed    -2
#define UpgradeFlashFailed      -3
#define UpgradePrinting         -4

// calc distance map
class Preset;
class MachineObject
{
private:
    NetworkAgent *       m_agent{nullptr};
    std::shared_ptr<int> m_token = std::make_shared<int>(1);

    bool check_valid_ip();
    void _parse_print_option_ack(int option);

    std::string access_code;
    std::string user_access_code;

    // type, time stamp, delay
    std::vector<std::tuple<std::string, uint64_t, uint64_t>> message_delay;

public:

    enum LIGHT_EFFECT {
        LIGHT_EFFECT_ON,
        LIGHT_EFFECT_OFF,
        LIGHT_EFFECT_FLASHING,
        LIGHT_EFFECT_UNKOWN,
    };

    enum FanType {
        COOLING_FAN = 1,
        BIG_COOLING_FAN = 2,
        CHAMBER_FAN = 3,
    };

    enum UpgradingDisplayState {
        UpgradingUnavaliable = 0,
        UpgradingAvaliable = 1,
        UpgradingInProgress = 2,
        UpgradingFinished = 3
    };

    enum ExtruderAxisStatus {
        LOAD = 0,
        UNLOAD =1,
        STATUS_NUMS = 2
    };
    enum ExtruderAxisStatus extruder_axis_status = LOAD;

    enum PrintOption {
        PRINT_OP_AUTO_RECOVERY = 0,
        PRINT_OP_MAX,
    };

    class ModuleVersionInfo
    {
    public:
        std::string name;
        wxString    product_name;
        std::string sn;
        std::string hw_ver;
        std::string sw_ver;
        std::string sw_new_ver;
        int         firmware_status;
        ModuleVersionInfo() :firmware_status(0) {

        };

    public:
        bool isValid() const { return !sn.empty(); }
        bool isAirPump() const { return product_name.Contains("Air Pump"); }
        bool isLaszer() const { return product_name.Contains("Laser"); }
        bool isCuttingModule() const { return product_name.Contains("Cutting Module"); }
    };

    enum SdcardState {
        NO_SDCARD = 0,
        HAS_SDCARD_NORMAL = 1,
        HAS_SDCARD_ABNORMAL = 2,
        HAS_SDCARD_READONLY = 3,
        SDCARD_STATE_NUM = 4
    };

    enum ActiveState {
        NotActive,
        Active,
        UpdateToDate
    };

    class ExtrusionRatioInfo
    {
    public:
        std::string name;
        std::string setting_id;
        float       k = 0.0;
        float       n = 0.0;
    };

    /* static members and functions */
    static inline int m_sequence_id = START_SEQ_ID;
    static std::string parse_printer_type(std::string type_str);
    static std::string get_preset_printer_model_name(std::string printer_type);
    static std::string get_preset_printer_thumbnail_img(std::string printer_type);
    static bool is_bbl_filament(std::string tag_uid);

    typedef std::function<void()> UploadedFn;
    typedef std::function<void(int progress)> UploadProgressFn;
    typedef std::function<void(std::string error)> ErrorFn;
    typedef std::function<void(int result, std::string info)> ResultFn;

    /* properties */
    std::string dev_name;
    std::string dev_ip;
    // The address the printer reports in push_status net.info. Only the camera falls back to it
    // while dev_ip is empty (no SSDP announcement got through); see BambuNetInfo.hpp.
    std::string net_reported_ip;
    std::string dev_id;
    bool        local_use_ssl_for_mqtt { true };
    bool        local_use_ssl_for_ftp { true };
    int         subscribe_counter{3};
    std::string dev_connection_type;    /* lan | cloud */
    std::string connection_type() { return dev_connection_type; }
    std::string dev_connection_name;    /* lan | eth */
    void set_dev_ip(std::string ip) {dev_ip = ip;}
    std::string get_ftp_folder();
    bool has_access_right() const { return !get_access_code().empty(); }
    std::string get_access_code() const;

    void set_access_code(std::string code, bool only_refresh = true);
    void set_user_access_code(std::string code, bool only_refresh = true);
    void erase_user_access_code();
    std::string get_user_access_code() const;
    bool is_lan_mode_printer() const;

    //PRINTER_TYPE printer_type = PRINTER_3DPrinter_UKNOWN;
    std::string printer_type;       /* model_id */
    PrinterSeries get_printer_series() const;
    PrinterArch get_printer_arch() const;
    std::string get_printer_ams_type() const;
    bool        get_printer_is_enclosed() const;

    void reload_printer_settings();

    std::string printer_thumbnail_img;
    std::string monitor_upgrade_printer_img;

    wxString get_printer_type_display_str();
    std::string get_printer_thumbnail_img_str();

    std::string product_name;       // set by iot service, get /user/print

    std::string bind_user_name;
    std::string bind_user_id;
    std::string bind_state;     /* free | occupied */
    std::string bind_sec_link;
    std::string bind_ssdp_version;
    bool is_avaliable() { return bind_state == "free"; }
    time_t last_alive;
    bool m_is_online;
    bool m_lan_mode_connection_state{false};
    bool m_set_ctt_dlg{ false };
    void set_lan_mode_connection_state(bool state) {m_lan_mode_connection_state = state;};
    bool get_lan_mode_connection_state() {return m_lan_mode_connection_state;};
    // What the network plug-in last said about this printer's LAN MQTT session: true after
    // on_local_connect(Ok), false after any other status, when a new dial starts, and when a
    // publish finds no session. Unlike m_lan_mode_connection_state ("a connect is in flight",
    // cleared by every callback) it stays true while the session is up, which is what lets the
    // reconnect tick tell a quiet printer from a dropped one (LanReconnectLadder::lan_tick_step).
    bool m_lan_session_up{false};
    void set_lan_session_up(bool up) { m_lan_session_up = up; }
    bool lan_session_up() const { return m_lan_session_up; }
    // The first request after a selection (FirstRequestGate.hpp): a status request made while the
    // session this selection started is still being dialled is held - the connected callback asks
    // for the same report - and each connect logs one line when the session is up and one when the
    // first status report lands, in milliseconds from the selection.
    // Any other command published while the session is dialled waits in the gate (publish_json):
    // it goes out as soon as the session is up (note_session_up, whichever event reports it), or is
    // reported as not sent when the session fails, the hold runs out or a new selection replaces it.
    FirstRequestGate::SelectionGate m_gate;
    // A selection or a re-dial started. `session_already_up`: the session it needs is up (a cloud
    // printer while the cloud session is connected).
    void note_selected(bool session_already_up);
    // The plug-in reported this printer's session up (`kind`: "LAN" / "cloud") - this also sends
    // whatever was held for it - or failed / lost.
    void note_session_up(const char* kind);
    void note_session_down();
    // The plug-in reported this printer's LAN dial failed. True: it is the selection's first
    // refusal, held requests stay held and lan_reconnect_tick dials again at m_redial_at. False:
    // the session is reported down (note_session_down).
    bool note_dial_failed();
    // connect() is dialling the printer: arms the gate when no selection did (FirstRequestGate.hpp
    // SelectionGate::dial_started).
    void note_dial_started();
    // connect(..., session_up = true): the printer's LAN session is already up (a re-selection
    // that keeps it). Does not arm the gate (SelectionGate::dial_on_live_session).
    void note_dial_on_live_session();
    bool m_redial_due { false };
    std::chrono::steady_clock::time_point m_redial_at {};
    // True (and logged) when the status request `what` is to be held back for the session.
    bool hold_status_request(const char* what);
    void note_status_received();
    void report_not_sent(const FirstRequestGate::SelectionGate::Dropped& d);
    void send_held(const std::vector<FirstRequestGate::HeldCommand>& held);
    // Ultra: whether a report carrying the AMS / external spools has been parsed in full for this
    // printer, and when DeviceManager::full_report_tick last asked it for one (see there).
    bool m_full_report_seen{false};
    std::chrono::steady_clock::time_point m_full_report_asked{};
    void set_ctt_dlg( wxString text);
    int  parse_msg_count = 0;
    int  keep_alive_count = 0;
    std::chrono::system_clock::time_point   last_update_time;   /* last received print data from machine */
    std::chrono::system_clock::time_point   last_utc_time;   /* last received print data from machine */
    std::chrono::system_clock::time_point   last_keep_alive;    /* last received print data from machine */
    std::chrono::system_clock::time_point   last_push_time;     /* last received print push from machine */
    std::chrono::system_clock::time_point   last_request_push;  /* last received print push from machine */
    std::chrono::system_clock::time_point   last_request_start; /* last received print push from machine */

    int m_active_state = 0; // 0 - not active, 1 - active, 2 - update-to-date
    bool is_tunnel_mqtt = false;

    /* ams properties */
    std::map<std::string, Ams*> amsList;    // key: ams[id], start with 0
    // 64-bit like BambuStudio's (DeviceManager.hpp, "[N10] support N10"): the H3C's AMS 3H reports its
    // nine slots as tray bits 28..36, past a 32-bit long (MSVC), and stol threw on them.
    long long ams_exist_bits = 0;
    long long tray_exist_bits = 0;
    long long tray_is_bbl_bits = 0;
    long long tray_read_done_bits = 0;
    long long tray_reading_bits = 0;
    int   ams_rfid_status = 0;
    bool  ams_insert_flag { false };
    bool  ams_power_on_flag { false };
    bool  ams_calibrate_remain_flag { false };
    bool  ams_auto_switch_filament_flag  { false };
    bool  ams_air_print_status { false };
    bool  ams_support_virtual_tray { true };
    int   ams_user_setting_hold_count = 0;
    AmsStatusMain ams_status_main;
    int   ams_status_sub;
    int   ams_version = 0;
    std::string m_ams_id;           // local ams  : "0" ~ "3"
    std::string m_tray_id;          // local tray id : "0" ~ "3"
    std::string m_tray_now;         // tray_now : "0" ~ "15" or "254", "255"
    std::string m_tray_tar;         // tray_tar : "0" ~ "15" or "255"

    int extrusion_cali_hold_count = 0;
    std::chrono::system_clock::time_point last_extrusion_cali_start_time;
    int extrusion_cali_set_tray_id = -1;
    std::chrono::system_clock::time_point extrusion_cali_set_hold_start;
    std::string  extrusion_cali_filament_name;

    bool is_in_extrusion_cali();
    bool is_extrusion_cali_finished();
    void _parse_tray_now(std::string tray_now);
    bool is_filament_move() { return atoi(m_tray_now.c_str()) == 255 ? false : true; };
    bool    is_ams_need_update;

    inline bool is_ams_unload() { return m_tray_tar.compare("255") == 0; }
    Ams*     get_curr_Ams();
    AmsTray* get_curr_tray();
    AmsTray *get_ams_tray(std::string ams_id, std::string tray_id);
    // parse amsStatusMain and ams_status_sub
    void _parse_ams_status(int ams_status);
    bool has_ams() { return ams_exist_bits != 0; }
    bool can_unload_filament();
    bool is_support_ams_mapping();

    void get_ams_colors(std::vector<wxColour>& ams_colors);
    /* only_physical_extruder >= 0 restricts the candidate trays to AMS units feeding that physical
     * extruder (Ams::nozzle), as BambuStudio's per-extruder mapping does on two-extruder machines:
     * a filament sliced for one extruder can only be fed from an AMS connected to it. */
    int ams_filament_mapping(std::vector<FilamentInfo> filaments, std::vector<FilamentInfo> &result, std::vector<int> exclude_id = std::vector<int>(),
                             int only_physical_extruder = -1);
    bool is_valid_mapping_result(std::vector<FilamentInfo>& result, bool check_empty_slot = false);
    // exceed index start with 0
    bool is_mapping_exceed_filament(std::vector<FilamentInfo>& result, int &exceed_index);
    void reset_mapping_result(std::vector<FilamentInfo>& result);
    bool is_main_extruder_on_left() const;
    bool is_multi_extruders() const;

    /*online*/
    bool   online_rfid;
    bool   online_ahb;
    int    online_version = -1;
    int    last_online_version = -1;

    /* temperature */
    //float  nozzle_temp;
    //float  nozzle_temp_target;
    float  bed_temp;
    float  bed_temp_target;
    float  chamber_temp;
    float  chamber_temp_target;
    float  frame_temp;

    /* cooling */
    int     heatbreak_fan_speed = 0;
    int     cooling_fan_speed = 0;
    int     big_fan1_speed = 0;
    int     big_fan2_speed = 0;
    uint32_t fan_gear       = 0;
    // The new-protocol device.airduct fans (H2 series), in percent; -1 per fan when not reported.
    // When present they override the classic 0..255 values above (BambuFans.hpp).
    GUI::BambuFans::AirductFans m_airduct_fans;
    bool has_aux_fan() const { return is_support_aux_fan || m_airduct_fans.aux >= 0; }
    bool has_chamber_fan() const { return is_support_chamber_fan || m_airduct_fans.chamber >= 0; }

    /* signals */
    std::string wifi_signal;
    std::string link_th;
    std::string link_ams;
    bool        network_wired { false };

    /* lights */
    LIGHT_EFFECT chamber_light;
    LIGHT_EFFECT work_light;
    // The H2 series has a second chamber light (lights_report node "chamber_light2"); a toggle has
    // to reach both (ChamberLights.hpp).
    LIGHT_EFFECT chamber_light2 { LIGHT_EFFECT_UNKOWN };
    bool         chamber_light2_reported { false };
    bool         has_two_chamber_lights() const;
    // What the light switch shows: the chamber light, or on when either of the H2's two is.
    LIGHT_EFFECT chamber_light_state() const;
    std::string light_effect_str(LIGHT_EFFECT effect);
    LIGHT_EFFECT light_effect_parse(std::string effect_str);

    /* upgrade */
    bool upgrade_force_upgrade { false };
    bool upgrade_new_version { false };
    bool upgrade_consistency_request { false };
    int upgrade_display_state = 0;           // 0 : upgrade unavailable, 1: upgrade idle, 2: upgrading, 3: upgrade_finished
    int upgrade_display_hold_count = 0;
    PrinterFirmwareType       firmware_type; // engineer|production
    PrinterFirmwareType       lifecycle { PrinterFirmwareType::FIRMWARE_TYPE_PRODUCTION };
    std::string upgrade_progress;
    std::string upgrade_message;
    std::string upgrade_status;
    std::string upgrade_module;
    std::string ams_new_version_number;
    std::string ota_new_version_number;
    std::string ahb_new_version_number;
    int get_version_retry = 0;

    ModuleVersionInfo air_pump_version_info;
    ModuleVersionInfo laser_version_info;
    ModuleVersionInfo cutting_module_version_info;
    std::map<std::string, ModuleVersionInfo> module_vers;
    std::map<std::string, ModuleVersionInfo> new_ver_list;
    std::map<std::string, ExtrusionRatioInfo> extrusion_ratio_map;
    bool    m_new_ver_list_exist = false;
    int upgrade_err_code = 0;
    std::vector<FirmwareInfo> firmware_list;

    std::string get_firmware_type_str();
    std::string get_lifecycle_type_str();
    bool is_in_upgrading();
    bool is_upgrading_avalable();
    int get_upgrade_percent();
    std::string get_ota_version();
    bool check_version_valid();
    wxString get_upgrade_result_str(int upgrade_err_code);
    // key: ams_id start as 0,1,2,3
    std::map<int, ModuleVersionInfo> get_ams_version();
    void store_version_info(const ModuleVersionInfo& info);

    /* printing */
    std::string print_type;
    float   nozzle { 0.0f };        // default is 0.0f as initial value
    bool    is_220V_voltage { false };

    int     mc_print_stage;
    int     mc_print_sub_stage;
    int     mc_print_error_code;
    int     mc_print_line_number;
    int     mc_print_percent;       /* left print progess in percent */
    int     mc_left_time;           /* left time in seconds */
    int     last_mc_print_stage;
    int     home_flag;
    int     hw_switch_state;
    bool    is_system_printing();
    int     print_error;

    // ---- the command-error path ----
    //
    // A printer that refuses a command the slicer sent answers on the "print" topic with the
    // command's own sequence id plus an "err_code", and - when the error is one the person can
    // answer - an "err_index" and the fields that name the command to re-send. That whole object
    // is the "action_json" blob: PrintErrorCommands' build_ack_proceed / build_dont_remind_next_time
    // are built out of it, and without it neither command exists to send.
    //
    // It is stored here rather than only handed to the dialog because the dialog is a desktop
    // window and the hub and app need the same two buttons. Kept with the code it arrived with, so
    // a blob can never be answered against a different error than the one that produced it.
    //
    // A command error's code is its own: the printer refusing a command does not have to be
    // reporting it as `print_error` as well, and upstream's dialog tracks the two separately for
    // exactly that reason. That is why the code is stored beside the blob rather than inferred.
    int              m_command_error_code { 0 };      // the err_code the blob belongs to, 0 when none
    nlohmann::json   m_command_error_action_json;      // null unless the reply carried an err_index

    // The blob, whatever error it came for, for the desktop dialog that is showing that very code.
    const nlohmann::json& get_command_error_action_json() const { return m_command_error_action_json; }
    bool has_command_error_action_json() const { return !m_command_error_action_json.is_null(); }

    // The blob as the REMOTE surfaces may use it: only when it belongs to the code the printer is
    // reporting as print_error right now, because that is the code those surfaces draw buttons for
    // and name in their requests. A refused command that left print_error alone is answerable at
    // the desktop dialog it opened and nowhere else - the hub has no way to name it, and arming
    // Proceed there would answer the wrong error.
    bool has_remote_command_error_action_json() const
    {
        return has_command_error_action_json() && m_command_error_code != 0 &&
               m_command_error_code == print_error;
    }
    // Drop a blob whose error is gone. Called wherever print_error is refreshed: a "Proceed" built
    // for a refused command must never be answerable against whatever the printer reports next.
    void clear_command_error_action_json()
    {
        m_command_error_code = 0;
        m_command_error_action_json = nlohmann::json();
    }

    // The printer refused a command with `command_err`. Shows the error dialog for it (on the GUI
    // thread, guarded by the object's weak token) and keeps `action_json` for the Proceed /
    // Don't-remind buttons on every surface. Mirrors Bambu Studio's method of the same name.
    // `command` is the refused command's name: only a refused print action (project_file, pause,
    // resume, stop, ...) is offered Stop / Resume Printing; anything else gets OK.
    // `job_id` is the job the refusal names, when the reply carries one; Stop / Resume are only
    // offered for a job the printer itself named.
    void add_command_error_code_dlg(int command_err, const nlohmann::json& action_json = nlohmann::json(),
                                    const std::string& command = std::string(), const std::string& job_id = std::string());

    // What this slicer has published to the printer and is still waiting on an answer for,
    // sequence id -> command name. A reply only counts as a refusal when it answers one of these;
    // see accept_command_refusal. Filled by publish_json.
    GUI::SentCommandTracker          m_sent_commands;
    // A command the network plug-in publishes on our behalf (project_file), whose sequence id we
    // never see. PrintJob calls this just before handing the job over.
    void note_agent_command_sent(const std::string& command);

    // The window this printer's refused commands are shown in.
    //
    // Upstream keeps a set and makes a fresh window per refusal, relying on wxEVT_DESTROY to take
    // each one back out. This fork's PrintErrorDialog::on_hide only hides the window - it is
    // reused, never destroyed, which is why StatusPanel keeps a single m_print_error_dlg - so a
    // set here would only ever grow. One window per printer, re-dressed for each refusal, matches
    // how the Device tab's error dialog already behaves.
    GUI::PrintErrorDialog*           m_command_error_dlg { nullptr };

    // Codes the person has dismissed on this printer during this session, keyed "<dev_id>/<8hex>"
    // exactly as StatusPanel keys its own set. A refused command that keeps being refused would
    // otherwise reopen its window on every retry, which is the thing "don't remind me" is for.
    std::set<std::string>            m_command_error_ignored;
    static std::string command_error_ignore_key(const std::string& dev_id, int print_error);

    int     curr_layer = 0;
    int     total_layers = 0;
    bool    is_support_layer_num { false };
    bool    nozzle_blob_detection_enabled{ false };

    int last_cali_version = -1;
    int cali_version = -1;
    float                      cali_selected_nozzle_dia { 0.0 };
    // 1: record when start calibration in preset page
    // 2: reset when start calibration in start page
    // 3: save tray_id, filament_id, setting_id, and name, nozzle_dia
    std::vector<CaliPresetInfo> selected_cali_preset;
    float                      cache_flow_ratio { 0.0 };
    bool                       cali_finished = true;
    FlowRatioCalibrationType   flow_ratio_calibration_type = FlowRatioCalibrationType::COMPLETE_CALIBRATION;

    ManualPaCaliMethod         manual_pa_cali_method = ManualPaCaliMethod::PA_LINE;
    bool                       has_get_pa_calib_tab{ false };
    bool                       request_tab_from_bbs { false };
    std::vector<PACalibResult> pa_calib_tab;
    bool                       get_pa_calib_result { false };
    std::vector<PACalibResult> pa_calib_results;
    bool                       get_flow_calib_result { false };
    std::vector<FlowRatioCalibResult> flow_ratio_results;
    void reset_pa_cali_history_result()
    {
        has_get_pa_calib_tab = false;
        pa_calib_tab.clear();
    }
    // The PA table (extrusion_cali_get) is asked for once per cali_version (StatusPanel::update_ams).
    bool pa_tab_request_due() const { return last_cali_version != cali_version; }
    // The printer's answer to that request. A failed answer settles the cali_version too: the H3C
    // answers "Cann't find" to the request the panel sends, and asking again on every status push
    // (about once a second, clearing pa_calib_tab each time) never got another answer.
    // has_get_pa_calib_tab stays false after a failure, so the history window does not ask either.
    void note_pa_tab_reply(bool succeeded)
    {
        last_cali_version = cali_version;
        if (succeeded)
            has_get_pa_calib_tab = true;
    }

    void reset_pa_cali_result() {
        get_pa_calib_result = false;
        pa_calib_results.clear();
    }

    void reset_flow_rate_cali_result() {
        get_flow_calib_result = false;
        flow_ratio_results.clear();
    }

    bool check_pa_result_validation(PACalibResult& result);

    std::vector<int> stage_list_info;
    int stage_curr = 0;
    int m_push_count = 0;
    bool calibration_done { false };

    bool is_axis_at_home(std::string axis);

    bool is_filament_at_extruder();

    wxString get_curr_stage();
    // return curr stage index of stage list
    int get_curr_stage_idx();
    bool is_in_calibration();
    bool is_calibration_running();
    bool is_calibration_done();

    void parse_state_changed_event();
    void parse_status(int flag);

    /* printing status */
    std::string print_status;      /* enum string: FINISH, SLICING, RUNNING, PAUSE, INIT, FAILED */
    int queue_number = 0;
    std::string iot_print_status;  /* iot */
    PrintingSpeedLevel printing_speed_lvl;
    int                printing_speed_mag = 100;
    PrintingSpeedLevel _parse_printing_speed_lvl(int lvl);
    int get_bed_temperature_limit();

    /* camera */
    bool has_ipcam { false };
    bool camera_recording { false };
    bool camera_recording_when_printing { false };
    bool camera_timelapse { false };
    int  camera_recording_hold_count = 0;
    int  camera_timelapse_hold_count = 0;
    int  camera_resolution_hold_count = 0;
    std::string camera_resolution            = "";
    std::vector<std::string> camera_resolution_supported;
    bool xcam_first_layer_inspector { false };
    int  xcam_first_layer_hold_count = 0;
    std::string local_rtsp_url;
    std::string tutk_state;
    // BirdsEye camera (BirdsEyeCamera.hpp): ipcam.current_liveview (-1 when the push did not say),
    // ipcam.support_liveview_cams (2+ entries: the printer has a BirdsEye camera), and the per-camera
    // recording lists ipcam.support_record_cams / ipcam.enable_record_cams.
    int              liveview_current_camera { -1 };
    std::vector<int> support_liveview_cams;
    std::vector<int> support_record_cams;
    std::vector<int> enable_record_cams;
    long long        camera_record_cam_ctl_start { 0 }; // time(nullptr) of the last per-camera toggle here
    bool has_birdseye_camera() const { return GUI::BirdsEye::has_birdseye(support_liveview_cams); }
    void apply_ipcam_cameras(const GUI::BirdsEye::IpcamCameras& cams);
    enum LiveviewLocal {
        LVL_None,
        LVL_Disable,
        LVL_Local,
        LVL_Rtsps,
        LVL_Rtsp
    } liveview_local{ LVL_None };
    enum LiveviewRemote {
        LVR_None,
        LVR_Tutk,
        LVR_Agora,
        LVR_TutkAgora
    } liveview_remote{ LVR_None };
    enum FileLocal {
        FL_None,
        FL_Local
    } file_local{ FL_None };
    enum FileRemote {
        FR_None,
        FR_Tutk,
        FR_Agora,
        FR_TutkAgora
    } file_remote{ FR_None };
    bool        file_model_download{false};
    bool        virtual_camera{false};

    int nozzle_setting_hold_count = 0;

    bool xcam_ai_monitoring{ false };
    int  xcam_ai_monitoring_hold_count = 0;
    std::string xcam_ai_monitoring_sensitivity;
    bool xcam_buildplate_marker_detector{ false };
    int  xcam_buildplate_marker_hold_count = 0;
    bool xcam_auto_recovery_step_loss{ false };
    bool xcam_allow_prompt_sound{ false };
    bool xcam_filament_tangle_detect{ false };
    int  xcam_auto_recovery_hold_count = 0;
    int  xcam_prompt_sound_hold_count = 0;
    int  xcam_filament_tangle_detect_count = 0;
    int  ams_print_option_count = 0;

    //supported features
    bool is_support_chamber_edit{false};
    bool is_support_extrusion_cali{false};
    bool is_support_first_layer_inspect{false};
    bool is_support_ai_monitoring {false};
    bool is_support_lidar_calibration {false};
    bool is_support_build_plate_marker_detect{false};
    bool is_support_pa_calibration{false};
    bool is_support_flow_calibration{false};
    bool is_support_auto_flow_calibration{false};
    bool is_support_print_without_sd{false};
    bool is_support_print_all{false};
    bool is_support_send_to_sdcard {false};
    bool is_support_aux_fan {false};
    bool is_support_chamber_fan{false};
    bool is_support_filament_backup{false};
    bool is_support_show_filament_backup{false};
    bool is_support_timelapse{false};
    bool is_support_update_remain{false};
    bool is_support_auto_leveling{false};
    bool is_support_auto_recovery_step_loss{false};
    bool is_support_ams_humidity {false};
    bool is_support_remote_dry {false}; // fun2 bit 5: "ams_filament_drying" is accepted
    bool is_support_print_with_emmc {false}; // fun2 bit 0: the printer can print from its internal storage
    bool is_support_partskip {false}; // fun bit 49: the printer takes "skip_objects" (Part Skip)
    std::vector<int> m_partskip_ids;  // print.s_obj: the identify_ids of the objects the printer has skipped
    int  m_print_plate_idx { -1 };    // print.plate_idx: the 1-based plate the printer runs, when it says
    // Whether a LAN print without a usable card can go to the internal storage: fun2 bit 0 AND an H2
    // series printer or a P2S. LAN sends store the job on internal storage only for these models;
    // others (the P3C among them) upload to the USB drive / card (bambu_lan_internal_storage_print).
    bool can_lan_print_from_internal_storage() const;
    bool is_support_prompt_sound{false};
    bool is_support_filament_tangle_detect{false};
    bool is_support_1080dpi {false};
    bool is_support_cloud_print_only {false};
    bool is_support_command_ams_switch{false};
    bool is_support_mqtt_alive {false};
    bool is_support_tunnel_mqtt{false};
    bool is_support_motor_noise_cali{false};
    bool is_support_wait_sending_finish{false};
    bool is_support_user_preset{false};
    //bool is_support_p1s_plus{false};
    bool is_support_nozzle_blob_detection{false};
    bool is_support_air_print_detection{false};
    bool is_support_filament_setting_inprinting{false};
    bool is_support_agora{false};
    bool is_support_upgrade_kit{false};
    bool is_support_command_homing { false };// fun[32]
    // fun[60]: the printer has a nozzle rack (H2C). BambuStudio sends get_auto_nozzle_mapping only
    // to such printers (DevNozzleRack::IsSupported gates CheckErrorSyncNozzleMappingResultV0/V1).
    bool is_support_nozzle_rack { false };
    // is_support_nozzle_rack, or rack nozzles in the report (older reports without fun[60]).
    bool has_nozzle_rack() const;

    bool installed_upgrade_kit{false};
    int  nozzle_max_temperature = -1;
    int  bed_temperature_limit = -1;

    /* sdcard */
    MachineObject::SdcardState sdcard_state { NO_SDCARD };
    MachineObject::SdcardState get_sdcard_state();

    /* HMS */
    std::vector<HMSItem>    hms_list;

    /* machine mqtt apis */
    // `session_up`: the LAN session to this printer is already up and this call only confirms it
    // (the plug-in's connect_printer is idempotent); the first-request gate is not armed.
    int connect(bool is_anonymous = false, bool use_openssl = true, bool session_up = false);
    int disconnect();

    json_diff print_json;

    /* Project Task and Sub Task */
    std::string  project_id_;
    std::string  profile_id_;
    std::string  task_id_;
    std::string  subtask_id_;
    std::string  job_id_;
    std::string  last_subtask_id_;
    // Ultra: how many times the printer has answered a "project_file" (start print) command with
    // "mqtt message verify failed" - Bambu firmware refusing unsigned commands because LAN Only Mode
    // and Developer Mode are not both on. Written on the GUI thread, read by the send jobs, which
    // compare it before and after a send (BambuSendDiagnosis).
    std::atomic<int> project_file_refusals { 0 };

    // Secured mode (Developer Mode off). Bambu firmware with Authorization Control rejects every
    // control command that is not signed by Bambu, and EdgeSlicer never signs. The push_status
    // field print.fun carries the mode in bit 29 (clear: Developer Mode, set: secured). Unknown
    // until the first report that carries "fun"; unknown is never treated as secured. When no report
    // has carried the bit, a printer's own "mqtt message verify failed" answer stands in for it.
    bool is_secured_mode() const;
    // Why a print-control command ("stop", "resume", ...) cannot be sent to this printer right now:
    // "status_only" (a Bambu Connect printer EdgeSlicer only reads), "secured" (Developer Mode off,
    // unsigned commands rejected), or "" when it can - over LAN or cloud alike. The error dialog asks
    // this to hide a button whose command would be dropped instead of showing one that does nothing.
    std::string print_command_blocker(const std::string& command) const;
    // The same for a `camera` command ("change_liveview_cam_idx", "ipcam_record_set"): the whole
    // camera namespace needs Bambu's signature on a secured printer, so the BirdsEye swap and the
    // per-camera recording switches work only in LAN Only + Developer Mode (design D6).
    std::string camera_command_blocker(const std::string& command) const;
    std::string command_blocker(const std::string& ns, const std::string& command) const;
    void update_secured_mode_from_fun(const std::string& fun);
    // A reply to a command was the printer refusing it as unsigned (err_code 84033543..84033548 /
    // "mqtt message verify failed"). Shows the Developer Mode message once per printer per session.
    void note_unsigned_refusal(const std::string& command, int err_code);
    // For commands the host fires on its own: true when the printer is secured and the command must
    // not be sent (logged once per command per printer, no message to the user).
    bool skip_auto_command_if_secured(const char* what) const;
    // Tells the user why a user-initiated command was not sent (rate limited per printer).
    void show_secured_mode_message(bool once_per_session);
    BBLSliceInfo* slice_info {nullptr};
    boost::thread* get_slice_info_thread { nullptr };
    boost::thread* get_model_task_thread { nullptr };

    bool is_makeworld_subtask();


    int m_plate_index { -1 };
    std::string m_gcode_file;
    int gcode_file_prepare_percent = 0;
    BBLSubTask* subtask_;
    BBLModelTask *model_task { nullptr };
    RatingInfo*  rating_info { nullptr };
    int           request_model_result             = 0;
    bool          get_model_mall_result_need_retry = false;

    std::string obj_subtask_id;     // subtask_id == 0 for sdcard
    std::string subtask_name;
    bool is_sdcard_printing();
    bool is_timelapse();
    bool is_recording_enable();
    bool is_recording();


    int get_liveview_remote();
    int get_file_remote();

    MachineObject(NetworkAgent* agent, std::string name, std::string id, std::string ip);
    ~MachineObject();

    // EdgeSlicer, agent test mode only: a printer that does not exist (PretendPrinter.hpp). It has no network agent;
    // every command it is told to send is refused and noted in publish_json, nothing about it is saved, and the lists
    // the hub and the phone read leave it out. Once pretend, always pretend. make_pretend() is false, and does
    // nothing, outside agent test mode.
    bool make_pretend();
    bool is_pretend() const { return m_pretend; }

    std::string parse_version();
    void parse_version_func();
    bool is_studio_cmd(int seq);
    /* command commands */
    int command_get_version(bool with_retry = true);
    int command_request_push_all(bool request_now = false);
    int command_pushing(std::string cmd);
    int command_clean_print_error(std::string task_id, int print_error);

    /* printer-error actions
     *
     * The commands behind the buttons on the print-error dialog. They are not the generic
     * task controls: the resume/stop/ignore family carries "err", "job_id" and
     * "param":"reserve" so firmware can check the command is for the error and job it is
     * currently holding, and firmware that wants those fields ignores a bare
     * {"command":"resume","param":""} without complaining. The dialog used to send the bare
     * form, which is why a resume from a stuck printer looked like it worked and did not.
     *
     * The payloads themselves live in PrintErrorCommands.hpp as pure builders, so the exact
     * JSON is pinned by a test rather than by hope. Everything here is user-initiated: nothing
     * on the polling or notification path may call any of these.
     */
    int command_clean_print_error_uiop(int print_error);
    int command_hms_resume(const std::string& error_str, const std::string& job_id);
    int command_hms_stop(const std::string& error_str, const std::string& job_id);
    int command_hms_ignore(const std::string& error_str, const std::string& job_id);
    int command_hms_idle_ignore(const std::string& error_str, int type);
    int command_refresh_nozzle();
    int command_stop_buzzer();
    int command_purification_disable();
    int command_ams_drying_stop();
    /* AMS Dryness Control (AMS 2 Pro / AMS HT), the payloads of DevFilaSystem::CtrlAmsStartDryingHour /
     * CtrlAmsStopDrying; see AmsDrying.hpp */
    /* -1 without sending anything when the unit's own filaments, or its state, do not allow it (AmsDrying::check_request) */
    int command_ams_filament_drying_start(int ams_id, const std::string& filament_type, int temp, int hours, bool rotate_tray);
    /* The slots of a unit with a spool in them, with the filament each one was given */
    std::vector<GUI::AmsDrying::LoadedSlot> ams_loaded_slots(const std::string& ams_id) const;
    /* "Printing" for drying purposes: a job is running and this unit feeds an extruder */
    bool ams_feeds_print(const std::string& ams_id);
    int command_ams_filament_drying_off(int ams_id);
    /* both take the blob the dialog was handed with the error; see PrintErrorCommands.hpp */
    int command_ack_proceed(const nlohmann::json& action_json);
    int command_dont_remind_next_time(const nlohmann::json& action_json);
    int command_set_printer_nozzle(std::string nozzle_type, float diameter);
    int command_get_access_code();


    /* command upgrade */
    int command_upgrade_confirm();
    int command_consistency_upgrade_confirm();
    int command_upgrade_firmware(FirmwareInfo info);
    int command_upgrade_module(std::string url, std::string module_type, std::string version);

    /* control apis */
    int command_xyz_abs();
    int command_auto_leveling();
    int command_go_home();
    int command_go_home2();
    int command_control_fan(FanType fan_type, bool on_off);
    int command_control_fan_val(FanType fan_type, int val);
    int command_task_abort();
    /* cancelled the job_id */
    int command_task_cancel(std::string job_id);
    int command_task_pause();
    int command_task_resume();
    // Bambu Studio's Part Skip: {"print": {"command": "skip_objects", "obj_list": [identify_id..]}}
    // (SkipObjects::Bambu::skip_command). The printer then lists them in s_obj (m_partskip_ids).
    int command_task_partskip(const std::vector<int>& part_ids);
    int command_set_bed(int temp);
    int command_set_nozzle(int temp);
    // Per-extruder target on multi-nozzle printers (H2D/H2C/X2D): extruder_index 0 = right/main,
    // 1 = left/deputy. Same payload Bambu Studio sends ("set_nozzle_temp").
    int command_set_nozzle_new(int extruder_index, int temp);
    int command_set_chamber(int temp);
    // ams controls
    //int command_ams_switch(int tray_index, int old_temp = 210, int new_temp = 210);
    int command_ams_change_filament(bool load, std::string ams_id, std::string slot_id, int old_temp = 210, int new_temp = 210);
    int command_ams_user_settings(int ams_id, bool start_read_opt, bool tray_read_opt, bool remain_flag = false);
    int command_ams_switch_filament(bool switch_filament);
    int command_ams_air_print_detect(bool air_print_detect);
    int command_ams_calibrate(int ams_id);
    int command_ams_filament_settings(int ams_id, int slot_id, std::string filament_id, std::string setting_id, std::string tray_color, std::string tray_type, int nozzle_temp_min, int nozzle_temp_max);
    int command_ams_select_tray(std::string tray_id);
    int command_ams_refresh_rfid(std::string tray_id);
    int command_ams_control(std::string action);
    int command_set_chamber_light(LIGHT_EFFECT effect, int on_time = 500, int off_time = 500, int loops = 1, int interval = 1000);
    int command_set_work_light(LIGHT_EFFECT effect, int on_time = 500, int off_time = 500, int loops = 1, int interval = 1000);
    int command_start_extrusion_cali(int tray_index, int nozzle_temp, int bed_temp, float max_volumetric_speed, std::string setting_id = "");
    int command_stop_extrusion_cali();
    int command_extrusion_cali_set(int tray_index, std::string setting_id, std::string name, float k, float n, int bed_temp = -1, int nozzle_temp = -1, float max_volumetric_speed = -1);

    // set printing speed
    int command_set_printing_speed(PrintingSpeedLevel lvl);

    //set prompt sound
    int command_set_prompt_sound(bool prompt_sound);

    //set fliament tangle detect
    int command_set_filament_tangle_detect(bool fliament_tangle_detect);


    // set print option
    int command_set_printing_option(bool auto_recovery);

    int command_nozzle_blob_detect(bool nozzle_blob_detect);

    // axis string is X, Y, Z, E
    int command_axis_control(std::string axis, double unit = 1.0f, double input_val = 1.0f, int speed = 3000);

    // calibration printer
    bool is_support_command_calibration();
    int command_start_calibration(bool vibration, bool bed_leveling, bool xcam_cali, bool motor_noise);

    // PA calibration
    int command_start_pa_calibration(const X1CCalibInfos& pa_data, int mode = 0);  // 0: automatic mode; 1: manual mode. default: automatic mode
    int command_set_pa_calibration(const std::vector<PACalibResult>& pa_calib_values, bool is_auto_cali);
    int command_delete_pa_calibration(const PACalibIndexInfo& pa_calib);
    int command_get_pa_calibration_tab(const PACalibExtruderInfo& calib_info);
    int command_get_pa_calibration_result(float nozzle_diameter);
    int commnad_select_pa_calibration(const PACalibIndexInfo& pa_calib_info);

    // flow ratio calibration
    int command_start_flow_ratio_calibration(const X1CCalibInfos& calib_data);
    int command_get_flow_ratio_calibration_result(float nozzle_diameter);

    // camera control
    int command_ipcam_record(bool on_off);
    int command_ipcam_timelapse(bool on_off);
    int command_ipcam_resolution_set(std::string resolution);
    // Asks the printer to stream camera `camera_id` (4 Live View, 5 BirdsEye) on its one live-view
    // stream. Every viewer of that stream (Device page, Stream tab, phone) sees the switch.
    int command_switch_camera(int camera_id);
    // Per-camera "record while printing" (ipcam_record_set with camera_id; Device page camera
    // settings). Updates enable_record_cams at once and holds it for 3 s against older pushes.
    int command_ipcam_record_cam(int camera_id, bool on);
    int command_xcam_control(std::string module_name, bool on_off, std::string lvl = "");
    int command_xcam_control_ai_monitoring(bool on_off, std::string lvl);
    int command_xcam_control_first_layer_inspector(bool on_off, bool print_halt);
    int command_xcam_control_buildplate_marker_detector(bool on_off);
    int command_xcam_control_auto_recovery_step_loss(bool on_off);
    int command_xcam_control_allow_prompt_sound(bool on_off);
    int command_xcam_control_filament_tangle_detect(bool on_off);

    /* common apis */
    inline bool is_local() { return !dev_ip.empty(); }
    void set_bind_status(std::string status);
    std::string get_bind_str();
    bool can_print();
    bool can_resume();
    bool can_pause();
    bool can_abort();
    bool is_in_printing();
    bool is_in_prepare();
    bool is_printing_finished();
    bool is_core_xy();
    void reset_update_time();
    void reset();
    static bool is_in_printing_status(std::string status);

    void set_print_state(std::string status);

    bool is_connected();
    bool is_connecting();
    void set_online_state(bool on_off);
    bool is_online() { return m_is_online; }
    bool is_info_ready();
    bool is_camera_busy_off();

    std::vector<std::string> get_resolution_supported();
    std::vector<std::string> get_compatible_machine();

    /* Msg for display MsgFn */
    typedef std::function<void(std::string topic, std::string payload)> MsgFn;
    int publish_json(std::string json_str, int qos = 0, int flag = 0);
    int cloud_publish_json(std::string json_str, int qos = 0, int flag = 0);
    int local_publish_json(std::string json_str, int qos = 0, int flag = 0);
    // publish_json for a pretend printer: notes the command, counts the refusal, sends nothing. Always -1.
    int refuse_pretend_command(const std::string& json_str) const;
    bool m_pretend{false};
    int parse_json(std::string payload, bool key_filed_only = false);
    int publish_gcode(std::string gcode_str);

    /* Dual-nozzle send (BambuStudio DevNozzleMappingCtrl, DevMappingNozzle.cpp:244-268): the
     * printer's answer to a get_auto_nozzle_mapping query. The send dialog publishes its own
     * query (command_get_auto_nozzle_mapping) and keeps Send disabled until the answer with its
     * sequence id arrives; a "fail"/"failed" answer blocks the send as it does in Bambu Studio. */
    struct NozzleMappingReply {
        std::string sequence_id;
        std::string result;   // "success" / "fail" / "failed"
        std::string reason;
        int         err_no{0};
        std::string mapping;  // the "mapping" array, serialized
        bool        valid{false};
    };
    NozzleMappingReply m_nozzle_mapping_reply;
    // Stamps a fresh sequence id over request_json's and publishes it; returns that id ("" on error).
    std::string command_get_auto_nozzle_mapping(const std::string& request_json);

    std::string setting_id_to_type(std::string setting_id, std::string tray_type);
    BBLSubTask* get_subtask();
    BBLModelTask* get_modeltask();
    void set_modeltask(BBLModelTask* task);
    void update_model_task();
    void update_slice_info(std::string project_id, std::string profile_id, std::string subtask_id, int plate_idx);

    bool m_firmware_valid { false };
    bool m_firmware_thread_started { false };
    void get_firmware_info();
    bool is_firmware_info_valid();
    std::string get_string_from_fantype(FanType type);

    /*for more extruder*/
    bool                        is_enable_np{ false };
    bool                        is_enable_ams_np{ false };

    ExtderData                  m_extder_data;
    NozzleData                  m_nozzle_data;

    /*vi slot data*/
    AmsTray vt_tray;                        // virtual tray
    // Two-extruder machines report one external spool per extruder in print.vir_slot[] (ids 254 =
    // deputy/left, 255 = main/right). vt_tray keeps driving the one-extruder paths.
    std::vector<AmsTray> vir_slots;
    // The external spool holders a two-extruder job can map filaments to: vir_slots, or, from a
    // report without vir_slot[], vt_tray as the main extruder's (id 255) - BambuStudio's vt_slot.
    // Empty on a one-extruder printer, whose send paths keep using vt_tray as they always did.
    std::vector<AmsTray> external_spools() const;
    // The external spool holder (ams id 254 / 255) as an AMS mapping candidate: tray_id = id = the
    // holder's ams id, slot "0" (BambuStudio _parse_tray_info for EXT_SPOOL). False when the
    // holder is not reported or holds no identified spool.
    bool external_spool_mapping_info(int ext_ams_id, FilamentInfo& info) const;
    //std::vector<AmsTray> vt_trays;          // virtual tray for new
    AmsTray parse_vt_tray(json vtray);
    /*for parse new info*/
    bool check_enable_np(const json& print) const;
    void parse_new_info(json print);
    // print.ams of a push_status report (jj = the "print" object). May throw; parse_json catches it
    // on its own so the rest of the report is still read.
    void parse_ams_report(const json& jj, bool key_field_only);
    bool is_nozzle_data_invalid();
    // The diameter of the nozzle on extruder extder_id (0 = main/right, 1 = deputy/left); 0 when
    // the printer has not reported it (Orca #12814).
    float nozzle_diameter(int extder_id) const
    {
        for (const Extder& e : m_extder_data.extders)
            if (e.id == extder_id)
                return e.current_nozzle_diameter;
        return 0.f;
    }
    // Orca #13330 (DevExtderSystem::NozzleDiameterMatchesOrUnknown): true when the nozzle on
    // extder_id has target_diameter, or when the printer has not reported its diameter.
    bool nozzle_diameter_matches_or_unknown(int extder_id, float target_diameter) const
    {
        return GUI::NozzleInfo::diameter_matches_or_unknown(nozzle_diameter(extder_id), target_diameter);
    }
    // Orca #13255: the diameter to look filament and calibration presets up by - the reported one,
    // or the selected printer preset's first nozzle while the printer has not reported it (a "0.0"
    // lookup finds nothing and empties the filament lists).
    float nozzle_diameter_or_preset(int extder_id) const;
    int  get_flag_bits(std::string str, int start, int count = 1) const;
    std::atomic<int>  m_secured_state { 0 };        // 0 unknown, 1 Developer Mode, 2 secured (print.fun bit 29)
    std::atomic<bool> m_unsigned_refused { false }; // the printer refused an unsigned command (used while the bit is unknown)
    int get_flag_bits(int num, int start, int count = 1, int base = 10) const;
    // A hex bitmask from the status report ("ams_exist_bits", "tray_exist_bits", ...) into 64 bits.
    // Never throws: a value that is not hex, or does not fit, leaves `bits` as it was and returns false.
    static bool parse_hex_bits(const json& value, long long& bits);
    // Bit `index` of a 64-bit report mask; an index outside 0..63 is not set.
    static bool hex_bit_set(long long bits, int index) { return index >= 0 && index < 64 && ((bits >> index) & 1LL) != 0; }

    // Rack AMS units (the H3C's AMS 3H, GUI::AmsTypes::is_rack_ams): each slot feeds one rack nozzle.
    bool has_rack_ams() const;
    // A printer with a nozzle rack's spool holders (one per rack position, ids 255 down to 247).
    bool is_rack_printer() const { return has_rack_ams() || vir_slots.size() > 2; }
    // zone_info[] of one AMS unit into ams.zones (strings or numbers, never throws).
    static void parse_ams_zones(const json& zone_info, Ams& ams);
    bool is_rack_ams_id(const std::string& ams_id) const;
    // The tray number a send mapping names (ams_id, slot_id) by (GUI::AmsTypes::mapping_tray_index):
    // 28 + slot on the AMS 3H, the holder's own id for a spool holder, ams_id * 4 + slot otherwise.
    int  tray_index_of(const std::string& ams_id, const std::string& slot_id) const;
    int  tray_index_of(int ams_id, int slot_id) const { return tray_index_of(std::to_string(ams_id), std::to_string(slot_id)); }
    // The inverse: false when the number names no unit this printer reports.
    bool decode_tray_index(int tray_index, std::string& ams_id, std::string& slot_id) const;
    // Whether the printer reports that slot (Bambu Studio get_tray: a spool holder ignores the slot).
    bool slot_reported(int ams_id, int slot_id) const;
    // Whether a spool is in that slot, as the AMS panel shows it. A spool holder has no sensor: always true.
    bool slot_has_spool(int ams_id, int slot_id) const;
    // The slot each rack nozzle is fed from (GUI::AmsTypes::bound_slot): what the send mapping may
    // map to on a rack printer. A spool holder comes back as (holder id, 0).
    std::vector<std::pair<int, int>> rack_bound_slots() const;
    // Kept as the one switch for slots that cannot be sent to: none since the AMS 3H numbering and the
    // rack pairing are ported (phase 2). The gates that call it stay in place.
    bool mapping_blocked_ams_id(const std::string& ams_id) const;
    std::set<std::string> mapping_blocked_ams_ids() const;
    // Takes every entry that names a blocked slot out of a mapping result (tray -1, no ams/slot) and
    // returns how many it took out.
    int strip_blocked_mapping(std::vector<FilamentInfo>& result) const;
    // Device page actions (load, unload, edit, RFID re-read) refused on that slot: none since phase 2.
    bool slot_actions_blocked(const std::string& ams_id) const { return mapping_blocked_ams_id(ams_id); }
    // Load / unload on a rack AMS slot or rack spool holder, as Bambu Studio's hotend page sends it
    // (GUI::FilamentCommands::rack_change_filament_json).
    int command_rack_change_filament(bool load, const std::string& ams_id, const std::string& slot_id, int old_temp, int new_temp);
    // RFID re-read of one rack AMS slot (Bambu Studio command_ams_refresh_rfid2, mode 0).
    int command_ams_get_rfid(int ams_id, int slot_id, int mode = 0);

    /* Device Filament Check */
    struct FilamentData
    {
        std::set<std::string>                      checked_filament;
        std::string                                printer_preset_name;
        std::map<std::string, std::pair<int, int>> filament_list; // filament_id, pair<min temp, max temp>
    };
    std::map<std::string, FilamentData> m_nozzle_filament_data;
    void update_filament_list();
    void update_printer_preset_name();
    void check_ams_filament_valid();
    // check_ams_filament_valid runs once per status push; the "external spool reported under a
    // nozzle this printer does not have" note is logged the first time only.
    bool m_vt_tray_unmapped_logged { false };

};

class DeviceManager
{
private:
    NetworkAgent* m_agent { nullptr };
public:
    static bool   EnableMultiMachine;

    DeviceManager(NetworkAgent* agent = nullptr);
    ~DeviceManager();
    void set_agent(NetworkAgent* agent);

    std::mutex listMutex;
    std::string selected_machine;                               /* dev_id */
    std::string local_selected_machine;                         /* dev_id */
    std::map<std::string, MachineObject*> localMachineList;     /* dev_id -> MachineObject*, localMachine SSDP   */
    std::map<std::string, MachineObject*> userMachineList;      /* dev_id -> MachineObject*  cloudMachine of User */

    void keep_alive();
    void check_pushing();

    // Ultra: the LAN reconnect tick. A LAN-mode printer's MQTT session is the slicer's only link to
    // it, and when it drops nothing re-established it: MonitorPanel::update only retried inside
    // `if (is_user_login())`, so with no Bambu cloud account a dropped LAN session stayed dropped
    // until the user left the Device tab and came back (which re-runs set_selected_machine and its
    // reconnect branch). The Monitor panel is also lazily constructed now, and the hidden
    // hub-managed instance never opens it at all, so a retry that lives there reaches nobody.
    //
    // So the retry lives here and runs off the one-second GUI heartbeat (RemoteAccess's
    // GuiHeartbeat -> RemoteEvents::heartbeat), independent of both the cloud login and the panel.
    // Call it on the GUI thread only: it touches MachineObject and the network agent.
    void lan_reconnect_tick();

    // Ultra: the phone's printer screen lists every printer's AMS trays and external spools, and a
    // cloud printer the PC has not selected only reports those when they change (a P1 / A1) or as
    // diffs against a full report it may never have been asked for. So a cloud printer that is
    // online and has not had a full report parsed is asked for one (pushall), at most once every
    // FULL_REPORT_RETRY_MS. GUI thread, off the same one-second heartbeat as lan_reconnect_tick.
    void full_report_tick();
    static constexpr long long FULL_REPORT_RETRY_MS = 5 * 60 * 1000;

    // Ultra: the agent holds one LAN session, to the selected printer, so every other LAN-only
    // Bambu printer was online (SSDP) with no report behind it: no AMS, no spools, no state on the
    // phone. With the UltraNet plug-in the visible slicer hands it the rest of its LAN printers
    // (those with an access code and an address) to watch over read-only sessions of their own;
    // each asks for a full report when it comes up. The hidden instance keeps its round robin
    // (lan_watch_rotate). Every LAN_WATCH_SET_MS, GUI thread, off the same heartbeat.
    void lan_watch_tick();
    static constexpr long long LAN_WATCH_SET_MS = 10 * 1000;

    // Ultra: a cloud-bound printer only reports to a client subscribed to it, and the plug-in
    // subscribes the selected printer and the Multi-device pages' list - nothing else. So every
    // other cloud printer had no status at all on the hub's rows (BambuCloudWatch.hpp). This hands
    // every online cloud printer to add_subscribe, and again one that has gone quiet, at the pace in
    // BambuCloudWatch::subscribe_due. Signed in only; GUI thread, off the same heartbeat, every
    // CLOUD_WATCH_TICK_MS.
    void cloud_watch_tick();
    static constexpr long long CLOUD_WATCH_TICK_MS = 5 * 1000;

    // The backoff ladder, in milliseconds: how long a LAN printer must have looked disconnected
    // before the first retry, and how long between retries after that. The numbers and the formula
    // live in LanReconnectLadder.hpp, which is wx-free, so a unit test can check the
    // cadence a log is meant to show without linking the GUI. Named here for readability.
    static constexpr long long LAN_RECONNECT_GRACE_MS = LanReconnectLadder::GRACE_MS;
    static constexpr long long LAN_RECONNECT_MAX_MS   = LanReconnectLadder::MAX_MS;

    static constexpr long long lan_backoff_ms(int attempts) { return LanReconnectLadder::backoff_ms(attempts); }

    // EdgeSlicer: a LAN printer that refuses its saved access code (LanAccessCodeWatch.hpp).
    // MachineObject::connect reports every LAN dial and the code it used; the on_local_connect
    // handler reports how each one ended. REFUSALS_FOR_NOTICE refused dials in a row with one code
    // show one notice whose button opens the printer's edit dialog; a session that stays up closes
    // it. GUI thread only.
    void note_lan_dial_started(const std::string& dev_id, const std::string& code);
    void note_lan_dial_up(const std::string& dev_id);
    void note_lan_dial_ended(const std::string& dev_id, const std::string& msg);
    // The last LAN dial to this printer with its current code was refused.
    bool lan_access_code_refused(const std::string& dev_id) const;
    // The printer refused its saved code often enough to raise the notice, and it has not worked
    // since: the Device page says so and the visible slicer stops redialling it
    // (LanAccessCode::redial_paused).
    bool lan_access_code_blocked(const std::string& dev_id) const;
    // The Device page says the code was refused (from the second refused dial in a row).
    bool lan_access_code_bar(const std::string& dev_id) const;
    // The user saved a new access code for this LAN printer: forget the refusals, close the
    // notice, and - when it is the printer this instance holds a session to - redial it now with
    // the new code instead of waiting out the reconnect backoff.
    void lan_access_code_changed(MachineObject* obj);

private:
    std::map<std::string, LanAccessCode::Watch> m_lan_code_watch;
    void lan_code_verdict(const std::string& dev_id, LanAccessCode::Verdict v);
    // Per-printer reconnect bookkeeping. Keyed by dev_id so a printer that comes and goes does not
    // inherit another's backoff.
    // (down_since / probe_at / last_try / attempts - see LanReconnectLadder::lan_tick_step.)
    using LanReconnect = LanReconnectLadder::LinkState;
    std::map<std::string, LanReconnect> m_lan_reconnect;
    // One reconnect attempt against one LAN machine: the same three steps the Device tab's
    // set_selected_machine runs (disconnect, reset, connect, mark LAN-connected).
    void lan_reconnect_now(MachineObject* obj, const char* why);
    // Whether the plug-in's cloud MQTT session is up, as its on_server_connected callback last
    // reported (UltraNet opens it lazily, on the first subscribe or cloud selection). A cloud
    // printer selected while it is still connecting holds its early status requests.
    bool m_cloud_session_up{false};

    // The hidden hub-managed instance's round robin over its LAN printers (see the .cpp): which
    // printer currently holds the agent's single LAN session, and since when.
    std::string m_lan_watch_id;
    std::chrono::steady_clock::time_point m_lan_watch_set_at {};
    std::string m_lan_watch_set; // the last set handed to the plug-in, for the log
    // cloud_watch_tick: when each cloud printer was last handed to add_subscribe, and the last tick.
    BambuCloudWatch::Asked m_cloud_watch_asked;
    std::chrono::steady_clock::time_point m_cloud_watch_at {};
    long long   m_lan_watch_since { 0 };
    MachineObject* lan_watch_rotate();
    // When something other than the rotation last chose a printer (set_selected_machine: a send,
    // a hub control call). The rotation leaves that choice alone for LAN_WATCH_PIN_MS so an upload
    // or a command in flight is not cut off by the session moving on.
    long long   m_lan_watch_pinned_at { 0 };

public:
    // How long the hidden instance leaves one LAN printer selected before moving to the next.
    // The networking SDK gives an agent one LAN MQTT session at a time
    // (bambu_network_connect_printer / bambu_network_disconnect_printer are agent-scoped and the
    // disconnect takes no dev_id), so watching several Bambu printers is a rotation, not a fan-out.
    static constexpr long long LAN_WATCH_DWELL_MS = 45000;
    // How long a deliberate set_selected_machine holds the session against the rotation.
    static constexpr long long LAN_WATCH_PIN_MS   = 300000;

    static float nozzle_diameter_conver(int diame);
    static int nozzle_diameter_conver(float diame);
    static std::string nozzle_type_conver(int type);
    static int nozzle_type_conver(std::string& type);

    MachineObject* get_default_machine();
    MachineObject* get_local_selected_machine();
    MachineObject* get_local_machine(std::string dev_id);
    MachineObject* get_user_machine(std::string dev_id);
    MachineObject* get_my_machine(std::string dev_id);
    void erase_user_machine(std::string dev_id);
    void clean_user_info();
    void reload_printer_settings();

    bool set_selected_machine(std::string dev_id,  bool need_disconnect = false);
    // GUI_App's on_server_connected handler: the cloud session came up (code 0) or failed / was
    // lost (anything else). A selected cloud printer waiting for it gets its "connected" line.
    void on_cloud_session(int code);
    bool cloud_session_up() const { return m_cloud_session_up; }
    MachineObject* get_selected_machine();
    void add_user_subscribe();
    void del_user_subscribe();

    void subscribe_device_list(std::vector<std::string> dev_list);

    /* return machine has access code and user machine if login*/
    std::map<std::string, MachineObject*> get_my_machine_list();
    std::map<std::string, MachineObject*> get_my_cloud_machine_list();
    std::string get_first_online_user_machine();
    void modify_device_name(std::string dev_id, std::string dev_name);
    void update_user_machine_list_info();
    void parse_user_print_info(std::string body);

    /* create machine or update machine properties */
    void on_machine_alive(std::string json_str);
    // The connection type a printer keeps after an announcement (SsdpConnectType.hpp). `list` is
    // "local" or "user", for the log line written whenever the outcome for that printer and list
    // changes.
    void apply_ssdp_connect_type(MachineObject* obj, const char* list, const std::string& announced,
                                 const std::string& announced_bind, bool saved_lan, bool has_access_code, long long now_ms);
    std::map<std::string, std::string>                     m_ssdp_outcome_logged; // "<dev_id>|<list>" -> last line
    std::map<std::string, SsdpConnectType::LanMemory>      m_ssdp_lan_memory;     // dev_id -> what it announced lately
    // Bind-list refresh (BindListRefresh.hpp): the gate that rate-limits and debounces it, and each
    // local printer's last state after the SSDP rules, to see a change in.
    BindListRefresh::Gate                                  m_bind_refresh;
    std::map<std::string, BindListRefresh::PrinterState>   m_ssdp_state;
    class RefreshTimer;                                    // wxTimer with a callback (the .cpp)
    RefreshTimer*                                          m_auto_refresh_timer { nullptr };
    RefreshTimer*                                          m_probe_timer { nullptr };
    std::shared_ptr<int>                                   m_refresh_token { std::make_shared<int>(0) };
    // Fetch the account's bind list off the GUI thread, parse it on the GUI thread, then `done`.
    void fetch_bind_list_async(std::function<void()> done);
    void arm_auto_refresh();
    void set_probe_sending(bool sending);
    static long long                                       ssdp_now_ms();
    // The printer announced "lan" within SsdpConnectType::LAN_MEMORY_MS.
    bool lan_announced_recently(const std::string& dev_id) const;
    // The printer picker's "Other Device" click (SelectMachinePop): which dialog to offer for `obj`.
    // A printer that announced "lan" recently is offered the access-code dialog, never the cloud
    // bind; if a run of non-"lan" announcements had already switched it, it is made "lan" again
    // here so the access code can be entered. Logs the decision (never the access code).
    SsdpConnectType::PickerOffer picker_offer_for(MachineObject* obj, const char* panel_list);

    // "Refresh printers" (the Device tab's printer picker, the send dialogs): re-read SSDP
    // discovery (an active search for a few seconds, then back to listening) and, when signed in,
    // fetch the account's bind list again - without signing out. Rate-limited
    // (BindListRefresh::Gate). `done`, if given, runs on the GUI thread once the list is up to
    // date (immediately when signed out); it does not run when the press was too soon (the
    // return value is false then) or there is no network agent.
    bool refresh_printers(const char* why, std::function<void()> done = {});
    // Only the discovery half: the send dialogs fetch the bind list themselves. `rate_limited`:
    // from a button press, shares the Refresh button's minimum gap.
    bool restart_discovery(const char* why, bool rate_limited = false);
    // A known printer's connect_type / bind_state changed (LAN <-> cloud, bound <-> free) after
    // the SSDP rules: schedule a debounced, rate-limited re-fetch of the bind list.
    void note_printer_state_change(const std::string& dev_id, const std::string& connect_type, const std::string& bind_state);
    // EdgeSlicer: the one pretend printer of a test copy (PretendPrinter.hpp), listed as a LAN printer with an access
    // code. add_ gives nullptr outside agent test mode and takes the place of an earlier one; it selects nothing.
    // remove_ takes it off the lists and keeps the object until exit, since open windows may still point at it.
    MachineObject* add_pretend_printer(const std::string& dev_id, const std::string& name, const std::string& ip, const std::string& printer_type);
    MachineObject* pretend_printer() const;
    bool           remove_pretend_printer();
    std::vector<MachineObject*> m_retired_pretend;
    MachineObject* insert_local_device(const BBLocalMachine& machine, std::string connection_type, std::string bind_state, std::string version, std::string access_code);
    /* disconnect all machine connections */
    void disconnect_all();
    int query_bind_status(std::string &msg);

    // get alive machine
    std::map<std::string, MachineObject*> get_local_machine_list();
    void load_last_machine();

    std::vector<std::string> subscribe_list_cache;

    static void set_key_field_parsing(bool enable) { DeviceManager::key_field_only = enable; }

    static bool key_field_only;
    static json function_table;
    static json filaments_blacklist;

    template<typename T>
    static T get_value_from_config(std::string type_str, std::string item){
        std::string config_file = Slic3r::resources_dir() + "/printers/" + type_str + ".json";
        boost::nowide::ifstream json_file(config_file.c_str());
        try {
            json jj;
            if (json_file.is_open()) {
                json_file >> jj;
                if (jj.contains("00.00.00.00")) {
                    json const& printer = jj["00.00.00.00"];
                    if (printer.contains(item)) {
                        return printer[item].get<T>();
                    }
                }
            }
        }
        catch (...) {}
        return "";
    }

    static std::string parse_printer_type(std::string type_str);
    // The printer_type a device is: parse_printer_type of its reported code, else the model its
    // serial number's prefix names, else the reported code itself (possibly empty) so a message
    // can name it. Use this wherever a device's printer_type is set.
    static std::string identify_printer_type(const std::string& code, const std::string& dev_id);
    static std::string get_printer_display_name(std::string type_str);
    static std::string get_printer_thumbnail_img(std::string type_str);
    static std::string get_printer_ams_type(std::string type_str);
    static std::string get_printer_series(std::string type_str);
    static std::string get_printer_diagram_img(std::string type_str);
    static std::string get_printer_ams_img(std::string type_str);
    static PrinterArch get_printer_arch(std::string type_str);
    static std::string get_ftp_folder(std::string type_str);
    static bool get_printer_is_enclosed(std::string type_str);
    static bool load_filaments_blacklist_config();
    static void check_filaments_in_blacklist(std::string tag_vendor, std::string tag_type, bool& in_blacklist, std::string& ac, std::string& info);
    static std::vector<std::string> get_resolution_supported(std::string type_str);
    static std::vector<std::string> get_compatible_machine(std::string type_str);
    static boost::bimaps::bimap<std::string, std::string> get_all_model_id_with_name();
    static std::string load_gcode(std::string type_str, std::string gcode_file);

    static void update_local_machine(const MachineObject& m);
};

// change the opacity
void change_the_opacity(wxColour& colour);
} // namespace Slic3r

#endif //  slic3r_DeviceManager_hpp_
