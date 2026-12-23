#ifndef slic3r_GUI_SkipObjectsDialog_hpp_
#define slic3r_GUI_SkipObjectsDialog_hpp_

// Skip objects P3: the desktop's Skip objects window, and the helper that keeps a Device tab button's
// state (enabled, or disabled with the phone's reason as its tooltip).
//
// The window and the phone share their calls: the list is RemoteControl::objects() (GET
// /api/printers/{id}/objects), the skip is the control route's action=skip_objects
// (RemoteAccess::monitor_skip_objects, the phone's form, checks and job), and a button's state is the
// skip_objects of the printer's /api/printers row (RemoteControl::skip_row / bambu_skip_row). All of
// them run on worker threads: a Moonraker printer is read over HTTP and a Bambu job's skip index or
// archive from disk, never on the GUI thread; whatever needs a MachineObject is asked on the GUI thread
// by those calls themselves. The rules (hit test, selection, answers) are SkipObjectsDesk.hpp.

#include "GUI_Utils.hpp"
#include "SkipObjectsDesk.hpp"

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <wx/string.h>

class Button;
class Label;
class wxScrolledWindow;
class wxBoxSizer;

namespace Slic3r { namespace GUI {

class SkipObjectsCanvas;

// The hub's wording translated when the catalog has it (the messages SkipObjects.hpp defines are
// marked for translation in SkipObjectsDialog.cpp), else as the hub wrote it.
wxString skip_objects_text(const std::string& english);

namespace SkipObjects { namespace Desk { namespace Sample {
struct Options;
}}} // namespace SkipObjects::Desk::Sample

// Where the window reads the list and sends a skip. Empty (the default): the printer itself, through the
// calls the phone uses. A sample (skip_objects_sample_source) answers from memory instead. Each function
// runs on a worker thread.
struct SkipObjectsSource
{
    std::function<SkipObjects::Desk::View()>                                        read;
    std::function<SkipObjects::Desk::SendAnswer(const std::vector<std::string>& ids)> skip;
    std::function<SkipObjects::Desk::JobAnswer(int job)>                             job;
    wxString                                                                       title; // empty: "Skip objects"
};

// A sample plate (SkipObjectsSample.hpp), for looking at the window without a printer: nothing is sent
// anywhere, a skip marks the objects in this source's own plate after a short delay, and the title says
// it is a sample. Each call makes a new plate.
SkipObjectsSource skip_objects_sample_source(const SkipObjects::Desk::Sample::Options& options);

class SkipObjectsDialog : public DPIDialog
{
public:
    // `printer` is the hub id: a Bambu dev_id, "host", "connect" or "sm:<id>". `source` empty: the printer.
    SkipObjectsDialog(wxWindow* parent, const std::string& printer, const wxString& printer_name,
                      SkipObjectsSource source = SkipObjectsSource());
    ~SkipObjectsDialog() override;

    // From the canvas: the object at `index` was clicked.
    void on_pick(int index);

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;
    void on_sys_color_changed() override;

private:
    struct Session; // shared with the worker threads

    void load();                                   // reads the list (worker)
    void on_loaded(SkipObjects::Desk::View view);  // GUI thread
    void on_skip();
    void on_sent(const SkipObjects::Desk::SendAnswer& a);
    void on_job_done(bool ok, const std::string& message);
    void follow_job(int job);
    void rebuild_list();
    void update_state();
    void set_status(const wxString& text, bool warn);
    void set_busy(bool busy, const wxString& text);

    std::string                    m_printer;
    wxString                       m_printer_name;
    SkipObjectsSource              m_source;
    std::shared_ptr<Session>       m_session;
    SkipObjects::Desk::View        m_view;
    SkipObjects::Desk::Selection   m_selection;
    bool                           m_loaded { false };
    bool                           m_busy { false };
    wxString                       m_after; // what the last skip came to, shown until the next action

    ::Label*                       m_title { nullptr };
    ::Label*                       m_status { nullptr };
    SkipObjectsCanvas*             m_canvas { nullptr };
    wxScrolledWindow*              m_list { nullptr };
    wxBoxSizer*                    m_list_sizer { nullptr };
    std::vector<wxWindow*>         m_checks;    // one ::CheckBox per item, in the view's order
    ::Button*                      m_btn_refresh { nullptr };
    ::Button*                      m_btn_skip { nullptr };
    ::Button*                      m_btn_close { nullptr };
};

// Keeps a Device tab button's state: asks the printer's row skip_objects on a worker thread, at most
// once at a time, again when what it depends on (`key`) changed or `period_ms` went by, and hands the
// answer to `apply` on the GUI thread - only while that key is still the current one.
class SkipObjectsWatch
{
public:
    using Apply = std::function<void(const std::string& key, const SkipObjects::Desk::ButtonState& state)>;
    // Worker thread: the hub id the row is for, and the row's skip_objects.
    using Work  = std::function<std::pair<std::string, nlohmann::json>()>;
    explicit SkipObjectsWatch(Apply apply, long long period_ms = 10000);
    ~SkipObjectsWatch();
    SkipObjectsWatch(const SkipObjectsWatch&)            = delete;
    SkipObjectsWatch& operator=(const SkipObjectsWatch&) = delete;

    // GUI thread. Any printer: `work` runs on the worker when it is due.
    void poll(const std::string& key, Work work);
    // GUI thread. A Bambu printer: the push just read off its MachineObject (RemoteControl::bambu_skip_push);
    // the key is SkipObjects::Desk::push_key, the row RemoteControl::bambu_skip_row.
    void poll_bambu(const SkipObjects::Bambu::Push& push);
    // GUI thread. A printer by its hub id; the row RemoteControl::skip_row.
    void poll_printer(const std::string& printer);
    // The next poll asks again whatever changed (after the window closed, a skip may have gone out).
    void invalidate() { m_throttle = SkipObjects::Desk::Throttle(); }
    // Nothing asked about: a late answer is dropped.
    void clear() { m_current->clear(); invalidate(); }

private:
    Apply                              m_apply;
    long long                          m_period_ms;
    SkipObjects::Desk::Throttle        m_throttle;
    std::shared_ptr<std::string>       m_current { std::make_shared<std::string>() }; // the key asked about now
    std::shared_ptr<bool>              m_alive { std::make_shared<bool>(true) };
    std::shared_ptr<std::atomic<bool>> m_busy { std::make_shared<std::atomic<bool>>(false) };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_SkipObjectsDialog_hpp_
