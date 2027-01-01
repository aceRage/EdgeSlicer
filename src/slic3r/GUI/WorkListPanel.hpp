#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <wx/panel.h>
#include <wx/timer.h>

#include <nlohmann/json.hpp>

#include "slic3r/Utils/WorkListPage.hpp"

class wxWebView;
class wxWebViewEvent;

namespace Slic3r {
namespace GUI {

// "Work List" tab (tests/design_work_list_queue.md, PR 3): the hub's print queue as lanes per
// printer or one list (resources/web/orca/worklist.html). The page is fed over the "wx" script
// channel; this panel talks to the hub's loopback /hub/worklist routes (RemoteHub::worklist_call)
// on worker threads. Behind Developer mode (D22). It can list, reorder, edit, hold, remove,
// confirm a plate, pause and add sliced files, and (PR 5) start a job by hand after the confirm
// sheet, hand it off to Bambu Connect, export its file, queue it again or mark it printed.
// Nothing starts by itself.
class WorkListPanel : public wxPanel
{
public:
    explicit WorkListPanel(wxWindow* parent);
    ~WorkListPanel() override;

    bool Show(bool show = true) override;
    void sys_color_changed();

private:
    void OnScriptMessage(wxWebViewEvent& evt);
    void OnPageLoaded(wxWebViewEvent& evt);
    void SetPageActive(bool active, bool force = false);
    void RunPageScript(const std::string& fn, const nlohmann::json& arg);

    void get_list();
    void get_history();
    // One hub call on a worker; the answer goes to window.__worklistDone({action, ok, status, ...})
    // and the list is read again.
    void call(const std::string& action, const std::string& method, const std::string& sub, const nlohmann::json& body);
    void add_files(const std::string& printer_id);
    // A Snapmaker's address on this network: it must answer there, then it is a printer like any other.
    void add_address(const std::string& address);
    // PR 5: the confirm sheet for a Start (the job's own file read back and matched against the
    // printer: RemoteSend::preview_payload), answered with window.__worklistSheet(payload).
    void start_preview(const std::string& job_id, const std::string& printer, const nlohmann::json& overrides);
    // PR 5: Hand off to Bambu Connect / Export a copy of the job's file. Both read the file's
    // place from the hub on a worker, then act on the GUI thread.
    void hand_off(const std::string& job_id, long long rev);
    void export_file(const std::string& job_id);
    // The files' adds on a worker (rev read once, one retry on a stale rev each), then one sentence
    // for the page. `from` names the way in for the log: header, lane or drop.
    void add_paths(const std::vector<std::string>& paths, const std::string& printer_id, const char* from);

    // ---- drop target (PR 4) ----
    // A web view never hands over a dropped file's path, so while files are dragged over the page
    // (the page says so: worklist_drag) a native panel with a file drop target lies over it, and is
    // taken away when the drag leaves it, drops, or the mouse button is up.
    void show_drop_overlay();
    void hide_drop_overlay();
    void on_drop_timer(wxTimerEvent& evt);
public:
    // From the drop target. GUI thread.
    void on_files_dropped(const std::vector<std::string>& paths);
    void on_drop_left() { hide_drop_overlay(); }
private:
    wxPanel*              m_drop { nullptr };
    wxTimer               m_drop_timer;
    long long             m_drop_since_ms { 0 };

    wxWebView*            m_browser { nullptr };
    bool                  m_shown { false };
    bool                  m_active { false };
    std::shared_ptr<bool> m_alive;
    std::shared_ptr<std::atomic<bool>> m_reading;
};

} // namespace GUI
} // namespace Slic3r
