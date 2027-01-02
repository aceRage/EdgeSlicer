#include "RemoteAccess.hpp"
#include "libslic3r/ConsistentLayerTime.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include "DeviceManager.hpp"
#include "GcodeArchive.hpp"
#include "GLCanvas3D.hpp"
#include "GLToolbar.hpp"
#include "GUI_App.hpp"
#include "GUI_ObjectList.hpp"
#include "HMS.hpp"
#include "MainFrame.hpp"
#include "PartPlate.hpp"
#include "PlateSettingsDialog.hpp"
#include "Plater.hpp"
#include "OptionsGroup.hpp"
#include "PresetComboBoxes.hpp"
#include "FavoriteFilamentsUI.hpp"
#include "RemoteControl.hpp"
#include "RemoteEvents.hpp"
#include "RemoteHub.hpp"
#include "slic3r/Utils/PrintersMonitor.hpp" // apply_aliases (Printers tab "Rename"), removal_plan
#include "PrinterRowsBridge.hpp"            // the removal executors
#include "RemotePaintV1.hpp"
#include "RemoteSend.hpp"
#include "WorkListAddPlate.hpp"
#include "slic3r/Utils/WorkListDispatch.hpp"
#include "slic3r/Utils/WorkListDispatcher.hpp"
#include "slic3r/Utils/WorkList.hpp"
#include "RemoteSliceV1.hpp"
#include "LibVGCode/LibVGCodeWrapper.hpp"
#include <boost/format.hpp>
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/CostOverrides.hpp"
#include "libslic3r/CostPricing.hpp"
#include "RemoteSnapmaker.hpp"
#include "RemoteTimelapse.hpp"
#include "PrinterTimelapse.hpp"
#include "SnapmakerCloudRoute.hpp"
#include "SnapmakerLan.hpp"
#include "U1AccountRows.hpp"
#include "Selection.hpp"
#include "Tab.hpp"
#include "IMSlider.hpp"
#include <cmath>
#include <set>
#include <cfloat>
#include <climits>
#include <cmath>
#include "libslic3r/FilamentColorLibrary.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/Thumbnails.hpp"
#include "libslic3r/InfillVibration.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PlateBedTypes.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/GCode/WipeTowerEstimate.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r/ZipOpen.hpp"
#include "slic3r/Utils/ElegooSdcpMonitor.hpp"
#include "slic3r/Utils/ElegooCc2Monitor.hpp"
#include "slic3r/Utils/LoopbackAcceptLoop.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iterator>
#include <chrono>
#include <ctime>
#include <future>
#include <memory>
#include <sstream>
#include <thread>

#include <wx/utils.h>
#include <wx/modalhook.h>
#include <boost/core/demangle.hpp>
#include <typeinfo>
#include <wx/msgdlg.h>
#include <wx/timer.h>
#include <wx/thread.h>

namespace Slic3r {
namespace GUI {

namespace asio = boost::asio;
namespace fs   = boost::filesystem;
using tcp      = asio::ip::tcp;

// ---------------------------------------------------------------- helpers ----

// A receive deadline on a blocking socket: a peer that stops talking mid-request fails the read
// instead of parking this connection's detached thread for ever.
static void set_read_timeout(tcp::socket& s, int seconds)
{
    if (!s.is_open()) return;
#ifdef _WIN32
    DWORD ms = (DWORD) seconds * 1000;
    ::setsockopt(s.native_handle(), SOL_SOCKET, SO_RCVTIMEO, (const char*) &ms, sizeof(ms));
#else
    struct timeval tv { seconds, 0 };
    ::setsockopt(s.native_handle(), SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif
}

static std::string percent_decode(const std::string& s)
{
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() && std::isxdigit((unsigned char) s[i + 1]) && std::isxdigit((unsigned char) s[i + 2])) {
            out += (char) std::stoi(s.substr(i + 1, 2), nullptr, 16);
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

static std::string query_param(const std::string& query, const std::string& key)
{
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        std::string kv = query.substr(pos, amp - pos);
        size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.substr(0, eq) == key)
            return percent_decode(kv.substr(eq + 1));
        pos = amp + 1;
    }
    return "";
}

std::string RemoteAccessForm::value(const std::string& form, const std::string& key) { return query_param(form, key); }

// Whether `key` is in the query at all ("options=" names none, a missing key names the default).
static bool query_has_param(const std::string& query, const std::string& key)
{
    size_t pos = 0;
    while (pos <= query.size()) {
        size_t amp = query.find('&', pos);
        if (amp == std::string::npos) amp = query.size();
        const std::string kv = query.substr(pos, amp - pos);
        if (kv.substr(0, kv.find('=')) == key) return true;
        pos = amp + 1;
    }
    return false;
}

static void write_all(tcp::socket& s, const std::string& data)
{
    asio::write(s, asio::buffer(data));
}

static void respond(tcp::socket& s, const char* status, const std::string& type, const std::string& body,
                    const std::string& extra_headers = "")
{
    std::ostringstream o;
    // Every answer is no-store unless the route chose its own caching (slice_v1: the plate images
    // and the plate result carry Cache-Control + ETag).
    const bool own_cache = extra_headers.find("Cache-Control:") != std::string::npos;
    o << "HTTP/1.1 " << status << "\r\n"
      << "Content-Type: " << type << "\r\n"
      << "Content-Length: " << body.size() << "\r\n"
      << (own_cache ? "" : "Cache-Control: no-store\r\n")
      << extra_headers
      << "Connection: close\r\n\r\n"
      << body;
    write_all(s, o.str());
}

// Run fn on the GUI thread and wait for it (Plater, plates and devices are GUI-thread only).
// Returns false on timeout — e.g. a modal dialog is blocking the app — and fn may still run
// later, so callers only capture shared state.
static int s_auto_confirm_depth = 0; // GUI thread only
bool RemoteAccess::auto_confirm() { return s_auto_confirm_depth > 0; }
RemoteAccess::AutoConfirmScope::AutoConfirmScope() { ++s_auto_confirm_depth; }
RemoteAccess::AutoConfirmScope::~AutoConfirmScope() { --s_auto_confirm_depth; }

// Work List PR 8b: the deny scope (RemoteAccess.hpp, DenyDialogsHere).
static int                   s_deny_depth = 0;   // GUI thread only
static thread_local int      t_deny_requests = 0; // on the worker thread that asked
static std::atomic<unsigned> s_dialogs_denied { 0 };
RemoteAccess::DenyDialogsHere::DenyDialogsHere() { ++t_deny_requests; }
RemoteAccess::DenyDialogsHere::~DenyDialogsHere() { --t_deny_requests; }
bool     RemoteAccess::deny_dialogs() { return s_deny_depth > 0; }
unsigned RemoteAccess::dialogs_denied() { return s_dialogs_denied.load(); }
void     RemoteAccess::note_dialog_denied()
{
    ++s_dialogs_denied;
    BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: a question came up during a Work List automatic start; not shown, answered with "
                                  "its do-nothing button";
}
struct WlAutoDenyScope
{
    WlAutoDenyScope() { ++s_deny_depth; }
    ~WlAutoDenyScope() { --s_deny_depth; }
};

bool RemoteAccess::dispatcher_marker()
{
    static const bool on = []() {
        const char* v = std::getenv(WorkListDispatcher::ENV);
        return v != nullptr && std::string(v) == "1";
    }();
    return on;
}

bool RemoteAccess::is_dispatcher() { return dispatcher_marker() && hidden(); }

void RemoteAccess::dispatcher_self_check()
{
    if (!dispatcher_marker()) return;
    static const long long started = (long long) std::time(nullptr);
    static long long       last    = 0;
    static bool            asked   = false;
    const long long        now     = (long long) std::time(nullptr);
    if (asked || now - last < 30) return;
    last = now;
    bool sending, hidden_now, project;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sending    = m_send_running;
        hidden_now = m_hidden;
        project    = !m_path.empty();
    }
    if (!WorkListDispatcher::self_should_quit(now - started, sending, hidden_now, project)) return;
    asked = true;
    BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List hidden dispatcher ran " << (now - started)
                               << " s, past its own limit; quitting (nothing is being sent)";
    wxGetApp().CallAfter([]() {
        if (wxGetApp().mainframe) wxGetApp().mainframe->request_quit(true);
    });
}

RemoteAccess::Mode RemoteAccess::dialog_mode()
{
    // Work List PR 8b: nothing approves a question during an automatic start, whatever else holds.
    // Every site that asks is about to show or answer something: count it (the executor refuses then).
    if (s_deny_depth > 0) {
        note_dialog_denied();
        return Mode::Background;
    }
    // Work List PR 10: the hidden dispatcher answers nothing with Yes, ever (no Request mode, no agent
    // test mode's open dialog that nobody would close).
    if (RemoteAccess::get().is_dispatcher()) return Mode::Background;
    // MCP port: in agent test mode nothing answers a dialog on its own, not even one a phone-style
    // request opens. The dialog stays open, the MCP modal tracker lists it (app_state.dialogs) and the
    // agent decides. An answered dialog would also get no Exit on the tracker's hook, which would then
    // keep it for ever (tests/design_orca_mcp_port.md, section 11.3).
    if (Slic3r::AgentTestMode::enabled()) return Mode::Interactive;
    if (s_auto_confirm_depth > 0) return Mode::Request;
    if (RemoteAccess::get().hidden()) return Mode::Background;
    return Mode::Interactive;
}

static int s_no_arrangement_dialog_depth = 0; // GUI thread only
RemoteAccess::NoArrangementDialogScope::NoArrangementDialogScope() { ++s_no_arrangement_dialog_depth; }
RemoteAccess::NoArrangementDialogScope::~NoArrangementDialogScope() { --s_no_arrangement_dialog_depth; }

bool RemoteAccess::asks_for_arrangement()
{
    if (s_no_arrangement_dialog_depth > 0 && Slic3r::AgentTestMode::enabled())
        return false;
    return dialog_mode() == Mode::Interactive;
}

static long long now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

namespace {

// Modals we let through (Interactive) that are up right now. GUI thread only.
int g_modal_depth = 0;

// Dialogs whose affirmative answer destroys work, needs typed input, or takes the instance
// down. Matched on the wx class name (wxClassInfo), so no translated text is involved.
struct ClassRule { const char* cls; int answer; bool human; };
static const ClassRule k_class_rules[] = {
    // needs typed input or a chosen path -> cancel and ask for a person
    { "wxFileDialog",            wxID_CANCEL, true }, { "wxDirDialog",           wxID_CANCEL, true },
    { "wxTextEntryDialog",       wxID_CANCEL, true }, { "wxColourDialog",        wxID_CANCEL, true },
    { "wxFontDialog",            wxID_CANCEL, true }, { "wxPasswordEntryDialog", wxID_CANCEL, true },
    { "SavePresetDialog",        wxID_CANCEL, true }, { "GuideFrame",            wxID_CANCEL, true },
    { "InputIpAddressDialog",    wxID_CANCEL, true }, { "PingCodeBindDialog",    wxID_CANCEL, true },
    { "BindMachineDialog",       wxID_CANCEL, true }, { "UnBindMachineDialog",   wxID_CANCEL, true },
    { "EditDevNameDialog",       wxID_CANCEL, true }, { "MsgDataIncompatible",   wxID_CANCEL, true },
    // destructive or takes the app down -> decline quietly
    { "DeleteConfirmDialog",     wxID_CANCEL, false }, { "DownloadDialog",       wxID_CANCEL, false },
    { "DownloadProgressDialog",  wxID_CANCEL, false }, { "UpdateVersionDialog",  wxID_CANCEL, false },
    { "UpdatePluginDialog",      wxID_CANCEL, false }, { "MsgUpdateConfig",      wxID_CANCEL, false },
    { "MsgUpdateSlic3r",         wxID_CANCEL, false },
    // print / calibration: never start a print unattended
    { "SelectMachineDialog",     wxID_CANCEL, false }, { "SendToPrinterDialog",  wxID_CANCEL, false },
    { "SendMultiMachinePage",    wxID_CANCEL, false }, { "ConfirmBeforeSendDialog", wxID_CANCEL, false },
    { "PrintHostSendDialog",     wxID_CANCEL, false }, { "CaliHistoryDialog",    wxID_CANCEL, false },
    // colour import (OBJ / glTF): its OK handler is what fills the filament ids, so a returned OK
    // without a click imports without colour anyway; say so instead of pretending to agree
    { "ObjColorDialog",          wxID_CANCEL, false },
    // Confirm's button id is wxID_APPLY but EndModal is wxID_OK. The hook returns
    // ShowModal's result (it does not click the button), so wxID_OK is the
    // apply-equivalent that lets confirm_grouping_before_slice proceed.
    { "FilamentGroupDialog",     wxID_OK,     false },
};

static bool has_btn(wxDialog* d, int id) { return d->FindWindow(id) != nullptr; }

// The dialog's own class name. wx RTTI only knows classes declared with wxDECLARE_CLASS, which
// none of the fork's dialogs are: through it every one of them reports "wxDialog" and no rule
// above could ever match. The C++ type is always right; wx's name is the fallback for wx's own
// dialogs on toolchains whose demangler gives nothing usable.
static std::string dialog_class_name(wxDialog* dlg)
{
    std::string name = boost::core::demangle(typeid(*dlg).name()); // e.g. "class Slic3r::GUI::SelectMachineDialog"
    const size_t colons = name.rfind("::");
    if (colons != std::string::npos) name = name.substr(colons + 2);
    for (const char* prefix : { "class ", "struct " })
        if (name.compare(0, std::strlen(prefix), prefix) == 0) name = name.substr(std::strlen(prefix));
    while (!name.empty() && !(Slic3r::is_ascii_alnum((unsigned char) name.back()) || name.back() == '_')) name.pop_back();
    if (name.empty() || !(Slic3r::is_ascii_alpha((unsigned char) name[0]) || name[0] == '_'))
        name = dlg->GetClassInfo() ? std::string(wxString(dlg->GetClassInfo()->GetClassName()).ToUTF8().data()) : std::string("wxDialog");
    return name;
}

static long style_of(wxDialog* d)
{
    if (auto* m = dynamic_cast<wxMessageDialogBase*>(d)) return m->GetMessageDialogStyle();
    long s = 0; // the fork's MsgDialog builds real child buttons with these ids
    if (has_btn(d, wxID_OK))     s |= wxOK;
    if (has_btn(d, wxID_YES))    s |= wxYES;
    if (has_btn(d, wxID_NO))     s |= wxNO;
    if (has_btn(d, wxID_CANCEL)) s |= wxCANCEL;
    // DialogButtons "Confirm" is wxID_APPLY; treat it as the affirmative OK so a
    // missed class rule in Request mode still returns wxID_OK, not Cancel.
    if (has_btn(d, wxID_APPLY))  s |= wxOK;
    return s;
}

// affirmative: the phone asked for this, carry it out. Otherwise: do nothing.
static int default_answer(long s, bool affirmative)
{
    if (affirmative) {
        if (s & wxYES) return wxID_YES;
        if (s & wxOK)  return wxID_OK;
    } else {
        if (s & wxNO)     return wxID_NO;
        if (s & wxCANCEL) return wxID_CANCEL;
        if (s & wxOK)     return wxID_OK; // a pure acknowledgement
    }
    if (s & wxCANCEL) return wxID_CANCEL;
    if (s & wxNO)     return wxID_NO;
    if (s & wxOK)     return wxID_OK;
    return wxID_CANCEL;
}

static const char* answer_name(int id)
{
    switch (id) {
    case wxID_YES:   return "yes";
    case wxID_NO:    return "no";
    case wxID_OK:    return "ok";
    case wxID_APPLY: return "ok";
    default:         return "cancel";
    }
}

class DialogPolicyHook : public wxModalDialogHook
{
protected:
    int Enter(wxDialog* dlg) override
    {
        const RemoteAccess::Mode mode = RemoteAccess::dialog_mode();
        if (mode == RemoteAccess::Mode::Interactive) {
            ++g_modal_depth; // somebody is looking; let it show
            return wxID_NONE;
        }
        const std::string cls   = dialog_class_name(dlg);
        const std::string title = dlg->GetTitle().ToUTF8().data();
        const ClassRule*  rule  = nullptr;
        for (const ClassRule& r : k_class_rules)
            if (cls == r.cls) { rule = &r; break; }
        const bool affirmative = mode == RemoteAccess::Mode::Request;
        // Work List PR 8b: inside an automatic start no class rule approves anything either.
        const bool denied = RemoteAccess::deny_dialogs(); // counted by dialog_mode() above
        const int  answer      = rule && !denied ? rule->answer : default_answer(style_of(dlg), denied ? false : affirmative);
        RemoteAccess::get().note_attention(cls + (title.empty() ? "" : " \"" + title + "\""), answer_name(answer));
        BOOST_LOG_TRIVIAL(warning) << "hidden-mode dialog answered " << answer_name(answer) << ": " << cls << " \"" << title << "\"";
        if (rule && rule->human)
            RemoteAccess::get().raise_attention(cls + " needs someone at the PC", "manual");
        return answer; // ShowModal() returns this without showing anything
    }
    void Exit(wxDialog*) override
    {
        if (g_modal_depth > 0) --g_modal_depth;
    }
};
static DialogPolicyHook s_dialog_hook;

// Every second on the GUI thread: proves the loop is pumping and reports let-through modals.
class GuiHeartbeat : public wxTimer
{
public:
    void Notify() override
    {
        // The dialog policy, the LAN reconnect and the event watcher all reach into the devices and
        // the main window; none of that may run once it has started closing (it keeps ticking
        // until GUI_App::OnExit stops it).
        if (RemoteAccess::gui_closing())
            return;
        RemoteAccess::get().heartbeat_review(g_modal_depth);
        // Work List PR 10: a hidden dispatcher's own time limit.
        try {
            RemoteAccess::get().dispatcher_self_check();
        } catch (...) {}
        // The LAN reconnect tick rides here too. A LAN-mode Bambu printer's MQTT session used to be
        // re-established only by MonitorPanel::update, and only with a Bambu cloud login - so with
        // no account a dropped session stayed dropped until the user left the Device tab and came
        // back. The panel is lazily built now and the hidden instance never opens it, so the retry
        // belongs on a tick that always runs. Cheap: a map lookup per selected LAN printer.
        if (DeviceManager* dm = wxGetApp().getDeviceManager()) {
            try {
                dm->lan_reconnect_tick();
            } catch (...) {}
            // And a cloud printer that has never reported its AMS / spools is asked to, so the
            // phone's printer screen has a filament list for it (DeviceManager::full_report_tick).
            // And every online cloud printer is subscribed, so it reports at all: the plug-in only
            // listens to the selected one by itself (DeviceManager::cloud_watch_tick). Before
            // full_report_tick, whose pushall is only heard once the printer is subscribed.
            try {
                dm->cloud_watch_tick();
            } catch (...) {}
            try {
                dm->full_report_tick();
            } catch (...) {}
            // And every LAN printer besides the selected one gets a session of its own to report
            // over, when the plug-in can do that (DeviceManager::lan_watch_tick).
            try {
                dm->lan_watch_tick();
            } catch (...) {}
        }
        // The printer event watcher rides on this tick: it needs the GUI thread for the Bambu
        // MachineObjects anyway, and it polls at its own, slower rate (RemoteEvents.cpp).
        RemoteEvents::heartbeat();
    }
};
static GuiHeartbeat* s_heartbeat = nullptr;

} // namespace

void RemoteAccess::install_dialog_policy() { s_dialog_hook.Register(); }

void RemoteAccess::show_window(const std::string& reason)
{
    // Showcase S5: a --showcase-render job has nobody in front of it and never shows a window.
    if (GUI_App::showcase_render_mode()) {
        BOOST_LOG_TRIVIAL(warning) << "showcase-render: a window was asked for (" << reason << "), not shown";
        return;
    }
    // MCP port: a test copy never raises itself or takes the focus; the launcher keeps it on a desktop of
    // its own, and this holds for a copy started any other way too.
    if (Slic3r::AgentTestMode::refuse("showing and raising the main window"))
        return;
    auto show = [reason]() {
        MainFrame* mf = wxGetApp().mainframe;
        if (mf == nullptr) return;
        if (mf->IsIconized()) mf->Iconize(false);
        mf->Show(true);
        mf->Raise();
        RemoteAccess::get().set_hidden(!mf->IsShown());
        RemoteAccess::get().note_attention("window shown: " + reason, "shown");
    };
    if (wxThread::IsMain()) { if (!gui_closing()) show(); }
    else post_to_main(show);
}

void RemoteAccess::note_attention(const std::string& dialog, const std::string& answered)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_attention.push_back({ (long long) std::time(nullptr), dialog, answered });
    if (m_attention.size() > 50) m_attention.pop_front();
}

void RemoteAccess::raise_attention(const std::string& reason, const char* kind)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_needs_attention && m_attention_reason == reason) return;
        m_needs_attention  = true;
        m_attention_reason = reason;
        m_attention_kind   = kind;
        m_attention_since  = (long long) std::time(nullptr);
        m_requests_done    = 0;
        if (m_on) write_instance_file();
    }
    BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: needs attention (" << kind << "): " << reason;
    // Work List PR 10: the hidden dispatcher never puts a window on the desktop; the hub sees the
    // attention in its instance file and asks it to quit.
    if (dispatcher_marker() && hidden()) {
        BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: hidden dispatcher: the window is not shown; the hub will stop this instance";
        return;
    }
    if (hidden())
        show_window(reason);
}

void RemoteAccess::clear_attention(const char* why)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_needs_attention) return;
    m_needs_attention = false;
    m_attention_reason.clear();
    m_attention_kind.clear();
    if (m_on) write_instance_file();
    BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: attention cleared (" << why << ")";
}

bool RemoteAccess::needs_attention(std::string* reason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (reason) *reason = m_attention_reason;
    return m_needs_attention;
}

void RemoteAccess::note_gui_tick(int modal_depth)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_gui_tick_ms = now_ms();
    m_modal_depth = modal_depth;
}

long long RemoteAccess::gui_stall_ms()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_gui_tick_ms ? now_ms() - m_gui_tick_ms : 0;
}

void RemoteAccess::note_request_done()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ++m_requests_done;
}

void RemoteAccess::heartbeat_review(int modal_depth)
{
    note_gui_tick(modal_depth);
    std::string kind;
    bool        needs;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        kind  = m_attention_kind;
        needs = m_needs_attention;
    }
    if (modal_depth > 0 && hidden())
        raise_attention("a dialog on the PC is waiting for an answer", "dialog");
    else if (needs && kind == "dialog" && modal_depth == 0)
        clear_attention("the dialog is gone");
    else if (needs && kind == "timeout") {
        bool done;
        { std::lock_guard<std::mutex> lock(m_mutex); done = m_requests_done > 0; }
        if (done) clear_attention("a later request completed");
    }
}

// Never destroyed: request threads may still ask it something while the process exits.
static MainThreadGate& gui_gate()
{
    static MainThreadGate* gate = new MainThreadGate();
    return *gate;
}
// Closed only when the app quits (never reopened): the wxApp that CallAfter needs is about to go.
static MainThreadGate& app_gate()
{
    static MainThreadGate* gate = new MainThreadGate();
    return *gate;
}

static void post_via_wx(std::function<void()> f) { wxGetApp().CallAfter(std::move(f)); }

MainCallResult RemoteAccess::call_on_main(std::function<void()> fn, int timeout_ms)
{
    // Work List PR 8b: a worker thread inside DenyDialogsHere asks for GUI work with dialogs denied.
    if (t_deny_requests > 0)
        fn = [inner = std::move(fn)]() {
            WlAutoDenyScope deny;
            inner();
        };
    return call_and_wait(gui_gate(), post_via_wx, std::move(fn), std::chrono::milliseconds(timeout_ms));
}

bool RemoteAccess::post_to_main(std::function<void()> fn) { return gui_gate().post(post_via_wx, std::move(fn)); }

bool RemoteAccess::post_to_app(std::function<void()> fn) { return app_gate().post(post_via_wx, std::move(fn)); }

void RemoteAccess::close_gui_gate(bool quitting)
{
    if (!gui_gate().closed())
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: main window closing" << (quitting ? " (quit)" : " (rebuild)")
                                << ", no more GUI-thread work from requests";
    gui_gate().close();
    if (quitting)
        app_gate().close();
}

void RemoteAccess::reopen_gui_gate()
{
    gui_gate().reopen();
    BOOST_LOG_TRIVIAL(info) << "RemoteAccess: main window rebuilt, requests reach the GUI thread again";
}

bool RemoteAccess::gui_closing() { return gui_gate().closed(); }

// Set on a Printers-tab worker thread (RemoteAccess::monitor_*): its requests are the desktop's
// own polling, so a GUI thread that is slow to answer one is not a reason to flag the instance.
static thread_local bool t_quiet_requests = false;
struct QuietRequests
{
    bool was;
    QuietRequests() : was(t_quiet_requests) { t_quiet_requests = true; }
    ~QuietRequests() { t_quiet_requests = was; }
};

static bool run_on_main(std::function<void()> fn, int timeout_ms = 15000, const char* what = "a request")
{
    const MainCallResult r = RemoteAccess::call_on_main([fn]() {
        RemoteAccess::AutoConfirmScope auto_yes;
        fn();
    }, timeout_ms);
    if (r == MainCallResult::Done) {
        RemoteAccess::get().note_request_done();
        return true;
    }
    if (r == MainCallResult::Closing) {
        // Not a stall: the window is going away and the request is answered 503 (crash c2a7d4de:
        // this used to run anyway, against a Plater that had already been freed).
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: " << what << " was not run: the slicer is closing";
        return false;
    }
    if (t_quiet_requests) {
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: the Printers tab's " << what << " did not finish within " << timeout_ms / 1000 << " s";
        return false;
    }
    RemoteAccess::get().raise_attention(std::string(what) + " did not finish on the PC within " + std::to_string(timeout_ms / 1000) + " s", "timeout");
    return false;
}

static std::string json_error(const std::string& msg)
{
    nlohmann::json j;
    j["error"] = msg;
    return j.dump();
}

// ------------------------------------------------------------ RemoteAccess ----

RemoteAccess& RemoteAccess::get()
{
    static RemoteAccess instance;
    return instance;
}

void RemoteAccess::start()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_on)
        return;
    try {
        // Lives for the process and is never destroyed: the connection threads are detached, and a
        // socket destroyed after its io_context crashes in the socket service (see ServerLifetime.hpp).
        static asio::io_context& ioc = *new asio::io_context();
        std::unique_ptr<tcp::acceptor> acceptor(new tcp::acceptor(ioc, tcp::endpoint(asio::ip::address_v4::loopback(), 0)));
        acceptor->listen();
        const int port = acceptor->local_endpoint().port();
        // From here on only the accept thread touches the acceptor; stop() reaches it through the
        // loop's wake-up connection, never directly (EDGESLICER-9, LoopbackAcceptLoop.hpp).
        auto           loop  = std::make_shared<LoopbackAcceptLoop>((unsigned short) port);
        tcp::acceptor* owned = acceptor.get();
        std::thread([this, loop, owned]() {
            std::unique_ptr<tcp::acceptor> acceptor(owned);
            const bool stopped = loop->run(*acceptor, [this](tcp::socket* sock) {
                try {
                    std::thread([this, sock]() { serve(sock); }).detach();
                } catch (const std::exception&) {
                    delete sock; // no thread to answer it: the peer sees the connection close
                }
            });
            if (!stopped)
                BOOST_LOG_TRIVIAL(error) << "RemoteAccess: the instance API listener failed; the hub no longer reaches this instance";
        }).detach();
        acceptor.release();
        m_accept_loop = std::move(loop);
        m_port        = port;
        m_on          = true;
        write_instance_file();
        if (s_heartbeat == nullptr) s_heartbeat = new GuiHeartbeat(); // GUI thread: start() runs there
        s_heartbeat->Start(1000);
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: instance API on 127.0.0.1:" << m_port;
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(error) << "RemoteAccess: failed to start: " << e.what();
        m_on   = false;
        m_port = 0;
    }
}

void RemoteAccess::stop()
{
    std::shared_ptr<LoopbackAcceptLoop> loop;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_on)
            return;
        m_on = false;
        RemoteEvents::stop();
        RemoteTimelapse::shutdown();
        SdcpMonitor::shutdown(); // the Elegoo printers' connections
        ElegooCc2Monitor::shutdown(); // ... and the Centauri Carbon 2s'
        if (s_heartbeat) s_heartbeat->Stop();
        boost::system::error_code ig;
        fs::remove(fs::path(RemoteHub::instances_dir()) / (std::to_string(wxGetProcessId()) + ".json"), ig);
        loop.swap(m_accept_loop);
        m_port = 0;
    }
    // EDGESLICER-9: this used to close the acceptor here while the accept thread, woken by that
    // very close, deleted it - two threads tearing down one acceptor, a double close and a write
    // into freed memory, which macOS reported a moment later as a double free when the main window
    // was hidden. Now the accept thread closes and deletes its own acceptor; this only asks it to,
    // with a loopback connection that ends its accept(). Outside m_mutex: the wait is bounded, but
    // no request thread should queue behind it.
    if (loop && !loop->stop())
        BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: could not wake the instance API listener; it ends with the process";
}

int RemoteAccess::port()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_port;
}

// <datadir>/hub/instances/<pid>.json — how the hub finds this instance (m_mutex held).
void RemoteAccess::on_startup_settled()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_on) write_instance_file();
}

void RemoteAccess::write_instance_file()
{
    boost::system::error_code ec;
    fs::create_directories(RemoteHub::instances_dir(), ec);
    nlohmann::json j;
    j["pid"]     = (long) wxGetProcessId();
    j["port"]    = m_port;
    j["started"] = (long long) std::time(nullptr);
    j["version"] = std::string(SLIC3R_VERSION);
    // What the hub's cheap (non-probing) listing shows: the tray menu never has to do HTTP.
    j["hidden"]  = m_hidden;
    j["title"]   = m_title;
    j["path"]    = m_path;
    j["needs_attention"]  = m_needs_attention;
    j["attention_reason"] = m_attention_reason;
    j["dispatcher"]       = dispatcher_marker(); // Work List PR 10: the hub's hidden sender
    j["settled"]          = wxGetApp().startup_settled();
    boost::nowide::ofstream f((fs::path(RemoteHub::instances_dir()) / (std::to_string(wxGetProcessId()) + ".json")).string(), std::ios::trunc);
    f << j.dump(2);
}

void RemoteAccess::note_project(const std::string& title, const std::string& path)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_title = title;
    m_path  = path;
    if (m_on) write_instance_file(); // the tray menu label follows the project
}

void RemoteAccess::set_hidden(bool hidden)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_hidden == hidden && m_on) return;
    m_hidden = hidden;
    if (m_on) write_instance_file();
}

bool RemoteAccess::hidden()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_hidden;
}

void RemoteAccess::note_error(const std::string& message)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_error = message;
}

std::string RemoteAccess::take_error()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    std::string e;
    e.swap(m_last_error);
    return e;
}

void RemoteAccess::note_color_import(const ColorImport& c)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_last_color_import = c;
}

RemoteAccess::ColorImport RemoteAccess::take_color_import()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ColorImport c;
    std::swap(c, m_last_color_import);
    return c;
}

// ---------------------------------------------------------------- JSON API ----

void RemoteAccess::note_slice_progress(int plate, int percent, const std::string& text)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_slicing = true;
    if (plate != m_slicing_plate) m_slicing_percent = 0; // slice all moved on to the next plate
    m_slicing_plate = plate;
    if (plate >= 0) m_current_plate = plate;
    if (percent >= 0) m_slicing_percent = std::max(m_slicing_percent, std::min(percent, 100));
    for (Job& j : m_jobs)
        if (j.kind == "slice" && j.state == "running" && (j.plate == -1 || j.plate == plate)) {
            if (percent >= 0) j.percent = std::max(j.percent, std::min(percent, 99));
            j.text = text;
        }
}

void RemoteAccess::note_slice_done(bool finished_all, bool ok, const std::string& error)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_slicing = false;
    m_slicing_percent = 0;
    m_slicing_plate   = -1;
    for (Job& j : m_jobs)
        if (j.kind == "slice" && j.state == "running") {
            if (!ok) {
                j.state = error.empty() ? "cancelled" : "error";
                j.error = error;
            } else if (finished_all || j.plate != -1) {
                j.state   = "done";
                j.percent = 100;
            }
        }
}

// PR D: plate membership as /plates and the arrange jobs report it - per plate the instances
// registered on it (overhanging ones included, which the layout used to drop), and how many
// instances are on no plate at all (pushed fully off the bed, e.g. by a smaller printer). GUI thread.
struct PlateMembership
{
    std::vector<std::vector<SliceV1::PlateInstance>> plates; // by plate index
    std::vector<int>                                 outside; // per plate: instances hanging over its edge
    int                                              loose { 0 };
    int                                              loose_printable { 0 };
    int                                              place { 0 }; // what Place loose objects moves (SliceV1::place_count)
};
static PlateMembership plate_membership(Plater* plater)
{
    PartPlateList& plates = plater->get_partplate_list();
    Model&         model  = plater->model();
    PlateMembership m;
    m.plates.resize(plates.get_plate_count());
    m.outside.assign(plates.get_plate_count(), 0);
    for (size_t oi = 0; oi < model.objects.size(); ++oi)
        for (size_t ii = 0; ii < model.objects[oi]->instances.size(); ++ii) {
            const int pi = plates.find_instance((int) oi, (int) ii); // registered, not necessarily contained
            if (pi < 0 || pi >= (int) m.plates.size()) {
                ++m.loose;
                if (model.objects[oi]->instances[ii]->printable) ++m.loose_printable;
                continue;
            }
            PartPlate*             p = plates.get_plate(pi);
            SliceV1::PlateInstance st;
            st.outside   = !p->contain_instance_totally((int) oi, (int) ii);
            st.printable = model.objects[oi]->instances[ii]->printable;
            st.off_plate = st.outside && !p->intersect_instance((int) oi, (int) ii);
            m.plates[pi].push_back(st);
            if (st.outside) ++m.outside[pi];
        }
    std::vector<bool> locked;
    for (int i = 0; i < plates.get_plate_count(); ++i) locked.push_back(plates.get_plate(i)->is_locked());
    m.place = SliceV1::place_count(m.plates, locked, m.loose_printable);
    return m;
}

// What an arrange / orient job reports when it ends: the state its caller re-reads anyway.
static nlohmann::json plate_membership_json(Plater* plater)
{
    PartPlateList&        plates = plater->get_partplate_list();
    const PlateMembership m      = plate_membership(plater);
    nlohmann::json        j;
    j["plates"]      = plates.get_plate_count();
    j["loose_count"] = m.loose;
    j["place_count"] = m.place;
    j["blocked"]     = nlohmann::json::array();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        j["blocked"].push_back(SliceV1::blocked_json(SliceV1::plate_blocked(m.plates[i], plates.get_plate(i)->is_locked())));
    return j;
}

// PR G, defined with the plate routes below.
static nlohmann::json plate_bed_types_json();
static nlohmann::json plate_bed_type_json(PartPlate* p, bool choice);

RemoteAccess::ApiResponse RemoteAccess::api_plates()
{
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out]() {
        Plater*        plater = wxGetApp().plater();
        PresetBundle*  bundle = wxGetApp().preset_bundle;
        PartPlateList& plates = plater->get_partplate_list();
        nlohmann::json& j     = *out;
        j["project"]       = plater->get_project_filename().ToUTF8().data();
        j["project_dirty"] = plater->is_project_dirty(); // PR G: the app offers Save after its edits
        j["printer"]       = bundle->printers.get_selected_preset_name();
        j["bed_types"]     = plate_bed_types_json();
        const bool bed_choice = !j["bed_types"].empty();
        j["current_plate"] = plates.get_curr_plate_index();
        RemoteAccess::get().m_current_plate = plates.get_curr_plate_index();
        j["slicing"]       = plater->is_background_process_slicing();
        j["filaments"]     = nlohmann::json::array();
        std::vector<double> density;
        // Kept alive: full_config() is a temporary, and an option pointer into it dangled by the
        // time it was read (a length_error on macOS that left /plates without its plates).
        const DynamicPrintConfig full = bundle->full_config();
        if (auto* d = full.option<ConfigOptionFloats>("filament_density"))
            density = d->values;
        const ConfigOptionStrings* colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
            nlohmann::json f;
            f["name"]  = bundle->filament_presets[i];
            f["color"] = (colors && i < colors->values.size()) ? colors->values[i] : "";
            j["filaments"].push_back(f);
        }
        j["plates"] = nlohmann::json::array();
        const PlateMembership members = plate_membership(plater);
        j["loose_count"] = members.loose; // PR D: instances on no plate (GET /api/plates/loose)
        j["place_count"] = members.place; // what Place loose objects (arrange?loose=1) would move
        for (int i = 0; i < plates.get_plate_count(); ++i) {
            PartPlate*     p = plates.get_plate(i);
            nlohmann::json jp;
            jp["index"]   = i;
            jp["name"]    = p->get_plate_name();
            jp["bed_type"] = plate_bed_type_json(p, bed_choice);
            jp["objects"] = nlohmann::json::array();
            jp["boxes"]   = nlohmann::json::array(); // per object: [min_x, min_y, max_x, max_y] in plate-list mm
            for (const ModelObject* o : p->get_objects_on_this_plate()) {
                jp["objects"].push_back(o->name);
                const BoundingBoxf3 bb = o->bounding_box_exact();
                jp["boxes"].push_back({ bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y() });
            }
            const BoundingBoxf3& pb = p->get_bounding_box();
            jp["plate_box"] = { pb.min.x(), pb.min.y(), pb.max.x(), pb.max.y() };
            jp["printable"]       = p->has_printable_instances();
            jp["locked"]          = p->is_locked();
            // PR D: why the PC will not slice it (null when nothing on the plate stops it), and how
            // many of its instances hang over the edge.
            jp["blocked"]         = SliceV1::blocked_json(SliceV1::plate_blocked(members.plates[i], p->is_locked()));
            jp["outside_count"]   = members.outside[i];
            jp["sliced"]          = p->is_slice_result_valid();
            jp["ready_for_print"] = p->is_slice_result_ready_for_print();
            jp["slicing_percent"] = p->get_slicing_percent();
            if (p->is_slice_result_valid() && p->get_slice_result()) {
                const auto& st = p->get_slice_result()->print_statistics;
                if (!st.modes.empty())
                    jp["time_s"] = st.modes.front().time;
                double mm3 = 0, grams = 0;
                for (const auto& kv : st.total_volumes_per_extruder) {
                    mm3 += kv.second;
                    const double dens = kv.first < density.size() ? density[kv.first] : 1.24;
                    grams += kv.second / 1000.0 * dens;
                }
                jp["filament_mm3"] = mm3;
                jp["filament_g"]   = grams;
            }
            j["plates"].push_back(jp);
        }
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else       r.body = out->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_plate_thumbnail(int plate)
{
    auto data = std::make_shared<ThumbnailData>();
    bool ok   = run_on_main([data, plate]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plate < 0 || plate >= plates.get_plate_count())
            return;
        if (!plater->get_view3D_canvas3D()->ensure_gl_ready()) { BOOST_LOG_TRIVIAL(error) << "RemoteAccess: thumbnail: OpenGL is not usable"; return; }
        plater->update_all_plate_thumbnails(false);
        PartPlate* p = plates.get_plate(plate);
        if (!p->thumbnail_data.is_valid()) {
            // The current plate's thumbnail is reset by every edit; render this one now.
            ThumbnailsParams params = { {}, false, true, true, true, plate };
            plater->get_view3D_canvas3D()->render_thumbnail(p->thumbnail_data, p->plate_thumbnail_width, p->plate_thumbnail_height, params, Camera::EType::Ortho);
        }
        *data = p->thumbnail_data;
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!data->is_valid()) { r.status = 404; r.body = json_error("no thumbnail for this plate"); return r; }
    auto png = GCodeThumbnails::compress_thumbnail(*data, GCodeThumbnailsFormat::PNG);
    r.type   = "image/png";
    r.body.assign(static_cast<const char*>(png->data), png->size);
    return r;
}

