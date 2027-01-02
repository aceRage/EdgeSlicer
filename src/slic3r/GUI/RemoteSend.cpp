#include "RemoteSend.hpp"
#include "libslic3r/AgentTestMode.hpp"

#include "BambuReprint.hpp"
#include "BambuSendMapping.hpp"
#include "BambuSendDiagnosis.hpp"
#include "BitmapCache.hpp"
#include "DeviceManager.hpp"
#include "DualNozzleState.hpp"
#include "GUI_App.hpp"
#include "HMS.hpp"
#include "I18N.hpp"
#include "PartPlate.hpp"
#include "PlatePrintHistoryRecorder.hpp"
#include "Plater.hpp"
#include "RemoteAccess.hpp"
#include "RemoteControl.hpp" // speaks_sdcp
#include "RemoteSliceV1.hpp"   // slice_v1 send preview sheet
#include "SelectMachine.hpp" // CloudTaskNozzleId
#include "SkipObjects.hpp" // record_send
#include "SpoolmanDialog.hpp" // deduct_after_send_async
#include "U1AccountRows.hpp"
#include "U1Printers.hpp"     // U1SendGate
#include "Jobs/PrintJob.hpp" // PrintPrepareData
#include "libslic3r/AppConfig.hpp" // DeviceInfo
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectTask.hpp" // FilamentInfo
#include "libslic3r/Utils.hpp"
#include "slic3r/Utils/Http.hpp"
#include "slic3r/Utils/MoonRaker.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"
#include "slic3r/Utils/PrintHostDevices.hpp"
#include "slic3r/Utils/PrintHostDeviceStatus.hpp"
#include "slic3r/Utils/PrinterStorage.hpp"
#include "slic3r/Utils/Spoolman.hpp"
#include "libslic3r/LifecycleFire.hpp" // includes nothing in an OFF build

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <future>
#include <mutex>
#include <thread>

#include <wx/utils.h>

namespace Slic3r {
namespace GUI {
namespace RemoteSend {

namespace fs = boost::filesystem;
using nlohmann::json;

// ---------------------------------------------------------------- helpers ----

// From the worker thread: run fn on the GUI thread and wait for it (bounded).
static bool on_main(std::function<void()> fn, int timeout_ms = 10000)
{
    // Through the gate (MainThreadGate.hpp): once the main window is closing this is false at once
    // and fn never runs against a Plater that is going away.
    return RemoteAccess::call_on_main(std::move(fn), timeout_ms) == MainCallResult::Done;
}

static bool env_flag(const char* name)
{
    wxString v;
    return wxGetEnv(name, &v) && v == "1";
}

// The send dialog remembers its checkboxes in AppConfig section "print": unset or "1" means on.
static bool remembered(const char* key)
{
    AppConfig* cfg = wxGetApp().app_config;
    return !(cfg && cfg->get("print", key) == "0");
}

static bool flag(int requested, bool def) { return requested < 0 ? def : requested != 0; }

// PrintJob::truncate_string: at most `max_bytes` of UTF-8 without cutting a character in half.
static std::string truncate_utf8(std::string s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && ((unsigned char) s[n] & 0xC0) == 0x80) --n;
    s.resize(n);
    return s;
}

static std::string drop_characters(std::string s, const char* bad)
{
    std::string out;
    for (char c : s)
        if (!std::strchr(bad, c)) out += c;
    return out;
}

static MachineObject* find_machine(DeviceManager* dm, const std::string& id)
{
    std::map<std::string, MachineObject*> all = dm->get_my_machine_list();
    for (const auto& kv : dm->get_local_machine_list()) all.insert(kv);
    for (const auto& kv : all)
        if (kv.second && kv.second->dev_id == id) return kv.second;
    return nullptr;
}

// SelectMachineDialog::is_same_printer_model without the dialog.
static bool same_printer_model(MachineObject* obj, std::string* profile_model)
{
    PresetBundle*     bundle = wxGetApp().preset_bundle;
    const std::string source = bundle->printers.get_edited_preset().get_printer_type(bundle);
    const std::string target = obj->printer_type;
    if (profile_model) *profile_model = source;
    const bool p1p_with_kit = target == "C11" && obj->is_support_upgrade_kit && obj->installed_upgrade_kit;
    if (source != target)
        return (source == "C12" && target == "C11") || (source == "C11" && target == "C12") || (p1p_with_kit && source == "C12");
    return !p1p_with_kit;
}

// The name the desktop shows in its send dialog (SelectMachineDialog::set_default): the export
// name of the plate, or the plate's object names when the project is untitled.
static std::string print_name_for(Plater* plater, PartPlate* plate)
{
    wxString filename = plater->get_export_gcode_filename("", true);
    if (filename.empty()) filename = _L("Untitled");
    std::string name = fs::path(filename.ToUTF8().data()).filename().string();
    if (name.find(_u8L("Untitled")) != std::string::npos) {
        const ModelObjectPtrs objects = plate->get_objects_on_this_plate();
        if (!objects.empty()) {
            name = objects[0]->name;
            for (size_t i = 1; i < objects.size(); ++i) name += " + " + objects[i]->name;
            if (name.size() > 100) name = name.substr(0, 97) + "...";
        }
    }
    return drop_characters(name, "<>[]:/\\|?*\"");
}

// SelectMachineDialog::reset_and_sync_ams_list + set_default_normal: the plate's filaments as the
// AMS mapping wants them (type, brand, id, colour per used extruder).
static std::vector<FilamentInfo> plate_filaments(PartPlate* plate)
{
    PresetBundle*            bundle = wxGetApp().preset_bundle;
    std::vector<std::string> types, brands, ids;
    for (const std::string& name : bundle->filament_presets) {
        Preset*     preset = bundle->filaments.find_preset(name, false);
        std::string display, type, id, brand;
        if (preset) {
            type = preset->config.get_filament_type(display);
            id   = preset->filament_id;
            if (auto* v = dynamic_cast<const ConfigOptionStrings*>(preset->config.option("filament_vendor")); v && !v->values.empty())
                brand = v->values[0];
        }
        types.push_back(type);
        ids.push_back(id);
        brands.push_back(brand);
    }
    std::vector<FilamentInfo> out;
    for (int e : plate->get_used_extruders()) {
        const int extruder = e - 1;
        if (extruder < 0 || extruder >= (int) types.size()) continue;
        const std::string colour = bundle->project_config.opt_string("filament_colour", (unsigned int) extruder);
        unsigned char     rgb[4] = { 0, 0, 0, 255 };
        BitmapCache::parse_color4(colour, rgb);
        char buf[16];
        std::snprintf(buf, sizeof buf, "#%02X%02X%02X%02X", rgb[0], rgb[1], rgb[2], rgb[3]);
        FilamentInfo info;
        info.id          = extruder;
        info.type        = types[extruder];
        info.brand       = brands[extruder];
        info.filament_id = ids[extruder];
        info.color       = buf;
        info.used_m = info.used_g = 0.f;
        info.tray_id     = -1;
        info.distance    = 0.f;
        out.push_back(info);
    }
    return out;
}

// SelectMachineDialog::sliced_filament_map: the 1-based extruder per filament the plate's G-code
// was generated with (the plate's own Print config, the project's filament_map as the fallback).
// Empty unless the printer preset really has two nozzles, which is what keeps a single-nozzle
// payload unchanged.
static std::vector<int> plate_filament_map()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    const auto*   diam   = bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    if (!diam || diam->size() != 2) return {};
    std::vector<int> fm = wxGetApp().plater()->get_partplate_list().get_current_fff_print().config().filament_map.values;
    if (fm.size() < bundle->filament_presets.size())
        if (const auto* pfm = bundle->project_config.option<ConfigOptionInts>("filament_map")) fm = pfm->values;
    return fm;
}

static std::vector<int> preset_physical_extruder_map()
{
    if (const auto* pem = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionInts>("physical_extruder_map"))
        return pem->values;
    return {};
}

// SelectMachineDialog::do_ams_mapping + get_ams_mapping_result, through the code they share
// (BambuSendMapping): the three JSON strings PrintJob forwards (v0 tray list, v1 ams/slot list,
// per-filament info). A two-nozzle plate maps each side against its own AMS units (or, on a side
// without one, its external spool). Empty when nothing maps. Returns the mapping. `spool_holders`:
// the job goes without the AMS, so only the printer's spool holders count.
static std::vector<FilamentInfo> ams_mapping(MachineObject* obj, const std::vector<FilamentInfo>& filaments, std::string& v0, std::string& v1,
                                             std::string& info, bool spool_holders = false)
{
    const std::vector<int>    fil_map = plate_filament_map();
    std::vector<FilamentInfo> result;
    if (spool_holders) {
        BambuSendMapping::map_to_spool_holders(obj, filaments, fil_map, preset_physical_extruder_map(), result);
    } else {
        const int rc = BambuSendMapping::auto_map(obj, filaments, fil_map, preset_physical_extruder_map(), result);
        if (rc != 0 && rc != 1 && !obj->is_valid_mapping_result(result))
            for (FilamentInfo& r : result) { r.tray_id = -1; r.distance = 99999; }
    }

    PresetBundle*                  bundle = wxGetApp().preset_bundle;
    BambuSendMapping::ComposeInput in;
    in.project_filament_count = bundle->filament_presets.size();
    for (const std::string& name : bundle->filament_presets) {
        const Preset* pr = bundle->filaments.find_preset(name);
        in.filament_ids.push_back(pr ? pr->filament_id : std::string());
    }
    in.nozzle_filament_map = fil_map;
    in.blocked_ams_ids     = obj->mapping_blocked_ams_ids(); // never the H3C's AMS 3H yet
    BambuSendMapping::compose(result, filaments, in, v0, v1, info);
    return result;
}

// SelectMachineDialog::build_nozzles_info: only the two-nozzle printers carry this. Per-nozzle
// flow variant from the project config: an H2C's high-flow nozzle is not "standard_flow".
static std::string nozzles_info()
{
    const auto* diam = wxGetApp().preset_bundle->printers.get_edited_preset().config.option<ConfigOptionFloats>("nozzle_diameter");
    if (!diam) return "[]";
    std::vector<int> volume_types;
    if (const auto* vol = wxGetApp().preset_bundle->project_config.option<ConfigOptionEnumsGeneric>("nozzle_volume_type"))
        for (size_t i = 0; i < vol->size(); ++i) volume_types.push_back(vol->get_at(i));
    // Per-nozzle process P7: the sizes this project gives the nozzles.
    return BambuSendMapping::nozzles_info(wxGetApp().preset_bundle->effective_nozzle_diameters(), volume_types);
}

static json params_json(const BBL::PrintParams& p)
{
    json j;
    j["dev_id"]           = p.dev_id;
    j["dev_ip"]           = p.dev_ip;
    j["project_name"]     = p.project_name;
    j["preset_name"]      = p.preset_name;
    j["filename"]         = p.filename;
    j["config_filename"]  = p.config_filename;
    j["plate_index"]      = p.plate_index;
    j["ftp_folder"]       = p.ftp_folder;
    j["ams_mapping"]      = p.ams_mapping;
    j["ams_mapping2"]     = p.ams_mapping2;
    j["ams_mapping_info"] = p.ams_mapping_info;
    j["nozzles_info"]     = p.nozzles_info;
    j["connection_type"]  = p.connection_type;
    j["print_type"]       = p.print_type;
    j["use_ssl_for_ftp"]  = p.use_ssl_for_ftp;
    j["use_ssl_for_mqtt"] = p.use_ssl_for_mqtt;
    j["username"]         = p.username;
    j["password_set"]     = !p.password.empty(); // the access code itself never leaves the PC
    j["task_bed_leveling"]     = p.task_bed_leveling;
    j["task_flow_cali"]        = p.task_flow_cali;
    j["task_vibration_cali"]   = p.task_vibration_cali;
    j["task_layer_inspect"]    = p.task_layer_inspect;
    j["task_record_timelapse"] = p.task_record_timelapse;
    j["task_use_ams"]          = p.task_use_ams;
    j["task_bed_type"]         = p.task_bed_type;
    j["auto_offset_cali"]      = p.auto_offset_cali;
    j["extruder_cali_manual_mode"] = p.extruder_cali_manual_mode;
    j["nozzle_mapping_request"]    = p.nozzle_mapping_request;
    j["dst_file"]              = p.dst_file;
    return j;
}

// PrintJob / SendJob: the stage the plugin reports -> the percentage the desktop shows.
static int stage_percent(int stage, int code, bool upload_only)
{
    static const int print_pts[7] = { 20, 30, 70, 75, 97, 100, 100 };
    static const int send_pts[7]  = { 20, 30, 99, 99, 99, 100, 100 };
    const int*       pts          = upload_only ? send_pts : print_pts;
    if (stage < 0) return -1;
    const int s   = std::min(stage, 6);
    int       pct = pts[s];
    if ((stage == BBL::PrintingStageUpload || stage == BBL::PrintingStageRecord) && code > 0 && code <= 100 && s < 6)
        pct = (pts[s + 1] - pts[s]) * code / 100 + pts[s];
    return pct;
}

static const char* stage_name(int stage)
{
    switch (stage) {
    case BBL::PrintingStageCreate:      return "preparing";
    case BBL::PrintingStageUpload:      return "uploading";
    case BBL::PrintingStageWaiting:     return "waiting for the printer";
    case BBL::PrintingStageSending:     return "sending the print command";
    case BBL::PrintingStageRecord:      return "sending the print configuration";
    case BBL::PrintingStageWaitPrinter: return "waiting for the printer";
    case BBL::PrintingStageFinished:    return "sent";
    default:                            return "working";
    }
}

// PrintJob::process: the desktop's words for the plugin's result codes.
static std::string result_text(int result)
{
    switch (result) {
    case BAMBU_NETWORK_ERR_PRINT_WR_FILE_NOT_EXIST:
    case BAMBU_NETWORK_ERR_PRINT_SP_FILE_NOT_EXIST:            return "Print file not found. Please slice again.";
    case BAMBU_NETWORK_ERR_PRINT_SP_FILE_OVER_SIZE:
    case BAMBU_NETWORK_ERR_PRINT_WR_FILE_OVER_SIZE:            return "The print file exceeds the maximum allowable size (1GB).";
    case BAMBU_NETWORK_ERR_PRINT_WR_CHECK_MD5_FAILED:
    case BAMBU_NETWORK_ERR_PRINT_SP_CHECK_MD5_FAILED:          return "Cloud service connection failed. Please try again.";
    case BAMBU_NETWORK_ERR_PRINT_WR_GET_NOTIFICATION_TIMEOUT:
    case BAMBU_NETWORK_ERR_PRINT_SP_GET_NOTIFICATION_TIMEOUT:  return "Upload task timed out. Please check the network status and try again.";
    case BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED:
    case BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED:         return "Failed to upload file to ftp. Please try again.";
    case BAMBU_NETWORK_ERR_CANCELED:                           return "Task canceled.";
    default:                                                   return "Failed to send the print job (code " + std::to_string(result) + ")";
    }
}

// BambuSendDiagnosis's words for a failed Bambu send, in English like the rest of the hub's messages.
static std::string diagnosis_text(BambuSendFailure f)
{
    f.ultranet_log = wxGetApp().is_ultranet_plugin_installed();
    f.log_dir      = bambu_log_dir_for_display();
    f.log_prefix   = "RemoteSend:";
    return bambu_send_failure_text(f, false).full();
}

// The print-mode route for a cloud-bound printer (SelectMachineDialog + PrintJob::process): LAN first
// when it can run, the cloud when the plug-in has one. EdgeSlicer's plug-in has no cloud printing,
// so where only the cloud is left the send is refused here, with the reason the LAN route could not
// run, instead of failing later with a bare -3120. Returns an empty string, or that refusal.
static std::string choose_cloud_bound_print_call(Prepared& p, bool lan_only, bool cloud_print_only, bool has_sdcard)
{
    const BBL::PrintParams& ps              = p.params;
    const bool              cloud_supported = bambu_cloud_print_supported(wxGetApp().is_ultranet_plugin_installed());
    if (lan_only) {
        const BambuLanSkip skip = bambu_lan_skip_reason(!ps.dev_ip.empty(), false, has_sdcard, !ps.password.empty());
        if (skip != BambuLanSkip::None) {
            BOOST_LOG_TRIVIAL(info) << "RemoteSend: skipped LAN: " << bambu_lan_skip_tag(skip) << " (lan_mode_only, no cloud)";
            BambuSendFailure f;
            f.cloud_bound  = false;
            f.lan_skip     = skip;
            f.skipped_code = BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED; // what PrintJob answers here
            return diagnosis_text(f);
        }
        p.call = "start_local_print_with_record";
        return "";
    }
    const BambuLanSkip skip = bambu_lan_skip_reason(!ps.dev_ip.empty(), cloud_print_only, has_sdcard, !ps.password.empty());
    if (skip == BambuLanSkip::None) {
        BOOST_LOG_TRIVIAL(info) << "RemoteSend: LAN first (start_local_print_with_record)"
                                << (cloud_supported ? ", cloud fallback" : ", no cloud fallback: the network plug-in has no cloud printing");
        p.call                  = "start_local_print_with_record";
        p.lan_fallback_to_cloud = cloud_supported;
        return "";
    }
    if (cloud_supported) {
        BOOST_LOG_TRIVIAL(info) << "RemoteSend: skipped LAN: " << bambu_lan_skip_tag(skip) << ", send with cloud";
        p.call     = "start_print";
        p.lan_skip = skip;
        return "";
    }
    BOOST_LOG_TRIVIAL(info) << "RemoteSend: skipped LAN: " << bambu_lan_skip_tag(skip)
                            << ", no cloud fallback: the network plug-in has no cloud printing";
    BambuSendFailure f;
    f.lan_skip        = skip;
    f.cloud_supported = false;
    return diagnosis_text(f);
}

// Upload mode for a cloud-bound printer (SendJob::process): LAN only, so every precondition must hold.
static std::string cloud_bound_upload_refusal(const BBL::PrintParams& ps, bool has_sdcard)
{
    const BambuLanSkip skip = bambu_lan_skip_reason(!ps.dev_ip.empty(), false, has_sdcard, !ps.password.empty());
    if (skip == BambuLanSkip::None) return "";
    BOOST_LOG_TRIVIAL(info) << "RemoteSend: skipped LAN: " << bambu_lan_skip_tag(skip) << ", nothing sent (no cloud route for uploads)";
    BambuSendFailure f;
    f.upload_only  = true;
    f.cloud_bound  = false;
    f.lan_skip     = skip;
    f.skipped_code = -1; // SendJob's result when nothing ran
    return diagnosis_text(f);
}

// ---------------------------------------------------------------- prepare ----

static std::pair<int, std::string> prepare_bambu(const Request& req, PartPlate* plate, std::shared_ptr<Prepared> p, std::shared_ptr<Prepared>& out)
{
    Plater*        plater = wxGetApp().plater();
    DeviceManager* dm     = wxGetApp().getDeviceManager();
    if (!dm) return { 503, "no device manager" };
    if (!wxGetApp().getAgent()) return { 503, "the network plugin is not loaded" };
    MachineObject* obj = find_machine(dm, req.printer);
    if (!obj) return { 404, "no such printer: " + req.printer };
    if (!obj->is_online()) return { 409, obj->dev_name + " is offline" };
    if (obj->is_lan_mode_printer() && !obj->has_access_right()) return { 409, obj->dev_name + " needs its access code entered on the PC first" };
    if (obj->is_in_printing()) return { 409, obj->dev_name + " is busy printing" };
    // What the send dialog asks before it lets the plate go: the nozzle sizes and rack slots of the slice against those the
    // printer reports. A print is refused where the dialog refuses; what it only warns about (and anything on an upload, which
    // starts nothing) is said in one message with the model, so force=1 never goes past something the person was not told.
    const SendNozzleCheck nozzles     = DualNozzle::check_send_nozzles(obj, plate);
    const std::string     nozzle_note = send_nozzle_sentence(nozzles, obj->dev_name, obj->is_multi_extruders());
    if (nozzles.level == SendNozzleCheck::Level::Refuse && req.mode != "upload")
        return { 409, nozzle_note + "; change the nozzles, then slice and send again" };
    std::string profile_model, notes;
    if (!same_printer_model(obj, &profile_model))
        notes = "the plate was sliced for printer model " + profile_model + " but " + obj->dev_name + " reports " + obj->printer_type;
    if (!nozzle_note.empty()) notes += (notes.empty() ? "" : "; ") + nozzle_note;
    if (!notes.empty() && !req.force) return { 409, notes + BambuReprint::FORCE_HINT };

    // preselect() made this the selected (connected) printer; a late caller still gets that here.
    if (!dm->get_selected_machine() || dm->get_selected_machine()->dev_id != obj->dev_id)
        dm->set_selected_machine(obj->dev_id, true);

    // The files the plugin uploads: the gcode 3mf, plus the configuration 3mf for cloud printers.
    if (plater->send_gcode(req.plate, nullptr) < 0) return { 500, "Abnormal print file data. Please slice again" };
    if (!obj->is_lan_mode_printer() && plater->export_config_3mf(req.plate) < 0) return { 500, "exporting the configuration 3mf failed" };
    PrintPrepareData jd;
    plater->get_print_job_data(&jd);

    p->kind               = "bambu";
    p->printer_name       = obj->dev_name;
    p->print_error_before = obj->print_error;
    BBL::PrintParams& ps  = p->params;
    ps.dev_id     = obj->dev_id;
    ps.dev_ip     = obj->dev_ip;
    ps.ftp_folder = obj->get_ftp_folder();
    ps.username   = "bblp";
    ps.password   = obj->get_access_code();
#if !BBL_RELEASE_TO_PUBLIC
    ps.use_ssl_for_ftp  = wxGetApp().app_config->get("enable_ssl_for_ftp") == "true";
    ps.use_ssl_for_mqtt = wxGetApp().app_config->get("enable_ssl_for_mqtt") == "true";
#else
    ps.use_ssl_for_ftp  = obj->local_use_ssl_for_ftp;
    ps.use_ssl_for_mqtt = obj->local_use_ssl_for_mqtt;
#endif
    ps.connection_type = obj->connection_type();
    ps.filename        = jd._3mf_path.string();
    ps.config_filename = jd._3mf_config_path.string();
    ps.plate_index     = req.plate + 1;
    // Same rule as the send dialogs: storage the printer flags as abnormal counts when the user allowed it (Orca #10981).
    const bool        has_sdcard = bambu_storage_usable_for_lan((int) obj->get_sdcard_state(), wxGetApp().app_config->get_bool("allow_abnormal_storage"));
    const std::string name       = print_name_for(plater, plate);

    if (req.mode == "print") {
        // SelectMachineDialog::on_send_print + PrintJob::process
        ps.print_type            = "from_normal";
        ps.project_name          = truncate_utf8(name, 100);
        ps.preset_name           = name + "_plate_" + std::to_string(req.plate + 1);
        ps.task_bed_type         = bed_type_to_gcode_string(plate->get_bed_type(true));
        ps.task_bed_leveling     = flag(req.bed_leveling, remembered("bed_leveling"));
        ps.task_flow_cali        = flag(req.flow_cali, remembered("flow_cali"));
        ps.task_vibration_cali   = flag(req.vibration_cali, false); // the desktop passes false here
        ps.task_record_timelapse = flag(req.timelapse, remembered("timelapse"));
        ps.task_layer_inspect    = true;
        ps.task_use_ams          = obj->has_ams() && flag(req.use_ams, true);
        ps.nozzles_info          = nozzles_info();
        // Nozzle offset calibration, the tri-state the H2 series grew: 0 = off, 1 = on, 2 = auto.
        // Only a two-nozzle machine has it - nozzles_info is non-empty for exactly those - and it
        // follows the same [print] AppConfig key the send dialog's checkbox writes, so a phone
        // send honours what the desktop was last told. Zero elsewhere leaves those payloads alone.
        if (!ps.nozzles_info.empty() && ps.nozzles_info != "[]")
            ps.auto_offset_cali = remembered("nozzle_offset_cali") ? 2 : 0;
        if (obj->is_support_ams_mapping() && ps.task_use_ams && !req.ams_mapping.empty()) {
            // slice_v1: the trays the phone picked on its preview sheet (/send/preview). The plate's
            // exported file is read back as a job and mapped exactly the way the preview and a
            // reprint map it (BambuReprint), so what the sheet showed is what is sent, and a pick the
            // printer cannot print (no such tray, another material, the wrong side) is refused here.
            const BambuReprint::Job job = BambuReprint::load_job(jd._3mf_path.string());
            if (!job.error.empty()) return { 409, job.error };
            BambuReprint::Request br;
            br.mode    = "print";
            br.mapping = req.ams_mapping;
            br.use_ams = 1;
            br.force   = true; // the nozzle sizes are asked about above; this passes nothing else
            const BambuReprint::Evaluation ev = BambuReprint::evaluate(obj, job, br);
            if (ev.status != 200) return { ev.status, ev.error };
            if (!ev.can_send) {
                const json probs = ev.preview.value("problems", json::array());
                return { 409, probs.empty() ? std::string("the filaments cannot be mapped to this printer's AMS")
                                            : probs.front().value("text", std::string("the filaments cannot be mapped")) };
            }
            ps.ams_mapping      = ev.ams_mapping;
            ps.ams_mapping2     = ev.ams_mapping2;
            ps.ams_mapping_info = ev.ams_mapping_info;
            if (obj->is_multi_extruders())
                ps.task_use_ams = BambuSendMapping::use_ams(ev.result, ps.task_use_ams);
        } else if (obj->is_support_ams_mapping() && ps.task_use_ams) {
            const std::vector<FilamentInfo> mapped = ams_mapping(obj, plate_filaments(plate), ps.ams_mapping, ps.ams_mapping2, ps.ams_mapping_info);
            // A two-extruder job printing from an external spool: BambuStudio's use_ams rule.
            if (obj->is_multi_extruders())
                ps.task_use_ams = BambuSendMapping::use_ams(mapped, ps.task_use_ams);
        } else if (!ps.task_use_ams) {
            const std::vector<FilamentInfo> fils = plate_filaments(plate);
            if (BambuSendMapping::spool_holders_feed_nozzles(obj, fils, plate_filament_map())) {
                // No AMS in the job, and every nozzle has its own spool holder: name the holder of each filament.
                std::vector<FilamentInfo> mapped = ams_mapping(obj, fils, ps.ams_mapping, ps.ams_mapping2, ps.ams_mapping_info, true);
                if (!obj->is_valid_mapping_result(mapped))
                    return { 409, "a filament of this plate has no spool holder: none that feeds a nozzle is set to its material. Set the spool on the "
                                  "printer or on the Device page, or pick the holder in the send dialog on the PC" };
                ps.task_use_ams = BambuSendMapping::spool_holders_use_ams(obj->has_ams(), mapped);
            } else if (!fils.empty()) {
                json a = json::array(), it;
                it["sourceColor"]  = fils[0].color.size() >= 9 ? fils[0].color.substr(1, 8) : fils[0].color;
                it["filamentType"] = fils[0].type;
                a.push_back(it);
                ps.ams_mapping_info = a.dump();
            }
        }
        // A printer that prints from its internal storage needs no card (Bambu Studio's could_emmc_print),
        // for the models whose LAN sends store the job there (not the P3C: MachineObject::can_lan_print_from_internal_storage).
        const bool can_print_lan = has_sdcard || obj->can_lan_print_from_internal_storage();
        if (ps.connection_type == "lan") {
            if (!can_print_lan) return { 409, "An SD card needs to be inserted before printing via LAN." };
            p->call               = "start_local_print";
            // The check is a small upload to the card: none to check against without one.
            p->verify_access_code = has_sdcard;
        } else {
            const bool        lan_only = wxGetApp().app_config->get("lan_mode_only") == "1";
            const std::string refusal  = choose_cloud_bound_print_call(*p, lan_only, obj->is_support_cloud_print_only, can_print_lan);
            if (!refusal.empty()) return { 409, refusal };
        }
    } else {
        // SendToPrinterDialog::on_ok_btn + SendJob::process: upload to the printer's storage only
        ps.project_name = name + ".gcode.3mf";
        ps.preset_name  = wxGetApp().preset_bundle->prints.get_selected_preset_name();
        ps.task_use_ams = true;
        if (ps.connection_type == "lan") {
            if (!has_sdcard) return { 409, "An SD card needs to be inserted before sending to printer." };
        } else {
            const std::string refusal = cloud_bound_upload_refusal(ps, has_sdcard);
            if (!refusal.empty()) return { 409, refusal };
        }
        p->call = "start_send_gcode_to_sdcard";
    }
    out = p;
    return { 200, "" };
}

// A print-host print that may land on a QIDI with a QIDI Box. The desktop's send dialog reads the
// Box and sends value_t<n> before the start; nobody is at a dialog here, so run_host() does the
// same read and the material-first auto-match, and refuses to start rather than let the printer
// feed what its last print left in value_t<n> (an ASA slot for a PLA plate). Any Moonraker-speaking
// target is asked - a QIDI saved under another model's preset is still a QIDI - and one whose
// model can carry a Box is refused the start when it cannot be asked. Every other target is
// untouched.
static void arm_qidi_guard(Prepared& p, PrintHostDevices::Device target, const std::string& preset_model,
                           std::vector<SnapmakerLan::FileFilament> filaments)
{
    if (target.printer_model.empty())
        target.printer_model = preset_model;
    const bool model_box = PrintHostDevices::qidi_box_capable_model(target.printer_model) ||
                           PrintHostDevices::qidi_box_capable_model(preset_model);
    if (!model_box && !PrintHostDevices::speaks_moonraker(target.host_type))
        return;
    p.qidi_guard     = true;
    p.qidi_model_box = model_box;
    p.qidi_device    = target;
    p.file_filaments = std::move(filaments);
}

// The sliced file's filaments, the way the Device page's own sw_GetFileFilamentMapping reads them:
// the project's colours and types, and which slots this plate's slice result actually used.
static std::vector<SnapmakerLan::FileFilament> file_filaments_of(PartPlate* plate)
{
    std::vector<SnapmakerLan::FileFilament> out;
    PresetBundle*                           bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return out;
    const DynamicPrintConfig   full    = bundle->full_config();
    const ConfigOptionStrings* colours = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    const ConfigOptionStrings* types   = full.option<ConfigOptionStrings>("filament_type");
    const ConfigOptionFloats*  density = full.option<ConfigOptionFloats>("filament_density");
    std::map<size_t, double>   volumes;
    if (plate && plate->is_slice_result_valid() && plate->get_slice_result())
        for (const auto& kv : plate->get_slice_result()->print_statistics.total_volumes_per_extruder)
            volumes[kv.first] = kv.second;
    for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
        SnapmakerLan::FileFilament f;
        f.index = (int) i;
        f.color = (colours && i < colours->values.size()) ? colours->values[i] : "";
        f.type  = (types && i < types->values.size()) ? types->values[i] : "";
        auto it = volumes.find(i);
        f.used  = it != volumes.end() && it->second > 0;
        if (plate && plate->is_slice_result_valid() && plate->get_slice_result())
            f.tool = GcodeArchive::gcode_tool_of(plate->get_slice_result()->output_tool_filaments, f.index);
        if (f.used) {
            const double dens = (density && i < density->values.size()) ? density->values[i] : 1.24;
            f.used_g          = it->second / 1000.0 * dens;
        }
        out.push_back(f);
    }
    return out;
}

