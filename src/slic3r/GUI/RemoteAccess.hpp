#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "slic3r/GUI/RemotePaintV1.hpp"
#include "slic3r/Utils/MainThreadGate.hpp"

namespace Slic3r {
class LoopbackAcceptLoop;
namespace GUI {
namespace SliceV1 { struct PreviewLook; }

// This slicer instance's JSON API, on a loopback-only port picked by the OS.
//
// Phones and agents never talk to it directly: the hub process (RemoteHub.hpp) owns the
// token-gated LAN listener and proxies /r/<token>/i/<pid>/api/... here as /api/... .
// The instance announces itself by dropping <datadir>/hub/instances/<pid>.json (pid,
// port, start time); the hub lists those, probes GET /api/info and removes dead ones.
//
// Requests run on the GUI thread (Plater, plates, presets and devices are GUI-thread
// only); confirmation dialogs raised meanwhile answer Yes on their own (auto_confirm).
class RemoteAccess
{
public:
    static RemoteAccess& get();

    // Idempotent; call from the main thread once the Plater exists.
    void start();
    void stop(); // removes the instance file and ends the listener (its own thread closes it)
    int  port();

    // ---- handing work to the GUI thread (MainThreadGate.hpp) ----
    // Every request, send, control and connect thread in the Remote* modules reaches the GUI thread
    // through these two, never through a bare wxApp::CallAfter: once the main window starts closing
    // the gate is shut, queued work that has not started is dropped and nothing new is queued, so no
    // request can run against a Plater that is being (or has been) destroyed.
    static MainCallResult call_on_main(std::function<void()> fn, int timeout_ms); // wait for it
    static bool           post_to_main(std::function<void()> fn);                 // fire and forget
    // For UI code that guards its own lifetime (a weak_ptr to the view): only the app quitting
    // stops it, not a language switch's rebuild - a rebuilt view must still hear back.
    static bool           post_to_app(std::function<void()> fn);
    // MainFrame::shutdown, first thing (both a quit and a language switch's rebuild).
    static void close_gui_gate(bool quitting);
    // GUI_App::recreate_GUI, once the rebuilt main window and Plater exist.
    static void reopen_gui_gate();
    static bool gui_closing();

    // Ultra: window visibility, mirrored into <pid>.json and /api/info so the hub can list
    // and toggle it. GUI thread (or before start()).
    void set_hidden(bool hidden);
    bool hidden();

    // ---- dialog policy + attention (hidden service mode, stage 3) ----
    // Interactive: a person is at the PC (window shown), dialogs show normally.
    // Request:     a phone/agent request is running -> take the affirmative branch.
    // Background:  hidden and nothing asked for this -> take the do-nothing branch.
    enum class Mode { Interactive, Request, Background };
    static Mode dialog_mode();
    // Whether a slice may stop to ask how the filaments are arranged on the nozzles (DualNozzle::confirm_before_slice,
    // FlowType::confirm_grouping_before_slice). A slice the phone starts never asks; nor does one an agent starts with
    // plate_slice {no_dialog} while a NoArrangementDialogScope is alive. The scope works in agent test mode only and
    // answers no dialog: anything else the app asks still comes up. GUI thread.
    static bool asks_for_arrangement();
    struct NoArrangementDialogScope
    {
        NoArrangementDialogScope();
        ~NoArrangementDialogScope();
        NoArrangementDialogScope(const NoArrangementDialogScope&)            = delete;
        NoArrangementDialogScope& operator=(const NoArrangementDialogScope&) = delete;
    };
    // Installed once, before the GUI_App exists (GUI_Init.cpp): a wxModalDialogHook that
    // answers every ShowModal() itself while the instance is hidden or serving a request.
    static void install_dialog_policy();
    // Bring the main window up because something needs a person (any thread).
    static void show_window(const std::string& reason);

    struct Attention { long long time; std::string dialog; std::string answered; };
    void      note_attention(const std::string& dialog, const std::string& answered); // any thread
    // kind: "dialog" (clears when the modal goes), "timeout" (clears after the next completed
    // request), "manual" (clears from the phone, or when the window is hidden again).
    void      raise_attention(const std::string& reason, const char* kind = "manual");
    void      clear_attention(const char* why);
    bool      needs_attention(std::string* reason = nullptr);
    void      note_gui_tick(int modal_depth); // GUI thread heartbeat
    long long gui_stall_ms();
    void      note_request_done();
    void      heartbeat_review(int modal_depth); // the heartbeat's decisions

    // What the hub shows in its instance list (GUI thread, from the Plater's title code).
    void note_project(const std::string& title, const std::string& path);
    // An error the GUI wanted to show while a request ran (show_error); the request reports it.
    void        note_error(const std::string& message);
    std::string take_error();
    // Ultra: what the last headless colour import did, so api_project_open can report it.
    struct ColorImport { size_t input{0}, clusters{0}, reused{0}, added{0}, merged{0}; bool valid{false}; };
    void        note_color_import(const ColorImport& c);
    ColorImport take_color_import();