// ------------------------------------------------------------ slice preview ----

// Put plate `plate`'s sliced result into the PC's preview (current plate + Preview tab, like the
// toolbar's Slice does) so the G-code viewer holds its toolpaths and layers. "" = ready.
static std::string ensure_preview_loaded(int plate)
{
    Plater*        plater = wxGetApp().plater();
    PartPlateList& plates = plater->get_partplate_list();
    if (plate < 0 || plate >= plates.get_plate_count())
        return "no such plate";
    if (plater->is_background_process_slicing())
        return "the slicer is slicing";
    PartPlate* p = plates.get_plate(plate);
    if (!p->is_slice_result_valid() || p->get_slice_result() == nullptr)
        return "this plate is not sliced";
    if (plates.get_curr_plate_index() != plate)
        plater->select_plate(plate, false);
    if (!p->is_slice_result_valid())
        return SlicedPlate::remote_refusal({ SlicedPlate::Verdict::Outdated, { plate } });
    // The G-code viewer's buffers are built by Preview::load_print_as_fff -> load_gcode_preview with
    // no render pass around it, and load_shells is a no-op until the preview canvas is initialised.
    if (!plater->get_preview_canvas3D()->ensure_gl_ready())
        return "the preview is not ready (OpenGL)";
    if (!plater->is_preview_shown())
        plater->select_view_3D("Preview");
    GLCanvas3D*  canvas = plater->get_preview_canvas3D();
    GCodeViewer& viewer = canvas->get_gcode_viewer();
    if (!viewer.has_data() || viewer.loaded_result_id() != p->get_slice_result()->id)
        plater->refresh_print();
    if (!viewer.has_data() || viewer.get_layers_zs().empty())
        return "no toolpaths to show";
    return "";
}

// ---- PR E: preview v2 ----

static_assert(size_t(libvgcode::EGCodeExtrusionRole::COUNT) == 22, "preview_role_ids() follows libvgcode::EGCodeExtrusionRole");
static_assert(size_t(libvgcode::EOptionType::ToolChanges) == 5, "preview_option_ids() follows libvgcode::EOptionType");

// The view types a phone may colour by: the desktop's own, by their config names, with its labels.
static nlohmann::json preview_color_by_choices()
{
    nlohmann::json choices = nlohmann::json::array();
    for (const auto& [id, label] : GCodeViewer::default_view_type_choices())
        if (id != "auto" && id != "last")
            choices.push_back({ { "id", id }, { "label", label } });
    return choices;
}

static std::string preview_color_by_label(const std::string& id)
{
    for (const auto& [choice, label] : GCodeViewer::default_view_type_choices())
        if (choice == id) return label;
    return id;
}

static std::string preview_option_label(libvgcode::EOptionType o)
{
    switch (o) {
    case libvgcode::EOptionType::Travels:       return _u8L("Travel");
    case libvgcode::EOptionType::Wipes:         return _u8L("Wipe");
    case libvgcode::EOptionType::Retractions:   return _u8L("Retract");
    case libvgcode::EOptionType::Unretractions: return _u8L("Unretract");
    case libvgcode::EOptionType::Seams:         return _u8L("Seams");
    case libvgcode::EOptionType::ToolChanges:   return _u8L("Filament changes");
    default:                                    return "";
    }
}

static std::string hex_of(const libvgcode::Color& c) { return SliceV1::hex_color(c[0], c[1], c[2]); }

// The PC's own preview choices while a phone frame is rendered with its own: applied for the frame,
// then put back, so a shown window keeps the view type, the moves and the features its user picked.
class PreviewLookScope
{
public:
    PreviewLookScope(GLCanvas3D* canvas, libvgcode::Viewer& lv, const SliceV1::PreviewLook& look) : m_canvas(canvas), m_lv(lv)
    {
        m_type = lv.get_view_type();
        for (size_t i = 0; i < m_options.size(); ++i) m_options[i] = lv.is_option_visible(libvgcode::EOptionType(i));
        for (size_t i = 0; i < m_roles.size(); ++i) m_roles[i] = lv.is_extrusion_role_visible(libvgcode::EGCodeExtrusionRole(i));
        libvgcode::EViewType type;
        if (!look.color_by.empty() && GCodeViewer::view_type_from_config_name(look.color_by, type) && type != m_type) {
            lv.set_view_type(type);
            m_changed = true;
        }
        if (look.options_given)
            for (size_t i = 0; i < m_options.size(); ++i) {
                const bool want = std::find(look.options.begin(), look.options.end(), SliceV1::preview_option_ids()[i]) != look.options.end();
                if (want != m_options[i]) { lv.toggle_option_visibility(libvgcode::EOptionType(i)); m_changed = true; }
            }
        for (size_t i = 0; i < m_roles.size(); ++i) {
            const bool want = std::find(look.hide.begin(), look.hide.end(), SliceV1::preview_role_ids()[i]) == look.hide.end();
            if (want != m_roles[i]) { lv.toggle_extrusion_role_visibility(libvgcode::EGCodeExtrusionRole(i)); m_changed = true; }
        }
    }
    ~PreviewLookScope()
    {
        if (!m_changed) return;
        for (size_t i = 0; i < m_roles.size(); ++i)
            if (m_lv.is_extrusion_role_visible(libvgcode::EGCodeExtrusionRole(i)) != m_roles[i])
                m_lv.toggle_extrusion_role_visibility(libvgcode::EGCodeExtrusionRole(i));
        for (size_t i = 0; i < m_options.size(); ++i)
            if (m_lv.is_option_visible(libvgcode::EOptionType(i)) != m_options[i])
                m_lv.toggle_option_visibility(libvgcode::EOptionType(i));
        if (m_lv.get_view_type() != m_type) m_lv.set_view_type(m_type);
        m_canvas->set_as_dirty();
        m_canvas->request_extra_frame();
    }

private:
    GLCanvas3D*                                             m_canvas;
    libvgcode::Viewer&                                      m_lv;
    libvgcode::EViewType                                    m_type;
    std::array<bool, 6>                                     m_options {};
    std::array<bool, size_t(libvgcode::EGCodeExtrusionRole::COUNT)> m_roles {};
    bool                                                    m_changed { false };
};

RemoteAccess::ApiResponse RemoteAccess::api_plate_preview(int plate)
{
    auto out = std::make_shared<nlohmann::json>();
    auto err = std::make_shared<std::string>();
    bool ok  = run_on_main([out, err, plate]() {
        Plater*         plater = wxGetApp().plater();
        PartPlateList&  plates = plater->get_partplate_list();
        nlohmann::json& j      = *out;
        if (plate < 0 || plate >= plates.get_plate_count()) { *err = "no such plate"; return; }
        PartPlate* p       = plates.get_plate(plate);
        const bool sliced  = p->is_slice_result_valid() && p->get_slice_result() != nullptr;
        const bool slicing = plater->is_background_process_slicing();
        j["index"]   = plate;
        j["name"]    = p->get_plate_name();
        j["objects"] = p->get_objects_on_this_plate().size();
        j["sliced"]  = sliced;
        j["slicing"] = slicing;
        j["views"]   = { "front", "rear", "left", "right" };
        if (!sliced || slicing)
            return;
        const std::string e = ensure_preview_loaded(plate);
        if (!e.empty()) { *err = e; return; }
        GCodeViewer& v = plater->get_preview_canvas3D()->get_gcode_viewer();
        j["result_id"] = v.loaded_result_id();
        j["layers"]    = v.get_layers_zs();
        j["range"]     = v.get_layers_z_range();
        const BoundingBoxf3& b = v.get_paths_bounding_box();
        j["box"] = { b.min.x(), b.min.y(), b.min.z(), b.max.x(), b.max.y(), b.max.z() };
        // PR E: what the frames can be coloured by (the desktop's view types, by config name) and the
        // moves they can show, with the PC's own choice as the default.
        const libvgcode::Viewer& lv = v.get_libvgcode_viewer();
        j["color_by"] = { { "current", GCodeViewer::view_type_to_config_name(lv.get_view_type()) }, { "choices", preview_color_by_choices() } };
        j["options"]  = nlohmann::json::array();
        for (libvgcode::EOptionType o : lv.get_options()) {
            const size_t i = size_t(o);
            if (i < SliceV1::preview_option_ids().size())
                j["options"].push_back({ { "id", SliceV1::preview_option_ids()[i] }, { "label", preview_option_label(o) }, { "visible", lv.is_option_visible(o) } });
        }
    }, 60000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!err->empty()) { r.status = *err == "no such plate" ? 404 : 409; r.body = json_error(*err); return r; }
    r.body = out->dump();
    return r;
}

// One frame of the PC's G-code preview: the toolpaths of layers 0..layer (the PC's layer slider is
// moved there too) from a named orthographic view, on a transparent background.
// Cheap, side-effect free: what the phone polls to notice a re-slice (new result_id) or an edit
// that invalidated the result, without touching what the PC shows.
RemoteAccess::ApiResponse RemoteAccess::api_plate_preview_status(int plate)
{
    auto out = std::make_shared<nlohmann::json>();
    auto err = std::make_shared<std::string>();
    bool ok  = run_on_main([out, err, plate]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plate < 0 || plate >= plates.get_plate_count()) { *err = "no such plate"; return; }
        PartPlate*      p      = plates.get_plate(plate);
        const bool      sliced = p->is_slice_result_valid() && p->get_slice_result() != nullptr;
        nlohmann::json& j      = *out;
        j["index"]           = plate;
        j["sliced"]          = sliced;
        j["slicing"]         = plater->is_background_process_slicing();
        j["slicing_percent"] = p->get_slicing_percent();
        j["result_id"]       = sliced ? p->get_slice_result()->id : 0u;
        j["current_plate"]   = plates.get_curr_plate_index();
        j["preview_shown"]   = plater->is_preview_shown();
    }, 5000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!err->empty()) { r.status = 404; r.body = json_error(*err); return r; }
    r.body = out->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_plate_preview_png(int plate, const std::string& view_in, int layer, int w, int h, double zoom, double cx, double cy,
                                                              const SliceV1::PreviewLook& look)
{
    libvgcode::EViewType requested;
    if (!look.color_by.empty() && !GCodeViewer::view_type_from_config_name(look.color_by, requested)) {
        ApiResponse r;
        r.status = 400;
        r.body   = json_error("unknown color_by: " + look.color_by);
        return r;
    }
    static const std::set<std::string> views = { "front", "rear", "left", "right", "top", "bottom", "iso" };
    const std::string view = views.count(view_in) ? view_in : "front";
    w = std::max(64, std::min(2048, w));
    h = std::max(64, std::min(2048, h));
    zoom = std::isfinite(zoom) ? std::max(1.0, std::min(16.0, zoom)) : 1.0;
    cx   = std::isfinite(cx) ? std::max(0.0, std::min(1.0, cx)) : 0.5;
    cy   = std::isfinite(cy) ? std::max(0.0, std::min(1.0, cy)) : 0.5;
    auto data = std::make_shared<ThumbnailData>();
    auto err  = std::make_shared<std::string>();
    auto eff  = std::make_shared<double>(1.0);
    bool ok   = run_on_main([data, err, eff, plate, view, layer, w, h, zoom, cx, cy, look]() {
        const std::string e = ensure_preview_loaded(plate);
        if (!e.empty()) { *err = e; return; }
        Plater*      plater = wxGetApp().plater();
        GLCanvas3D*  canvas = plater->get_preview_canvas3D();
        GCodeViewer& v      = canvas->get_gcode_viewer();
        const std::vector<double>& zs = v.get_layers_zs();
        const int          last  = (int) zs.size() - 1;
        const unsigned int top   = (unsigned int) std::max(0, std::min(last, layer < 0 ? last : layer));
        const std::array<unsigned int, 2> range = { SliceV1::preview_from_layer(look.from, top), top };
        const libvgcode::Interval&        shown = v.get_layers_z_range();
        if (shown[0] != range[0] || shown[1] != range[1]) {
            IMSlider* slider = v.get_layers_slider();
            slider->SetSelectionSpan((int) range[0], (int) top);
            slider->set_as_dirty(false);
            v.set_layers_z_range(range);
            canvas->set_volumes_z_range({ slider->GetLowerValueD(), slider->GetHigherValueD() });
            canvas->set_as_dirty();
            canvas->request_extra_frame();
        }
        BoundingBoxf3 box = v.get_paths_bounding_box();
        if (!box.defined) { *err = "no toolpaths to show"; return; }
        box.min.z() = std::min(box.min.z(), -1.0);
        const BoundingBoxf3& pb = plater->get_partplate_list().get_plate(plate)->get_bounding_box();
        const BoundingBoxf3  bed(Vec3d(pb.min.x(), pb.min.y(), -1.0), Vec3d(pb.max.x(), pb.max.y(), 0.0));
        PreviewLookScope scope(canvas, v.get_libvgcode_viewer(), look); // PR E: the phone's colours / moves / features, then the PC's again
        canvas->render_gcode_preview_image(*data, (unsigned int) w, (unsigned int) h, view, box, bed, zoom, cx, cy, eff.get());
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!err->empty()) { r.status = *err == "no such plate" ? 404 : 409; r.body = json_error(*err); return r; }
    if (!data->is_valid()) { r.status = 500; r.body = json_error("the preview could not be rendered"); return r; }
    auto png  = GCodeThumbnails::compress_thumbnail(*data, GCodeThumbnailsFormat::PNG);
    r.type    = "image/png";
    r.headers = "X-Preview-Zoom: " + std::to_string(*eff) + "\r\n";
    r.body.assign(static_cast<const char*>(png->data), png->size);
    return r;
}

// PR E: the legend of a colouring - the features with their colour, time and share, the filaments
// with their colour, or a gradient's range and colour stops. Reads only; loads the plate's preview
// like /preview does.
RemoteAccess::ApiResponse RemoteAccess::api_plate_preview_legend(int plate, const std::string& color_by, const std::string& hide)
{
    auto out    = std::make_shared<nlohmann::json>();
    auto err    = std::make_shared<std::string>();
    auto status = std::make_shared<int>(409);
    const std::vector<std::string> hidden = SliceV1::split_ids(hide);
    bool ok = run_on_main([out, err, status, plate, color_by, hidden]() {
        const std::string e = ensure_preview_loaded(plate);
        if (!e.empty()) { *err = e; *status = e == "no such plate" ? 404 : 409; return; }
        GCodeViewer&             v  = wxGetApp().plater()->get_preview_canvas3D()->get_gcode_viewer();
        const libvgcode::Viewer& lv = v.get_libvgcode_viewer();
        libvgcode::EViewType type = lv.get_view_type();
        if (!color_by.empty() && !GCodeViewer::view_type_from_config_name(color_by, type)) {
            *err = "unknown color_by: " + color_by; *status = 400; return;
        }
        const std::string id = GCodeViewer::view_type_to_config_name(type);
        nlohmann::json&   j  = *out;
        j["index"]     = plate;
        j["result_id"] = v.loaded_result_id();
        j["color_by"]  = id;
        j["label"]     = preview_color_by_label(id);
        if (type == libvgcode::EViewType::FeatureType) {
            const float total = lv.get_estimated_time();
            auto share = [total](float t) { return total > 0.f ? std::round(t / total * 1000.f) / 10. : 0.; };
            j["kind"]  = "discrete";
            j["items"] = nlohmann::json::array();
            for (libvgcode::EGCodeExtrusionRole role : lv.get_extrusion_roles()) {
                const size_t i = size_t(role);
                if (i >= SliceV1::preview_role_ids().size()) continue;
                const std::string rid = SliceV1::preview_role_ids()[i];
                const float       t   = lv.get_extrusion_role_estimated_time(role);
                j["items"].push_back({ { "id", rid }, { "label", _u8L(ExtrusionEntity::role_to_string(libvgcode::convert(role))) },
                                       { "color", hex_of(lv.get_extrusion_role_color(role)) }, { "time_s", std::round(t * 100.f) / 100. },
                                       { "percent", share(t) },
                                       { "visible", std::find(hidden.begin(), hidden.end(), rid) == hidden.end() } });
            }
            const float travel = lv.get_travels_estimated_time();
            j["travel"] = { { "time_s", std::round(travel * 100.f) / 100. }, { "percent", share(travel) } };
            j["time_s"] = std::round(total * 100.f) / 100.;
        } else if (type == libvgcode::EViewType::ColorPrint || type == libvgcode::EViewType::Tool) {
            j["kind"]  = "discrete";
            j["items"] = nlohmann::json::array();
            const libvgcode::Palette& colors = lv.get_tool_colors();
            for (uint8_t e : lv.get_used_extruders_ids())
                j["items"].push_back({ { "id", "filament_" + std::to_string(int(e) + 1) }, { "filament", int(e) },
                                       { "label", (boost::format(_u8L("Filament %1%")) % (int(e) + 1)).str() },
                                       { "color", e < colors.size() ? hex_of(colors[e]) : std::string("#808080") } });
        } else {
            const libvgcode::ColorRange& range = lv.get_color_range(type);
            std::vector<std::string> palette;
            for (const libvgcode::Color& c : range.get_palette()) palette.push_back(hex_of(c));
            j["kind"]     = "gradient";
            j["gradient"] = SliceV1::gradient_legend(id, range.get_values(), palette);
        }
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!err->empty()) { r.status = *status; r.body = json_error(*err); return r; }
    r.body = out->dump();
    return r;
}

// PR E: every layer's Z, height and estimated time (the PC's current time mode), for the phone's
// layer readout and the bar chart behind its slider.
RemoteAccess::ApiResponse RemoteAccess::api_plate_preview_layers(int plate)
{
    auto out = std::make_shared<nlohmann::json>();
    auto err = std::make_shared<std::string>();
    bool ok  = run_on_main([out, err, plate]() {
        const std::string e = ensure_preview_loaded(plate);
        if (!e.empty()) { *err = e; return; }
        GCodeViewer& v = wxGetApp().plater()->get_preview_canvas3D()->get_gcode_viewer();
        nlohmann::json& j = *out;
        j["index"]     = plate;
        j["result_id"] = v.loaded_result_id();
        j["layers"]    = SliceV1::layer_rows(v.get_layers_zs(), v.get_layers_times());
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!err->empty()) { r.status = *err == "no such plate" ? 404 : 409; r.body = json_error(*err); return r; }
    r.body = out->dump();
    return r;
}

// ------------------------------------------------------------ plate layout ----

// One instance as the plate layout draws it (world mm): bounding box, size, position, Z rotation,
// uniform scale, the convex hull of its model parts, the colour of its filament and whether it is
// set to print. Shared by the plate layout and the instances on no plate.
static nlohmann::json layout_instance_json(ModelObject* o, size_t oi, size_t ii, const ConfigOptionStrings* colors)
{
    ModelInstance* mi = o->instances[ii];
    nlohmann::json ji;
    ji["obj"]  = oi;
    ji["inst"] = ii;
    ji["name"] = o->name;
    const BoundingBoxf3 bb = o->instance_bounding_box(ii);
    ji["bbox"] = { bb.min.x(), bb.min.y(), bb.max.x(), bb.max.y() };
    ji["size"] = { bb.size().x(), bb.size().y(), bb.size().z() };
    const Vec3d off = mi->get_offset();
    ji["offset"] = { off.x(), off.y(), off.z() };
    ji["rz"]     = mi->get_rotation().z() * 180.0 / M_PI;
    ji["scale"]  = mi->get_scaling_factor().x();
    ji["hull"]   = nlohmann::json::array();
    {
        // From the meshes themselves: the volumes' cached 2D hulls are empty until
        // something (arrange, collision checks) computes them.
        Points pts;
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part()) {
                // The volume's 3D convex hull projects to the same outline as the mesh
                // with a fraction of the vertices; fall back to the mesh when absent.
                const indexed_triangle_set& its = v->get_convex_hull().its.indices.empty() ? v->mesh().its : v->get_convex_hull().its;
                const Transform3f t = (mi->get_transformation().get_matrix() * v->get_matrix()).cast<float>();
                its_collect_mesh_projection_points_above(its, t, -1.e9f, pts);
            }
        const Polygon hull = Geometry::convex_hull(std::move(pts));
        for (const Point& pt : hull.points)
            ji["hull"].push_back({ unscale<double>(pt.x()), unscale<double>(pt.y()) });
        if (hull.points.empty()) // degenerate mesh: fall back to the bounding box
            ji["hull"] = { { bb.min.x(), bb.min.y() }, { bb.max.x(), bb.min.y() }, { bb.max.x(), bb.max.y() }, { bb.min.x(), bb.max.y() } };
    }
    int extruder = 0;
    if (const ConfigOptionInt* e = o->config.get().option<ConfigOptionInt>("extruder")) extruder = e->value;
    std::string color;
    if (colors && !colors->values.empty())
        color = (extruder > 0 && (size_t) extruder <= colors->values.size()) ? colors->values[extruder - 1] : colors->values[0];
    ji["color"]     = color;
    ji["printable"] = mi->printable; // PR D: the object list's Printable toggle (POST /api/objects/printable)
    return ji;
}

// slice_prime_tower: plate `plate`'s prime tower as the 3D view draws it, or false when the plate prints
// none. The same inputs as GLCanvas3D::reload_scene (the full config's filaments and print sequence,
// the print preset's timelapse) and the same placement: estimate_wipe_tower_polygon with a relocation,
// which is the position reload_scene stores and draws. GUI thread.
static bool plate_prime_tower(Plater* plater, int plate, SliceV1::PrimeTower& out)
{
    if (plater->printer_technology() != ptFFF) return false;
    PartPlateList& plates = plater->get_partplate_list();
    if (plate < 0 || plate >= plates.get_plate_count()) return false;
    PartPlate* p = plates.get_plate(plate);
    const DynamicPrintConfig full = wxGetApp().preset_bundle->full_config();
    const auto* colours = full.option<ConfigOptionStrings>("filament_colour");
    const auto* enabled = full.option<ConfigOptionBool>("enable_prime_tower");
    const auto* seq     = full.option<ConfigOptionEnum<PrintSequence>>("print_sequence");
    const auto* tl      = wxGetApp().preset_bundle->prints.get_edited_preset().config.option<ConfigOptionEnum<TimelapseType>>("timelapse_type");
    const bool  by_object = p->get_print_seq() == PrintSequence::ByObject ||
                           (p->get_print_seq() == PrintSequence::ByDefault && seq != nullptr && seq->value == PrintSequence::ByObject);
    auto has = [&](double depth) {
        // Edge (consistent layer time PR 4): a single-filament time tower is on every layer, as smooth timelapse's.
        const bool every_layer = (tl != nullptr && tl->value == TimelapseType::tlSmooth) ||
                                 consistent_layer_time_tower_possible(full, 1);
        return SliceV1::plate_has_prime_tower(enabled != nullptr && enabled->value, every_layer,
                                              colours != nullptr ? (int) colours->values.size() : 0, by_object,
                                              p->printable_instance_size(), !p->get_objects_on_this_plate().empty(), depth);
    };
    if (!has(1.)) return false; // the cheap half first: the estimate walks the plate's objects
    const WipeTowerFootprint footprint = p->estimate_wipe_tower_footprint(full);
    if (!has(footprint.depth)) return false;
    Vec3d               pos, size;
    WipeTowerRelocation relocation;
    const arrangement::ArrangePolygon ap = p->estimate_wipe_tower_polygon(full, plate, pos, size, 0, false, &relocation);
    const Vec3d origin = p->get_origin();
    out          = SliceV1::PrimeTower();
    out.x        = pos.x() + origin.x();
    out.y        = pos.y() + origin.y();
    out.width    = size.x();
    out.depth    = size.y();
    out.brim     = footprint.brim_width;
    out.rotation = gui_wipe_tower_rotation_deg(full);
    for (const Point& pt : ap.poly.contour.points)
        out.footprint.emplace_back(unscale<double>(pt.x()) + origin.x(), unscale<double>(pt.y()) + origin.y());
    // Both plate-local: the footprint is anchored at the stored position, the obstacles are the
    // objects' hulls grown by their brim and WIPE_TOWER_MARGIN (what a re-placed tower keeps clear of).
    out.overlaps = !intersection(Polygons{ ap.poly.contour }, p->wipe_tower_obstacles(full)).empty();
    return true;
}

// Top-down view of one plate: every instance registered on it with the convex hull of the
// transformed model (world mm), bounding box, position / Z rotation / uniform scale and the
// colour of its filament. The phone draws this and edits it through api_object_transform.
// PR D: "registered" includes the instances hanging over the plate's edge (they used to be left
// out, so a plate the slicer refused looked empty); `outside` is the slicer's own test
// (instance_outside_set, what greys Slice out), not a bounding-box guess.
RemoteAccess::ApiResponse RemoteAccess::api_plate_layout(int plate)
{
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out, plate]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plate < 0 || plate >= plates.get_plate_count()) return;
        PartPlate*      p  = plates.get_plate(plate);
        nlohmann::json& j  = *out;
        const BoundingBoxf3& pb = p->get_bounding_box(false);
        j["index"]     = plate;
        j["name"]      = p->get_plate_name();
        j["plate_box"] = { pb.min.x(), pb.min.y(), pb.max.x(), pb.max.y() };
        j["locked"]    = p->is_locked();
        j["exclude"]   = nlohmann::json::array();
        for (const BoundingBoxf3& e : p->get_exclude_areas())
            j["exclude"].push_back({ e.min.x(), e.min.y(), e.max.x(), e.max.y() });
        const ConfigOptionStrings* colors = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        const Selection& sel = plater->get_view3D_canvas3D()->get_selection();
        Model& model = plater->model();
        j["objects"] = nlohmann::json::array();
        for (size_t oi = 0; oi < model.objects.size(); ++oi) {
            ModelObject* o = model.objects[oi];
            for (size_t ii = 0; ii < o->instances.size(); ++ii) {
                if (!p->contain_instance((int) oi, (int) ii)) continue;
                nlohmann::json ji = layout_instance_json(o, oi, ii, colors);
                ji["outside"]  = !p->contain_instance_totally((int) oi, (int) ii);
                ji["selected"] = sel.is_single_full_instance() && sel.get_object_idx() == (int) oi && sel.get_instance_idx() == (int) ii;
                j["objects"].push_back(ji);
            }
        }
        SliceV1::PrimeTower tower; // slice_prime_tower: null when the plate prints none
        j["prime_tower"] = plate_prime_tower(plater, plate, tower) ? SliceV1::prime_tower_json(tower) : nlohmann::json();
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else if (out->empty()) { r.status = 404; r.body = json_error("no such plate"); }
    else r.body = out->dump();
    return r;
}

// PR D: the instances registered on no plate - pushed fully off every bed (a printer change to a
// smaller bed, a move off the plate) - in the layout's shape (world mm, the plate list's frame),
// each `outside: true`. Place loose objects (arrange?loose=1) picks them up; transform plate={i}
// centres one on a plate.
RemoteAccess::ApiResponse RemoteAccess::api_plates_loose()
{
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        const ConfigOptionStrings* colors = wxGetApp().preset_bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        const Selection& sel = plater->get_view3D_canvas3D()->get_selection();
        Model& model = plater->model();
        nlohmann::json& j = *out;
        j["objects"] = nlohmann::json::array();
        for (size_t oi = 0; oi < model.objects.size(); ++oi) {
            ModelObject* o = model.objects[oi];
            for (size_t ii = 0; ii < o->instances.size(); ++ii) {
                if (plates.find_instance((int) oi, (int) ii) >= 0) continue;
                nlohmann::json ji = layout_instance_json(o, oi, ii, colors);
                ji["outside"]  = true;
                ji["selected"] = sel.is_single_full_instance() && sel.get_object_idx() == (int) oi && sel.get_instance_idx() == (int) ii;
                j["objects"].push_back(ji);
            }
        }
        j["count"] = j["objects"].size();
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    r.body = out->dump();
    return r;
}

// Move / rotate / scale one instance the way the sidebar does it (selection + the canvas'
// do_move / do_rotate / do_scale, so undo, plate membership and dirty state follow).
// Form: obj=&inst=[&x=&y= (absolute instance position, mm)][&rz= (absolute Z rotation, deg)]
//       [&scale= (absolute uniform factor)][&center=1 (centre the model on its plate)]
//       [&plate= (PR D: centre it on that plate - how an object on no plate is brought back)]
RemoteAccess::ApiResponse RemoteAccess::api_object_transform(const std::string& form)
{
    auto get = [&](const char* k) { return query_param(form, k); };
    auto num = [&](const char* k, double def, bool& has) { const std::string v = get(k); has = !v.empty(); try { return has ? std::stod(v) : def; } catch (...) { has = false; return def; } };
    bool has_obj, has_inst, has_x, has_y, has_rz, has_scale, has_plate;
    const int    obj   = (int) num("obj", -1, has_obj);
    const int    inst  = (int) num("inst", 0, has_inst);
    const double x     = num("x", 0, has_x), y = num("y", 0, has_y), rz = num("rz", 0, has_rz), scale = num("scale", 1, has_scale);
    const int    to_plate = (int) num("plate", -1, has_plate);
    const bool   center   = get("center") == "1" || has_plate;
    ApiResponse r;
    if (!has_obj || obj < 0) { r.status = 400; r.body = json_error("obj is required"); return r; }
    if (has_scale && (scale < 0.01 || scale > 100)) { r.status = 400; r.body = json_error("scale must be between 0.01 and 100"); return r; }
    if (has_plate && to_plate < 0) { r.status = 400; r.body = json_error("plate must be a plate index"); return r; }
    if (!has_x && !has_y && !has_rz && !has_scale && !center) { r.status = 400; r.body = json_error("nothing to change"); return r; }
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater* plater = wxGetApp().plater();
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        Model& model = plater->model();
        if (obj >= (int) model.objects.size()) { *result = { 404, "no such object" }; return; }
        ModelObject* o = model.objects[obj];
        if (inst < 0 || inst >= (int) o->instances.size()) { *result = { 404, "no such instance" }; return; }
        if (has_plate && to_plate >= plater->get_partplate_list().get_plate_count()) { *result = { 404, "no such plate" }; return; }
        plater->select_view_3D("3D");
        GLCanvas3D* canvas = plater->get_view3D_canvas3D();
        Selection&  sel    = canvas->get_selection();
        sel.add_instance((unsigned) obj, (unsigned) inst, true);
        ModelInstance* mi = o->instances[inst];
        if (has_rz) {
            const double cur = mi->get_rotation().z() * 180.0 / M_PI;
            TransformationType t;
            t.set_relative();
            if (sel.is_single_full_instance()) t.set_independent();
            sel.setup_cache();
            sel.rotate(Vec3d(0, 0, (rz - cur) * M_PI / 180.0), t);
            plater->take_snapshot("Set Orientation", UndoRedo::SnapshotType::GizmoAction);
            canvas->do_rotate("");
        }
        if (has_scale) {
            TransformationType t; // absolute, world
            sel.setup_cache();
            sel.scale(Vec3d(scale, scale, scale), t);
            canvas->do_scale("Set Scale");
        }
        Vec3d target = mi->get_offset();
        bool  move   = false;
        if (has_x) { target.x() = x; move = true; }
        if (has_y) { target.y() = y; move = true; }
        if (center) {
            PartPlateList& plates = plater->get_partplate_list();
            // PR D: plate= names the plate; otherwise the plate it is on, or the one it hangs off
            // (find_instance_belongs alone sent an overhanging object to the current plate).
            int pi = has_plate ? to_plate : plates.find_instance_belongs(obj, inst);
            if (pi < 0) pi = plates.find_instance(obj, inst);
            PartPlate*     p      = pi >= 0 ? plates.get_plate(pi) : plates.get_curr_plate();
            const BoundingBoxf3  bb = o->instance_bounding_box(inst);
            const BoundingBoxf3& pb = p->get_bounding_box(false);
            target.x() += pb.center().x() - bb.center().x();
            target.y() += pb.center().y() - bb.center().y();
            move = true;
        }
        if (move) {
            const Vec3d cur = mi->get_offset();
            TransformationType t;
            t.set_relative();
            sel.setup_cache();
            sel.translate(target - cur, t);
            plater->take_snapshot("Set Position", UndoRedo::SnapshotType::GizmoAction);
            canvas->do_move("");
        }
        canvas->set_as_dirty();
        const Vec3d off = mi->get_offset();
        (*out)["offset"] = { off.x(), off.y(), off.z() };
        (*out)["rz"]     = mi->get_rotation().z() * 180.0 / M_PI;
        (*out)["scale"]  = mi->get_scaling_factor().x();
        (*out)["plate"]  = plater->get_partplate_list().find_instance_belongs(obj, inst);
        std::string undo_label; // PR D: what POST /api/undo?expect= takes back
        plater->undo_redo_topmost_string_getter(true, undo_label);
        (*out)["undo_label"] = undo_label;
        *result = { 200, "" };
    }, 60000);
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// slice_prime_tower: move plate `plate`'s prime tower, as dragging it in the 3D view does. Form x=&y=:
// the anchor in the layout's frame (world mm). The PC selects that plate (as Arrange does), takes an
// undo snapshot (which records every plate's tower position), stores the position and reloads the
// scene, whose clamp keeps the tower on the plate - a drop just past the edge snaps onto it, one far
// out is re-placed clear of the objects - and stores where it ended up. Answers {prime_tower,
// undo_label}, prime_tower where it is now.
RemoteAccess::ApiResponse RemoteAccess::api_plate_prime_tower(int plate, const std::string& form)
{
    auto num = [&](const char* k, bool& has) {
        const std::string v = query_param(form, k);
        has = !v.empty();
        try { return has ? std::stod(v) : 0.; } catch (...) { has = false; return 0.; }
    };
    bool         has_x, has_y;
    const double x = num("x", has_x), y = num("y", has_y);
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        const int      count  = plates.get_plate_count();
        const bool     valid  = plate >= 0 && plate < count;
        SliceV1::PrimeTower tower;
        const bool has_tower = valid && plate_prime_tower(plater, plate, tower);
        const SliceV1::Refusal refusal = SliceV1::prime_tower_move_check(plate, count, has_x, has_y, x, y, has_tower,
                                                                         valid && plates.get_plate(plate)->is_locked(),
                                                                         plater->is_background_process_slicing());
        if (!refusal.ok()) { *result = { refusal.status, refusal.error }; return; }
        plater->select_view_3D("3D");
        if (plates.get_curr_plate_index() != plate && plater->select_plate(plate) != 0) { *result = { 500, "could not select the plate" }; return; }
        const Vec3d origin = plates.get_plate(plate)->get_origin();
        plater->take_snapshot("Move Prime Tower");
        DynamicPrintConfig& proj_cfg = wxGetApp().preset_bundle->project_config;
        const ConfigOptionFloat tx(x - origin.x()), ty(y - origin.y());
        proj_cfg.option<ConfigOptionFloats>("wipe_tower_x", true)->set_at(&tx, plate, 0);
        proj_cfg.option<ConfigOptionFloats>("wipe_tower_y", true)->set_at(&ty, plate, 0);
        GLCanvas3D* canvas = plater->get_view3D_canvas3D();
        canvas->reload_scene(true); // clamps the tower onto the plate and stores where it lands
        plater->update();           // the print picks the new position up, as after a drag
        canvas->set_as_dirty();
        if (!plate_prime_tower(plater, plate, tower)) { *result = { 500, "the prime tower is gone" }; return; }
        (*out)["prime_tower"] = SliceV1::prime_tower_json(tower);
        std::string undo_label;
        plater->undo_redo_topmost_string_getter(true, undo_label);
        (*out)["undo_label"] = undo_label;
        *result = { 200, "" };
    }, 60000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// ------------------------------------------------------- arrange (PR D) ----

