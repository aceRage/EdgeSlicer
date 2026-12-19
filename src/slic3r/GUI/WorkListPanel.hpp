#pragma once

#include <atomic>
#include <memory>
#include <string>

#include <wx/panel.h>

#include <nlohmann/json.hpp>

#include "slic3r/Utils/WorkListPage.hpp"

class wxWebView;
class wxWebViewEvent;

namespace Slic3r {
namespace GUI {

// "Work List" tab (tests/design_work_list_queue.md, PR 3): the hub's print queue as lanes per
// printer or one list (resources/web/orca/worklist.html). The page is fed over the "wx" script
// channel; this panel talks to the hub's loopback /hub/worklist routes (RemoteHub::worklist_call)
// on worker threads. Behind Developer mode until PR 5 (D22). It can list, reorder, edit, hold,
// remove, confirm a plate, pause and add sliced files; it starts nothing.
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

    wxWebView*            m_browser { nullptr };
    bool                  m_shown { false };
    bool                  m_active { false };
    std::shared_ptr<bool> m_alive;
    std::shared_ptr<std::atomic<bool>> m_reading;
};

} // namespace GUI
} // namespace Slic3r
