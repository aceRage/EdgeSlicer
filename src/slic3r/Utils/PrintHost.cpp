#include "PrintHost.hpp"
#include "libslic3r/AgentTestMode.hpp"

#include <atomic>
#include <climits>
#include <cstdint>
#include <vector>
#include <thread>
#include <exception>
#include <boost/algorithm/string.hpp>
#include <boost/optional.hpp>
#include <boost/log/trivial.hpp>
#include <boost/filesystem.hpp>

#include <wx/string.h>
#include <wx/app.h>
#include <wx/arrstr.h>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Channel.hpp"
#include "libslic3r/LifecycleFire.hpp"
#include "MoonRaker.hpp"
#include "OctoPrint.hpp"
#include "Duet.hpp"
#include "FlashAir.hpp"
#include "AstroBox.hpp"
#include "Repetier.hpp"
#include "MKS.hpp"
#include "ESP3D.hpp"
#include "CrealityPrint.hpp"
#include "../GUI/PrintHostDialogs.hpp"
#include "../GUI/MainFrame.hpp"
#include "../GUI/GcodeArchive.hpp"
#include "../GUI/PlatePrintHistoryRecorder.hpp"
#include "../GUI/SnapmakerLan.hpp" // Ultra: END_UNLOAD_FILAMENT, built in one place for every send path
#include "Obico.hpp"
#include "PrintHostDeviceStatus.hpp"
#include "PrinterStorage.hpp"
#include "Flashforge.hpp"
#include "SimplyPrint.hpp"
#include "ElegooLink.hpp"

namespace fs = boost::filesystem;
using boost::optional;
using Slic3r::GUI::PrintHostQueueDialog;