// Ends an arrange / orient job once the UI job worker has applied it. It rides on a marker job
// queued right behind the desktop's own ArrangeJob / OrientJob: the worker finalizes jobs in queue
// order on the GUI thread, so the marker's finalize means the arrange is on the plates. A queue that
// is cleared before that (another arrange, a project load: Worker::cancel_all) drops the marker
// without finalizing it, and this guard's destructor ends the job as cancelled instead of leaving it
// running for ever.
struct PlateJobEnd
{
    int  id;
    bool ended { false };
    explicit PlateJobEnd(int id) : id(id) {}
    ~PlateJobEnd()
    {
        if (!ended) RemoteAccess::get().finish_plate_job(id, "cancelled", "another task on the PC replaced it", nlohmann::json());
    }
};

// Arrange (or orient) plate `plate` exactly as its Arrange / Orient icon does (select the plate,
// PREPARE_STATE_MENU: only that plate), or with `loose` place the loose instances - on no plate, or
// over the edge of an unlocked plate - into free space without moving anything else
// (Plater::arrange_loose; plates are added when nothing has room). The toolbar's Arrange all, which
// re-arranges every plate, is not offered: from a phone it moved objects people had placed. The
// Plater takes the undo snapshot and queues the job on the UI worker; this answers at once with the
// job, which /api/jobs/{id} follows.
RemoteAccess::ApiResponse RemoteAccess::api_plate_arrange(int plate, bool loose, bool orient)
{
    // Orient all is the toolbar's Orient over the selection (or everything without one): which
    // objects it turns depends on what the PC has selected, so the phone orients one plate only.
    if (orient && loose) { ApiResponse r; r.status = 400; r.body = json_error("orient takes one plate"); return r; }
    const bool all = loose; // past the checks that only concern one plate
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([this, result, out, plate, all, orient]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        if (plate < 0 || plate >= plates.get_plate_count()) { *result = { 404, "no such plate" }; return; }
        if (plater->model().objects.empty()) { *result = { 409, "nothing to arrange" }; return; }
        Worker& worker = plater->get_ui_job_worker();
        // can_arrange(): objects and an idle worker - the same test that enables the toolbar button.
        if (!plater->can_arrange()) { *result = { 409, "the PC is busy with another task; try again" }; return; }
        PartPlate* p = plates.get_plate(plate);
        if (!all && p->empty()) { *result = { 409, "plate is empty" }; return; }
        // The job itself only shows a notification for a locked plate and does nothing.
        if (!all && p->is_locked()) { *result = { 409, "plate is locked" }; return; }
        if (all && plate_membership(plater).place == 0) { *result = { 409, "no object is off a plate" }; return; }
        plater->select_view_3D("3D");
        if (!all && plates.get_curr_plate_index() != plate && plater->select_plate(plate) != 0) { *result = { 500, "could not select the plate" }; return; }
        take_error();
        if (all) plater->arrange_loose();
        else {
            plater->set_prepare_state(GUI::Job::PREPARE_STATE_MENU);
            if (orient) plater->orient(); else plater->arrange();
        }
        if (worker.is_idle()) { *result = { 409, "the PC did not start it; try again" }; return; }
        Job job;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            job.id    = m_next_job++;
            job.plate = all ? -1 : plate;
            job.kind  = orient ? "orient" : "arrange";
            job.state = "running";
            job.text  = orient ? "orienting" : "arranging";
            m_jobs.push_back(job);
            if (m_jobs.size() > 50)
                m_jobs.erase(m_jobs.begin());
        }
        auto end = std::make_shared<PlateJobEnd>(job.id);
        queue_job(worker, [](GUI::Job::Ctl&) {}, [end](bool canceled, std::exception_ptr&) {
            end->ended = true;
            Plater* plater = wxGetApp().plater();
            // An error the job wanted to show (show_error) while nobody was at the PC; with the
            // window shown the desktop shows it itself.
            const std::string shown = RemoteAccess::get().take_error();
            RemoteAccess::get().finish_plate_job(end->id, canceled ? "cancelled" : shown.empty() ? "done" : "error", shown,
                                                 plater ? plate_membership_json(plater) : nlohmann::json());
        });
        std::string undo_label;
        plater->undo_redo_topmost_string_getter(true, undo_label);
        (*out)["job"]        = job.id;
        (*out)["plate"]      = job.plate;
        (*out)["kind"]       = job.kind;
        (*out)["undo_label"] = undo_label; // what POST /api/undo?expect= takes back
        *result = { 200, "" };
    }, 30000, orient ? "starting an orient" : "starting an arrange");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

void RemoteAccess::finish_plate_job(int id, const std::string& state, const std::string& error, const nlohmann::json& result)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (Job& j : m_jobs)
        if (j.id == id && j.state == "running") {
            j.state   = state;
            j.percent = state == "done" ? 100 : j.percent;
            j.text    = state;
            j.error   = error;
            j.result  = result;
        }
    BOOST_LOG_TRIVIAL(info) << "RemoteAccess: job " << id << " " << state << (error.empty() ? "" : ": " + error);
}

// The object list's Printable toggle (ObjectList::toggle_printable_state) for one instance, or every
// instance of the object without inst=. Form: obj=[&inst=]&on=1|0. Undoable like the desktop's.
RemoteAccess::ApiResponse RemoteAccess::api_object_printable(const std::string& form)
{
    auto get = [&](const char* k) { return query_param(form, k); };
    auto idx = [&](const char* k, int def) { const std::string v = get(k); try { return v.empty() ? def : std::stoi(v); } catch (...) { return -2; } };
    const int         obj  = idx("obj", -1);
    const int         inst = idx("inst", -1);
    const std::string on   = get("on");
    ApiResponse r;
    if (obj < 0) { r.status = 400; r.body = json_error("obj is required"); return r; }
    if (inst < -1) { r.status = 400; r.body = json_error("inst must be an instance index"); return r; }
    if (on != "1" && on != "0") { r.status = 400; r.body = json_error("on must be 1 or 0"); return r; }
    const bool printable = on == "1";
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater* plater = wxGetApp().plater();
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        Model& model = plater->model();
        if (obj >= (int) model.objects.size()) { *result = { 404, "no such object" }; return; }
        ModelObject* o = model.objects[obj];
        if (inst >= (int) o->instances.size()) { *result = { 404, "no such instance" }; return; }
        plater->take_snapshot(""); // the object list's own (unnamed) snapshot
        for (int i = 0; i < (int) o->instances.size(); ++i)
            if (inst < 0 || i == inst) {
                o->instances[i]->printable = printable;
                if (ObjectList* list = wxGetApp().obj_list()) list->update_printable_state(obj, i);
            }
        plater->get_view3D_canvas3D()->update_instance_printable_state_for_objects({ (size_t) obj });
        plater->update();
        plater->reload_paint_after_background_process_apply();
        (*out)["obj"]       = obj;
        (*out)["inst"]      = inst;
        (*out)["printable"] = printable;
        (*out)["plate"]     = plater->get_partplate_list().find_instance(obj, inst < 0 ? 0 : inst);
        *result = { 200, "" };
    }, 30000);
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// One undo step, as Ctrl+Z in the 3D view. expect= (the undo_label an arrange, orient or transform
// answered with) must still name the topmost step, or nothing is undone (409 with the step's label):
// a phone's Undo never takes back what somebody did at the PC since.
RemoteAccess::ApiResponse RemoteAccess::api_undo(const std::string& expect)
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto label  = std::make_shared<std::string>();
    bool ok     = run_on_main([result, label, expect]() {
        Plater* plater = wxGetApp().plater();
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        if (!plater->get_ui_job_worker().is_idle()) { *result = { 409, "the PC is busy with another task; try again" }; return; }
        plater->select_view_3D("3D");
        plater->undo_redo_topmost_string_getter(true, *label);
        if (!plater->can_undo()) { *result = { 409, "nothing to undo" }; return; }
        if (!SliceV1::undo_matches(expect, *label)) { *result = { 409, "the last change on the PC is not the one to undo" }; return; }
        plater->undo();
        *result = { 200, "" };
    }, 30000, "an undo");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    nlohmann::json j;
    if (result->first != 200) {
        j["error"] = result->second;
        j["label"] = *label;
        r.status   = result->first;
        r.body     = j.dump();
        return r;
    }
    j["ok"]    = true;
    j["label"] = *label;
    r.body     = j.dump();
    return r;
}

// ------------------------------------------------- plates, objects and save (PR G) ----
// EdgeSlicerApp docs/design_native_slice_parity.md section 6.1 (G8-G10). Each does what the PC's
// own control does, through the same Plater calls, so undo, plate membership, the object list and
// the dirty flag follow; the checks that need no Plater are SliceV1's.

static std::string hub_save_stamp()
{
    std::time_t t = std::time(nullptr);
    std::tm     tm {};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    return stamp;
}

// <datadir>/hub/saves/<leaf>, creating the folder.
static wxString hub_save_path(const std::string& leaf)
{
    boost::system::error_code ig;
    fs::create_directories(RemoteHub::saves_dir(), ig);
    return wxString::FromUTF8((fs::path(RemoteHub::saves_dir()) / leaf).string());
}

// Where a project that was never saved is saved for the phone (POST /project/save, /quit,
// /project/open): <datadir>/hub/saves/Untitled_<stamp>.3mf.
static wxString untitled_save_path()
{
    return hub_save_path(std::string("Untitled_") + hub_save_stamp() + ".3mf");
}

// A remote save must never open a file dialog on the PC (review B-2). A project opened from a
// ZIP makes Plater::save_project(false) ask Save As, so it is named into <datadir>/hub/saves
// (<stem>_<stamp>.3mf), the way a never-saved project is, and the flag is cleared. Returns the
// previous name and flag so a failed save can put them back.
struct RemoteSaveTarget
{
    bool     new_file      = false;
    bool     from_zip      = false;
    wxString old_filename;
};
static RemoteSaveTarget prepare_remote_save(Plater* plater)
{
    RemoteSaveTarget t;
    t.old_filename = plater->get_project_filename(".3mf");
    t.new_file     = t.old_filename.IsEmpty();
    t.from_zip     = plater->opened_from_zip();
    if (t.new_file)
        plater->set_project_filename(untitled_save_path());
    else if (t.from_zip)
        plater->set_project_filename(hub_save_path(zip_remote_save_name(t.old_filename.ToUTF8().data(), hub_save_stamp())));
    if (t.from_zip)
        plater->set_opened_from_zip(false);
    return t;
}
static void undo_remote_save(Plater* plater, const RemoteSaveTarget& t)
{
    if (!t.new_file && !t.from_zip)
        return;
    plater->set_project_filename(t.old_filename);
    if (t.from_zip)
        plater->set_opened_from_zip(true);
}

// An edit waits for the PC: not while it slices, nor while an arrange, orient or other UI task runs.
static std::pair<int, std::string> edit_blocked(Plater* plater)
{
    if (plater->is_background_process_slicing()) return { 409, "slicing in progress" };
    if (!plater->get_ui_job_worker().is_idle()) return { 409, "the PC is busy with another task; try again" };
    return { 200, "" };
}

static std::string topmost_undo_label(Plater* plater)
{
    std::string label;
    plater->undo_redo_topmost_string_getter(true, label);
    return label;
}

// The toolbar's Add plate (Plater::priv::on_action_add_plate): an undo step, a new plate at the end,
// selected.
RemoteAccess::ApiResponse RemoteAccess::api_plate_add()
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, out]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        const SliceV1::Refusal no = SliceV1::plate_add_check(plates.get_plate_count(), (int) PartPlateList::MAX_PLATES_COUNT);
        if (!no.ok()) { *result = { no.status, no.error }; return; }
        plater->select_view_3D("3D");
        plater->take_snapshot("add partplate");
        const int index = plates.create_plate();
        if (index < 0) { *result = { 500, "the PC did not add a plate" }; return; }
        plater->select_plate(index);
        plater->update();
        (*out)["index"]      = index;
        (*out)["plates"]     = plates.get_plate_count();
        (*out)["undo_label"] = topmost_undo_label(plater);
        *result = { 200, "" };
    }, 30000, "adding a plate");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// The plate's Delete icon (Plater::delete_plate, which stops a background slice first). The PC keeps
// the plate's objects: they end up off every plate (loose), where Place loose objects finds them.
// objects=delete deletes them first, as one Delete of them all would - two undo steps then, listed
// newest first in undo_labels.
RemoteAccess::ApiResponse RemoteAccess::api_plate_delete(int plate, const std::string& objects, bool confirm)
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        Model& model = plater->model();
        // Every instance registered on the plate (those hanging over its edge too).
        std::vector<std::pair<int, int>> on;
        int                              cut = 0;
        if (plate >= 0 && plate < plates.get_plate_count()) {
            PartPlate* p = plates.get_plate(plate);
            for (size_t oi = 0; oi < model.objects.size(); ++oi)
                for (size_t ii = 0; ii < model.objects[oi]->instances.size(); ++ii)
                    if (p->contain_instance((int) oi, (int) ii)) {
                        on.emplace_back((int) oi, (int) ii);
                        if (model.objects[oi]->is_cut()) ++cut;
                    }
        }
        const SliceV1::Refusal no = SliceV1::plate_delete_check(plate, plates.get_plate_count(), (int) on.size(), objects, confirm, cut);
        if (!no.ok()) { *result = { no.status, no.error }; return; }
        plater->select_view_3D("3D");
        std::vector<std::string> labels;
        if (objects == "delete" && !on.empty()) {
            Selection& sel = plater->get_view3D_canvas3D()->get_selection();
            sel.remove_all();
            for (const auto& oi : on) sel.add_instance((unsigned) oi.first, (unsigned) oi.second, false);
            plater->remove_selected();
            labels.push_back(topmost_undo_label(plater));
        }
        if (plater->delete_plate(plate) != 0) { *result = { 500, "the PC did not delete the plate" }; return; }
        labels.insert(labels.begin(), topmost_undo_label(plater));
        (*out)["plates"]      = plates.get_plate_count();
        (*out)["loose_count"] = plate_membership(plater).loose;
        (*out)["undo_label"]  = labels.front();
        (*out)["undo_labels"] = labels;
        *result = { 200, "" };
    }, 60000, "deleting a plate");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// Plate Settings' name (PartPlate::set_plate_name). The PC takes no undo step for it; the project
// becomes dirty so a save keeps it.
// Work List (design tests/design_work_list_queue.md, PR 4): "plate -> store". The plate's file is
// exported the way its send would upload it and handed to the hub's Work List as a manual job;
// nothing is sent to a printer and nothing starts. Form: [printer={id}] (a Bambu dev_id, sm:<id>,
// ph:<id>; "selected" = as the print button's drop-down: the printer selected in the slicer, else the
// pool; empty, "host" or "connect" = the pool of the plate's model), [name=] (the file's name),
// [notify=0] (no notification on the PC). PC only: the hub's phone allow-list does not carry it.
RemoteAccess::ApiResponse RemoteAccess::api_plate_worklist(int plate, const std::string& form)
{
    WorkListPlate::Options o;
    o.choice.printer_id = query_param(form, "printer");
    if (o.choice.printer_id == "selected") {
        o.choice.printer_id.clear();
        o.selected_printer = true;
    }
    o.file_name         = query_param(form, "name");
    o.notify            = query_param(form, "notify") != "0";
    ApiResponse r;
    if (plate < 0) { r.status = 404; r.body = json_error("no such plate"); return r; }
    const WorkListPlate::Result res = WorkListPlate::add_plate_blocking(plate, o);
    nlohmann::json j;
    j["ok"]      = res.status == 200;
    j["message"] = res.message;
    j["target"]  = res.where;
    if (!res.job_id.empty()) j["id"] = res.job_id;
    if (res.status != 200) j["error"] = res.message;
    r.status = res.status == 200 ? 200 : (res.status > 0 ? res.status : 502);
    r.body   = j.dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_plate_rename(int plate, const std::string& name)
{
    const std::string clean  = SliceV1::clean_plate_name(name);
    auto              result = std::make_shared<std::pair<int, std::string>>(500, "");
    bool              ok     = run_on_main([=]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plate < 0 || plate >= plates.get_plate_count()) { *result = { 404, "no such plate" }; return; }
        PartPlate* p = plates.get_plate(plate);
        if (p->get_plate_name() != clean) {
            p->set_plate_name(clean);
            plater->set_plater_dirty(true);
            plater->get_view3D_canvas3D()->set_as_dirty();
        }
        *result = { 200, "" };
    }, 15000, "renaming a plate");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    nlohmann::json j;
    j["index"] = plate;
    j["name"]  = clean;
    r.body     = j.dump();
    return r;
}

// The bed types a plate may take on this printer, as Plate Settings lists them (PlateBedTypes, the
// dialog's own names); empty when the printer has a single bed type.
static nlohmann::json plate_bed_types_json()
{
    nlohmann::json out = nlohmann::json::array();
    PresetBundle* bundle = wxGetApp().preset_bundle;
    const PlateBedTypes::Allowed allowed = PlateBedTypes::allowed_bed_types(bundle->printers.get_edited_preset().config, bundle->is_bbl_vendor());
    if (!PlateBedTypes::supports_bed_type_choice(allowed)) return out;
    std::vector<BedType> types;
    if (!allowed.any && !allowed.types.empty())
        types = allowed.types;
    else
        for (int i = int(btDefault) + 1; i < int(btCount); ++i) types.push_back(BedType(i));
    for (BedType bt : types)
        out.push_back({ {"id", SliceV1::bed_type_id(bt)}, {"label", PlateSettingsDialog::to_bed_type_name(bt).ToUTF8().data()} });
    return out;
}

// A plate's bed type: id and label of the one in use, own = the plate sets it (false: it follows the
// project's). Null when the printer has a single bed type.
static nlohmann::json plate_bed_type_json(PartPlate* p, bool choice)
{
    if (!choice) return nullptr;
    const BedType own = p->get_bed_type(false), used = p->get_bed_type(true);
    return { {"id", SliceV1::bed_type_id(used)}, {"label", PlateSettingsDialog::to_bed_type_name(used).ToUTF8().data()}, {"own", own != btDefault} };
}

// Plate Settings' bed type (PartPlate::set_bed_type, which also invalidates the plate's slice when
// the bed type in use changes). bed_type=default puts the plate back on the project's.
RemoteAccess::ApiResponse RemoteAccess::api_plate_bed_type(int plate, const std::string& bed_type)
{
    const int bt     = SliceV1::bed_type_from_id(bed_type);
    auto      result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto      out    = std::make_shared<nlohmann::json>();
    if (bt < 0) { ApiResponse r; r.status = 400; r.body = json_error("unknown bed_type: use an id from bed_types on /api/plates, or default"); return r; }
    bool ok = run_on_main([=]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        if (plate < 0 || plate >= plates.get_plate_count()) { *result = { 404, "no such plate" }; return; }
        PresetBundle* bundle = wxGetApp().preset_bundle;
        const PlateBedTypes::Allowed allowed = PlateBedTypes::allowed_bed_types(bundle->printers.get_edited_preset().config, bundle->is_bbl_vendor());
        if (!PlateBedTypes::supports_bed_type_choice(allowed)) { *result = { 409, "this printer has a single bed type" }; return; }
        if (!PlateBedTypes::is_allowed(allowed, BedType(bt))) { *result = { 400, "this printer does not take that bed type" }; return; }
        PartPlate* p = plates.get_plate(plate);
        if (p->get_bed_type(false) != BedType(bt)) {
            p->set_bed_type(BedType(bt));
            plater->update_project_dirty_from_presets();
            plater->set_plater_dirty(true);
            plater->update();
        }
        (*out)["index"]    = plate;
        (*out)["bed_type"] = plate_bed_type_json(p, true);
        *result = { 200, "" };
    }, 30000, "setting a bed type");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// Delete in the 3D view / object list (Plater::remove_selected over the selection): the whole object,
// or with inst= that one instance (the object stays while it has others). Form: obj=[&inst=].
RemoteAccess::ApiResponse RemoteAccess::api_object_delete(const std::string& form)
{
    auto get = [&](const char* k) { return query_param(form, k); };
    auto idx = [&](const char* k, int def) { const std::string v = get(k); try { return v.empty() ? def : std::stoi(v); } catch (...) { return -2; } };
    const int obj  = idx("obj", -1);
    const int inst = idx("inst", -1);
    ApiResponse r;
    if (obj < 0) { r.status = 400; r.body = json_error("obj is required"); return r; }
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater* plater = wxGetApp().plater();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        Model&      model     = plater->model();
        const int   objects   = (int) model.objects.size();
        const int   instances = obj < objects ? (int) model.objects[obj]->instances.size() : 0;
        const SliceV1::Refusal no = SliceV1::object_delete_check(obj, objects, inst, instances, obj < objects && model.objects[obj]->is_cut());
        if (!no.ok()) { *result = { no.status, no.error }; return; }
        PartPlateList& plates = plater->get_partplate_list();
        const int      plate  = plates.find_instance(obj, inst < 0 ? 0 : inst);
        plater->select_view_3D("3D");
        Selection& sel = plater->get_view3D_canvas3D()->get_selection();
        if (inst < 0) sel.add_object((unsigned) obj, true);
        else          sel.add_instance((unsigned) obj, (unsigned) inst, true);
        plater->remove_selected();
        (*out)["objects"]    = model.objects.size();
        (*out)["plate"]      = plate;
        (*out)["undo_label"] = topmost_undo_label(plater);
        *result = { 200, "" };
    }, 30000, "deleting an object");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// Clone (Ctrl+K, Selection::clone): count copies of one instance as new objects, each pasted into the
// nearest free space on that instance's plate. It goes through the PC's object clipboard, as Clone
// does. Arranging afterwards is POST /plates/{i}/arrange. Form: obj=&inst=[&count=1..50].
RemoteAccess::ApiResponse RemoteAccess::api_object_duplicate(const std::string& form)
{
    auto get = [&](const char* k) { return query_param(form, k); };
    auto idx = [&](const char* k, int def) { const std::string v = get(k); try { return v.empty() ? def : std::stoi(v); } catch (...) { return -2; } };
    const int obj   = idx("obj", -1);
    const int inst  = idx("inst", 0);
    const int count = idx("count", 1);
    ApiResponse r;
    if (obj < 0) { r.status = 400; r.body = json_error("obj is required"); return r; }
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([=]() {
        Plater* plater = wxGetApp().plater();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        Model&    model     = plater->model();
        const int objects   = (int) model.objects.size();
        const int instances = obj < objects ? (int) model.objects[obj]->instances.size() : 0;
        const SliceV1::Refusal no = SliceV1::object_duplicate_check(obj, objects, inst, instances, count);
        if (!no.ok()) { *result = { no.status, no.error }; return; }
        PartPlateList& plates = plater->get_partplate_list();
        int            plate  = plates.find_instance_belongs(obj, inst);
        if (plate < 0) plate = plates.find_instance(obj, inst);
        plater->select_view_3D("3D");
        // The paste fills the current plate's free space: make it the instance's plate.
        if (plate >= 0 && plates.get_curr_plate_index() != plate && plater->select_plate(plate) != 0) { *result = { 500, "could not select the plate" }; return; }
        Selection& sel = plater->get_view3D_canvas3D()->get_selection();
        sel.add_instance((unsigned) obj, (unsigned) inst, true);
        const size_t before = model.objects.size();
        sel.clone(count);
        nlohmann::json added = nlohmann::json::array();
        for (size_t i = before; i < model.objects.size(); ++i) added.push_back(i);
        if (added.empty()) { *result = { 500, "the PC made no copy" }; return; }
        (*out)["added"]      = added;
        (*out)["plate"]      = plates.get_curr_plate_index();
        (*out)["undo_label"] = topmost_undo_label(plater);
        *result = { 200, "" };
    }, 60000, "duplicating an object");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = out->dump();
    return r;
}

// Save project (Ctrl+S, Plater::save_project): to its own file, or a project never saved to
// <datadir>/hub/saves (new_file true). No Save As from the phone.
RemoteAccess::ApiResponse RemoteAccess::api_project_save()
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    take_error();
    bool ok = run_on_main([result, out]() {
        Plater* plater = wxGetApp().plater();
        *result = edit_blocked(plater);
        if (result->first != 200) return;
        if (plater->model().objects.empty()) { *result = { 409, "the project is empty" }; return; }
        const RemoteSaveTarget target = prepare_remote_save(plater);
        if (plater->save_project(false) != wxID_YES) {
            undo_remote_save(plater, target);
            *result = { 500, "the project was not saved" };
            return;
        }
        (*out)["project"]  = plater->get_project_filename(".3mf").ToUTF8().data();
        (*out)["new_file"] = target.new_file;
        if (target.from_zip) (*out)["from_zip"] = true;
        (*out)["dirty"]    = plater->is_project_dirty();
        *result = { 200, "" };
    }, 15 * 60 * 1000, "saving the project"); // big projects take a while to save
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    const std::string shown = take_error();
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second + (shown.empty() ? "" : ": " + shown)); return r; }
    r.body = out->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_printers(int plate, bool watching, const std::string& account_word)
{
    // `watching`: somebody is looking (the app, the hub page, the Printers tab - not the hub's own
    // background poll, which says watching=0 when nobody is). That is a request for an Elegoo
    // printer's connection (describe_hosts below); a poll nobody looks at only reads what is known.
    auto out      = std::make_shared<nlohmann::json>();
    auto targets  = std::make_shared<std::vector<RemoteControl::HostTarget>>();
    auto lan_name = std::make_shared<std::string>();
    const U1AccountRows::Want want = U1AccountRows::want_of(account_word, watching);
    auto account  = std::make_shared<std::shared_ptr<SnapmakerAccount::Account>>();
    bool ok  = run_on_main([out, targets, lan_name, plate, want, account]() {
        nlohmann::json& j = *out;
        j["printers"]     = nlohmann::json::array();
        if (want.rows) *account = SnapmakerAccount::current();
        *lan_name         = RemoteSend::lan_upload_name(plate);
        DeviceManager* dm = wxGetApp().getDeviceManager();
        // The printer preset's print host and the connected Snapmaker are printers too (RemoteSend).
        // `plate` (from ?plate=) says which plate the upload_name defaults are for; -1 = the current one.
        struct HostsAtEnd { nlohmann::json& list; int plate; ~HostsAtEnd() { try { RemoteSend::list_hosts(list, plate); } catch (...) {} } } hosts_at_end { j["printers"], plate };
        try { RemoteControl::list_host_targets(*targets); } catch (...) {} // where to ask those two what they are doing
        // Every printer id set up here, offline ones included, so the hub can tell a printer that
        // is off from one that was removed (RemoteHub::Testing::configured_row_fate). The rows
        // are all set up by definition and are added at the end; this adds the Bambu printers no
        // row is drawn for while they are off: the account's whole cloud list, and every LAN
        // printer saved with an access code, found on the LAN or not. Without a Bambu sign-in the
        // cloud list is unknown, so cloud-bound Bambu rows are left alone ("bambu_cloud" in
        // configured_unsure_kinds). std::map storage: these inserts leave hosts_at_end's
        // reference to j["printers"] valid.
        j["configured"]              = nlohmann::json::array();
        j["configured_unsure_kinds"] = nlohmann::json::array();
        if (!dm) {
            j["configured_unsure_kinds"].push_back("bambu");
            j["configured_unsure_kinds"].push_back("bambu_cloud");
            return;
        }
        if (!wxGetApp().is_user_login()) j["configured_unsure_kinds"].push_back("bambu_cloud");
        for (const auto& kv : dm->userMachineList)
            if (!kv.first.empty()) j["configured"].push_back(kv.first);
        for (const auto& kv : dm->localMachineList)
            if (!kv.first.empty() && kv.second && kv.second->has_access_right() && !kv.second->is_pretend()) j["configured"].push_back(kv.first);
        if (AppConfig* cfg = wxGetApp().app_config)
            for (const auto& kv : cfg->get_local_machines())
                if (!kv.first.empty()) j["configured"].push_back(kv.first);
        MachineObject* selected = dm->get_selected_machine();
        std::map<std::string, MachineObject*> all = dm->get_my_machine_list();
        for (const auto& kv : dm->get_local_machine_list())
            all.insert(kv);
        // Removed on the Printers tab (Log out): left out while it is still logged out, even if it
        // keeps announcing itself on the LAN. Logged in again (the Device tab, its access code)
        // clears the tombstone and it is listed as before.
        nlohmann::json removed = PrintersMonitor::load_tombstones(RemoteHub::removed_printers_path());
        bool           removed_changed = false;
        for (const auto& kv : all) {
            MachineObject* m = kv.second;
            if (!m || m->is_pretend()) continue; // a test copy's pretend printer stays in its window
            if (PrintersMonitor::tombstoned(removed, m->dev_id, "")) {
                if (!m->has_access_right()) continue;
                removed_changed |= PrintersMonitor::clear_tombstone(removed, m->dev_id, "");
            }
            nlohmann::json p;
            p["id"]           = m->dev_id;
            p["name"]         = m->dev_name;
            p["model"]        = m->printer_type;
            // The friendly name ("Bambu Lab H2C") next to the code ("O1C2"): what the Printers tab
            // and the app show. A newer hardware revision ("O1C2-V2") resolves through its parent.
            {
                std::string display = DeviceManager::get_printer_display_name(m->printer_type);
                if (display.empty() && !m->printer_type.empty()) {
                    const std::string parent = DeviceManager::parse_printer_type(m->printer_type);
                    if (!parent.empty()) display = DeviceManager::get_printer_display_name(parent);
                }
                if (!display.empty()) p["model_name"] = display;
            }
            p["online"]       = m->is_online();
            p["connected"]    = m->is_connected();
            // The status word and `printing` from one decision (BambuCloudWatch::row_status): a
            // cloud printer that has not reported yet used to say printing: true (the cloud list's
            // task_status, through is_in_printing's fallback) next to an empty status. Now the row
            // says what the list says, and `status_source` and `report_age_s` say how much is behind
            // it - the hub marks a row whose report is missing or old as stale (printers_json).
            {
                const BambuCloudWatch::RowStatus rs = BambuCloudWatch::row_status(m->print_status, m->iot_print_status);
                p["status"]        = rs.status;
                p["printing"]      = rs.printing;
                p["status_source"] = rs.source;
                p["report_age_s"]  = m->m_push_count > 0 ?
                                         (long long) std::chrono::duration_cast<std::chrono::seconds>(
                                             std::chrono::system_clock::now() - m->last_push_time).count() :
                                         (long long) -1;
                // The Work List (design 4.2 rule 3): only the printer's own push over a live
                // session is a watched fact, dated when it arrived.
                p["watched"]   = m->is_connected() && rs.source == "report";
                p["status_at"] = m->m_push_count > 0 ? (long long) std::chrono::system_clock::to_time_t(m->last_push_time) : 0LL;
            }
            p["percent"]      = m->mc_print_percent;
            p["left_time_s"]  = m->mc_left_time;
            p["layer"]        = m->curr_layer;
            p["total_layers"] = m->total_layers;
            p["task"]         = m->subtask_name;
            p["bed_temp"]     = m->bed_temp;
            p["bed_target"]   = m->bed_temp_target;
            // The LAN address, when this PC knows it - a LAN-mode printer always has it, and a
            // cloud-bound one usually does too once discovery or a previous LAN session has seen it.
            // This is what lets the hub join a Bambu printer to the camera streams.json added for
            // its address (RemoteHub::summary_json); never invented when the printer object has none.
            // Like the Device tab's live view (MediaPlayCtrl::SetMachineObject), a cloud-bound printer
            // whose discovery never arrived falls back to the address it reports itself. The row also
            // says which LAN liveview the printer reported (no secret): what the hub derives the app's
            // camera from (RemoteHub::Testing::derive_camera, tests/design_app_add_camera.md).
            {
                std::string lv;
                switch (m->liveview_local) {
                case MachineObject::LVL_Rtsps: lv = "rtsps"; break;
                case MachineObject::LVL_Rtsp: lv = "rtsp"; break;
                case MachineObject::LVL_Local: lv = "local"; break;
                case MachineObject::LVL_Disable: lv = "off"; break;
                default:
                    // LVL_None: "none" once the printer has reported to this window (it offers no LAN
                    // stream), "" while nothing has arrived yet (the hub then keeps what it knew).
                    if (m->m_push_count > 0) lv = "none";
                    break;
                }
                const RemoteHub::Testing::BambuCameraRow cam =
                    RemoteHub::Testing::bambu_camera_row(m->dev_ip, m->net_reported_ip, lv, m->has_ipcam);
                if (!cam.ip.empty()) p["ip"] = cam.ip;
                p["camera_hint"] = nlohmann::json::parse(cam.camera_hint);
            }
            p["nozzles"]      = nlohmann::json::array();
            for (const Extder& e : m->m_extder_data.extders) {
                nlohmann::json n;
                n["temp"]   = e.temp;
                n["target"] = e.target_temp;
                p["nozzles"].push_back(n);
            }
            // The Work List's nozzle check (PR 6): every nozzle diameter the printer reports - the
            // rack's too - as BambuReprint's per-extruder check reads them, but as a set: which file
            // extruder is which side is that check's business, right before a send.
            {
                nlohmann::json diameters = nlohmann::json::array();
                for (const Nozzle& n : m->m_nozzle_data.nozzles)
                    if (n.is_normal() && n.diameter > 0.f) diameters.push_back(std::round(n.diameter * 100.0) / 100.0);
                if (diameters.empty())
                    for (const Extder& e : m->m_extder_data.extders) {
                        if (e.current_nozzle_type == ntUndefine || !(e.current_nozzle_diameter > 0.f)) {
                            diameters = nlohmann::json::array(); // one unknown: no list at all
                            break;
                        }
                        diameters.push_back(std::round(e.current_nozzle_diameter * 100.0) / 100.0);
                    }
                if (!diameters.empty()) {
                    p["nozzle_diameters"] = diameters;
                    p["nozzle_order"]     = m->m_extder_data.total_extder_count <= 1 && diameters.size() == 1 ? "extruder" : "any";
                }
            }
            // The cloud's picture of the running plate, when the cloud told us about this job (the
            // Device tab shows the same one). LAN-only and SD-card jobs have none.
            if (m->slice_info && m->is_in_printing() && !m->is_sdcard_printing()) {
                const std::string& u = m->slice_info->thumbnail_url;
                if (u.compare(0, 8, "https://") == 0 && u.size() < 4096) p["cover_url"] = u;
            }
            p["selected"] = (selected == m);
            // Work List PR 8b: what an automatic start needs to know beyond the send capabilities -
            // the extruders and the H2C rack (which nozzle a job uses), whether a full report (AMS,
            // spools) arrived on this session, and whether the printer is updating, calibrating or
            // changing filament (busy whatever its print state word says, as BambuReprint refuses it).
            p["extruder_count"] = m->m_extder_data.total_extder_count;
            p["nozzle_rack"]    = m->has_nozzle_rack();
            p["full_report"]    = m->m_full_report_seen;
            // The first extruder's nozzle type (hardness): BambuReprint passes an unreported one for a
            // person's send; an automatic start needs it (auto_start_refusal), so the hub waits for it.
            p["nozzle_type_known"] = !m->m_extder_data.extders.empty() && m->m_extder_data.extders[0].current_nozzle_type != ntUndefine;
            p["device_busy"]    = m->is_in_upgrading() || m->is_system_printing() || m->ams_status_main == AMS_STATUS_MAIN_FILAMENT_CHANGE;
            RemoteSend::describe_bambu(m, p);    // kind, send capabilities, option defaults
            RemoteControl::describe_bambu(m, p); // can_pause / can_resume / can_stop, stage, print error
            j["printers"].push_back(p);
        }
        if (removed_changed) PrintersMonitor::save_tombstones(RemoteHub::removed_printers_path(), removed);
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    // The U1s only the Snapmaker account leads to answer while the others are asked below.
    const auto account_asked = std::chrono::steady_clock::now();
    if (want.rows) {
        U1AccountRows::board().ask(*account, want.ask);
        (*out)["account"] = *account != nullptr && !(*account)->ended(); // for the hub: U1AccountRows::Reader
    }
    // The Snapmakers on the LAN: listing them probes each one over HTTP (4 s timeout) when the
    // 4 s status cache is stale, so it belongs on this request thread, never on the GUI one - on
    // the GUI thread every Devices-page poll from the phone parked the window for the length of
    // the probes and the queue never drained (2026-09-06 "not responding"). They go first, as the
    // list had them before.
    {
        nlohmann::json lan = nlohmann::json::array();
        try { SnapmakerLan::list_printers(lan); } catch (...) {}
        nlohmann::json merged = nlohmann::json::array();
        for (nlohmann::json& p : lan) {
            if (p.value("kind", std::string()) == "snapmaker") p["upload_name"] = *lan_name;
            merged.push_back(std::move(p));
        }
        for (nlohmann::json& p : (*out)["printers"]) merged.push_back(std::move(p));
        (*out)["printers"] = std::move(merged);
    }
    // A print host has no live status in the app: ask it over Moonraker's HTTP API from this
    // request thread, never from the GUI one (api_snapmaker_devices probes the same way).
    try { RemoteControl::describe_hosts(*targets, (*out)["printers"], watching); } catch (...) {}
    // One card per printer: the Device tab's connect (often through the Snapmaker cloud) gives way
    // to the same printer's LAN card while that one answers.
    try { SnapmakerLan::prefer_lan((*out)["printers"]); } catch (...) {}
    if (want.rows) {
        if (want.ask == U1AccountRows::Ask::Look)
            U1AccountRows::board().wait(2500 - (int) std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - account_asked).count());
        try { U1AccountRows::add_rows((*out)["printers"], U1AccountRows::rows(U1AccountRows::board().printers())); } catch (...) {}
    }
    // Work List PR 12: what the printer behind a Snapmaker cloud connect says about itself (row["cloud"]).
    try {
        for (nlohmann::json& p : (*out)["printers"]) SnapmakerCloudRoute::describe_row(p, watching);
        U1AccountRows::fold_connect((*out)["printers"]);
    } catch (...) {}
    // Skip objects v1: every row carries skip_objects. The Moonraker rows have theirs by now; a
    // Bambu row left the push it was read with (P1), answered here because it may read the skip
    // index or the G-code archive; what is left (a print host that is not a Klipper one, the Device tab's connect
    // through the Snapmaker cloud) cannot skip objects from here.
    try {
        for (nlohmann::json& p : (*out)["printers"]) {
            if (!p.is_object()) continue;
            if (p.contains(RemoteControl::BAMBU_SKIP_PUSH)) {
                const nlohmann::json push = p[RemoteControl::BAMBU_SKIP_PUSH];
                p.erase(RemoteControl::BAMBU_SKIP_PUSH);
                try {
                    p["skip_objects"] = RemoteControl::bambu_skip_row(push);
                } catch (...) {
                    p["skip_objects"] = SkipObjects::unavailable_json("not_from_edgeslicer", SkipObjects::Bambu::Msg::JOB_UNREADABLE);
                }
            }
            // A ph:<id> device, whatever it speaks and whether it answered: read-only here.
            if (SkipObjects::read_only_target(p.value("id", std::string()))) {
                p["skip_objects"] = SkipObjects::unavailable_json("unsupported", SkipObjects::Msg::READ_ONLY);
                continue;
            }
            if (p.contains("skip_objects")) continue;
            const std::string kind = p.value("kind", std::string());
            if (kind == "bambu") // a row no live printer object stands behind: nothing to send through
                p["skip_objects"] = SkipObjects::unavailable_json("offline", SkipObjects::Msg::OFFLINE);
            else if (p.contains("online") && p["online"].is_boolean() && !p["online"].get<bool>())
                p["skip_objects"] = SkipObjects::unavailable_json("offline", SkipObjects::Msg::OFFLINE);
            else
                p["skip_objects"] = SkipObjects::unavailable_json("unsupported", kind == "connect" ? SkipObjects::Msg::NOT_ON_LAN
                                                                                                  : SkipObjects::Msg::NOT_KLIPPER);
        }
    } catch (...) {}
    // The person's own names (Printers tab "Rename"): on every row, so the tab, the hub's /summary
    // and the app all show them; the printer's own name stays as reported_name.
    try {
        PrintersMonitor::apply_aliases((*out)["printers"], PrintersMonitor::load_store_file(RemoteHub::printer_aliases_path()));
    } catch (...) {}
    // Removed on the Printers tab or from the phone: never reported again, whichever cache or
    // source still holds it (the removal reaches the stores it knows; this catches the rest). Its
    // id is then not on `configured` either, so the hub does not keep a row for it.
    try {
        const nlohmann::json removed = PrintersMonitor::load_tombstones(RemoteHub::removed_printers_path());
        if (PrintersMonitor::filter_tombstoned((*out)["printers"], removed) > 0 && (*out).contains("configured") &&
            (*out)["configured"].is_array()) {
            nlohmann::json kept = nlohmann::json::array();
            for (const nlohmann::json& id : (*out)["configured"])
                if (!(id.is_string() && PrintersMonitor::tombstoned(removed, id.get<std::string>(), ""))) kept.push_back(id);
            (*out)["configured"] = std::move(kept);
        }
    } catch (...) {}
    // Every row says whether its state is a watched fact (the Work List, design 4.2 rule 3). A
    // source that did not say is not watched: unknown is never idle.
    for (nlohmann::json& p : (*out)["printers"])
        if (p.is_object() && !p.contains("watched")) p["watched"] = false;
    // Every row is a printer set up here (see `configured` above).
    if ((*out).contains("configured") && (*out)["configured"].is_array())
        for (const nlohmann::json& p : (*out)["printers"])
            if (p.is_object() && p.contains("id") && p["id"].is_string()) (*out)["configured"].push_back(p["id"]);
    r.body = out->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_slice(int plate, bool all)
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    bool ok     = run_on_main([result, plate, all]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        if (plater->is_background_process_slicing()) { *result = { 409, "already slicing" }; return; }
        if (!all && (plate < 0 || plate >= plates.get_plate_count())) { *result = { 404, "no such plate" }; return; }
        if (all && !plater->has_sliceable_plate_for_slice_all()) { *result = { 409, "nothing to slice" }; return; }
        if (!all) {
            if (!plates.get_plate(plate)->has_printable_instances()) { *result = { 409, "plate is empty" }; return; }
            plater->select_plate(plate);
        }
        plater->exit_gizmo();
        plater->update(true, true);
        // Synchronous, not posted: the pre-slice confirms (temperature mixing, memory) then run
        // inside this request's auto-confirm scope instead of after it.
        SimpleEvent evt(all ? EVT_GLTOOLBAR_SLICE_ALL : EVT_GLTOOLBAR_SLICE_PLATE);
        plater->GetEventHandler()->ProcessEvent(evt);
        *result = { 200, "" };
    }, 60000, "starting a slice");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.id    = m_next_job++;
        job.plate = all ? -1 : plate;
        job.state = "running";
        m_jobs.push_back(job);
        if (m_jobs.size() > 50)
            m_jobs.erase(m_jobs.begin());
    }
    nlohmann::json j;
    j["job"]   = job.id;
    j["plate"] = job.plate;
    r.body     = j.dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_jobs(int id)
{
    ApiResponse r;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto to_json = [](const Job& j) {
        nlohmann::json o;
        o["id"] = j.id; o["plate"] = j.plate; o["kind"] = j.kind; o["state"] = j.state; o["percent"] = j.percent;
        o["text"] = j.text; o["error"] = j.error;
        if (j.kind == "send" || j.kind == "control") { o["printer"] = j.printer; o["mode"] = j.mode; o["result"] = j.result; }
        if (j.kind == "control") o["action"] = j.mode; // pause | resume | stop, under its own name
        if (j.kind == "arrange" || j.kind == "orient") o["result"] = j.result; // PR D: plates, loose_count, blocked afterwards
        return o;
    };
    if (id < 0) {
        nlohmann::json j;
        j["jobs"] = nlohmann::json::array();
        for (const Job& job : m_jobs) j["jobs"].push_back(to_json(job));
        r.body = j.dump();
        return r;
    }
    for (const Job& job : m_jobs)
        if (job.id == id) { r.body = to_json(job).dump(); return r; }
    r.status = 404;
    r.body   = json_error("no such job");
    return r;
}

