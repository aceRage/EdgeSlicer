#include "PrintJob.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/LifecycleFire.hpp"
#include "libslic3r/MTUtils.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "slic3r/GUI/BambuSendDiagnosis.hpp"
#include "slic3r/Utils/BambuConnectStatus.hpp"
#include "slic3r/GUI/GcodeArchive.hpp"
#include "slic3r/GUI/PlatePrintHistoryRecorder.hpp"
#include "slic3r/GUI/SkipObjects.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/format.hpp"
#include "bambu_networking.hpp"

namespace Slic3r {
namespace GUI {

static auto check_gcode_failed_str      = L("Abnormal print file data. Please slice again.");
static auto     printjob_cancel_str         = L("Task canceled.");
static auto     timeout_to_upload_str       = L("Upload task timed out. Please check the network status and try again.");
static auto     failed_in_cloud_service_str = L("Cloud service connection failed. Please try again.");
static auto     file_is_not_exists_str      = L("Print file not found. Please slice again.");
static auto file_over_size_str = L("The print file exceeds the maximum allowable size (1GB). Please simplify the model and slice again.");
static auto print_canceled_str    = L("Task canceled.");
static auto send_print_failed_str = L("Failed to send the print job. Please try again.");
static auto upload_ftp_failed_str = L("Failed to upload file to ftp. Please try again.");
// Ultra: the file reached the printer but the printer never started it - the LAN start command
// was lost. Say so, instead of reporting a successful send the printer knows nothing about.
static auto lan_not_started_str   = L("The file was uploaded but the printer did not start the job. Check that the printer is reachable and idle, then send again.");
static auto verify_job_failed_str = L("Sending to the printer failed. The access code may be wrong, the printer may be unreachable, or its storage may be full or write-protected. Check them, then send again.");

static auto     desc_network_error          = L("Check the current status of the bambu server by clicking on the link above.");
static auto     desc_file_too_large         = L("The size of the print file is too large. Please adjust the file size and try again.");
static auto     desc_fail_not_exist         = L("Print file not found, please slice it again and send it for printing.");

static auto desc_upload_ftp_failed      = L("Failed to upload print file to FTP. Please check the network status and try again.");

static auto sending_over_lan_str        = L("Sending print job over LAN");
static auto sending_over_cloud_str      = L("Sending print job through cloud service");

static wxString wait_sending_finish         = _L("Print task sending times out.");
//static wxString desc_wait_sending_finish    = _L("The printer timed out while receiving a print job. Please check if the network is functioning properly and send the print again.");
//static wxString desc_wait_sending_finish    = _L("The printer timed out while receiving a print job. Please check if the network is functioning properly.");

PrintJob::PrintJob(std::string dev_id)
: m_plater{wxGetApp().plater()},
    m_dev_id(dev_id),
    m_is_calibration_task(false)
{
    m_print_job_completed_id = m_plater->get_print_finished_event();
}

void PrintJob::prepare()
{
    if (job_data.is_from_plater)
        m_plater->get_print_job_data(&job_data);
    std::string temp_file = Slic3r::resources_dir() + "/check_access_code.txt";
    auto check_access_code_path = temp_file.c_str();
    BOOST_LOG_TRIVIAL(trace) << "sned_job: check_access_code_path = " << check_access_code_path;
    job_data._temp_path = fs::path(check_access_code_path);
}

void PrintJob::on_success(std::function<void()> success)
{
    m_success_fun = success;
}

std::string PrintJob::truncate_string(const std::string& str, size_t maxLength)
{
    if (str.length() <= maxLength)
    {
        return str;
    }

    wxString local_str = wxString::FromUTF8(str);
    wxString truncatedStr;

    for (auto i = 1; i < local_str.Length(); i++) {
        wxString tagStr = local_str.Mid(0, i);
        if (tagStr.ToUTF8().length() >= maxLength) {
            truncatedStr = local_str.Mid(0, i - 1);
            break;
        }
    }
    return truncatedStr.utf8_string();
}


wxString PrintJob::get_http_error_msg(unsigned int status, std::string body)
{
    try {
        int code = 0;
        std::string error;
        std::string message;
        wxString result;
        if (status >= 400 && status < 500)
            try {
            json j = json::parse(body);
            if (j.contains("code")) {
                if (!j["code"].is_null())
                    code = j["code"].get<int>();
            }
            if (j.contains("error")) {
                if (!j["error"].is_null())
                    error = j["error"].get<std::string>();
            }
            if (j.contains("message")) {
                if (!j["message"].is_null())
                    message = j["message"].get<std::string>();
            }
        }
        catch (...) {
            ;
        }
        else if (status == 503) {
            return _L("Service Unavailable");
        }
        else {
            wxString unkown_text = _L("Unknown Error.");
            unkown_text += wxString::Format("status=%u, body=%s", status, body);
            BOOST_LOG_TRIVIAL(error) << "http_error: status=" << status << ", code=" << code << ", error=" << error;
            return unkown_text;
        }

        BOOST_LOG_TRIVIAL(error) << "http_error: status=" << status << ", code=" << code << ", error=" << error;

        result = wxString::Format("code=%u, error=%s", code, from_u8(error));
        return result;
    } catch(...) {
        ;
    }
    return wxEmptyString;
} 

void PrintJob::process(Ctl &ctl)
{
    /* display info */
    std::string msg;
    wxString error_str;
    int curr_percent = 10;
    NetworkAgent* m_agent = wxGetApp().getAgent();
    AppConfig* config = wxGetApp().app_config;

    if (this->connection_type == "lan") {
        msg = _u8L("Sending print job over LAN");
    }
    else {
        msg = _u8L("Sending print job through cloud service");
    }

    ctl.update_status(0, msg);
    if (Slic3r::AgentTestMode::refuse("send to a printer")) {
        ctl.update_status(0, Slic3r::AgentTestMode::refusal("send to a printer"));
        return;
    }
    // A status-only printer prints through Bambu Connect; EdgeSlicer only reads its status.
    if (config != nullptr && BambuConnectStatus::is_status_only(*config, m_dev_id)) {
        ctl.update_status(0, _u8L("This printer is added for status only and prints through Bambu Connect. "
                                  "Use Send to Bambu Connect to print on it."));
        return;
    }
    ctl.call_on_main_thread([this] { prepare(); }).wait();

    int result = -1;
    std::string http_body;

    // PrintJobStarted fires once, just before the first attempt to hand the job to the printer.
    EDGE_LIFECYCLE_ONLY(const auto mark_lifecycle_started = [this]() {
        if (m_lifecycle_started)
            return;
        EDGE_LIFECYCLE_FIRE(LifecycleEvent::PrintJobStarted,
            ctx.name      = m_project_name;
            ctx.device_id = m_dev_id;
            ctx.source    = "print_job";);
        m_lifecycle_started = true;
    };)

    int total_plate_num = plate_data.plate_count;
    if (!plate_data.is_valid) {
        total_plate_num =  m_plater->get_partplate_list().get_plate_count();
        PartPlate *plate = m_plater->get_partplate_list().get_plate(job_data.plate_idx);
        if (plate == nullptr) {
            plate = m_plater->get_partplate_list().get_curr_plate();
            if (plate == nullptr) return;
        }

        /* check gcode is valid */
        if (!plate->is_valid_gcode_file() && m_print_type == "from_normal") {
            ctl.update_status(curr_percent, _u8L(check_gcode_failed_str));
            return;
        }

        if (ctl.was_canceled()) {
            ctl.update_status(curr_percent, _u8L(printjob_cancel_str));
            return;
        }
    }

    m_project_name = truncate_string(m_project_name, 100);
    int curr_plate_idx = 0;

    if (m_print_type == "from_normal") {
        if (plate_data.is_valid)
            curr_plate_idx = plate_data.cur_plate_index;
        if (job_data.plate_idx >= 0)
            curr_plate_idx = job_data.plate_idx + 1;
        else if (job_data.plate_idx == PLATE_CURRENT_IDX)
            curr_plate_idx = m_plater->get_partplate_list().get_curr_plate_index() + 1;
        else if (job_data.plate_idx == PLATE_ALL_IDX)
            curr_plate_idx = m_plater->get_partplate_list().get_curr_plate_index() + 1;
        else
            curr_plate_idx = m_plater->get_partplate_list().get_curr_plate_index() + 1;
    }
    else if(m_print_type == "from_sdcard_view") {
        curr_plate_idx = m_print_from_sdc_plate_idx;
    }

    PartPlate* curr_plate = m_plater->get_partplate_list().get_curr_plate();
    if (curr_plate) {
        this->task_bed_type = bed_type_to_gcode_string(plate_data.is_valid ? plate_data.bed_type : curr_plate->get_bed_type(true));
    }

    BBL::PrintParams params;

    // local print access
    params.dev_ip = m_dev_ip;
    params.use_ssl_for_ftp  = m_local_use_ssl_for_ftp;
    params.use_ssl_for_mqtt  = m_local_use_ssl_for_mqtt;
    params.username = "bblp";
    params.password = m_access_code;

    // check access code and ip address. The check is a small upload to the printer's card, so a
    // printer without one that prints from its internal storage skips it, as Bambu Studio does (it
    // checks the access code over the internal-storage service instead).
    if (this->connection_type == "lan" && m_print_type == "from_normal" && !this->has_sdcard && this->could_emmc_print) {
        BOOST_LOG_TRIVIAL(info) << "print_job: no usable card, the printer prints from internal storage: no FTPS access-code check";
    } else if (this->connection_type == "lan" && m_print_type == "from_normal") {
        params.dev_id = m_dev_id;
        params.project_name = "verify_job";
        params.filename = job_data._temp_path.string();
        params.connection_type = this->connection_type;

        result = m_agent->start_send_gcode_to_sdcard(params, nullptr, nullptr, nullptr);
        if (result != 0) {
            // The check is a small upload, so a printer that cannot be reached or a full or
            // write-protected card fails it as well as a wrong access code. The plug-in does not say
            // which, so say what failed and let the user check the IP address and access code.
            BOOST_LOG_TRIVIAL(error) << "print_job: verify_job failed, result = " << result;
            m_plater->update_print_error_info(result, _u8L(verify_job_failed_str), "");
            ctl.show_error_info(_u8L(verify_job_failed_str), 0, "", "");
            if (m_enter_ip_address_fun_fail)
                m_enter_ip_address_fun_fail();
            m_job_finished = true;
            return;
        }

        params.project_name = "";
        params.filename = "";
    }

    params.dev_id               = m_dev_id;
    params.ftp_folder           = m_ftp_folder;
    params.filename             = job_data._3mf_path.string();
    params.config_filename      = job_data._3mf_config_path.string();
    params.plate_index          = curr_plate_idx;
    params.task_bed_leveling    = this->task_bed_leveling;
    params.task_flow_cali       = this->task_flow_cali;
    params.task_vibration_cali  = this->task_vibration_cali;
    params.task_layer_inspect   = this->task_layer_inspect;
    params.task_record_timelapse= this->task_record_timelapse;
    params.ams_mapping          = this->task_ams_mapping;
    params.ams_mapping2         = this->task_ams_mapping2;
    params.ams_mapping_info     = this->task_ams_mapping_info;
    params.nozzles_info         = this->task_nozzles_info;
    params.nozzle_mapping_request = this->task_nozzle_mapping_request;
    params.extruder_cali_manual_mode = this->extruder_cali_manual_mode;
    params.connection_type      = this->connection_type;
    params.task_use_ams         = this->task_use_ams;
    params.task_bed_type        = this->task_bed_type;
    params.print_type           = this->m_print_type;
    params.auto_bed_leveling    = this->auto_bed_leveling;
    params.auto_flow_cali       = this->auto_flow_cali;
    params.auto_offset_cali     = this->auto_offset_cali;

    if (m_print_type == "from_sdcard_view") {
        params.dst_file = m_dst_path;
    }

    if (wxGetApp().model().model_info && wxGetApp().model().model_info.get()) {
        ModelInfo* model_info = wxGetApp().model().model_info.get();
        auto origin_profile_id = model_info->metadata_items.find(BBL_DESIGNER_PROFILE_ID_TAG);
        if (origin_profile_id != model_info->metadata_items.end()) {
            try {
                params.origin_profile_id    = stoi(origin_profile_id->second.c_str());
            }
            catch(...) {}
        }
        auto origin_model_id = model_info->metadata_items.find(BBL_DESIGNER_MODEL_ID_TAG);
        if (origin_model_id != model_info->metadata_items.end()) {
            try {
                params.origin_model_id = origin_model_id->second;
            }
            catch(...) {}
        }

        auto profile_name = model_info->metadata_items.find(BBL_DESIGNER_PROFILE_TITLE_TAG);
        if (profile_name != model_info->metadata_items.end()) {
            try {
                params.preset_name = profile_name->second;
            }
            catch (...) {}
        } 
        
        auto model_name = model_info->metadata_items.find(BBL_DESIGNER_MODEL_TITLE_TAG);
        if (model_name != model_info->metadata_items.end()) {
            try {

                std::string mall_model_name = model_name->second;
                std::replace(mall_model_name.begin(), mall_model_name.end(), ' ', '_');
                const char* unusable_symbols = "<>[]:/\\|?*\" ";
                for (const char* symbol = unusable_symbols; *symbol != '\0'; ++symbol) {
                    std::replace(mall_model_name.begin(), mall_model_name.end(), *symbol, '_');
                }

                std::regex pattern("_+");
                params.project_name = std::regex_replace(mall_model_name, pattern, "_");
            }
            catch (...) {}
        }
    }

    params.stl_design_id = 0;
    if (!wxGetApp().model().stl_design_id.empty()) {

        auto country_code = wxGetApp().app_config->get_country_code();
        bool match_code = false;

        if (wxGetApp().model().stl_design_country == "DEV" && (country_code == "ENV_CN_DEV" || country_code == "NEW_ENV_DEV_HOST")) {
            match_code = true;
        }

        if (wxGetApp().model().stl_design_country == "QA" && (country_code == "ENV_CN_QA" || country_code == "NEW_ENV_QAT_HOST")) {
            match_code = true;
        }

        if (wxGetApp().model().stl_design_country == "CN_PRE" && (country_code == "ENV_CN_PRE" || country_code == "NEW_ENV_PRE_HOST")) {
            match_code = true;
        }

        if (wxGetApp().model().stl_design_country == "US_PRE" && country_code == "ENV_US_PRE") {
            match_code = true;
        }

        if (country_code == wxGetApp().model().stl_design_country) {
            match_code = true;
        }

        if (match_code) {
            int stl_design_id = 0;
            try {
                stl_design_id = std::stoi(wxGetApp().model().stl_design_id);
            }
            catch (const std::exception&) {
                stl_design_id = 0;
            }
            params.stl_design_id = stl_design_id;
        }
    }

    if (params.preset_name.empty() && m_print_type == "from_normal") { params.preset_name = wxString::Format("%s_plate_%d", m_project_name, curr_plate_idx).ToStdString(); }
    if (params.project_name.empty()) {params.project_name = m_project_name;}

    if (m_is_calibration_task) {
        params.project_name = m_project_name;
        params.origin_model_id = "";
    }

    std::string msg_text;


    const int StagePercentPoint[(int)PrintingStageFinished + 1] = {
        20,     // PrintingStageCreate
        30,     // PrintingStageUpload
        70,     // PrintingStageWaiting
        75,     // PrintingStageRecord
        97,     // PrintingStageSending
        100,    // PrintingStageFinished
        100     // PrintingStageFinished
    };

    bool is_try_lan_mode = false;
    bool is_try_lan_mode_failed = false;
    std::string last_error_info; // the plug-in's own words for its last error, for BambuSendDiagnosis

    auto update_fn = [this, &ctl,
        &is_try_lan_mode,
        &is_try_lan_mode_failed,
        &msg, 
        &error_str, 
        &curr_percent, 
        &last_error_info,
        StagePercentPoint
    ](int stage, int code, std::string info) {

                        if (stage == BBL::SendingPrintJobStage::PrintingStageCreate && !is_try_lan_mode_failed) {
                            if (this->connection_type == "lan") {
                                msg = _u8L("Sending print job over LAN");
                            } else {
                                msg = _u8L("Sending print job through cloud service");
                            }
                        }
                        else if (stage == BBL::SendingPrintJobStage::PrintingStageUpload && !is_try_lan_mode_failed) {
                            if (code >= 0 && code <= 100 && !info.empty()) {
                                if (this->connection_type == "lan") {
                                    msg = _u8L("Sending print job over LAN");
                                } else {
                                    msg = _u8L("Sending print job through cloud service");
                                }
                                msg += format("(%s)", info);
                            }
                        }
                        else if (stage == BBL::SendingPrintJobStage::PrintingStageWaiting) {
                            if (this->connection_type == "lan") {
                                msg = _u8L("Sending print job over LAN");
                            } else {
                                msg = _u8L("Sending print job through cloud service");
                            }
                        }
                        else  if (stage == BBL::SendingPrintJobStage::PrintingStageRecord && !is_try_lan_mode) {
                            msg = _u8L("Sending print configuration");
                        }
                        else if (stage == BBL::SendingPrintJobStage::PrintingStageSending && !is_try_lan_mode) {
                            if (this->connection_type == "lan") {
                                msg = _u8L("Sending print job over LAN");
                            } else {
                                msg = _u8L("Sending print job through cloud service");
                            }
                        }
                        else if (stage == BBL::SendingPrintJobStage::PrintingStageFinished) {
                            msg = format(_u8L("Successfully sent. Will automatically jump to the device page in %ss"), info);
                            if (m_print_job_completed_id == wxGetApp().plater()->get_send_calibration_finished_event()) {
                                msg = format(_u8L("Successfully sent. Will automatically jump to the next page in %ss"), info);
                            }
                            ctl.clear_percent();
                        } else {
                            if (this->connection_type == "lan") {
                                msg = _u8L("Sending print job over LAN");
                            } else {
                                msg = _u8L("Sending print job through cloud service");
                            }
                        }

                        // update current percnet
                        if (stage >= 0 && stage <= (int) PrintingStageFinished) {
                            curr_percent = StagePercentPoint[stage];
                            if ((stage == BBL::SendingPrintJobStage::PrintingStageUpload
                                || stage == BBL::SendingPrintJobStage::PrintingStageRecord)
                                && (code > 0 && code <= 100)) {
                                curr_percent = (StagePercentPoint[stage + 1] - StagePercentPoint[stage]) * code / 100 + StagePercentPoint[stage];
                            }
                        }

                        //get errors 
                        if (code > 100 || code < 0 || stage == BBL::SendingPrintJobStage::PrintingStageERROR) {
                            if (!info.empty())
                                last_error_info = info;
                            if (bambu_upload_error_is_storage(info)) {
                                // "STOR rejected: 553 Could not create file": no USB drive / card, or it is full.
                                // The raw error stays in the panel's details.
                                m_plater->update_print_error_info(code, bambu_storage_unavailable_message(), info);
                            } else if (code == BAMBU_NETWORK_ERR_PRINT_WR_FILE_OVER_SIZE || code == BAMBU_NETWORK_ERR_PRINT_SP_FILE_OVER_SIZE) {
                                m_plater->update_print_error_info(code, _u8L(desc_file_too_large), info);
                            }else if (code == BAMBU_NETWORK_ERR_PRINT_WR_FILE_NOT_EXIST || code == BAMBU_NETWORK_ERR_PRINT_SP_FILE_NOT_EXIST){
                                m_plater->update_print_error_info(code, _u8L(desc_fail_not_exist), info);
                            }else if (code == BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED || code == BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED) {
                                m_plater->update_print_error_info(code, _u8L(desc_upload_ftp_failed), info);
                            }else {
                                m_plater->update_print_error_info(code, _u8L(desc_network_error), info);
                            }
                        }
                        else {
                             ctl.update_status(curr_percent, msg);
                        }
                    };

    auto cancel_fn = [&ctl]() {
            return ctl.was_canceled();
        };

    
    DeviceManager* dev = wxGetApp().getDeviceManager();
    // Ultra: watch the printer this job is addressed to, not whatever the device manager
    // happens to have selected. The two are meant to agree and now do, but the job knows its
    // own target and nothing downstream should depend on that invariant holding - otherwise a
    // send gets "confirmed" against a machine that was never sent anything.
    MachineObject* obj = dev->get_my_machine(m_dev_id);
    if (!obj) obj = dev->get_selected_machine();
    // The plug-in publishes project_file itself, under a sequence id it never hands back. Tell the
    // printer's object one is on its way, so a refusal of this job is still recognised as ours
    // while refusals of anybody else's commands are not.
    if (obj) obj->note_agent_command_sent("project_file");

    // A secured printer (Developer Mode off) rejects the unsigned project_file command, and
    // EdgeSlicer never signs. Say so now instead of uploading the file and waiting for the refusal.
    if (obj && obj->is_secured_mode()) {
        const std::string secured_text = bambu_secured_mode_message();
        BOOST_LOG_TRIVIAL(error) << "print_job: " << m_dev_id << " is in secured mode (Developer Mode off), not sending the print";
        ctl.show_error_info(secured_text, 0, "", "");
        return;
    }

    auto wait_fn = [this, curr_percent, &obj](int state, std::string job_info) {
            BOOST_LOG_TRIVIAL(info) << "print_job: get_job_info = " << job_info;

            if (!obj) {
                BOOST_LOG_TRIVIAL(info) << "print_job: no machine object for " << m_dev_id;
                return true;
            }

            if (!obj->is_support_wait_sending_finish) {
                return true;
            }

            std::string curr_job_id;
            json job_info_j;
            try {
                std::ignore = job_info_j.parse(job_info);
                if (job_info_j.contains("job_id")) {
                    curr_job_id = job_info_j["job_id"].get<std::string>();
                }
                BOOST_LOG_TRIVIAL(trace) << "print_job: curr_obj_id=" << curr_job_id;

            } catch(...) {
                ;
            }

            if (obj) {
                int time_out = 0;
                while (time_out < PRINT_JOB_SENDING_TIMEOUT) {
                    BOOST_LOG_TRIVIAL(trace) << "print_job: obj job_id = " << obj->job_id_;
                    if (!obj->job_id_.empty() && obj->job_id_.compare(curr_job_id) == 0) {
                        BOOST_LOG_TRIVIAL(info) << "print_job: got job_id = " << obj->job_id_ << ", time_out=" << time_out;
                        return true;
                    }
                    if (obj->is_in_printing_status(obj->print_status)) {
                        BOOST_LOG_TRIVIAL(info) << "print_job: printer has enter printing status, s = " << obj->print_status;
                        return true;
                    }
                    time_out++;
                    boost::this_thread::sleep_for(boost::chrono::milliseconds(1000));
                }
                //this->update_status(curr_percent, _L("Print task sending times out."));
                //m_plater->update_print_error_info(BAMBU_NETWORK_ERR_TIMEOUT, wait_sending_finish.ToStdString(), desc_wait_sending_finish.ToStdString());
                BOOST_LOG_TRIVIAL(info) << "print_job: timeout, cancel the job" << obj->job_id_;
                /* handle tiemout */
                //obj->command_task_cancel(curr_job_id);
                //return false;
                return true;
            }
            BOOST_LOG_TRIVIAL(info) << "print_job: obj is null";
            return true;
    };

    // Ultra: start_local_print() is the only send path with no wait callback, so the plugin
    // reports success the moment it has handed the "project_file" command to its MQTT session
    // - even when that session belongs to another printer or has just died, in which case the
    // QoS 0 publish is dropped on the floor. The 3mf then sits on the printer's storage, the
    // printer never starts, and the slicer still says "Successfully sent" (see the H2C:
    // "print_job: send ok" followed 40 ms later by send_message_to_printer ret=-1 for the same
    // dev_id). Watch the printer's own report and only call the LAN send finished once it has
    // actually taken the job.
    // Only a printer that was reporting to us before the send can be judged this way: if we
    // never had live status from it, "no job seen" says nothing, so keep the old result.
    // A "mqtt message verify failed" answer to the print command (MachineObject counts them) is the
    // printer refusing it outright - no point waiting out the timeout for a job that will not start.
    auto lan_started_fn = [this, &ctl, &obj](const std::string& job_id_before, bool was_printing_before,
                                             bool was_reporting_before, int refusals_before) {
            if (!obj || !was_reporting_before) return true;
            for (int waited = 0; waited < PRINT_JOB_SENDING_TIMEOUT; waited++) {
                if (ctl.was_canceled()) return true;
                if (obj->project_file_refusals.load() != refusals_before) {
                    BOOST_LOG_TRIVIAL(error) << "print_job: " << m_dev_id << " refused the print command (verify failed)";
                    return false;
                }
                if (!obj->job_id_.empty() && obj->job_id_ != job_id_before) {
                    BOOST_LOG_TRIVIAL(info) << "print_job: lan send confirmed, job_id = " << obj->job_id_;
                    return true;
                }
                if (!was_printing_before && obj->is_in_printing_status(obj->print_status)) {
                    BOOST_LOG_TRIVIAL(info) << "print_job: lan send confirmed, print_status = " << obj->print_status;
                    return true;
                }
                boost::this_thread::sleep_for(boost::chrono::milliseconds(1000));
            }
            BOOST_LOG_TRIVIAL(error) << "print_job: lan send not confirmed by " << m_dev_id
                                     << ", print_status = " << obj->print_status
                                     << ", job_id = " << obj->job_id_;
            return false;
    };


    // Ultra: what to tell the user when a send fails for a reason the plug-in's code alone does not
    // explain (BambuSendDiagnosis). EdgeSlicer's plug-in (UltraNet) prints over LAN only: its
    // start_print always fails with -3120, so a cloud "fallback" with it can only hide the real cause.
    const bool       ultranet = wxGetApp().is_ultranet_plugin_installed();
    BambuSendFailure diag;
    diag.cloud_supported      = bambu_cloud_print_supported(ultranet);
    diag.ultranet_log         = ultranet;
    diag.log_dir              = bambu_log_dir_for_display();
    diag.log_prefix           = "print_job:";
    bool             use_diag = false;
    const int        refusals_before = obj ? obj->project_file_refusals.load() : 0;
    auto             printer_refused = [&obj, refusals_before]() { return obj && obj->project_file_refusals.load() != refusals_before; };

    if (params.connection_type != "lan") {
        const BambuLanSkip lan_skip = bambu_lan_skip_reason(!params.dev_ip.empty(), this->cloud_print_only,
                                                            this->has_sdcard || this->could_emmc_print,
                                                            !params.password.empty());
        params.comments = bambu_lan_skip_tag(lan_skip);


        //use ftp only
        if (m_print_type == "from_sdcard_view") {
            BOOST_LOG_TRIVIAL(info) << "print_job: try to send with cloud, model is sdcard view";
            ctl.update_status(curr_percent, _u8L("Sending print job through cloud service"));
            EDGE_LIFECYCLE_ONLY(mark_lifecycle_started();)
            result = m_agent->start_sdcard_print(params, update_fn, cancel_fn);
        }
        else if (!wxGetApp().app_config->get("lan_mode_only").empty() && wxGetApp().app_config->get("lan_mode_only") == "1") {
            diag.cloud_bound = false;
            if (params.password.empty() || params.dev_ip.empty()) {
                result = BAMBU_NETWORK_ERR_FTP_UPLOAD_FAILED;
                diag.lan_skip     = bambu_lan_skip_reason(!params.dev_ip.empty(), false, true, !params.password.empty());
                diag.skipped_code = result;
                use_diag          = true;
                BOOST_LOG_TRIVIAL(info) << "print_job: skipped LAN: " << bambu_lan_skip_tag(diag.lan_skip) << " (lan_mode_only, no cloud)";
            }
            else {
                BOOST_LOG_TRIVIAL(info) << "print_job: use ftp send print only";
                ctl.update_status(curr_percent, _u8L("Sending print job over LAN"));
                is_try_lan_mode = true;
                EDGE_LIFECYCLE_ONLY(mark_lifecycle_started();)
                result = m_agent->start_local_print_with_record(params, update_fn, cancel_fn, wait_fn);
                if (result < 0) {
                    // try to send with cloud
                    BOOST_LOG_TRIVIAL(warning) << "print_job: use ftp send print failed";
                    diag.lan_code        = result;
                    diag.lan_detail      = last_error_info;
                    diag.printer_refused = printer_refused();
                    use_diag             = true;
                }
            }
        }
        else {
            if (lan_skip == BambuLanSkip::None) {
                // try to send local with record
                BOOST_LOG_TRIVIAL(info) << "print_job: try to start local print with record";
                ctl.update_status(curr_percent, _u8L("Sending print job over LAN"));
                EDGE_LIFECYCLE_ONLY(mark_lifecycle_started();)
                result = m_agent->start_local_print_with_record(params, update_fn, cancel_fn, wait_fn);
                if (result == 0) {
                    params.comments = "";
                }
                else if (result == BAMBU_NETWORK_ERR_PRINT_WR_UPLOAD_FTP_FAILED) {
                    params.comments = "upload_failed";
                }
                else {
                    params.comments = (boost::format("failed(%1%)") % result).str();
                }
                if (result < 0) {
                    is_try_lan_mode_failed = true;
                    // Keep the LAN attempt's own error: the cloud's answer would replace it.
                    diag.lan_code        = result;
                    diag.lan_detail      = last_error_info;
                    diag.printer_refused = printer_refused();
                    if (diag.cloud_supported) {
                        // try to send with cloud
                        BOOST_LOG_TRIVIAL(warning) << "print_job: LAN failed (" << result << "), try to send with cloud";
                        ctl.update_status(curr_percent, _u8L("Sending print job through cloud service"));
                        result            = m_agent->start_print(params, update_fn, cancel_fn, wait_fn);
                        diag.cloud_tried  = true;
                        diag.cloud_code   = result;
                        // -3120 is what a plug-in without cloud printing answers: the LAN error is the one that matters.
                        use_diag          = result == BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
                    } else {
                        BOOST_LOG_TRIVIAL(warning) << "print_job: LAN failed (" << result
                                                   << "), no cloud fallback: the network plug-in has no cloud printing";
                        use_diag = result != BAMBU_NETWORK_ERR_CANCELED;
                    }
                }
            }
            else if (diag.cloud_supported) {
                BOOST_LOG_TRIVIAL(info) << "print_job: skipped LAN: " << params.comments << ", send with cloud";
                ctl.update_status(curr_percent, _u8L("Sending print job through cloud service"));
                EDGE_LIFECYCLE_ONLY(mark_lifecycle_started();)
                result            = m_agent->start_print(params, update_fn, cancel_fn, wait_fn);
                diag.lan_skip     = lan_skip;
                diag.cloud_tried  = true;
                diag.cloud_code   = result;
                use_diag          = result == BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
            }
            else {
                // The cloud route can only fail with this plug-in: say why the LAN route did not run.
                BOOST_LOG_TRIVIAL(info) << "print_job: skipped LAN: " << params.comments
                                        << ", no cloud fallback: the network plug-in has no cloud printing";
                result        = BAMBU_NETWORK_ERR_PRINT_SP_POST_TASK_FAILED;
                diag.lan_skip = lan_skip;
                use_diag      = true;
            }
        } 
    } else {
        diag.cloud_bound = false;
        // Bambu Studio: a card, or a printer that prints from its internal storage.
        if (this->has_sdcard || (this->could_emmc_print && m_print_type != "from_sdcard_view")) {
            BOOST_LOG_TRIVIAL(info) << "print_job: LAN printer, send over LAN"
                                    << (this->has_sdcard ? "" : " (no usable card: the printer prints from internal storage)");
            ctl.update_status(curr_percent, _u8L("Sending print job over LAN"));
            const std::string job_id_before       = obj ? obj->job_id_ : std::string();
            const bool        was_printing_before = obj && obj->is_in_printing_status(obj->print_status);
            const bool        was_reporting       = obj && obj->is_connected();
            EDGE_LIFECYCLE_ONLY(mark_lifecycle_started();)
            if (m_print_type == "from_sdcard_view") {
                // Ultra: "Print" on a file in the Device tab's storage. The file is already on the
                // printer, so this is start_sdcard_print in LAN mode too, as in Bambu Studio;
                // start_local_print would upload whatever the plater last sliced (params.filename).
                BOOST_LOG_TRIVIAL(info) << "print_job: LAN print of a file on the printer's storage";
                result = m_agent->start_sdcard_print(params, update_fn, cancel_fn);
            } else {
                result = m_agent->start_local_print(params, update_fn, cancel_fn);
            }
            if (result == 0 && !ctl.was_canceled()
                && !lan_started_fn(job_id_before, was_printing_before, was_reporting, refusals_before))
                result = BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED;
            if (result < 0 && result != BAMBU_NETWORK_ERR_CANCELED) {
                diag.lan_code        = result;
                diag.lan_detail      = last_error_info;
                diag.printer_refused = printer_refused();
                use_diag             = true;
            }
        } else {
            BOOST_LOG_TRIVIAL(info) << "print_job: LAN printer, storage not usable, state " << this->sdcard_state;
            // Say which: a missing card, one the printer flags as abnormal (Orca #10981), or a read-only one.
            switch (bambu_storage_issue(this->sdcard_state, false)) {
            case BambuStorageIssue::Abnormal:
                ctl.update_status(curr_percent, _u8L("The storage in the printer is abnormal. Replace it with a normal storage, or turn on Preferences > Bambu Network > Allow Abnormal Storage, before sending the print job."));
                break;
            case BambuStorageIssue::ReadOnly:
                ctl.update_status(curr_percent, _u8L("The storage in the printer is read-only. Please replace it with a normal storage before sending the print job to the printer."));
                break;
            default:
                ctl.update_status(curr_percent, _u8L("An SD card needs to be inserted before printing via LAN."));
                break;
            }
            return;
        }
    }

    if (result < 0) {
        curr_percent = -1;

        if (use_diag && result != BAMBU_NETWORK_ERR_CANCELED && !ctl.was_canceled()) {
            // The cause in plain words on the status line, what to do and where the logs are in the
            // error panel (its "code" row keeps the number support knows the failure by).
            const BambuSendFailureText text = bambu_send_failure_text(diag);
            std::string                extra = text.where;
            if (!diag.lan_detail.empty() && text.detail.find(diag.lan_detail) == std::string::npos)
                extra += "\n" + diag.lan_detail;
            msg_text = text.headline;
            m_plater->update_print_error_info(text.code, text.detail, extra);
            BOOST_LOG_TRIVIAL(error) << "print_job: " << text.full();
        } else if (result == BAMBU_NETWORK_ERR_PRINT_WR_FILE_NOT_EXIST || result == BAMBU_NETWORK_ERR_PRINT_SP_FILE_NOT_EXIST) {
            msg_text = _u8L(file_is_not_exists_str);
        } else if (result == BAMBU_NETWORK_ERR_PRINT_SP_FILE_OVER_SIZE || result == BAMBU_NETWORK_ERR_PRINT_WR_FILE_OVER_SIZE) {
            msg_text = _u8L(file_over_size_str);
        } else if (result == BAMBU_NETWORK_ERR_PRINT_WR_CHECK_MD5_FAILED || result == BAMBU_NETWORK_ERR_PRINT_SP_CHECK_MD5_FAILED) {
            msg_text = _u8L(failed_in_cloud_service_str);
        } else if (result == BAMBU_NETWORK_ERR_PRINT_WR_GET_NOTIFICATION_TIMEOUT || result == BAMBU_NETWORK_ERR_PRINT_SP_GET_NOTIFICATION_TIMEOUT) {
            msg_text = _u8L(timeout_to_upload_str);
        } else if (result == BAMBU_NETWORK_ERR_PRINT_LP_UPLOAD_FTP_FAILED || result == BAMBU_NETWORK_ERR_PRINT_SG_UPLOAD_FTP_FAILED) {
            msg_text = _u8L(upload_ftp_failed_str);
        } else if (result == BAMBU_NETWORK_ERR_PRINT_LP_PUBLISH_MSG_FAILED) {
            msg_text = _u8L(lan_not_started_str);
        } else if (result == BAMBU_NETWORK_ERR_CANCELED) {
            msg_text = _u8L(print_canceled_str);
            ctl.update_status(0, msg_text);
        } else {
            msg_text = _u8L(send_print_failed_str);
        }

        if (result != BAMBU_NETWORK_ERR_CANCELED) {
            ctl.show_error_info(msg_text, 0, "", "");
        }
        
        BOOST_LOG_TRIVIAL(error) << "print_job: failed, result = " << result;
    } else {
        // wait for printer mqtt ready the same job id

        // Ultra: keep a copy of the gcode 3mf that went to the printer (Preferences > Ultra >
        // G-Code Archive). Archiving never fails a send: GcodeArchive swallows its own errors.
        if (GcodeArchive::enabled()) {
            GcodeArchive::Meta am = GcodeArchive::meta_for_plate(job_data.plate_idx, "print");
            am.printer_id   = m_dev_id;
            am.printer_kind = "bambu";
            am.printer_name = GcodeArchive::bambu_printer_name(m_dev_id);
            am.file_name    = params.project_name + ".gcode.3mf";
            GcodeArchive::archive(params.filename, am);
        }

        // Skip objects from the phone: the skip index the hub answers from, kept for every Bambu send
        // whatever the archive setting. It copies the file and reads it on a thread of its own, so it
        // neither holds up nor fails the send.
        if (!params.filename.empty())
            SkipObjects::Bambu::record_send(m_dev_id, params.filename, params.project_name + ".gcode.3mf", params.plate_index);

        // Plate print history: this plate went to the printer and was told to start. The plate is the
        // one the job printed (params.plate_index, 1-based): for "print all" that is the current
        // plate, the only one the printer starts. A calibration or an SD card print has no plate here.
        if (m_print_type == "from_normal" && !m_is_calibration_task) {
            PlateHistoryRecorder::Send h;
            h.plates = { params.plate_index - 1 };
            PlateHistoryRecorder::bambu_identity(m_dev_id, h.printer_name, h.printer_model);
            h.connection = connection_type == "lan" ? "bambu_lan" : "bambu_cloud";
            h.file_name  = params.project_name;
            h.action     = PlateHistory::Action::SentAndStarted;
            PlateHistoryRecorder::record(h);
        }

        BOOST_LOG_TRIVIAL(error) << "print_job: send ok.";
        wxCommandEvent* evt = new wxCommandEvent(m_print_job_completed_id);
        if (!m_completed_evt_data.empty())
            evt->SetString(m_completed_evt_data);
        else
            evt->SetString(m_dev_id);
        if (m_print_job_completed_id == wxGetApp().plater()->get_send_calibration_finished_event()) {
            int sel = wxGetApp().mainframe->get_calibration_curr_tab();
            if (sel >= 0) {
                evt->SetInt(sel);
            }
        }
        wxQueueEvent(m_plater, evt);
        m_job_finished = true;
        EDGE_LIFECYCLE_ONLY(m_lifecycle_success = true;)
    }
}

void PrintJob::finalize(bool canceled, std::exception_ptr &eptr) {
    try {
        if (eptr)
            std::rethrow_exception(eptr);
        eptr = nullptr;
    } catch (...) {
        eptr = std::current_exception();
    }

    EDGE_LIFECYCLE_ONLY(
    if (m_lifecycle_started && !m_lifecycle_finished) {
        EDGE_LIFECYCLE_FIRE(LifecycleEvent::PrintJobFinished,
            ctx.name      = m_project_name;
            ctx.device_id = m_dev_id;
            ctx.source    = "print_job";
            ctx.code      = canceled ? LifecycleEvtCode::Warn : (eptr || !m_lifecycle_success ? LifecycleEvtCode::Error : LifecycleEvtCode::Ok);
            ctx.msg       = canceled ? "cancelled" : (eptr ? "exception" : (m_lifecycle_success ? "" : "failed")););
        m_lifecycle_finished = true;
    })

    if (canceled || eptr)
        return;
}

void PrintJob::set_project_name(std::string name)
{
    m_project_name = name;
}

void PrintJob::set_dst_name(std::string path)
{
    m_dst_path = path;
}


void PrintJob::on_check_ip_address_fail(std::function<void()> func)
{
    m_enter_ip_address_fun_fail = func;
}

void PrintJob::on_check_ip_address_success(std::function<void()> func)
{
    m_enter_ip_address_fun_success = func;
}

// void PrintJob::connect_to_local_mqtt()
// {
//     this->update_status(0, wxEmptyString);
// }

void PrintJob::set_calibration_task(bool is_calibration)
{
    m_is_calibration_task = is_calibration;
}

}} // namespace Slic3r::GUI
