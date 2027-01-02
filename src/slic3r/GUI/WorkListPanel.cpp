#include "WorkListPanel.hpp"
#include "slic3r/GUI/AgentPicker.hpp"

#include "GUI.hpp"
#include "GcodeArchive.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "format.hpp"
#include "RemoteAccess.hpp"
#include "RemoteHub.hpp"
#include "RemoteSend.hpp"
#include "SnapmakerLan.hpp"
#include "AgentLaunch.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/Utils/BambuConnect.hpp"
#include "slic3r/Utils/WorkListDispatch.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/Utils/HubHomeLogic.hpp"
#include "slic3r/Utils/PrintersMonitor.hpp"
#include "slic3r/Utils/WorkListAdd.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/convert.hpp>
#include <wx/dnd.h>
#include <wx/filedlg.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/utils.h>
#include <wx/webview.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <thread>
#include <vector>

namespace Slic3r {
namespace GUI {

using json = nlohmann::json;
namespace WLP = Slic3r::WorkListPage;

static std::string encode_segment(const std::string& s)
{
    static const char* hexd = "0123456789ABCDEF";
    std::string        out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.') out += (char) c;
        else {
            out += '%';
            out += hexd[c >> 4];
            out += hexd[c & 15];
        }
    }
    return out;
}

static json parse_body(const std::string& body)
{
    const json j = json::parse(body, nullptr, false);
    return j.is_discarded() ? json() : j;
}

static std::string error_of(const std::pair<int, std::string>& res)
{
    const json j = parse_body(res.second);
    if (j.is_object() && j.contains("error") && j["error"].is_string()) return j["error"].get<std::string>();
    return res.first == 0 || res.first == 502 ? _u8L("The phone hub did not answer.") : GUI::format(_u8L("The hub refused (%1%)."), res.first);
}

namespace {
// The overlay's drop target: sliced files dropped on the Work List tab.
class WorkListDropTarget : public wxFileDropTarget
{
public:
    explicit WorkListDropTarget(WorkListPanel* panel) : m_panel(panel) {}
    bool OnDropFiles(wxCoord, wxCoord, const wxArrayString& names) override
    {
        std::vector<std::string> paths;
        for (const wxString& n : names) paths.push_back(into_u8(n));
        WorkListPanel* panel = m_panel;
        // Not inside the OLE drop callback: the adds and the page update run after it returns.
        panel->CallAfter([panel, paths]() { panel->on_files_dropped(paths); });
        return true;
    }
    wxDragResult OnDragOver(wxCoord, wxCoord, wxDragResult) override { return wxDragCopy; }
    void OnLeave() override
    {
        WorkListPanel* panel = m_panel;
        panel->CallAfter([panel]() { panel->on_drop_left(); });
    }

private:
    WorkListPanel* m_panel;
};

long long worklist_drop_now_ms()
{
    return (long long) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
} // namespace

WorkListPanel::WorkListPanel(wxWindow* parent)
    : wxPanel(parent, wxID_ANY, wxDefaultPosition, wxDefaultSize)
    , m_alive(std::make_shared<bool>(true))
    , m_reading(std::make_shared<std::atomic<bool>>(false))
{
    std::string path = std::string("/web/orca/worklist.html?embed=1&theme=") + HubHome::theme_name(wxGetApp().dark_mode());
    if (RemoteHub::no_hub()) path += "&readonly=1";
    m_browser = WebView::CreateWebView(this, wxString::FromUTF8(wxGetApp().page_url(path)));
    if (m_browser == nullptr)
        return;
    WebView::SetReloadOnThemeChange(m_browser, false);
    m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &WorkListPanel::OnScriptMessage, this, m_browser->GetId());
    m_browser->Bind(wxEVT_WEBVIEW_LOADED, &WorkListPanel::OnPageLoaded, this, m_browser->GetId());
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    sizer->Add(m_browser, wxSizerFlags().Expand().Proportion(1));
    SetSizer(sizer);