// filament_type of a filament preset by name (PLA, PETG-HF, ...), "" when there is no such preset.
// The edited copy wins for the selected one, so an unsaved type change shows as the sidebar has it.
static std::string filament_type_of(PresetBundle& bundle, const std::string& name)
{
    const Preset* p = bundle.filaments.find_preset(name, false);
    if (p == nullptr) return "";
    if (bundle.filaments.get_selected_preset_name() == name) p = &bundle.filaments.get_edited_preset();
    const auto* t = p->config.option<ConfigOptionStrings>("filament_type");
    return t != nullptr && !t->values.empty() ? t->values.front() : std::string();
}

// slice_v1: cancel a running slice job exactly as the desktop's slicing notification's Cancel does
// (Plater::cancel_slicing -> BackgroundSlicingProcess::stop). Slicing "all" stops there as well:
// a cancelled plate ends the run on the desktop too. Send and control jobs are not cancellable here.
RemoteAccess::ApiResponse RemoteAccess::api_job_cancel(int id)
{
    ApiResponse r;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const Job* found = nullptr;
        for (const Job& job : m_jobs)
            if (job.id == id) found = &job;
        if (found == nullptr) { r.status = 404; r.body = json_error("no such job"); return r; }
        if (found->kind != "slice") { r.status = 409; r.body = json_error("only a slice job can be cancelled"); return r; }
        if (found->state != "running") { r.status = 409; r.body = json_error("the slice is no longer running"); return r; }
    }
    auto outcome = std::make_shared<int>(0); // 1 stopped, 2 nothing running, 3 between plates
    bool ok      = run_on_main([outcome]() {
        Plater* plater = wxGetApp().plater();
        if (!plater->is_background_process_slicing()) { *outcome = 2; return; }
        *outcome = plater->cancel_slicing() ? 1 : 3;
    }, 30000, "cancelling a slice");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (*outcome == 3) { r.status = 409; r.body = json_error("the slicer is between two plates; try again"); return r; }
    std::string state;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (Job& job : m_jobs)
            if (job.kind == "slice" && job.state == "running" && (*outcome == 1 || job.id == id)) {
                // The completion event that follows (note_slice_done) only touches running jobs,
                // so this is final. With nothing slicing any more the job was stale: end it too.
                job.state = "cancelled";
                job.text  = "cancelled";
            }
        for (const Job& job : m_jobs)
            if (job.id == id) state = job.state;
    }
    nlohmann::json j;
    j["ok"]    = true;
    j["job"]   = id;
    j["state"] = state;
    r.body     = j.dump();
    return r;
}

// slice_v1: what the native results screen shows for a sliced plate (EdgeSlicerApp
// docs/design_native_slice.md 3.3). The numbers are the desktop's: the cost is compute_cost() of the
// plate's own processor result, as the preview's cost panel and the plate's total_cost use, so user
// price / machine-rate overrides (CostOverrides, applied to the config the plate was sliced with)
// are already in it; fees and markup are the cost panel's price_plate() for this plate.
RemoteAccess::ApiResponse RemoteAccess::api_plate_result(int plate)
{
    auto out = std::make_shared<nlohmann::json>();
    auto err = std::make_shared<int>(0);
    bool ok  = run_on_main([out, err, plate]() {
        Plater*        plater = wxGetApp().plater();
        PresetBundle*  bundle = wxGetApp().preset_bundle;
        PartPlateList& plates = plater->get_partplate_list();
        if (plate < 0 || plate >= plates.get_plate_count()) { *err = 1; return; }
        PartPlate* p = plates.get_plate(plate);
        const GCodeProcessorResult* res = p->get_slice_result();
        if (!p->is_slice_result_valid() || res == nullptr) { *err = 2; return; }

        SliceV1::ResultInput in;
        in.index     = plate;
        in.result_id = res->id;
        if (!res->filename.empty()) {
            boost::system::error_code ec;
            const auto size = boost::filesystem::file_size(boost::filesystem::path(res->filename), ec);
            if (!ec) in.gcode_bytes = (long long) size;
        }
        const ConfigOptionStrings* colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
            SliceV1::SlotInfo s;
            s.preset = bundle->filament_presets[i];
            s.type   = filament_type_of(*bundle, s.preset);
            s.color  = (colors && i < colors->values.size()) ? colors->values[i] : "";
            in.slots.push_back(s);
        }
        // The warnings the desktop's notifications showed for this plate's slice: the current
        // warnings of the plate's Print steps and of every object's steps (Plater::priv::
        // on_slicing_update pushes exactly these), so not one the user switched off in Preferences.
        if (Print* print = p->fff_print()) {
            auto add = [&in](const PrintStateBase::StateWithWarnings& st, const std::string& object) {
                for (const auto& w : st.warnings) {
                    if (!w.current || slicing_warning_switched_off(wxGetApp().app_config, w.message_id)) continue;
                    SliceV1::PlateWarning pw;
                    pw.code     = "slicing";
                    pw.severity = w.level == PrintStateBase::WarningLevel::CRITICAL ? "error" : "warning";
                    pw.text     = w.message;
                    pw.object   = object;
                    in.warnings.push_back(pw);
                }
            };
            for (int s = 0; s < int(psCount); ++s)
                add(print->step_state_with_warnings(PrintStep(s)), std::string());
            for (const PrintObject* po : print->objects()) {
                const std::string name = po->model_object() ? po->model_object()->name : std::string();
                for (int s = 0; s < int(posCount); ++s)
                    add(po->step_state_with_warnings(PrintObjectStep(s)), name);
            }
        }
        const PlateCounts     counts  = count_plate_items(plater->model(), [p](int o, int i) { return p->contain_instance(o, i); });
        const PricingSettings pricing = plater->model().pricing.resolve(CostOverrides::global()->pricing());
        *out = SliceV1::result_json(*res, in, counts, pricing);
    }, 15000, "reading a plate's result");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (*err == 1) { r.status = 404; r.body = json_error("no such plate"); return r; }
    if (*err == 2) { r.status = 404; r.body = json_error("plate is not sliced"); return r; }
    r.body    = out->dump();
    r.headers = SliceV1::result_cache_headers(SliceV1::etag_of(r.body));
    return r;
}

std::pair<int, std::string> RemoteAccess::monitor_printers()
{
    QuietRequests quiet;
    const ApiResponse r = api_printers(-1);
    return { r.status, r.body };
}

std::pair<int, std::string> RemoteAccess::monitor_control(const std::string& printer, const std::string& action, bool confirm)
{
    // Only the tab's three verbs; the id is checked again (and looked up) by RemoteControl::prepare.
    if (action != "pause" && action != "resume" && action != "stop")
        return { 400, json_error("unknown action") };
    QuietRequests quiet;
    const ApiResponse r = api_printer_control(printer, "action=" + action + (confirm ? "&confirm=1" : ""));
    return { r.status, r.body };
}

std::pair<int, std::string> RemoteAccess::monitor_skip_objects(const std::string& printer, const std::vector<std::string>& ids)
{
    QuietRequests quiet;
    const ApiResponse r = api_printer_control(printer, SkipObjects::control_form(ids));
    return { r.status, r.body };
}

std::pair<int, std::string> RemoteAccess::remove_printer(const nlohmann::json& row)
{
    const std::string                    id   = row.is_object() ? row.value("id", std::string()) : std::string();
    const PrintersMonitor::RemovalPlan    plan = PrintersMonitor::removal_plan(row);
    if (plan.mode == PrintersMonitor::RemovalPlan::Mode::Explain) {
        nlohmann::json e;
        e["error"]       = plan.reason;
        e["reason_kind"] = plan.reason_kind;
        return { 409, e.dump() };
    }
    auto done = std::make_shared<std::vector<std::string>>();
    // AppConfig and the device manager are the GUI thread's.
    if (!plan.bambu_dev_id.empty() || plan.app_config_devices) {
        const bool ok = run_on_main([plan, done]() { PrinterRowsBridge::remove_on_gui_thread(plan, *done); }, 15000, "removing a printer");
        if (!ok) return { 503, json_error("the slicer is busy") };
    }
    PrinterRowsBridge::remove_files(plan, id, *done);
    BOOST_LOG_TRIVIAL(info) << "RemoteAccess: removed printer " << id.substr(0, 6) << "... (" << done->size() << " stores)";
    nlohmann::json j;
    j["ok"]          = true;
    j["id"]          = id;
    j["done"]        = *done;
    j["logout"]      = plan.mode == PrintersMonitor::RemovalPlan::Mode::Logout;
    j["reason_kind"] = plan.reason_kind;
    return { 200, j.dump() };
}

RemoteAccess::ApiResponse RemoteAccess::api_printer_remove(const std::string& printer)
{
    ApiResponse r;
    // The row as the slicer lists it right now - never a description the caller sends.
    const ApiResponse list = api_printers(-1, false);
    nlohmann::json    row;
    try {
        const nlohmann::json j = nlohmann::json::parse(list.body);
        for (const nlohmann::json& p : j.value("printers", nlohmann::json::array()))
            if (p.is_object() && p.value("id", std::string()) == printer) { row = p; break; }
    } catch (...) {}
    if (!row.is_object()) { r.status = 404; r.body = json_error("no such printer"); return r; }
    const auto res = remove_printer(row);
    r.status = res.first;
    r.body   = res.second;
    return r;
}

std::pair<int, std::string> RemoteAccess::monitor_job(int id)
{
    if (id <= 0) return { 404, json_error("no such job") };
    const ApiResponse r = api_jobs(id);
    return { r.status, r.body };
}

// ------------------------------------------------------- the G-code archive ----

// Every file this PC has sent to a printer while the archive was on (Preferences > Ultra >
// G-Code Archive), newest first. The sidecar is handed out as it is, minus this PC's own paths:
// the phone gets an id and a file name, never a place on the disk. Stage 2 (Reprints) sends one
// of these back to a printer; nothing here starts a print.
RemoteAccess::ApiResponse RemoteAccess::api_archive(const std::string& printer)
{
    ApiResponse    r;
    nlohmann::json j;
    j["enabled"] = GcodeArchive::enabled();
    j["max"]     = GcodeArchive::max_records();
    j["records"] = nlohmann::json::array();
    for (const GcodeArchive::Record& rec : GcodeArchive::list(printer)) {
        nlohmann::json o = rec.json;
        o.erase("path"); // a sidecar never holds one, but never hand one out either
        o.erase("project_path");
        o["has_thumbnail"] = rec.has_thumbnail;
        o["exists"]        = rec.file_present;
        j["records"].push_back(o);
    }
    r.body = j.dump();
    return r;
}

// One record, the same shape as a row of GET /api/archive. `exists` says whether the file is
// still on disk, which is the difference between a row that can be reprinted and one that cannot.
RemoteAccess::ApiResponse RemoteAccess::api_archive_one(const std::string& id)
{
    ApiResponse                r;
    const GcodeArchive::Record rec = GcodeArchive::find(id);
    if (rec.id.empty()) { r.status = 404; r.body = json_error("no such record"); return r; }
    nlohmann::json o = rec.json;
    o.erase("path");
    o.erase("project_path");
    o["has_thumbnail"] = rec.has_thumbnail;
    o["exists"]        = rec.file_present;
    r.body = o.dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_archive_thumbnail(const std::string& id)
{
    ApiResponse                r;
    const GcodeArchive::Record rec = GcodeArchive::find(id);
    if (rec.id.empty() || !rec.has_thumbnail) { r.status = 404; r.body = json_error("no thumbnail for this record"); return r; }
    boost::nowide::ifstream f(rec.thumbnail_path.c_str(), std::ios::binary);
    if (!f) { r.status = 404; r.body = json_error("no thumbnail for this record"); return r; }
    std::stringstream ss;
    ss << f.rdbuf();
    r.type = "image/png";
    r.body = ss.str();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_archive_delete(const std::string& id)
{
    ApiResponse r;
    // A delete that fails has two quite different causes, and the phone showed the same words for
    // both: the record is genuinely gone (someone else deleted it, retention dropped it), or it is
    // right there in the listing and the files under it would not go. Say which.
    const bool known = !GcodeArchive::find(id).id.empty();
    if (!GcodeArchive::remove(id)) {
        r.status = known ? 500 : 404;
        r.body   = json_error(known ? "the stored file could not be deleted - it may be open in another program, "
                                      "or the archive folder is read-only"
                                    : "no such record - it may already have been deleted");
        return r;
    }
    nlohmann::json j;
    j["deleted"] = id;
    r.body       = j.dump();
    return r;
}

// Stage 2: send an archived file again. The bytes in the record are the payload - nothing is
// re-sliced, no project has to be open, and the plater is not touched at all - but from the job id
// onwards this is the same send as /api/plates/{i}/send: the same single-flight lock, the same
// RemoteSend::run() on its own thread, the same /api/jobs/{id} progress. Form: [printer=<id>]
// [&mode=upload|print]&confirm=1[&force=1][&dry_run=1][&name=][&mapping=0:1,1:2]
// [&unload_at_end=0|1]; `printer` and
// every option not given fall back to the record.
RemoteAccess::ApiResponse RemoteAccess::api_archive_send(const std::string& id, const std::string& form_body)
{
    ApiResponse r;
    auto get = [&](const char* k) { return query_param(form_body, k); };
    RemoteSend::Request req;
    req.record  = id;
    req.plate   = -1;
    req.printer = get("printer");
    req.mode    = get("mode");
    req.confirm = get("confirm") == "1";
    req.force   = get("force") == "1";
    req.dry_run = get("dry_run") == "1";
    req.name    = get("name");
    req.mapping = get("mapping");
    req.unload_at_end = get("unload_at_end");
    // A Bambu printer: the AMS slot per filament (the preview's "mapping", edited or not) and the
    // print options; anything not given is what the desktop's send dialog would pick.
    auto tri = [&](const char* k) { const std::string v = get(k); return v.empty() ? -1 : ((v == "1" || v == "true") ? 1 : 0); };
    req.ams_mapping        = get("ams_mapping");
    req.bed_leveling       = tri("bed_leveling");
    req.flow_cali          = tri("flow_cali");
    req.timelapse          = tri("timelapse");
    req.use_ams            = tri("use_ams");
    req.nozzle_offset_cali = tri("nozzle_offset_cali");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_send_running) { r.status = 409; r.body = json_error("a send is already running; wait for it to finish"); return r; }
        m_send_running = true; // reserved until the job ends, or preparing fails below
    }
    // Preparing a reprint reads the archive and asks the printer what it holds; neither wants the
    // GUI thread, and the run_on_main rule says network I/O never runs on it. RemoteSend::
    // prepare_from_record steps onto it only for the printer preset.
    std::shared_ptr<RemoteSend::Prepared> p;
    std::pair<int, std::string>           result(500, "not run");
    take_error();
    try {
        result = RemoteSend::prepare_from_record(req, p);
    } catch (const std::exception& e) {
        result = { 500, std::string("preparing the reprint failed: ") + e.what() };
    } catch (...) {
        result = { 500, "preparing the reprint failed" };
    }
    if (result.first != 200 || !p) {
        { std::lock_guard<std::mutex> lock(m_mutex); m_send_running = false; }
        const std::string shown = take_error();
        r.status = result.first == 200 ? 500 : result.first;
        r.body   = json_error(result.second + (shown.empty() ? "" : ": " + shown));
        return r;
    }
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.id      = m_next_job++;
        job.plate   = -1;
        job.kind    = "send";
        job.state   = "running";
        job.printer = p->printer_id;
        job.mode    = p->mode;
        job.text    = "starting";
        m_jobs.push_back(job);
        if (m_jobs.size() > 50)
            m_jobs.erase(m_jobs.begin());
    }
    const int        jid = job.id;
    RemoteSend::Sink sink;
    sink.progress = [this, jid](int pct, const std::string& text) { update_job(jid, pct, text); };
    sink.done     = [this, jid](bool ok, const std::string& error, const nlohmann::json& res) { finish_job(jid, ok, error, res); };
    std::thread([p, sink]() { RemoteSend::run(p, sink); }).detach();
    nlohmann::json j;
    j["job"]     = jid;
    j["plate"]   = -1;      // a reprint has no plate: the same shape, an index that says so
    j["record"]  = p->record_id;
    j["kind"]    = p->kind;
    j["printer"] = p->printer_name;
    j["mode"]    = p->mode;
    j["dry_run"] = p->dry_run;
    r.body       = j.dump();
    return r;
}

// Work List PR 5: execute a manual Start the hub authorised. Form: ticket=<32 hex>. Answers 200 at
// once (the hub is waiting on this call); a worker then redeems the ticket at the hub (single use),
// prepares the queued job's own file (RemoteSend::prepare_from_payload - never forced, always a
// print), runs the same RemoteSend::run() as a phone send under the same single-flight lock, and
// reports the end back to the hub: sent, failed (refused before anything left the PC) or lost (it
// went wrong after the transfer began: the printer may have it). SNORCA_SEND_DRYRUN=1 still forces a
// dry run; EDGE_WORKLIST_NO_DISPATCH=1 refuses every dispatch.
RemoteAccess::ApiResponse RemoteAccess::api_worklist_dispatch(const std::string& form_body)
{
    using json = nlohmann::json;
    ApiResponse       r;
    const std::string ticket = query_param(form_body, "ticket");
    if (!WorkListDispatch::valid_ticket(ticket)) { r.status = 400; r.body = json_error("not a dispatch ticket"); return r; }
    if (RemoteHub::no_hub()) {
        r.status = 409;
        r.body   = json_error("this copy does not own the hub, so it does not send Work List jobs");
        return r;
    }
    if (const char* off = std::getenv("EDGE_WORKLIST_NO_DISPATCH"); off && std::string(off) == "1") {
        r.status = 409;
        r.body   = json_error("Work List sends are switched off in this window (EDGE_WORKLIST_NO_DISPATCH)");
        return r;
    }
    // Follow-up on #1566: the hidden dispatcher takes nothing before its start-up has settled or while
    // it asks for attention (the hub does not offer it then; this is the backstop).
    if (is_dispatcher()) {
        bool attention = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            attention = m_needs_attention;
        }
        if (attention || !wxGetApp().startup_settled()) {
            r.status = 409;
            r.body   = json_error("this hidden EdgeSlicer is not ready to send (still starting, or it needs a person)");
            return r;
        }
    }
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_send_running) { r.status = 409; r.body = json_error("a send is already running; wait for it to finish"); return r; }
        m_send_running = true; // released by finish_job()
        job.id      = m_next_job++;
        job.plate   = -1;
        job.kind    = "send";
        job.state   = "running";
        job.mode    = "print";
        job.text    = "Work List: picking up the job";
        m_jobs.push_back(job);
        if (m_jobs.size() > 50) m_jobs.erase(m_jobs.begin());
    }
    const int jid = job.id;
    std::thread([this, ticket, jid]() {
        auto hub_post = [](const std::string& sub, const json& body) {
            std::pair<int, std::string> res(502, std::string());
            try { res = RemoteHub::worklist_call("POST", sub, body.dump()); } catch (...) {}
            return res;
        };
        // 1. The ticket, once.
        const auto rd = hub_post("/tickets/redeem", json{ { "ticket", ticket } });
        const json t  = json::parse(rd.second, nullptr, false);
        if (rd.first != 200 || !t.is_object()) {
            finish_job(jid, false, "the hub did not hand over the job (" + std::to_string(rd.first) + ")", json::object());
            return; // the hub fails the attempt itself when the ticket is not redeemed
        }
        const json        jobj    = t.value("job", json::object());
        const std::string job_id  = jobj.value("id", std::string());
        const std::string attempt = t.value("attempt", std::string());
        const std::string printer = t.value("printer", std::string());
        const bool        dry_run = t.value("dry_run", false);
        auto report = [job_id, attempt, hub_post](const std::string& result, const std::string& error, const json& details) {
            json o = { { "attempt", attempt }, { "result", result }, { "error", error } };
            if (details.is_object()) {
                if (details.contains("archived") && details["archived"].is_string()) o["archive_id"] = details["archived"];
                if (details.contains("history_uid") && details["history_uid"].is_string()) o["history_uid"] = details["history_uid"];
                if (details.contains("filename") && details["filename"].is_string()) o["file"] = details["filename"];
                else if (details.contains("upload_path") && details["upload_path"].is_string()) o["file"] = details["upload_path"];
                json d = json::object();
                for (const char* k : { "kind", "mode", "dry_run", "uploaded", "post_action", "two_step", "canvas_guard", "qidi_guard", "call" })
                    if (details.contains(k)) d[k] = details[k];
                o["details"] = d;
            }
            const auto res = hub_post("/jobs/" + job_id + "/outcome", o);
            if (res.first != 200) BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List outcome not taken by the hub: " << res.first;
        };
        // 1b. Work List PR 7: an automatic start is re-checked here, against this window's own live
        // row for the printer, right before anything is sent (design 4.3): online, watched and
        // fresh, not busy, no error, and its last job still the one the plate confirmation saw. A
        // printer that changed in between is not sent to: the attempt fails, nothing left the PC.
        const std::string trigger = t.value("trigger", std::string("manual"));
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: Work List send of job " << job_id << " (attempt " << attempt << ") on "
                                << (printer.compare(0, 3, "sm:") == 0 ? std::string("a Snapmaker") : printer)
                                << ", trigger " << trigger << (dry_run ? ", dry run" : "");
        // PR 8b: nothing the GUI is asked for during an automatic start may approve a question (any
        // dialog is answered with its do-nothing button and counted); a question that came up before
        // the send stops it (3b below).
        std::unique_ptr<RemoteAccess::DenyDialogsHere> deny;
        // PR 10: in the hidden dispatcher every ticket runs in the deny scope, and it takes automatic
        // ones only (the hub never hands it a person's Start; this is the second lock).
        const bool dispatcher = RemoteAccess::dispatcher_marker();
        if (trigger == "auto" || dispatcher) deny = std::make_unique<RemoteAccess::DenyDialogsHere>();
        if (dispatcher && trigger != "auto") {
            const std::string why = "Not sent: the hidden EdgeSlicer the Work List started only sends automatic starts. Start it from an open window.";
            BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List job " << job_id << ": " << why;
            report(dry_run ? "dry_run_failed" : "failed", why, json::object());
            finish_job(jid, false, why, json::object());
            return;
        }
        const unsigned denied_before = RemoteAccess::dialogs_denied();
        if (trigger == "auto" && !dry_run) {
            WorkList::Block why = WorkList::Block::StatusUnknown;
            std::string     words;
            try {
                const ApiResponse pr   = api_printers(-1, true, "known"); // never on a printer of the account
                const json        rows = json::parse(pr.body, nullptr, false);
                const WorkList::Time now = (WorkList::Time) std::time(nullptr);
                if (rows.is_object() && rows.contains("printers") && rows["printers"].is_array())
                    for (const json& row : rows["printers"])
                        if (row.is_object() && row.value("id", std::string()) == printer) {
                            const json ts = t.value("token_snapshot", json::object());
                            const WorkList::Snapshot snap{ ts.value("job", std::string()), ts.value("job_id", std::string()),
                                                           ts.value("state", std::string()) };
                            why = WorkList::executor_recheck(WorkList::printer_from_row(row, now), snap, now);
                        }
            } catch (...) {}
            if (why != WorkList::Block::None) {
                switch (why) {
                case WorkList::Block::PrinterOffline: words = "the printer went offline"; break;
                case WorkList::Block::PrinterBusy: words = "the printer is busy"; break;
                case WorkList::Block::NeedsAttention: words = "the printer reports an error"; break;
                case WorkList::Block::PlateNotCleared: words = "the printer printed something since the plate was confirmed"; break;
                default: words = "this window could not see the printer's current status"; break;
                }
                BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List automatic start of job " << job_id << " not sent: " << words;
                report("failed", "Not sent: at the last check " + words + ".", json::object());
                finish_job(jid, false, "Work List: not sent - " + words, json::object());
                return;
            }
        }
        // 2. The send the job asks for.
        const WorkListDispatch::SendPlan plan = WorkListDispatch::send_plan(jobj, printer, t.value("overrides", json::object()), dry_run);
        RemoteSend::Request req;
        req.plate              = -1;
        req.printer            = plan.printer;
        req.mode               = plan.mode;
        req.confirm            = true;
        req.dry_run            = plan.dry_run;
        req.name               = plan.name;
        req.mapping            = plan.mapping;
        // The sheet's (or the scheduler's) mapping names every filament; the job's own may leave some out.
        req.complete_mapping   = !t.value("overrides", json::object()).contains("mapping");
        req.ams_mapping        = plan.ams_mapping;
        req.unload_at_end      = plan.unload_at_end;
        req.bed_leveling       = plan.bed_leveling;
        req.flow_cali          = plan.flow_cali;
        req.timelapse          = plan.timelapse;
        req.use_ams            = plan.use_ams;
        req.nozzle_offset_cali = plan.nozzle_offset_cali;
        req.worklist_job       = job_id;
        req.worklist_input_hash = jobj.value("input_hash", std::string());
        // PR 12: the person's sheet said that the send goes through the Snapmaker cloud. Never by itself, whatever
        // the ticket says (the hub does not hand such a job out).
        req.allow_cloud = trigger != "auto" && !dispatcher && t.value("route", std::string()) == "cloud";
        // The warnings the person accepted on the sheet, and only a person's Start.
        if (trigger != "auto" && !dispatcher)
            req.accepted_warnings = WorkListDispatch::accepted_warnings(t.value("overrides", json::object()));
        if (trigger == "auto") { // PR 8b: what the hub verified, for the executor's last check
            const json ov = t.value("overrides", json::object());
            req.worklist_auto     = true;
            req.worklist_verified = ov.is_object() && ov.contains("verified") && ov["verified"].is_array() ? ov["verified"] : json::array();
            const json opts       = jobj.value("options", json::object());
            req.worklist_colour_ignore = opts.is_object() && opts.value("colour_match", std::string()) == "ignore";
        }
        GcodeArchive::Record payload;
        payload.path = t.value("payload_path", std::string());
        payload.file = t.value("payload_name", std::string());
        payload.size = t.value("payload_size", 0LL);
        payload.json = WorkListDispatch::payload_sidecar(jobj, printer);
        payload.json["title"] = jobj.value("title", std::string());
        std::shared_ptr<RemoteSend::Prepared> p;
        std::pair<int, std::string>           prep(500, "not run");
        update_job(jid, 1, "Work List: preparing the send");
        try {
            prep = RemoteSend::prepare_from_payload(req, payload, p);
        } catch (const std::exception& e) {
            prep = { 500, std::string("preparing the send failed: ") + e.what() };
        } catch (...) {
            prep = { 500, "preparing the send failed" };
        }
        if (prep.first != 200 || !p) {
            const std::string why = prep.first == 200 ? std::string("preparing the send failed") : prep.second;
            // Nothing was sent, and a person can put it right with another Start: back to Waiting.
            const bool returned = prep.first == RemoteSend::PREPARE_ROUTE_GONE || prep.first == RemoteSend::PREPARE_NEEDS_PERSON;
            report(dry_run ? "dry_run_failed" : returned ? "returned" : "failed", why, json::object());
            finish_job(jid, false, why, json::object());
            return;
        }
        // 3b. PR 8b: an automatic start that raised a question, or a Bambu one that would not go over
        // the printer's own LAN connection (start_local_print, no cloud fallback), is not sent.
        if (trigger == "auto") {
            std::string why;
            if (RemoteAccess::dialogs_denied() != denied_before)
                why = "Not sent by itself: a question came up while preparing it that needs a person at the PC.";
            else if (p->kind == "bambu" && (p->call != "start_local_print" || p->lan_fallback_to_cloud))
                why = "Not sent by itself: it would not go over the printer's own LAN connection.";
            if (!why.empty()) {
                BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List automatic start of job " << job_id << " not sent: " << why;
                report(dry_run ? "dry_run_failed" : "failed", why, json::object());
                finish_job(jid, false, why, json::object());
                return;
            }
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            for (Job& j : m_jobs)
                if (j.id == jid) j.printer = p->printer_id;
        }
        // 3. Run it, and say how it ended.
        auto max_pct = std::make_shared<std::atomic<int>>(0);
        RemoteSend::Sink sink;
        sink.progress = [this, jid, max_pct](int pct, const std::string& text) {
            if (pct > max_pct->load()) max_pct->store(pct);
            update_job(jid, pct, text);
        };
        const std::string kind = p->kind;
        const bool     automatic = trigger == "auto";
        const unsigned denied_at_send = RemoteAccess::dialogs_denied();
        sink.done = [this, jid, report, dry_run, max_pct, kind, automatic, denied_at_send, job_id](bool ok, const std::string& error,
                                                                                                  const nlohmann::json& res) {
            // PR 8b: a question the send itself raised (on this thread, inside the deny scope) was
            // answered with its do-nothing button; the send's own result says what that did. Logged so
            // a hand test can see it; nothing after this point is approved by itself either way.
            if (automatic && RemoteAccess::dialogs_denied() != denied_at_send)
                BOOST_LOG_TRIVIAL(warning) << "RemoteAccess: Work List automatic start of job " << job_id
                                           << ": a question came up during the send and was declined";
            // Past the start of the transfer, a failure may still have reached the printer.
            const bool transfer_started = WorkListDispatch::send_in_doubt(res, kind, max_pct->load());
            const bool dry = dry_run || (res.is_object() && res.value("dry_run", false));
            // PR 12: nothing was started, because the Device tab went to another printer meanwhile.
            const bool returned = !ok && !dry && !transfer_started && res.is_object() && res.value("returned", false);
            if (returned) report("returned", error, res);
            else report(dry ? (ok ? "dry_run" : "dry_run_failed") : WorkListDispatch::outcome_word(ok, false, transfer_started), error, res);
            finish_job(jid, ok, error, res);
        };
        RemoteSend::run(p, sink);
    }).detach();
    r.status = 200; // not 202: this router has no 202 status line (it would go out as 500)
    r.body   = json{ { "job", jid }, { "accepted", true } }.dump();
    return r;
}

// A Bambu reprint's mapping sheet, before anything is sent (RemoteSend::preview_record): the job
// read back from the archived .gcode.3mf, matched against the target printer's AMS the way the
// desktop's send dialog matches a plate. Form: [printer=<id>][&mode=print|upload][&ams_mapping=
// 0:0-2,1:1-0][&use_ams=&bed_leveling=&flow_cali=&timelapse=&nozzle_offset_cali=]. It selects the
// printer on the PC (which connects it, as picking it in the send dialog does) and may take a few
// seconds while the printer's status and, on an H2C, its nozzle-mapping answer arrive. Nothing is
// uploaded or started; /api/archive/{id}/send does that with the same form plus confirm=1.
RemoteAccess::ApiResponse RemoteAccess::api_archive_preview(const std::string& id, const std::string& form_body)
{
    ApiResponse r;
    auto get = [&](const char* k) { return query_param(form_body, k); };
    auto tri = [&](const char* k) { const std::string v = get(k); return v.empty() ? -1 : ((v == "1" || v == "true") ? 1 : 0); };
    RemoteSend::Request req;
    req.record             = id;
    req.plate              = -1;
    req.printer            = get("printer");
    req.mode               = get("mode");
    req.force              = get("force") == "1";
    req.ams_mapping        = get("ams_mapping");
    req.bed_leveling       = tri("bed_leveling");
    req.flow_cali          = tri("flow_cali");
    req.timelapse          = tri("timelapse");
    req.use_ams            = tri("use_ams");
    req.nozzle_offset_cali = tri("nozzle_offset_cali");
    // One preview at a time, and never while a send is running: both select a printer on the PC.
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_send_running) { r.status = 409; r.body = json_error("a send is already running; wait for it to finish"); return r; }
        m_send_running = true;
    }
    nlohmann::json              out;
    std::pair<int, std::string> result(500, "not run");
    take_error();
    try {
        result = RemoteSend::preview_record(req, out);
    } catch (const std::exception& e) {
        result = { 500, std::string("preparing the preview failed: ") + e.what() };
    } catch (...) {
        result = { 500, "preparing the preview failed" };
    }
    { std::lock_guard<std::mutex> lock(m_mutex); m_send_running = false; }
    if (result.first != 200) {
        const std::string shown = take_error();
        r.status = result.first;
        r.body   = json_error(result.second + (shown.empty() ? "" : ": " + shown));
        return r;
    }
    r.body = out.dump();
    return r;
}