static bool parse_mapping(const std::string& text, size_t filaments, std::vector<int>& out, std::string& error);

// The plate's filaments the way the Elegoo send dialog keys them (Plater's plate_filaments_for_send):
// type, colour, the preset's alias for the remembered CANVAS mapping, and the nozzle temperature.
// Only the ones this plate's slice result used.
static std::vector<ElegooCanvasMapping::UsedFilament> canvas_used_of(PartPlate* plate)
{
    std::vector<ElegooCanvasMapping::UsedFilament> out;
    PresetBundle*                                  bundle = wxGetApp().preset_bundle;
    if (!bundle)
        return out;
    const DynamicPrintConfig   full    = bundle->full_config();
    const ConfigOptionStrings* colours = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
    const ConfigOptionStrings* types   = full.option<ConfigOptionStrings>("filament_type");
    const ConfigOptionInts*    temps   = full.option<ConfigOptionInts>("nozzle_temperature");
    std::map<size_t, double>   volumes;
    if (plate && plate->is_slice_result_valid() && plate->get_slice_result())
        for (const auto& kv : plate->get_slice_result()->print_statistics.total_volumes_per_extruder)
            volumes[kv.first] = kv.second;
    for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
        auto it = volumes.find(i);
        if (it == volumes.end() || it->second <= 0)
            continue;
        ElegooCanvasMapping::UsedFilament u;
        u.index       = (int) i;
        u.colour      = (colours && i < colours->values.size()) ? colours->values[i] : std::string();
        u.type        = (types && i < types->values.size()) ? types->values[i] : std::string();
        u.nozzle_temp = (temps && i < temps->values.size()) ? temps->values[i] : 0;
        if (const Preset* fp = bundle->filaments.find_preset(bundle->filament_presets[i]))
            u.alias = fp->alias.empty() ? fp->name : fp->alias;
        else
            u.alias = bundle->filament_presets[i];
        out.push_back(std::move(u));
    }
    return out;
}

// The same from an archived record's filaments (no alias there: the remembered mapping then simply
// does not match, and the colour match picks).
static std::vector<ElegooCanvasMapping::UsedFilament> canvas_used_of(const std::vector<SnapmakerLan::FileFilament>& filaments)
{
    std::vector<ElegooCanvasMapping::UsedFilament> out;
    for (const SnapmakerLan::FileFilament& f : filaments) {
        if (!f.used)
            continue;
        ElegooCanvasMapping::UsedFilament u;
        u.index  = f.index;
        u.type   = f.type;
        u.colour = f.color;
        out.push_back(std::move(u));
    }
    return out;
}

// A print on what is an Elegoo Centauri Carbon 1: run_host() reads it and maps the CANVAS before
// anything is uploaded (canvas_guard_start). `mapping` is the request's "<filament>:<tray>,..."
// (0-based, the tray's position in the CANVAS list), "as_sliced" for no mapping at all (design D4),
// or "" for the dialog's automatic choice. False with `error` for a mapping that cannot be read.
static bool arm_canvas_guard(Prepared& p, PrintHostDevices::Device target, const std::string& preset_model,
                             std::vector<ElegooCanvasMapping::UsedFilament> used, size_t filament_count, const std::string& mapping,
                             std::string& error)
{
    if (target.printer_model.empty())
        target.printer_model = preset_model;
    if (target.host_type != "elegoolink" || !canvas_capable_model(target.printer_model))
        return true;
    p.canvas_guard  = true;
    p.canvas_device = target;
    p.canvas_mapping.clear();
    if (mapping == "as_sliced") {
        for (const ElegooCanvasMapping::UsedFilament& u : used)
            p.canvas_mapping[u.index] = -1;
    } else if (!mapping.empty()) {
        for (const ElegooCanvasMapping::UsedFilament& u : used)
            filament_count = std::max(filament_count, (size_t) u.index + 1);
        std::vector<int> v;
        if (!parse_mapping(mapping, filament_count, v, error))
            return false;
        for (size_t i = 0; i < v.size(); ++i)
            if (v[i] >= 0)
                p.canvas_mapping[(int) i] = v[i];
        // A mapping that names none of the used filaments would read as "the automatic choice".
        if (p.canvas_mapping.empty())
            for (const ElegooCanvasMapping::UsedFilament& u : used)
                p.canvas_mapping[u.index] = -1;
    }
    p.canvas_used = std::move(used);
    return true;
}

// "0:1,1:2" - the file's filament 0 prints on toolhead 1, filament 1 on toolhead 2.
static bool parse_mapping(const std::string& text, size_t filaments, std::vector<int>& out, std::string& error)
{
    out.assign(filaments, -1);
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t      comma = text.find(',', pos);
        const std::string item  = text.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos                     = comma == std::string::npos ? text.size() : comma + 1;
        if (item.empty())
            continue;
        const size_t colon = item.find(':');
        if (colon == std::string::npos) {
            error = "mapping wants <filament>:<toolhead> pairs, not '" + item + "'";
            return false;
        }
        int filament = -1, head = -1;
        try {
            filament = std::stoi(item.substr(0, colon));
            head     = std::stoi(item.substr(colon + 1));
        } catch (...) {
            error = "mapping wants numbers, not '" + item + "'";
            return false;
        }
        if (filament < 0 || filament >= (int) filaments) {
            error = "this file has no filament " + std::to_string(filament);
            return false;
        }
        if (head < 0 || head > 15) {
            error = "toolhead " + std::to_string(head) + " is out of range";
            return false;
        }
        out[filament] = head;
    }
    return true;
}

// A Snapmaker's status for a send decision. The cached answer (up to PROBE_TTL_MS old) is fine for
// "it is idle" - run_snapmaker asks again before the start - but a "printing" from the cache may be
// a print that ended a moment ago, so that one is asked again before the send is refused.
static SnapmakerLan::Status status_for_send(const SnapmakerLan::Device& d)
{
    SnapmakerLan::Status st = SnapmakerLan::status(d);
    if (st.online && st.printing())
        st = SnapmakerLan::status_now(d);
    return st;
}

// Work List PR 12: the printer `serial` through the signed-in Snapmaker account, or the Device tab's own cloud session when
// that is this printer's now. Fills the name, what it says and its toolheads; `d` / `st` stand in for the LAN card's.
static std::pair<int, std::string> prepare_cloud(std::string serial, Prepared& p, SnapmakerLan::Device& d, SnapmakerLan::Status& st)
{
    const std::shared_ptr<SnapmakerAccount::Account> account = SnapmakerAccount::existing();
    SnapmakerAccount::CloudPrinter                   printer;
    std::shared_ptr<SnapmakerCloudRoute::Session>    session;
    if (account && account->find(serial, printer)) {
        session             = account->session_for(printer.serial);
        serial              = printer.serial; // as its topics are named
        p.cloud_job_storage = account->storage();
        if (d.name.empty()) d.name = printer.name;
    }
    if (d.name.empty()) d.name = SnapmakerCloudRoute::name_of(serial);
    const std::string name = d.name;
    if (!session) {
        session = SnapmakerCloudRoute::live_session();
        if (!session || session->serial() != serial)
            return { PREPARE_ROUTE_GONE, name + " cannot be reached: it does not answer on your network, and the signed-in Snapmaker account does "
                                                "not have it. Log in on the Device tab, or enter the printer's address." };
    }
    const SnapmakerCloudRoute::State state = SnapmakerCloudRoute::read_state(*session, serial, 10000);
    if (!state.answered)
        return { 409, name + " did not answer through the Snapmaker cloud, so what it is doing is not known" };
    // Without its toolheads there is nothing to map to, and an unmapped start would print from whatever the
    // last job set.
    if (state.heads.empty())
        return { 409, name + " did not report its toolheads through the Snapmaker cloud, so no filament can be put on one" };
    if (state.heads.size() > (size_t) SnapmakerLan::TOOLHEAD_COUNT)
        return { 409, name + " reports more than its own four toolheads; through the Snapmaker cloud the Work List cannot use those" };
    if (state.st.state.empty())
        p.cloud_note = name + " did not say what it is doing, so the Work List cannot start it now.";
    d.id            = serial;
    st              = state.st;
    p.cloud         = true;
    p.cloud_serial  = serial;
    p.cloud_session = session;
    p.toolheads     = state.heads;
    return { 200, "" };
}

// The first used filament whose toolhead has a nozzle it was not sliced for, as the refusal of a print; ""
// when they all fit. force does not cover it: the print would come out wrong.
static std::string nozzle_refusal(const Prepared& p)
{
    for (const SnapmakerLan::FileFilament& f : p.file_filaments) {
        const int h = f.used && (size_t) f.index < p.mapping.size() ? p.mapping[f.index] : -1;
        if (h < 0 || h >= (int) p.toolheads.size())
            continue;
        const std::string why = SnapmakerLan::nozzle_misfit(f, p.toolheads[h]);
        if (!why.empty())
            return why;
    }
    return "";
}