    // The drop target that lies over the page while files are dragged in (not in the sizer).
    m_drop = new wxPanel(this, wxID_ANY);
    m_drop->Hide();
    auto* text = new wxStaticText(m_drop, wxID_ANY, _L("Drop sliced files (.gcode, .gcode.3mf) to add them to the Work List"),
                                  wxDefaultPosition, wxDefaultSize, wxALIGN_CENTRE_HORIZONTAL);
    auto* dsizer = new wxBoxSizer(wxVERTICAL);
    dsizer->AddStretchSpacer();
    dsizer->Add(text, wxSizerFlags().Center().Border(wxALL, FromDIP(20)));
    dsizer->AddStretchSpacer();
    m_drop->SetSizer(dsizer);
    m_drop->SetDropTarget(new WorkListDropTarget(this));
    m_drop_timer.SetOwner(this);
    Bind(wxEVT_TIMER, &WorkListPanel::on_drop_timer, this, m_drop_timer.GetId());
    Bind(wxEVT_SIZE, [this](wxSizeEvent& e) {
        e.Skip();
        if (m_drop != nullptr && m_drop->IsShown()) m_drop->SetSize(GetClientSize());
    });
}

WorkListPanel::~WorkListPanel()
{
    *m_alive = false;
    m_drop_timer.Stop();
}

void WorkListPanel::show_drop_overlay()
{
    if (m_drop == nullptr || RemoteHub::no_hub())
        return;
    m_drop_since_ms = worklist_drop_now_ms();
    if (m_drop->IsShown())
        return;
    const bool dark = wxGetApp().dark_mode();
    m_drop->SetBackgroundColour(dark ? wxColour("#2f3a44") : wxColour("#e8f1fa"));
    for (wxWindow* c : m_drop->GetChildren()) c->SetForegroundColour(dark ? wxColour("#ffffff") : wxColour("#262e30"));
    m_drop->SetSize(GetClientSize());
    m_drop->Move(0, 0);
    m_drop->Show();
    m_drop->Raise();
    m_drop->Layout();
    m_drop_timer.Start(250);
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: files dragged over the page, drop target shown";
}

void WorkListPanel::hide_drop_overlay()
{
    m_drop_timer.Stop();
    if (m_drop != nullptr && m_drop->IsShown()) m_drop->Hide();
}

void WorkListPanel::on_drop_timer(wxTimerEvent&)
{
    // The drag is over once the mouse button is up (a drop elsewhere, Esc); never longer than a minute.
    const long long age = worklist_drop_now_ms() - m_drop_since_ms;
    if ((age > 400 && !wxGetMouseState().LeftIsDown()) || age > 60000)
        hide_drop_overlay();
}

void WorkListPanel::on_files_dropped(const std::vector<std::string>& paths)
{
    hide_drop_overlay();
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files (drop): " << paths.size() << " file(s)";
    if (paths.empty()) return;
    add_paths(paths, std::string(), "drop");
}

bool WorkListPanel::Show(bool show)
{
    const bool ret = wxPanel::Show(show);
    m_shown        = show;
    SetPageActive(m_shown);
    return ret;
}

void WorkListPanel::OnPageLoaded(wxWebViewEvent& evt)
{
    evt.Skip();
    SetPageActive(m_shown, true);
}

void WorkListPanel::SetPageActive(bool active, bool force)
{
    if (m_browser == nullptr || (active == m_active && !force))
        return;
    m_active = active;
    WebView::RunScript(m_browser, wxString::Format("if (window.__worklistActive) window.__worklistActive(%s);", active ? "true" : "false"));
}

void WorkListPanel::sys_color_changed()
{
    if (m_browser != nullptr)
        WebView::RunScript(m_browser, wxString::FromUTF8(HubHome::theme_script(wxGetApp().dark_mode())));
}

void WorkListPanel::RunPageScript(const std::string& fn, const json& arg)
{
    const std::string js = PrintersMonitor::script_call(fn, arg);
    if (m_browser != nullptr && !js.empty())
        WebView::RunScript(m_browser, wxString::FromUTF8(js));
}

void WorkListPanel::OnScriptMessage(wxWebViewEvent& evt)
{
    if (m_browser == nullptr || !wxGetApp().is_own_page_url(m_browser->GetCurrentURL().ToUTF8().data())) {
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: ignored a message from a page that is not ours";
        return;
    }
    const std::string  raw = evt.GetString().ToUTF8().data();
    const WLP::Message m   = WLP::parse_message(raw);
    switch (m.kind) {
    case WLP::Message::Kind::Get:
        // The page asks once as it loads, at the app's start. To the hub that would be somebody looking at the printers,
        // and it would ask them all. A page that is shown asks again (SetPageActive).
        if (!m_shown) break;
        // The Snapmaker printers on this network, as the phone's list looks for them: while the tab is open.
        if (!RemoteHub::no_hub()) SnapmakerLan::search_in_background();
        get_list();
        break;
    case WLP::Message::Kind::AddAddress: add_address(m.address); break;
    case WLP::Message::Kind::History: get_history(); break;
    case WLP::Message::Kind::Pause: call("pause", "POST", "/pause", json{ { "paused", m.paused } }); break;
    case WLP::Message::Kind::Plate: call("plate", "POST", "/printers/" + encode_segment(m.id) + "/plate_clear", json::object()); break;
    case WLP::Message::Kind::Move: call("move", "POST", "/jobs/" + m.id + "/move", json{ { "rev", m.rev }, { "before", m.before } }); break;
    case WLP::Message::Kind::Remove: call("remove", "POST", "/jobs/" + m.id + "/remove", json{ { "rev", m.rev } }); break;
    case WLP::Message::Kind::Edit: call("edit", "POST", "/jobs/" + m.id, m.body); break;
    case WLP::Message::Kind::AddFiles: {
        // Not inside the web view's message callback: the file picker runs its own modal loop.
        const std::string id = m.id;
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files asked (" << (id.empty() ? "header" : "lane") << ")";
        CallAfter([this, id]() { add_files(id); });
        break;
    }
    case WLP::Message::Kind::Drag: show_drop_overlay(); break;
    case WLP::Message::Kind::StartPreview: start_preview(m.id, m.printer, m.body); break;
    case WLP::Message::Kind::Start: {
        // The hub decides (manual start rules, the click's plate token) and hands the send to this
        // window or another live one; the page hears the hub's word, then follows the list.
        json body            = m.body;
        body["instance_pid"] = (long long) wxGetProcessId();
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: Start asked for job " << m.id;
        call("start", "POST", "/jobs/" + m.id + "/start", body);
        break;
    }
    case WLP::Message::Kind::HandOff: {
        const std::string id  = m.id;
        const long long   rev = m.rev;
        CallAfter([this, id, rev]() { hand_off(id, rev); });
        break;
    }
    case WLP::Message::Kind::Export: {
        const std::string id = m.id;
        CallAfter([this, id]() { export_file(id); });
        break;
    }
    case WLP::Message::Kind::Requeue: call("requeue", "POST", "/jobs/" + m.id + "/requeue", json{ { "rev", m.rev } }); break;
    case WLP::Message::Kind::Printed: call("printed", "POST", "/jobs/" + m.id + "/printed", json{ { "rev", m.rev } }); break;
    // PR 7: the auto-start switch (the page showed the enable warning first), a paused lane, quiet hours.
    case WLP::Message::Kind::Rule:
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: automatic start " << (m.body.value("auto_start", false) ? "on" : "off") << " asked for " << m.id;
        call("rule", "POST", "/printers/" + encode_segment(m.id) + "/rule", m.body);
        break;
    case WLP::Message::Kind::Resume: call("resume", "POST", "/printers/" + encode_segment(m.id) + "/resume", m.body); break;
    case WLP::Message::Kind::Settings: call("settings", "POST", "/settings", m.body); break;
    case WLP::Message::Kind::Invalid:
        if (raw.compare(0, 9, "worklist_") == 0)
            BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: refused message \"" << raw.substr(0, 80) << "\"";
        break;
    }
}

void WorkListPanel::get_list()
{
    // One read at a time; the page asks again on its next tick.
    if (m_reading->exchange(true))
        return;
    std::weak_ptr<bool> alive   = m_alive;
    auto                reading = m_reading;
    std::thread([this, alive, reading]() {
        json payload;
        std::pair<int, std::string> list { 503, "" }, printers { 503, "" };
        try { list = RemoteHub::worklist_call("GET", ""); } catch (...) {}
        try { printers = RemoteHub::hub_printers(); } catch (...) {}
        payload["ok"]        = list.first == 200;
        payload["status"]    = list.first;
        payload["read_only"] = RemoteHub::no_hub();
        if (list.first == 200) payload["list"] = parse_body(list.second);
        else payload["error"] = error_of(list);
        json rows = printers.first == 200 ? parse_body(printers.second) : json();
        // One spelling of each row's model, as the hub compares them (a Bambu code becomes its name).
        if (rows.is_object() && rows.contains("printers") && rows["printers"].is_array())
            for (json& r : rows["printers"]) {
                if (!r.is_object()) continue;
                std::string m = r.contains("model_key") && r["model_key"].is_string() ? r["model_key"].get<std::string>() : std::string();
                if (m.empty() && r.contains("model") && r["model"].is_string()) m = r["model"].get<std::string>();
                r["model_key"] = GcodeArchive::canonical_model(m, GcodeArchive::model_names());
            }
        // The page reads only the Work List's own words for a row (state, plate_offered).
        payload["printers"] = WLP::page_rows(rows.is_object() && rows.contains("printers") ? rows["printers"] : json::array(),
                                             (long long) std::time(nullptr));
        RemoteAccess::post_to_app([this, alive, reading, payload]() {
            *reading = false;
            auto a   = alive.lock();
            if (a && *a) RunPageScript("__worklist", payload);
        });
    }).detach();
}

void WorkListPanel::get_history()
{
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive]() {
        std::pair<int, std::string> res { 503, "" };
        try { res = RemoteHub::worklist_call("GET", "/history"); } catch (...) {}
        json payload = { { "ok", res.first == 200 } };
        if (res.first == 200) payload["history"] = parse_body(res.second);
        else payload["error"] = error_of(res);
        RemoteAccess::post_to_app([this, alive, payload]() {
            auto a = alive.lock();
            if (a && *a) RunPageScript("__worklistHistory", payload);
        });
    }).detach();
}