namespace Slic3r {


std::string print_host_address(const std::string& ip, int port)
{
    return ip + (port == -1 ? "" : ":" + std::to_string(port));
}

PrintHost::~PrintHost() {}

void PrintHost::set_tls_config(const DynamicPrintConfig *config)
{
    m_tls_cafile        = config != nullptr && config->has("printhost_cafile") ? config->opt_string("printhost_cafile") : std::string();
    m_tls_ignore_revoke = config != nullptr && config->has("printhost_ssl_ignore_revoke") && config->opt_bool("printhost_ssl_ignore_revoke");
}

Http &PrintHost::apply_tls(Http &http) const
{
    http.tls_policy(tls_policy_without_ca());
    if (!m_tls_cafile.empty())
        http.ca_file(m_tls_cafile); // verifies this host against the CA file, see Http::tls_verify_for
    http.ssl_revoke_best_effort(m_tls_ignore_revoke);
    return http;
}

static PrintHost* make_print_host(DynamicPrintConfig *config, bool change_engine)
{
    PrinterTechnology tech = ptFFF;

    {
        const auto opt = config->option<ConfigOptionEnum<PrinterTechnology>>("printer_technology");
        if (opt != nullptr) {
            tech = opt->value;
        }
    }

    if (tech == ptFFF) {
        const auto opt = config->option<ConfigOptionEnum<PrintHostType>>("host_type");
        const auto host_type = opt != nullptr ? opt->value : htMoonRaker_mqtt;

        switch (host_type) {
            case htMoonRaker_mqtt: return new Moonraker_Mqtt(config, change_engine);
            case htMoonRaker: return new Moonraker(config);
            case htOctoPrint: return new OctoPrint(config);
            case htDuet:      return new Duet(config);
            case htFlashAir:  return new FlashAir(config);
            case htAstroBox:  return new AstroBox(config);
            case htRepetier:  return new Repetier(config);
            case htPrusaLink: return new PrusaLink(config);
            case htPrusaConnect: return new PrusaConnect(config);
            case htMKS:       return new MKS(config);
            case htESP3D:       return new ESP3D(config);
            case htCrealityPrint:    return new CrealityPrint(config);
            case htObico:     return new Obico(config);
            case htFlashforge: return new Flashforge(config);
            case htSimplyPrint: return new SimplyPrint(config);
            case htElegooLink: return new ElegooLink(config);
            default:          return nullptr;
        }
    } else {
        return new SL1Host(config);
    }
}

PrintHost* PrintHost::get_print_host(DynamicPrintConfig *config, bool change_engine)
{
    PrintHost *host = make_print_host(config, change_engine);
    if (host != nullptr)
        host->set_tls_config(config);
    return host;
}

namespace {

// Integers and numeric strings that fit in int. Out-of-range values (e.g. 2^32, which
// get<int>() / static_cast<int>(stol) would truncate to 0 / "success") return false.
// Booleans and floats are not accepted; see get_err_code_from_body.
bool try_parse_json_err_int(const nlohmann::json &value, int &out)
{
    try {
        // is_number_integer() is also true for unsigned; check unsigned first.
        if (value.is_number_unsigned()) {
            const auto u = value.get<std::uint64_t>();
            if (u > static_cast<std::uint64_t>(INT_MAX))
                return false;
            out = static_cast<int>(u);
            return true;
        }
        if (value.is_number_integer()) {
            const auto n = value.get<std::int64_t>();
            if (n < static_cast<std::int64_t>(INT_MIN) || n > static_cast<std::int64_t>(INT_MAX))
                return false;
            out = static_cast<int>(n);
            return true;
        }

        if (value.is_string()) {
            std::string text = value.get<std::string>();
            boost::trim(text);
            if (text.empty())
                return false;

            size_t          pos    = 0;
            const long long parsed = std::stoll(text, &pos, 10);
            if (pos != text.size())
                return false;
            if (parsed < INT_MIN || parsed > INT_MAX)
                return false;
            out = static_cast<int>(parsed);
            return true;
        }
    } catch (...) {}

    return false;
}

wxString wxstring_from_exception(const std::exception &e)
{
    // FromUTF8 is empty on invalid UTF-8. The libc fallback is platform-dependent
    // (MSVC ANSI system_error) and is not unit-tested; Windows smoke must cover it.
    wxString msg = wxString::FromUTF8(e.what());
    if (msg.empty())
        msg = wxString(e.what(), wxConvLibc);
    if (msg.empty())
        msg = _L("Unknown error");
    return msg;
}

} // namespace

int PrintHost::get_err_code_from_body(const std::string &body)
{
    const auto parsed = nlohmann::json::parse(body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object())
        return -1;

    if (!parsed.contains("err"))
        return 0;

    int err_code = 0;
    if (!try_parse_json_err_int(parsed["err"], err_code))
        return -1;

    // err_code == -1 is also a real host value; it cannot be told from a parse failure.
    return err_code;
}

namespace {

// Moonraker (Klipper's API server) reports a raised exception as { "error": { "code", "message", "traceback" } }
// under every host type that connects to it, often with the cause only in the traceback. Returns the reason to show,
// or empty for any other body.
std::string moonraker_error_reason(const std::string &body)
{
    const auto root = nlohmann::json::parse(body, nullptr, false);
    const auto err  = root.find("error");
    if (err == root.end())
        return {};
    const auto message   = err->find("message");
    const auto traceback = err->find("traceback");
    if (message == err->end() || traceback == err->end() || !message->is_string() || !traceback->is_string())
        return {};

    const auto &msg = message->get_ref<const std::string &>();
    const auto &tb  = traceback->get_ref<const std::string &>();
    if (msg.empty())
        return {};
    const auto end = tb.find_last_not_of(" \t\r\n");
    if (end == std::string::npos)
        return msg;

    // Chained exceptions each start a new traceback; the one that failed the request is the last.
    const auto header = tb.rfind("Traceback (most recent call last):", end);

    // Tornado renders a raised HTTPError as "HTTP <code>: <reason>[ (<detail>)]", and the detail may span lines.
    const auto code = err->find("code");
    if (code != err->end() && code->is_number_integer()) {
        const std::string marker = "HTTP " + std::to_string(code->get<int>()) + ": ";
        const auto        pos    = tb.rfind(marker, end);
        if (pos != std::string::npos && (header == std::string::npos || pos > header) && pos + marker.size() <= end) {
            const std::string reason = tb.substr(pos + marker.size(), end + 1 - pos - marker.size());
            // An HTTPError whose detail equals its reason, like HTTPError(401, "Unauthorized"), renders the phrase twice.
            return reason == msg + " (" + msg + ")" ? msg : reason;
        }
    }

    // Any other exception's type and message are everything from the first unindented line after its frames.
    auto begin = (header == std::string::npos) ? std::string::npos : tb.find('\n', header);
    while (begin != std::string::npos && begin < end) {
        ++begin;
        if (tb[begin] != ' ' && tb[begin] != '\r' && tb[begin] != '\n')
            break;
        begin = tb.find('\n', begin);
    }
    if (begin == std::string::npos || begin > end) {
        const auto nl = tb.rfind('\n', end);
        begin         = (nl == std::string::npos) ? 0 : nl + 1;
    }
    return msg + " (" + tb.substr(begin, end + 1 - begin) + ")";
}

} // namespace

wxString PrintHost::format_error(const std::string &body, const std::string &error, unsigned status) const
{
    if (status != 0) {
        const std::string reason = moonraker_error_reason(body);
        auto wxbody = wxString::FromUTF8(reason.empty() ? body : reason);
        return wxString::Format("HTTP %u: %s", status, wxbody);
    } else {
        if (error.find("curl:Timeout was reached") != std::string::npos) {
            return _L("Connection timed out. Please check if the printer and computer network are functioning properly, and confirm that they are on the same network.");
        }else if(error.find("curl:Couldn't resolve host name")!= std::string::npos){
            return _L("The Hostname/IP/URL could not be parsed, please check it and try again.");
        } else if (error.find("Connection was reset") != std::string::npos){
            return _L("File/data transfer interrupted. Please check the printer and network, then try it again.");
        }
        else {
            return wxString::FromUTF8(error.data());
        }
    }
}


struct PrintHostJobQueue::priv
{
    // XXX: comment on how bg thread works