// A Snapmaker on the LAN: no connect, no host object, just its address (SnapmakerLan).
static std::pair<int, std::string> prepare_snapmaker(const Request& req, PartPlate* plate, std::shared_ptr<Prepared> p,
                                                     std::shared_ptr<Prepared>& out)
{
    Plater* plater = wxGetApp().plater();
    const std::string lan_only = U1AccountRows::needs_lan(req.printer);
    if (!lan_only.empty())
        return { 409, lan_only };
    SnapmakerLan::Device d;
    if (!SnapmakerLan::find(req.printer.substr(3), d))
        return { 404, "no such printer: " + req.printer };
    const SnapmakerLan::Status st = status_for_send(d);
    if (!st.online)
        return { 409, d.name + " is not answering on the network" };
    if (st.login_required)
        return { 409, d.name + " asks for a login; the phone can only reach a printer that does not" };
    if (st.printing())
        return { 409, d.name + " is " + (st.state == "paused" ? "paused mid-print" : "printing") + " (" + st.filename + ")" };
    p->kind         = "snapmaker";
    p->printer_name = d.name.empty() ? d.ip : d.name;
    p->lan          = d;
    p->toolheads    = SnapmakerLan::toolheads(d);
    // The file: the plate's sliced G-code, exactly what the desktop's Snapmaker path uploads.
    fs::path source = fs::path(plate->get_tmp_gcode_path());
    boost::system::error_code ec;
    if (!fs::is_regular_file(source, ec))
        return { 409, "this plate has no G-code file; slice it again" };
    std::string name = req.name.empty() ? std::string(plater->get_export_gcode_filename(".gcode", true).ToUTF8().data()) : req.name;
    name             = fs::path(name).filename().string(); // never a directory from the phone
    if (name.empty() || name == "." || name == "..")
        name = "plate_" + std::to_string(req.plate + 1) + ".gcode";
    if (!boost::iends_with(name, ".gcode"))
        name += ".gcode";
    p->upload.source_path = source;
    p->upload.upload_path = fs::path(name);
    p->lan_filename       = name;
    p->file_filaments     = file_filaments_of(plate);
    SnapmakerLan::apply_sliced_nozzles(p->file_filaments, p->toolheads, WorkListPage::read_file_meta(source.string()));
    // The end-of-print unload the printer will do for us, if this preset asks for it. Read here,
    // on the GUI thread, with the same preset the plate was sliced against.
    if (PresetBundle* bundle = wxGetApp().preset_bundle) {
        const DynamicPrintConfig& pcfg = bundle->printers.get_edited_preset().config;
        const ConfigOptionBool* unload = pcfg.option<ConfigOptionBool>("unload_filaments_at_end");
        p->unload_supported = is_snapmaker_toolchanger(pcfg);
        p->unload_at_end    = unload != nullptr && unload->value && p->unload_supported;
        // The preset is only the default. The send sheet - like the desktop's send dialog - can
        // say otherwise for this print, in either direction, as long as the printer is one that
        // can do it at all.
        if (!req.unload_at_end.empty() && p->unload_supported)
            p->unload_at_end = req.unload_at_end == "1" || req.unload_at_end == "true";
    }
    if (req.mode == "print") {
        std::string error;
        if (req.mapping.empty())
            p->mapping = SnapmakerLan::auto_match(p->file_filaments, p->toolheads);
        else if (!parse_mapping(req.mapping, p->file_filaments.size(), p->mapping, error))
            return { 400, error };
        using Kind = SnapmakerLan::MapFault::Kind;
        for (const SnapmakerLan::MapFault& fault : SnapmakerLan::mapping_faults(p->file_filaments, p->mapping, p->toolheads)) {
            if (fault.kind == Kind::Unmapped)
                return { 400, "filament " + std::to_string(fault.filament + 1) + " has no toolhead; every filament the file uses needs one" };
            if (fault.kind == Kind::NoSuchToolhead)
                return { 400, p->printer_name + " has " + std::to_string(p->toolheads.size()) + " toolheads, so there is no toolhead " +
                                  std::to_string(fault.toolhead + 1) };
            if (fault.kind == Kind::Nozzle && !req.preview) // the preview shows it on the sheet
                return { 409, fault.detail };
            // A toolhead with nothing in it cannot print: say so before the file goes up.
            if (fault.kind == Kind::Empty && !req.force)
                return { 409, "toolhead " + std::to_string(fault.toolhead + 1) + " is empty; load it, pick another, or send force=1" };
        }
    }
    out = p;
    return { 200, "" };
}

static std::pair<int, std::string> prepare_host(const Request& req, PartPlate* plate, std::shared_ptr<Prepared> p, std::shared_ptr<Prepared>& out)
{
    Plater*             plater = wxGetApp().plater();
    PresetBundle*       bundle = wxGetApp().preset_bundle;
    DynamicPrintConfig& cfg    = bundle->printers.get_edited_preset().config;
    std::shared_ptr<PrintHost> host;
    if (req.printer == "connect") {
        wxGetApp().get_connect_host(host);
        if (!host) return { 409, "no Snapmaker printer is connected on the PC's Device tab" };
        p->kind         = "connect";
        p->printer_name = "Snapmaker " + host->get_host();
    } else if (req.printer.compare(0, 3, "ph:") == 0) {
        // One of this model's devices, by id. The address and credentials come from the device,
        // not from the preset - the preset may have no print_host at all.
        if (bundle->use_bbl_network()) return { 409, "the current printer preset sends through the Bambu network; pick that printer by its id" };
        const std::string        model_key = PrintHostDevices::current_model_key(*bundle);
        PrintHostDevices::Device d;
        if (!PrintHostDevices::find(model_key, req.printer.substr(3), d))
            return { 404, "no such device for this printer model: " + req.printer };
        if (d.address.empty()) return { 409, d.display_name() + " has no address" };
        DynamicPrintConfig dev_cfg = PrintHostDevices::config_for(d, cfg);
        host.reset(PrintHost::get_print_host(&dev_cfg, false));
        if (!host) return { 500, "unsupported host type" };
        p->kind         = "printhost";
        p->printer_name = d.display_name();
        p->device_id    = d.id;
        p->model_key    = model_key;
        // Where the last plate went, so the desktop send dialog and the Device tab preselect the
        // printer the phone just used. Recorded here rather than after the upload, exactly as the
        // desktop records it when its dialog is confirmed: it is the choice, not the outcome.
        if (!req.preview) {
            try {
                PrintHostDevices::set_last_used(model_key, d.id);
            } catch (...) {}
        }
    } else {
        if (bundle->use_bbl_network()) return { 409, "the current printer preset sends through the Bambu network; pick that printer by its id" };
        const std::string url = cfg.opt_string("print_host");
        if (url.empty()) return { 409, "the printer preset has no print host address" };
        host.reset(PrintHost::get_print_host(&cfg, false));
        if (!host) return { 500, "unsupported host type" };
        p->kind         = "printhost";
        p->printer_name = std::string(host->get_name()) + " " + url;
    }
    const bool want_print = req.mode == "print";
    if (want_print && !host->get_post_upload_actions().has(PrintHostPostUploadAction::StartPrint))
        return { 409, std::string(host->get_name()) + " cannot start a print after the upload" };
    // Moonraker::upload with StartPrint stops at the PC's preprint page (WebPreprintDialog). Upload
    // first, then start the file over the MQTT channel like the page's own Print button does.
    if (want_print && dynamic_cast<Moonraker*>(host.get()) != nullptr) {
        if (dynamic_cast<Moonraker_Mqtt*>(host.get()) == nullptr) return { 409, "this Moonraker host can only start prints from the PC's preprint page" };
        p->two_step = true;
    }
    // The file: the plate's sliced G-code (what the Snapmaker path uploads), or the gcode 3mf when a
    // Bambu printer sits behind a print host (Plater::priv::on_action_print_plate, use_3mf).
    const bool use_3mf = bundle->is_bbl_vendor();
    fs::path   source;
    if (use_3mf) {
        if (plater->send_gcode(req.plate, nullptr) < 0) return { 500, "Abnormal print file data. Please slice again" };
        PrintPrepareData jd;
        plater->get_print_job_data(&jd);
        source = jd._3mf_path;
    } else {
        source = fs::path(plate->get_tmp_gcode_path());
        boost::system::error_code ec;
        if (!fs::is_regular_file(source, ec)) return { 409, "this plate has no G-code file; slice it again" };
    }
    const char* ext  = use_3mf ? ".gcode.3mf" : ".gcode";
    std::string name = req.name;
    if (name.empty()) name = plater->get_export_gcode_filename(ext, true).ToUTF8().data();
    name = fs::path(name).filename().string(); // never a directory from the phone
    if (name.empty() || name == "." || name == "..") name = "plate_" + std::to_string(req.plate + 1) + ext;
    p->host                = host;
    p->upload.use_3mf      = use_3mf;
    p->upload.source_path  = source;
    p->upload.upload_path  = fs::path(name);
    p->upload.post_action  = (want_print && !p->two_step) ? PrintHostPostUploadAction::StartPrint : PrintHostPostUploadAction::None;
    // A print on what may be a QIDI with a QIDI Box: run_host() reads the Box and maps it first.
    if (want_print && p->kind == "printhost") {
        PrintHostDevices::Device target;
        if (!p->device_id.empty())
            PrintHostDevices::find(p->model_key, p->device_id, target);
        else
            target = PrintHostDevices::from_config(cfg);
        auto* model_opt = cfg.option<ConfigOptionString>("printer_model");
        arm_qidi_guard(*p, target, model_opt ? model_opt->value : std::string(), file_filaments_of(plate));
        // ... or on an Elegoo Centauri Carbon 1: run() checks it is idle and maps the CANVAS first.
        std::string error;
        if (!arm_canvas_guard(*p, target, model_opt ? model_opt->value : std::string(), canvas_used_of(plate),
                              bundle->filament_presets.size(), req.mapping, error))
            return { 400, error };
    }
    out                    = p;
    return { 200, "" };
}

std::pair<int, std::string> preselect(const Request& req, bool& wait)
{
    wait = false;
    if (req.printer.empty()) return { 400, "printer is required" };
    if (req.printer == "host" || req.printer == "connect" || req.printer.compare(0, 3, "sm:") == 0 ||
        req.printer.compare(0, 3, "ph:") == 0)
        return { 200, "" };
    DeviceManager* dm = wxGetApp().getDeviceManager();
    if (!dm) return { 503, "no device manager" };
    MachineObject* obj = find_machine(dm, req.printer);
    if (!obj) return { 404, "no such printer: " + req.printer };
    if (!obj->is_online()) return { 409, obj->dev_name + " is offline" };
    if (obj->is_lan_mode_printer() && !obj->has_access_right()) return { 409, obj->dev_name + " needs its access code entered on the PC first" };
    // SelectMachineDialog::on_selection_changed: the picked printer becomes the selected one, which
    // connects to it; its SD card / printing state arrives with the first push afterwards.
    MachineObject* selected = dm->get_selected_machine();
    if (!selected || selected->dev_id != obj->dev_id) {
        dm->set_selected_machine(obj->dev_id, true);
        wait = true;
    } else if (!obj->is_connected()) {
        wait = true;
    }
    return { 200, "" };
}

bool printer_ready(const std::string& printer)
{
    DeviceManager* dm = wxGetApp().getDeviceManager();
    if (!dm) return true;
    MachineObject* obj = find_machine(dm, printer);
    if (!obj) return true;
    return obj->is_connected() && obj->get_sdcard_state() != MachineObject::SdcardState::NO_SDCARD;
}

// Whether the plate's slice can be sent as it is (GUI thread). The project is applied to the plate first, since a phone can
// ask for a plate nobody looked at after a setting or a model was changed; the plate the PC shows does not change.
static std::pair<int, std::string> plate_sendable(const Request& req)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return { 503, "no plater" };
    PartPlateList& plates = plater->get_partplate_list();
    if (req.plate < 0 || req.plate >= plates.get_plate_count()) return { 404, "no such plate" };
    if (plater->is_background_process_slicing()) return { 409, "the slicer is slicing" };
    const SlicedPlate::Check check = plater->recheck_sliced_plates(req.plate);
    if (!check.ready()) return { 409, SlicedPlate::remote_refusal(check) };
    PartPlate* plate = plates.get_plate(req.plate);
    if (plate->get_slice_result() == nullptr || !plate->is_slice_result_ready_for_print())
        return { 409, "the slice of this plate cannot be printed; slice it again first" };
    return { 200, "" };
}

// Ultra: everything the G-code archive wants about this plate, read on the GUI thread; the file name and the printer
// identity are what the caller worked out. Never fails a send.
static void fill_archive_meta(Prepared& p, int plate, const char* source)
{
    try {
        GcodeArchive::Meta m = GcodeArchive::meta_for_plate(plate, p.mode);
        m.printer_id   = p.printer_id;
        m.printer_kind = p.kind;
        m.printer_name = p.printer_name;
        m.source       = source;
        if (p.kind == "snapmaker") {
            m.file_name = p.lan_filename;
            // The wire form /api/plates/{i}/send takes, so a reprint replays it as a copy.
            std::string wire;
            for (size_t i = 0; i < p.mapping.size(); ++i) {
                if (p.mapping[i] < 0) continue;
                if (!wire.empty()) wire += ",";
                wire += std::to_string((int) i) + ":" + std::to_string(p.mapping[i]);
            }
            m.mapping = wire;
            m.unload_at_end = p.unload_at_end;
        } else if (p.kind == "bambu") {
            // The plugin uploads the gcode 3mf; project_name is the print's name, with the
            // extension only in the upload branch.
            m.file_name = p.params.project_name;
            if (!boost::iends_with(m.file_name, ".3mf")) m.file_name += ".gcode.3mf";
        } else {
            m.file_name = p.upload.upload_path.string();
        }
        // Stage 1d: a phone send should deduct filament in Spoolman exactly as a desktop one
        // does. The desktop calls SpoolmanDialog::deduct_after_send_async() from
        // Plater::print_job_finished and SSWCP's print start; the print-host and Snapmaker-LAN
        // phone paths never had a call site, so the preference was silently half true. The gate
        // is read here, on the GUI thread, because Spoolman::base_url() and the preference both
        // read AppConfig - run() only fires it, and only when the send actually worked.
        if (p.kind == "printhost" || p.kind == "snapmaker") {
            AppConfig* cfg     = wxGetApp().app_config;
            p.spoolman_deduct  = Spoolman::enabled() && cfg && cfg->get("spoolman_deduct") == "true";
            m.spoolman_deduct  = p.spoolman_deduct;
        }
        p.archive_meta = std::move(m);
    } catch (...) {}
}

std::pair<int, std::string> prepare(const Request& req, std::shared_ptr<Prepared>& out)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return { 503, "no plater" };
    if (req.mode != "upload" && req.mode != "print") return { 400, "mode must be upload or print" };
    if (req.mode == "print" && !req.confirm) return { 400, "starting a print needs confirm=1" };
    if (req.printer.empty()) return { 400, "printer is required" };
    std::pair<int, std::string> sendable = plate_sendable(req);
    if (sendable.first != 200) return sendable;
    PartPlateList& plates = plater->get_partplate_list();
    PartPlate*     plate  = plates.get_plate(req.plate);
    // The export helpers and the file name work on the current plate, exactly as the dialogs do.
    // A preview leaves the PC's shown plate alone: it reads the plate's own slice result and
    // G-code, and names the file with export_name_for(); nothing is uploaded from it.
    if (!req.preview && plates.get_curr_plate_index() != req.plate) {
        plater->select_plate(req.plate, false);
        sendable = plate_sendable(req);
        if (sendable.first != 200) return sendable;
    }

    auto p        = std::make_shared<Prepared>();
    p->mode       = req.mode;
    p->plate      = req.plate;
    p->dry_run    = req.dry_run || env_flag("SNORCA_SEND_DRYRUN");
    p->printer_id = req.printer;
    std::pair<int, std::string> rc;
    if (req.printer.compare(0, 3, "sm:") == 0)                  rc = prepare_snapmaker(req, plate, p, out);
    else if (req.printer == "host" || req.printer == "connect"
             || req.printer.compare(0, 3, "ph:") == 0)          rc = prepare_host(req, plate, p, out);
    else                                                        rc = prepare_bambu(req, plate, p, out);
    if (rc.first == 200 && out)
        fill_archive_meta(*p, req.plate, "phone");
    return rc;
}

std::vector<SnapmakerLan::FileFilament> plate_filaments(int plate)
{
    Plater* plater = wxGetApp().plater();
    return file_filaments_of(plater != nullptr ? plater->get_partplate_list().get_plate(plate) : nullptr);
}

std::shared_ptr<Prepared> prepare_by_ip(const SnapmakerLan::Device& printer, int plate, const std::string& mode, const std::string& file_name,
                                        const std::vector<int>& mapping, bool unload_at_end,
                                        const SnapmakerLan::PrintPreferences& preferences)
{
    auto p                = std::make_shared<Prepared>();
    p->kind               = "snapmaker";
    p->mode               = mode;
    p->plate              = plate;
    p->printer_id         = "sm:" + printer.id;
    p->printer_name       = printer.name.empty() ? printer.ip : printer.name;
    p->lan                = printer;
    p->lan_filename       = file_name;
    p->file_filaments     = plate_filaments(plate);
    p->mapping            = mode == "print" ? mapping : std::vector<int>();
    p->unload_supported   = true;
    p->unload_at_end      = unload_at_end && mode == "print";
    p->preferences        = mode == "print" ? preferences : SnapmakerLan::PrintPreferences();
    p->history_connection = "snapmaker_lan";
    fill_archive_meta(*p, plate, "desktop");
    if (mode != "print") // as on the desktop's other send to a U1: the filament goes with the print
        p->spoolman_deduct = p->archive_meta.spoolman_deduct = false;
    return p;
}

// ------------------------------------------------- stage 2: send an archived file ----

// The record's filaments, back in the shape a Snapmaker send wants. The sidecar only lists the
// slots the plate actually used, each with its real index, so the gaps between them are filled in
// as unused - the mapping is indexed by the file's filament number, not by position in the list.
std::vector<SnapmakerLan::FileFilament> file_filaments_of_record(const json& j)
{
    std::vector<SnapmakerLan::FileFilament> out;
    if (!j.contains("filaments") || !j["filaments"].is_array())
        return out;
    int highest = -1;
    for (const json& f : j["filaments"])
        highest = std::max(highest, f.is_object() ? f.value("index", -1) : -1);
    for (int i = 0; i <= highest; ++i) {
        SnapmakerLan::FileFilament f;
        f.index = i;
        f.used  = false;
        out.push_back(f);
    }
    for (const json& f : j["filaments"]) {
        if (!f.is_object()) continue;
        const int i = f.value("index", -1);
        if (i < 0 || i >= (int) out.size()) continue;
        out[i].color  = f.value("colour", std::string());
        out[i].type   = f.value("type", std::string());
        out[i].used_g = f.value("grams", 0.0);
        out[i].tool   = f.value("tool", -1);
        out[i].used   = true;
    }
    return out;
}

// Which of the four send kinds a printer id names, without asking anything. "ph:<device>" - one of
// a printer model's print-host devices (Moonraker, PrusaLink, OctoPrint, FlashForge, Elegoo...) -
// is a print host like the preset's own "host"; it used to fall through to "bambu", so every
// record sent to such a device was refused a reprint as "sent to a printhost printer and ph:... is
// a bambu one".
std::string printer_kind_of(const std::string& id)
{
    if (id.compare(0, 3, "sm:") == 0) return "snapmaker";
    if (id == "host")                 return "printhost";
    if (id.compare(0, 3, "ph:") == 0) return "printhost";
    if (id == "connect")              return "connect";
    return "bambu";
}

static std::string kind_of_printer(const std::string& id) { return printer_kind_of(id); }

// ------------------------------------------------- a Bambu reprint (BambuReprint) ----

// The name the print is given: the file's name without its extension, as the desktop's send
// dialog names a plate after its export name (print_name_for).
static std::string print_name_of_record(const GcodeArchive::Record& rec)
{
    std::string name = rec.json.value("sent_name", std::string());
    if (name.empty()) name = rec.file;
    name = fs::path(name).filename().string();
    for (const char* ext : { ".gcode.3mf", ".3mf" })
        if (boost::iends_with(name, ext)) { name.resize(name.size() - std::strlen(ext)); break; }
    name = drop_characters(name, "<>[]:/\\|?*\"");
    return name.empty() ? std::string("reprint") : name;
}

// The printer's answer to the desktop's own get_auto_nozzle_mapping query (SelectMachineDialog::
// check_nozzle_mapping), for the preview: advisory, exactly as there - a refusal or silence never
// stops the send; the plug-in asks again while sending and goes without "nozzle_mapping" then.
static json nozzle_mapping_probe(const std::string& printer, const std::string& request)
{
    json out = { { "applies", true }, { "state", "no_answer" } };
    auto seq = std::make_shared<std::string>();
    on_main([seq, printer, request]() {
        DeviceManager* dm  = wxGetApp().getDeviceManager();
        MachineObject* obj = dm ? find_machine(dm, printer) : nullptr;
        if (obj) *seq = obj->command_get_auto_nozzle_mapping(request);
    }, 5000);
    if (seq->empty()) return out;
    for (int i = 0; i < 24; ++i) { // up to 6 s: the phone is waiting on this answer
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        auto reply = std::make_shared<MachineObject::NozzleMappingReply>();
        on_main([reply, printer]() {
            DeviceManager* dm = wxGetApp().getDeviceManager();
            if (MachineObject* obj = dm ? find_machine(dm, printer) : nullptr) *reply = obj->m_nozzle_mapping_reply;
        }, 3000);
        if (reply->valid && reply->sequence_id == *seq) {
            const bool refused = BambuNozzleMapping::reply_is_refusal(reply->result);
            out["state"] = refused ? "refused" : "accepted";
            if (refused) out["reason"] = reply->reason.empty() ? reply->result : reply->reason;
            return out;
        }
    }
    return out;
}