void WorkListPanel::call(const std::string& action, const std::string& method, const std::string& sub, const json& body)
{
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive, action, method, sub, body]() {
        std::pair<int, std::string> res { 503, "" };
        try { res = RemoteHub::worklist_call(method, sub, body.dump()); } catch (...) {}
        const json b      = parse_body(res.second);
        json       answer = { { "action", action }, { "ok", res.first == 200 }, { "status", res.first } };
        if (res.first != 200) {
            answer["error"] = error_of(res);
            if (b.is_object() && b.contains("code")) answer["code"] = b["code"];
        }
        BOOST_LOG_TRIVIAL(info) << "WorkListPanel: " << action << " -> " << res.first;
        RemoteAccess::post_to_app([this, alive, answer]() {
            auto a = alive.lock();
            if (!a || !*a) return;
            RunPageScript("__worklistDone", answer);
            get_list();
        });
    }).detach();
}

void WorkListPanel::add_address(const std::string& address)
{
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive, address]() {
        json answer = { { "action", "address" }, { "ok", false } };
        if (RemoteHub::no_hub()) {
            answer["error"] = "The Work List belongs to the main EdgeSlicer install; this copy can only show it.";
        } else {
            SnapmakerLan::Device d;
            std::string          error;
            bool                 ok = false;
            try { ok = SnapmakerLan::add(address, 80, d, error); } catch (...) {}
            answer["ok"] = ok;
            if (ok) answer["message"] = "Added " + (d.name.empty() ? d.ip : d.name) + ". It appears here within a few seconds.";
            else answer["error"] = error.empty() ? std::string("The printer could not be added.") : error;
        }
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: printer address entered -> " << (answer["ok"].get<bool>() ? "added" : "refused");
        RemoteAccess::post_to_app([this, alive, answer]() {
            auto a = alive.lock();
            if (!a || !*a) return;
            RunPageScript("__worklistDone", answer);
            get_list();
        });
    }).detach();
}