    // True while a phone/agent request is being executed on the GUI thread. Confirmation
    // dialogs raised meanwhile (e.g. "adjust these settings automatically?") answer Yes on
    // their own instead of blocking a GUI nobody is looking at.
    static bool auto_confirm();
    struct AutoConfirmScope
    {
        AutoConfirmScope();
        ~AutoConfirmScope();
    };

    // Work List PR 8b: an automatic start must never approve a question a person would have been
    // asked. A worker thread that holds DenyDialogsHere has every GUI-thread call it makes through
    // call_on_main() run inside a deny scope: any dialog that opens there is answered with its
    // do-nothing button (No / Cancel, or OK for a pure notice; class rules that would approve are
    // ignored), in a visible window as well as a hidden one, before AutoConfirmScope and agent test
    // mode, and counted. The executor compares dialogs_denied() before and after preparing the send
    // and refuses to send when it moved. Dialogs a person opens meanwhile are not touched.
    struct DenyDialogsHere
    {
        DenyDialogsHere();
        ~DenyDialogsHere();
    };
    // Work List PR 10: this process is the hidden dispatcher a hub started (WorkListDispatcher::ENV
    // in its environment). marker: set at start, never changes. is_dispatcher(): the marker and still
    // hidden - while it holds, every dialog gets its do-nothing answer (never Request mode's Yes),
    // attention never shows the window, and only automatic Work List tickets are executed. A person
    // who shows the window takes it over: it behaves like any window from then on.
    static bool     dispatcher_marker();
    bool            is_dispatcher();
    // The dispatcher's own limit (a hub that lost track of it): quits past SELF_LIMIT_S when it is not
    // sending and still hidden with no project. GUI thread (the heartbeat), every 30 s.
    void            dispatcher_self_check();
    static bool     deny_dialogs();      // GUI thread: inside a denied call right now
    static unsigned dialogs_denied();    // any thread: how many dialogs a denied call answered, ever
    static void     note_dialog_denied(); // GUI thread, by the dialog answer sites

    // Called by the Plater's slicing handlers (GUI thread) so that /api/jobs can report
    // progress of a slice started through the API.
    void note_slice_progress(int plate, int percent, const std::string& text);
    void note_slice_done(bool finished_all, bool ok, const std::string& error);

    // ---- the desktop's own Printers tab (PrintersPanel.cpp) ----
    // The same rows as GET /api/printers, the same pause / resume / stop and job state, called in
    // process: the tab never goes through the loopback API or the hub. Worker threads only (they
    // wait for the GUI thread). A GUI thread that is slow to answer one of these does not raise the
    // hub's "needs attention" flag: nobody remote is waiting, and the tab simply tries again.
    // Each returns { HTTP-style status, JSON body } exactly as the API route would.
    std::pair<int, std::string> monitor_printers();
    std::pair<int, std::string> monitor_control(const std::string& printer, const std::string& action, bool confirm);
    std::pair<int, std::string> monitor_job(int id);
    // The desktop's Skip objects window (SkipObjectsDialog): action=skip_objects&ids=..&confirm=1 on the
    // control route, exactly the form the phone posts (SkipObjects::control_form), so the same checks,
    // refusals ({error, code, message}), single-flight guard and job follow. Worker threads only.
    std::pair<int, std::string> monitor_skip_objects(const std::string& printer, const std::vector<std::string>& ids);
    // "Remove printer" (the Printers tab, and the phone's Forget through the hub): delete `row` at
    // its source per PrintersMonitor::removal_plan. The AppConfig / device-manager part runs on the
    // GUI thread, the files on the calling thread. 200 {ok, id, done[], logout, reason_kind};
    // 409 {error, reason_kind} for a printer the slicer cannot remove (cloud-bound Bambu, the
    // preset's own host, the Device tab connection). Worker threads only. The hub row is the
    // caller's business (the Printers tab asks the hub; the hub drops its own).
    std::pair<int, std::string> remove_printer(const nlohmann::json& row);

    // Send jobs (RemoteSend) report here from their worker thread.
    void update_job(int id, int percent, const std::string& text);
    void finish_job(int id, bool ok, const std::string& error, const nlohmann::json& result);
    // Arrange / orient jobs (PR D) end here, from the UI job worker's finalize on the GUI thread.
    // state: done | error | cancelled. Unlike finish_job it never touches the send / control flags.
    void finish_plate_job(int id, const std::string& state, const std::string& error, const nlohmann::json& result);
    // GUI_App: start-up has settled (the first-run check ran). The instance file says so, and the hub
    // hands a hidden dispatcher Work List tickets only from then on (follow-up on #1566).
    void on_startup_settled();

private:
    RemoteAccess() = default;
    void serve(void* socket); // boost::asio tcp::socket*, owned by the call
    void write_instance_file();