    PrintHostJobQueue *q;

    Channel<PrintHostJob> channel_jobs;
    Channel<size_t> channel_cancels;
    size_t job_id = 0;
    int prev_progress = -1;
    fs::path source_to_remove;

    std::thread bg_thread;
    bool bg_exit = false;
    // Set when error_fn runs for this job, so a later throw does not emit a second dialog.
    std::atomic<bool> error_emitted { false };

    PrintHostQueueDialog *queue_dialog;

    priv(PrintHostJobQueue *q) : q(q) {}

    void emit_progress(int progress);
    void emit_error(wxString error);
    void emit_cancel(size_t id);
    void emit_info(wxString tag, wxString status);
    void start_bg_thread();
    void stop_bg_thread();
    void bg_thread_main();
    void progress_fn(Http::Progress progress, bool &cancel);
    void error_fn(wxString error);
    void info_fn(wxString tag, wxString status);
    void remove_source(const fs::path &path);
    void remove_source();
    void perform_job(PrintHostJob the_job);
};

PrintHostJobQueue::PrintHostJobQueue(PrintHostQueueDialog *queue_dialog)
    : p(new priv(this))
{
    p->queue_dialog = queue_dialog;
}

PrintHostJobQueue::~PrintHostJobQueue()
{
    if (p) { p->stop_bg_thread(); }
}

void PrintHostJobQueue::priv::emit_progress(int progress)
{
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_PROGRESS, queue_dialog->GetId(), job_id, progress);
    wxQueueEvent(queue_dialog, evt);
}

void PrintHostJobQueue::priv::emit_error(wxString error)
{
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_ERROR, queue_dialog->GetId(), job_id, std::move(error));
    wxQueueEvent(queue_dialog, evt);
}

void PrintHostJobQueue::priv::emit_info(wxString tag, wxString status)
{
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_INFO, queue_dialog->GetId(), job_id, std::move(tag), std::move(status));
    wxQueueEvent(queue_dialog, evt);
}