// ---- PR 5: Start's confirm sheet, Hand off, Export ----------------------------------------------------

// The job's file as the hub keeps it (loopback): {path, name, size, job, target_printer ...}, or an
// error sentence.
static json worklist_payload_info(const std::string& job_id, std::string& error)
{
    std::pair<int, std::string> res { 503, "" };
    try { res = RemoteHub::worklist_call("GET", "/jobs/" + job_id + "/payload"); } catch (...) {}
    const json b = parse_body(res.second);
    if (res.first != 200 || !b.is_object()) {
        error = error_of(res);
        return json();
    }
    return b;
}

void WorkListPanel::start_preview(const std::string& job_id, const std::string& printer_in, const json& overrides)
{
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive, job_id, printer_in, overrides]() {
        json        answer = { { "id", job_id }, { "ok", false } };
        std::string error;
        const json  info = worklist_payload_info(job_id, error);
        if (info.is_object()) {
            const json        job     = info.value("job", json::object());
            const std::string printer = printer_in.empty() ? info.value("target_printer", std::string()) : printer_in;
            answer["printer"]         = printer;
            if (printer.empty()) {
                answer["error"] = "Pick the printer this job should start on.";
            } else {
                const WorkListDispatch::SendPlan plan = WorkListDispatch::send_plan(job, printer, overrides, true);
                RemoteSend::Request req;
                req.plate              = -1;
                req.printer            = printer;
                req.mode               = "print";
                req.name               = plan.name;
                req.mapping            = plan.mapping;
                req.complete_mapping   = !(overrides.is_object() && overrides.contains("mapping"));
                req.ams_mapping        = plan.ams_mapping;
                req.unload_at_end      = plan.unload_at_end;
                req.bed_leveling       = plan.bed_leveling;
                req.flow_cali          = plan.flow_cali;
                req.timelapse          = plan.timelapse;
                req.use_ams            = plan.use_ams;
                req.nozzle_offset_cali = plan.nozzle_offset_cali;
                req.worklist_job       = job_id;
                GcodeArchive::Record payload;
                payload.path = info.value("path", std::string());
                payload.file = info.value("name", std::string());
                payload.size = info.value("size", 0LL);
                payload.json = WorkListDispatch::payload_sidecar(job, printer);
                json                        sheet;
                std::pair<int, std::string> rc(500, "not run");
                try {
                    rc = RemoteSend::preview_payload(req, payload, sheet);
                } catch (const std::exception& e) {
                    rc = { 500, e.what() };
                } catch (...) {}
                if (rc.first == 200) {
                    answer["ok"]    = true;
                    answer["sheet"] = sheet;
                } else {
                    answer["error"] = rc.second.empty() ? std::string("The printer could not be read for this job.") : rc.second;
                    answer["status"] = rc.first;
                }
            }
        } else {
            answer["error"] = error;
        }
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: confirm sheet for job " << job_id << (answer["ok"].get<bool>() ? " ready" : " refused");
        RemoteAccess::post_to_app([this, alive, answer]() {
            auto a = alive.lock();
            if (a && *a) RunPageScript("__worklistSheet", answer);
        });
    }).detach();
}