// slice_v1: a plate send's mapping sheet, nothing sent (RemoteSend::preview_plate). Form
// printer={id}[&mode=print|upload][&live=1][&ams_mapping=][&mapping=][&use_ams=&bed_leveling=&flow_cali=
// &timelapse=&nozzle_offset_cali=][&force=1]. One preview or send at a time. A Bambu preview
// selects (connects) the printer only with live=1; otherwise it uses the PC's current state of it.
RemoteAccess::ApiResponse RemoteAccess::api_send_preview(int plate, const std::string& form_body)
{
    ApiResponse r;
    auto get = [&](const char* k) { return query_param(form_body, k); };
    auto tri = [&](const char* k) { const std::string v = get(k); return v.empty() ? -1 : ((v == "1" || v == "true") ? 1 : 0); };
    RemoteSend::Request req;
    req.plate              = plate;
    req.printer            = get("printer");
    req.mode               = get("mode");
    req.force              = get("force") == "1";
    req.ams_mapping        = get("ams_mapping");
    req.mapping            = get("mapping");
    req.unload_at_end      = get("unload_at_end");
    req.bed_leveling       = tri("bed_leveling");
    req.flow_cali          = tri("flow_cali");
    req.timelapse          = tri("timelapse");
    req.use_ams            = tri("use_ams");
    req.nozzle_offset_cali = tri("nozzle_offset_cali");
    // Only live=1 selects and connects a Bambu printer; otherwise the PC's current state of it is used.
    req.live               = get("live") == "1" || get("live") == "true";
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_send_running) { r.status = 409; r.body = json_error("a send is already running; wait for it to finish"); return r; }
        m_send_running = true;
    }
    nlohmann::json              out;
    std::pair<int, std::string> result(500, "not run");
    take_error();
    try {
        result = RemoteSend::preview_plate(req, out);
    } catch (const std::exception& e) {
        result = { 500, std::string("preparing the preview failed: ") + e.what() };
    } catch (...) {
        result = { 500, "preparing the preview failed" };
    }
    { std::lock_guard<std::mutex> lock(m_mutex); m_send_running = false; }
    if (result.first != 200) {
        const std::string shown = take_error();
        r.status = result.first;
        r.body   = json_error(result.second + (shown.empty() ? "" : ": " + shown));
        return r;
    }
    r.body = out.dump();
    return r;
}

// Send the sliced plate to a printer the way the desktop's Print / Send dialogs would, without
// showing them (RemoteSend). Form: printer=<id>&mode=upload|print[&confirm=1][&force=1][&dry_run=1]
// [&bed_leveling=&flow_cali=&timelapse=&vibration_cali=&use_ams=][&name=][&mapping=0:1,1:2]
// [&unload_at_end=0|1] (Snapmaker tool changers: the printer preset's own setting is the default).
// Returns a job id; the
// transfer runs on its own thread and /api/jobs/{id} follows it (kind send).
RemoteAccess::ApiResponse RemoteAccess::api_send(int plate, const std::string& form_body)
{
    // Agent test mode: refused before prepare(), which can already connect to a Bambu printer.
    if (Slic3r::AgentTestMode::refuse("send to a printer")) {
        ApiResponse refused;
        refused.status = 403;
        refused.body   = nlohmann::json{{"error", Slic3r::AgentTestMode::refusal("send to a printer")}}.dump();
        return refused;
    }
    ApiResponse r;
    auto get = [&](const char* k) { return query_param(form_body, k); };
    auto tri = [&](const char* k) { const std::string v = get(k); return v.empty() ? -1 : ((v == "1" || v == "true") ? 1 : 0); };
    RemoteSend::Request req;
    req.plate          = plate;
    req.printer        = get("printer");
    req.mode           = get("mode").empty() ? "upload" : get("mode");
    req.confirm        = get("confirm") == "1";
    req.force          = get("force") == "1";
    req.dry_run        = get("dry_run") == "1";
    req.bed_leveling   = tri("bed_leveling");
    req.flow_cali      = tri("flow_cali");
    req.vibration_cali = tri("vibration_cali");
    req.timelapse      = tri("timelapse");
    req.use_ams        = tri("use_ams");
    req.name           = get("name");
    req.mapping        = get("mapping");
    req.unload_at_end  = get("unload_at_end");
    // slice_v1: a Bambu plate print with the trays the phone picked on /send/preview
    // ("<filament>:<ams_id>-<slot_id>,..."); empty = the automatic mapping, as before.
    req.ams_mapping        = get("ams_mapping");
    req.nozzle_offset_cali = tri("nozzle_offset_cali");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_send_running) { r.status = 409; r.body = json_error("a send is already running; wait for it to finish"); return r; }
        m_send_running = true; // reserved until the job ends, or preparing fails below
    }
    auto prepared = std::make_shared<std::shared_ptr<RemoteSend::Prepared>>();
    auto result   = std::make_shared<std::pair<int, std::string>>(500, "not run");
    take_error();
    // A Bambu printer other than the selected one is connected first; its status (SD card, busy)
    // arrives a moment later, and the GUI thread must not be blocked while it does.
    auto wait = std::make_shared<bool>(false);
    bool ok   = run_on_main([result, wait, req]() { *result = RemoteSend::preselect(req, *wait); }, 30000, "selecting a printer");
    if (ok && result->first == 200 && *wait) {
        auto ready = std::make_shared<bool>(false);
        for (int i = 0; i < 30 && !*ready; ++i) { // up to 15 s
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            if (!run_on_main([ready, req]() { *ready = RemoteSend::printer_ready(req.printer); }, 5000, "checking a printer")) break;
        }
        if (*ready) std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the rest of the first push
    }
    // Exporting the plate's 3mf is part of preparing and can take a while on a big plate.
    if (ok && result->first == 200)
        ok = run_on_main([prepared, result, req]() { *result = RemoteSend::prepare(req, *prepared); }, 5 * 60 * 1000, "preparing a send");
    if (!ok || result->first != 200 || !*prepared) {
        { std::lock_guard<std::mutex> lock(m_mutex); m_send_running = false; }
        if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
        const std::string shown = take_error();
        r.status = result->first == 200 ? 500 : result->first;
        r.body   = json_error(result->second + (shown.empty() ? "" : ": " + shown));
        return r;
    }
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.id      = m_next_job++;
        job.plate   = plate;
        job.kind    = "send";
        job.state   = "running";
        job.printer = req.printer;
        job.mode    = req.mode;
        job.text    = "starting";
        m_jobs.push_back(job);
        if (m_jobs.size() > 50)
            m_jobs.erase(m_jobs.begin());
    }
    const int        id = job.id;
    RemoteSend::Sink sink;
    sink.progress = [this, id](int pct, const std::string& text) { update_job(id, pct, text); };
    sink.done     = [this, id](bool ok, const std::string& error, const nlohmann::json& res) { finish_job(id, ok, error, res); };
    std::shared_ptr<RemoteSend::Prepared> p = *prepared;
    std::thread([p, sink]() { RemoteSend::run(p, sink); }).detach();
    nlohmann::json j;
    j["job"]     = id;
    j["plate"]   = plate;
    j["kind"]    = p->kind;
    j["printer"] = p->printer_name;
    j["mode"]    = req.mode;
    j["dry_run"] = p->dry_run;
    r.body       = j.dump();
    return r;
}

// Pause, resume or stop the print on a printer, the way the desktop's own Pause / Resume / Stop
// buttons do (RemoteControl). Form: action=pause|resume|stop[&confirm=1][&dry_run=1]; stop needs
// the confirmation because it throws the print away. Returns a job id; the command and the few
// seconds of watching what the printer then reports run on their own thread, so the phone's
// request comes straight back. Nothing here can start a print.
//
// The same route carries the printer-error actions - the buttons the desktop's error dialog draws
// for one specific code, the subset of them a person can judge without standing at the printer:
// action=resume_error|stop_error|ignore_error|idle_ignore_error|ack_close&err=<code>. Those need
// `err` and are refused (409) unless it is still the code the printer is reporting; the verbs this
// phase keeps desktop-only are refused 403. Which are offered for a given error is in that
// printer's print_error.actions on GET /api/printers.
//
// And the settings the desktop Device tab changes, for the phone's native printer screen:
// action=set_temp&heater=<bed|chamber|nozzle<N>>&target=<C>[&confirm=1] (confirm=1 above 50 C while
// the printer is idle), action=set_speed&value=<1..4 | %>, action=set_light&on=<1|0> and
// action=set_fan&fan=<id>&percent=<0..100>. Which a printer takes, with its limits, is that row's
// `controls` on GET /api/printers; anything else is refused before it is sent.
RemoteAccess::ApiResponse RemoteAccess::api_printer_control(const std::string& printer, const std::string& form_body)
{
    // Agent test mode: no command reaches a printer.
    if (Slic3r::AgentTestMode::refuse("printer control")) {
        ApiResponse refused;
        refused.status = 403;
        refused.body   = nlohmann::json{{"error", Slic3r::AgentTestMode::refusal("printer control")}}.dump();
        return refused;
    }
    ApiResponse r;
    auto get = [&](const char* k) { return query_param(form_body, k); };
    RemoteControl::Request req;
    req.printer = printer;
    req.action  = get("action");
    req.confirm = get("confirm") == "1";
    req.dry_run = get("dry_run") == "1";
    // The error code a printer-error action is answering. Required by those verbs and checked
    // against what the printer is reporting right now (RemoteControl::prepare), so a status page
    // left open cannot resume an error that has since been replaced by another one.
    req.err     = get("err");
    // The settings verbs (set_temp | set_speed | set_light | set_fan): what to set and to what.
    // Checked against the printer's own `controls` in RemoteControl::prepare, never trusted here.
    req.heater  = get("heater");
    req.target  = get("target");
    req.value   = get("value");
    req.fan     = get("fan");
    req.percent = get("percent");
    req.on      = get("on");
    // load_filament / unload_filament: which AMS / spool and slot (Bambu), or which toolhead (U1).
    req.ams     = get("ams");
    req.slot    = get("slot");
    // skip_objects: ids=<id>,<id>,... (skip objects v1). Its refusals are {error, code, message}.
    const bool skip = req.action == "skip_objects";
    req.ids         = get("ids");
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_control_running) {
            r.status = 409;
            r.body   = skip ? SkipObjects::error_json(SkipObjects::refuse(409, "busy", "another printer command is still running")).dump()
                            : json_error("another pause / resume / stop is still running");
            return r;
        }
        m_control_running = true; // reserved until the job ends, or preparing fails below
    }
    std::shared_ptr<RemoteControl::Prepared> p;
    if (skip) {
        // Not on the GUI thread: the checks read the printer's objects fresh over HTTP, and
        // prepare_skip_objects asks the GUI thread itself for the lists that live there.
        SkipObjects::Refusal refusal;
        try {
            refusal = RemoteControl::prepare_skip_objects(req, p);
        } catch (const std::exception& e) {
            refusal = SkipObjects::refuse(502, "printer_error", std::string("reading the printer failed: ") + e.what());
        } catch (...) {
            refusal = SkipObjects::refuse(502, "printer_error", "reading the printer failed");
        }
        if (refusal.refused() || !p) {
            { std::lock_guard<std::mutex> lock(m_mutex); m_control_running = false; }
            if (!refusal.refused()) refusal = SkipObjects::refuse(500, "printer_error", "nothing was prepared");
            r.status = refusal.status;
            r.body   = SkipObjects::error_json(refusal).dump();
            return r;
        }
    } else {
        auto prepared = std::make_shared<std::shared_ptr<RemoteControl::Prepared>>();
        auto result   = std::make_shared<std::pair<int, std::string>>(500, "not run");
        take_error();
        const bool ok = run_on_main([prepared, result, req]() { *result = RemoteControl::prepare(req, *prepared); }, 20000, "a printer control command");
        if (!ok || result->first != 200 || !*prepared) {
            { std::lock_guard<std::mutex> lock(m_mutex); m_control_running = false; }
            if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
            const std::string shown = take_error();
            r.status = result->first == 200 ? 500 : result->first;
            r.body   = json_error(result->second + (shown.empty() ? "" : ": " + shown));
            return r;
        }
        p = *prepared;
    }
    Job job;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        job.id      = m_next_job++;
        job.kind    = "control";
        job.state   = "running";
        job.printer = req.printer;
        job.mode    = req.action;
        job.text    = "sending " + req.action;
        m_jobs.push_back(job);
        if (m_jobs.size() > 50)
            m_jobs.erase(m_jobs.begin());
    }
    const int           id = job.id;
    RemoteControl::Sink sink;
    sink.progress = [this, id](int pct, const std::string& text) { update_job(id, pct, text); };
    sink.done     = [this, id](bool ok2, const std::string& error, const nlohmann::json& res) { finish_job(id, ok2, error, res); };
    std::thread([p, sink]() { RemoteControl::run(p, sink); }).detach();
    nlohmann::json j;
    j["job"]     = id;
    j["kind"]    = p->kind;
    j["printer"] = p->printer_id;
    j["name"]    = p->printer_name;
    j["action"]  = p->action;
    j["dry_run"] = p->dry_run;
    r.body       = j.dump();
    return r;
}

// ------------------------------------------------------- Snapmaker connect ----

// The Snapmaker printers on the LAN, with what each is doing right now. They are found four ways:
// the printers this PC has paired on its Device tab, an mDNS pass, the Stream tab's cameras, and
// what someone typed in on the phone. Nothing here needs the PC to be connected to a printer - the
// connect the Device tab makes is reported alongside, for the phone's secondary control.
RemoteAccess::ApiResponse RemoteAccess::api_snapmaker_devices()
{
    // The app's own device list lives on the GUI thread; everything else is network work.
    auto connect = std::make_shared<nlohmann::json>();
    bool ok      = run_on_main([connect]() {
        try { SnapmakerLan::merge_app_devices(); } catch (...) {}
        RemoteSnapmaker::list(*connect);
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    SnapmakerLan::search_network(); // mDNS, at most once a minute, and the Stream tab's cameras
    nlohmann::json out;
    SnapmakerLan::list_json(out);
    // The PC-side MQTT connect: optional, and only interesting for the printers it knows.
    nlohmann::json c;
    c["connected"]      = (*connect)["connected"];
    c["host"]           = (*connect)["host"];
    c["devices"]        = (*connect)["devices"];
    out["connect"]        = c;
    out["printer_preset"] = (*connect)["printer_preset"];
    out["is_snapmaker"]   = (*connect)["is_snapmaker"];
    r.body = out.dump();
    return r;
}

// Add a printer by address: it has to answer as a Snapmaker before it is remembered.
RemoteAccess::ApiResponse RemoteAccess::api_snapmaker_add(const std::string& ip, int port)
{
    ApiResponse r;
    if (ip.empty()) { r.status = 400; r.body = json_error("ip is required"); return r; }
    SnapmakerLan::Device d;
    std::string          error;
    if (!SnapmakerLan::add(ip, port, d, error)) { r.status = 404; r.body = json_error(error); return r; }
    nlohmann::json j;
    j["ok"]     = true;
    j["id"]     = d.id;
    j["name"]   = d.name;
    j["model"]  = d.model;
    j["ip"]     = d.ip;
    r.body      = j.dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_snapmaker_remove(const std::string& id)
{
    ApiResponse r;
    if (id.empty()) { r.status = 400; r.body = json_error("id is required"); return r; }
    if (!SnapmakerLan::remove(id)) { r.status = 404; r.body = json_error("no such printer: " + id); return r; }
    r.body = "{\"ok\":true}";
    return r;
}

// Connect / disconnect a paired Snapmaker the way a pick in the PC's Device page does. Blocks on
// the MQTT connect (this is a request thread, not the GUI thread).
RemoteAccess::ApiResponse RemoteAccess::api_snapmaker_connect(const std::string& id)
{
    ApiResponse r;
    if (id.empty()) { r.status = 400; r.body = json_error("id is required (see /api/snapmaker/devices)"); return r; }
    const std::pair<int, std::string> res = RemoteSnapmaker::connect(id);
    if (res.first != 200) { r.status = res.first; r.body = json_error(res.second); return r; }
    r.body = "{\"ok\":true}";
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_snapmaker_disconnect()
{
    ApiResponse r;
    const std::pair<int, std::string> res = RemoteSnapmaker::disconnect();
    if (res.first != 200) { r.status = res.first; r.body = json_error(res.second); return r; }
    r.body = "{\"ok\":true}";
    return r;
}

void RemoteAccess::update_job(int id, int percent, const std::string& text)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (Job& j : m_jobs)
        if (j.id == id && j.state == "running") {
            if (percent >= 0) j.percent = std::min(percent, 99);
            j.text = text;
        }
}

void RemoteAccess::finish_job(int id, bool ok, const std::string& error, const nlohmann::json& result)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (Job& j : m_jobs)
        if (j.id == id && j.state == "running") {
            j.state   = ok ? "done" : "error";
            j.percent = ok ? 100 : j.percent;
            j.error   = error;
            j.result  = result;
            const bool dry = result.is_object() && result.value("dry_run", false);
            if (ok) j.text = j.kind != "control" ? "sent" : dry ? "dry run: nothing was sent" : "sent to the printer";
            // Sends and controls each have their own single-flight flag; release this job's.
            if (j.kind == "control") m_control_running = false;
            else                     m_send_running = false;
        }
    BOOST_LOG_TRIVIAL(info) << "RemoteAccess: job " << id << (ok ? " done" : " failed: " + error);
}

// The sidebar's own combo boxes are the source of truth for "what can be picked" and selecting
// through them runs the exact code path a click in the sidebar does (Plater::priv::on_select_preset).
static bool is_label_item(PresetComboBox* combo, unsigned int i)
{
    const size_t marker = reinterpret_cast<size_t>(combo->GetClientData(i));
    return marker >= PresetComboBox::LABEL_ITEM_MARKER && marker < PresetComboBox::LABEL_ITEM_MAX;
}

static std::string combo_item_value(PresetComboBox* combo, unsigned int i, Preset::Type type)
{
    const std::string display = combo->GetString(i).ToUTF8().data();
    return wxGetApp().preset_bundle->get_preset_name_by_alias(type, Preset::remove_suffix_modified(display));
}

// The process preset has no sidebar combo in this fork; its list lives on the Process tab.
static PresetComboBox* process_combo()
{
    Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
    return tab ? tab->get_combo_box() : nullptr;
}

static nlohmann::json combo_items(PresetComboBox* combo, Preset::Type type)
{
    nlohmann::json items = nlohmann::json::array();
    if (!combo)
        return items;
    const int sel = combo->GetSelection();
    // The sidebar repeats favourite filaments in a group on top; the phone gets each preset once, with
    // "favorite" set, and groups them itself (older pages and clients just see the plain list).
    // The Process tab's list repeats favourite process presets the same way; the phone shows those
    // once too (without a star: the phone page only stars filaments), so for it the selected row is
    // found by its text as well, as the selection may sit on the favourites copy that is skipped.
    const bool     by_text  = type == Preset::TYPE_FILAMENT || type == Preset::TYPE_PRINT;
    const wxString sel_text = sel >= 0 ? combo->GetString(unsigned(sel)) : wxString();
    bool           sel_seen = false;
    const std::set<std::string> favorites = type == Preset::TYPE_FILAMENT ? FavoriteFilamentsUI::load() : std::set<std::string>();
    for (unsigned int i = 0; i < combo->GetCount(); ++i) {
        if (is_label_item(combo, i) || combo->is_favorite_group_row(i))
            continue;
        nlohmann::json it;
        it["name"]     = combo->GetString(i).ToUTF8().data();
        it["value"]    = combo_item_value(combo, i, type);
        const bool selected = by_text ? (!sel_seen && sel >= 0 && combo->GetString(i) == sel_text)
                                      : (int(i) == sel);
        sel_seen = sel_seen || selected;
        it["selected"] = selected;
        if (type == Preset::TYPE_FILAMENT)
            it["favorite"] = favorites.count(combo->favorite_key_of_row(i)) > 0;
        items.push_back(it);
    }
    return items;
}

RemoteAccess::ApiResponse RemoteAccess::api_presets()
{
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out]() {
        nlohmann::json& j      = *out;
        Sidebar&        sb     = wxGetApp().sidebar();
        PresetBundle*   bundle = wxGetApp().preset_bundle;
        j["printer"]      = combo_items(sb.combo_printer(), Preset::TYPE_PRINTER);
        j["process"]      = combo_items(process_combo(), Preset::TYPE_PRINT);
        j["printer_name"] = bundle->printers.get_selected_preset_name();
        j["process_name"] = bundle->prints.get_selected_preset_name();
        auto& combos = sb.combos_filament();
        j["filament_choices"] = combos.empty() ? nlohmann::json::array() : combo_items(combos.front(), Preset::TYPE_FILAMENT);
        j["filaments"]        = nlohmann::json::array();
        const ConfigOptionStrings* colors = bundle->project_config.option<ConfigOptionStrings>("filament_colour");
        for (size_t i = 0; i < bundle->filament_presets.size(); ++i) {
            nlohmann::json f;
            f["index"] = i;
            f["value"] = bundle->filament_presets[i];
            f["color"] = (colors && i < colors->values.size()) ? colors->values[i] : "";
            f["type"]  = filament_type_of(*bundle, bundle->filament_presets[i]); // slice_v1
            // PR F: the slot's preset has unsaved edits (every slot using it shares them).
            f["dirty"] = bundle->filaments.current_is_dirty() && bundle->filament_presets[i] == bundle->filaments.get_edited_preset().name;
            j["filaments"].push_back(f);
        }
        if (Tab* ftab = wxGetApp().get_tab(Preset::TYPE_FILAMENT); ftab && ftab->get_combo_box())
            j["filament_editing"] = std::max(0, ftab->get_combo_box()->get_filament_idx()); // PR F: the slot the Filament tab edits
        // The sidebar's nozzle notebook: the visible variants of this printer model, and the
        // one in use (Sidebar::update_nozzle_settings, OrcaSlicer #17659: the variant the preset
        // stands for, which is the nozzle when a user profile changed it).
        nlohmann::json nozzles;
        nozzles["choices"] = nlohmann::json::array();
        for (const std::string& d : bundle->printers.diameters_of_selected_printer())
            nozzles["choices"].push_back(d);
        nozzles["current"] = PresetBundle::printer_preset_variant(bundle->printers.get_edited_preset());
        j["nozzles"]       = nozzles;
        j["dirty"]["printer"]  = bundle->printers.current_is_dirty();
        j["dirty"]["process"]  = bundle->prints.current_is_dirty();
        j["dirty"]["filament"] = bundle->filaments.current_is_dirty();
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else       r.body = out->dump();
    return r;
}

// Unsaved modifications of a preset collection, ready to be re-applied to the newly selected
// preset (what the transfer/discard dialog's "Transfer" button does).
static DynamicPrintConfig capture_dirty(PresetCollection& presets)
{
    DynamicPrintConfig dirty;
    if (!presets.current_is_dirty())
        return dirty;
    const Preset& edited = presets.get_edited_preset();
    for (const std::string& opt : presets.current_dirty_options())
        if (const ConfigOption* o = edited.config.option(opt))
            dirty.set_key_value(opt, o->clone());
    return dirty;
}

// Phone selections never raise the transfer/discard dialog: modifications are carried over to
// the new preset (they stay "modified" there, so Revert on the PC still discards them).
RemoteAccess::ApiResponse RemoteAccess::api_select_preset(const std::string& type, const std::string& name_in, int index)
{
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    bool ok     = run_on_main([result, type, name_in, index]() {
        const std::string& name = name_in;
        Sidebar&      sb     = wxGetApp().sidebar();
        Plater*       plater = wxGetApp().plater();
        PresetBundle* bundle = wxGetApp().preset_bundle;
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        auto reapply = [](Preset::Type t, const DynamicPrintConfig& dirty) {
            if (!dirty.empty())
                wxGetApp().get_tab(t)->load_config(dirty);
        };
        if (type == "printer") {
            std::string name = name_in;
            if (name == bundle->printers.get_selected_preset_name()) { *result = { 200, "" }; return; }
            if (!bundle->printers.find_preset(name)) {
                // The sidebar lists printer models ("Bambu Lab H2D") as well as presets; resolve a
                // model to its preset the way Plater::priv::on_select_preset does.
                Preset* similar = bundle->get_similar_printer_preset(name, {});
                if (!similar) { *result = { 404, "preset not in the list: " + name }; return; }
                similar->is_visible = true;
                name = similar->name;
                if (name == bundle->printers.get_selected_preset_name()) { *result = { 200, "" }; return; }
            }
            const DynamicPrintConfig printer_dirty = capture_dirty(bundle->printers);
            const DynamicPrintConfig process_dirty = capture_dirty(bundle->prints);
            const DynamicPrintConfig filament_dirty = capture_dirty(bundle->filaments);
            bundle->physical_printers.unselect_printer();
            // force_select: no dialogs; incompatible process/filament presets are remapped silently.
            wxGetApp().get_tab(Preset::TYPE_PRINTER)->select_preset(name, false, "", true);
            reapply(Preset::TYPE_PRINTER, printer_dirty);
            reapply(Preset::TYPE_PRINT, process_dirty);
            reapply(Preset::TYPE_FILAMENT, filament_dirty);
            plater->on_config_change(bundle->full_config());
            wxGetApp().app_config->set("preferred_printer", bundle->printers.get_selected_preset_name());
            // What the sidebar's own printer combo does after select_preset and the API did not:
            // rebuild the nozzle notebook, and let the Device tab follow (a Snapmaker device page
            // is only loaded again when asked - update_all_preset_comboboxes latches it).
            sb.update_all_preset_comboboxes(true);
            sb.update_nozzle_settings(true);
            *result = { 200, "" };
        } else if (type == "nozzle") {
            // The sidebar's nozzle combo: the same printer preset with another variant. force so a
            // phone selection never raises the transfer/discard dialog, then the two refreshes the
            // desktop's own device-driven nozzle sync performs (Plater.cpp ~2252).
            // get_printer_preset_of_variant (OrcaSlicer #17659) prefers a user preset of the picked
            // variant; the old lookup is kept for device sync and printer-model switch. The choice is
            // still checked against the list the combo offers first, so a size no variant has is refused.
            const std::vector<std::string> choices = bundle->printers.diameters_of_selected_printer();
            if (std::find(choices.begin(), choices.end(), name) == choices.end()) {
                *result = { 404, "this printer has no " + name + " nozzle (see /api/presets nozzles.choices)" };
                return;
            }
            Preset* preset = bundle->get_printer_preset_of_variant(name);
            if (!preset) { *result = { 404, "no printer preset with nozzle " + name }; return; }
            preset->is_visible = true;
            if (preset->name == bundle->printers.get_selected_preset_name()) { *result = { 200, "" }; return; }
            const DynamicPrintConfig printer_dirty  = capture_dirty(bundle->printers);
            const DynamicPrintConfig process_dirty  = capture_dirty(bundle->prints);
            const DynamicPrintConfig filament_dirty = capture_dirty(bundle->filaments);
            wxGetApp().get_tab(Preset::TYPE_PRINTER)->select_preset(preset->name, false, "", true);
            reapply(Preset::TYPE_PRINTER, printer_dirty);
            reapply(Preset::TYPE_PRINT, process_dirty);
            reapply(Preset::TYPE_FILAMENT, filament_dirty);
            plater->on_config_change(bundle->full_config());
            wxGetApp().app_config->set("preferred_printer", bundle->printers.get_selected_preset_name());
            sb.update_all_preset_comboboxes(true);
            sb.update_nozzle_settings(true);
            *result = { 200, "" };
        } else if (type == "process") {
            if (name == bundle->prints.get_selected_preset_name()) { *result = { 200, "" }; return; }
            if (!bundle->prints.find_preset(name)) { *result = { 404, "preset not in the list: " + name }; return; }
            const DynamicPrintConfig process_dirty = capture_dirty(bundle->prints);
            wxGetApp().get_tab(Preset::TYPE_PRINT)->select_preset(name, false, "", true);
            reapply(Preset::TYPE_PRINT, process_dirty);
            plater->on_config_change(bundle->full_config());
            plater->record_preferred_print_profile();
            *result = { 200, "" };
        } else if (type == "filament") {
            auto& combos = sb.combos_filament();
            if (index < 0 || index >= (int) combos.size()) { *result = { 404, "no such filament slot" }; return; }
            if (index < (int) bundle->filament_presets.size() && bundle->filament_presets[index] == name) { *result = { 200, "" }; return; }
            if (!bundle->filaments.find_preset(name)) { *result = { 404, "preset not in the list: " + name }; return; }
            // Same steps as Plater::priv::on_select_preset for TYPE_FILAMENT, with force on the tab.
            const DynamicPrintConfig filament_dirty = capture_dirty(bundle->filaments);
            bundle->set_filament_preset(index, name);
            plater->update_project_dirty_from_presets();
            bundle->export_selections(*wxGetApp().app_config);
            sb.update_dynamic_filament_list();
            sb.update_color_mix_panel();
            if (sb.is_multifilament())
                combos[index]->update();
            else {
                wxGetApp().get_tab(Preset::TYPE_FILAMENT)->select_preset(name, false, "", true);
                reapply(Preset::TYPE_FILAMENT, filament_dirty);
            }
            plater->on_config_change(bundle->full_config());
            *result = { 200, "" };
        } else {
            *result = { 404, "type must be printer, nozzle, process or filament" };
        }
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = "{\"ok\":true}";
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_filament_color(int index, const std::string& color)
{
    ApiResponse r;
    if (color.size() != 7 || color[0] != '#' || color.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos) {
        r.status = 404; r.body = json_error("color must be #RRGGBB"); return r;
    }
    auto result = std::make_shared<int>(500);
    bool ok     = run_on_main([result, index, color]() {
        auto& combos = wxGetApp().sidebar().combos_filament();
        if (index < 0 || index >= (int) combos.size()) { *result = 404; return; }
        combos[index]->ApplyFilamentColor(FilamentColor::FromColors({ color }, FilamentColorMode::Segment));
        *result = 200;
    });
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (*result != 200) { r.status = *result; r.body = json_error("no such filament slot"); return r; }
    r.body = "{\"ok\":true}";
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_filament_add()
{
    auto count = std::make_shared<size_t>(0);
    bool ok    = run_on_main([count]() {
        wxGetApp().sidebar().add_filament();
        *count = wxGetApp().preset_bundle->filament_presets.size();
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    nlohmann::json j;
    j["filaments"] = *count;
    r.body = j.dump();
    return r;
}

// ------------------------------------------------- process settings editor ----

static const char* option_type_name(ConfigOptionType t)
{
    switch (t) {
    case coFloat: return "float";           case coFloats: return "floats";
    case coInt: return "int";               case coInts: return "ints";
    case coString: return "string";         case coStrings: return "strings";
    case coPercent: return "percent";       case coPercents: return "percents";
    case coFloatOrPercent: return "float_or_percent"; case coFloatsOrPercents: return "floats_or_percents";
    case coPoint: return "point";           case coPoints: return "points";
    case coBool: return "bool";             case coBools: return "bools";
    case coEnum: return "enum";             case coEnums: return "enums";
    default: return "other";
    }
}

static const char* mode_name(ConfigOptionMode m)
{
    return m == comSimple ? "simple" : m == comAdvanced ? "advanced" : "develop";
}

// The Process tab's presets, or (PR F) the Filament tab's.
static PresetCollection& settings_presets(Preset::Type type)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    return type == Preset::TYPE_FILAMENT ? bundle->filaments : bundle->prints;
}

static nlohmann::json settings_state_json(Preset::Type type)
{
    nlohmann::json j;
    PresetCollection& presets = settings_presets(type);
    const Preset&     edited  = presets.get_edited_preset();
    j["preset"]    = edited.name;
    j["is_system"] = edited.is_system;
    j["dirty"]     = presets.current_dirty_options();
    return j;
}

static nlohmann::json process_state_json() { return settings_state_json(Preset::TYPE_PRINT); }

// PR F: a slot's filament settings state - the process shape plus the slot and every slot that
// uses the same preset (one edited copy changes all of them).
static nlohmann::json filament_state_json(int slot)
{
    nlohmann::json j = settings_state_json(Preset::TYPE_FILAMENT);
    j["index"]       = slot;
    j["shared_by"]   = SliceV1::slots_sharing(wxGetApp().preset_bundle->filament_presets, slot);
    // The current plate's bed type (its own, else the project's) and the filament keys that hold
    // its first-layer and other-layer bed temperatures, so the phone's quick settings show the
    // plate in use. Absent when the printer has no bed types.
    if (Plater* plater = wxGetApp().plater()) {
        const BedType bed = plater->get_partplate_list().get_curr_plate()->get_bed_type(true);
        const std::string first = get_bed_temp_1st_layer_key(bed), other = get_bed_temp_key(bed);
        if (bed != btDefault && !first.empty() && !other.empty()) {
            const ConfigOptionDef* def   = print_config_def.get("curr_bed_type");
            std::string            label = ConfigOptionEnum<BedType>(bed).serialize();
            for (size_t i = 0; def && i < def->enum_values.size() && i < def->enum_labels.size(); ++i)
                if (def->enum_values[i] == label) { label = _(def->enum_labels[i]).ToUTF8().data(); break; }
            j["bed_type"]      = label;
            j["bed_temp_keys"] = {first, other};
        }
    }
    return j;
}

// A settings tab's pages / option groups / lines, with the definition, current value and the
// last-saved value of every option — the phone renders exactly the slicer's layout from this.
static void settings_pages_json(Tab* tab, Preset::Type type, nlohmann::json& j)
{
    PresetCollection&         presets = settings_presets(type);
    const DynamicPrintConfig& edited  = presets.get_edited_preset().config;
    const DynamicPrintConfig& saved   = presets.get_selected_preset().config;
    std::set<std::string> dirty;
    for (const std::string& k : presets.current_dirty_options()) dirty.insert(k);
    j["pages"] = nlohmann::json::array();
    for (const PageShp& page : tab->get_pages()) {
        if (page->view_key == CustomViewSets::frequent_page) // copies of settings of the other pages
            continue;
        nlohmann::json jp;
        jp["title"]  = page->title().ToUTF8().data();
        jp["groups"] = nlohmann::json::array();
        for (const ConfigOptionsGroupShp& group : page->m_optgroups) {
            nlohmann::json jg;
            jg["title"] = group->title.ToUTF8().data();
            jg["lines"] = nlohmann::json::array();
            for (const Line& line : group->get_lines()) {
                if (line.is_separator()) continue;
                nlohmann::json jl;
                jl["label"]   = line.label.ToUTF8().data();
                jl["tooltip"] = line.label_tooltip.ToUTF8().data();
                jl["options"] = nlohmann::json::array();
                for (const Option& opt : line.get_options()) {
                    std::string key = opt.opt_id;
                    int         idx = -1;
                    const size_t hash = key.find('#');
                    if (hash != std::string::npos) { idx = std::atoi(key.c_str() + hash + 1); key = key.substr(0, hash); }
                    const ConfigOption* cur = edited.option(key);
                    if (!cur) continue;
                    const ConfigOption* sav = saved.option(key);
                    const ConfigOptionDef& def = opt.opt;
                    nlohmann::json jo;
                    jo["key"]     = key;
                    if (idx >= 0) jo["index"] = idx;
                    jo["label"]   = _(def.label).ToUTF8().data();
                    jo["tooltip"] = _(def.tooltip).ToUTF8().data();
                    jo["type"]    = option_type_name(def.type);
                    jo["unit"]    = _(def.sidetext).ToUTF8().data();
                    jo["mode"]    = mode_name(def.mode);
                    jo["readonly"] = def.readonly || opt.readonly;
                    // ConfigOptionDef min/max are floats since Orca #11915 (unset = -/+FLT_MAX). Send whole
                    // numbers as integers and the rest rounded, so 0.01f goes out as 0.01, not 0.0099999998.
                    auto limit_json = [](float v) -> nlohmann::json {
                        const double d = std::round(double(v) * 1e6) / 1e6;
                        if (d == std::floor(d) && std::abs(d) < 1e15) return (long long) d;
                        return d;
                    };
                    if (def.min > -FLT_MAX) jo["min"] = limit_json(def.min);
                    if (def.max < FLT_MAX) jo["max"] = limit_json(def.max);
                    if (!def.enum_values.empty()) {
                        jo["enum"] = nlohmann::json::array();
                        for (size_t e = 0; e < def.enum_values.size(); ++e) {
                            nlohmann::json je;
                            je["value"] = def.enum_values[e];
                            je["label"] = e < def.enum_labels.size() ? _(def.enum_labels[e]).ToUTF8().data() : def.enum_values[e];
                            jo["enum"].push_back(je);
                        }
                    }
                    jo["value"] = cur->serialize();
                    jo["saved"] = sav ? sav->serialize() : "";
                    jo["dirty"] = dirty.count(key) > 0;
                    jl["options"].push_back(jo);
                }
                if (!jl["options"].empty())
                    jg["lines"].push_back(jl);
            }
            if (!jg["lines"].empty())
                jp["groups"].push_back(jg);
        }
        if (!jp["groups"].empty())
            j["pages"].push_back(jp);
    }
}

// The Process tab (settings_pages_json).
RemoteAccess::ApiResponse RemoteAccess::api_process_settings()
{
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out]() {
        nlohmann::json& j   = *out;
        Tab*            tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (!tab) return;
        j         = process_state_json();
        j["mode"] = mode_name(wxGetApp().get_mode());
        settings_pages_json(tab, Preset::TYPE_PRINT, j);
    });
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else if (out->empty()) { r.status = 404; r.body = json_error("no process tab"); }
    else r.body = out->dump();
    return r;
}

// A form body's key=value pairs, decoded, in order.
static std::vector<std::pair<std::string, std::string>> form_pairs(const std::string& form_body)
{
    std::vector<std::pair<std::string, std::string>> pairs;
    size_t pos = 0;
    while (pos <= form_body.size()) {
        size_t amp = form_body.find('&', pos);
        if (amp == std::string::npos) amp = form_body.size();
        const std::string kv = form_body.substr(pos, amp - pos);
        const size_t      eq = kv.find('=');
        if (eq != std::string::npos && eq > 0)
            pairs.emplace_back(percent_decode(kv.substr(0, eq)), percent_decode(kv.substr(eq + 1)));
        pos = amp + 1;
    }
    return pairs;
}

// Apply key=value pairs (form-encoded, serialized option values) to the edited process
// preset, exactly like typing them into the Process tab; the preset becomes "modified".
RemoteAccess::ApiResponse RemoteAccess::api_process_set(const std::string& form_body)
{
    const std::vector<std::pair<std::string, std::string>> pairs = form_pairs(form_body);
    ApiResponse r;
    if (pairs.empty()) { r.status = 404; r.body = json_error("no key=value pairs"); return r; }
    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto state  = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, state, pairs]() {
        Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (!tab) { *result = { 404, "no process tab" }; return; }
        DynamicPrintConfig cfg;
        for (const auto& kv : pairs) {
            if (!print_config_def.has(kv.first)) { *result = { 404, "unknown setting: " + kv.first }; return; }
            try {
                cfg.set_deserialize_strict(kv.first, kv.second);
            } catch (const std::exception& e) {
                *result = { 400, "bad value for " + kv.first + ": " + e.what() };
                return;
            }
        }
        const auto t0 = std::chrono::steady_clock::now();
        tab->load_config(cfg);
        const auto t1 = std::chrono::steady_clock::now();
        wxGetApp().plater()->on_config_change(cfg);
        const auto t2 = std::chrono::steady_clock::now();
        BOOST_LOG_TRIVIAL(info) << "RemoteAccess: process settings applied, load_config "
                                << std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count() << " ms, on_config_change "
                                << std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count() << " ms";
        *state  = process_state_json();
        *result = { 200, "" };
    }, 60000); // the first apply after a project load has been seen to take >15 s
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    r.body = state->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_process_revert()
{
    auto state = std::make_shared<nlohmann::json>();
    bool ok    = run_on_main([state]() {
        Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINT);
        if (!tab) return;
        tab->on_roll_back_value(false); // "reset all settings to the last saved preset"
        wxGetApp().plater()->on_config_change(wxGetApp().preset_bundle->full_config());
        *state = process_state_json();
    }, 60000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else       r.body = state->dump();
    return r;
}

// Save under the same name; a system preset saves to its "<name> - Custom" copy, which then
// becomes the selected preset. The desktop asks for a name instead; the phone API cannot show a dialog.
RemoteAccess::ApiResponse RemoteAccess::api_process_save()
{
    auto state = std::make_shared<nlohmann::json>();
    bool ok    = run_on_main([state]() {
        Tab*          tab    = wxGetApp().get_tab(Preset::TYPE_PRINT);
        PresetBundle* bundle = wxGetApp().preset_bundle;
        if (!tab) return;
        const Preset& edited = bundle->prints.get_edited_preset();
        if (edited.is_dirty)
            // An explicit name: SavePresetDialog (a text field nobody can fill) is never constructed.
            tab->save_preset(edited.is_system ? edited.name + " - Custom" : edited.name);
        *state = process_state_json();
    }, 30000);
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); }
    else       r.body = state->dump();
    return r;
}

// ------------------------------------------------ filament settings (PR F) ----
// The Process tab's routes over the Filament tab, for one slot at a time. The tab is one editor
// bound to one slot (the sidebar's Edit on a slot binds it); its edits are one copy of a preset,
// shared by every slot using that preset.

// Point the Filament tab at `slot` the way the sidebar's Edit does (Sidebar::edit_filament,
// PlaterPresetComboBox::switch_to_tab), without its Save / Discard question for the edits of
// another preset: SliceV1::bind_filament_slot refuses those (409) instead. GUI thread.
static SliceV1::Refusal open_filament_slot(int slot)
{
    Sidebar&      sb     = wxGetApp().sidebar();
    PresetBundle* bundle = wxGetApp().preset_bundle;
    Tab*          tab    = wxGetApp().get_tab(Preset::TYPE_FILAMENT);
    if (!tab) return { 404, "no filament tab" };
    const int          slots = (int) std::min(sb.combos_filament().size(), bundle->filament_presets.size());
    TabPresetComboBox* combo = tab->get_combo_box();
    const int          bound = combo && combo->get_filament_idx() >= 0 ? combo->get_filament_idx() : 0;
    const std::string  want  = slot >= 0 && slot < slots ? bundle->filament_presets[slot] : std::string();
    SliceV1::Refusal   r     = SliceV1::bind_filament_slot(slot, slots, bound, tab->current_preset_is_dirty(), want,
                                                           bundle->filaments.get_edited_preset().name);
    if (!r.ok()) return r;
    if (want != bundle->filaments.get_selected_preset_name()) {
        // No slot follows the tab while it opens another preset (Sidebar::update_presets would
        // otherwise give the slot it last edited this one).
        sb.set_editing_filament(-1);
        if (!tab->select_preset(want)) return { 409, "the slicer did not open " + want };
    }
    if (combo) combo->set_filament_idx(slot);
    sb.set_editing_filament(slot);
    return {};
}

// An error answer (Response: RemoteAccess::ApiResponse, private to it, so named by the caller).
template<class Response> static Response refused(int status, const std::string& error)
{
    Response r;
    r.status = status;
    r.body   = json_error(error);
    return r;
}

// GET settings/filament?index=: the Process schema's shape for the slot's preset, plus `index` and
// `shared_by`.
RemoteAccess::ApiResponse RemoteAccess::api_filament_settings(int slot)
{
    auto result = std::make_shared<SliceV1::Refusal>(SliceV1::Refusal { 500, "no filament tab" });
    auto out    = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, out, slot]() {
        *result = open_filament_slot(slot);
        if (!result->ok()) return;
        nlohmann::json& j = *out;
        j         = filament_state_json(slot);
        j["mode"] = mode_name(wxGetApp().get_mode());
        settings_pages_json(wxGetApp().get_tab(Preset::TYPE_FILAMENT), Preset::TYPE_FILAMENT, j);
    }, 30000);
    if (!ok) return refused<ApiResponse>(503, "the slicer is busy");
    if (!result->ok()) return refused<ApiResponse>(result->status, result->error);
    ApiResponse r;
    r.body = out->dump();
    return r;
}