void PrintHostJobQueue::priv::emit_cancel(size_t id)
{
    auto evt = new PrintHostQueueDialog::Event(GUI::EVT_PRINTHOST_CANCEL, queue_dialog->GetId(), id);
    wxQueueEvent(queue_dialog, evt);
}

void PrintHostJobQueue::priv::start_bg_thread()
{
    if (bg_thread.joinable()) { return; }

    std::shared_ptr<priv> p2 = q->p;
    bg_thread = std::thread([p2]() {
        p2->bg_thread_main();
    });
}

void PrintHostJobQueue::priv::stop_bg_thread()
{
    if (bg_thread.joinable()) {
        bg_exit = true;
        channel_jobs.push(PrintHostJob()); // Push an empty job to wake up bg_thread in case it's sleeping
        bg_thread.detach();                // Let the background thread go, it should exit on its own
    }
}

void PrintHostJobQueue::priv::bg_thread_main()
{
    // bg thread entry point

    // Pick up jobs from the job channel:
    while (! bg_exit) {
        auto job = channel_jobs.pop();   // Sleeps in a cond var if there are no jobs
        if (job.empty()) {
            // This happens when the thread is being stopped
            break;
        }

        source_to_remove = job.upload_data.source_path;

        BOOST_LOG_TRIVIAL(debug) << boost::format("PrintHostJobQueue/bg_thread: Received job: [%1%]: `%2%` -> `%3%`, cancelled: %4%")
            % job_id
            % job.upload_data.upload_path
            % Http::url_without_userinfo(job.printhost->get_host())
            % job.cancelled;

        // One throwing job must not kill the worker: later sends would sit in the queue forever,
        // and remove_source() for this job would be skipped. (Orca #15947 / decision D7.)
        error_emitted.store(false);
        try {
            if (! job.cancelled) {
                perform_job(std::move(job));
            }
        } catch (const std::exception &e) {
            if (!error_emitted.load())
                emit_error(wxstring_from_exception(e));
        } catch (...) {
            if (!error_emitted.load())
                emit_error(_L("Unknown error"));
        }

        remove_source();
        job_id++;
    }

    // Cleanup leftover files, if any
    remove_source();
    auto jobs = channel_jobs.lock_rw();
    for (const PrintHostJob &job : *jobs) {
        remove_source(job.upload_data.source_path);
    }
}

void PrintHostJobQueue::priv::progress_fn(Http::Progress progress, bool &cancel)
{
    if (cancel) {
        // When cancel is true from the start, Http indicates request has been cancelled
        emit_cancel(job_id);
        return;
    }

    if (bg_exit) {
        cancel = true;
        return;
    }

    if (channel_cancels.size_hint() > 0) {
        // Lock both queues
        auto cancels = channel_cancels.lock_rw();
        auto jobs = channel_jobs.lock_rw();

        for (size_t cancel_id : *cancels) {
            if (cancel_id == job_id) {
                cancel = true;
            } else if (cancel_id > job_id) {
                const size_t idx = cancel_id - job_id - 1;
                if (idx < jobs->size()) {
                    jobs->at(idx).cancelled = true;
                    BOOST_LOG_TRIVIAL(debug) << boost::format("PrintHostJobQueue: Job id %1% cancelled") % cancel_id;
                    emit_cancel(cancel_id);
                }
            }
        }

        cancels->clear();
    }

    if (! cancel) {
        int gui_progress = progress.ultotal > 0 ? 100*progress.ulnow / progress.ultotal : 0;
        if (gui_progress != prev_progress) {
            emit_progress(gui_progress);
            prev_progress = gui_progress;
        }
    }
}

void PrintHostJobQueue::priv::error_fn(wxString error)
{
    // Remember that this job already reported, even if cancel suppresses the dialog: a throw
    // after error_fn must not emit a second one.
    error_emitted.store(true);
    // check if transfer was not canceled before error occured - than do not show the error
    bool do_emit_err = true;
    if (channel_cancels.size_hint() > 0) {
        // Lock both queues
        auto cancels = channel_cancels.lock_rw();
        auto jobs = channel_jobs.lock_rw();

        for (size_t cancel_id : *cancels) {
            if (cancel_id == job_id) {
                do_emit_err = false;
                emit_cancel(job_id);
            }
            else if (cancel_id > job_id) {
                const size_t idx = cancel_id - job_id - 1;
                if (idx < jobs->size()) {
                    jobs->at(idx).cancelled = true;
                    BOOST_LOG_TRIVIAL(debug) << boost::format("PrintHostJobQueue: Job id %1% cancelled") % cancel_id;
                    emit_cancel(cancel_id);
                }
            }
        }
        cancels->clear();
    }
    if (do_emit_err)
        emit_error(std::move(error));
}