void WorkListPanel::hand_off(const std::string& job_id, long long rev)
{
    auto done = [this](bool ok, const std::string& text) {
        RunPageScript("__worklistDone", json{ { "action", "handoff" }, { "ok", ok }, { "error", ok ? std::string() : text },
                                              { "message", text } });
    };
    // Agent test mode: the hand-off opens bambu-connect:// in another program (as the plater's own).
    if (Slic3r::AgentTestMode::refuse("Bambu Connect hand-off")) {
        done(false, "Hand off is not available in this test copy.");
        return;
    }
    if (BambuConnect::detect_installed() == BambuConnect::Installed::No) {
        done(false, "Bambu Connect is not installed on this PC. Use Export to save the file instead.");
        return;
    }
    std::string error;
    const json  info = worklist_payload_info(job_id, error);
    if (!info.is_object()) { done(false, error); return; }
    const std::string dir = BambuConnect::prepare_temp_dir();
    if (dir.empty()) { done(false, "Could not create a temporary folder for the file to send to Bambu Connect."); return; }
    const std::string display = BambuConnect::display_name_for(info.value("name", std::string("job.gcode.3mf")));
    const boost::filesystem::path src = boost::filesystem::path(boost::nowide::widen(info.value("path", std::string())));
    const boost::filesystem::path dst = boost::filesystem::path(boost::nowide::widen(dir)) /
                                        boost::filesystem::path(boost::nowide::widen(BambuConnect::temp_file_name_for(display)));
    boost::system::error_code ec;
    boost::filesystem::copy_file(src, dst, boost::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { done(false, "The job's file could not be copied for Bambu Connect."); return; }
    const std::string url = BambuConnect::build_import_url(boost::nowide::narrow(dst.wstring()), display);
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: hand off job " << job_id << " to Bambu Connect, url length " << url.size();
    if (!launch_default_browser(wxString::FromUTF8(url), wxBROWSER_NOBUSYCURSOR)) {
        done(false, "Bambu Connect could not be opened.");
        return;
    }
    // Given away: the job leaves the list for History (we cannot follow it).
    call("handoff", "POST", "/jobs/" + job_id + "/handoff", json{ { "rev", rev } });
}

void WorkListPanel::export_file(const std::string& job_id)
{
    auto done = [this](bool ok, const std::string& text) {
        RunPageScript("__worklistDone", json{ { "action", "export" }, { "ok", ok }, { "error", ok ? std::string() : text },
                                              { "message", text } });
    };
    std::string error;
    const json  info = worklist_payload_info(job_id, error);
    if (!info.is_object()) { done(false, error); return; }
    const std::string name = info.value("name", std::string("job.gcode"));
    const bool        three = boost::algorithm::iends_with(name, ".gcode.3mf");
    wxFileDialog dlg(this, _L("Export the job's file"), wxEmptyString, wxString::FromUTF8(name),
                     three ? wxString("G-code 3MF (*.gcode.3mf)|*.gcode.3mf") : wxString("G-code (*.gcode)|*.gcode"),
                     wxFD_SAVE | wxFD_OVERWRITE_PROMPT);
    if (dlg.ShowModal() != wxID_OK) { done(false, "Export cancelled."); return; }
    boost::system::error_code ec;
    boost::filesystem::copy_file(boost::filesystem::path(boost::nowide::widen(info.value("path", std::string()))),
                                 boost::filesystem::path(dlg.GetPath().ToStdWstring()), boost::filesystem::copy_options::overwrite_existing, ec);
    if (ec) { done(false, "The file could not be written: " + ec.message()); return; }
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: exported job " << job_id;
    done(true, "Exported " + into_u8(dlg.GetFilename()) + ". The job stays in the list until you remove it.");
}

void WorkListPanel::add_files(const std::string& printer_id)
{
    // Every way out of here ends in a sentence on the page (__worklistDone with a message) and in a
    // warning-level log line: the GUI log keeps warnings only, and an add that "did nothing" has to
    // be told apart afterwards (picker cancelled or closed at once, files refused).
    const char* from = printer_id.empty() ? "header" : "lane";
    if (RemoteHub::no_hub()) {
        add_paths({}, printer_id, from); // the read-only sentence
        return;
    }
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files (" << from << "): opening the file picker";
    wxFileDialog dlg(this, _L("Add sliced files to the Work List"), wxEmptyString, wxEmptyString,
                     _L("Sliced files") + " (*.gcode;*.gcode.3mf)|*.gcode;*.gcode.3mf", wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
    const auto      t0     = std::chrono::steady_clock::now();
    const int       answer = dlg.ShowModal();
    const long long ms     = (long long) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    wxArrayString   picked;
    if (answer == wxID_OK)
        AgentPicker::picked_paths(dlg, picked);
    std::vector<std::string> paths;
    for (const wxString& p : picked) paths.push_back(into_u8(p));
    BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files (" << from << "): picker " << (answer == wxID_OK ? "OK" : "cancelled") << " after " << ms
                               << " ms, " << paths.size() << " file(s)";
    if (paths.empty()) {
        RunPageScript("__worklistDone", WLP::add_outcome(0, 0, 0, std::string(), true));
        return;
    }
    add_paths(paths, printer_id, from);
}

void WorkListPanel::add_paths(const std::vector<std::string>& paths, const std::string& printer_id, const char* from)
{
    if (RemoteHub::no_hub()) {
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files (" << from << "): refused, this copy does not own the hub";
        json a = WLP::add_outcome(0, std::max<size_t>(paths.size(), 1), 0, _u8L("The Work List belongs to the main EdgeSlicer install; this copy can only show it."), false);
        a["code"] = "read_only";
        RunPageScript("__worklistDone", a);
        return;
    }
    std::weak_ptr<bool> alive = m_alive;
    std::thread([this, alive, paths, printer_id, from]() {
        int         added = 0, skipped = 0;
        std::string first_error;
        const WorkListAdd::Call hub = [](const std::string& method, const std::string& sub, const std::string& body) {
            return RemoteHub::worklist_call(method, sub, body);
        };
        long long rev = WorkListAdd::read_rev(hub);
        for (const std::string& path : paths) {
            if (rev < 0) {
                first_error = _u8L("The phone hub did not answer.");
                break;
            }
            WLP::FileMeta meta = WLP::read_file_meta(path);
            WLP::check_amounts(meta, path);
            // A file whose model is not known can only go to one named printer (design 7.2).
            if (printer_id.empty() && meta.printer_model.empty()) {
                ++skipped;
                if (first_error.empty())
                    first_error = _u8L("The printer model of a file could not be read; add it from a printer's lane instead.");
                continue;
            }
            const auto res = WorkListAdd::post_job(hub, [&](long long r) { return WLP::add_body(path, meta, printer_id, r); }, rev);
            if (res.first == 200) ++added;
            else if (first_error.empty()) first_error = error_of(res);
        }
        BOOST_LOG_TRIVIAL(warning) << "WorkListPanel: add files (" << from << "): added " << added << " of " << paths.size() << " file(s), "
                                   << skipped << " without a model" << (first_error.empty() ? "" : ", first refusal: ") << first_error;
        const json answer = WLP::add_outcome(added, paths.size(), skipped, first_error, false);
        RemoteAccess::post_to_app([this, alive, answer]() {
            auto a = alive.lock();
            if (!a || !*a) return;
            RunPageScript("__worklistDone", answer);
            get_list();
        });
    }).detach();
}

} // namespace GUI
} // namespace Slic3r
