#include "WorkListAddPlate.hpp"

#include "GcodeArchive.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "NotificationManager.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "RemoteAccess.hpp"
#include "RemoteHub.hpp"
#include "RemoteSend.hpp"
#include "slic3r/Utils/WorkList.hpp"
#include "slic3r/Utils/WorkListPage.hpp"
#include "libslic3r/PresetBundle.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include <wx/utils.h>

namespace Slic3r {
namespace GUI {
namespace WorkListPlate {

namespace fs = boost::filesystem;
using json   = nlohmann::json;
namespace WLA = Slic3r::WorkListAdd;

bool offered() { return wxGetApp().developer_mode_on(); }

static std::pair<int, std::string> hub_call(const std::string& method, const std::string& sub, const std::string& body)
{
    return RemoteHub::worklist_call(method, sub, body);
}

static void notify(const Result& r)
{
    NotificationManager* nm = wxGetApp().notification_manager();
    if (nm == nullptr) return;
    if (r.status == 200)
        nm->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::RegularNotificationLevel, r.message,
                              into_u8(_L("Open Work List")), [](wxEvtHandler*) {
                                  if (MainFrame* mf = wxGetApp().mainframe) mf->show_worklist_tab();
                                  return true;
                              });
    else
        nm->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel, r.message);
}

// Ends every add: one warning-level line (the GUI log keeps warnings only), the notification, the
// caller's callback. GUI thread.
static void finish(int plate, const Options& o, const Result& r, const std::function<void(const Result&)>& done)
{
    BOOST_LOG_TRIVIAL(warning) << "WorkList add: plate " << (plate + 1) << " -> " << (r.where.empty() ? std::string("?") : r.where) << ": "
                               << r.status << (r.job_id.empty() ? std::string() : " job " + r.job_id) << ", " << r.message;
    if (o.notify) notify(r);
    if (done) done(r);
}

static bool is_bambu_id(const std::string& id)
{
    return WorkList::valid_target_id(id) && id.compare(0, 3, "sm:") != 0 && id.compare(0, 3, "ph:") != 0;
}

void add_plate(int plate, const Options& o, std::function<void(const Result&)> done)
{
    auto refuse = [&](int status, const std::string& message) {
        Result r;
        r.status  = status;
        r.message = message;
        finish(plate, o, r, done);
    };
    if (!offered()) { refuse(403, "The Work List is shown only in Developer mode."); return; }
    if (RemoteHub::no_hub()) {
        refuse(409, "Not added to the Work List: it belongs to the main EdgeSlicer install; this copy can only show it.");
        return;
    }
    Plater*        plater = wxGetApp().plater();
    PresetBundle*  bundle = wxGetApp().preset_bundle;
    if (plater == nullptr || bundle == nullptr) { refuse(503, "Not added to the Work List: no project is open."); return; }
    PartPlateList& plates = plater->get_partplate_list();
    if (plate < 0) plate = plates.get_curr_plate_index();
    if (plate < 0 || plate >= plates.get_plate_count()) { refuse(404, "Not added to the Work List: there is no such plate."); return; }
    if (plater->is_background_process_slicing()) { refuse(409, "Not added to the Work List: the slicer is still slicing. Add the plate when it is done."); return; }
    PartPlate* p = plates.get_plate(plate);
    // D18: only sliced plates can be queued; no background slicing for the queue.
    if (p == nullptr || !p->is_slice_result_valid() || p->get_slice_result() == nullptr || !p->is_slice_result_ready_for_print()) {
        refuse(409, "Not added to the Work List: plate " + std::to_string(plate + 1) + " is not sliced. Slice it, then add it.");
        return;
    }
    // The queued file is printed later, when nobody compares it with the project.
    const SlicedPlate::Check check = plater->recheck_sliced_plates(plate);
    if (!check.ready()) { refuse(409, "Not added to the Work List: " + SlicedPlate::remote_refusal(check) + "."); return; }

    // What the plate says about itself: the same reading the G-code archive makes for a send.
    const GcodeArchive::Meta meta = GcodeArchive::meta_for_plate(plate, "upload");
    WLA::PlateJob job;
    job.plate_index      = plate;
    job.plate_name       = meta.plate_name;
    job.project_title    = meta.project_title;
    job.printer_model    = meta.printer_model;
    job.nozzles          = meta.nozzle_diameters;
    job.bed_type         = meta.bed_type;
    job.estimated_time_s = meta.estimated_time_s;
    job.input_hash       = p->input_fingerprint();
    bool gcode_3mf = o.format == Format::Gcode3mf;
    if (o.format == Format::Auto) gcode_3mf = is_bambu_id(o.choice.printer_id) || bundle->is_bbl_vendor();
    // The nozzle and flow type each filament's tool was sliced for, as the file itself says (the send
    // reads the same): a U1's toolheads are checked against them.
    const WorkListPage::FileMeta file_meta = gcode_3mf ? WorkListPage::FileMeta() : WorkListPage::read_file_meta(p->get_tmp_gcode_path());
    for (const GcodeArchive::Filament& f : meta.filaments) {
        const int tool = f.tool >= 0 ? f.tool : f.index;
        job.filaments.push_back({ f.index, f.type, f.colour, f.grams, f.tool, WorkListPage::sliced_nozzle(file_meta, tool),
                                  WorkListPage::sliced_flow(file_meta, tool) });
    }
    auto plan = std::make_shared<WLA::Plan>(WLA::plan(job, o.choice));
    if (plan->status != 200) { refuse(plan->status, "Not added to the Work List: " + plan->error); return; }
    const std::string where = WLA::where_text(*plan, o.printer_name);

    // The file, in the format this plate's send would upload.
    const std::string ext  = gcode_3mf ? ".gcode.3mf" : ".gcode";
    const std::string name = WLA::payload_name(o.file_name.empty() ? RemoteSend::export_name_for(plate, ext) : o.file_name, plate, gcode_3mf);

    static std::atomic<unsigned> counter { 0 };
    boost::system::error_code    ec;
    const fs::path dir = fs::temp_directory_path(ec) /
                         ("edgeslicer_worklist_" + std::to_string((long) wxGetProcessId()) + "_" + std::to_string(++counter));
    if (ec || !fs::create_directories(dir, ec) || ec) { refuse(500, "Not added to the Work List: no temporary folder for the file."); return; }
    const fs::path file = dir / fs::path(name);
    bool exported = false;
    if (gcode_3mf) {
        // send_gcode's strategy, for that plate, into a file of our own: the plate the PC shows and
        // the send path's own temp file are left alone (RemoteSend::preview_plate does the same).
        const SaveStrategy strategy = SaveStrategy::Silence | SaveStrategy::SkipModel | SaveStrategy::WithGcode | SaveStrategy::SkipAuxiliary;
        exported = plater->export_3mf(file, strategy, plate) >= 0 && fs::is_regular_file(file, ec);
    } else {
        const fs::path src = fs::path(p->get_tmp_gcode_path());
        if (fs::is_regular_file(src, ec)) {
            fs::copy_file(src, file, fs::copy_options::overwrite_existing, ec);
            exported = !ec;
        }
    }
    if (!exported) {
        fs::remove_all(dir, ec);
        refuse(500, "Not added to the Work List: the plate's file could not be written. Slice it again.");
        return;
    }
    std::string thumb;
    if (!meta.thumbnail_png.empty()) {
        const fs::path t = dir / "thumbnail.png";
        boost::nowide::ofstream f(t.string().c_str(), std::ios::binary);
        if (f && f.write(meta.thumbnail_png.data(), (std::streamsize) meta.thumbnail_png.size())) thumb = t.string();
    }

    std::thread([plate, o, done, plan, where, dir, file, thumb]() {
        long long rev = -1;
        const auto res = WLA::post_job(hub_call, [&](long long r) { return WLA::body(*plan, file.string(), thumb, r); }, rev);
        // The hub copied the file into its own folder (or refused it): ours goes either way.
        boost::system::error_code ec;
        fs::remove_all(dir, ec);
        Result r;
        r.status  = res.first;
        r.where   = where;
        r.message = WLA::outcome_sentence(res.first, res.second, where);
        if (res.first == 200) {
            const json b = json::parse(res.second, nullptr, false);
            if (b.is_object() && b.contains("id") && b["id"].is_string()) r.job_id = b["id"].get<std::string>();
            if (!plan->note.empty()) r.message += " " + plan->note;
        }
        if (!RemoteAccess::post_to_app([plate, o, done, r]() { finish(plate, o, r, done); }))
            BOOST_LOG_TRIVIAL(warning) << "WorkList add: plate " << (plate + 1) << " -> " << r.status << " (the window was closing)";
    }).detach();
}

void add_sliced_plates()
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr) return;
    PartPlateList&   plates = plater->get_partplate_list();
    auto             todo   = std::make_shared<std::vector<int>>();
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate* p = plates.get_plate(i);
        if (p && p->is_slice_result_valid() && p->get_slice_result() && p->is_slice_result_ready_for_print()) todo->push_back(i);
    }
    if (todo->empty()) {
        Result r;
        r.status  = 409;
        r.message = "Not added to the Work List: no plate is sliced. Slice the plates, then add them.";
        finish(-1, Options(), r, {});
        return;
    }
    struct Tally { size_t next { 0 }; int added { 0 }; std::string first_error; };
    auto tally = std::make_shared<Tally>();
    auto step  = std::make_shared<std::function<void()>>();
    // One plate at a time: each add reads the list's rev, so two at once would only race each other.
    *step = [todo, tally, step]() {
        if (tally->next >= todo->size()) {
            Result r;
            r.status  = tally->added > 0 ? 200 : 409;
            r.message = std::to_string(tally->added) + " of " + std::to_string(todo->size()) + " sliced plates added to the Work List.";
            if (!tally->first_error.empty()) r.message += " " + tally->first_error;
            notify(r);
            BOOST_LOG_TRIVIAL(warning) << "WorkList add: all sliced plates: " << r.message;
            *step = nullptr; // break the cycle
            return;
        }
        const int plate = (*todo)[tally->next++];
        Options   o;
        o.notify = false; // one notification at the end
        add_plate(plate, o, [tally, step](const Result& r) {
            if (r.status == 200) ++tally->added;
            else if (tally->first_error.empty()) tally->first_error = r.message;
            if (*step) (*step)();
        });
    };
    (*step)();
}

Result add_plate_blocking(int plate, const Options& options)
{
    auto promise = std::make_shared<std::promise<Result>>();
    auto settled = std::make_shared<std::atomic<bool>>(false);
    auto future  = promise->get_future();
    auto settle  = [promise, settled](const Result& r) {
        if (!settled->exchange(true)) promise->set_value(r);
    };
    if (!RemoteAccess::post_to_app([plate, options, settle]() { add_plate(plate, options, settle); })) {
        Result r;
        r.status  = 503;
        r.message = "Not added to the Work List: the window is closing.";
        return r;
    }
    if (future.wait_for(std::chrono::minutes(5)) != std::future_status::ready) {
        Result r;
        r.status  = 504;
        r.message = "Not added to the Work List: the slicer did not finish the export in time.";
        settled->store(true);
        return r;
    }
    return future.get();
}

} // namespace WorkListPlate
} // namespace GUI
} // namespace Slic3r