// prepare_from_record() for a Bambu printer, and the preview when `preview` is set. The record's
// .gcode.3mf is the job (BambuReprint::load_job); the printer is selected and waited for the way
// /api/plates/{i}/send does it; BambuReprint::evaluate() makes the send dialog's checks and its AMS
// mapping on the GUI thread; the parameters are PrintJob's, filled from the job instead of the
// plater, for the same run_bambu().
static std::pair<int, std::string> prepare_bambu_record(const Request& req, const GcodeArchive::Record& rec, const std::string& printer,
                                                        const std::string& recorded, const std::string& recorded_kd,
                                                        const std::string& record_model, bool same_printer, const std::string& mode,
                                                        std::shared_ptr<Prepared>& out, json* preview)
{
    if (!boost::iends_with(rec.file, ".3mf"))
        return { 409, "this record is not a sliced Bambu job (.gcode.3mf), so it cannot go to a Bambu printer" };
    auto job = std::make_shared<BambuReprint::Job>(BambuReprint::load_job(rec.path));
    if (!job->error.empty()) return { 409, job->error };

    // Select the printer (which connects it) and give its status a moment, as a plate send does.
    Request sel = req;
    sel.printer = printer;
    auto rc   = std::make_shared<std::pair<int, std::string>>(500, "not run");
    auto wait = std::make_shared<bool>(false);
    if (req.worklist_auto) {
        // Work List PR 8b: an automatic start never selects a printer (D2: that would connect it and
        // switch a window's Device tab under a person). This window must already have it selected,
        // connected, in LAN-only mode.
        if (preview) return { 400, "an automatic start has no preview" };
        if (!on_main([rc, printer]() {
                DeviceManager* dm  = wxGetApp().getDeviceManager();
                MachineObject* obj = dm ? find_machine(dm, printer) : nullptr;
                MachineObject* cur = dm ? dm->get_selected_machine() : nullptr;
                if (!obj) *rc = { 404, "no such printer: " + printer };
                else if (!cur || cur->dev_id != obj->dev_id) *rc = { 409, "it is not the selected printer of this window" };
                else if (!obj->is_connected()) *rc = { 409, "this window is not connected to it" };
                else if (!obj->is_lan_mode_printer()) *rc = { 409, "it is not in LAN-only mode" };
                else *rc = { 200, "" };
            }, 10000))
            return { 503, "the slicer is busy" };
        if (rc->first != 200) return *rc;
    } else {
        if (!on_main([rc, wait, sel]() { *rc = preselect(sel, *wait); }, 30000)) return { 503, "the slicer is busy" };
        if (rc->first != 200) return *rc;
    }
    if (*wait) {
        auto ready = std::make_shared<bool>(false);
        for (int i = 0; i < 30 && !*ready; ++i) { // up to 15 s
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            on_main([ready, printer]() { *ready = printer_ready(printer); }, 3000);
        }
    }

    BambuReprint::Request br;
    br.mode               = mode;
    br.mapping            = req.ams_mapping;
    br.bed_leveling       = req.bed_leveling;
    br.flow_cali          = req.flow_cali;
    br.timelapse          = req.timelapse;
    br.use_ams            = req.use_ams;
    br.nozzle_offset_cali = req.nozzle_offset_cali;
    br.force              = req.force;
    br.preview            = preview != nullptr;
    br.worklist           = !req.worklist_job.empty();
    if (!req.worklist_auto) br.accepted_warnings = req.accepted_warnings;

    auto       ev         = std::make_shared<BambuReprint::Evaluation>();
    auto       p          = std::make_shared<Prepared>();
    auto       tmodel     = std::make_shared<std::string>();
    auto       lan_only   = std::make_shared<bool>(false);
    auto       cloud_only = std::make_shared<bool>(false);
    BambuReprint::AutoStartCheck auto_check;
    const bool                   automatic = req.worklist_auto;
    if (automatic) {
        auto_check.expected_mapping = req.ams_mapping;
        auto_check.verified         = req.worklist_verified;
        auto_check.colour_ignore    = req.worklist_colour_ignore;
    }
    const bool ran        = on_main([ev, p, job, br, printer, tmodel, lan_only, cloud_only, automatic, auto_check]() {
        DeviceManager* dm = wxGetApp().getDeviceManager();
        if (!dm) { ev->status = 503; ev->error = "no device manager"; return; }
        if (!wxGetApp().getAgent()) { ev->status = 503; ev->error = "the network plugin is not loaded"; return; }
        MachineObject* obj = find_machine(dm, printer);
        if (!obj) { ev->status = 404; ev->error = "no such printer: " + printer; return; }
        *tmodel = obj->printer_type;
        BambuReprint::Printer snap;
        *ev     = BambuReprint::evaluate(obj, *job, br, &snap);
        // Work List PR 8b: what a person would have seen on the sheet, checked without one.
        if (automatic) {
            const std::string why = BambuReprint::auto_start_refusal(snap, *job, *ev, auto_check);
            if (!why.empty()) {
                BOOST_LOG_TRIVIAL(warning) << "RemoteSend: Work List automatic start refused: " << why;
                ev->status = 409;
                ev->error  = "Not sent by itself: " + why + ".";
                return;
            }
        }
        if (ev->status != 200) return;
        // What PrintJob reads off the printer (SelectMachineDialog::on_send_print).
        p->printer_name       = obj->dev_name;
        p->print_error_before = obj->print_error;
        BBL::PrintParams& ps  = p->params;
        ps.dev_id     = obj->dev_id;
        ps.dev_ip     = obj->dev_ip;
        ps.ftp_folder = obj->get_ftp_folder();
        ps.username   = "bblp";
        ps.password   = obj->get_access_code();
#if !BBL_RELEASE_TO_PUBLIC
        ps.use_ssl_for_ftp  = wxGetApp().app_config->get("enable_ssl_for_ftp") == "true";
        ps.use_ssl_for_mqtt = wxGetApp().app_config->get("enable_ssl_for_mqtt") == "true";
#else
        ps.use_ssl_for_ftp  = obj->local_use_ssl_for_ftp;
        ps.use_ssl_for_mqtt = obj->local_use_ssl_for_mqtt;
#endif
        ps.connection_type = obj->connection_type();
        *lan_only          = wxGetApp().app_config->get("lan_mode_only") == "1";
        *cloud_only        = obj->is_support_cloud_print_only;
        // Only a printer that maps AMS slots gets the mapping (SelectMachineDialog::on_send_print).
        if (!obj->is_support_ams_mapping()) ev->ams_mapping = ev->ams_mapping2 = ev->ams_mapping_info = "";
        ev->use_ams = ev->use_ams && obj->has_ams();
    }, 20000);
    if (!ran) return { 503, "the slicer is busy" };
    if (ev->status != 200 && ev->needs_person && !automatic)
        return { PREPARE_NEEDS_PERSON, "Not started: " + ev->error + ". Press Start on the PC to see this warning and decide." };
    if (ev->status != 200) return { ev->status, ev->error };
    // The record's model against the target's, by name (#159): the same rule the Reprint list applies.
    if (!same_printer) {
        const std::string why = GcodeArchive::reprint_target_refusal(recorded, recorded_kd, record_model, printer, "bambu", *tmodel,
                                                                     GcodeArchive::model_names());
        if (!why.empty()) return { 409, why };
    }

    if (preview) {
        json& o     = *preview;
        o           = ev->preview;
        o["record"] = rec.id;
        o["mode"]   = mode;
        o["file"]   = rec.file;
        if (!ev->nozzle_mapping_request.empty() && ev->can_send)
            o["nozzle_mapping"] = nozzle_mapping_probe(printer, ev->nozzle_mapping_request);
        return { 200, "" };
    }

    if (mode == "print" && !ev->can_send) {
        const json probs = ev->preview.value("problems", json::array());
        return { 409, probs.empty() ? std::string("the filaments cannot be mapped to this printer's AMS")
                                    : probs.front().value("text", std::string("the filaments cannot be mapped")) };
    }

    p->kind               = "bambu";
    p->mode               = mode;
    p->plate              = -1;
    p->dry_run            = req.dry_run || env_flag("SNORCA_SEND_DRYRUN");
    p->printer_id         = printer;
    p->from_record        = true;
    p->record_id          = rec.id;
    p->upload.source_path = fs::path(rec.path);

    BBL::PrintParams& ps   = p->params;
    const std::string name = print_name_of_record(rec);
    ps.filename            = rec.path;   // the archived .gcode.3mf is the file the plug-in uploads
    ps.config_filename     = "";         // no configuration 3mf: that only serves a cloud print
    ps.plate_index         = job->plate; // the plate number inside the file (Metadata/plate_<n>.gcode)
    const bool has_sdcard  = ev->has_sdcard;
    if (mode == "print") {
        // SelectMachineDialog::on_send_print + PrintJob::process, with the job's own data.
        ps.print_type                = "from_normal";
        ps.project_name              = truncate_utf8(name, 100);
        ps.preset_name               = name + "_plate_" + std::to_string(job->plate);
        ps.task_bed_type             = job->bed_type;
        ps.task_bed_leveling         = ev->bed_leveling;
        ps.task_flow_cali            = ev->flow_cali;
        ps.task_vibration_cali       = false; // the desktop passes false here
        ps.task_record_timelapse     = ev->timelapse;
        ps.task_layer_inspect        = true;
        ps.task_use_ams              = ev->use_ams;
        // A two-extruder job printing from an external spool: BambuStudio's use_ams rule.
        if (job->dual() && ps.task_use_ams)
            ps.task_use_ams = BambuSendMapping::use_ams(ev->result, true);
        else if (ev->spool_holders)
            ps.task_use_ams = ev->holders_use_ams;
        ps.nozzles_info              = ev->nozzles_info;
        ps.auto_offset_cali          = ev->auto_offset_cali;
        ps.ams_mapping               = ev->ams_mapping;
        ps.ams_mapping2              = ev->ams_mapping2;
        ps.ams_mapping_info          = ev->ams_mapping_info;
        ps.nozzle_mapping_request    = ev->nozzle_mapping_request;
        ps.extruder_cali_manual_mode = 0; // no PA-mode switch in this fork: Bambu Studio's default
        if (ps.connection_type == "lan") {
            if (!has_sdcard) return { 409, "An SD card needs to be inserted before printing via LAN." };
            p->call               = "start_local_print";
            p->verify_access_code = true;
        } else if (automatic) {
            // Work List PR 8b: never the cloud-bound route (its LAN send records the task with the
            // cloud, and it may fall back to a cloud print) for an automatic start.
            return { 409, "Not sent by itself: the printer is bound to a Bambu account, not in LAN-only mode." };
        } else {
            const std::string refusal = choose_cloud_bound_print_call(*p, *lan_only, *cloud_only, has_sdcard);
            if (!refusal.empty()) return { 409, refusal };
        }
    } else {
        // SendToPrinterDialog::on_ok_btn + SendJob::process: upload to the printer's storage only.
        ps.project_name = name + ".gcode.3mf";
        ps.preset_name  = name;
        ps.task_use_ams = true;
        if (ps.connection_type == "lan") {
            if (!has_sdcard) return { 409, "An SD card needs to be inserted before sending to printer." };
        } else {
            const std::string refusal = cloud_bound_upload_refusal(ps, has_sdcard);
            if (!refusal.empty()) return { 409, refusal };
        }
        p->call = "start_send_gcode_to_sdcard";
    }
    out = p;
    return { 200, "" };
}

std::pair<int, std::string> preview_record(const Request& req, json& out)
{
    if (req.record.empty()) return { 400, "record is required" };
    const GcodeArchive::Record rec = GcodeArchive::find(req.record);
    if (rec.id.empty()) return { 404, "no such record: " + req.record };
    boost::system::error_code ec;
    if (rec.path.empty() || !fs::is_regular_file(fs::path(rec.path), ec))
        return { 409, "the file of record " + rec.id + " is gone (evicted, or the archive folder moved); it cannot be sent again" };
    const json&       j           = rec.json;
    const json        jp          = (j.contains("printer") && j["printer"].is_object()) ? j["printer"] : json::object();
    const std::string recorded    = jp.value("id", std::string());
    const std::string recorded_kd = jp.value("kind", std::string());
    const std::string printer     = req.printer.empty() ? recorded : req.printer;
    if (printer.empty()) return { 409, "this record does not say which printer it went to; name one with printer=" };
    const std::string kind = printer_kind_of(printer);
    if (kind != "bambu") return { 409, "only a reprint to a Bambu printer has a mapping preview; send it directly" };
    const std::string record_model = jp.value("model", std::string());
    const bool        same_printer = GcodeArchive::reprint_in_place_allowed(recorded, printer);
    if (!same_printer) {
        const std::string why = GcodeArchive::reprint_target_refusal(recorded, recorded_kd, record_model, printer, kind, record_model,
                                                                     GcodeArchive::model_names());
        if (!why.empty()) return { 409, why };
    }
    const std::string mode = req.mode.empty() ? std::string("print") : req.mode;
    if (mode != "upload" && mode != "print") return { 400, "mode must be upload or print" };
    std::shared_ptr<Prepared> unused;
    return prepare_bambu_record(req, rec, printer, recorded, recorded_kd, record_model, same_printer, mode, unused, &out);
}

// ------------------------------------------------- slice_v1: a plate send's preview ----

static const char* slot_policy_name(PrintHostDevices::SlotSendPolicy p)
{
    using P = PrintHostDevices::SlotSendPolicy;
    switch (p) {
    case P::NotApplicable: return "not_applicable";
    case P::Start: return "start";
    case P::UploadOnlyBusy: return "upload_only_busy";
    case P::UploadOnlyNoProbe: return "upload_only_no_probe";
    case P::NeedsMapping: return "needs_mapping";
    case P::ConfirmTypeMismatch: return "type_mismatch";
    case P::StartAsSliced: return "start_as_sliced";
    case P::MappedToEmpty: return "mapped_to_empty";
    case P::UploadOnlyInconsistent: return "upload_only_inconsistent";
    }
    return "";
}

static std::vector<SliceV1::SheetFilament> sheet_filaments(const std::vector<SnapmakerLan::FileFilament>& fils)
{
    std::vector<SliceV1::SheetFilament> out;
    for (const SnapmakerLan::FileFilament& f : fils) {
        if (!f.used) continue;
        SliceV1::SheetFilament s;
        s.index = f.index;
        s.type  = f.type;
        s.color = f.color;
        s.grams = f.used_g;
        out.push_back(s);
    }
    return out;
}

static std::vector<SliceV1::SheetTarget> sheet_slots(const std::vector<PrintHostDevices::Slot>& slots)
{
    std::vector<SliceV1::SheetTarget> out;
    for (size_t i = 0; i < slots.size(); ++i) {
        SliceV1::SheetTarget t;
        t.label = PrintHostDevices::slot_tile_label(slots, (int) i);
        t.id    = t.label;
        t.wire  = std::to_string(i); // the position, what /send's mapping names
        t.type  = slots[i].type;
        t.color = slots[i].loaded ? slots[i].color : std::string();
        t.ready = slots[i].loaded;
        out.push_back(t);
    }
    return out;
}

// What the DeviceManager holds for a Bambu printer, read without selecting or connecting it (GUI thread).
static SliceV1::CachedPrinter cached_printer(const std::string& printer)
{
    SliceV1::CachedPrinter c;
    DeviceManager* dm  = wxGetApp().getDeviceManager();
    MachineObject* obj = dm ? find_machine(dm, printer) : nullptr;
    if (!obj) return c;
    c.known     = true;
    c.name      = obj->dev_name;
    c.online    = obj->is_online();
    c.connected = obj->is_connected();
    if (obj->last_update_time.time_since_epoch().count() > 0)
        c.age_s = std::chrono::duration<double>(std::chrono::system_clock::now() - obj->last_update_time).count();
    return c;
}

// A Bambu printer: the plate's file exported the way a send exports it, read back as a job and put
// through the reprint preview (BambuReprint::evaluate) - the send dialog's checks and AMS mapping.
// Without req.live the printer is never selected or connected: the preview is built from the
// DeviceManager's current state of it (source "cached"), or, with none usable, says so (source
// "none", needs_live) so the app can ask again with live=1.
static std::pair<int, std::string> preview_plate_bambu(const Request& req, const std::string& mode, json& out)
{
    auto rc     = std::make_shared<std::pair<int, std::string>>(500, "not run");
    auto wait   = std::make_shared<bool>(false);
    auto cached = std::make_shared<SliceV1::CachedPrinter>();
    auto used   = std::make_shared<std::vector<SnapmakerLan::FileFilament>>();
    if (!on_main([rc, wait, cached, used, req]() {
            *rc = plate_sendable(req);
            if (rc->first != 200) return;
            if (req.live) {
                *rc = preselect(req, *wait);
                return;
            }
            *cached = cached_printer(req.printer);
            *used   = file_filaments_of(wxGetApp().plater()->get_partplate_list().get_plate(req.plate));
        }, 30000))
        return { 503, "the slicer is busy" };
    if (rc->first != 200) return *rc;
    if (!req.live) {
        const std::string why = SliceV1::cached_state_problem(*cached);
        if (!why.empty()) {
            out            = SliceV1::no_state_sheet(sheet_filaments(*used), why, cached->age_s);
            out["printer"] = { { "id", req.printer }, { "kind", "bambu" }, { "has_ams", false } };
            if (!cached->name.empty()) out["printer"]["name"] = cached->name;
            return { 200, "" };
        }
    }
    if (*wait) {
        auto ready = std::make_shared<bool>(false);
        for (int i = 0; i < 30 && !*ready; ++i) { // up to 15 s, as a send waits
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            on_main([ready, req]() { *ready = printer_ready(req.printer); }, 3000);
        }
    }
    // The plate's .gcode.3mf, which is what a send uploads and what a reprint reads. A live preview
    // makes it the way a send does (the plate becomes the current one, Plater::send_gcode). A
    // cached preview must not change what the PC shows: it writes the same export (export_3mf with
    // send_gcode's strategy, for that plate index) to a temp file of its own, without selecting the
    // plate and without touching the send path's own temp file, and removes it once read. Only the
    // job data (slice_info, project settings, filament sequence) is read from it.
    auto path      = std::make_shared<std::string>();
    auto temporary = std::make_shared<bool>(false);
    if (!on_main([rc, path, temporary, req]() {
            *rc = plate_sendable(req);
            if (rc->first != 200) return;
            Plater*        plater = wxGetApp().plater();
            PartPlateList& plates = plater->get_partplate_list();
            if (req.live) {
                if (plates.get_curr_plate_index() != req.plate) {
                    plater->select_plate(req.plate, false);
                    *rc = plate_sendable(req);
                    if (rc->first != 200) return;
                }
                if (plater->send_gcode(req.plate, nullptr) < 0) { *rc = { 500, "Abnormal print file data. Please slice again" }; return; }
                PrintPrepareData jd;
                plater->get_print_job_data(&jd);
                *path = jd._3mf_path.string();
                return;
            }
            boost::system::error_code ec;
            const fs::path tmp = fs::temp_directory_path(ec) /
                                 ("edgeslicer_preview_" + std::to_string((long) wxGetProcessId()) + "_" + std::to_string(req.plate) + ".gcode.3mf");
            if (ec) { *rc = { 500, "no temp folder for the preview" }; return; }
            const SaveStrategy strategy = SaveStrategy::Silence | SaveStrategy::SkipModel | SaveStrategy::WithGcode | SaveStrategy::SkipAuxiliary;
            if (plater->export_3mf(tmp, strategy, req.plate) < 0) { *rc = { 500, "Abnormal print file data. Please slice again" }; return; }
            *path      = tmp.string();
            *temporary = true;
        }, 5 * 60 * 1000))
        return { 503, "the slicer is busy" };
    if (rc->first != 200) return *rc;
    auto job = std::make_shared<BambuReprint::Job>(BambuReprint::load_job(*path));
    if (*temporary) {
        boost::system::error_code ec;
        fs::remove(fs::path(*path), ec);
    }
    if (!job->error.empty()) return { 409, job->error };

    BambuReprint::Request br;
    br.mode               = mode;
    br.mapping            = req.ams_mapping;
    br.bed_leveling       = req.bed_leveling;
    br.flow_cali          = req.flow_cali;
    br.timelapse          = req.timelapse;
    br.use_ams            = req.use_ams;
    br.nozzle_offset_cali = req.nozzle_offset_cali;
    br.force              = req.force;
    br.preview            = true;
    auto              ev       = std::make_shared<BambuReprint::Evaluation>();
    auto              editable = std::make_shared<bool>(false);
    const std::string printer  = req.printer;
    if (!on_main([ev, job, br, printer, plate = req.plate, editable]() {
            DeviceManager* dm  = wxGetApp().getDeviceManager();
            MachineObject* obj = dm ? find_machine(dm, printer) : nullptr;
            if (!obj) { ev->status = 404; ev->error = "no such printer: " + printer; return; }
            *ev       = BambuReprint::evaluate(obj, *job, br);
            // The file says the sizes, only the project says the rack slots: a send of the plate asks both.
            if (ev->status == 200) {
                const SendNozzleCheck nozzles =
                    DualNozzle::check_send_nozzles(obj, wxGetApp().plater()->get_partplate_list().get_plate(plate));
                const std::string note = send_nozzle_sentence(nozzles, obj->dev_name, obj->is_multi_extruders());
                if (nozzles.level == SendNozzleCheck::Level::Refuse && br.mode != "upload") {
                    ev->status = 409;
                    ev->error  = note + "; change the nozzles, then slice and send again";
                } else if (nozzles.level != SendNozzleCheck::Level::Ok) {
                    json& warnings = ev->preview["warnings"];
                    if (std::find(warnings.begin(), warnings.end(), json(note + ".")) == warnings.end()) warnings.push_back(note + ".");
                }
            }
            *editable = obj->is_support_ams_mapping() && obj->has_ams();
        }, 20000))
        return { 503, "the slicer is busy" };
    if (ev->status != 200) return { ev->status, ev->error };
    out = ev->preview;
    // The H2C nozzle-mapping handshake asks the printer, so only a live preview makes it.
    if (req.live && !ev->nozzle_mapping_request.empty() && ev->can_send)
        out["nozzle_mapping"] = nozzle_mapping_probe(printer, ev->nozzle_mapping_request);
    SliceV1::decorate_ams_preview(out);
    out["editable"]      = *editable && ev->use_ams;
    out["unload_at_end"] = nullptr;
    if (out.contains("printer") && out["printer"].is_object()) out["printer"]["kind"] = "bambu";
    out["source"]     = req.live ? "live" : "cached";
    out["needs_live"] = false;
    out["ams_age_s"]  = !req.live && cached->age_s >= 0. ? json(std::round(cached->age_s)) : json(nullptr);
    return { 200, "" };
}