// POST settings/filament?index= with key=value pairs: like typing them into the Filament tab for
// that slot. Only the filament preset's own settings are taken.
RemoteAccess::ApiResponse RemoteAccess::api_filament_set(int slot, const std::string& form_body)
{
    const std::vector<std::pair<std::string, std::string>> pairs = form_pairs(form_body);
    if (pairs.empty()) return refused<ApiResponse>(404, "no key=value pairs");
    auto result = std::make_shared<SliceV1::Refusal>(SliceV1::Refusal { 500, "no filament tab" });
    auto state  = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, state, slot, pairs]() {
        *result = open_filament_slot(slot);
        if (!result->ok()) return;
        const DynamicPrintConfig& edited = wxGetApp().preset_bundle->filaments.get_edited_preset().config;
        DynamicPrintConfig        cfg;
        for (const auto& kv : pairs) {
            if (!print_config_def.has(kv.first)) { *result = { 404, "unknown setting: " + kv.first }; return; }
            if (!edited.has(kv.first)) { *result = { 404, "not a filament setting: " + kv.first }; return; }
            try {
                cfg.set_deserialize_strict(kv.first, kv.second);
            } catch (const std::exception& e) {
                *result = { 400, "bad value for " + kv.first + ": " + e.what() };
                return;
            }
        }
        wxGetApp().get_tab(Preset::TYPE_FILAMENT)->load_config(cfg);
        wxGetApp().plater()->on_config_change(cfg);
        *state = filament_state_json(slot);
    }, 60000);
    if (!ok) return refused<ApiResponse>(503, "the slicer is busy");
    if (!result->ok()) return refused<ApiResponse>(result->status, result->error);
    ApiResponse r;
    r.body = state->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_filament_revert(int slot)
{
    auto result = std::make_shared<SliceV1::Refusal>(SliceV1::Refusal { 500, "no filament tab" });
    auto state  = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, state, slot]() {
        *result = open_filament_slot(slot);
        if (!result->ok()) return;
        wxGetApp().get_tab(Preset::TYPE_FILAMENT)->on_roll_back_value(false); // "reset all settings to the last saved preset"
        wxGetApp().plater()->on_config_change(wxGetApp().preset_bundle->full_config());
        *state = filament_state_json(slot);
    }, 60000);
    if (!ok) return refused<ApiResponse>(503, "the slicer is busy");
    if (!result->ok()) return refused<ApiResponse>(result->status, result->error);
    ApiResponse r;
    r.body = state->dump();
    return r;
}

// POST settings/filament/save?index=[&name=]: under the same name (a system preset to its
// "<name> - Custom" copy, as the process save; every slot using the preset follows, as on the
// desktop), or with `name` as a new preset for this slot only (Save as).
RemoteAccess::ApiResponse RemoteAccess::api_filament_save(int slot, const std::string& name)
{
    auto result = std::make_shared<SliceV1::Refusal>(SliceV1::Refusal { 500, "no filament tab" });
    auto state  = std::make_shared<nlohmann::json>();
    bool ok     = run_on_main([result, state, slot, name]() {
        *result = open_filament_slot(slot);
        if (!result->ok()) return;
        PresetBundle*     bundle  = wxGetApp().preset_bundle;
        Tab*              tab     = wxGetApp().get_tab(Preset::TYPE_FILAMENT);
        const Preset&     edited  = bundle->filaments.get_edited_preset();
        const std::string old     = edited.name;
        const std::string to      = SliceV1::filament_save_name(name, old, edited.is_system);
        const bool        save_as = to != SliceV1::filament_save_name("", old, edited.is_system);
        if (save_as) {
            // A name that is taken would need the desktop's overwrite question: refused.
            if (const Preset* taken = bundle->filaments.find_preset(to, false); taken && taken->name != old) {
                *result = { 409, "a filament preset named " + to + " already exists" };
                return;
            }
        } else if (!edited.is_dirty) {
            *state = filament_state_json(slot); // nothing to save
            return;
        }
        const std::vector<std::string> before = bundle->filament_presets;
        // An explicit name: SavePresetDialog is never constructed.
        tab->save_preset(to);
        if (save_as) {
            const std::vector<std::string> after = SliceV1::slots_after_save_as(before, slot, to);
            for (size_t i = 0; i < after.size() && i < bundle->filament_presets.size(); ++i)
                bundle->set_filament_preset(i, after[i]);
            wxGetApp().sidebar().update_presets(Preset::TYPE_FILAMENT);
            bundle->export_selections(*wxGetApp().app_config);
        }
        *state = filament_state_json(slot);
    }, 30000);
    if (!ok) return refused<ApiResponse>(503, "the slicer is busy");
    if (!result->ok()) return refused<ApiResponse>(result->status, result->error);
    ApiResponse r;
    r.body = state->dump();
    return r;
}

// POST presets/filament_remove?index=[&replace=][&confirm=1]: the slot menu's Delete
// (Sidebar::delete_filament). Objects using the slot take `replace`'s filament, or the first one.
RemoteAccess::ApiResponse RemoteAccess::api_filament_remove(int slot, int replace, bool confirm)
{
    auto result = std::make_shared<SliceV1::Refusal>(SliceV1::Refusal { 500, "" });
    auto count  = std::make_shared<size_t>(0);
    bool ok     = run_on_main([result, count, slot, replace, confirm]() {
        Plater*       plater = wxGetApp().plater();
        Sidebar&      sb     = wxGetApp().sidebar();
        PresetBundle* bundle = wxGetApp().preset_bundle;
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        const int slots = (int) std::min(sb.combos_filament().size(), bundle->filament_presets.size());
        const int mixed = slot >= 0 && slot < slots ? (int) bundle->mixed_filaments.mixed_filaments_using_physical((unsigned) slot + 1).size() : 0;
        *result = SliceV1::filament_remove_check(slot, slots, replace, mixed, confirm);
        if (!result->ok()) return;
        // The mixed-filament question was asked above (confirm=1), so the desktop does not ask it.
        sb.delete_filament((size_t) slot, replace, true);
        *count = bundle->filament_presets.size();
    }, 60000);
    if (!ok) return refused<ApiResponse>(503, "the slicer is busy");
    if (!result->ok()) return refused<ApiResponse>(result->status, result->error);
    nlohmann::json j;
    j["filaments"] = *count;
    ApiResponse r;
    r.body = j.dump();
    return r;
}

// --------------------------------------------------------- instance + files ----

// ---- paint_v1 (H1): tablet paint sessions, read side ----

namespace {

// What a paint route needs from the GUI thread, taken in one call: the object (shared meshes, its
// paint copied), the palette and the configs the paint depth comes from. Hashing and encoding then
// run on the request's own thread.
struct PaintState
{
    bool                                  found { false };
    PaintV1::ObjectSnapshot               object;
    std::vector<PaintV1::PaletteSlot>     palette;
    DynamicPrintConfig                    print, object_config;
};

std::vector<PaintV1::PaletteSlot> paint_palette(PresetBundle& bundle)
{
    std::vector<PaintV1::PaletteSlot> out;
    const ConfigOptionStrings* colors = bundle.project_config.option<ConfigOptionStrings>("filament_colour");
    for (size_t i = 0; i < bundle.filament_presets.size(); ++i) {
        PaintV1::PaletteSlot p;
        p.preset = bundle.filament_presets[i];
        p.color  = (colors && i < colors->values.size()) ? colors->values[i] : "";
        p.type   = filament_type_of(bundle, p.preset);
        out.push_back(std::move(p));
    }
    return out;
}

// GUI thread. The object with that key, or found false.
void paint_state_of(const std::string& key, PaintState& s)
{
    Plater*        plater = wxGetApp().plater();
    PresetBundle*  bundle = wxGetApp().preset_bundle;
    PartPlateList& plates = plater->get_partplate_list();
    Model&         model  = plater->model();
    for (size_t oi = 0; oi < model.objects.size(); ++oi) {
        const ModelObject* o = model.objects[oi];
        if (PaintV1::object_key(*o) != key)
            continue;
        s.found         = true;
        s.object        = PaintV1::snapshot(*o, int(oi), o->instances.empty() ? -1 : plates.find_instance(int(oi), 0), true);
        s.palette       = paint_palette(*bundle);
        s.print         = bundle->prints.get_edited_preset().config;
        s.object_config = o->config.get();
        return;
    }
}

// GUI thread. What the revision is made of, cheaply: per model part its ObjectID, type, mesh (an edit
// replaces the shared pointer), paint timestamp (every change to the paint gives a new one, undo
// included) and Airbrush field (likewise a new pointer per change), then the palette. Empty when no object has that key.
std::string paint_fingerprint_of(const std::string& key)
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    Model&        model  = wxGetApp().plater()->model();
    for (const ModelObject* o : model.objects) {
        if (PaintV1::object_key(*o) != key)
            continue;
        std::ostringstream fp;
        fp << key << '\n';
        // The Airbrush field too (paint_v1_spray): a spray commits a new field pointer. The cached
        // snapshot holds the fields, so a freed field's address cannot come back as a new one.
        for (const ModelVolume* mv : o->volumes)
            fp << mv->id().id << ' ' << int(mv->type()) << ' ' << (const void*) mv->mesh_ptr().get() << ' '
               << mv->mmu_segmentation_facets.timestamp() << ' ' << (const void*) mv->airbrush_field.get() << '\n';
        fp << PaintV1::palette_hash(paint_palette(*bundle));
        return fp.str();
    }
    return std::string();
}

// The tablet reads an object one model part at a time (a mesh, then its paint), and each read checks
// the revision. Snapshotting and hashing every part's paint on each of those reads made an object of
// 441 parts take about 0.3 s per read, minutes in all (2026-11-04). The last snapshot is kept with
// the fingerprint it was taken at and reused while that still matches. The snapshot holds the meshes,
// so a freed mesh's address cannot come back as a new mesh with the same fingerprint.
struct PaintCache
{
    std::string                       fingerprint;
    std::string                       revision;
    std::shared_ptr<const PaintState> state;
};
std::mutex s_paint_cache_mutex;
PaintCache s_paint_cache;

// GUI thread. The object with that key: the cached snapshot when `reuse` and the fingerprint still
// matches, else a fresh one (`fresh` true, `fingerprint` set for storing with its revision). Only a
// part's mesh and paint reuse it: the session's own answer carries the print preset's paint depth too,
// which the fingerprint does not cover.
void paint_state_cached(const std::string& key, bool reuse, std::shared_ptr<const PaintState>& state, std::string& revision,
                        std::string& fingerprint, bool& fresh)
{
    fingerprint = paint_fingerprint_of(key);
    if (reuse && !fingerprint.empty()) {
        std::lock_guard<std::mutex> lock(s_paint_cache_mutex);
        if (s_paint_cache.state && s_paint_cache.fingerprint == fingerprint) {
            state    = s_paint_cache.state;
            revision = s_paint_cache.revision;
            fresh    = false;
            return;
        }
    }
    auto s = std::make_shared<PaintState>();
    paint_state_of(key, *s);
    state = s;
    fresh = true;
}

const PaintV1::VolumeSnapshot* paint_volume(const PaintV1::ObjectSnapshot& o, int index)
{
    for (const PaintV1::VolumeSnapshot& v : o.volumes)
        if (int(v.index) == index && v.paintable())
            return &v;
    return nullptr;
}

// GUI thread. The PC's Airbrush tool settings (what a new spray on the PC starts with), as the colour
// painting gizmo loads them (GLGizmoMmuSegmentation::airbrush()).
Airbrush::BrushSettings paint_airbrush_brush()
{
    Airbrush::BrushSettings brush;
    if (const AppConfig* cfg = wxGetApp().app_config; cfg != nullptr && cfg->has("airbrush_brush"))
        brush = Airbrush::BrushSettings::from_string(cfg->get("airbrush_brush"));
    brush.sanitize();
    return brush;
}

// GUI thread. Is the colour painting tool open on object `oi` (it would write its own working copy back
// over a tablet's change)?
bool paint_gizmo_open_on(Plater* plater, int oi)
{
    for (GLCanvas3D* canvas : { plater->get_view3D_canvas3D(), plater->get_assmeble_canvas3D() }) {
        if (canvas == nullptr) continue;
        if (canvas->get_gizmos_manager().get_current_type() == GLGizmosManager::EType::MmSegmentation &&
            canvas->get_selection().get_object_idx() == oi)
            return true;
    }
    return false;
}

} // namespace

// GET /api/paint/objects: every object with its key, plate, volumes and whether it can be opened.
// Read-only, so it answers while slicing too.
RemoteAccess::ApiResponse RemoteAccess::api_paint_objects()
{
    auto out = std::make_shared<std::vector<PaintV1::ObjectSnapshot>>();
    bool ok  = run_on_main([out]() {
        Plater*        plater = wxGetApp().plater();
        PartPlateList& plates = plater->get_partplate_list();
        Model&         model  = plater->model();
        for (size_t oi = 0; oi < model.objects.size(); ++oi) {
            const ModelObject* o = model.objects[oi];
            out->push_back(PaintV1::snapshot(*o, int(oi), o->instances.empty() ? -1 : plates.find_instance(int(oi), 0), false));
        }
    }, 30000, "listing objects to paint");
    ApiResponse r;
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    r.body = PaintV1::objects_json(*out).dump();
    return r;
}

// POST /api/paint/sessions, form obj={key}: a session on that object; answers what GET
// /api/paint/sessions/{id} answers. The oldest session goes when there are MAX_SESSIONS.
RemoteAccess::ApiResponse RemoteAccess::api_paint_session_open(const std::string& form)
{
    ApiResponse       r;
    const std::string key = query_param(form, "obj");
    if (key.empty()) { r.status = 400; r.body = json_error("obj= (an object key from /api/paint/objects) is required"); return r; }
    auto s  = std::make_shared<PaintState>();
    bool ok = run_on_main([s, key]() { paint_state_of(key, *s); }, 30000, "opening a paint session");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (!s->found) { r.status = 404; r.body = json_error("no such object"); return r; }
    const size_t triangles = s->object.paint_triangles();
    if (triangles == 0) { r.status = 409; r.body = json_error("the object has no model parts to paint"); return r; }
    if (triangles > PaintV1::MAX_TRIANGLES) { r.status = 409; r.body = json_error("too many triangles to paint on a tablet"); return r; }
    const std::string rev = PaintV1::revision(s->object, s->palette);
    std::string       id;
    {
        std::lock_guard<std::mutex> lock(m_paint_mutex);
        do id = PaintV1::new_session_id(); while (m_paint_sessions.count(id));
        while (m_paint_sessions.size() >= PaintV1::MAX_SESSIONS) {
            auto oldest = m_paint_sessions.begin();
            for (auto it = m_paint_sessions.begin(); it != m_paint_sessions.end(); ++it)
                if (it->second.opened < oldest->second.opened) oldest = it;
            m_paint_sessions.erase(oldest);
        }
        m_paint_sessions[id] = PaintSession { key, std::chrono::steady_clock::now(), {} };
    }
    paint_remember(id, rev, s->object);
    r.body = PaintV1::session_json(id, rev, s->object, s->palette, PaintV1::paint_depth_json(s->print, s->object_config)).dump();
    return r;
}

// GET /api/paint/sessions/{id}            the session: revision, volumes, transforms, palette, paint depth
// GET /api/paint/sessions/{id}/mesh?volume={index}[&rev=]   that volume's mesh (psmesh1)
// GET /api/paint/sessions/{id}/paint?volume={index}[&rev=]  the PC's painting of it (pspaint1)
// GET /api/paint/sessions/{id}/spray?volume={index}[&rev=]  its Airbrush field (psspray1, paint_v1_spray)
// 404: an unknown (or dropped) session, an object no longer in the project, a volume that is not a
// model part. 409 with the current revision: rev= is not what the PC has now.
RemoteAccess::ApiResponse RemoteAccess::api_paint_session(const std::string& id, const std::string& what, const std::string& query)
{
    ApiResponse r;
    std::string key;
    {
        std::lock_guard<std::mutex> lock(m_paint_mutex);
        auto                        it = m_paint_sessions.find(id);
        if (it != m_paint_sessions.end()) key = it->second.object_key;
    }
    if (key.empty()) { r.status = 404; r.body = json_error("no such paint session"); return r; }
    struct Read
    {
        std::shared_ptr<const PaintState> state;
        std::string                       revision, fingerprint;
        bool                              fresh { true };
        Airbrush::BrushSettings           brush;
    };
    auto read = std::make_shared<Read>();
    const bool reuse = !what.empty();
    const bool spray = what == "/spray";
    bool       ok    = run_on_main([read, key, reuse, spray]() {
        paint_state_cached(key, reuse, read->state, read->revision, read->fingerprint, read->fresh);
        if (spray) read->brush = paint_airbrush_brush();
    }, 30000, "reading a paint session");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    const std::shared_ptr<const PaintState> s = read->state;
    if (!s || !s->found) { r.status = 404; r.body = json_error("the object is no longer in the project"); return r; }
    if (read->fresh) {
        read->revision = PaintV1::revision(s->object, s->palette);
        if (!read->fingerprint.empty()) {
            std::lock_guard<std::mutex> lock(s_paint_cache_mutex);
            s_paint_cache = PaintCache { read->fingerprint, read->revision, s };
        }
    }
    const std::string& rev = read->revision;
    paint_remember(id, rev, s->object);
    if (what.empty()) {
        r.body = PaintV1::session_json(id, rev, s->object, s->palette, PaintV1::paint_depth_json(s->print, s->object_config)).dump();
        return r;
    }
    const std::string want = query_param(query, "rev");
    if (!want.empty() && want != rev) {
        r.status = 409;
        r.body   = nlohmann::json { { "error", "the object changed on the PC" }, { "revision", rev } }.dump();
        return r;
    }
    int volume = -1;
    try { volume = std::stoi(query_param(query, "volume")); } catch (...) {}
    const PaintV1::VolumeSnapshot* v = paint_volume(s->object, volume);
    if (v == nullptr || !v->mesh) { r.status = 404; r.body = json_error("no such volume (volume= is a model part's index)"); return r; }
    r.headers = "X-Paint-Revision: " + rev + "\r\nX-Mesh-Hash: " + PaintV1::mesh_hash(v->mesh) + "\r\n";
    if (what == "/mesh") {
        r.type = "application/x-edgeslicer-psmesh";
        r.body = PaintV1::encode_mesh(v->mesh->its);
    } else if (spray) {
        // paint_v1_spray: the part's Airbrush field on the tablet's grid (an empty one without a spray).
        r.headers += "X-Spray-Revision: " + PaintV1::spray_revision(v->field) + "\r\n";
        r.type = "application/x-edgeslicer-psspray";
        r.body = PaintV1::encode_spray(v->field.get(), read->brush);
    } else {
        r.type = "application/x-edgeslicer-pspaint";
        r.body = PaintV1::encode_paint(*v->mesh, v->paint);
    }
    return r;
}

// The paint a session served at `revision`: what a later apply was painted on. Three revisions per
// session are plenty (the tablet sends against the newest it read; one older covers a send that crossed
// a re-read).
void RemoteAccess::paint_remember(const std::string& id, const std::string& revision, const PaintV1::ObjectSnapshot& object)
{
    std::lock_guard<std::mutex> lock(m_paint_mutex);
    auto                        it = m_paint_sessions.find(id);
    if (it == m_paint_sessions.end()) return;
    auto& seen = it->second.seen;
    if (!seen.empty() && seen.back().first == revision) return;
    seen.erase(std::remove_if(seen.begin(), seen.end(), [&](const auto& e) { return e.first == revision; }), seen.end());
    seen.emplace_back(revision, PaintV1::paint_by_volume(object));
    while (seen.size() > 3) seen.erase(seen.begin());
}

// POST /api/paint/sessions/{id}/apply, form path={the hub's spooled body}: the hub's own call for
// POST /r/<token>/i/<pid>/paint/{id}/apply (H2; the body is MBs, so it never goes through the proxy).
// The body is read once and its folder deleted. Everything is checked before anything changes
// (PaintV1::plan_apply); then one undo step, "Paint from tablet", writes each touched model part's
// paint (PaintV1::commit_apply). A part's Airbrush spray is kept, as the PC's own brush keeps it: the
// tablet's paint counts as touch-ups that the next PC spray keeps (/pair paint_v1_keeps_airbrush). 409 while
// slicing or busy, while the colour painting tool is open on that object (it would write its own
// selectors back over the tablet's paint), for a changed mesh, or for triangles the PC painted too.
RemoteAccess::ApiResponse RemoteAccess::api_paint_apply(const std::string& id, const std::string& path_in)
{
    ApiResponse               r;
    boost::system::error_code ec;
    const fs::path            path    = fs::weakly_canonical(fs::path(path_in), ec);
    const fs::path            uploads = fs::weakly_canonical(fs::path(RemoteHub::uploads_dir()), ec);
    if (path_in.empty() || !fs::is_regular_file(path, ec)) { r.status = 404; r.body = json_error("no such file"); return r; }
    if (path.parent_path().parent_path() != uploads) { r.status = 400; r.body = json_error("only a body the hub spooled can be applied"); return r; }
    std::string body;
    {
        const auto size = fs::file_size(path, ec);
        if (!ec && size <= PaintV1::MAX_APPLY_BYTES) {
            boost::nowide::ifstream f(path.string(), std::ios::binary);
            body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        fs::remove_all(path.parent_path(), ec); // read once: the body is not kept on the PC
    }
    auto req = std::make_shared<PaintV1::ApplyRequest>();
    std::string error;
    if (body.empty() || !PaintV1::decode_apply(body, *req, error)) {
        r.status = 400;
        r.body   = json_error(error.empty() ? "the paint body could not be read" : error);
        return r;
    }
    std::string key;
    auto        base = std::make_shared<PaintV1::PaintByVolume>();
    bool        known = false;
    {
        std::lock_guard<std::mutex> lock(m_paint_mutex);
        auto                        it = m_paint_sessions.find(id);
        if (it != m_paint_sessions.end()) {
            key = it->second.object_key;
            for (const auto& e : it->second.seen)
                if (e.first == req->revision) { *base = e.second; known = true; }
        }
    }
    if (key.empty()) { r.status = 404; r.body = json_error("no such paint session"); return r; }
    auto result = std::make_shared<std::pair<int, nlohmann::json>>(500, nlohmann::json());
    auto after  = std::make_shared<PaintState>();
    bool ok = run_on_main([result, after, req, base, known, key]() {
        Plater* plater = wxGetApp().plater();
        if (auto blocked = edit_blocked(plater); blocked.first != 200) {
            *result = { blocked.first, { { "error", blocked.second } } };
            return;
        }
        PaintState now;
        paint_state_of(key, now);
        if (!now.found) { *result = { 404, { { "error", "the object is no longer in the project" } } }; return; }
        const int oi = now.object.index;
        if (paint_gizmo_open_on(plater, oi)) {
            *result = { 409, { { "error", "the colour painting tool is open on this object on the PC; close it and send again" } } };
            return;
        }
        const std::string    rev  = PaintV1::revision(now.object, now.palette);
        PaintV1::ApplyPlan   plan = PaintV1::plan_apply(*req, now.object, rev, known ? base.get() : nullptr, now.palette.size());
        if (plan.status != 200) { *result = { plan.status, plan.answer }; return; }
        ModelObject* o = plater->model().objects[size_t(oi)];
        plater->select_view_3D("3D");
        plater->take_snapshot(PaintV1::APPLY_UNDO_LABEL);
        const size_t   triangles = plan.triangles;
        nlohmann::json volumes   = PaintV1::commit_apply(*o, plan);
        // As the PC's own colour gizmo does after a stroke (GLGizmoMmuSegmentation::notify_paint_changed).
        wxGetApp().obj_list()->update_info_items(size_t(oi));
        plater->get_partplate_list().notify_instance_update(oi, 0);
        plater->get_view3D_canvas3D()->post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
        plater->notify_filament_usage_changed();
        paint_state_of(key, *after);
        const std::string new_rev = PaintV1::revision(after->object, after->palette);
        *result = { 200, { { "ok", true }, { "revision", new_rev }, { "undo_label", topmost_undo_label(plater) },
                           { "triangles", triangles }, { "volumes", volumes } } };
    }, 120000, "applying tablet paint");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first == 200 && after->found)
        paint_remember(id, result->second["revision"].get<std::string>(), after->object);
    r.status = result->first;
    r.body   = result->second.dump();
    return r;
}

// POST /api/paint/sessions/{id}/spray, form path={the hub's spooled body}: the hub's own call for POST
// /r/<token>/i/<pid>/paint/{id}/spray (Airbrush P1, H1; paint_v1_spray). Read once and deleted, like an
// apply. The GUI thread only takes a snapshot (a few ms); the checks, the merge into the PC's field and the
// PC's own bake run on this request's thread, as the gizmo bakes on a worker; then the GUI thread checks the
// object did not change meanwhile (else the whole thing is planned again, twice at most) and commits field
// and paint - with the tablet's brush edits from an embedded PSA1 - as one undo step, "Spray from tablet".
// The cost meter's estimate runs here afterwards.
RemoteAccess::ApiResponse RemoteAccess::api_paint_spray(const std::string& id, const std::string& path_in)
{
    ApiResponse               r;
    boost::system::error_code ec;
    const fs::path            path    = fs::weakly_canonical(fs::path(path_in), ec);
    const fs::path            uploads = fs::weakly_canonical(fs::path(RemoteHub::uploads_dir()), ec);
    if (path_in.empty() || !fs::is_regular_file(path, ec)) { r.status = 404; r.body = json_error("no such file"); return r; }
    if (path.parent_path().parent_path() != uploads) { r.status = 400; r.body = json_error("only a body the hub spooled can be applied"); return r; }
    std::string body;
    {
        const auto size = fs::file_size(path, ec);
        if (!ec && size <= PaintV1::MAX_SPRAY_BYTES) {
            boost::nowide::ifstream f(path.string(), std::ios::binary);
            body.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        }
        fs::remove_all(path.parent_path(), ec); // read once: the body is not kept on the PC
    }
    auto        req = std::make_shared<PaintV1::SprayRequest>();
    std::string error;
    if (body.empty() || !PaintV1::decode_spray_request(body, *req, error)) {
        r.status = 400;
        r.body   = json_error(error.empty() ? "the spray body could not be read" : error);
        return r;
    }
    body.clear();
    body.shrink_to_fit();
    std::string key;
    auto        base  = std::make_shared<PaintV1::PaintByVolume>();
    bool        known = false;
    {
        std::lock_guard<std::mutex> lock(m_paint_mutex);
        auto                        it = m_paint_sessions.find(id);
        if (it != m_paint_sessions.end()) {
            key = it->second.object_key;
            if (req->has_apply)
                for (const auto& e : it->second.seen)
                    if (e.first == req->apply.revision) { *base = e.second; known = true; }
        }
    }
    if (key.empty()) { r.status = 404; r.body = json_error("no such paint session"); return r; }

    // What the GUI thread hands over: the object (meshes and fields shared, paint copied), its
    // fingerprint, and what the plan needs from the PC's settings.
    struct Prep
    {
        int                     status { 200 };
        nlohmann::json          answer;
        PaintState              state;
        std::string             fingerprint;
        PaintV1::SprayContext   context;
    };
    struct Commit
    {
        int                                 status { 200 };
        nlohmann::json                      answer;
        bool                                changed { false };
        nlohmann::json                      volumes;
        std::string                         undo_label;
        std::shared_ptr<PaintState>         after;
        std::shared_ptr<Airbrush::CostJob>  cost;
        bool                                swap_assumed { false };
    };
    auto blocked_answer = [](const std::pair<int, std::string>& b) {
        return nlohmann::json { { "error", b.second }, { "code", "busy" } };
    };
    auto plan = std::make_shared<PaintV1::SprayPlan>();
    auto done = std::make_shared<Commit>();
    for (int attempt = 0; attempt < 3; ++attempt) {
        auto prep = std::make_shared<Prep>();
        bool ok   = run_on_main([prep, key, blocked_answer]() {
            Plater* plater = wxGetApp().plater();
            if (auto blocked = edit_blocked(plater); blocked.first != 200) {
                prep->status = blocked.first;
                prep->answer = blocked_answer(blocked);
                return;
            }
            paint_state_of(key, prep->state);
            if (!prep->state.found) { prep->status = 404; prep->answer = { { "error", "the object is no longer in the project" } }; return; }
            if (paint_gizmo_open_on(plater, prep->state.object.index)) {
                prep->status = 409;
                prep->answer = { { "error", "the colour painting tool is open on this object on the PC; close it and send again" }, { "code", "gizmo_open" } };
                return;
            }
            prep->fingerprint = paint_fingerprint_of(key);
            PaintV1::SprayContext& c = prep->context;
            c.filaments = prep->state.palette.size();
            c.brush     = paint_airbrush_brush();
            if (PresetBundle* bundle = wxGetApp().preset_bundle) {
                c.printer_nozzle          = Airbrush::finest_nozzle(bundle->printers.get_edited_preset().config);
                const size_t num_physical = size_t(std::max(wxGetApp().filaments_cnt(), 0));
                c.ladder                  = Airbrush::ladder_from_mixed(bundle->mixed_filaments, num_physical);
            }
        }, 30000, "reading an object to spray");
        if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
        const std::string rev = PaintV1::revision(prep->state.object, prep->state.palette);
        if (prep->status != 200) {
            if (prep->status == 409) prep->answer["revision"] = rev;
            r.status = prep->status;
            r.body   = prep->answer.dump();
            return r;
        }
        // Off the GUI thread: the checks, the merge and the PC's own bake.
        *plan = PaintV1::plan_spray(*req, prep->state.object, rev, known ? base.get() : nullptr, prep->context);
        if (plan->status == 200)
            PaintV1::run_spray(*plan);
        if (plan->status != 200) {
            r.status = plan->status;
            r.body   = plan->answer.dump();
            return r;
        }
        *done = Commit();
        const std::string fingerprint = prep->fingerprint;
        const int         oi          = prep->state.object.index;
        ok = run_on_main([plan, done, key, fingerprint, oi, blocked_answer]() {
            Plater* plater = wxGetApp().plater();
            if (auto blocked = edit_blocked(plater); blocked.first != 200) {
                done->status = blocked.first;
                done->answer = blocked_answer(blocked);
                return;
            }
            if (paint_gizmo_open_on(plater, oi)) {
                done->status = 409;
                done->answer = { { "error", "the colour painting tool is open on this object on the PC; close it and send again" }, { "code", "gizmo_open" } };
                return;
            }
            // Anything the plan was made from that changed while it baked (paint, a field, a mesh, the
            // palette, undo): plan it again.
            if (paint_fingerprint_of(key) != fingerprint) { done->changed = true; return; }
            Model& model = plater->model();
            if (oi < 0 || size_t(oi) >= model.objects.size()) { done->changed = true; return; }
            ModelObject* o = model.objects[size_t(oi)];
            if (!plan->jobs.empty() || !plan->apply.paint.empty()) {
                plater->select_view_3D("3D");
                // One undo step: the tablet's brush edits, each sprayed part's field and its baked paint.
                plater->take_snapshot(PaintV1::SPRAY_UNDO_LABEL);
                done->volumes = PaintV1::commit_spray(*o, *plan);
                // As the PC's own colour gizmo does after a bake (GLGizmoMmuSegmentation::notify_paint_changed).
                wxGetApp().obj_list()->update_info_items(size_t(oi));
                plater->get_partplate_list().notify_instance_update(oi, 0);
                plater->get_view3D_canvas3D()->post_event(SimpleEvent(EVT_GLCANVAS_SCHEDULE_BACKGROUND_PROCESS));
                plater->notify_filament_usage_changed();
            } else
                done->volumes = nlohmann::json::array();
            done->undo_label = topmost_undo_label(plater);
            done->after      = std::make_shared<PaintState>();
            paint_state_of(key, *done->after);
            // The cost meter's job, estimated off this thread below.
            if (PresetBundle* bundle = wxGetApp().preset_bundle; bundle != nullptr && !o->instances.empty()) {
                const size_t num_physical = size_t(std::max(wxGetApp().filaments_cnt(), 0));
                done->cost = std::make_shared<Airbrush::CostJob>(
                    Airbrush::make_cost_job(*o, 0, bundle->full_config(), bundle->mixed_filaments, num_physical, &done->swap_assumed));
            }
        }, 120000, "committing a tablet spray");
        if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
        if (!done->changed)
            break;
    }
    if (done->changed) {
        r.status = 409;
        r.body   = nlohmann::json { { "error", "the object kept changing on the PC while the spray baked; send again" }, { "code", "busy" } }.dump();
        return r;
    }
    if (done->status != 200) {
        r.status = done->status;
        r.body   = done->answer.dump();
        return r;
    }
    std::string new_rev;
    if (done->after && done->after->found) {
        new_rev = PaintV1::revision(done->after->object, done->after->palette);
        paint_remember(id, new_rev, done->after->object);
    }
    std::unique_ptr<Airbrush::CostJobResult> cost;
    if (done->cost && !done->cost->parts.empty())
        cost = std::make_unique<Airbrush::CostJobResult>(Airbrush::run_cost_job(*done->cost));
    r.body = PaintV1::spray_answer(new_rev, done->undo_label, plan->apply.triangles, done->volumes,
                                   PaintV1::spray_cost_json(cost.get(), done->swap_assumed))
                 .dump();
    return r;
}