    struct ApiResponse
    {
        int         status { 200 };
        std::string type { "application/json" };
        std::string body;
        std::string headers; // extra "Name: value\r\n" lines
    };
    ApiResponse handle_api(const std::string& method, const std::string& path, const std::string& query, const std::string& body);
    ApiResponse api_info();
    ApiResponse api_window(const std::string& show); // "" = query only, "1"/"0" = set
    ApiResponse api_quit(bool discard);
    ApiResponse api_attention_clear();
    ApiResponse api_debug(const std::string& what, const std::string& query, const std::string& body);
    ApiResponse api_events(int since);
    ApiResponse api_project_open(const std::string& path, const std::string& mode);
    ApiResponse api_plates();
    ApiResponse api_plate_thumbnail(int plate);
    ApiResponse api_plate_layout(int plate);
    ApiResponse api_plate_prime_tower(int plate, const std::string& form_body); // slice_prime_tower
    ApiResponse api_plate_preview(int plate);
    ApiResponse api_plate_preview_png(int plate, const std::string& view, int layer, int w, int h, double zoom, double cx, double cy,
                                      const SliceV1::PreviewLook& look);
    ApiResponse api_plate_preview_legend(int plate, const std::string& color_by, const std::string& hide); // PR E
    ApiResponse api_plate_preview_layers(int plate);                                                       // PR E
    ApiResponse api_plate_preview_status(int plate);
    // slice_v1 (the app's native Slice tab): results detail and warnings of a sliced plate, and
    // cancelling a running slice job the way the desktop's slicing notification does.
    ApiResponse api_plate_result(int plate);
    ApiResponse api_job_cancel(int id);
    ApiResponse api_object_transform(const std::string& form_body);
    // PR D (arrange, EdgeSlicerApp docs/design_native_slice_parity.md section 5): the instances on
    // no plate, arranging (or orienting) one plate or all as the desktop's own buttons do, the object
    // list's Printable toggle and one guarded undo step.
    ApiResponse api_plates_loose();
    ApiResponse api_plate_arrange(int plate, bool loose, bool orient);
    ApiResponse api_object_printable(const std::string& form_body);
    ApiResponse api_undo(const std::string& expect);
    // PR G (G8-G10, parity section 6.1): plates add / delete / rename / bed type, objects delete /
    // duplicate and saving the project, each as the PC's own control does it.
    ApiResponse api_plate_add();
    ApiResponse api_plate_delete(int plate, const std::string& objects, bool confirm);
    ApiResponse api_plate_rename(int plate, const std::string& name);
    // Work List (PR 4): POST /api/plates/{i}/worklist - the plate to the hub's Work List store.
    ApiResponse api_plate_worklist(int plate, const std::string& form);
    ApiResponse api_plate_bed_type(int plate, const std::string& bed_type);
    ApiResponse api_object_delete(const std::string& form_body);
    ApiResponse api_object_duplicate(const std::string& form_body);
    ApiResponse api_project_save();
    // watching=false: the hub's own background poll while nobody looks (ElegooSdcpMonitor::note_watching).
    // `account`: what may be asked of the printers only the Snapmaker account leads to (U1AccountRows::want_of).
    ApiResponse api_printers(int plate = -1, bool watching = true, const std::string& account = {});
    ApiResponse api_snapmaker_devices();
    ApiResponse api_snapmaker_add(const std::string& ip, int port);
    ApiResponse api_snapmaker_remove(const std::string& id);
    ApiResponse api_snapmaker_connect(const std::string& id);
    ApiResponse api_snapmaker_disconnect();
    ApiResponse api_slice(int plate, bool all);
    ApiResponse api_send(int plate, const std::string& form_body);
    ApiResponse api_send_preview(int plate, const std::string& form_body); // slice_v1 PR B
    ApiResponse api_printer_control(const std::string& printer, const std::string& form_body);
    // POST /api/printers/<id>/remove: the row as api_printers lists it, then remove_printer. Asked
    // by the hub (loopback) for the phone's Forget; not proxied for phones.
    ApiResponse api_printer_remove(const std::string& printer);
    ApiResponse api_jobs(int id);
    // Ultra: the G-code archive (GcodeArchive). Local paths never leave the instance.
    ApiResponse api_archive(const std::string& printer);
    ApiResponse api_archive_one(const std::string& id);
    ApiResponse api_archive_thumbnail(const std::string& id);
    ApiResponse api_archive_delete(const std::string& id);
    ApiResponse api_archive_send(const std::string& id, const std::string& form_body);
    ApiResponse api_archive_preview(const std::string& id, const std::string& form_body);
    // Work List PR 5: the hub's dispatch ticket for a person's Start (loopback only).
    ApiResponse api_worklist_dispatch(const std::string& form_body);
    ApiResponse api_presets();
    ApiResponse api_select_preset(const std::string& type, const std::string& name, int index);
    ApiResponse api_filament_color(int index, const std::string& color);
    ApiResponse api_filament_add();
    ApiResponse api_process_settings();
    ApiResponse api_process_set(const std::string& form_body);
    ApiResponse api_process_revert();
    ApiResponse api_process_save();
    // PR F: filament settings, per slot
    ApiResponse api_filament_settings(int slot);
    ApiResponse api_filament_set(int slot, const std::string& form_body);
    ApiResponse api_filament_revert(int slot);
    ApiResponse api_filament_save(int slot, const std::string& name);
    ApiResponse api_filament_remove(int slot, int replace, bool confirm);
    // paint_v1 (H1, pen colouring; RemotePaintV1.hpp): the objects a tablet can paint, opening a
    // session on one, and that session's state, one volume's mesh and its painting. Read-only.
    ApiResponse api_paint_objects();
    ApiResponse api_paint_session_open(const std::string& form_body);
    ApiResponse api_paint_session(const std::string& id, const std::string& what, const std::string& query);
    // H2: the tablet's paint, spooled by the hub to `path` (in its uploads folder); applied in one undo step.
    ApiResponse api_paint_apply(const std::string& id, const std::string& path);
    // Airbrush P1 (H1, paint_v1_spray): the tablet's sprayed cells (and its brush edits), spooled by the hub
    // to `path`; baked off the GUI thread with the PC's own bake and committed in one undo step.
    ApiResponse api_paint_spray(const std::string& id, const std::string& path);
    // The paint a session read at `revision` (what a later apply painted on), kept for the last few reads.
    void        paint_remember(const std::string& id, const std::string& revision, const PaintV1::ObjectSnapshot& object);