// The send sheet for what prepare() (or the payload's prepare) worked out, for every printer but a
// Bambu one: a Snapmaker's toolheads, an Elegoo CANVAS or a QIDI Box read from the printer, or
// "none". Shared by the plate send preview and the Work List's confirm sheet. Never sends.
static json send_sheet_of(const Request& req_in, const std::string& mode, const std::shared_ptr<Prepared>& p,
                          const std::vector<SnapmakerLan::FileFilament>& used)
{
    SliceV1::Sheet sheet;
    sheet.filaments = sheet_filaments(used);
    json unload     = nullptr;
    if (p->kind == "snapmaker" && mode == "print") {
        // A Snapmaker U1: the file's filaments to toolheads, auto-matched the way its own app does.
        sheet.mapping_kind = "toolheads";
        sheet.editable     = true;
        for (size_t i = 0; i < p->toolheads.size(); ++i) {
            SliceV1::SheetTarget t;
            t.label = "T" + std::to_string(i + 1);
            t.id    = t.label;
            t.wire  = std::to_string(i);
            t.type  = p->toolheads[i].type;
            t.color = p->toolheads[i].loaded ? p->toolheads[i].color : std::string();
            t.ready = p->toolheads[i].loaded;
            t.nozzle = p->toolheads[i].nozzle;
            sheet.targets.push_back(t);
        }
        const std::vector<int> automatic = SnapmakerLan::auto_match(p->file_filaments, p->toolheads);
        for (const SnapmakerLan::FileFilament& f : p->file_filaments) {
            if (!f.used) continue;
            sheet.choice[f.index]    = (size_t) f.index < p->mapping.size() ? p->mapping[f.index] : -1;
            sheet.automatic[f.index] = (size_t) f.index < automatic.size() ? automatic[f.index] : -1;
        }
        for (SliceV1::SheetFilament& s : sheet.filaments) {
            if ((size_t) s.index >= p->file_filaments.size()) continue;
            const SnapmakerLan::FileFilament& f = p->file_filaments[s.index];
            const int                         h = sheet.choice.count(s.index) ? sheet.choice[s.index] : -1;
            s.nozzle = f.nozzle;
            if (h >= 0 && h < (int) p->toolheads.size()) s.misfit = SnapmakerLan::nozzle_misfit(f, p->toolheads[h]);
        }
        // The Work List never sends past an empty toolhead, so its sheet says so (the preview runs with force on).
        const bool worklist = !req_in.worklist_job.empty();
        SliceV1::check_toolheads(sheet, req_in.force && !worklist, !worklist);
        unload = { { "supported", p->unload_supported }, { "value", p->unload_at_end } };
        if (p->cloud) {
            sheet.warnings.push_back(p->printer_name + " is reached through the Snapmaker cloud. The file is stored on Snapmaker's servers "
                                                       "under the account signed in on the Device tab.");
            if (!p->cloud_note.empty()) {
                sheet.problems[-1] = { p->cloud_note };
                sheet.can_send     = false;
            }
        }
    } else if (p->canvas_guard && mode == "print") {
        // An Elegoo Centauri Carbon with a CANVAS: what canvas_guard_start() would read and decide.
        const PrintHostDevices::Status st =
            PrintHostDevices::probe(p->canvas_device, PrintHostDevices::probe_timeout_for(p->canvas_device.printer_model));
        std::map<std::string, ElegooCanvasMapping::Remembered> memory;
        try {
            memory = ElegooCanvasMapping::load();
        } catch (...) {}
        const std::map<std::string, ElegooCanvasMapping::Remembered> none;
        const ElegooCanvasMapping::UnattendedPlan plan = ElegooCanvasMapping::plan_unattended_send(
            st, p->canvas_used, p->canvas_mapping.empty() ? memory : none, p->canvas_mapping, p->printer_name);
        const ElegooCanvasMapping::UnattendedPlan autoplan =
            ElegooCanvasMapping::plan_unattended_send(st, p->canvas_used, memory, std::map<int, int>(), p->printer_name);
        sheet.mapping_kind = "canvas";
        sheet.editable     = st.online && st.canvas;
        sheet.targets      = sheet_slots(st.slots);
        for (size_t i = 0; i < p->canvas_used.size(); ++i) {
            const int idx        = p->canvas_used[i].index;
            sheet.choice[idx]    = i < plan.choice.size() ? plan.choice[i] : -1;
            sheet.automatic[idx] = i < autoplan.choice.size() ? autoplan.choice[i] : -1;
        }
        sheet.policy   = slot_policy_name(plan.policy);
        sheet.can_send = plan.may_start();
        if (!plan.problems.empty())
            sheet.problems[-1] = plan.problems;
        else if (!sheet.can_send && !plan.refusal.empty())
            sheet.problems[-1] = { SliceV1::preview_tense(plan.refusal) };
        sheet.mapping = SliceV1::positions_wire(sheet.choice);
        if (!st.online)
            sheet.warnings.push_back(p->printer_name + " did not answer");
        else if (!st.note.empty())
            sheet.warnings.push_back(st.note);
    } else if (p->qidi_guard && mode == "print") {
        // A QIDI printer that may have a Box: what qidi_guard_start() would read and decide. The
        // Box is always mapped automatically (material first); a send takes no mapping for it.
        const PrintHostDevices::Status st = PrintHostDevices::probe(p->qidi_device, p->qidi_model_box ? 10 : 3);
        std::vector<PrintHostDevices::SendFilament> fils;
        for (const SnapmakerLan::FileFilament& f : p->file_filaments) {
            PrintHostDevices::SendFilament s;
            s.index  = f.index;
            s.type   = f.type;
            s.colour = f.color;
            s.used   = f.used;
            fils.push_back(std::move(s));
        }
        PrintHostDevices::QidiAutoMapping am = PrintHostDevices::qidi_auto_mapping(st, fils);
        am.facts.model_may_have_box          = p->qidi_model_box;
        const PrintHostDevices::QidiSendPolicy policy = PrintHostDevices::qidi_send_policy(am.facts);
        if (policy != PrintHostDevices::QidiSendPolicy::NotApplicable) {
            // The app's contract has no Box kind: "none" (nothing to pick), with the Box's slots and
            // the automatic mapping shown read-only, and the policy's verdict in can_send.
            sheet.mapping_kind = "none";
            sheet.editable     = false;
            sheet.targets      = sheet_slots(st.slots);
            // am.mapping is "<filament>:<slot index>,..." (Slot::index, box * 4 + slot).
            std::map<int, int> by_index;
            for (size_t i = 0; i < st.slots.size(); ++i) by_index[st.slots[i].index] = (int) i;
            size_t pos = 0;
            while (pos < am.mapping.size()) {
                const size_t      comma = am.mapping.find(',', pos);
                const std::string item  = am.mapping.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                pos                     = comma == std::string::npos ? am.mapping.size() : comma + 1;
                const size_t colon      = item.find(':');
                if (colon == std::string::npos) continue;
                try {
                    const int f    = std::stoi(item.substr(0, colon));
                    const int slot = std::stoi(item.substr(colon + 1));
                    auto      it   = by_index.find(slot);
                    sheet.choice[f] = sheet.automatic[f] = it == by_index.end() ? -1 : it->second;
                } catch (...) {}
            }
            sheet.policy   = slot_policy_name(policy);
            sheet.can_send = policy == PrintHostDevices::QidiSendPolicy::Start;
            if (!sheet.can_send) sheet.problems[-1] = { SliceV1::preview_tense(PrintHostDevices::qidi_send_refusal(policy)) };
            if (st.qidi_box_inconsistent && !st.qidi_box_problem.empty()) sheet.warnings.push_back(st.qidi_box_problem);
        }
    }

    json out             = SliceV1::sheet_json(sheet);
    out["mode"]          = mode;
    out["printer"]       = { { "id", req_in.printer }, { "name", p->printer_name }, { "kind", p->kind }, { "has_ams", false } };
    out["options"]       = json::object();
    out["unload_at_end"] = unload;
    out["source"]        = "live"; // read from the printer (or its own status cache) for this preview
    out["needs_live"]    = false;
    out["ams_age_s"]     = nullptr;
    if (p->cloud) out["route"] = "cloud";
    return out;
}

std::pair<int, std::string> preview_plate(const Request& req_in, json& out)
{
    const std::string mode = req_in.mode.empty() ? std::string("print") : req_in.mode;
    if (mode != "upload" && mode != "print") return { 400, "mode must be upload or print" };
    if (req_in.printer.empty()) return { 400, "printer is required" };
    const std::string kind = printer_kind_of(req_in.printer);

    if (kind == "bambu") {
        const auto rc = preview_plate_bambu(req_in, mode, out);
        if (rc.first == 200) {
            out["plate"] = req_in.plate;
            out["mode"]  = mode;
        }
        return rc;
    }

    // Everything else: prepare() itself works out what the send would do (the file, the U1's
    // toolheads and mapping, the CANVAS / QIDI Box guards), with nothing recorded and nothing sent.
    Request req = req_in;
    req.mode    = mode;
    req.confirm = true; // a preview is not a print; prepare() only wants it for mode=print
    req.dry_run = true;
    req.preview = true;
    req.force   = true; // an empty U1 toolhead is a problem on the sheet, not a refusal
    auto prepared = std::make_shared<std::shared_ptr<Prepared>>();
    auto rc       = std::make_shared<std::pair<int, std::string>>(500, "not run");
    auto used     = std::make_shared<std::vector<SnapmakerLan::FileFilament>>();
    if (!on_main([rc, prepared, used, req]() {
            *rc = prepare(req, *prepared);
            if (rc->first == 200) {
                PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(req.plate);
                *used            = file_filaments_of(plate);
            }
        }, 5 * 60 * 1000))
        return { 503, "the slicer is busy" };
    if (rc->first != 200) return *rc;
    std::shared_ptr<Prepared> p = *prepared;
    if (!p) return { 500, "preparing the preview failed" };

    out          = send_sheet_of(req_in, mode, p, *used);
    out["plate"] = req_in.plate;
    // prepare() named the file after the current plate (a preview does not switch to the requested
    // one); the sheet names the requested plate's own file, as a send of it would.
    if (req_in.name.empty()) {
        const std::string ext  = p->kind == "snapmaker" || !p->upload.use_3mf ? ".gcode" : ".gcode.3mf";
        auto              name = std::make_shared<std::string>();
        const int         idx  = req_in.plate;
        on_main([name, idx, ext]() { *name = export_name_for(idx, ext); }, 5000);
        if (!name->empty()) out["upload_name"] = *name;
    } else if (p->kind == "snapmaker")
        out["upload_name"] = p->lan_filename;
    else if (!p->upload.upload_path.empty())
        out["upload_name"] = p->upload.upload_path.filename().string();
    return { 200, "" };
}

static std::pair<int, std::string> prepare_archived(const Request& req, const GcodeArchive::Record& rec, std::shared_ptr<Prepared>& out);

std::pair<int, std::string> prepare_from_record(const Request& req, std::shared_ptr<Prepared>& out)
{
    if (req.record.empty())
        return { 400, "record is required" };
    const GcodeArchive::Record rec = GcodeArchive::find(req.record);
    if (rec.id.empty())
        return { 404, "no such record: " + req.record };
    // A reprint puts a file on a printer, so it is always deliberate - upload as well as print.
    if (!req.confirm)
        return { 400, "sending an archived file needs confirm=1" };
    boost::system::error_code ec;
    if (rec.path.empty() || !fs::is_regular_file(fs::path(rec.path), ec))
        return { 409, "the file of record " + rec.id + " is gone (evicted, or the archive folder moved); it cannot be sent again" };
    return prepare_archived(req, rec, out);
}

// prepare_from_record() once the record is found and its file is there; prepare_from_payload()
// for a Work List job's frozen file (rec.id empty, req.worklist_job set).
static std::pair<int, std::string> prepare_archived(const Request& req, const GcodeArchive::Record& rec, std::shared_ptr<Prepared>& out)
{
    const json& j  = rec.json;
    const json  jp = (j.contains("printer") && j["printer"].is_object()) ? j["printer"] : json::object();
    const std::string recorded    = jp.value("id", std::string());
    const std::string recorded_kd = jp.value("kind", std::string());
    const std::string printer     = req.printer.empty() ? recorded : req.printer;
    if (printer.empty())
        return { 409, "this record does not say which printer it went to; name one with printer=" };
    const std::string kind = kind_of_printer(printer);
    // Another printer than the one the record went to: the same kind (a .gcode.3mf cannot go to a
    // Moonraker host and a plain .gcode cannot go through the Bambu plugin) and the same model - a
    // sliced file is made for one model, and any printer of that model takes it. The model check
    // needs the target's model, so it is made again below once the target is looked up; this first
    // pass refuses what the ids alone already rule out.
    const std::string record_model = jp.value("model", std::string());
    const bool        same_printer = GcodeArchive::reprint_in_place_allowed(recorded, printer);
    if (!same_printer) {
        const std::string why = GcodeArchive::reprint_target_refusal(recorded, recorded_kd, record_model, printer, kind,
                                                                     record_model, GcodeArchive::model_names());
        if (!why.empty()) return { 409, why };
    }
    // The MQTT "connect" path (the Snapmaker the PC's Device tab is connected to) starts its print
    // from the PC's own preprint page; a U1 is reprinted through its LAN card (sm:<id>) instead.
    if (kind == "connect")
        return { 409, "reprinting over the PC's Snapmaker connection is not supported; add the printer on the home network "
                      "(the PC's Device tab) and reprint to it there" };

    const std::string mode = req.mode.empty() ? j.value("mode", std::string("upload")) : req.mode;
    if (mode != "upload" && mode != "print")
        return { 400, "mode must be upload or print" };

    // A Bambu printer: the job is read back from the .gcode.3mf and sent through the same
    // parameters and plug-in calls as a plate send (prepare_bambu_record).
    if (kind == "bambu")
        return prepare_bambu_record(req, rec, printer, recorded, recorded_kd, record_model, same_printer, mode, out, nullptr);

    // The name the printer is given: the caller's, else the one it was given last time, else the
    // archived file's own name. Never a directory, whatever the sidecar holds.
    std::string name = req.name.empty() ? j.value("sent_name", std::string()) : req.name;
    if (name.empty()) name = rec.file;
    name = fs::path(name).filename().string();
    if (name.empty() || name == "." || name == "..") name = rec.file;

    auto p        = std::make_shared<Prepared>();
    p->mode       = mode;
    p->plate      = -1;
    p->dry_run    = req.dry_run || env_flag("SNORCA_SEND_DRYRUN");
    p->printer_id = printer;
    p->from_record = true;
    p->record_id   = rec.id;
    p->upload.source_path = fs::path(rec.path);
    p->upload.upload_path = fs::path(name);

    if (kind == "snapmaker") {
        SnapmakerLan::Device d;
        const bool           card = SnapmakerLan::find(printer.substr(3), d);
        if (!card && !req.allow_cloud) {
            const std::string lan_only = U1AccountRows::needs_lan(printer);
            return lan_only.empty() ? std::pair<int, std::string>(404, "no such printer: " + printer) : std::pair<int, std::string>(409, lan_only);
        }
        if (!same_printer) {
            const std::string why = GcodeArchive::reprint_target_refusal(recorded, recorded_kd, record_model, printer, kind,
                                                                         d.model, GcodeArchive::model_names());
            if (!why.empty()) return { 409, why };
        }
        SnapmakerLan::Status st;
        if (card) st = status_for_send(d);
        // Work List PR 12: the LAN card wins while it answers; else the Device tab's cloud session, when it is
        // this printer's.
        if (req.allow_cloud && (!st.online || st.login_required)) {
            const auto rc = prepare_cloud(printer.substr(3), *p, d, st);
            if (rc.first != 200) return rc;
        }
        if (!st.online)
            return { 409, d.name + " is not answering on the network" };
        if (st.login_required)
            return { 409, d.name + " asks for a login; the phone can only reach a printer that does not" };
        if (st.printing())
            return { 409, d.name + " is " + (st.state == "paused" ? "paused mid-print" : "printing") + " (" + st.filename + ")" };
        p->kind         = "snapmaker";
        p->printer_name = d.name.empty() ? d.ip : d.name;
        p->lan          = d;
        if (!p->cloud) p->toolheads = SnapmakerLan::toolheads(d);
        if (!boost::iends_with(name, ".gcode")) name += ".gcode";
        // Where the printer keeps it, when the send said (the PC's pre-print page names the path
        // it started): the file a reprint looks for first.
        // Only on the printer the file went to: another one never has "the same file" by name.
        std::string remote = same_printer ? j.value("remote_path", std::string()) : std::string();
        if (remote.compare(0, 7, "gcodes/") == 0) remote = remote.substr(7);
        while (!remote.empty() && remote.front() == '/') remote.erase(remote.begin());
        if (!remote.empty() && remote.find("..") == std::string::npos && req.name.empty()) name = remote;
        p->upload.upload_path = fs::path(name);
        p->lan_filename       = name;
        // Still on the printer, the same size as the archived bytes: start it in place. An upload
        // made "to start later" is exactly this - the phone starts the file the printer already
        // has. Anything else (gone, a different size, the printer cannot say) uploads again.
        p->reuse_remote       = !p->cloud && same_printer && SnapmakerLan::file_on_printer(d, name, rec.size);
        p->file_filaments     = file_filaments_of_record(j);
        const WorkListPage::FileMeta meta = WorkListPage::read_file_meta(rec.path);
        // A record made before it named the tools of moved filaments: the archived G-code still tells them.
        if (std::none_of(p->file_filaments.begin(), p->file_filaments.end(), [](const auto& f) { return f.tool >= 0; }))
            SnapmakerLan::restore_gcode_tools(p->file_filaments, meta, WorkListPage::used_tools(rec.path));
        // Work List: a tool the G-code prints with that no filament of the job stands for would be left out
        // of the printer's toolhead map (and print from whatever the last job set). Never sent.
        if (!req.worklist_job.empty()) {
            std::set<int> mapped;
            for (const SnapmakerLan::FileFilament& f : p->file_filaments)
                if (f.used) mapped.insert(f.gcode_tool());
            for (int t : WorkListPage::used_tools(rec.path))
                if (!mapped.count(t))
                    return { 409, "the job does not say which filament prints on the file's tool " + std::to_string(t + 1) +
                                      "; add the plate or file to the Work List again" };
        }
        SnapmakerLan::apply_sliced_nozzles(p->file_filaments, p->toolheads, meta);
        // A reprint unloads if the print it replays did. A record written before this existed has
        // no such key and reprints the way it always has.
        p->unload_supported   = true; // an archived Snapmaker send: the same family, the same firmware
        p->unload_at_end      = j.value("unload_at_end", false);
        // ... unless this reprint says otherwise, exactly as it may override the mapping.
        if (!req.unload_at_end.empty())
            p->unload_at_end = req.unload_at_end == "1" || req.unload_at_end == "true";
        // What the job was queued with. A phone's reprint has never asked a Snapmaker for these.
        if (!req.worklist_job.empty())
            p->preferences = { req.bed_leveling == 1, req.flow_cali == 1, req.timelapse == 1 };
        if (mode == "print") {
            // The record's own mapping is the memory; the caller may override it, and a record
            // written before mappings were kept falls back to the colour match.
            // Another printer of the model has its own toolheads: match them by colour again rather
            // than replaying toolhead numbers that belonged to the first printer.
            const std::string wanted = !req.mapping.empty() ? req.mapping
                                     : same_printer         ? j.value("mapping", std::string())
                                                            : std::string();
            std::string       error;
            if (wanted.empty())
                p->mapping = SnapmakerLan::auto_match(p->file_filaments, p->toolheads);
            else if (!parse_mapping(wanted, p->file_filaments.size(), p->mapping, error))
                return { 400, error };
            else if (req.complete_mapping)
                SnapmakerLan::complete_mapping(p->file_filaments, p->toolheads, p->mapping);
            for (const SnapmakerLan::FileFilament& f : p->file_filaments) {
                if (!f.used || (size_t) f.index >= p->mapping.size()) continue;
                if (p->mapping[f.index] < 0)
                    return { 400, "filament " + std::to_string(f.index + 1) + " has no toolhead; every filament the file uses needs one" };
                if (!p->toolheads.empty() && p->mapping[f.index] >= (int) p->toolheads.size())
                    return { 400, p->printer_name + " has " + std::to_string(p->toolheads.size()) +
                                      " toolheads, so there is no toolhead " + std::to_string(p->mapping[f.index] + 1) };
            }
            if (const std::string why = nozzle_refusal(*p); !why.empty() && !req.preview)
                return { 409, why };
            if (!p->toolheads.empty() && !req.force)
                for (const SnapmakerLan::FileFilament& f : p->file_filaments) {
                    if (!f.used || (size_t) f.index >= p->mapping.size()) continue;
                    const int h = p->mapping[f.index];
                    if (h >= 0 && h < (int) p->toolheads.size() && !p->toolheads[h].loaded)
                        return { 409, "toolhead " + std::to_string(h + 1) + " is empty; load it" +
                                          (req.worklist_job.empty() ? ", pick another, or send force=1" : " or pick another toolhead") };
                }
        }
        out = p;
        return { 200, "" };
    }

    // A print host: the address is the recorded device's ("ph:<id>", looked up across every printer
    // model, since the record may be for a printer other than the one the PC has selected now), or
    // the PC's current printer preset's for a plain "host" record. Presets are GUI-thread state,
    // so this is the one hop onto it.
    auto host  = std::make_shared<std::shared_ptr<PrintHost>>();
    auto url   = std::make_shared<std::string>();
    auto hname = std::make_shared<std::string>();
    auto tmodel = std::make_shared<std::string>(); // the target's printer model, for a reprint to another printer
    auto qdev   = std::make_shared<PrintHostDevices::Device>(); // the target as a device, for the QIDI Box guard
    auto rc    = std::make_shared<std::pair<int, std::string>>(200, "");
    const std::string device = printer.compare(0, 3, "ph:") == 0 ? printer.substr(3) : std::string();
    const bool ran = on_main([host, url, hname, tmodel, qdev, rc, device]() {
        PresetBundle* bundle = wxGetApp().preset_bundle;
        if (!bundle) { *rc = { 503, "no preset bundle" }; return; }
        if (!device.empty()) {
            for (const auto& kv : PrintHostDevices::all_devices())
                for (const PrintHostDevices::Device& d : kv.second) {
                    if (d.id != device || host->get()) continue;
                    if (d.address.empty()) { *rc = { 409, d.display_name() + " has no address" }; return; }
                    DynamicPrintConfig dev_cfg = PrintHostDevices::config_for(d, bundle->printers.get_edited_preset().config);
                    host->reset(PrintHost::get_print_host(&dev_cfg, false));
                    *url    = d.address;
                    *hname  = d.display_name();
                    *tmodel = d.printer_model.empty() ? kv.first : d.printer_model;
                    *qdev   = d;
                }
            if (!*host) { *rc = { 404, "no such print-host device: ph:" + device }; return; }
            return;
        }
        if (auto* model = bundle->printers.get_edited_preset().config.option<ConfigOptionString>("printer_model"))
            *tmodel = model->value;
        if (bundle->use_bbl_network()) {
            *rc = { 409, "the current printer preset sends through the Bambu network; pick that printer by its id" };
            return;
        }
        DynamicPrintConfig& cfg = bundle->printers.get_edited_preset().config;
        *url = cfg.opt_string("print_host");
        if (url->empty()) { *rc = { 409, "the printer preset has no print host address" }; return; }
        host->reset(PrintHost::get_print_host(&cfg, false));
        if (!*host) { *rc = { 500, "unsupported host type" }; return; }
        *hname = std::string((*host)->get_name());
        *qdev  = PrintHostDevices::from_config(cfg);
    }, 20000);
    if (!ran) return { 503, "the slicer is busy" };
    if (rc->first != 200) return *rc;
    if (!same_printer) {
        const std::string why = GcodeArchive::reprint_target_refusal(recorded, recorded_kd, record_model, printer, kind,
                                                                     *tmodel, GcodeArchive::model_names());
        if (!why.empty()) return { 409, why };
    }

    p->kind         = "printhost";
    p->printer_name = device.empty() ? *hname + " " + *url : *hname;
    p->host         = *host;
    p->device_id    = device;
    // The archived file keeps the extension it was sent with, so the payload's form is on disk.
    p->upload.use_3mf = boost::iends_with(rec.file, ".3mf");
    if (mode == "print") {
        if (!p->host->get_post_upload_actions().has(PrintHostPostUploadAction::StartPrint))
            return { 409, *hname + " cannot start a print after the upload" };
        if (dynamic_cast<Moonraker*>(p->host.get()) != nullptr) {
            if (dynamic_cast<Moonraker_Mqtt*>(p->host.get()) == nullptr)
                return { 409, "this Moonraker host can only start prints from the PC's preprint page" };
            p->two_step = true;
        }
    }
    p->upload.post_action = (mode == "print" && !p->two_step) ? PrintHostPostUploadAction::StartPrint
                                                              : PrintHostPostUploadAction::None;
    // A reprint that starts a print on what may be a QIDI with a QIDI Box: mapped from the
    // record's filaments, exactly as a fresh send (arm_qidi_guard).
    if (mode == "print") {
        const std::vector<SnapmakerLan::FileFilament> filaments = file_filaments_of_record(j);
        arm_qidi_guard(*p, *qdev, *tmodel, filaments);
        std::string error;
        if (!arm_canvas_guard(*p, *qdev, *tmodel, canvas_used_of(filaments), filaments.size(), req.mapping, error))
            return { 400, error };
    }
    out = p;
    return { 200, "" };
}