// Cheap (no GUI thread): what the hub lists for this instance.
RemoteAccess::ApiResponse RemoteAccess::api_info()
{
    // Refresh the cached current plate for the next read (the hub probes every few seconds);
    // never wait for the GUI thread here, a busy slicer must still answer /api/info.
    post_to_main([]() {
        if (Plater* plater = wxGetApp().plater())
            RemoteAccess::get().m_current_plate = plater->get_partplate_list().get_curr_plate_index();
    });
    ApiResponse r;
    nlohmann::json j;
    std::lock_guard<std::mutex> lock(m_mutex);
    j["pid"]     = (long) wxGetProcessId();
    j["port"]    = m_port;
    j["title"]   = m_title;
    j["path"]    = m_path;
    j["slicing"] = m_slicing;
    // slice_v1: what the hub's instance list shows for a slicer that is slicing (the plate's own
    // slicing_percent, as /api/plates reports it; -1 / 0 while idle).
    j["slicing_plate"]   = m_slicing ? m_slicing_plate : -1;
    j["slicing_percent"] = m_slicing ? m_slicing_percent : 0;
    j["current_plate"]   = m_current_plate.load();
    j["hidden"]  = m_hidden;
    j["version"] = std::string(SLIC3R_VERSION);
    // Where this PC keeps the G-code archive. The hub reads it so that a running job's
    // thumbnail still resolves once every slicer window is closed (GET /r/<token>/printers/
    // <id>/thumbnail.png): the sidecars are plain files, but only an instance knows which
    // folder the preference points at. A path on this PC, and this API is loopback-only.
    j["archive_dir"] = GcodeArchive::dir();
    // And whether it is on, and how many records it keeps, so the hub can list the archive itself
    // (GET /r/<token>/api/archive) with the same "storing is off" note the instance's own list has.
    j["archive_enabled"] = GcodeArchive::enabled();
    j["archive_max"]     = GcodeArchive::max_records();
    j["needs_attention"]  = m_needs_attention;
    j["attention_reason"] = m_attention_reason;
    j["attention_kind"]   = m_attention_kind;
    j["attention_since"]  = m_attention_since;
    j["modal_open"]       = m_modal_depth;
    j["gui_stall_ms"]     = m_gui_tick_ms ? now_ms() - m_gui_tick_ms : 0;
    j["attention"]        = nlohmann::json::array();
    for (const Attention& a : m_attention)
        j["attention"].push_back({ {"time", a.time}, {"dialog", a.dialog}, {"answered", a.answered} });
    r.body       = j.dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::api_attention_clear()
{
    clear_attention("dismissed from the phone");
    return api_info();
}

// What this instance's watcher has seen (RemoteEvents). The hub keeps the real, merged history;
// this ring is per instance and is what a person debugging one printer wants to read.
RemoteAccess::ApiResponse RemoteAccess::api_events(int since)
{
    ApiResponse r;
    r.body = RemoteEvents::recent(since).dump();
    return r;
}

// Test hooks, only with SNORCA_DEBUG_ROUTES=1: sleep = block the GUI thread (watchdog), modal =
// a plain wxMessageDialog through the policy hook, file = a wxFileDialog (needs a person),
// events = run the event watcher's transition rule over snapshots from the body (no printers).
RemoteAccess::ApiResponse RemoteAccess::api_debug(const std::string& what, const std::string& query, const std::string& body)
{
    ApiResponse r;
    wxString    on;
    if (!wxGetEnv("SNORCA_DEBUG_ROUTES", &on) || on != "1") { r.status = 404; r.body = json_error("debug routes are off"); return r; }
    if (what == "hms") {
        // Which HMS table a serial picks and what that table says about one code - the same
        // lookup snapshot_bambu does, with every piece that decides it spelled out.
        //   /api/debug/hms?dev=<serial>&code=<8 or 16 hex>[&lang=<code>]
        // `local_*` reads the shipped and downloaded tables directly; `live_*` goes through the
        // app's own HMSQuery, which also refreshes from the cloud in the background. They differ
        // only when the app has no HMSQuery at all (stealth mode, GUI_App.cpp) or the app's
        // language is not the one asked for.
        const std::string dev  = query_param(query, "dev");
        std::string       code = query_param(query, "code");
        for (char& c : code) c = (char) Slic3r::ascii_toupper((unsigned char) c);
        std::string lang = query_param(query, "lang");
        if (lang.empty()) lang = HMSQuery::hms_language_code();
        const std::string   series = HMSQuery::get_dev_id_type(dev);
        const unsigned long print_error = std::strtoul(code.c_str(), nullptr, 16);
        nlohmann::json      out;
        out["dev_id"]        = dev;
        out["dev_id_type"]   = series;
        out["code"]          = code;
        out["lang"]          = lang;
        out["app_lang"]      = HMSQuery::hms_language_code();
        out["file"]          = HMSQuery::get_hms_file(QUERY_HMS_INFO, lang, series);
        out["data_dir"]      = data_dir();
        out["resources_dir"] = resources_dir();
        {
            HMSQuery probe;
            wxString msg;
            const bool found = code.size() > 8 ? !(msg = probe.query_hms_msg_local(dev, code, lang)).IsEmpty()
                                               : probe.query_print_error_msg_local(dev, (int) print_error, lang, msg);
            out["local_found"] = found;
            out["local_text"]  = std::string(msg.ToUTF8().data());
        }
        HMSQuery* q     = wxGetApp().get_hms_query();
        out["has_query"] = (q != nullptr);
        if (q) {
            wxString msg;
            const bool found = code.size() > 8 ? !(msg = q->query_hms_msg(dev, code)).IsEmpty()
                                               : q->query_print_error_msg(dev, (int) print_error, msg);
            out["live_found"] = found;
            out["live_text"]  = std::string(msg.ToUTF8().data());
        }
        r.body = out.dump();
        return r;
    }
    if (what == "events") {
        // Pure: no GUI thread, no printer, no clock. This is how the transition rule is covered.
        try {
            r.body = RemoteEvents::replay(nlohmann::json::parse(body.empty() ? "{}" : body)).dump();
        } catch (const std::exception& e) {
            r.status = 400;
            r.body   = json_error(std::string("the snapshots are not JSON: ") + e.what());
        }
        return r;
    }
    auto out = std::make_shared<nlohmann::json>();
    int  ms  = 20000;
    try { const std::string v = query_param(query, "ms"); if (!v.empty()) ms = std::stoi(v); } catch (...) {}
    bool ok = run_on_main([out, what, ms]() {
        if (what == "sleep") {
            wxMilliSleep(ms);
            (*out)["slept_ms"] = ms;
        } else if (what == "modal") {
            wxMessageDialog dlg(wxGetApp().mainframe, "Debug: a question nobody should have to answer", "Debug modal", wxYES_NO | wxCANCEL);
            (*out)["answer"] = dlg.ShowModal();
        } else if (what == "file") {
            wxFileDialog dlg(wxGetApp().mainframe, "Debug: choose a file", "", "", "*.*", wxFD_OPEN);
            (*out)["answer"] = dlg.ShowModal();
        } else {
            (*out)["error"] = "unknown debug route";
        }
    }, 5000, "a debug request");
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    r.body = out->dump();
    return r;
}

// Show or hide this instance's window. Without `show` it only reports.
RemoteAccess::ApiResponse RemoteAccess::api_window(const std::string& show)
{
    ApiResponse r;
    const int want = show.empty() ? -1 : ((show == "0" || show == "false") ? 0 : 1);
    auto out = std::make_shared<nlohmann::json>();
    bool ok  = run_on_main([out, want]() {
        MainFrame* mf = wxGetApp().mainframe;
        if (mf == nullptr) return;
        if (want == 1) {
            if (mf->IsIconized()) mf->Iconize(false);
            mf->Show(true);
            mf->Raise();
#ifdef _WIN32
            ::SetForegroundWindow((HWND) mf->GetHandle()); // the hub called AllowSetForegroundWindow(pid)
#endif
        } else if (want == 0) {
            mf->Hide();
        }
        const bool hidden = !mf->IsShown();
        RemoteAccess::get().set_hidden(hidden);
        (*out)["hidden"]   = hidden;
        (*out)["iconized"] = mf->IsIconized();
    }, 5000);
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (out->empty()) { r.status = 503; r.body = json_error("no main window"); return r; }
    r.body = out->dump();
    return r;
}

// End this instance. discard=1 skips the unsaved-project handling; otherwise the usual close
// path runs and its auto-confirmed Yes saves - so an unnamed dirty project first gets a name
// under <datadir>/hub/saves (never a file dialog), exactly as api_project_open does.
RemoteAccess::ApiResponse RemoteAccess::api_quit(bool discard)
{
    ApiResponse r;
    auto result = std::make_shared<std::pair<int, std::string>>(500, "not run");
    bool ok     = run_on_main([result, discard]() {
        Plater* plater = wxGetApp().plater();
        if (plater == nullptr || wxGetApp().mainframe == nullptr) { *result = { 500, "no main window" }; return; }
        if (!discard && plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        // A project opened from a ZIP would ask Save As on the PC; it goes to hub/saves too.
        if (!discard && plater->is_project_dirty() && !plater->model().objects.empty() &&
            (plater->get_project_filename(".3mf").IsEmpty() || plater->opened_from_zip()))
            prepare_remote_save(plater);
        *result = { 200, "" };
    }, 15000);
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second); return r; }
    // The close runs after this response has been written.
    post_to_main([discard]() {
        if (wxGetApp().mainframe) wxGetApp().mainframe->request_quit(discard);
    });
    r.body = "{\"ok\":true}";
    return r;
}

// Open a file the hub spooled from the phone. mode=load (.3mf only): the project on screen
// is saved first — to its own file, or to <datadir>/hub/saves when it was never saved —
// then the uploaded project replaces it. mode=import: the model is added to the current
// plate. Prompts along the way answer themselves (auto_confirm).
RemoteAccess::ApiResponse RemoteAccess::api_project_open(const std::string& path_in, const std::string& mode_in)
{
    ApiResponse r;
    boost::system::error_code ec;
    const fs::path path    = fs::weakly_canonical(fs::path(path_in), ec);
    const fs::path uploads = fs::weakly_canonical(fs::path(RemoteHub::uploads_dir()), ec);
    if (path_in.empty() || !fs::is_regular_file(path, ec)) { r.status = 404; r.body = json_error("no such file"); return r; }
    if (path.parent_path().parent_path() != uploads) { r.status = 400; r.body = json_error("only files uploaded through the hub can be opened"); return r; }
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return (char) Slic3r::ascii_tolower(c); });
    const std::string mode = mode_in.empty() ? (ext == ".3mf" ? "load" : "import") : mode_in;
    if (mode != "load" && mode != "import") { r.status = 400; r.body = json_error("mode must be load or import"); return r; }
    if (mode == "load" && ext != ".3mf") { r.status = 400; r.body = json_error("only a .3mf can be loaded as a project; use mode=import"); return r; }

    auto result = std::make_shared<std::pair<int, std::string>>(500, "");
    auto out    = std::make_shared<nlohmann::json>();
    take_error();
    bool ok     = run_on_main([result, out, path, mode]() {
        Plater* plater = wxGetApp().plater();
        if (plater->is_background_process_slicing()) { *result = { 409, "slicing in progress" }; return; }
        const wxString file = wxString::FromUTF8(path.string());
        if (mode == "load") {
            if (!plater->model().objects.empty() || plater->is_project_dirty()) {
                const RemoteSaveTarget target = prepare_remote_save(plater);
                if (plater->save_project(false) != wxID_YES) {
                    undo_remote_save(plater, target);
                    *result = { 500, "could not save the current project" };
                    return;
                }
                (*out)["saved"] = plater->get_project_filename(".3mf").ToUTF8().data();
            }
            // "<loadall>" skips the open-project-or-import-geometry question.
            plater->load_project(file, "<loadall>");
            boost::system::error_code ig;
            const fs::path now(plater->get_project_filename(".3mf").ToUTF8().data());
            if (!fs::exists(now, ig) || !fs::equivalent(now, path, ig)) { *result = { 500, "the project did not load" }; return; }
        } else {
            const std::vector<std::string> files { path.string() };
            const std::vector<size_t>      res = plater->load_files(files, LoadStrategy::LoadModel);
            if (res.empty()) { *result = { 500, "nothing was imported" }; return; }
            (*out)["objects"] = res.size();
            const ColorImport ci = RemoteAccess::get().take_color_import();
            if (ci.valid)
                (*out)["colors"] = { {"input", ci.input}, {"clusters", ci.clusters},
                                     {"reused", ci.reused}, {"added", ci.added}, {"merged", ci.merged} };
        }
        wxGetApp().mainframe->select_tab(MainFrame::tp3DEditor);
        (*out)["project"] = plater->get_project_filename(".3mf").ToUTF8().data();
        *result           = { 200, "" };
    }, 15 * 60 * 1000); // big projects take a while to save and load
    if (!ok) { r.status = 503; r.body = json_error("the slicer is busy"); return r; }
    const std::string shown = take_error(); // what the slicer would have put in a dialog
    if (result->first != 200) { r.status = result->first; r.body = json_error(result->second + (shown.empty() ? "" : ": " + shown)); return r; }
    r.body = out->dump();
    return r;
}