    struct Job
    {
        int         id { 0 };
        int         plate { -1 };       // -1 = all plates
        std::string kind { "slice" };   // slice | send | control | arrange | orient
        std::string state;              // running | done | error | cancelled
        int         percent { 0 };
        std::string text, error;
        std::string printer, mode;      // send jobs: the printer id and upload | print
                                        // control jobs: the printer id and pause | resume | stop
        nlohmann::json result;          // what was (or, dry run, would have been) sent
                                        // arrange / orient jobs: plates, loose_count and blocked afterwards
    };

    std::mutex       m_mutex;
    bool             m_on { false };
    int              m_port { 0 };
    // Shared with the accept thread, which alone touches (and finally deletes) the acceptor.
    std::shared_ptr<LoopbackAcceptLoop> m_accept_loop;
    std::vector<Job> m_jobs;
    int              m_next_job { 1 };
    bool             m_send_running { false }; // one transfer at a time, like the desktop's dialogs
    bool             m_control_running { false }; // and one pause/resume/stop at a time
    std::string      m_title, m_path, m_last_error;
    ColorImport      m_last_color_import;
    bool             m_slicing { false };
    int              m_slicing_percent { 0 };   // of the plate being sliced, from note_slice_progress
    int              m_slicing_plate { -1 };    // that plate (-1 when nothing is slicing)
    // slice_v1: the PC's current plate as last seen on the GUI thread (api_plates, a slice,
    // and a refresh api_info posts), so /api/info can report it without waiting for the GUI.
    std::atomic<int> m_current_plate { 0 };
    bool             m_hidden { false };
    std::deque<Attention> m_attention; // ring of auto-answered dialogs, 50 entries
    bool             m_needs_attention { false };
    std::string      m_attention_reason, m_attention_kind;
    long long        m_attention_since { 0 };
    long long        m_gui_tick_ms { 0 };
    int              m_modal_depth { 0 };
    int              m_requests_done { 0 };
    // paint_v1: open sessions by id, each bound to an object key (PaintV1::MAX_SESSIONS at most)
    struct PaintSession
    {
        std::string                           object_key;
        std::chrono::steady_clock::time_point opened;
        // revision -> each model part's paint as served then (the newest few; see paint_remember)
        std::vector<std::pair<std::string, PaintV1::PaintByVolume>> seen;
    };
    std::mutex                          m_paint_mutex;
    std::map<std::string, PaintSession> m_paint_sessions;
};

// The control route's form decoding (key=value&..., percent escapes and '+' decoded), exposed so a
// test can pin what a client's encoding turns into (skip objects v1: ids, percent-encoded as UTF-8).
namespace RemoteAccessForm {
std::string value(const std::string& form, const std::string& key);
}

} // namespace GUI
} // namespace Slic3r