// ------------------------------------------------- Work List PR 5: a queued job's payload ----

// The archive meta a Work List send records, from the payload's sidecar (the job as queued).
static GcodeArchive::Meta worklist_meta(const GcodeArchive::Record& payload, const Prepared& p)
{
    GcodeArchive::Meta m;
    const json& j      = payload.json;
    const json  jp     = j.contains("printer") && j["printer"].is_object() ? j["printer"] : json::object();
    m.printer_id       = p.printer_id;
    m.printer_kind     = p.kind;
    m.printer_name     = p.printer_name;
    m.printer_model    = jp.value("model", std::string());
    m.source           = "worklist";
    m.mode             = "print";
    m.file_name        = p.kind == "snapmaker" ? p.lan_filename : payload.file;
    m.project_title    = j.value("title", std::string());
    if (p.kind == "snapmaker")
        for (size_t i = 0; i < p.mapping.size(); ++i) {
            if (p.mapping[i] < 0) continue;
            if (!m.mapping.empty()) m.mapping += ",";
            m.mapping += std::to_string((int) i) + ":" + std::to_string(p.mapping[i]);
        }
    m.unload_at_end    = p.unload_at_end;
    m.nozzle_diameters = GcodeArchive::nozzle_diameters_of(j);
    if (j.contains("filaments") && j["filaments"].is_array())
        for (const json& f : j["filaments"])
            if (f.is_object()) {
                GcodeArchive::Filament a;
                a.index  = f.value("index", 0);
                a.type   = f.value("type", std::string());
                a.colour = f.value("colour", std::string());
                a.grams  = f.value("grams", 0.0);
                a.tool   = f.value("tool", -1);
                // A job queued without the tools: what the send read back from the G-code.
                if (p.kind == "snapmaker" && a.index >= 0 && (size_t) a.index < p.file_filaments.size()) a.tool = p.file_filaments[a.index].tool;
                m.filaments.push_back(a);
            }
    return m;
}

// The open project's plate this job was queued from: the one plate whose input fingerprint is the
// job's, or -1 (none, several, or another project). GUI thread.
static int worklist_plate_of(const std::string& input_hash)
{
    if (input_hash.empty()) return -1;
    Plater* plater = wxGetApp().plater();
    if (!plater) return -1;
    PartPlateList& plates = plater->get_partplate_list();
    int            found  = -1;
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate* plate = plates.get_plate(i);
        if (plate && plate->input_fingerprint() == input_hash) {
            if (found >= 0) return -1;
            found = i;
        }
    }
    return found;
}

std::pair<int, std::string> prepare_from_payload(const Request& req_in, const GcodeArchive::Record& payload, std::shared_ptr<Prepared>& out)
{
    if (req_in.worklist_job.empty()) return { 400, "the Work List job is not named" };
    if (!payload.id.empty()) return { 400, "a Work List payload is not an archive record" };
    boost::system::error_code ec;
    if (payload.path.empty() || !fs::is_regular_file(fs::path(payload.path), ec))
        return { 409, "the Work List file of this job is missing" };
    Request req = req_in;
    req.confirm = true;   // the hub's ticket is the person's Start
    req.force   = false;  // design 4.3: never forced past a check
    req.mode    = "print";
    // The sidecar names the target printer, so this is always the "same printer" path: the model was
    // checked by the hub when the job was queued and again when it was started.
    std::shared_ptr<Prepared> p;
    const auto                rc = prepare_archived(req, payload, p);
    if (rc.first != 200) return rc;
    if (!p) return { 500, "preparing the Work List send failed" };
    p->worklist_job = req.worklist_job;
    p->record_id.clear();
    p->reuse_remote = false; // a Work List send always uploads its own frozen file
    p->archive_meta = worklist_meta(payload, *p);
    auto plate      = std::make_shared<int>(-1);
    const std::string hash = req.worklist_input_hash;
    on_main([plate, hash]() { *plate = worklist_plate_of(hash); }, 5000);
    p->plate = *plate;
    out      = p;
    return { 200, "" };
}

std::pair<int, std::string> preview_payload(const Request& req_in, const GcodeArchive::Record& payload, json& out)
{
    boost::system::error_code ec;
    if (payload.path.empty() || !fs::is_regular_file(fs::path(payload.path), ec))
        return { 409, "the Work List file of this job is missing" };
    const json        jp      = payload.json.contains("printer") && payload.json["printer"].is_object() ? payload.json["printer"] : json::object();
    const std::string printer = req_in.printer.empty() ? jp.value("id", std::string()) : req_in.printer;
    if (printer.empty()) return { 400, "printer is required" };
    const std::string kind = printer_kind_of(printer);
    if (kind == "connect") return { 409, "the PC's Snapmaker connection cannot take Work List jobs" };
    Request req = req_in;
    req.printer = printer;
    req.mode    = "print";
    if (kind == "bambu") {
        std::shared_ptr<Prepared> unused;
        const auto rc = prepare_bambu_record(req, payload, printer, printer, "bambu", jp.value("model", std::string()), true, "print",
                                             unused, &out);
        if (rc.first == 200) out["printer"]["kind"] = "bambu";
        return rc;
    }
    req.confirm = true;
    req.dry_run = true;
    req.preview = true;
    req.force   = true; // an empty toolhead is a problem on the sheet, not a refusal
    req.allow_cloud = true; // the sheet says so, and the start repeats it (PR 12)
    std::shared_ptr<Prepared> p;
    const auto                rc = prepare_archived(req, payload, p);
    if (rc.first != 200) return rc;
    if (!p) return { 500, "preparing the preview failed" };
    out                = send_sheet_of(req, "print", p, file_filaments_of_record(payload.json));
    out["upload_name"] = p->kind == "snapmaker" ? p->lan_filename : payload.file;
    return { 200, "" };
}

// -------------------------------------------------------------------- run ----

// Where a reprint's or a Work List job's bytes come from, without a path (no paths on the wire).
static std::string source_tag(const Prepared& p)
{
    return p.worklist_job.empty() ? "archive:" + p.record_id : "worklist:" + p.worklist_job;
}

// Ultra: the file has reached the printer - keep a copy if the user asked for one. Archiving is a
// side note to a send: it reports into the result and can never turn a good send into a failure.
static void archive_sent(std::shared_ptr<Prepared> p, const std::string& path, json& result)
{
    if (!p->records) return;
    // Work List PR 5: a queued job's file. Archived like a fresh send (source "worklist"); plate
    // print history only for the open plate it was queued from; never a reprint note.
    if (!p->worklist_job.empty()) {
        result["worklist_job"] = p->worklist_job;
        if (p->dry_run) return;
        if (p->plate >= 0) {
            try {
                PlateHistoryRecorder::Send h;
                h.plates        = { p->plate };
                h.printer_name  = p->printer_name;
                h.printer_model = p->archive_meta.printer_model;
                h.connection    = "worklist";
                h.file_name     = p->archive_meta.file_name;
                const bool started = p->kind == "bambu" || (p->kind == "printhost" && !p->two_step);
                h.action           = started ? PlateHistory::Action::SentAndStarted : PlateHistory::Action::UploadedOnly;
                h.uid              = PlateHistory::make_uid();
                p->history_uid     = h.uid;
                PlateHistoryRecorder::record(h);
                result["history_uid"] = h.uid;
            } catch (...) {
                BOOST_LOG_TRIVIAL(warning) << "RemoteSend: recording the plate history failed";
            }
        }
        if (!GcodeArchive::enabled()) return;
        const GcodeArchive::Record r = GcodeArchive::archive(path, p->archive_meta);
        if (!r.id.empty()) result["archived"] = r.id;
        return;
    }
    // A reprint replays bytes the archive already holds: recording them a second time would burn
    // one of the user's kept records on a file that is already there (stage 3 appends to sent[]).
    if (p->from_record) {
        result["reprint_of"] = p->record_id;
        // The record's own history of sends (GcodeArchive::note_reprint): what went where, when.
        if (!p->dry_run) {
            json entry;
            entry["time"]    = (long long) std::time(nullptr);
            entry["printer"] = { { "id", p->printer_id }, { "name", p->printer_name }, { "kind", p->kind } };
            entry["mode"]    = p->mode;
            entry["source"]  = "phone";
            if (p->kind == "bambu") entry["plate"] = p->params.plate_index;
            if (p->reuse_remote) entry["in_place"] = true;
            if (GcodeArchive::note_reprint(p->record_id, entry)) result["history"] = true;
            // An upload made to start later, started now: the record is a print from here on.
            if (p->kind == "bambu" && p->mode == "print") GcodeArchive::set_mode(p->record_id, "print");
        }
        return;
    }
    // Plate print history: a send from the phone is a send of this project's plate, whatever the
    // archive setting. A dry run sends nothing, and a reprint (handled above) has no plate here.
    if (!p->dry_run) {
        try {
            PlateHistoryRecorder::Send h;
            h.plates       = { p->plate };
            h.printer_name = p->printer_name;
            h.printer_model = p->archive_meta.printer_model;
            if (p->kind == "bambu") {
                std::string name, model;
                PlateHistoryRecorder::bambu_identity(p->printer_id, name, model);
                if (!name.empty()) h.printer_name = name;
                if (!model.empty()) h.printer_model = model;
            }
            h.connection = p->history_connection;
            h.file_name  = p->archive_meta.file_name;
            // A Bambu print command, or a host upload that starts the print itself, is a started
            // print. An upload that still has to be started (two steps, a Snapmaker LAN start) is
            // upgraded when the start succeeds.
            const bool started = p->mode == "print" && (p->kind == "bambu" || (p->kind == "printhost" && !p->two_step));
            h.action = started ? PlateHistory::Action::SentAndStarted : PlateHistory::Action::UploadedOnly;
            h.uid    = PlateHistory::make_uid();
            p->history_uid = h.uid;
            PlateHistoryRecorder::record(h);
        } catch (...) {
            BOOST_LOG_TRIVIAL(warning) << "RemoteSend: recording the plate history failed";
        }
    }
    if (p->dry_run || !GcodeArchive::enabled()) return;
    const GcodeArchive::Record r = GcodeArchive::archive(path, p->archive_meta);
    if (!r.id.empty()) result["archived"] = r.id;
}

// Ultra stage 1d: the file is on the printer - deduct its filament from the bound spools, the way
// Plater::print_job_finished and SSWCP's print start already do for the desktop. CallAfter, never a
// wait: deduct_after_send_async() reads the plate on the GUI thread and then does the HTTP on a
// thread of its own, so the send thread is never held up and a Spoolman that is down or wrong can
// only log. It re-checks the preference itself; p->spoolman_deduct is what prepare() saw.
static void deduct_spoolman(std::shared_ptr<Prepared> p, json& result)
{
    if (p->dry_run || !p->spoolman_deduct) return;
    result["spoolman_deduct"] = true;
    try {
        if (!RemoteAccess::post_to_main([]() {
                try { SpoolmanDialog::deduct_after_send_async(); } catch (...) {}
            }))
            BOOST_LOG_TRIVIAL(warning) << "RemoteSend: the Spoolman deduction was not queued: the slicer is closing";
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "RemoteSend: the Spoolman deduction could not be queued";
    }
}

static void run_bambu(std::shared_ptr<Prepared> p, Sink& sink)
{
    NetworkAgent* agent = wxGetApp().getAgent();
    json          result;
    result["kind"]    = "bambu";
    result["mode"]    = p->mode;
    result["printer"] = { { "id", p->printer_id }, { "name", p->printer_name } };
    result["call"]    = p->call;
    result["params"]  = params_json(p->params);
    if (p->from_record) {
        // A reprint's source is inside the archive folder, and the phone never learns where that
        // is (no paths on the wire): its id says everything. A Work List job's the same way.
        result["record"]             = p->record_id;
        result["params"]["filename"] = source_tag(*p);
    }
    if (!agent) { sink.done(false, "the network plugin is not loaded", result); return; }
    if (p->dry_run) {
        result["dry_run"] = true;
        sink.progress(99, "dry run: nothing was sent");
        sink.done(true, "", result);
        return;
    }

    const bool  upload_only = p->mode == "upload";
    std::mutex  m;
    std::string last_error;
    auto update_fn = [&](int stage, int code, std::string info) {
        std::lock_guard<std::mutex> lock(m);
        if (stage < 0 || code < 0 || code > 100 || stage == BBL::PrintingStageERROR) {
            last_error = info.empty() ? "error code " + std::to_string(code) : info;
            return;
        }
        sink.progress(stage_percent(stage, code, upload_only), info.empty() ? stage_name(stage) : info);
    };
    auto cancel_fn = []() { return false; };
    auto wait_fn   = [](int, std::string) { return true; };

    if (p->verify_access_code) {
        // PrintJob::process: a tiny upload proves the IP address and access code before the real file goes out.
        BBL::PrintParams v = p->params;
        v.project_name     = "verify_job";
        v.filename         = (fs::path(resources_dir()) / "check_access_code.txt").string();
        sink.progress(5, "checking the access code");
        if (agent->start_send_gcode_to_sdcard(v, nullptr, nullptr, nullptr) != 0) {
            sink.done(false, p->printer_name + " rejected the access code (or its IP address changed); fix it on the PC's Device tab", result);
            return;
        }
    }
    // The printer's "mqtt message verify failed" answers so far (MachineObject counts them), so a
    // refusal of this send can be told apart from an earlier one.
    auto refusals = [p]() {
        auto n = std::make_shared<int>(0);
        on_main([n, p]() {
            DeviceManager* dm = wxGetApp().getDeviceManager();
            if (MachineObject* obj = dm ? find_machine(dm, p->printer_id) : nullptr) *n = obj->project_file_refusals.load();
        }, 3000);
        return *n;
    };
    const int refusals_before = refusals();

    // What BambuSendDiagnosis needs if this fails: the LAN attempt's own result, which the cloud
    // fallback's answer would otherwise replace.
    BambuSendFailure diag;
    diag.upload_only     = upload_only;
    diag.cloud_bound     = p->params.connection_type != "lan" && p->call != "start_send_gcode_to_sdcard";
    diag.cloud_supported = bambu_cloud_print_supported(wxGetApp().is_ultranet_plugin_installed());
    diag.lan_skip        = p->lan_skip;
    bool use_diag        = false;
    auto lan_failed      = [&](int lan_rc) {
        diag.printer_refused = refusals() != refusals_before;
        diag.lan_code        = lan_rc;
        result["lan_result_code"] = lan_rc;
        std::lock_guard<std::mutex> lock(m);
        diag.lan_detail = last_error;
    };

    sink.progress(10, p->params.connection_type == "lan" ? "Sending print job over LAN" : "Sending print job through cloud service");
    int rc = -1;
    if (p->call == "start_send_gcode_to_sdcard") {
        rc = agent->start_send_gcode_to_sdcard(p->params, update_fn, cancel_fn, nullptr);
        if (rc < 0) { lan_failed(rc); use_diag = true; }
    } else if (p->call == "start_local_print") {
        rc = agent->start_local_print(p->params, update_fn, cancel_fn);
        if (rc < 0) { lan_failed(rc); use_diag = true; }
    } else if (p->call == "start_local_print_with_record") {
        rc = agent->start_local_print_with_record(p->params, update_fn, cancel_fn, wait_fn);
        if (rc < 0) {
            lan_failed(rc);
            use_diag = true;
            if (p->lan_fallback_to_cloud) {
                BOOST_LOG_TRIVIAL(warning) << "RemoteSend: LAN failed (" << rc << "), try to send with cloud";
                result["fallback"] = "cloud";
                sink.progress(10, "Sending print job through cloud service");
                rc               = agent->start_print(p->params, update_fn, cancel_fn, wait_fn);
                diag.cloud_tried = true;
                diag.cloud_code  = rc;
                // -3120 is what a plug-in without cloud printing answers: the LAN error is the one that matters.
                use_diag = rc == BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
            } else if (p->params.connection_type != "lan") {
                BOOST_LOG_TRIVIAL(warning) << "RemoteSend: LAN failed (" << rc << "), no cloud fallback";
            }
        }
    } else if (p->call == "start_print") {
        rc               = agent->start_print(p->params, update_fn, cancel_fn, wait_fn);
        diag.cloud_tried = true;
        diag.cloud_code  = rc;
        use_diag         = p->lan_skip != BambuLanSkip::None && rc == BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
    }
    result["result_code"] = rc;
    if (rc < 0) {
        if (use_diag && rc != BAMBU_NETWORK_ERR_CANCELED) {
            const std::string text = diagnosis_text(diag);
            BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << text;
            sink.done(false, text, result);
            return;
        }
        std::lock_guard<std::mutex> lock(m);
        sink.done(false, result_text(rc) + (last_error.empty() ? "" : ": " + last_error), result);
        return;
    }
    archive_sent(p, p->params.filename, result);
    // Skip objects: the plate send and the reprint alike leave the skip index entry the hub answers a
    // skip from (SkipObjects::Bambu::record_send: a copy and a thread, never a failed send).
    {
        std::string sent_name = p->params.project_name;
        if (!boost::iends_with(sent_name, ".3mf")) sent_name += ".gcode.3mf";
        SkipObjects::Bambu::record_send(p->printer_id, p->params.filename, sent_name, p->params.plate_index);
    }
    if (upload_only) { sink.done(true, "", result); return; }

    // The command left the PC; the printer may still refuse it (an H2-series printer that is not in
    // LAN-only mode with Developer Mode answers "command verification failed" on its own screen).
    // Watch what it reports for a few seconds so the phone learns about it.
    sink.progress(98, "waiting for the printer to start");
    struct Watch { std::mutex m; std::string state { "unknown" }, err_text; int err { 0 }; bool refused { false }; };
    auto w = std::make_shared<Watch>(); // shared: a timed-out GUI call may still run after this loop
    for (int i = 0; i < 12; ++i) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        on_main([w, p, refusals_before]() {
            DeviceManager* dm = wxGetApp().getDeviceManager();
            if (!dm) return;
            MachineObject* obj = find_machine(dm, p->printer_id);
            if (!obj) return;
            std::lock_guard<std::mutex> lock(w->m);
            if (w->state != "unknown") return;
            if (obj->project_file_refusals.load() != refusals_before) {
                w->refused = true;
                w->state   = "error";
            } else if (obj->print_error != 0 && obj->print_error != p->print_error_before) {
                w->err   = obj->print_error;
                w->state = "error";
                if (HMSQuery* q = wxGetApp().get_hms_query()) w->err_text = q->describe_print_error(obj->dev_id, w->err).ToUTF8().data();
            } else if (obj->is_in_printing()) {
                w->state = "printing";
            }
        }, 3000);
        std::lock_guard<std::mutex> lock(w->m);
        if (w->state != "unknown") break;
    }
    std::lock_guard<std::mutex> lock(w->m);
    result["printer_state"] = w->state;
    if (w->refused) {
        // The printer answered the print command "mqtt message verify failed" (PrintJob's lan_started_fn).
        BambuSendFailure f   = diag;
        f.lan_skip           = BambuLanSkip::None;
        f.lan_code           = BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
        f.printer_refused    = true;
        f.cloud_tried        = false;
        result["printer_refused"] = true;
        const std::string text = diagnosis_text(f);
        BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << text;
        sink.done(false, text, result);
        return;
    }
    if (w->state == "error") {
        char code[16];
        std::snprintf(code, sizeof code, "%08X", (unsigned) w->err);
        result["printer_error"] = { { "code", code }, { "message", w->err_text } };
        // err_text already names the code (HMSQuery::format_error), so it is not repeated here.
        sink.done(false,
                  w->err_text.empty() ? "the printer refused the print (error " + HMSQuery::pretty_code(code) + ")"
                                      : "the printer refused the print - " + w->err_text,
                  result);
        return;
    }
    sink.done(true, "", result);
}