RemoteAccess::ApiResponse RemoteAccess::handle_api(const std::string& method, const std::string& path, const std::string& query, const std::string& body)
{
    ApiResponse r;
    // The main window is going away: say so at once rather than queueing work for a GUI thread
    // that will not run it (and must not - the Plater may already be gone).
    if (gui_closing()) {
        r.status = 503;
        r.body   = json_error("the slicer is closing");
        return r;
    }
    auto num  = [](const std::string& s, int def) { try { return s.empty() ? def : std::stoi(s); } catch (...) { return def; } };
    auto numd = [](const std::string& s, double def) { try { return s.empty() ? def : std::stod(s); } catch (...) { return def; } };
    if (path.empty() || path == "/") {
        nlohmann::json j;
        j["name"]    = "EdgeSlicer remote API";
        // 3: slice_v1 (plates/{index}/result, jobs/{id}/cancel, presets type, image ETags);
        // 4: PR D, arrange (layout lists overhanging instances, plates/loose, blocked, arrange /
        //    orient, objects/printable, transform plate=, undo); 5: PR F; 6: PR E; 7: PR G (plates,
        //    objects and save); 8: paint_v1 (H1, paint objects and read sessions); 9: paint_v1 apply (H2);
        //    10: paint_v1_spray (Airbrush P1 H1, GET and POST paint/sessions/{id}/spray)
        j["version"] = SliceV1::INSTANCE_API_VERSION;
        j["routes"]  = nlohmann::json::array({
            { {"method", "GET"},  {"path", "/api"},                        {"description", "this manifest"} },
            { {"method", "GET"},  {"path", "/api/info"},                   {"description", "this instance: pid, project title and path, slicing flag, hidden flag, archive_dir (where the G-code archive keeps its sidecars)"} },
            { {"method", "GET"},  {"path", "/api/window"},                 {"description", "is this instance's window shown? {hidden, iconized}"} },
            { {"method", "POST"}, {"path", "/api/window?show=1|0"},        {"description", "show (and raise) or hide this instance's window"} },
            { {"method", "POST"}, {"path", "/api/quit[?discard=1]"},       {"description", "close this instance; without discard the unsaved project is saved first (an unnamed one under <datadir>/hub/saves)"} },
            { {"method", "POST"}, {"path", "/api/attention/clear"},        {"description", "dismiss the needs-attention flag (see /api/info: needs_attention, attention_reason, attention[])"} },
            { {"method", "POST"}, {"path", "/api/project/open"},           {"description", "form body path={file uploaded through the hub}&mode=load|import; load (.3mf) saves the current project first, import adds the model to the plate"} },
            { {"method", "GET"},  {"path", "/api/plates"},                 {"description", "project, project_dirty (PR G), printer preset, filaments, bed_types [{id, label}] (the bed types a plate may take; empty when the printer has one) and every plate with name, objects, bed_type {id, label, own} (null without bed_types), slice state, time and filament estimates; loose_count = instances on no plate; place_count = objects Place loose objects (arrange?loose=1) would move; per plate blocked = why the PC will not slice it (null | empty | outside (a printable object hangs over the edge: Arrange fixes it) | locked (the same on a locked plate) | not_printable (every object set not to print)) and outside_count"} },
            { {"method", "GET"},  {"path", "/api/plates/loose"},           {"description", "the instances on no plate (pushed fully off the bed, e.g. by a printer change): {count, objects [the layout's per-instance fields, outside true]}"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/thumbnail.png"}, {"description", "rendered plate preview"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/layout"},  {"description", "top-down layout: plate box, locked, exclude areas, every instance registered on the plate (those hanging over its edge too) with its convex hull (mm), bbox, position, Z rotation, scale, colour, printable and outside (the slicer's own test: it hangs over the edge or into an exclude area); prime_tower (slice_prime_tower): null when the plate prints none, else {x, y (its anchor, the body's front left corner), width, depth, brim, rotation (degrees about the anchor), footprint [[x, y]] (brim included, turned), overlaps (it meets an object's outline grown by its brim and the tower margin)}"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/prime_tower"}, {"description", "form x=&y= (slice_prime_tower): move that plate's prime tower to anchor x, y (the layout's frame) like dragging it on the PC (undoable; selects the plate); the PC keeps it on the plate (a drop just past the edge snaps onto it; one far out is re-placed clear of the objects); answers {prime_tower (the layout's shape, where it is now), undo_label}; 404 when the plate prints no tower, 409 while slicing or for a locked plate"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/arrange[?loose=1]"}, {"description", "arrange that plate like its Arrange icon, or with loose=1 place loose objects: only the printable objects on no plate or over the edge of an unlocked plate move, into free space on the plates there are (a new plate when none has room); every object already on a plate stays where it is and no plate is removed; one that fits on no plate of the printer (too large or too tall) stays where it is and the job ends error naming it; returns {job, plate (-1 = loose), kind arrange, undo_label}; the job (kind arrange) ends done | error | cancelled with result {plates, loose_count, place_count, blocked []}; 409 while slicing, while another task runs on the PC, for an empty or locked plate, or with loose=1 when place_count is 0; all=1 (re-arrange every plate) is refused with 400"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/orient"},  {"description", "auto-orient the objects on that plate like its Orient icon; the same job shape as arrange (kind orient)"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/preview"}, {"description", "slice preview state: sliced flag, layer heights, current layer range; loads that plate's G-code into the PC's preview. Sliced: color_by {current, choices [{id, label}]} (the desktop's view types by config name) and options [{id travel|wipe|retract|unretract|seam|tool_change, label, visible}] (the PC's own)"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/preview.png?view=front|rear|left|right&layer={index}&w=&h=[&zoom=&cx=&cy=][&color_by=][&from={index}][&options=seam,travel][&hide=support,skirt]"}, {"description", "orthographic render of the toolpaths of layers from..layer (the PC's layer slider follows); zoom over the fit and the fitted-image fraction shown at the centre; X-Preview-Zoom = zoom really used. color_by: a color_by choice (400 if unknown), the PC's own when absent; options: the moves to draw (absent: the PC's own); hide: feature ids not drawn. The PC's view type, moves and features are put back after the frame"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/preview/status"}, {"description", "sliced / slicing / slicing_percent / result_id for that plate, without changing what the PC shows"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/preview/legend[?color_by=][&hide=]"}, {"description", "the legend of a colouring (the PC's own when absent; 400 if unknown): {index, result_id, color_by, label, kind discrete|gradient}; feature_type: items [{id, label, color, time_s, percent, visible}] + travel {time_s, percent} + time_s; color_print: items [{id filament_N, filament (0-based), label, color}]; gradients: gradient {unit, decimals, min, max, stops [{value, color}]}"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/preview/layers"}, {"description", "{index, result_id, layers [{z, height, time_s}]}: every layer's top Z, height and estimated time (time_s null when unknown)"} },
            { {"method", "GET"},  {"path", "/api/plates/{index}/result"},  {"description", "a sliced plate's results (404 when it is not sliced): {index, result_id, time_s, time_silent_s?, prepare_time_s, layers? (layer count), gcode_bytes?, filaments [{index, preset, type, color, grams, meters, cost, price_per_kg, model_g, support_g, flush_g, tower_g}] (slots that extruded anything), total {grams, meters, cost (filament + machine time), material_cost, machine_cost, flush_grams, filament_changes}, cost {prices_known, machine_rate_known, machine_rate_per_h, material, machine, fees, total_cost, markup, selling_price, has_markup}, warnings [{code, severity info|warning|error, text, object?, z?}]}. The desktop's own figures: the preview's cost panel (your price and rate overrides included, fees and markup as it shows them). Cache-Control: private, no-cache + ETag (If-None-Match answers 304). Plate images (thumbnail.png, preview.png) also carry an ETag, and with ?v={result_id} (non-zero) Cache-Control: private, max-age=86400"} },
            { {"method", "POST"}, {"path", "/api/objects/transform"},       {"description", "form obj=&inst=[&x=&y=][&rz=][&scale=][&center=1][&plate={index}]: move / rotate / scale one instance like the sidebar (undoable); plate= centres it on that plate (an object on no plate comes back that way); answers {offset, rz, scale, plate, undo_label}"} },
            { {"method", "POST"}, {"path", "/api/objects/printable"},       {"description", "form obj=[&inst=]&on=1|0: the object list's Printable toggle for one instance, or every instance of the object (undoable); answers {obj, inst, printable, plate}"} },
            // PR G (slice_plates_edit, slice_objects_edit, slice_project_save)
            { {"method", "POST"}, {"path", "/api/plates/add"},             {"description", "the toolbar's Add plate: a new plate at the end, selected (undoable); answers {index, plates, undo_label}; 409 at the PC's plate limit, while slicing or while another task runs on the PC"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/delete[?objects=keep|delete][&confirm=1]"}, {"description", "the plate's Delete (undoable): keep (default, the PC's way) leaves its objects off every plate (loose_count; arrange?loose=1 puts them back), delete deletes them first (a second undo step); a plate with objects needs confirm=1, the last plate cannot go, objects=delete refuses a part of a cut object; answers {plates, loose_count, undo_label, undo_labels (newest first)}"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/rename"},  {"description", "form name= (control characters dropped, trimmed, at most 250 characters; empty clears it): Plate Settings' name; no undo step; answers {index, name}"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/worklist"}, {"description", "form [printer={id}][&name=][&notify=0] (Developer mode; PC only, not on the phone): the sliced plate to the Work List as a manual job, exported as its send would upload it (a .gcode.3mf for a Bambu printer or preset, else the G-code); printer = a Bambu dev_id, sm:<id> or ph:<id>, empty / host / connect = the pool of the plate's model; nothing is sent or started; answers {ok, id, target, message}; 409 when the plate is not sliced, the slicer is slicing or this copy does not own the hub, 403 outside Developer mode"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/bed_type"}, {"description", "form bed_type={an id of bed_types on /api/plates}|default (follow the project's): Plate Settings' bed type; a change of the bed type in use invalidates that plate's slice; 409 when the printer has a single bed type; answers {index, bed_type {id, label, own}}"} },
            { {"method", "POST"}, {"path", "/api/objects/delete"},          {"description", "form obj=[&inst=]: Delete in the 3D view - the whole object, or with inst that one instance (undoable); a part of a cut object is refused (409: the PC asks first); answers {objects (count left), plate, undo_label}"} },
            { {"method", "POST"}, {"path", "/api/objects/duplicate"},       {"description", "form obj=&inst=[&count=1..50]: Clone (Ctrl+K) - count copies of that instance as new objects in the nearest free space on its plate (undoable; it uses the PC's object clipboard as Clone does); arrange afterwards with /api/plates/{index}/arrange; answers {added [object indices], plate, undo_label}"} },
            { {"method", "POST"}, {"path", "/api/project/save"},            {"description", "Save project (Ctrl+S): to its own file, or a project never saved to <datadir>/hub/saves/Untitled_<stamp>.3mf (new_file true); 409 for an empty project; answers {project, new_file, dirty}"} },
            { {"method", "POST"}, {"path", "/api/undo[?expect={label}]"},   {"description", "one undo step, as Ctrl+Z in the 3D view; with expect (the undo_label arrange, orient or transform answered) nothing is undone unless that is still the last change (409 with its label); answers {ok, label}"} },
            { {"method", "GET"},  {"path", "/api/printers[?plate={index}]"}, {"description", "known printers with live status, plus configured [every printer id set up in this slicer, offline ones included - what the hub prunes its remembered rows by] and configured_unsure_kinds [bambu_cloud without a Bambu sign-in], and what a send needs:kind bambu|printhost|connect|snapmaker, online, lan_mode, access_code_set, sdcard, has_ams, model_matches, can_upload, can_print, options (the desktop's remembered defaults), upload_name (the file name the desktop's export would give plate {index}, the current plate without it - print hosts, the connected Snapmaker and a Snapmaker over the LAN); a Snapmaker over the LAN adds ip, port, added_by, toolheads, layer, total_layers and left_time_s, so one card can show everything /api/snapmaker/devices reports; and what a control needs: can_pause, can_resume, can_stop, print_status, stage, print_error {code, message, job_id, actions[]} (null when there is none; each action is {id, verb, label, needs_job_id, remote_safe} - the same buttons the desktop error dialog draws for that code) and the hms summary; a print host or connected Snapmaker that answers as a Moonraker printer adds bed_temp, bed_target and nozzles too (absent when it does not); and what the phone's native printer screen draws: controls {heaters[] {id bed|chamber|nozzle{N}, label, temp, target, min, max, settable, active}, speed {kind level|factor, value, min, max, settable, levels[]}, light {on} (absent without one), fans[] {id, label, percent}} on a Bambu printer, a LAN Snapmaker and a Moonraker print host, and ams[] {id, nozzle, side L|R|'', humidity_level, humidity_pct, temp, trays[] {id, exists, type, sub_type, color, remain, can_load, can_unload, filament_why}} plus ext_spools[] {ams_id 254|255, side, exists, type, color, can_load, can_unload} on a Bambu printer; controls.filament {load, unload, assumed} where load / unload is offered, and can_load / can_unload on each U1 toolhead; an Elegoo Centauri Carbon (a ph: device on elegoolink, listed whatever preset is selected) fills the same fields from the hub's own SDCP connection (print_status printing|paused|complete|cancelled|error|standby, offline while it does not answer), with the chamber in controls.heaters and chamber_temp, its light and part / aux / chamber fans settable, temperatures and speed read-only, the CANVAS as ams[] {id, type canvas, name, trays[] {..., active}}, camera_hint {available, max_streams, rkind elegoo, route /elegoo?id= (the Stream tab tile, #599), ip} and sdcp {live, age_s, firmware, machine_status, print_status, phase, canvas_attached}; the printer's connection is on demand: a request (this route unless ?watching=0, a control, a CANVAS read, an upload) opens it for 60 s, nobody asking means a check-in every 5 min, and a print is held to its end while ?notify=1 (the hub: somebody is subscribed); between connections the row shows the last status with sdcp.live false and no buttons"} },
            { {"method", "POST"}, {"path", "/api/printers/{id}/control"},  {"description", "form action=pause|resume|stop[&confirm=1][&dry_run=1]: pause, resume or stop the print on that printer, exactly as the desktop's own buttons do (stop = cancel the print and needs confirm=1; pause and resume do not). Returns a job id; the job's result says what the printer then reported. 409 when the printer's own state does not allow it (see can_pause / can_resume / can_stop). {id} is any id /api/printers lists, sm:{id} for a Snapmaker over the LAN included. The same route answers a Bambu printer error with the buttons its own dialog would draw: action=resume_error|stop_error|ignore_error|idle_ignore_error|ack_close&err={code} (stop_error needs confirm=1). Which of them a given error offers is print_error.actions on GET /api/printers, where each entry is {id, verb, label, needs_job_id, remote_safe}; a verb the error does not offer, one whose code is no longer the one the printer reports, or one that needs a job_id the printer has not got, is 409, and a verb this phase keeps desktop-only (the AMS controls, drying, nozzle recheck, buzzer, purification) is 403. The same route also changes the settings the desktop Device tab changes, as that printer's `controls` on GET /api/printers lists them: action=set_temp&heater=bed|chamber|nozzle{N}&target={C} (0 = off; confirm=1 is required above 50 C while the printer is not printing; 400 above the heater's max, 409 for a read-only heater), action=set_speed&value={level 1..4 on a Bambu, only while printing | speed factor % on a Klipper printer}, action=set_light&on=1|0, action=set_fan&fan={id}&percent=0..100 - a Bambu printer through the same MachineObject calls the Device tab makes, a Moonraker printer as one /printer/gcode/script. And filament: action=load_filament|unload_filament&ams={AMS id, 128+ AMS HT, 254/255 external spool}&slot={0..3} on a Bambu printer (command_ams_change_filament, as the Device tab's Load / Unload), slot={toolhead 0..3} on a Snapmaker U1 whose G-code help lists the macros (controls.filament.assumed: INNER_FILAMENT_UNLOAD / SM_PRINT_AUTO_FEED, unverified); 409 while printing or paused, or when that slot's can_load / can_unload is false. And skipping objects (skip objects v1: Moonraker printers sm:{id}, host, connect - a ph:{id} device is read-only, 501 unsupported - and Bambu printers, for prints EdgeSlicer sent): action=skip_objects&ids={id},{id}..&confirm=1[&dry_run=1], ids as GET /api/printers/{id}/objects lists them (compared case-insensitively, sent in the printer's own spelling). A Moonraker printer's ids are checked against a fresh read of its exclude_object status and sent as one /printer/gcode/script of EXCLUDE_OBJECT NAME={id} lines; a Bambu printer's (identify_ids as decimal strings) against the job EdgeSlicer sent and the printer's s_obj, and sent as the skip_objects MQTT command Bambu Studio's Part Skip sends; returns a job id like pause. Refusals are {error, code, message}: bad_ids 400 (none, or one that is not a printer id), confirm 400 (no confirm=1: a skip cannot be undone), not_printing 409, labels_off 409, not_from_edgeslicer 409 (Bambu: the running print is not one EdgeSlicer sent), unknown_object 409, already_skipped 409, would_skip_all 400 (every object left: use stop), busy 409, offline 409, unsupported 501 (no exclude_object, not a Klipper printer, a read-only ph:{id} device, a Bambu firmware without Part Skip, or a Bambu plate of more than 64 objects), no_printer 404, printer_error 502"} },
            { {"method", "GET"},  {"path", "/api/printers/{id}/objects"}, {"description", "skip objects v1: the running print's objects, read fresh from a Moonraker printer's exclude_object status (source moonraker), or for a Bambu printer from the skip index EdgeSlicer keeps of every .gcode.3mf it sends (else the G-code archive) and the printer's push (source bambu: ids are identify_ids as decimal strings, names the file's with later copies \"Name (2)\"..., outlines the convex hull of each object's extrusions in the plate's G-code, bed the job's printer preset, current always false): {printer {id, name, kind}, source, printing (printing or paused), bed {min [x, y], max [x, y]} (toolhead axis limits; the printer preset's bed for host / connect when it reports none; else null), can_skip, reason / message (when can_skip is false), objects [{id (the printer's own name), name (derived from <object>_ID_<n>_COPY_<m>: title-cased, later copies \"Name (2)\"..; the id when it does not parse), center [x, y] or null, polygon [[x, y]..] (may be empty), skipped, current}]}. Failures are {error, code, message}: no_printer 404, offline 409, labels_off 409 (printing, no objects: sliced without labels), not_from_edgeslicer 409 (Bambu: the running print is not one EdgeSlicer sent), unsupported 501 (no exclude_object module, not a Klipper printer, a read-only ph:{id} device, a Bambu firmware without Part Skip, a Bambu plate of more than 64 objects), printer_error 502. GET /api/printers rows carry skip_objects {available true, total, skipped} or {available false, reason not_printing|labels_off|unsupported|not_from_edgeslicer|offline, message}"} },
            { {"method", "GET"},  {"path", "/api/printers/{id}/timelapses"}, {"description", "the timelapse videos on that printer, newest first: {printer {id, name, kind}, source bambu_storage|moonraker, files [{name, size, time (unix s, 0 = unknown), duration_s (null = unknown), mime, has_thumbnail}], note?, stale}. A Snapmaker over the LAN (sm:{id}) or a Moonraker print host (host, ph:{id}, connect) is read through Moonraker's `timelapse` file root; a Bambu printer through the storage tunnel the Device tab uses, over the LAN (it needs the printer's IP and access code on this PC, an SD card, and the network plug-in's storage component). stale = the printer's storage was busy (a video being copied) and this is the last list. Failures are {error, code}: no_printer 404, offline 409, no_storage 409, no_lan 409, busy 409, unsupported 501, no_tunnel 501, printer_error 502/504"} },
            { {"method", "GET"},  {"path", "/api/printers/{id}/timelapses/thumbnail?name={file}"}, {"description", "one video's preview picture (image/jpeg or image/png); 404 no_thumbnail when it has none"} },
            { {"method", "GET"},  {"path", "/api/printers/{id}/timelapses/video?name={file}[&download=1]"}, {"description", "the video itself. A single-range Range header is honoured (206 + Content-Range; 416 when it is not in the file), Accept-Ranges: bytes is always sent, Content-Type follows the extension, download=1 adds Content-Disposition: attachment. A Moonraker printer's file is proxied with the Range passed on; a Bambu printer's is copied to this PC's temp folder on the first request (that request is answered from the part that has arrived, so playback starts at once) and every later request for it is answered from that copy. Errors before the first byte are JSON as for the list"} },
            { {"method", "POST"}, {"path", "/api/slice?plate={index}|all"}, {"description", "start slicing one plate (selects it) or all; returns a job id; 409 while slicing"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/send"},    {"description", "form printer={id}&mode=upload|print[&confirm=1][&force=1][&dry_run=1][&bed_leveling=0|1&flow_cali=0|1&timelapse=0|1&vibration_cali=0|1&use_ams=0|1][&name=][&mapping=0:1,1:2]: send the sliced plate to a printer exactly like the desktop's Send / Print dialogs (upload = to the printer's storage, print = start it; print needs confirm=1). A Snapmaker over the LAN (printer sm:{id}) takes `mapping` = which toolhead prints each of the file's filaments, defaulting to the colour match its own app makes among the toolheads whose nozzle fits; a toolhead with another nozzle than the filament was sliced for is refused (409, also with force=1); an Elegoo CANVAS takes `mapping` = filament:tray position (or as_sliced); a Bambu print takes `ams_mapping` = the AMS slot per filament (<filament>:<ams_id>-<slot_id>, what /send/preview proposes; empty = the automatic mapping) and is then refused (409) when a picked tray cannot print that filament; a Bambu plate sliced for another nozzle size than the mounted one needs force=1 (409 says so), and a print the nozzle rack has no nozzle for is refused (409, also with force=1); returns a job id; 409 unless the plate is sliced and no other send is running"} },
            { {"method", "POST"}, {"path", "/api/plates/{index}/send/preview"}, {"description", "form printer={id}[&mode=print|upload][&live=1][&ams_mapping=][&mapping=][&use_ams=&bed_leveling=&flow_cali=&timelapse=&nozzle_offset_cali=][&force=1]: the send's mapping sheet, nothing sent: {plate, mode, printer {id, name, kind, ...}, mapping_kind ams|toolheads|canvas|none, editable, filaments [{index, type, color, grams, target (a targets id or null), auto, problems []}], targets [{id (the label, A1 / T1 / 1A), label, type|null, color|null, ready, side, wire (the target in the mapping's wire form: <ams>-<slot>, or the toolhead / tray position)}] (a U1's filaments and targets add nozzle, the diameter in mm, when known), mapping (the wire form to send back: ams_mapping for ams, mapping for toolheads / canvas), policy (the slot send policy for a CANVAS or a QIDI Box; a QIDI Box is mapping_kind none, editable false: the send always maps it material-first), problems [{filament, code, text}], options, unload_at_end {supported, value} | null, warnings [], can_send}. Every sheet has source live|cached|none, needs_live and ams_age_s (seconds since the printer's last push, null unknown). A Bambu printer adds the reprint sheet's fields (job, trays, colour / tray / side per filament; nozzle_mapping with live=1). Without live=1 a Bambu printer is never selected or connected: the sheet comes from what the PC already holds for it (source cached, when it is online, connected and pushed within 120 s), or is source none with needs_live true, editable false, no targets, can_send false and a plate-level problem printer_unknown|printer_offline|printer_not_connected|printer_state_stale; live=1 selects (connects) it on the PC as a send does. The plate's file is exported either way; a CANVAS or QIDI Box printer is read (never written). 4xx with the reason when the printer cannot take the plate at all"} },
            { {"method", "GET"},  {"path", "/api/events?since={id}"},      {"description", "what this instance's printer watcher has seen, newest last: {events, last_id, watcher}. Each event is {local_id, time, instance, printer {id, name, kind}, kind started|finished|failed|cancelled|paused|resumed|runout|error, severity info|warning|error, title, text, code?, job?}. The hub keeps the merged history of every instance at /events on the phone link. `watcher` says what the live poll has seen: {poll_ms, last_poll, last_poll_ms, printers[{id, kind, online, watched, state, seen_at?}]}, where seen_at is the poll that seeded that printer - until it has one, and until last_poll has moved past it, a change on that printer seeds the watcher instead of making an event"} },
            { {"method", "GET"},  {"path", "/api/jobs"},                   {"description", "recent jobs"} },
            { {"method", "GET"},  {"path", "/api/jobs/{id}"},              {"description", "job state: kind slice|send, running | done | error | cancelled, percent, text; send jobs add printer, mode and result (what was sent, or the composed parameters of a dry run)"} },
            { {"method", "POST"}, {"path", "/api/jobs/{id}/cancel"},       {"description", "cancel a running slice job the way the desktop's slicing Cancel does (slicing all stops too): {ok, job, state cancelled}; 404 for an unknown job, 409 for a job that is not a running slice (or, rarely, while slice-all moves to its next plate: try again)"} },
            { {"method", "GET"},  {"path", "/api/snapmaker/devices"},      {"description", "the Snapmaker printers on the LAN (from this PC's paired devices, an mDNS pass, the Stream tab's cameras and what was added by hand) with live state, temperatures and what each toolhead holds; plus `connect`, the optional MQTT connection the PC's Device tab makes"} },
            { {"method", "POST"}, {"path", "/api/snapmaker/add?ip={address}"}, {"description", "remember a printer at that address (it has to answer as a Snapmaker first)"} },
            { {"method", "POST"}, {"path", "/api/snapmaker/remove?id={device}"}, {"description", "forget a printer from the list"} },
            { {"method", "POST"}, {"path", "/api/snapmaker/connect?id={device}"}, {"description", "optional: connect that paired Snapmaker over MQTT the way picking it on the PC's Device page does; sending does not need it"} },
            { {"method", "POST"}, {"path", "/api/snapmaker/disconnect"},     {"description", "disconnect the MQTT-connected Snapmaker"} },
            { {"method", "GET"},  {"path", "/api/presets"},                {"description", "printer / process choices as the sidebar shows them, the nozzle choices of the printer model, filament choices and the current filament slots with colours and filament type"} },
            { {"method", "POST"}, {"path", "/api/presets/select?type=printer|nozzle|process|filament&name={value}[&index={slot}]"}, {"description", "select a preset the way the sidebar does (nozzle = the same printer with another nozzle variant); 409 when that preset has unsaved changes on the PC"} },
            { {"method", "POST"}, {"path", "/api/presets/filament_color?index={slot}&color=%23RRGGBB"}, {"description", "set a filament slot colour"} },
            { {"method", "POST"}, {"path", "/api/presets/filament_add"},   {"description", "add a filament slot"} },
            { {"method", "GET"},  {"path", "/api/settings/process"},       {"description", "the Process tab: pages > groups > lines > options with definition, current and saved values, dirty flags, app mode"} },
            { {"method", "POST"}, {"path", "/api/settings/process"},       {"description", "form body key=value[&key=value…] (serialized option values); applies like typing into the tab, returns preset/dirty state"} },
            { {"method", "POST"}, {"path", "/api/settings/process/revert"}, {"description", "reset all settings to the last saved preset"} },
            { {"method", "POST"}, {"path", "/api/settings/process/save"},  {"description", "save modifications under the same name (system presets save to '<name> - Custom')"} },
            // PR F (slice_filament_settings): the Filament tab, one slot at a time
            { {"method", "GET"},  {"path", "/api/settings/filament?index={slot}"}, {"description", "the Filament tab for that slot's preset, in the Process tab's shape, plus index, shared_by (every slot using the same preset: one edited copy changes them all) and, when the printer has bed types, bed_type (the current plate's) and bed_temp_keys [first layer, other layers]; 409 while another preset has unsaved changes there"} },
            { {"method", "POST"}, {"path", "/api/settings/filament?index={slot}"}, {"description", "form body key=value[&key=value…] of that preset's own settings; applies like typing into the Filament tab, returns the state"} },
            { {"method", "POST"}, {"path", "/api/settings/filament/revert?index={slot}"}, {"description", "reset that slot's preset to its last saved values"} },
            { {"method", "POST"}, {"path", "/api/settings/filament/save?index={slot}[&name={new}]"}, {"description", "save under the same name (a system preset to '<name> - Custom'; the slots using it follow), or with name as a new preset for this slot only; 409 when that name is taken"} },
            { {"method", "POST"}, {"path", "/api/presets/filament_remove?index={slot}[&replace={slot}][&confirm=1]"}, {"description", "remove a filament slot like its Delete; objects using it take replace's filament (else the first); 409 for the last slot, or without confirm=1 when mixed filaments are made from it; answers {filaments}"} },
            // paint_v1 (H1): tablet paint sessions, read side (formats in RemotePaintV1.hpp)
            { {"method", "GET"},  {"path", "/api/paint/objects"},          {"description", "the objects a tablet can paint: {max_triangles, objects [{key (o{ObjectID}: stable while the project is open, unlike obj), obj, name, plate (-1 on none), extruder, triangles (its model parts), painted, airbrushed, size_estimate (mesh bytes), paintable, reason?, volumes [{index, name, type model_part|negative_volume|modifier|support_blocker|support_enforcer|seam_modifier, triangles, painted, airbrushed, image_fill, extruder}]}]}"} },
            { {"method", "POST"}, {"path", "/api/paint/sessions"},         {"description", "form obj={key}: open a read session on that object (404 unknown key; 409 no model parts, or more than max_triangles); answers what GET /api/paint/sessions/{id} answers. The instance keeps 16 sessions, dropping the oldest"} },
            { {"method", "GET"},  {"path", "/api/paint/sessions/{id}"},    {"description", "{session, revision (changes with any volume's mesh or paint, the volume set or the palette), object {key, obj, name, plate, extruder}, volumes [model parts: {index, name, triangles, vertices, mesh_hash, mesh_bytes, painted, airbrushed, image_fill, extruder, matrix (volume in object space, 16 numbers column-major)}], instances [matrix (world)], palette [{id (1-based filament), color, type, preset}], paint_depth {definitions [{key, type, label, tooltip, unit?, min?, max?, enum_values?, enum_labels?}], values {key: value}} (the object's own, else the print preset's), caps {triangles, leaves}, formats {mesh psmesh1, paint pspaint1}}; 404 for an unknown session or an object no longer in the project"} },
            { {"method", "GET"},  {"path", "/api/paint/sessions/{id}/mesh?volume={index}[&rev=]"}, {"description", "that model part's mesh, application/x-edgeslicer-psmesh: \"PSM1\", uint32 vertex count, uint32 triangle count, float32 x,y,z per vertex (volume mesh space, mm), uint32 a,b,c per triangle, little-endian; mesh_hash = SHA-256 of everything after the 12-byte header. X-Mesh-Hash and X-Paint-Revision headers; 409 {error, revision} when rev= is not the current revision"} },
            { {"method", "GET"},  {"path", "/api/paint/sessions/{id}/paint?volume={index}[&rev=]"}, {"description", "the PC's painting of that model part, application/x-edgeslicer-pspaint: \"PSP1\", uint32 state count, then per state uint32 state (1-based filament), uint32 count n, n x 9 float32 (three corners, mesh space), n x uint32 original triangle; unpainted is not listed. 409 as for /mesh"} },
            { {"method", "POST"}, {"path", "/api/paint/sessions/{id}/apply"}, {"description", "H2 (the hub's own call for POST /r/<token>/i/<pid>/paint/{id}/apply, which spools the tablet's body - not proxied): form path={that file}. The body is application/x-edgeslicer-psapply: \"PSA1\", the 16-hex revision it painted on, uint32 volume count; per volume uint32 index, uint32 triangle count, 64-hex mesh hash, uint32 tree count, then per tree (ascending) uint32 triangle, uint32 n, n bytes of paint wire tree (EdgeSlicerApp docs/paint_wire_v0.md). The touched triangles take the trees, every other triangle keeps the PC's paint (per-triangle merge); one undo step \"Paint from tablet\". A part's Airbrush spray is kept: the tablet's paint counts as touch-ups that the PC's next spray keeps (/pair lists paint_v1_keeps_airbrush; older PCs dropped the spray). Answers {ok, revision, undo_label, triangles, volumes [{index, airbrush_kept, airbrush_dropped}]}, airbrush_kept true for a part that has a spray and airbrush_dropped always false; 400 a bad body (tree, triangle, volume, a filament the project lacks); 404 unknown session or object; 409 slicing or busy, the colour painting tool open on that object, a changed mesh, or {error, revision, conflicts [{volume, triangles}]} when the PC painted some of the same triangles since that revision"} },
            { {"method", "GET"},  {"path", "/api/paint/sessions/{id}/spray?volume={index}[&rev=]"}, {"description", "paint_v1_spray (Airbrush P1): that model part's Airbrush field on the tablet's grid, application/x-edgeslicer-psspray: \"PSF1\", 16-hex field revision (all 0 = no field), float32 cell size (0.15 mm), 3 x float64 origin (mesh space), uint32 slot count, 8 x uint32 slot filament ids, float32 grain mm, uint32 seed, float32 nozzle mm (0 = Auto), uint32 mix steps (0 = off), uint32 cell count, then per cell int32 i, j, k, uint8 surface class (0 +X, 1 -X, 2 +Y, 3 -Y, 4 +Z, 5 -Z), 8 x uint8 weights by slot; sorted by (i, j, k, class), little-endian. A part without a spray answers an empty field with the settings a new PC spray starts with. X-Paint-Revision, X-Mesh-Hash and X-Spray-Revision headers; 409 as for /mesh"} },
            { {"method", "POST"}, {"path", "/api/paint/sessions/{id}/spray"}, {"description", "paint_v1_spray (the hub's own call for POST /r/<token>/i/<pid>/paint/{id}/spray, which spools the tablet's body - not proxied): form path={that file}. The body is \"PSS1\", the 16-hex session revision, uint32 L and L bytes of an optional PSA1 apply body (applied first: the tablet's brush edits become touch-ups), uint32 volume count; per volume uint32 index, uint32 triangle count, 64-hex mesh hash, 16-hex field revision it read, float32 cell size, 3 x float64 origin, float32 grain, uint32 seed, uint32 slot count, 8 x uint32 slot filament ids, uint32 cell count, cells as in GET .../spray with absolute weights (by this volume's slots). The cells are merged into the part's field by cell centre (a field is created on a part without one) and baked with the PC's own bake off the UI thread; one undo step \"Spray from tablet\". Answers {ok, revision, undo_label, triangles, volumes [{index, field_revision, cells, slots, grain_mm, seed, touchups, bake {...}}], cost {swaps, layers, multi_tool_layers, purge_mm3, purge_g, swap_seconds, swap_time_assumed, warn_purge, warn_time, ms} | null}; 400 {error, code?} a bad body, a filament the project lacks, or a 9th filament on a part (code too_many_filaments); 404 unknown session or object; 409 {error, code, revision}: spray_changed (the part's field changed since it was read: field_revision), mesh_changed, gizmo_open, busy, paint_conflict / paint_changed (the PSA1, as apply), spray_needs_pc (an old spray the PC must reset first)"} },
            { {"method", "GET"},  {"path", "/api/archive[?printer={id}]"}, {"description", "the G-code archive (Preferences > Ultra > Store G-Code Files): every file this PC has sent to a printer while it was on, newest first, as {enabled, max, records}. Each record is {id, time, file, sent_name, size, sha256, printer {id, kind bambu|snapmaker|printhost|connect, name, model}, plate, plate_name, project_title, filaments [{index, type, colour, grams}], estimated_time_s, estimated_weight_g, source desktop|phone, mode upload|print, has_thumbnail, exists (its file is still on disk), mapping (the toolhead mapping a Snapmaker send used, in the wire form /send takes) and spoolman_deduct (a Spoolman deduction was asked for)} - names and sizes only, never a path on the PC. `printer` filters by the printer id a send used"} },
            { {"method", "GET"},  {"path", "/api/archive/{id}"},        {"description", "one record, the same fields a row of /api/archive carries plus `exists` (its file is still on disk)"} },
            { {"method", "GET"},  {"path", "/api/archive/{id}/thumbnail.png"}, {"description", "the plate preview stored with that record"} },
            { {"method", "POST"}, {"path", "/api/archive/{id}/send"},     {"description", "form [printer={id}][&mode=upload|print]&confirm=1[&force=1][&dry_run=1][&name=][&mapping=0:1,1:2][&ams_mapping=0:0-2,1:128-0][&use_ams=&bed_leveling=&flow_cali=&timelapse=&nozzle_offset_cali=]: send that archived file to a printer again - the stored bytes are the payload, so nothing is re-sliced and no project has to be open. `printer` and every option not given fall back to the record; confirm=1 is always required. Returns the same job id and progress shape as /api/plates/{index}/send (kind send, followed through /api/jobs/{id}). 404 for an unknown record, 409 when its file is gone or the target printer is of another kind (a .gcode.3mf cannot go to a Moonraker host); reprinting over the PC's Snapmaker connection (\"connect\") is not supported. `printer` may name another printer of the same kind and model as the record's (a sliced file fits any printer of its model); a record with no known model may only go back to its own printer, and a file is started in place only on the very printer it was sent to. A Bambu printer gets the job read back from the .gcode.3mf and sent the way the desktop's send dialog sends a plate: `ams_mapping` is the AMS slot per filament (<filament>:<ams_id>-<slot_id>, what /preview proposes; empty = the automatic mapping), the options default to the dialog's remembered choices, and the send is refused with the reason when the printer is offline, busy, of another model or nozzle diameter, has no usable storage, or a filament has no slot of its type on the side it was sliced for. Every reprint is added to the record's `reprints` history"} },
            { {"method", "POST"}, {"path", "/api/archive/{id}/preview"},  {"description", "form [printer={id}][&mode=print|upload][&ams_mapping=][&use_ams=&bed_leveling=&flow_cali=&timelapse=&nozzle_offset_cali=][&force=1]: a Bambu reprint's mapping sheet, nothing sent. Selects the printer on the PC (connecting it) and answers within ~25 s with {record, mode, file, printer {id, name, model, model_name, dual, has_ams, lan_mode, nozzle_rack}, job {plate, model, model_name, dual, nozzle_diameters, bed_type, estimated_time_s, estimated_weight_g}, filaments [{index, type, colour, grams, side L|R|\"\", tray \"<ams>-<slot>\"|null, auto, problems []}], trays [{id \"<ams>-<slot>\", ams_id, slot_id, name A1|HT-A, side, exists, ready, type, match_type, colour}], mapping (the ams_mapping to send back), problems [{filament, code unmapped|type|side, text}], options {bed_leveling|flow_cali|timelapse|use_ams|nozzle_offset_cali: {value, shown}}, warnings [], nozzle_mapping {applies, state accepted|refused|no_answer, reason?} (H2C, advisory), can_send}. 409 with the reason when the printer cannot take the job at all (offline, busy, another model or nozzle, no storage, no LAN access)"} },
            { {"method", "POST"}, {"path", "/api/worklist/dispatch"},     {"description", "form ticket=<32 hex>: the hub hands this window a Work List Start it decided (loopback only, never proxied to the phone). Answers 200 {job} at once; the window then redeems the ticket at the hub (single use), sends the queued job's own file with RemoteSend (always a print, never forced) under the send single-flight lock, and reports sent / failed / lost / dry_run back to the hub. 409 in a copy that does not own the hub, while another send runs, or with EDGE_WORKLIST_NO_DISPATCH=1"} },
            { {"method", "POST"}, {"path", "/api/archive/{id}/delete"},   {"description", "delete one stored file with its details and preview"} },
            { {"method", "DELETE"}, {"path", "/api/archive/{id}"},        {"description", "delete one stored file with its details and preview (the same as POST /api/archive/{id}/delete)"} }
        });
        r.body = j.dump();
        return r;
    }
    if (path == "/info" && method == "GET")
        return api_info();
    if (path == "/window" && (method == "GET" || method == "POST")) {
        std::string show = query_param(query, "show");
        if (show.empty()) show = query_param(body, "show");
        return api_window(method == "GET" ? std::string() : show);
    }
    if (path == "/attention/clear" && method == "POST")
        return api_attention_clear();
    if (path.compare(0, 7, "/debug/") == 0 && method == "POST")
        return api_debug(path.substr(7), query, body);
    if (path == "/events" && method == "GET")
        return api_events(num(query_param(query, "since"), 0));
    if (path == "/quit" && method == "POST") {
        std::string d = query_param(query, "discard");
        if (d.empty()) d = query_param(body, "discard");
        return api_quit(d == "1" || d == "true");
    }
    if (path == "/project/open" && method == "POST") {
        auto get = [&](const char* k) { std::string v = query_param(body, k); return v.empty() ? query_param(query, k) : v; };
        return api_project_open(get("path"), get("mode"));
    }
    if (path == "/settings/process" && method == "GET")
        return api_process_settings();
    if (path == "/settings/process" && method == "POST")
        return api_process_set(body.empty() ? query : body);
    if (path == "/settings/process/revert" && method == "POST")
        return api_process_revert();
    if (path == "/settings/process/save" && method == "POST")
        return api_process_save();
    if (path == "/presets" && method == "GET")
        return api_presets();
    if (path == "/presets/select" && method == "POST") {
        auto get = [&](const char* k) { std::string v = query_param(query, k); return v.empty() ? query_param(body, k) : v; };
        return api_select_preset(get("type"), get("name"), num(get("index"), -1));
    }
    if (path == "/presets/filament_color" && method == "POST") {
        auto get = [&](const char* k) { std::string v = query_param(query, k); return v.empty() ? query_param(body, k) : v; };
        return api_filament_color(num(get("index"), -1), get("color"));
    }
    if (path == "/presets/filament_add" && method == "POST")
        return api_filament_add();
    // PR F: filament settings, per slot (index= in the query; the settings in the form body).
    if (path == "/settings/filament" || path == "/settings/filament/revert" || path == "/settings/filament/save" ||
        path == "/presets/filament_remove") {
        auto get = [&](const char* k) { std::string v = query_param(query, k); return v.empty() ? query_param(body, k) : v; };
        const int slot = num(get("index"), -1);
        if (path == "/settings/filament" && method == "GET") return api_filament_settings(slot);
        if (path == "/settings/filament" && method == "POST") return api_filament_set(slot, body);
        if (path == "/settings/filament/revert" && method == "POST") return api_filament_revert(slot);
        if (path == "/settings/filament/save" && method == "POST") return api_filament_save(slot, get("name"));
        if (path == "/presets/filament_remove" && method == "POST") {
            const std::string replace = get("replace");
            return api_filament_remove(slot, replace.empty() ? -1 : num(replace, -2), get("confirm") == "1");
        }
    }
    if (path == "/plates" && method == "GET")
        return api_plates();
    if (path == "/plates/loose" && method == "GET")
        return api_plates_loose();
    if (path.compare(0, 8, "/plates/") == 0 && method == "GET") {
        const std::string rest = path.substr(8);
        const size_t      slash = rest.find('/');
        // slice_v1: the plate images carry an ETag (a 304 is answered in serve()), and ?v=<result_id>
        // lets the app keep one rendering for a day.
        auto cached = [&query](ApiResponse a) {
            if (a.status == 200) a.headers += SliceV1::image_cache_headers(query_param(query, "v"), SliceV1::etag_of(a.body));
            return a;
        };
        if (slash != std::string::npos && rest.substr(slash) == "/result")
            return api_plate_result(num(rest.substr(0, slash), -1));
        if (slash != std::string::npos && rest.substr(slash) == "/thumbnail.png")
            return cached(api_plate_thumbnail(num(rest.substr(0, slash), -1)));
        if (slash != std::string::npos && rest.substr(slash) == "/layout")
            return api_plate_layout(num(rest.substr(0, slash), -1));
        if (slash != std::string::npos && rest.substr(slash) == "/preview")
            return api_plate_preview(num(rest.substr(0, slash), -1));
        if (slash != std::string::npos && rest.substr(slash) == "/preview.png") {
            SliceV1::PreviewLook look; // PR E
            look.color_by      = query_param(query, "color_by");
            look.from          = num(query_param(query, "from"), 0);
            look.options_given = query_has_param(query, "options");
            look.options       = SliceV1::split_ids(query_param(query, "options"));
            look.hide          = SliceV1::split_ids(query_param(query, "hide"));
            return cached(api_plate_preview_png(num(rest.substr(0, slash), -1), query_param(query, "view"), num(query_param(query, "layer"), -1),
                                         num(query_param(query, "w"), 800), num(query_param(query, "h"), 800),
                                         numd(query_param(query, "zoom"), 1.0), numd(query_param(query, "cx"), 0.5), numd(query_param(query, "cy"), 0.5),
                                         look));
        }
        if (slash != std::string::npos && rest.substr(slash) == "/preview/status")
            return api_plate_preview_status(num(rest.substr(0, slash), -1));
        if (slash != std::string::npos && rest.substr(slash) == "/preview/legend")
            return api_plate_preview_legend(num(rest.substr(0, slash), -1), query_param(query, "color_by"), query_param(query, "hide"));
        if (slash != std::string::npos && rest.substr(slash) == "/preview/layers")
            return api_plate_preview_layers(num(rest.substr(0, slash), -1));
    }
    // PR G: add a plate (a name, matched before the indexed routes below).
    if (path == "/plates/add" && method == "POST")
        return api_plate_add();
    if (path.compare(0, 8, "/plates/") == 0 && method == "POST") {
        const std::string rest  = path.substr(8);
        const size_t      slash = rest.find('/');
        auto form = [&](const char* name) { std::string v = query_param(body, name); return v.empty() ? query_param(query, name) : v; };
        if (slash != std::string::npos && rest.substr(slash) == "/delete") // PR G
            return api_plate_delete(num(rest.substr(0, slash), -1), form("objects"), form("confirm") == "1");
        if (slash != std::string::npos && rest.substr(slash) == "/rename")
            return api_plate_rename(num(rest.substr(0, slash), -1), form("name"));
        if (slash != std::string::npos && rest.substr(slash) == "/worklist") // Work List PR 4
            return api_plate_worklist(num(rest.substr(0, slash), -1), body.empty() ? query : body);
        if (slash != std::string::npos && rest.substr(slash) == "/bed_type")
            return api_plate_bed_type(num(rest.substr(0, slash), -1), form("bed_type"));
        if (slash != std::string::npos && rest.substr(slash) == "/send")
            return api_send(num(rest.substr(0, slash), -1), body.empty() ? query : body);
        if (slash != std::string::npos && rest.substr(slash) == "/send/preview")
            return api_send_preview(num(rest.substr(0, slash), -1), body.empty() ? query : body);
        if (slash != std::string::npos && rest.substr(slash) == "/prime_tower") // slice_prime_tower
            return api_plate_prime_tower(num(rest.substr(0, slash), -1), body.empty() ? query : body);
        if (slash != std::string::npos && (rest.substr(slash) == "/arrange" || rest.substr(slash) == "/orient")) {
            auto param = [&](const char* name) { std::string v = query_param(query, name); return v.empty() ? query_param(body, name) : v; };
            // all=1 re-arranged every plate, moving objects people had placed; it is gone rather
            // than quietly meaning something else, so a client built for it learns at once.
            if (!param("all").empty()) { ApiResponse r; r.status = 400; r.body = json_error("all=1 is no longer offered: use loose=1 (place loose objects)"); return r; }
            return api_plate_arrange(num(rest.substr(0, slash), -1), param("loose") == "1", rest.substr(slash) == "/orient");
        }
    }
    if (path == "/objects/transform" && method == "POST")
        return api_object_transform(body.empty() ? query : body);
    if (path == "/objects/printable" && method == "POST")
        return api_object_printable(body.empty() ? query : body);
    if (path == "/objects/delete" && method == "POST") // PR G
        return api_object_delete(body.empty() ? query : body);
    if (path == "/objects/duplicate" && method == "POST")
        return api_object_duplicate(body.empty() ? query : body);
    if (path == "/project/save" && method == "POST")
        return api_project_save();
    if (path == "/undo" && method == "POST") {
        std::string expect = query_param(query, "expect");
        if (expect.empty()) expect = query_param(body, "expect");
        return api_undo(expect);
    }
    if (path == "/printers" && method == "GET") {
        // The hub's own poll says whether anybody is subscribed to notifications (notify=1|0), which
        // decides whether an Elegoo printer's print is watched to its end (ElegooSdcpMonitor).
        const std::string notify = query_param(query, "notify");
        if (!notify.empty()) {
            SdcpMonitor::note_subscribers(notify == "1");
            ElegooCc2Monitor::note_subscribers(notify == "1");
        }
        return api_printers(num(query_param(query, "plate"), -1), query_param(query, "watching") != "0", query_param(query, "account"));
    }
    // The timelapse list and pictures (the video itself is streamed by serve(), see there). The id
    // is a printer id like /control's, percent-decoded; the name is checked by RemoteTimelapse.
    if (method == "GET") {
        std::string printer, what;
        if (Timelapse::match_route(path, printer, what) && what != "video") {
            const RemoteTimelapse::Answer a = what == "list" ? RemoteTimelapse::list(percent_decode(printer)) :
                                                               RemoteTimelapse::thumbnail(percent_decode(printer), query_param(query, "name"));
            r.status  = a.status;
            r.type    = a.type;
            r.body    = a.body;
            r.headers = a.headers;
            return r;
        }
        // Skip objects v1: the running print's objects, read fresh from the printer (request thread).
        if (SkipObjects::match_route(path, printer)) {
            const RemoteControl::ObjectsAnswer a = RemoteControl::objects(percent_decode(printer));
            r.status = a.status;
            r.body   = a.body;
            return r;
        }
    }
    if (path.compare(0, 10, "/printers/") == 0 && method == "POST") {
        const std::string rest  = path.substr(10);
        const size_t      slash = rest.find('/');
        // The id is a Bambu dev_id or the literal "host" / "connect", never a number: a plain
        // string segment, unlike the plate and job indices above, and the page sends it through
        // encodeURIComponent - so it is decoded here, unlike every other path in this dispatch.
        if (slash != std::string::npos && rest.substr(slash) == "/control")
            return api_printer_control(percent_decode(rest.substr(0, slash)), body.empty() ? query : body);
        // The phone's Forget, through the hub (loopback only: not in instance_api_allowed).
        if (slash != std::string::npos && rest.substr(slash) == "/remove")
            return api_printer_remove(percent_decode(rest.substr(0, slash)));
    }
    if (path == "/snapmaker/devices" && method == "GET")
        return api_snapmaker_devices();
    if (path == "/snapmaker/add" && method == "POST") {
        auto get = [&](const char* k) { std::string v = query_param(query, k); return v.empty() ? query_param(body, k) : v; };
        return api_snapmaker_add(get("ip"), num(get("port"), 80));
    }
    if (path == "/snapmaker/remove" && method == "POST") {
        std::string id = query_param(query, "id");
        if (id.empty()) id = query_param(body, "id");
        return api_snapmaker_remove(id);
    }
    if (path == "/snapmaker/connect" && method == "POST") {
        std::string id = query_param(query, "id");
        if (id.empty()) id = query_param(body, "id");
        return api_snapmaker_connect(id);
    }
    if (path == "/snapmaker/disconnect" && method == "POST")
        return api_snapmaker_disconnect();
    if (path == "/slice" && method == "POST") {
        std::string plate = query_param(query, "plate");
        if (plate.empty()) plate = query_param(body, "plate");
        return api_slice(num(plate, -1), plate == "all");
    }
    if (path == "/jobs" && method == "GET")
        return api_jobs(-1);
    if (path.compare(0, 6, "/jobs/") == 0 && method == "GET")
        return api_jobs(num(path.substr(6), -1));
    if (path.compare(0, 6, "/jobs/") == 0 && method == "POST") {
        const std::string rest  = path.substr(6);
        const size_t      slash = rest.find('/');
        if (slash != std::string::npos && rest.substr(slash) == "/cancel")
            return api_job_cancel(num(rest.substr(0, slash), -1));
    }
    // paint_v1 (H1): tablet paint sessions, read side. The session id was checked by the hub's
    // allow-list (16 lowercase hex); the instance checks it again here.
    if (path == "/paint/objects" && method == "GET")
        return api_paint_objects();
    if (path == "/paint/sessions" && method == "POST")
        return api_paint_session_open(body.empty() ? query : body);
    if (path.compare(0, 16, "/paint/sessions/") == 0 && method == "POST") {
        const std::string rest = path.substr(16);
        const size_t      slash = rest.find('/');
        if (slash != std::string::npos && rest.substr(slash) == "/apply" && PaintV1::is_session_id(rest.substr(0, slash))) {
            const std::string form = body.empty() ? query : body;
            return api_paint_apply(rest.substr(0, slash), query_param(form, "path"));
        }
        if (slash != std::string::npos && rest.substr(slash) == "/spray" && PaintV1::is_session_id(rest.substr(0, slash))) {
            const std::string form = body.empty() ? query : body;
            return api_paint_spray(rest.substr(0, slash), query_param(form, "path"));
        }
    }
    if (path.compare(0, 16, "/paint/sessions/") == 0 && method == "GET") {
        const std::string rest  = path.substr(16);
        const size_t      slash = rest.find('/');
        const std::string id    = slash == std::string::npos ? rest : rest.substr(0, slash);
        const std::string what  = slash == std::string::npos ? std::string() : rest.substr(slash);
        if (PaintV1::is_session_id(id) && (what.empty() || what == "/mesh" || what == "/paint" || what == "/spray"))
            return api_paint_session(id, what, query);
    }
    // The G-code archive. The id is a name this PC made (letters, digits, . - _), so it needs no
    // decoding; GcodeArchive checks it against that alphabet again before touching the folder.
    if (path == "/archive" && method == "GET")
        return api_archive(query_param(query, "printer"));
    if (path.compare(0, 9, "/archive/") == 0) {
        const std::string rest  = path.substr(9);
        const size_t      slash = rest.find('/');
        const std::string what  = slash == std::string::npos ? std::string() : rest.substr(slash);
        if (slash == std::string::npos && method == "GET")
            return api_archive_one(rest);
        if (slash == std::string::npos && method == "DELETE")
            return api_archive_delete(rest);
        if (what == "/thumbnail.png" && method == "GET")
            return api_archive_thumbnail(rest.substr(0, slash));
        // POST, not DELETE, is the route the phone uses: the hub proxies both, but a POST verb is
        // what every other action on this API takes and what a form can send.
        if (what == "/delete" && method == "POST")
            return api_archive_delete(rest.substr(0, slash));
        if (what == "/send" && method == "POST")
            return api_archive_send(rest.substr(0, slash), body.empty() ? query : body);
        if (what == "/preview" && method == "POST")
            return api_archive_preview(rest.substr(0, slash), body.empty() ? query : body);
    }
    // Work List PR 5: the hub hands this window a Start's single-use ticket. Loopback only, and
    // never proxied to the phone (RemoteHub's instance_api_allowed has no /api/worklist route).
    if (path == "/worklist/dispatch" && method == "POST")
        return api_worklist_dispatch(body.empty() ? query : body);
    r.status = 404;
    r.body   = json_error("no such route; see /api");
    return r;
}

// Loopback peers only (the hub); small bodies (form parameters); /api/... routes.
void RemoteAccess::serve(void* socket_ptr)
{
    std::unique_ptr<tcp::socket> owner(static_cast<tcp::socket*>(socket_ptr));
    tcp::socket&                 client = *owner;
    try {
        boost::system::error_code ec;
        const auto peer = client.remote_endpoint(ec).address();
        if (ec || !peer.is_loopback())
            return;
        client.set_option(tcp::no_delay(true));

        // Bounded and deadlined, like the hub's own listener: this API is reachable from a phone
        // through the hub's proxy, so a client that dribbles bytes must not grow the buffer or
        // hold this detached thread. 16 KiB of head is plenty for the hub's replayed requests.
        set_read_timeout(client, 15);
        asio::streambuf req(16 * 1024);
        asio::read_until(client, req, "\r\n\r\n");
        std::string head(asio::buffers_begin(req.data()), asio::buffers_end(req.data()));
        const size_t head_end = head.find("\r\n\r\n") + 4;
        std::string  body     = head.substr(head_end); // any body bytes already read
        head.resize(head_end);

        std::istringstream first(head.substr(0, head.find("\r\n")));
        std::string        method, target, version;
        first >> method >> target >> version;
        size_t      content_length = 0;
        std::string range; // the Range header, for the timelapse video route
        std::string if_none_match; // slice_v1: a cached plate image / result revalidating
        {
            size_t pos = head.find("\r\n") + 2;
            while (pos < head_end - 2) {
                size_t nl = head.find("\r\n", pos);
                std::string line = head.substr(pos, nl - pos);
                std::string key  = line.substr(0, std::min<size_t>(15, line.size()));
                std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return (char) Slic3r::ascii_tolower(c); });
                if (key == "content-length:")
                    content_length = (size_t) std::max(0, std::atoi(line.c_str() + 15));
                else if (key.compare(0, 6, "range:") == 0)
                    range = line.substr(6);
                else if (key.compare(0, 14, "if-none-match:") == 0)
                    if_none_match = line.substr(14);
                pos = nl + 2;
            }
        }
        const size_t q     = target.find('?');
        std::string  path  = q == std::string::npos ? target : target.substr(0, q);
        std::string  query = q == std::string::npos ? "" : target.substr(q + 1);

        if (path.compare(0, 4, "/api") != 0 || (path.size() > 4 && path[4] != '/')) {
            respond(client, "404 Not Found", "application/json", json_error("no such route; see /api"));
            return;
        }
        if (content_length > 64 * 1024) {
            respond(client, "413 Payload Too Large", "application/json", json_error("body too large"));
            return;
        }
        while (body.size() < content_length) {
            char   buf[4096];
            size_t n = client.read_some(asio::buffer(buf, std::min(sizeof(buf), content_length - body.size())));
            body.append(buf, n);
        }
        // A timelapse video is the one answer too large to build in memory: RemoteTimelapse writes
        // it to the socket itself, Range and all, while the bytes arrive from the printer.
        {
            std::string printer, what;
            if (method == "GET" && Timelapse::match_route(path.substr(4), printer, what) && what == "video") {
                if (gui_closing()) {
                    respond(client, "503 Service Unavailable", "application/json", json_error("the slicer is closing"));
                    return;
                }
                RemoteTimelapse::video(client, percent_decode(printer), query_param(query, "name"), range, query_param(query, "download") == "1");
                return;
            }
        }
        ApiResponse ar = handle_api(method, path.substr(4), query, body);
        if (ar.status == 503 && gui_closing()) // it began before the close; its GUI step was dropped
            ar.body = json_error("the slicer is closing");
        // A route that sent an ETag the client already holds: 304 with the same validators, no body.
        if (ar.status == 200 && method == "GET" && !if_none_match.empty()) {
            const size_t at = ar.headers.find("ETag: ");
            if (at != std::string::npos) {
                const size_t      eol  = ar.headers.find("\r\n", at);
                const std::string etag = ar.headers.substr(at + 6, eol == std::string::npos ? std::string::npos : eol - at - 6);
                if (SliceV1::etag_matches(if_none_match, etag)) {
                    std::ostringstream o;
                    o << "HTTP/1.1 304 Not Modified\r\n" << ar.headers << "Connection: close\r\n\r\n";
                    write_all(client, o.str());
                    return;
                }
            }
        }
        const char* status = ar.status == 200 ? "200 OK" : ar.status == 400 ? "400 Bad Request" : ar.status == 404 ? "404 Not Found"
                           : ar.status == 409 ? "409 Conflict" : ar.status == 413 ? "413 Payload Too Large"
                           : ar.status == 501 ? "501 Not Implemented"
                           : ar.status == 502 ? "502 Bad Gateway" : ar.status == 504 ? "504 Gateway Timeout"
                           : ar.status == 503 ? "503 Service Unavailable" : "500 Internal Server Error";
        respond(client, status, ar.type, ar.body, ar.headers);
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(debug) << "RemoteAccess: session ended: " << e.what();
    }
}

} // namespace GUI
} // namespace Slic3r