void PrintHostJobQueue::priv::info_fn(wxString tag, wxString status)
{
    emit_info(tag, status);
}

void PrintHostJobQueue::priv::remove_source(const fs::path &path)
{
    if (! path.empty()) {
        boost::system::error_code ec;
        fs::remove(path, ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(error) << boost::format("PrintHostJobQueue: Error removing file `%1%`: %2%") % path % ec;
        }
    }
}

void PrintHostJobQueue::priv::remove_source()
{
    remove_source(source_to_remove);
    source_to_remove.clear();
}

void PrintHostJobQueue::priv::perform_job(PrintHostJob the_job)
{
    // Agent test mode: nothing goes to a print host, the scripts that run before the upload included. The queue
    // reports what a job throws as its error.
    if (Slic3r::AgentTestMode::refuse("upload to a print host"))
        throw std::runtime_error(Slic3r::AgentTestMode::refusal("upload to a print host"));
    emit_progress(0);   // Indicate the upload is starting

    // Ultra: what went where, read before upload() takes the data - the queue deletes the temporary
    // source file as soon as this returns, so the archive copy has to happen here.
    const std::string archive_source = the_job.upload_data.source_path.string();
    const std::string archive_name   = the_job.upload_data.upload_path.string();
    const bool        archive_print  = the_job.upload_data.post_action == PrintHostPostUploadAction::StartPrint;
    const std::string host_name      = the_job.printhost->get_name();
    const std::string host_url       = the_job.printhost->get_host();
    // Which device of the printer model this went to, when the send dialog picked one.
    const std::string archive_device   = the_job.device_id;
    const std::string archive_dev_name = the_job.device_name;
    const std::string archive_mapping  = the_job.filament_mapping;
    const bool        archive_unload   = the_job.unload_at_end;
    // Plate print history: read now, the job's strings are not touched again after upload() starts.
    const std::vector<int> history_plates = the_job.history_plates;
    const std::string history_printer = !the_job.history_printer_name.empty() ? the_job.history_printer_name : host_name;
    const std::string history_model   = the_job.history_printer_model;

    // Where the Klipper scripts below go: the print host's own origin - its scheme and port, never
    // a user:password@ - as the QIDI state checks next to them already use, and for a Moonraker
    // host its API key, the same X-Api-Key the upload itself sends.
    const std::string script_base = PrinterStorage::base_url_of(host_url);
    std::string       script_key;
    if (const auto* moonraker = dynamic_cast<const Moonraker*>(the_job.printhost.get()))
        script_key = moonraker->get_apikey();

    // A QIDI printer that is printing or paused is left alone: its start-of-print script re-points
    // the Box (value_t<n>, enable_box) and would change what a running print is fed. So before any
    // of it goes out, one read-only print_stats query; busy, or no answer, and the send stops here
    // with nothing sent. The send dialog already greys out "Upload and Print" for a busy printer;
    // this is the check at the moment it matters, which the dialog's probe was not.
    auto qidi_printer_idle = [&]() -> bool {
        std::string state, err;
        if (!PrintHostDevices::query_print_state(PrinterStorage::base_url_of(host_url), state, err)) {
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: could not read the QIDI printer's state (" << err << "), nothing sent";
            error_fn(_L("Could not read what the printer is doing, so nothing was sent to it and the print was not started:") + " " +
                     wxString::FromUTF8(err.c_str()));
            return false;
        }
        if (PrintHostDevices::busy_printing(state)) {
            BOOST_LOG_TRIVIAL(warning) << "PrintHostJobQueue: the QIDI printer is " << state << ", nothing sent";
            error_fn(_L("The printer is busy with another print, so nothing was sent to it and this plate was not started. "
                        "Send it again once that print has finished."));
            return false;
        }
        return true;
    };
    const bool qidi_send = archive_print && (!the_job.qidi_start_script.empty() || !the_job.qidi_leveling_script.empty() ||
                                             the_job.qidi_timelapse >= 0);
    if (qidi_send && !qidi_printer_idle())
        return;

    // QIDI printers: the send dialog's QIDI options and Box mapping, sent the way QIDIStudio's own
    // SelectMachine sends them before every LAN start. The Box firmware's T<n> loads from the slot
    // the saved variable value_t<n> names and nothing in the G-code sets it, so without the mapping
    // the printer reuses the slots of whatever it printed last - an ASA plate runs on the PLA still
    // loaded from that print, at ASA temperatures. Unlike the unload preference below this is not a
    // convenience: if the printer will not take the script, the send stops here rather than print
    // the wrong material.
    if (archive_print && !the_job.qidi_start_script.empty()) {
        std::string err;
        if (!GUI::SnapmakerLan::run_script(script_base, script_key, the_job.qidi_start_script, err)) {
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: the printer refused the QIDI print options (" << err << ")";
            error_fn(_L("The printer did not accept the QIDI print options or Box slot mapping, so the print was not started:") + " " +
                     wxString::FromUTF8(err.c_str()));
            return;
        }
        // Read it back. Moonraker answering the script is not proof the Box took it, and a print
        // started on value_t<n> left from the last print is the bug this exists to stop.
        const int use_box = the_job.qidi_start_script.find("enable_box VALUE=0") != std::string::npos ? 0 :
                            the_job.qidi_start_script.find("enable_box VALUE=1") != std::string::npos ? 1 : -1;
        if (use_box >= 0) {
            std::string vars, verr, mismatch;
            if (!PrintHostDevices::query_qidi_variables(PrinterStorage::base_url_of(host_url), vars, verr) ||
                !PrintHostDevices::qidi_mapping_confirmed(vars, archive_mapping, use_box, mismatch)) {
                const std::string why = verr.empty() ? mismatch : verr;
                BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: the QIDI Box mapping '" << archive_mapping
                                         << "' could not be confirmed (" << why << "), nothing uploaded";
                error_fn(_L("The QIDI Box slot mapping could not be confirmed on the printer, so the file was not sent and "
                            "the print was not started:") + " " + wxString::FromUTF8(why.c_str()));
                return;
            }
        }
        BOOST_LOG_TRIVIAL(warning) << "PrintHostJobQueue: sent and confirmed the QIDI print options (Box mapping '"
                                   << archive_mapping << "', enable_box " << use_box << ")";
    }
    // The bed leveling (G31 / G32) is a call of its own, after the Box: a firmware that refuses it
    // is logged and the print goes ahead on the saved mesh. It never blocks the mapping or the print.
    if (archive_print && !the_job.qidi_leveling_script.empty()) {
        std::string err;
        if (!GUI::SnapmakerLan::run_script(script_base, script_key, the_job.qidi_leveling_script, err))
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: the printer refused the QIDI bed leveling choice (" << err
                                     << "); the print goes ahead without it";
        else
            BOOST_LOG_TRIVIAL(info) << "PrintHostJobQueue: sent the QIDI bed leveling choice";
    }
    // The timelapse is Moonraker's own setting (its timelapse component's /machine/timelapse/settings,
    // which QIDIStudio posts to as well), so it goes out on its own. A refusal is logged and the print
    // goes ahead: a missing timelapse does not spoil the part.
    if (archive_print && the_job.qidi_timelapse >= 0) {
        const std::string url = PrinterStorage::base_url_of(host_url) + "/machine/timelapse/settings?enabled=" +
                                (the_job.qidi_timelapse ? "true" : "false");
        bool        ok = false;
        std::string err;
        Http::post(url)
            .tls_policy(Http::TlsPolicy::PrintHost) // printer: keep accepting self-signed certificates
            .timeout_connect(5)
            .timeout_max(15)
            .header("Content-Type", "application/json")
            .set_post_body(std::string("{}"))
            .on_complete([&ok](std::string, unsigned) { ok = true; })
            .on_error([&err](std::string, std::string error, unsigned status) {
                err = error.empty() ? ("HTTP " + std::to_string(status)) : error;
            })
            .perform_sync();
        if (ok)
            BOOST_LOG_TRIVIAL(info) << "PrintHostJobQueue: set the QIDI timelapse " << (the_job.qidi_timelapse ? "on" : "off");
        else
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: the printer refused the timelapse setting (" << err
                                     << "); the print goes ahead without it";
    }

    // "Unload filaments after print", for a Snapmaker tool changer only. The flag cannot
    // ride inside the G-code: the firmware refuses SET_PRINT_PREFERENCES while print_stats.state is
    // "printing", so it has to reach the printer before the job starts. This queue uploads with
    // print=true in one request, so the preference goes out just ahead of it.
    //
    // Nothing here runs unless the send dialog offered the checkbox and it was ticked, and the
    // dialog only offers it for a Snapmaker tool changer starting a print. Every other host - every
    // Moonraker, OctoPrint, Duet, Elegoo ... send - reaches the upload below having executed not one
    // extra statement for it, and a failure to set the preference is logged and never fails the send: the
    // print is what the person asked for, the unload is a convenience on top of it.
    if (archive_unload && archive_print) {
        // Which toolheads this print uses: the dialog's own mapping ("0:1,1:2" - filament:slot),
        // and, when nothing was mapped, the file goes out as sliced and toolhead 0 is the one it
        // runs on.
        std::vector<int> used;
        {
            std::string field;
            std::string list = archive_mapping + ",";
            bool        after_colon = false;
            for (char c : list) {
                if (c == ':') {
                    after_colon = true;
                    field.clear();
                } else if (c == ',') {
                    if (after_colon && !field.empty()) {
                        try {
                            const int t = std::stoi(field);
                            if (t >= 0 && std::find(used.begin(), used.end(), t) == used.end())
                                used.push_back(t);
                        } catch (...) {}
                    }
                    after_colon = false;
                    field.clear();
                } else {
                    field += c;
                }
            }
        }
        if (used.empty())
            used.push_back(0);
        const std::string script = "SET_PRINT_PREFERENCES " + GUI::SnapmakerLan::end_unload_parameter(used);
        std::string       err;
        if (!GUI::SnapmakerLan::run_script(script_base, script_key, script, err))
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: the printer refused the end-of-print unload preference ("
                                     << err << "); the print goes ahead without it";
        else
            BOOST_LOG_TRIVIAL(info) << "PrintHostJobQueue: sent " << script;
    }

    // Captured before upload() takes upload_data.
    // device_id: the printer the person picked ("ph:<id>" of this model's devices, "host" for the
    // preset's own address); source: which print host type took the file (Moonraker, ElegooLink,
    // Flashforge, OctoPrint, ...), the same names the phone-hub send uses.
    EDGE_LIFECYCLE_ONLY(const std::string upload_filename = the_job.upload_data.source_path.filename().string();
                        const std::string upload_device   = archive_device.empty() ? std::string("host") :
                                                            archive_device.compare(0, 3, "sm:") == 0 ? archive_device : ("ph:" + archive_device);
                        const std::string upload_source   = std::string("print_host:") + (the_job.printhost ? the_job.printhost->get_name() : "");
                        std::string       upload_error;)
    EDGE_LIFECYCLE_FIRE(LifecycleEvent::UploadStarted,
        ctx.name      = upload_filename;
        ctx.device_id = upload_device;
        ctx.source    = upload_source;
        ctx.code      = LifecycleEvtCode::Ok;);

    bool success = false;
    try {
        success = the_job.printhost->upload(std::move(the_job.upload_data),
            [this](Http::Progress progress, bool &cancel) { this->progress_fn(std::move(progress), cancel); },
            [this](wxString error) { this->error_fn(std::move(error)); },
            [this](wxString tag, wxString host) { this->info_fn(std::move(tag), std::move(host)); });
    } catch (const std::exception &e) {
        if (!error_emitted.load())
            error_fn(wxstring_from_exception(e));
        EDGE_LIFECYCLE_ONLY(upload_error = e.what();)
        success = false;
    } catch (...) {
        if (!error_emitted.load())
            error_fn(_L("Unknown error"));
        EDGE_LIFECYCLE_ONLY(upload_error = "Unknown error";)
        success = false;
    }

    // As in Orca, msg carries only an exception's text (an error the host reported through
    // error_fn is not repeated); unlike Orca, URL credentials and query strings are masked.
    EDGE_LIFECYCLE_FIRE(LifecycleEvent::UploadFinished,
        ctx.name      = upload_filename;
        ctx.device_id = upload_device;
        ctx.source    = upload_source;
        ctx.code      = success ? LifecycleEvtCode::Ok : LifecycleEvtCode::Error;
        ctx.msg       = ::Slic3r::detail::lifecycle_mask_url_secrets(upload_error););

    // The print host reported why the print did not start (error_fn above), but it has the file.
    const bool uploaded_only = !success && the_job.printhost->uploaded_but_not_started();
    const bool started_print = archive_print && !uploaded_only;

    if (success || uploaded_only) {
        if (success)
            emit_progress(100);
        // The upload went through: this is a send. Reported even when the G-code archive is off.
        if (!history_plates.empty()) {
            try {
                GUI::PlateHistoryRecorder::Send h;
                h.plates        = history_plates;
                h.printer_name  = history_printer;
                h.printer_model = history_model;
                h.connection    = GUI::PlateHistoryRecorder::connection_key_for_host(host_name);
                h.file_name     = fs::path(archive_name).filename().string();
                h.action        = started_print ? PlateHistory::Action::SentAndStarted : PlateHistory::Action::UploadedOnly;
                GUI::PlateHistoryRecorder::record(h);
            } catch (...) {
                BOOST_LOG_TRIVIAL(warning) << "PrintHostJobQueue: recording the plate history failed";
            }
        }
        // Ultra: keep a copy of the file the print host received (Preferences > Ultra > G-Code
        // Archive). Archiving never fails an upload; switching to the device tab must not either.
        // These sit outside the upload try so a throw here cannot flip success into an error.
        try {
            if (!the_job.printhost->records_itself() && GUI::GcodeArchive::enabled()) {
                GUI::GcodeArchive::Meta am = GUI::GcodeArchive::meta_for_plate(-1, started_print ? "print" : "upload");
                // "ph:<device id>" when the send picked one of this model's devices, so a reprint can be
                // replayed to the printer it actually went to; "host" (the preset's own address) when
                // there were none, exactly as before.
                am.printer_id    = archive_device.empty() ? std::string("host") : ("ph:" + archive_device);
                am.printer_kind  = "printhost";
                am.printer_name  = archive_dev_name.empty() ? (host_name + " " + host_url) : archive_dev_name;
                am.file_name     = archive_name;
                am.mapping       = archive_mapping;
                am.unload_at_end = archive_unload && started_print;
                GUI::GcodeArchive::archive(archive_source, am);
            }
            if (success && the_job.switch_to_device_tab) {
                const auto mainframe = GUI::wxGetApp().mainframe;
                mainframe->request_select_tab(MainFrame::TabPosition::tpMonitor);
            }
        } catch (const std::exception &e) {
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: post-upload archive/tab switch failed: " << e.what();
        } catch (...) {
            BOOST_LOG_TRIVIAL(error) << "PrintHostJobQueue: post-upload archive/tab switch failed";
        }
    }
}

void PrintHostJobQueue::enqueue(PrintHostJob job)
{
    p->start_bg_thread();
    p->queue_dialog->append_job(job);
    p->channel_jobs.push(std::move(job));
}

void PrintHostJobQueue::cancel(size_t id)
{
    p->channel_cancels.push(id);
}

}