// "http://192.0.2.106:7125/" -> ip and port, as SnapmakerLan::run_script wants them (the same
// reading PrintHostJobQueue's script_target makes).
static SnapmakerLan::Device script_target_of(std::string h)
{
    SnapmakerLan::Device d;
    const size_t scheme = h.find("://");
    if (scheme != std::string::npos)
        h = h.substr(scheme + 3);
    if (const size_t slash = h.find('/'); slash != std::string::npos)
        h = h.substr(0, slash);
    const size_t close = h.rfind(']');
    const size_t colon = h.rfind(':');
    if (colon != std::string::npos && (close != std::string::npos ? colon > close : h.find(':') == colon)) {
        try {
            d.port = std::stoi(h.substr(colon + 1));
        } catch (...) {}
        h = h.substr(0, colon);
    }
    d.ip = h;
    return d;
}

// Off the GUI thread. Reads the printer the way the desktop send dialog does, maps every used
// filament to a Box slot of its own material (the dialog's automatic choice) and decides with
// PrintHostDevices::qidi_send_policy. Start: the Box script goes out first, as the desktop's queue
// sends it. Anything else: false with the reason, and nothing has been sent.
static bool qidi_guard_start(Prepared& p, json& result, std::string& why)
{
    const PrintHostDevices::Status st = PrintHostDevices::probe(p.qidi_device, p.qidi_model_box ? 10 : 3);
    std::vector<PrintHostDevices::SendFilament> filaments;
    for (const SnapmakerLan::FileFilament& f : p.file_filaments) {
        PrintHostDevices::SendFilament s;
        s.index  = f.index;
        s.type   = f.type;
        s.colour = f.color;
        s.used   = f.used;
        filaments.push_back(std::move(s));
    }
    PrintHostDevices::QidiAutoMapping am  = PrintHostDevices::qidi_auto_mapping(st, filaments);
    am.facts.model_may_have_box           = p.qidi_model_box;
    const PrintHostDevices::QidiSendPolicy policy = PrintHostDevices::qidi_send_policy(am.facts);
    // What this send saw in the Box, slot by slot, for the log a report comes with.
    if (st.qidi || p.qidi_model_box)
        BOOST_LOG_TRIVIAL(warning) << "RemoteSend: " << PrintHostDevices::describe_qidi_box(st) << " (policy " << (int) policy
                                   << ", mapping '" << am.mapping << "')";

    json q;
    q["probe_ok"]    = am.facts.probe_ok;
    q["qidi"]        = am.facts.qidi;
    q["box"]         = am.facts.box_present;
    q["use_box"]     = am.facts.use_box;
    q["used"]        = am.facts.used_filaments;
    q["mapped"]      = am.facts.mapped_filaments;
    q["mapping"]     = am.mapping;
    q["policy"]      = (int) policy;
    if (st.qidi_box_inconsistent)
        q["box_problem"] = st.qidi_box_problem;
    result["qidi"]   = q;

    if (policy == PrintHostDevices::QidiSendPolicy::NotApplicable)
        return true;
    if (policy != PrintHostDevices::QidiSendPolicy::Start) {
        why = PrintHostDevices::qidi_send_refusal(policy);
        BOOST_LOG_TRIVIAL(warning) << "RemoteSend: QIDI Box print not started (policy " << (int) policy << ", probe "
                                   << (st.online ? "ok" : st.error) << ", used " << am.facts.used_filaments << ", mapped "
                                   << am.facts.mapped_filaments << ")";
        return false;
    }
    PrintHostDevices::QidiPrintOptions o;
    if (am.facts.box_present)
        o.use_box = am.facts.use_box ? 1 : 0;
    const std::string script = PrintHostDevices::qidi_start_script(o, am.mapping);
    if (script.empty())
        return true;
    std::string err;
    if (!SnapmakerLan::run_script(script_target_of(p.host->get_host()), script, err)) {
        why = "The printer did not accept the QIDI Box slot mapping, so nothing was sent and the print was not started: " + err;
        BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << why;
        return false;
    }
    // Read it back: a script Moonraker answered "ok" for is still not proof the Box took it.
    {
        std::string vars, verr, mismatch;
        if (!PrintHostDevices::query_qidi_variables(PrinterStorage::base_url_of(p.host->get_host()), vars, verr) ||
            !PrintHostDevices::qidi_mapping_confirmed(vars, am.mapping, o.use_box, mismatch)) {
            why = "The QIDI Box mapping could not be confirmed on the printer (" + (verr.empty() ? mismatch : verr) +
                  "), so nothing was sent and the print was not started.";
            BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << why;
            return false;
        }
    }
    q["sent"]      = true;
    result["qidi"] = q;
    BOOST_LOG_TRIVIAL(warning) << "RemoteSend: sent and confirmed the QIDI Box mapping '" << am.mapping << "' (use_box " << o.use_box << ")";
    return true;
}

// Off the GUI thread. An Elegoo Centauri Carbon 1: read it the way the desktop send dialog does
// (PrintHostDevices::probe: its status and CANVAS, through the hub's on-demand SDCP connection),
// map the filaments the dialog's way and decide with the slot send policy. True: the start command
// carries the CANVAS fields (ElegooLink reads them from extended_info). False with the reason:
// nothing has been uploaded or started.
static bool canvas_guard_start(Prepared& p, json& result, std::string& why)
{
    const PrintHostDevices::Status st     = PrintHostDevices::probe(p.canvas_device, PrintHostDevices::probe_timeout_for(p.canvas_device.printer_model));
    std::map<std::string, ElegooCanvasMapping::Remembered> memory;
    try {
        if (p.canvas_mapping.empty())
            memory = ElegooCanvasMapping::load();
    } catch (...) {}
    const ElegooCanvasMapping::UnattendedPlan plan =
        ElegooCanvasMapping::plan_unattended_send(st, p.canvas_used, memory, p.canvas_mapping, p.printer_name);

    json c;
    c["reached"]  = st.online;
    c["state"]    = st.state;
    c["canvas"]   = st.canvas;
    c["policy"]   = (int) plan.policy;
    c["explicit"] = plan.explicit_mapping;
    c["used"]     = plan.facts.used_filaments;
    c["mapped"]   = plan.facts.mapped_filaments;
    c["mismatches"] = plan.facts.type_mismatches;
    c["slot_map"] = ElegooStartPrint::format_slot_map(plan.entries);
    if (!plan.problems.empty())
        c["problems"] = plan.problems;
    result["canvas"] = c;

    if (!plan.may_start()) {
        why = plan.refusal;
        BOOST_LOG_TRIVIAL(warning) << "RemoteSend: Elegoo print not started (policy " << (int) plan.policy << ", state '" << st.state
                                   << "', canvas " << st.canvas << ", used " << plan.facts.used_filaments << ", mapped "
                                   << plan.facts.mapped_filaments << ", mismatches " << plan.facts.type_mismatches << ")";
        return false;
    }
    ElegooCanvasMapping::add_to_extended_info(plan, p.upload.extended_info);
    BOOST_LOG_TRIVIAL(info) << "RemoteSend: CANVAS slot_map for this print: [" << ElegooStartPrint::format_slot_map(plan.entries) << "]"
                            << (plan.canvas ? "" : " (no CANVAS: the start command keeps its old shape)");
    // A mapping somebody chose on the phone is remembered like one chosen in the desktop dialog.
    if (plan.canvas && plan.explicit_mapping && !plan.entries.empty()) {
        try {
            std::map<std::string, ElegooCanvasMapping::Remembered> m = ElegooCanvasMapping::load();
            ElegooCanvasMapping::remember(m, p.canvas_used, plan.choice, st.slots);
            ElegooCanvasMapping::save(m);
        } catch (...) {}
    }
    return true;
}

static void run_host(std::shared_ptr<Prepared> p, Sink& sink)
{
    json result;
    result["kind"]        = p->kind;
    result["mode"]        = p->mode;
    result["printer"]     = { { "id", p->printer_id }, { "name", p->printer_name } };
    result["host"]        = p->host->get_name();
    result["url"]         = p->host->get_host();
    // A reprint's source is inside the archive folder, and the phone must never learn where that
    // is (the design's privacy line: no paths on the wire). Its id says everything it needs.
    result["source"]      = p->from_record ? source_tag(*p) : p->upload.source_path.string();
    result["upload_path"] = p->upload.upload_path.string();
    result["post_action"] = p->upload.post_action == PrintHostPostUploadAction::StartPrint ? "start_print" : "none";
    result["two_step"]    = p->two_step;
    if (p->from_record) result["record"] = p->record_id;
    const bool starts_print = p->upload.post_action == PrintHostPostUploadAction::StartPrint || p->two_step;
    result["qidi_guard"]    = p->qidi_guard && starts_print;
    result["canvas_guard"]  = p->canvas_guard && starts_print;
    if (p->dry_run) {
        result["dry_run"] = true;
        sink.progress(99, "dry run: nothing was sent");
        sink.done(true, "", result);
        return;
    }
    // A QIDI Box printer: the Box mapping goes out first, or nothing is sent at all.
    if (p->qidi_guard && starts_print) {
        sink.progress(1, "reading the QIDI Box");
        std::string why;
        if (!qidi_guard_start(*p, result, why)) {
            sink.done(false, why, result);
            return;
        }
    }
    // An Elegoo Centauri Carbon 1: idle, and every filament on a loaded CANVAS tray of its own
    // material, or nothing is uploaded at all.
    if (p->canvas_guard && starts_print) {
        sink.progress(1, "reading the printer and its CANVAS");
        std::string why;
        if (!canvas_guard_start(*p, result, why)) {
            sink.done(false, why, result);
            return;
        }
    }
    std::string error;
    sink.progress(1, "uploading " + p->upload.upload_path.string());
    // Work List PR 8: a host that uploads and starts in one call (Elegoo Link on a CC1 sends Cmd 128
    // once the file is in) may have started the print although the call failed - a start timeout
    // is no proof it did not. Once bytes went out, such a failure is in doubt (WorkListDispatch::
    // send_in_doubt), never a plain "failed" that a person could queue and send again.
    const bool one_step_start = p->upload.post_action == PrintHostPostUploadAction::StartPrint && !p->two_step;
    std::atomic<bool> bytes_out { false };
    const bool ok = p->host->upload(
        p->upload,
        [&](Http::Progress prog, bool& cancel) {
            cancel = false;
            if (prog.ulnow > 0) bytes_out.store(true);
            if (prog.ultotal > 0) {
                const size_t pct = prog.ulnow * 100 / prog.ultotal;
                sink.progress((int) std::min<size_t>(95, pct * 95 / 100), "uploading " + std::to_string(pct) + "%");
            }
        },
        [&](wxString e) { error = e.ToUTF8().data(); },
        [&](wxString tag, wxString status) { if (tag == "resolve") result["resolved"] = std::string(status.ToUTF8().data()); });
    if (!ok) {
        if (one_step_start && bytes_out.load()) result["start_in_doubt"] = true;
        sink.done(false, error.empty() ? "upload failed" : error, result);
        return;
    }
    result["uploaded"] = true;
    archive_sent(p, p->upload.source_path.string(), result);
    deduct_spoolman(p, result);
    if (!p->two_step) { sink.done(true, "", result); return; }

    sink.progress(97, "starting the print");
    auto reply = std::make_shared<std::promise<json>>();
    auto once  = std::make_shared<std::atomic<bool>>(false);
    auto fut   = reply->get_future();
    p->host->async_start_print_job(p->upload.upload_path.string(), [reply, once](const json& r) {
        if (!once->exchange(true)) reply->set_value(r);
    });
    if (fut.wait_for(std::chrono::seconds(30)) != std::future_status::ready) {
        sink.done(false, "the printer did not answer the print start within 30 s (the file is uploaded)", result);
        return;
    }
    const json r          = fut.get();
    result["start_reply"] = r;
    if (r.is_null() || (r.is_object() && r.contains("error"))) {
        sink.done(false, "the printer did not start the print: " + (r.is_null() ? std::string("no reply") : r["error"].dump()), result);
        return;
    }
    if (!p->history_uid.empty())
        PlateHistoryRecorder::upgrade(p->plate, p->history_uid, PlateHistory::Action::SentAndStarted);
    sink.done(true, "", result);
}

// The same printer through the Snapmaker cloud: the Device tab's session (Work List PR 12), a person's Start only, or the
// account's own (U1AccountSend). False: nothing was sent, and the send goes on over the LAN.
static bool run_snapmaker_cloud(std::shared_ptr<Prepared> p, Sink& sink, json& result, U1SendGate::Hold& hold)
{
    std::shared_ptr<SnapmakerCloudRoute::Storage> storage = p->cloud_storage ? p->cloud_storage : p->cloud_job_storage;
    if (!storage) {
        auto stored = std::make_shared<std::shared_ptr<SnapmakerCloudRoute::Storage>>();
        if (on_main([stored]() { *stored = SnapmakerCloudRoute::live_storage(); })) storage = *stored;
    }
    if (!storage || !p->cloud_session || (p->mode != "print" && !p->cloud_storage)) {
        sink.done(false, !storage ? "nobody is signed in to the Snapmaker account on the Device tab, so nothing was sent" : "the Snapmaker cloud route only starts prints",
                  result);
        return true;
    }
    SnapmakerCloudRoute::Job job;
    job.serial         = p->cloud_serial;
    job.printer_name   = p->printer_name;
    job.path           = p->upload.source_path.string();
    job.filename       = p->lan_filename;
    job.mapping_script = result.value("mapping_script", std::string());
    BOOST_LOG_TRIVIAL(warning) << "RemoteSend: sending " << (p->cloud_storage     ? "a plate through the Snapmaker account" :
                                                              p->cloud_job_storage ? "a Work List job through the Snapmaker account" :
                                                                                     "a Work List job through the Snapmaker cloud session");
    SnapmakerCloudRoute::Limits  limits;
    SnapmakerCloudRoute::Options options;
    std::string                  refusal;
    options.start            = p->mode == "print";
    options.cancelled        = p->cancelled;
    options.look_after_start = p->cloud_storage != nullptr;
    if (p->lan_is_back)
        options.another_way = [&]() { return p->lan_is_back(refusal) || !refusal.empty(); };
    if (p->cloud_storage)
        limits.follow_ms = p->look_every_ms;
    const SnapmakerCloudRoute::Outcome out = SnapmakerCloudRoute::run_print(
        job, *p->cloud_session, *storage, [&sink](int pct, const std::string& text) { sink.progress(pct, text); },
        [&]() { archive_sent(p, job.path, result); }, limits, options);
    if (out.another_way) {
        if (refusal.empty())
            return false;
        sink.done(false, refusal, result);
        return true;
    }
    // A start nobody confirmed, or one that was accepted and not seen printing yet: it may still be about to.
    if (out.start_in_doubt || (out.ok && options.start && out.printer_state != "printing" && out.printer_state != "paused"))
        hold.linger();
    if (options.start && (out.ok || out.start_in_doubt) && (p->cloud_storage || p->cloud_job_storage))
        U1AccountRows::board().started(p->cloud_serial);
    // Only once the start went out: a job that comes back to Waiting is sent again.
    if (options.start && (out.ok || out.start_in_doubt)) deduct_spoolman(p, result);
    if (!out.filename.empty()) result["filename"] = out.filename; // the job is followed by the printer's own name for it
    if (!out.printer_state.empty()) result["printer_state"] = out.printer_state;
    result["file_on_printer"] = out.on_printer;
    if (out.start_in_doubt) result["start_in_doubt"] = true;
    if (out.returned) result["returned"] = true;
    if (out.ok || (p->cloud_storage && out.on_printer)) result["uploaded"] = true;
    result["left"] = out.left;
    if (out.ok && options.start && !p->history_uid.empty())
        PlateHistoryRecorder::upgrade(p->plate, p->history_uid, PlateHistory::Action::SentAndStarted);
    BOOST_LOG_TRIVIAL(warning) << "RemoteSend: Snapmaker cloud send " << (out.ok ? options.start ? "started" : "uploaded" : out.cancelled ? "cancelled" : out.returned ? "went back to Waiting" : out.start_in_doubt ? "is in doubt" : "failed");
    sink.done(out.ok, out.error, result);
    return true;
}

// A Snapmaker on the LAN: upload with print=false, then - for a print - the toolhead mapping and
// the start, each a plain HTTP call. Nothing here needs the PC to be connected to the printer.
static void run_snapmaker(std::shared_ptr<Prepared> p, Sink& sink)
{
    json result;
    result["kind"]     = "snapmaker";
    result["mode"]     = p->mode;
    result["printer"]  = { { "id", p->printer_id }, { "name", p->printer_name } };
    if (p->cloud) result["route"] = "cloud";
    else result["url"] = SnapmakerLan::base_url(p->lan);
    result["source"]   = p->from_record ? source_tag(*p) : p->upload.source_path.string();
    result["filename"] = p->lan_filename;
    if (p->from_record) result["record"] = p->record_id;
    json filaments = json::array();
    for (const SnapmakerLan::FileFilament& f : p->file_filaments) {
        json j;
        j["index"]   = f.index;
        j["color"]   = f.color;
        j["type"]    = f.type;
        j["used"]    = f.used;
        j["used_g"]  = f.used_g;
        j["toolhead"] = (size_t) f.index < p->mapping.size() ? p->mapping[f.index] : -1;
        if (f.tool >= 0) j["tool"] = f.tool;
        filaments.push_back(j);
    }
    result["filaments"] = filaments;
    // The phone and the archive map the project's filaments; the printer maps the G-code's tools.
    const std::vector<int> tool_mapping = SnapmakerLan::gcode_mapping(p->file_filaments, p->mapping);
    if (p->mode == "print") {
        result["mapping"]        = p->mapping;
        result["mapping_script"] = SnapmakerLan::mapping_script(tool_mapping, p->unload_at_end, p->preferences);
        result["unload_at_end"]  = p->unload_at_end;
        result["unload_supported"] = p->unload_supported;
    }
    if (p->dry_run) {
        result["dry_run"] = true;
        sink.progress(99, "dry run: nothing was sent");
        sink.done(true, "", result);
        return;
    }
    // One send per printer at a time, whoever asked for it.
    const std::unique_ptr<U1SendGate::Hold> hold = U1SendGate::take(p->cloud ? p->cloud_serial : p->lan.id);
    if (!hold) {
        result["gate"]     = true;
        result["returned"] = true; // a Work List job goes back to Waiting: nothing was sent
        sink.done(false, "a print is already being sent to " + p->printer_name + ", so nothing was sent", result);
        return;
    }
    if (p->cloud) {
        if (run_snapmaker_cloud(p, sink, result, *hold))
            return;
        // The printer answers at its address: from here on a LAN send like any other, under the same gate.
        BOOST_LOG_TRIVIAL(warning) << "RemoteSend: the printer answers on the LAN, so the file goes there";
        p->cloud              = false;
        p->history_connection = "snapmaker_lan";
        result["route"]       = "lan";
        result["url"]         = SnapmakerLan::base_url(p->lan);
    }
    std::string error;
    // The send was decided on a status up to a few seconds old: ask once more, uncached, before a
    // print's file goes up, so a print started on the printer meanwhile is never interrupted.
    if (p->mode == "print") {
        const SnapmakerLan::Status now = SnapmakerLan::status_now(p->lan);
        if (now.online && now.printing()) {
            sink.done(false, p->printer_name + " is " + (now.state == "paused" ? "paused mid-print" : "printing") + " (" + now.filename +
                                 "), so nothing was sent",
                      result);
            return;
        }
    }
    if (p->reuse_remote && p->mode == "print") {
        // A reprint of a file the printer still holds: nothing to upload, start it where it is.
        result["uploaded"]    = false;
        result["reused_file"] = true;
        sink.progress(90, p->lan_filename + " is still on the printer");
    } else {
        sink.progress(1, "uploading " + p->lan_filename);
        if (!SnapmakerLan::upload(p->lan, p->upload.source_path.string(), p->lan_filename,
                                  [&sink](int pct) { sink.progress(std::min(95, pct * 95 / 100), "uploading " + std::to_string(pct) + "%"); },
                                  error, SnapmakerLan::UPLOAD_STALL_S, p->cancelled)) {
            sink.done(false, error.empty() ? "the upload failed" : error, result);
            return;
        }
        result["uploaded"] = true;
    }
    archive_sent(p, p->upload.source_path.string(), result);
    if (!p->before_start) // else with the start, which may still be refused
        deduct_spoolman(p, result);
    long long size     = 0;
    if (SnapmakerLan::metadata(p->lan, p->lan_filename, size, error))
        result["size"] = size;
    else
        result["metadata_error"] = error; // the file may still be there; the print start will tell
    if (p->mode != "print") {
        sink.progress(100, "uploaded");
        sink.done(true, "", result);
        return;
    }
    sink.progress(97, "starting the print");
    if (p->cancelled && p->cancelled()) {
        sink.done(false, "", result);
        return;
    }
    if (p->before_start)
        if (const std::string why = p->before_start(); !why.empty()) {
            sink.done(false, why, result);
            return;
        }
    json sent;
    // A printer that reports no toolheads at all (a plain Klipper machine someone added by IP) has
    // nothing to map: the standard start is right for it.
    const bool mapped = !p->toolheads.empty();
    bool       in_doubt = false;
    bool       ok     = mapped ? SnapmakerLan::start_print_mapped(p->lan, p->lan_filename, tool_mapping, p->unload_at_end, sent, error, p->preferences, &in_doubt)
                               : SnapmakerLan::start_print(p->lan, p->lan_filename, error, &in_doubt);
    result["start"] = sent;
    if (!ok && in_doubt) {
        // The start went out and nobody knows what became of it. It is not sent again: the printer is looked at.
        sink.progress(98, "the printer did not confirm the start, looking at it");
        for (int i = 0; i < 6 && !ok; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(p->look_every_ms));
            const SnapmakerLan::Status st = SnapmakerLan::status_now(p->lan);
            // It was idle before the start, so a print of this file is this one.
            ok = st.printing() && fs::path(st.filename).filename() == fs::path(p->lan_filename).filename();
        }
        if (!ok) {
            hold->linger();
            result["start_in_doubt"] = true;
            sink.done(false, error + ". Look at the printer before sending again: it may have taken the file.", result);
            return;
        }
    }
    if (!ok) {
        sink.done(false, error + " (the file is on the printer)", result);
        return;
    }
    if (p->before_start)
        deduct_spoolman(p, result);
    // An upload made to start later, started now: the record is a print from here on.
    if (p->from_record && !p->record_id.empty())
        GcodeArchive::set_mode(p->record_id, "print", p->reuse_remote ? p->lan_filename : std::string());
    // Plate print history: the printer accepted the start.
    if (!p->history_uid.empty())
        PlateHistoryRecorder::upgrade(p->plate, p->history_uid, PlateHistory::Action::SentAndStarted);
    // What the printer itself says a moment later - the only proof the job took.
    for (int i = 0; i < 6; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(p->look_every_ms));
        const SnapmakerLan::Status st = SnapmakerLan::status_now(p->lan); // never the cached answer here
        result["printer_state"]       = st.state;
        result["printer_file"]        = st.filename;
        if (st.state == "printing" || st.state == "paused") {
            sink.progress(100, "printing");
            sink.done(true, "", result);
            return;
        }
        if (st.state == "error") {
            sink.done(false, "the printer refused the print" + (st.message.empty() ? "" : ": " + st.message), result);
            return;
        }
    }
    // It accepted every call but has not started yet: not a failure, just not proof. It may still be about to.
    hold->linger();
    sink.progress(100, "sent");
    sink.done(true, "", result);
}

#ifdef EDGE_PYTHON_PLUGINS
LifecyclePlan lifecycle_plan(const Prepared& p)
{
    LifecyclePlan plan;
    plan.fire       = !p.dry_run;
    plan.device_id  = p.printer_id;
    const auto leaf = [](const std::string& path) {
        try {
            return fs::path(path).filename().string();
        } catch (...) {
            return std::string();
        }
    };
    if (p.kind == "bambu") {
        const bool upload_only = p.mode == "upload";
        plan.started  = static_cast<int>(upload_only ? LifecycleEvent::SendJobStarted : LifecycleEvent::PrintJobStarted);
        plan.finished = static_cast<int>(upload_only ? LifecycleEvent::SendJobFinished : LifecycleEvent::PrintJobFinished);
        plan.name     = !p.params.project_name.empty() ? p.params.project_name : leaf(p.params.filename);
        plan.source   = "phone_hub:bambu";
    } else {
        plan.started  = static_cast<int>(LifecycleEvent::UploadStarted);
        plan.finished = static_cast<int>(LifecycleEvent::UploadFinished);
        if (p.kind == "snapmaker") {
            plan.name   = leaf(p.lan_filename);
            plan.source = p.cloud ? "phone_hub:snapmaker_cloud" : "phone_hub:snapmaker_lan";
        } else {
            plan.name   = leaf(p.upload.upload_path.string());
            plan.source = "phone_hub:print_host";
            if (p.host)
                plan.source += std::string(":") + p.host->get_name();
        }
    }
    if (p.from_record)
        plan.source += ":reprint";
    return plan;
}

Sink with_lifecycle_events(const Prepared& p, Sink sink)
{
    LifecyclePlan plan;
    try {
        plan = lifecycle_plan(p);
    } catch (...) {
        return sink;
    }
    if (!plan.fire)
        return sink;
    EDGE_LIFECYCLE_FIRE(static_cast<LifecycleEvent>(plan.started),
        ctx.name      = plan.name;
        ctx.device_id = plan.device_id;
        ctx.source    = plan.source;
        ctx.code      = LifecycleEvtCode::Ok;);
    try {
        auto finished = std::make_shared<std::atomic<bool>>(false);
        auto inner    = std::move(sink.done);
        sink.done     = [plan, finished, inner](bool ok, const std::string& error, const json& result) {
            if (!finished->exchange(true)) {
                EDGE_LIFECYCLE_FIRE(static_cast<LifecycleEvent>(plan.finished),
                    ctx.name      = plan.name;
                    ctx.device_id = plan.device_id;
                    ctx.source    = plan.source;
                    ctx.code      = ok ? LifecycleEvtCode::Ok : LifecycleEvtCode::Error;
                    ctx.msg       = ok ? std::string() : ::Slic3r::detail::lifecycle_mask_url_secrets(error););
            }
            if (inner)
                inner(ok, error, result);
        };
    } catch (...) {}
    return sink;
}
#endif

void run(std::shared_ptr<Prepared> p, Sink sink)
{
    // Agent test mode: no send leaves the test copy.
    if (Slic3r::AgentTestMode::refuse("send to a printer")) {
        sink.done(false, Slic3r::AgentTestMode::refusal("send to a printer"), json::object());
        return;
    }
    // Plugin lifecycle events (flag ON only; an OFF build passes the sink on untouched).
    EDGE_LIFECYCLE_ONLY(if (p) sink = with_lifecycle_events(*p, std::move(sink));)
    try {
        if (p->kind == "bambu")           run_bambu(p, sink);
        else if (p->kind == "snapmaker")  run_snapmaker(p, sink);
        else                              run_host(p, sink);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << e.what();
        sink.done(false, std::string("send failed: ") + e.what(), json::object());
    } catch (...) {
        sink.done(false, "send failed", json::object());
    }
}

void run_on_lan(std::shared_ptr<Prepared> p, Sink sink)
{
    if (Slic3r::AgentTestMode::refuse("send to a printer")) {
        sink.done(false, Slic3r::AgentTestMode::refusal("send to a printer"), json::object());
        return;
    }
    try {
        run_snapmaker(p, sink);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "RemoteSend: " << e.what();
        sink.done(false, std::string("send failed: ") + e.what(), json::object());
    } catch (...) {
        sink.done(false, "send failed", json::object());
    }
}

// ----------------------------------------------------------- /api/printers ----

void describe_bambu(MachineObject* m, json& p)
{
    p["kind"]            = "bambu";
    p["lan_mode"]        = m->is_lan_mode_printer();
    p["access_code_set"] = m->has_access_right();
    p["has_ams"]         = m->has_ams();
    p["ams_mapping"]     = m->is_support_ams_mapping();
    p["sdcard"]          = m->get_sdcard_state() == MachineObject::SdcardState::HAS_SDCARD_NORMAL;
    std::string profile_model;
    p["model_matches"]   = same_printer_model(m, &profile_model);
    p["profile_model"]   = profile_model;
    p["can_upload"]      = true;
    p["can_print"]       = true;
    p["options"]         = { { "bed_leveling", remembered("bed_leveling") }, { "flow_cali", remembered("flow_cali") },
                             { "timelapse", remembered("timelapse") },       { "vibration_cali", false },
                             { "use_ams", m->has_ams() } };
}

// Plater::priv::get_export_gcode_filename (Plater.cpp:16778) for a plate that is not the current
// one: that helper reads partplate_list.get_curr_plate(), and merely listing printers must not move
// the plate the PC shows. Same rule - the project name (or the first object's, for a project that
// was never named or saved), then the plate's own name, or "_plate_<n>" when there is more than one.
std::string export_name_for(int plate, const std::string& extension)
{
    Plater* plater = wxGetApp().plater();
    if (!plater) return {};
    PartPlateList& plates = plater->get_partplate_list();
    if (plate < 0 || plate >= plates.get_plate_count()) plate = plates.get_curr_plate_index();
    if (plate < 0 || plate >= plates.get_plate_count()) return {};
    std::string       suffix;
    const std::string plate_name = plates.get_plate(plate)->get_plate_name();
    if (!plate_name.empty())
        suffix = "_" + plate_name;
    else if (plates.get_plate_count() > 1)
        suffix = "_plate_" + std::to_string(plate + 1);
    wxString base = plater->get_project_name();
    // An unsaved, unnamed project is named after its first object, as the export does.
    if (plater->get_project_filename().empty() && base == _L("Untitled") && !plater->model().objects.empty())
        base = wxString(fs::path(plater->model().objects.front()->name).replace_extension().c_str());
    return std::string(base.ToUTF8().data()) + suffix + extension;
}

std::string lan_upload_name(int plate) { return export_name_for(plate, ".gcode"); }

void list_hosts(json& printers, int plate)
{
    // The Snapmakers on the LAN are listed by the caller from its own thread (RemoteAccess::
    // api_printers): listing them probes each one over HTTP with a 4 s timeout when the status
    // cache is stale, and this function runs on the GUI thread. Doing it here froze the whole
    // window while the phone's Devices page polled (2026-09-06).
    PresetBundle*       bundle = wxGetApp().preset_bundle;
    DynamicPrintConfig& cfg    = bundle->printers.get_edited_preset().config;
    const bool          use_3mf = bundle->is_bbl_vendor();
    const std::string   upload_name = export_name_for(plate, use_3mf ? ".gcode.3mf" : ".gcode");
    const std::string   url         = cfg.opt_string("print_host");
    const bool          bbl         = bundle->use_bbl_network();
    // Every saved print-host device of every printer model (<datadir>/hub/print_host_devices.json),
    // whatever printer preset is selected: like a Bambu printer or a LAN Snapmaker, a saved printer
    // is on the list all the time. Only the selected model's devices offer a send (the plate was
    // sliced for that model); the rest are there to be watched. Their live state is filled in off
    // this thread by RemoteControl::describe_hosts (Moonraker / PrusaLink probes, and the hub's own
    // on-demand SDCP connection for an Elegoo Centauri Carbon); the rest stay "unknown".
    PrintHostDevices::HostListing listing;
    std::string                   model_key;
    try {
        PrintHostDevices::migrate_from_presets(*bundle); // every visible preset's address becomes a device
        model_key = bbl ? std::string() : PrintHostDevices::current_model_key(*bundle);
        listing   = PrintHostDevices::host_listing(PrintHostDevices::all_devices(), model_key, bbl ? std::string() : url,
                                                   PrintHostDevices::from_config(cfg).host_type);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "[PrintHostDevices] listing devices failed: " << e.what();
        listing          = {};
        listing.host_row = !url.empty() && !bbl;
    } catch (...) {
        listing          = {};
        listing.host_row = !url.empty() && !bbl;
    }
    // The preset's own print host - unless it is one of the devices below (an Elegoo printer the
    // preset points at is listed once, under the device's stable id).
    if (listing.host_row) {
        std::unique_ptr<PrintHost> host(PrintHost::get_print_host(&cfg, false));
        json p;
        p["id"]          = "host";
        p["kind"]        = "printhost";
        p["name"]        = (host ? std::string(host->get_name()) : std::string("print host")) + " " + url;
        p["model"]       = cfg.opt_string("printer_model");
        p["url"]         = url;
        p["online"]      = true; // a print host has no live status here; the upload itself tells
        p["can_upload"]  = host != nullptr;
        p["can_print"]   = host && host->get_post_upload_actions().has(PrintHostPostUploadAction::StartPrint) &&
                           (dynamic_cast<Moonraker*>(host.get()) == nullptr || dynamic_cast<Moonraker_Mqtt*>(host.get()) != nullptr);
        p["upload_name"] = upload_name;
        printers.push_back(p);
    }
    const std::string selected = model_key.empty() ? std::string() : PrintHostDevices::last_used_id(model_key);
    const std::string norm_url = PrintHostDevices::normalize_address(url);
    for (const PrintHostDevices::ListedDevice& l : listing.devices) try {
        const PrintHostDevices::Device& d = l.device;
        json p;
        p["id"]           = "ph:" + d.id;
        p["kind"]         = "printhost";
        p["name"]         = d.display_name();
        p["url"]          = d.address;
        // Same address, reduced to a bare host: what the hub's camera join compares against
        // (RemoteHub::summary_json), same as the "connect" card below.
        p["ip"]           = SnapmakerLan::host_of(d.address);
        p["host_type"]    = d.host_type;
        p["device_id"]    = d.id;
        p["model_key"]    = l.model_key;
        p["alias"]        = d.alias;
        p["online"]       = true; // no live status until describe_hosts answers for it
        p["status"]       = "unknown";
        p["can_pause"]    = false;
        p["can_resume"]   = false;
        p["can_stop"]     = false;
        p["print_error"]  = nullptr;
        if (l.selected_model) {
            p["model"] = d.printer_model.empty() ? cfg.opt_string("printer_model") : d.printer_model;
            // Not "the main printer" - the one the last plate went to, which is what the desktop
            // send dialog and the Device tab preselect. Falls back to whichever device happens to
            // carry the preset's own address when nothing was ever sent.
            const bool is_last = (!selected.empty() && d.id == selected) ||
                                 (selected.empty() && !norm_url.empty() && PrintHostDevices::normalize_address(d.address) == norm_url);
            p["last_used"]  = is_last;
            p["is_current"] = is_last; // phase 1's name for it, kept so the phone's list still reads
            // A device can be sent to, whatever the preset's own print_host says:
            // POST /api/plates/{i}/send?printer=ph:<id> builds the host from this device.
            DynamicPrintConfig         dev_cfg = PrintHostDevices::config_for(d, cfg);
            std::unique_ptr<PrintHost> dev_host(PrintHost::get_print_host(&dev_cfg, false));
            p["can_upload"]  = dev_host != nullptr;
            p["can_print"]   = dev_host && dev_host->get_post_upload_actions().has(PrintHostPostUploadAction::StartPrint) &&
                               (dynamic_cast<Moonraker*>(dev_host.get()) == nullptr || dynamic_cast<Moonraker_Mqtt*>(dev_host.get()) != nullptr);
            p["upload_name"] = upload_name;
        } else {
            // Another printer model's device: monitoring (and, for an Elegoo Centauri Carbon,
            // control) only - the current plate was sliced for another printer, so no send.
            p["model"]         = d.printer_model.empty() ? l.model_key : d.printer_model;
            p["last_used"]     = false;
            p["is_current"]    = false;
            p["model_matches"] = false;
            p["can_upload"]    = false;
            p["can_print"]     = false;
        }
        printers.push_back(p);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "[PrintHostDevices] listing a device failed: " << e.what();
    } catch (...) {}

    std::shared_ptr<PrintHost> connected;
    wxGetApp().get_connect_host(connected);
    if (connected) {
        const std::string host  = connected->get_host();
        // Which printer it is, the session knows best: several may be marked as connected.
        // Through the Snapmaker cloud the host is the cloud's MQTT broker
        // (a1pr8yczi3n0se.iot.us-west-1.amazonaws.com:8883), which named the card "Snapmaker
        // a1pr8y...amazonaws.com" and read as the printer's address. The card is named after the
        // printer the Device tab marked connected instead, and says "cloud" rather than an address.
        const bool        cloud = SnapmakerLan::is_cloud_host(host);
        const std::string serial = cloud ? connected->get_sn() : std::string();
        DeviceInfo        which;
        bool              known = false;
        if (wxGetApp().app_config)
            for (const DeviceInfo& d : wxGetApp().app_config->get_devices()) {
                if (!serial.empty()) {
                    if (!known && boost::iequals(d.sn, serial)) { which = d; known = true; }
                    continue;
                }
                if (!d.connected) continue;
                const bool same_addr = !d.ip.empty() && host.compare(0, d.ip.size(), d.ip) == 0;
                if (!known || same_addr) { which = d; known = true; }
                if (same_addr) break;
            }
        json p;
        p["id"]          = "connect";
        p["kind"]        = "connect";
        p["name"]        = known && !which.dev_name.empty() ? which.dev_name
                                                            : (cloud ? std::string("Snapmaker (cloud)") : "Snapmaker " + host);
        p["model"]       = known && !which.model_name.empty() ? which.model_name : cfg.opt_string("printer_model");
        p["url"]         = host;
        p["via"]         = cloud ? "cloud" : "lan";
        if (!cloud) p["ip"] = SnapmakerLan::host_of(host);
        // The LAN card of the same printer, when it has one: /api/printers lets that card win while
        // it answers (RemoteAccess::api_printers), and the connect stays as the cloud fallback.
        if (!serial.empty()) p["lan_id"] = "sm:" + serial;
        else if (known && !which.sn.empty()) p["lan_id"] = "sm:" + which.sn;
        p["online"]      = connected->check_sn_arrived();
        p["can_upload"]  = true;
        p["can_print"]   = dynamic_cast<Moonraker_Mqtt*>(connected.get()) != nullptr;
        p["upload_name"] = upload_name;
        printers.push_back(p);
    }
}

} // namespace RemoteSend
} // namespace GUI
} // namespace Slic3r
