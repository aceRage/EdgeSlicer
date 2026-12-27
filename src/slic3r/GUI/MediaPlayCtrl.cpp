#include "MediaPlayCtrl.h"
#include "libslic3r/AgentTestMode.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/CheckBox.hpp"
#include "Widgets/Label.hpp"
#include "GUI_App.hpp"
#include "libslic3r/AppConfig.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "PluginGuard.hpp"
#include "RemoteHub.hpp"
#include "BambuNetInfo.hpp"
#include "BirdsEyeCamera.hpp"
#include "DeviceManager.hpp"
#include "slic3r/Utils/TeardownJoin.hpp"

#include <nlohmann/json.hpp>
#include <wx/webview.h>
#include <wx/weakref.h>
#include <thread>

#include <boost/lexical_cast.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdio.hpp>
#include <boost/nowide/utf8_codecvt.hpp>
#undef pid_t
#include <boost/process.hpp>
#ifdef __WIN32__
#include <boost/process/windows.hpp>
#else
#include <sys/ipc.h>
#include <sys/shm.h>
#endif

#include <wx/clipbrd.h>
#include "wx/evtloop.h"

static std::map<int, std::string> error_messages = {
    {1, L("The device cannot handle more conversations. Please retry later.")},
    {2, L("Player is malfunctioning. Please reinstall the system player.")},
    {100, L("The player is not loaded, please click \"play\" button to retry.")},
    {101, L("The player is not loaded, please click \"play\" button to retry.")},
    {102, L("The player is not loaded, please click \"play\" button to retry.")},
    {103, L("The player is not loaded, please click \"play\" button to retry.")}
};

namespace Slic3r {
namespace GUI {

MediaPlayCtrl::MediaPlayCtrl(wxWindow *parent, wxMediaCtrl2 *media_ctrl, const wxPoint &pos, const wxSize &size)
    : wxPanel(parent, wxID_ANY, pos, size)
    , m_media_ctrl(media_ctrl)
{
    SetLabel("MediaPlayCtrl");
    SetBackgroundColour(*wxWHITE);
    m_media_ctrl->Bind(wxEVT_MEDIA_STATECHANGED, &MediaPlayCtrl::onStateChanged, this);

    m_button_play = new Button(this, "", "media_play", wxBORDER_NONE);
    m_button_play->SetCanFocus(false);
    m_button_play->SetName("camera_play"); // shown to the automation only: it has no label

    m_label_status = new Label(this, "");
    m_label_status->SetForegroundColour(wxColour("#323A3C"));

    // BirdsEye: the current-camera badge and the swap button, hidden until the printer lists two or
    // more live-view cameras. The button is never disabled (a disabled window shows no tooltip on
    // Windows): when a swap cannot be sent it is drawn grey, says why in its tooltip and ignores clicks.
    m_label_camera = new Label(this, Label::Body_12, "");
    m_label_camera->SetForegroundColour(wxColour("#6B6B6B"));
    m_label_camera->Hide();
    m_button_camera_swap = new Button(this, "", "media_camera_swap_off", wxBORDER_NONE);
    m_button_camera_swap->SetCanFocus(false);
    m_button_camera_swap->Hide();
    m_button_camera_swap->Bind(wxEVT_COMMAND_BUTTON_CLICKED, [this](auto &) { on_camera_swap(); });

    m_label_stat = new Label(this, "");
    m_label_stat->SetForegroundColour(wxColour("#323A3C"));
    m_media_ctrl->Bind(EVT_MEDIA_CTRL_STAT, [this](auto & e) {
#if !BBL_RELEASE_TO_PUBLIC
        wxSize size = m_media_ctrl->GetVideoSize();
        m_label_stat->SetLabel(e.GetString() + wxString::Format(" VS:%ix%i", size.x, size.y));
#endif
        wxString str = e.GetString();
        m_stat.clear();
        for (auto k : {"FPS:", "BPS:", "T:", "B:"}) {
            auto ik = str.Find(k);
            double value = 0;
            if (ik != wxString::npos) {
                ik += strlen(k);
                auto ip = str.find(' ', ik);
                if (ip == wxString::npos) ip = str.Length();
                auto v = str.Mid(ik, ip - ik);
                if (k == "T:" && v.Length() == 8) {
                    long h = 0,m = 0,s = 0;
                    v.Left(2).ToLong(&h);
                    v.Mid(3, 2).ToLong(&m);
                    v.Mid(6, 2).ToLong(&s);
                    value = h * 3600. + m * 60 + s;
                } else {
                    v.ToDouble(&value);
                    if (v.Right(1) == "K") value *= 1024;
                    else if (v.Right(1) == "%") value *= 0.01;
                }
            }
            m_stat.push_back(value);
        }
    });

    m_button_play->Bind(wxEVT_COMMAND_BUTTON_CLICKED, [this](auto &e) { TogglePlay(); });
    m_button_play->Bind(wxEVT_RIGHT_UP, [this](auto & e) { m_media_ctrl->Play(); });
    // m_label_status->Bind(wxEVT_LEFT_UP, [this](auto &e) {
    //     auto url = wxString::Format(L"https://wiki.bambulab.com/%s/software/bambu-studio/faq/live-view", L"en");
    //     wxLaunchDefaultBrowser(url);
    // });

    Bind(wxEVT_RIGHT_UP, [this](auto & e) {
        wxClipboard & c = *wxTheClipboard;
        if (c.Open()) {
            if (wxGetKeyState(WXK_SHIFT)) {
                if (c.IsSupported(wxDF_TEXT)) {
                    wxTextDataObject data;
                    c.GetData(data);
                    Stop();
                    m_url = data.GetText();
                    load();
                }
            } else {
                c.SetData(new wxTextDataObject(m_url));
            }
            c.Close();
        }
    });

    wxBoxSizer * sizer = new wxBoxSizer(wxHORIZONTAL);
    sizer->Add(m_button_play, 0, wxEXPAND | wxALL, 0);
    sizer->Add(m_label_stat, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, FromDIP(25));
    sizer->AddStretchSpacer(1);
    sizer->Add(m_label_status, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(25));
    sizer->Add(m_label_camera, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    sizer->Add(m_button_camera_swap, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(10));
    SetSizer(sizer);

    m_thread = boost::thread([this] {
        media_proc();
    });

//#if BBL_RELEASE_TO_PUBLIC
//    m_next_retry = wxDateTime::Now();
//#endif

    parent->Bind(wxEVT_SHOW, &MediaPlayCtrl::on_show_hide, this);
    parent->GetParent()->GetParent()->Bind(wxEVT_SHOW, &MediaPlayCtrl::on_show_hide, this);

    m_lan_user = "bblp";
    m_lan_passwd = "bblp";
}

// Serves what the camera worker may be blocked on while ~MediaPlayCtrl waits for it, and nothing
// else (see Utils/TeardownJoin.hpp, EDGESLICER-A). Never a plain Yield(): that ran timers, wx
// pending events and idle processing (a nested DeletePendingObjects) in the middle of the window
// tree's teardown, and a Plater timer then repainted the half-destroyed MainFrame.
static void pump_for_media_worker(TeardownPump stage)
{
#ifdef _WIN32
    // The worker's WMP / DirectShow calls are marshalled to this (UI) apartment through COM's hidden
    // window, and the BambuSource filter reports to the player window with WM_USER + 1000. Messages
    // sent from another thread are delivered inside PeekMessage whatever its filter; posted ones are
    // taken only from WM_USER up, so WM_TIMER, input, WM_PAINT and WM_QUIT stay queued untouched.
    MSG msg;
    while (::PeekMessage(&msg, nullptr, WM_USER, 0xFFFF, PM_REMOVE))
        ::DispatchMessage(&msg);
    if (stage == TeardownPump::Service)
        return;
#else
    (void) stage;
#endif
    // Wide stage on Windows; every stage elsewhere (wxGTK / wxOSX cannot filter native events the
    // same way). A category mask other than "all" skips wx pending events and idle processing, and
    // on Windows also WM_TIMER and user input.
    if (wxEventLoopBase *loop = wxEventLoopBase::GetActive())
        loop->YieldFor(wxEVT_CATEGORY_UI | wxEVT_CATEGORY_UNKNOWN);
}

MediaPlayCtrl::~MediaPlayCtrl()
{
    {
        boost::unique_lock lock(m_mutex);
        // The worker finishes the task it is running and leaves; queued loads / plays are dropped.
        m_exiting = true;
        m_cond.notify_all();
    }
    bool logged_wide = false;
    const auto res = join_without_reentry(
        [this] { return m_thread.try_join_for(boost::chrono::milliseconds(10)); },
        [&logged_wide](TeardownPump stage) {
            if (stage == TeardownPump::Wide && !logged_wide) {
                logged_wide = true;
                BOOST_LOG_TRIVIAL(warning) << "MediaPlayCtrl: camera worker still busy at teardown, widening the message pump";
            }
            pump_for_media_worker(stage);
        },
        std::chrono::seconds(3));
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: camera worker joined after " << res.rounds << " pump rounds";
}

void MediaPlayCtrl::SetMachineObject(MachineObject* obj)
{
    std::string machine = obj ? obj->dev_id : "";
    if (obj) {
        m_camera_exists  = obj->has_ipcam;
        m_dev_ver        = obj->get_ota_version();
        m_lan_mode       = obj->is_lan_mode_printer();
        m_lan_proto      = obj->liveview_local;
        m_remote_proto   = obj->get_liveview_remote();
        // A cloud-bound printer whose SSDP announcements never arrive (Windows Firewall on a Public
        // network) still reports its address in push_status: the camera uses that until discovery
        // finds it, instead of "[1:3]" on every Play for the whole session (BambuNetInfo.hpp).
        m_lan_ip         = BambuNetInfo::camera_address(obj->dev_ip, obj->net_reported_ip);
        m_lan_passwd     = obj->get_access_code();
        m_device_busy    = obj->is_camera_busy_off();
        m_tutk_state     = obj->tutk_state;

        if (DeviceManager::get_printer_series(obj->printer_type) == "series_o" && NetworkAgent::use_legacy_network) {
            // Legacy plugin cannot support remote play for H2D, force using local mode
            m_remote_proto = MachineObject::LVR_None;
        }
    } else {
        m_camera_exists = false;
        m_lan_mode = false;
        m_lan_proto = MachineObject::LVL_None;
        m_lan_ip.clear();
        m_lan_passwd.clear();
        m_dev_ver.clear();
        m_tutk_state.clear();
        m_remote_proto = 0;
        m_device_busy = false;
    }
    Enable(obj && obj->is_connected() && obj->m_push_count > 0);
    // BirdsEye swap: refreshed on every tick, before the same-printer early return below.
    if (machine != m_machine) {
        m_switch_target = -1;
        m_switch_failed = false;
        m_swap_shown_state.clear();
    }
    m_cams          = obj ? obj->support_liveview_cams : std::vector<int>();
    m_cam_current   = obj ? obj->liveview_current_camera : BirdsEye::CAMERA_UNKNOWN;
    m_cam_connected = obj && obj->is_connected() && obj->m_push_count > 0;
    m_cam_blocker   = obj && BirdsEye::has_birdseye(m_cams) ? obj->camera_command_blocker("change_liveview_cam_idx") : std::string();
    update_camera_swap();
    if (machine == m_machine) {
        if (m_last_state == MEDIASTATE_IDLE && IsEnabled()) {
            // Ultra: no auto-play. The Bambu camera (WMP/DirectShow via the closed
            // BambuSource filter) AV-crashes when its graph rebuilds around a print
            // send. The user starts the stream manually via the Play button.
        }
        else if (m_last_state == MEDIASTATE_LOADING && m_tutk_state == "disable"
                && m_last_user_play + wxTimeSpan::Seconds(3) < wxDateTime::Now()) {
            // resend ttcode to printer
            if (auto agent = wxGetApp().getAgent())
                agent->get_camera_url(machine, [](auto) {});
            m_last_user_play = wxDateTime::Now();
        }
        return;
    }
    m_machine = machine;
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl switch machine: " << m_machine;
    m_disable_lan = false;
    m_failed_retry = 0;
    m_last_failed_codes.clear();
    m_last_user_play = wxDateTime::Now();
    std::string stream_url;
    if (get_stream_url(&stream_url)) {
        m_streaming = boost::algorithm::contains(stream_url, "device=" + m_machine);
    } else {
        m_streaming = false;
    }
    if (m_last_state != MEDIASTATE_IDLE)
        Stop(" ");
    if (m_next_retry.IsValid()) // Try open 2 seconds later, to avoid state conflict
        m_next_retry = wxDateTime::Now() + wxTimeSpan::Seconds(2);
    else
        SetStatus("", false);
}

wxString hide_id_middle_string(wxString const &str, size_t offset = 0, size_t length = -1)
{
#if BBL_RELEASE_TO_PUBLIC
    if (length == size_t(-1)) length = str.Length() - offset;
    if (length <= 8) return str;
    return str.Left(offset + 4) + wxString(length - 8, '*') + str.Mid(offset + length - 4);
#else
    return str;
#endif
}

wxString hide_passwd(wxString url, std::vector<wxString> const &passwords)
{
#if BBL_RELEASE_TO_PUBLIC
    for (auto &p : passwords) {
        auto i = url.find(p);
        if (i == wxString::npos)
            continue;
        auto j = i + p.length();
        if (p[p.length() - 1] == '=') {
            i = j;
            j = url.find('&', i);
            if (j == wxString::npos) j = url.length();
        }
        auto l = size_t(j - i);
        if (p[0] == '?' || p[0] == '&')
            url = hide_id_middle_string(url, i, l);
        else if (j == url.length() || url[j] == '@' || url[j] == '&')
            url.replace(i, l, l, wxUniChar('*'));
    }
#endif
    return url;
}

void refresh_agora_url(char const* device, char const* dev_ver, char const* channel, void* context, void (*callback)(void* context, char const* url))
{
    std::string device2 =device;
    device2 += "|";
    device2 += dev_ver;
    device2 += "|\"agora\"|";
    device2 += channel;
    wxGetApp().getAgent()->get_camera_url(device2, [context, callback](std::string url) {
        callback(context, url.c_str());
    });
}

void MediaPlayCtrl::Play()
{
    if (!m_next_retry.IsValid() || wxDateTime::Now() < m_next_retry)
        return;
    if (!IsShownOnScreen())
        return;
    if (m_last_state != MEDIASTATE_IDLE) {
        return;
    }
    m_failed_code = 0;
    if (m_machine.empty()) {
        Stop(_L("Please confirm if the printer is connected."));
        return;
    }
    if (!IsEnabled()) {
        Stop(_L("Please confirm if the printer is connected."));
        return;
    }
    if (m_device_busy) {
        Stop(_L("The printer is currently busy downloading. Please try again after it finishes."));
        m_failed_retry = 0;
        return;
    }
    if (!m_camera_exists) {
        Stop(_L("Printer camera is malfunctioning."));
        return;
    }

    if (!m_lan_ip.empty() && Slic3r::AgentTestMode::refuse_host(m_lan_ip, "printer camera connection")) {
        m_next_retry = wxDateTime(); // no retry: it would be refused every time
        Stop(from_u8(Slic3r::AgentTestMode::refusal("printer camera connection")));
        return;
    }

    // "New Bambu LiveView" (liveview_go2rtc, on by default): a LAN camera plays through the hub's
    // go2rtc and the Bambu player (BambuSource / live555) is never asked for anything. Setting off,
    // or a printer the own view cannot play: the Bambu-player path below, exactly as before.
    if (try_play_own())
        return;

    NetworkAgent *agent = wxGetApp().getAgent();
    std::string  agent_version = agent ? agent->get_version() : "";
    if (m_lan_proto > MachineObject::LVL_Disable && (m_lan_mode || !m_remote_proto) && !m_disable_lan && !m_lan_ip.empty()) {
        m_disable_lan = m_remote_proto && !m_lan_mode; // try remote next time
        std::string url;
        if (m_lan_proto == MachineObject::LVL_Local)
            url = "bambu:///local/" + m_lan_ip + ".?port=6000&user=" + m_lan_user + "&passwd=" + m_lan_passwd;
        else if (m_lan_proto == MachineObject::LVL_Rtsps)
            url = "bambu:///rtsps___" + m_lan_user + ":" + m_lan_passwd + "@" + m_lan_ip + "/streaming/live/1?proto=rtsps";
        else if (m_lan_proto == MachineObject::LVL_Rtsp)
            url = "bambu:///rtsp___" + m_lan_user + ":" + m_lan_passwd + "@" + m_lan_ip + "/streaming/live/1?proto=rtsp";
        url += "&device=" + m_machine;
        url += "&net_ver=" + agent_version;
        url += "&dev_ver=" + m_dev_ver;
        url += "&cli_id=" + wxGetApp().app_config->get("slicer_uuid");
        url += "&cli_ver=" + std::string(SLIC3R_VERSION);
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: " << hide_passwd(hide_id_middle_string(url, url.find(m_lan_ip), m_lan_ip.length()), {m_lan_passwd});
        m_url = url;
        load();
        m_button_play->SetIcon("media_stop");
        return;
    }

    // m_lan_mode && m_lan_proto > LVL_Disable (use local tunnel)
    // m_lan_mode && m_lan_proto == LVL_Disable (*)
    // m_lan_mode && m_lan_proto == LVL_None (x)
    // !m_lan_mode && m_remote_proto (go on)
    // !m_lan_mode && !m_remote_proto && m_lan_proto > LVL_None (use local tunnel)
    // !m_lan_mode && !m_remote_proto && m_lan_proto == LVL_Disable (*)
    // !m_lan_mode && !m_remote_proto && m_lan_proto == LVL_None (x)

    if (m_lan_proto <= MachineObject::LVL_Disable && (m_lan_mode || !m_remote_proto)) {
        Stop(m_lan_proto == MachineObject::LVL_None 
            ? _L("A problem occurred. Please update the printer firmware and try again.")
            : _L("LAN Only Liveview is off. Please turn on the liveview on printer screen."));
        return;
    }

    m_disable_lan = false;
    m_failed_code = 0;
    m_last_state  = MEDIASTATE_INITIALIZING;
    m_button_play->SetIcon("media_stop");

    if (!m_remote_proto) { // not support tutk
        m_failed_code = -1;
        m_url = "bambu:///local/";
        Stop(_L("Please enter the IP of printer to connect."));
        return;
    }

    m_label_stat->SetLabel({});
    SetStatus(_L("Initializing..."));

    if (agent) {
        std::string protocols[] = {"", "\"tutk\"", "\"agora\"", "\"tutk\",\"agora\""};
        agent->get_camera_url(m_machine + "|" + m_dev_ver + "|" + protocols[m_remote_proto],
            [this, m = m_machine, v = agent_version, dv = m_dev_ver](std::string url) {
            if (boost::algorithm::starts_with(url, "bambu:///")) {
                url += "&device=" + into_u8(m);
                url += "&net_ver=" + v;
                url += "&dev_ver=" + dv;
                url += "&refresh_url=" + boost::lexical_cast<std::string>(&refresh_agora_url);
                url += "&cli_id=" + wxGetApp().app_config->get("slicer_uuid");
                url += "&cli_ver=" + std::string(SLIC3R_VERSION);
            }
            BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: " << hide_passwd(url, 
                    {"?uid=", "authkey=", "passwd=", "license=", "token="});
            CallAfter([this, m, url] {
                if (m != m_machine) {
                    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl drop late ttcode for machine: " << m;
                    return;
                }
                if (m_last_state == MEDIASTATE_INITIALIZING) {
                    if (url.empty() || !boost::algorithm::starts_with(url, "bambu:///")) {
                        m_failed_code = 3;
                        if (m_lan_ip.empty() && m_lan_proto > MachineObject::LVL_Disable)
                            // No cloud stream, and no LAN address to play the printer's own stream
                            // from: say which of the two is missing rather than "check the network".
#ifdef _WIN32
                            Stop(_L("EdgeSlicer does not know this printer's LAN address yet, so the live view cannot start. "
                                    "Printer discovery may be blocked: see Help > Check Windows Firewall."),
                                 from_u8(url));
#else
                            Stop(_L("EdgeSlicer does not know this printer's LAN address yet, so the live view cannot start. "
                                    "Printer discovery may be blocked by a firewall."),
                                 from_u8(url));
#endif
                        else
                            Stop(_L("Connection Failed. Please check the network and try again"), from_u8(url));
                    } else {
                        m_url = url;
                        load();
                    }
                } else {
                    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl drop late ttcode for state: " << m_last_state;
                }
            });
        });
    }
}

void start_ping_test();

void MediaPlayCtrl::Stop(wxString const &msg, wxString const &msg2)
{
    if (m_own_busy) { // the own live view never touches the Bambu player, stopping included
        stop_own(msg);
        return;
    }
    int last_state = m_last_state;

    if (m_last_state != MEDIASTATE_IDLE) {
        m_media_ctrl->InvalidateBestSize();
        m_button_play->SetIcon("media_play");
        boost::unique_lock lock(m_mutex);
        m_tasks.push_back("<stop>");
        m_cond.notify_all();
        if (!msg.IsEmpty())
            SetStatus(msg);
        else if (m_failed_code) {
            auto iter = error_messages.find(m_failed_code);
            auto msg2 = iter == error_messages.end()
                ? _L("Please check the network and try again. You can restart or update the printer if the issue persists.")
                : _L(iter->second.c_str());
            if (m_failed_code == 1) {
                if (m_last_state == wxMEDIASTATE_PLAYING)
                    msg2 = _L("The printer has been logged out and cannot connect.");
            }
#if !BBL_RELEASE_TO_PUBLIC && defined(__WINDOWS__)
            if (m_failed_code < 0)
                boost::thread ping_thread = Slic3r::create_thread([] {
                    start_ping_test();
                });
#endif
            SetStatus(msg2);
        } else
            SetStatus(_L("Video Stopped."), false);
        m_last_state = MEDIASTATE_IDLE;
        bool auto_retry = wxGetApp().app_config->get("liveview", "auto_retry") != "false";
        if (!auto_retry || m_failed_code >= 100 || m_failed_code == 1) // not keep retry on local error or EOS
            m_next_retry = wxDateTime();
    } else if (!msg.IsEmpty()) {
        SetStatus(msg, false);
        return;
    } else {
        m_failed_code = 0;
        return;
    }

    auto tunnel = m_url.empty() ? "" : into_u8(wxURI(m_url).GetPath()).substr(1);
    if (auto n = tunnel.find_first_of("/_"); n != std::string::npos)
        tunnel = tunnel.substr(0, n);
    if (last_state != wxMEDIASTATE_PLAYING && m_failed_code != 0 
            && m_last_failed_codes.find(m_failed_code) == m_last_failed_codes.end()
            && (m_user_triggered || m_failed_retry > 3)) {
        m_last_failed_codes.insert(m_failed_code);
    }

    m_url.clear();
    ++m_failed_retry;
    bool local = tunnel == "local" || tunnel == "rtsp" ||
                 tunnel == "rtsps";
    if (m_failed_code < 0 && last_state != wxMEDIASTATE_PLAYING && local && (m_failed_retry > 1 || m_user_triggered)) {
        m_next_retry = wxDateTime(); // stop retry
        if (wxGetApp().show_modal_ip_address_enter_dialog(_L("LAN Connection Failed (Failed to start liveview)"))) {
            m_failed_retry = 0;
            m_user_triggered = true;
            if (m_last_user_play + wxTimeSpan::Minutes(5) < wxDateTime::Now()) {
                m_last_failed_codes.clear();
                m_last_user_play = wxDateTime::Now();
            }
            m_next_retry   = wxDateTime::Now();
            return;
        }
    }
    m_user_triggered = false;
    if (m_next_retry.IsValid())
        m_next_retry = wxDateTime::Now() + wxTimeSpan::Seconds(5 * m_failed_retry);
}

void MediaPlayCtrl::TogglePlay()
{
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::TogglePlay";
    if (m_last_state != MEDIASTATE_IDLE) {
        m_next_retry = wxDateTime();
        Stop();
    } else {
        m_failed_retry = 0;
        m_user_triggered = true;
        if (m_last_user_play + wxTimeSpan::Minutes(5) < wxDateTime::Now()) {
            m_last_failed_codes.clear();
            m_last_user_play = wxDateTime::Now();
        }
        m_next_retry = wxDateTime::Now();
        Play();
    }
}

void MediaPlayCtrl::ToggleStream()
{
    if (Slic3r::AgentTestMode::refuse("the virtual camera")) return;
    std::string file_url = data_dir() + "/cameratools/url.txt";
    if (m_streaming) {
        boost::nowide::ofstream file(file_url);
        file.close();
        m_streaming = false;
        return;
    } else if (!boost::filesystem::exists(file_url)) {
        boost::nowide::ofstream file(file_url);
        file.close();
    }
    std::string url;
    if (!get_stream_url(&url)) {
        // create stream pipeline
        bool need_install = false;
        if (!start_stream_service(&need_install)) {
            if (!need_install) {
                // Ultra (live view): the virtual camera needs the same BambuSource filter the
                // player does. If the only copy we have is our placeholder, say so and offer the
                // real component rather than failing mutely.
                namespace fs = boost::filesystem;
                const fs::path plugin_source = fs::path(data_dir()) / "plugins" / bambu_source_library_name();
                if (is_ultranet_bambusource_stub(plugin_source) && !wxGetApp().has_bambu_camera_component())
                    wxGetApp().offer_bambu_camera_component(this);
                return;
            }
            // The virtual camera tools used to be fetched from the Bambu CDN here. EdgeSlicer does not
            // download Bambu components other than the camera component, so say what is missing.
            MessageDialog(this->GetParent(),
                          _L("Virtual Camera Tools are required for this task, and EdgeSlicer does not download them. "
                             "Reinstall EdgeSlicer to restore them."),
                          _L("Info"), wxOK | wxICON_INFORMATION).ShowModal();
            return;
        }
    }
    if (!url.empty() && wxGetApp().app_config->get("not_show_vcamera_stop_prev") != "1") {
        MessageDialog dlg(this->GetParent(), _L("Another virtual camera is running.\nEdgeSlicer supports only a single virtual camera.\nDo you want to stop this virtual camera?"), _L("Warning"),
                                 wxYES | wxCANCEL | wxICON_INFORMATION);
        dlg.show_dsa_button();
        auto          res = dlg.ShowModal();
        if (dlg.get_checkbox_state())
            wxGetApp().app_config->set("not_show_vcamera_stop_prev", "1");
        if (res == wxID_CANCEL) return;
    }
    if (m_lan_proto > MachineObject::LVL_Disable && (m_lan_mode || !m_remote_proto) && !m_disable_lan && !m_lan_ip.empty()) {
        std::string url;
        if (m_lan_proto == MachineObject::LVL_Local)
            url = "bambu:///local/" + m_lan_ip + ".?port=6000&user=" + m_lan_user + "&passwd=" + m_lan_passwd;
        else if (m_lan_proto == MachineObject::LVL_Rtsps)
            url = "bambu:///rtsps___" + m_lan_user + ":" + m_lan_passwd + "@" + m_lan_ip + "/streaming/live/1?proto=rtsps";
        else if (m_lan_proto == MachineObject::LVL_Rtsp)
            url = "bambu:///rtsp___" + m_lan_user + ":" + m_lan_passwd + "@" + m_lan_ip + "/streaming/live/1?proto=rtsp";
        url += "&device=" + into_u8(m_machine);
        url += "&dev_ver=" + m_dev_ver;
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::ToggleStream: " << hide_passwd(hide_id_middle_string(url, url.find(m_lan_ip), m_lan_ip.length()), {m_lan_passwd});
        std::string             file_url = data_dir() + "/cameratools/url.txt";
        boost::nowide::ofstream file(file_url);
        auto                    url2 = encode_path(url.c_str());
        file.write(url2.c_str(), url2.size());
        file.close();
        m_streaming = true;
        return;
    }
    NetworkAgent *agent = wxGetApp().getAgent();
    if (!agent) return;
    agent->get_camera_url(m_machine, [this, m = m_machine, v = agent->get_version(), dv = m_dev_ver](std::string url) {
        if (boost::algorithm::starts_with(url, "bambu:///")) {
            url += "&device=" + m;
            url += "&net_ver=" + v;
            url += "&dev_ver=" + dv;
            url += "&refresh_url=" + boost::lexical_cast<std::string>(&refresh_agora_url);
            url += "&cli_id=" + wxGetApp().app_config->get("slicer_uuid");
            url += "&cli_ver=" + std::string(SLIC3R_VERSION);
        }
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::ToggleStream: " << hide_passwd(url, 
                {"?uid=", "authkey=", "passwd=", "license=", "token="});
        CallAfter([this, m, url] {
            if (m != m_machine) return;
            if (url.empty() || !boost::algorithm::starts_with(url, "bambu:///")) {
                MessageDialog(this->GetParent(), wxString::Format(_L("Virtual camera initialize failed (%s)!"), url.empty() ? _L("Network unreachable") : from_u8(url)), _L("Information"),
                              wxOK | wxICON_INFORMATION)
                    .ShowModal();
                return;
            }
            std::string             file_url = data_dir() + "/cameratools/url.txt";
            boost::nowide::ofstream file(file_url);
            auto                    url2 = encode_path(url.c_str());
            file.write(url2.c_str(), url2.size());
            file.close();
            m_streaming = true;
        });
    });
}

void MediaPlayCtrl::msw_rescale() {
    m_button_play->Rescale();
    m_button_camera_swap->Rescale();
}

// ---- BirdsEye camera swap ----------------------------------------------------------------------
// The printer has one live-view stream and picks which camera feeds it; change_liveview_cam_idx asks
// it to use another one, and the push's current_liveview follows. The stream URL does not change, so
// the player (own go2rtc view or Bambu's) is left alone: no reload (D9, until hand test H2 says a
// player freezes). Every viewer of the printer's stream - this page, the Stream tab, the phone - sees
// the switch.

static wxString camera_name(int id)
{
    switch (BirdsEye::camera_kind(id)) {
    case BirdsEye::CameraKind::Main: return _L("Live View");
    case BirdsEye::CameraKind::BirdsEye: return _L("BirdsEye");
    default: return wxString::Format(_L("Camera %d"), id);
    }
}

void MediaPlayCtrl::update_camera_swap()
{
    const bool show = BirdsEye::has_birdseye(m_cams);
    if (m_switch_target >= 0) {
        if (m_cam_current == m_switch_target) {
            BOOST_LOG_TRIVIAL(warning) << "BirdsEye: the printer now streams camera " << m_cam_current;
            m_switch_target = -1;
        } else if (!m_switch_deadline.IsValid() || wxDateTime::Now() > m_switch_deadline) {
            BOOST_LOG_TRIVIAL(warning) << "BirdsEye: no switch to camera " << m_switch_target
                                       << " within 10 s (current_liveview " << m_cam_current << ")";
            m_switch_target     = -1;
            m_switch_failed     = true;
            m_switch_failed_cam = m_cam_current;
        }
    }
    // "Did not switch" stays on the badge until the camera changes after all, or the next press.
    if (m_switch_failed && m_cam_current != m_switch_failed_cam)
        m_switch_failed = false;

    const bool playing = m_last_state == wxMEDIASTATE_PLAYING || m_last_state == wxMEDIASTATE_PAUSED;
    wxString   tip;
    m_cam_clickable = false;
    if (!m_cam_connected)
        tip = _L("The printer is not connected.");
    else if (m_cam_blocker == "secured")
        tip = _L("Switching cameras needs LAN Only + Developer Mode on the printer. In any other mode the printer "
                 "rejects camera commands that are not signed by Bambu, and EdgeSlicer does not sign.");
    else if (m_cam_blocker == "status_only")
        tip = _L("This printer is connected through Bambu Connect in status-only mode, so EdgeSlicer cannot switch its camera.");
    else if (!m_cam_blocker.empty())
        tip = _L("EdgeSlicer cannot send camera commands to this printer right now.");
    else if (m_switch_target >= 0)
        tip = _L("Switching camera...");
    else if (!playing)
        tip = _L("Start the live view to switch cameras.");
    else {
        m_cam_clickable = true;
        const int next  = BirdsEye::next_camera(m_cams, m_cam_current);
        switch (BirdsEye::camera_kind(next)) {
        case BirdsEye::CameraKind::Main: tip = _L("Switch to Live View camera"); break;
        case BirdsEye::CameraKind::BirdsEye: tip = _L("Switch to BirdsEye camera"); break;
        default: tip = wxString::Format(_L("Switch to camera %d"), next); break;
        }
    }

    wxString badge;
    if (show) {
        if (m_switch_target >= 0)
            badge = wxString::Format(_L("Switching to %s..."), camera_name(m_switch_target));
        else if (m_switch_failed)
            badge = _L("The printer did not switch cameras");
        else if (m_cam_current != BirdsEye::CAMERA_UNKNOWN)
            badge = camera_name(m_cam_current);
    }

    const wxString state = wxString(show ? "1" : "0") + (m_cam_clickable ? "1" : "0") + "|" + badge + "|" + tip;
    if (state == m_swap_shown_state)
        return;
    m_swap_shown_state = state;
    m_button_camera_swap->SetIcon(m_cam_clickable ? "media_camera_swap" : "media_camera_swap_off");
    m_button_camera_swap->SetToolTip(tip);
    m_button_camera_swap->Show(show);
    m_label_camera->SetLabel(badge);
    m_label_camera->Show(show && !badge.IsEmpty());
    Layout();
}

void MediaPlayCtrl::on_camera_swap()
{
    if (!m_cam_clickable) {
        BOOST_LOG_TRIVIAL(info) << "BirdsEye: swap pressed while not available (" << (m_cam_blocker.empty() ? "not playing or busy" : m_cam_blocker) << ")";
        return;
    }
    DeviceManager *dev = wxGetApp().getDeviceManager();
    MachineObject *obj = dev ? dev->get_selected_machine() : nullptr;
    if (!obj || obj->dev_id != m_machine || !obj->has_birdseye_camera())
        return;
    // Asked again, not trusted from the last tick: a printer that just went secured must not get the
    // command (publish_json would refuse it anyway, with a pop-up).
    m_cam_blocker = obj->camera_command_blocker("change_liveview_cam_idx");
    if (!m_cam_blocker.empty()) {
        update_camera_swap();
        return;
    }
    const int next = BirdsEye::next_camera(obj->support_liveview_cams, obj->liveview_current_camera);
    if (next == BirdsEye::CAMERA_UNKNOWN)
        return;
    const int rc = obj->command_switch_camera(next);
    m_swap_shown_state.clear();
    m_switch_failed = false;
    if (rc == 0) {
        m_switch_target   = next;
        m_switch_deadline = wxDateTime::Now() + wxTimeSpan::Seconds(10);
    } else {
        m_switch_target = -1;
    }
    update_camera_swap();
}

void MediaPlayCtrl::jump_to_play()
{
    if (m_last_state != MEDIASTATE_IDLE)
        return;
    TogglePlay();
}

void MediaPlayCtrl::ultra_pause(bool pause)
{
    // Ultra: quiesce the DirectShow video graph around the modal print-send flow.
    if (pause) Stop();
    else       Play();
}

// ---- "New Bambu LiveView": EdgeSlicer's own live view (liveview_go2rtc, on by default) ---------
// The camera plays through the hub's go2rtc - the same relay the phone uses - in a web view that
// loads the hub's player page (resources/web/orca/player.html), exactly as the Stream tab embeds a
// go2rtc camera. RTSPS printers (X1/H2/P2S) play as MSE over the hub's WebSocket tunnel: loopback
// TCP only, no WebRTC port and no firewall prompt for the desktop. P1/A1 (port 6000) go through
// the hub's BambuCamRelay into go2rtc and play as MJPEG frames on the same WebSocket.
// Plan, findings and the owner's clean-data-dir test: tests/plan_own_camera_view.md.

void MediaPlayCtrl::SetOwnView(std::function<wxWebView *()> make_view, std::function<void(bool own)> show_own)
{
    m_make_own_view = std::move(make_view);
    m_show_own      = std::move(show_own);
}

bool MediaPlayCtrl::try_play_own()
{
    // One warning-level line per Play naming the path it took, so a support log shows it at the
    // default log level. Never the address or the access code.
    auto bambu_path = [](const std::string &reason) {
        BOOST_LOG_TRIVIAL(warning) << "MediaPlayCtrl: Play -> Bambu player: " << reason;
        return false;
    };
    if (!m_make_own_view)
        return bambu_path("no own-view slot on this panel");
    if (!wxGetApp().app_config->get_bool("liveview_go2rtc"))
        return bambu_path("New Bambu LiveView is off"); // the Bambu-player path, untouched
    std::string kind;
    if (m_lan_proto == MachineObject::LVL_Rtsps)      kind = "rtsps";
    else if (m_lan_proto == MachineObject::LVL_Rtsp)  kind = "rtsp";
    else if (m_lan_proto == MachineObject::LVL_Local) kind = "local";
    // Only a printer this path can actually play: a LAN stream, its address and its access code.
    // Anything else (LAN liveview switched off, cloud-only remote liveview, no access code yet) goes
    // on to the Bambu-player path, which has its own messages and its own fallbacks for those.
    if (kind.empty())
        return bambu_path(m_lan_proto == MachineObject::LVL_Disable ? "no LAN stream (LAN liveview is off on the printer)"
                                                                     : "no LAN stream (lan proto " + std::to_string(m_lan_proto) + ")");
    if (m_lan_ip.empty())
        return bambu_path("no LAN address");
    if (m_lan_passwd.empty())
        return bambu_path("no access code");
    if (m_own_view == nullptr)
        m_own_view = m_make_own_view();
    if (m_own_view == nullptr)
        return bambu_path("no web view could be created");
    BOOST_LOG_TRIVIAL(warning) << "MediaPlayCtrl: Play -> own view (go2rtc, " << (kind == "local" ? "mjpeg" : "mse") << ")";
    m_failed_code = 0;
    m_own_busy    = true;
    m_last_state  = MEDIASTATE_INITIALIZING;
    m_button_play->SetIcon("media_stop");
    m_label_stat->SetLabel({});
    SetStatus(_L("Starting live view..."), false);
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: [own camera] " << kind
                            << " live view through the hub's go2rtc; the Bambu player (BambuSource/live555) is not used";

    const int         seq     = ++m_own_seq;
    const std::string machine = m_machine, ip = m_lan_ip, code = m_lan_passwd;
    wxWeakRef<MediaPlayCtrl> weak(this);
    std::thread([weak, seq, machine, kind, ip, code]() {
        // The hub is the one owner of go2rtc on this PC (phone, Stream tab and now this panel): start
        // it if no window has yet. Phone access is left as it is.
        RemoteHub::Info info = RemoteHub::ensure_running("", false);
        std::pair<int, std::string> res { 503, std::string() };
        if (info.alive && info.go2rtc_port > 0)
            res = RemoteHub::register_own_camera(kind, ip, code);
        wxGetApp().CallAfter([weak, seq, machine, info, res]() {
            if (weak)
                weak->own_ready(seq, machine, info.port, info.go2rtc_port, info.secret, res.first, res.second);
        });
    }).detach();
    return true;
}

void MediaPlayCtrl::own_ready(int seq, const std::string &machine, int port, int go2rtc_port, const std::string &secret,
                              int status, const std::string &body)
{
    // Stopped, restarted or switched to another printer while the hub was asked: not ours any more.
    if (seq != m_own_seq || machine != m_machine || !m_own_busy || m_last_state != MEDIASTATE_INITIALIZING)
        return;
    if (port <= 0 || go2rtc_port <= 0) {
        BOOST_LOG_TRIVIAL(warning) << "MediaPlayCtrl: [own camera] the hub or its go2rtc is not running";
        if (RemoteHub::no_hub()) {
            stop_own(_L("No hub is running, and this copy was started with --no-hub, so it does not start one. Start the hub from the main EdgeSlicer, or start this copy with --take-hub."));
            return;
        }
        stop_own(_L("The camera relay (go2rtc) is not running. See hub.log in the log folder, or turn off \"New Bambu LiveView\" in Preferences."));
        return;
    }
    std::string name, mode, error;
    try {
        const nlohmann::json j = nlohmann::json::parse(body);
        name  = j.value("name", std::string());
        mode  = j.value("mode", std::string());
        error = j.value("error", std::string());
    } catch (...) {}
    if (status != 200 || name.empty()) {
        BOOST_LOG_TRIVIAL(warning) << "MediaPlayCtrl: [own camera] the hub refused the stream: " << status << " " << error;
        stop_own(wxString::Format(_L("Live view could not start (%s)."), error.empty() ? wxString::Format("%d", status) : from_u8(error)));
        return;
    }
    // The player page at the hub's root; `lt` is the hub secret, accepted from loopback only.
    const wxString url = wxString::Format("http://127.0.0.1:%d/stream.html?src=%s&mode=%s&lt=%s", port, from_u8(name),
                                          from_u8(mode.empty() ? std::string("mse") : mode), from_u8(secret));
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: [own camera] playing go2rtc stream " << name << " as " << mode;
    if (m_show_own) m_show_own(true);
    m_own_view->LoadURL(url);
    m_last_state = wxMEDIASTATE_PLAYING;
    SetStatus(_L("Playing (EdgeSlicer live view)"), false);
}

void MediaPlayCtrl::stop_own(wxString const &msg)
{
    ++m_own_seq; // a hub answer still on its way is dropped
    if (m_own_view) {
        // Leaving the page closes its WebSocket: go2rtc drops this consumer, and closes the printer
        // connection when it was the last one (the phone's, if it is watching, stays).
        m_own_view->LoadURL("about:blank");
    }
    if (m_show_own) m_show_own(false);
    m_own_busy   = false;
    m_last_state = MEDIASTATE_IDLE;
    m_button_play->SetIcon("media_play");
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: [own camera] stopped";
    SetStatus(msg.IsEmpty() ? _L("Video Stopped.") : msg, false);
}

void MediaPlayCtrl::onStateChanged(wxMediaEvent &event)
{
    auto last_state = m_last_state;
    auto state      = m_media_ctrl->GetState();
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::onStateChanged: " << state << ", last_state: " << last_state;
    if ((int) state < 0) return;
    {
        boost::unique_lock lock(m_mutex);
        if (!m_tasks.empty()) {
            BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::onStateChanged: skip when task not finished";
            return;
        }
    }
    if ((last_state == MEDIASTATE_IDLE || last_state == MEDIASTATE_INITIALIZING) && state == wxMEDIASTATE_STOPPED) { return; }
    if ((last_state == wxMEDIASTATE_PAUSED || last_state == wxMEDIASTATE_PLAYING) && state == wxMEDIASTATE_STOPPED) {
        m_failed_code = m_media_ctrl->GetLastError();
        Stop();
        return;
    }
    if (last_state == MEDIASTATE_LOADING && (state == wxMEDIASTATE_STOPPED || state == wxMEDIASTATE_PAUSED)) {
        wxSize size = m_media_ctrl->GetVideoSize();
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::onStateChanged: size: " << size.x << "x" << size.y;
        m_failed_code = m_media_ctrl->GetLastError();
        if (size.GetWidth() >= 320) {
            m_last_state = state;
            m_failed_code = 0;
            SetStatus(_L("Playing..."), false);


            m_failed_retry = 0;
            m_disable_lan = false;
            boost::unique_lock lock(m_mutex);
            m_tasks.push_back("<play>");
            m_cond.notify_all();
        } else if (event.GetId()) {
            if (m_failed_code == 0)
                m_failed_code = 2;
            Stop();
        }
    } else {
        m_last_state = state;
    }
}

void MediaPlayCtrl::SetStatus(wxString const &msg2, bool hyperlink)
{
    auto msg = msg2;
    if (m_failed_code != 0) {
        int state2 = m_last_state >= MEDIASTATE_IDLE ? m_last_state - MEDIASTATE_IDLE :
                                                       m_last_state + MEDIASTATE_BUFFERING - MEDIASTATE_IDLE;
        msg += wxString::Format(" [%d:%d]", state2, m_failed_code);
    }
    BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl::SetStatus: " << msg.ToUTF8().data() << " tutk_state: " << m_tutk_state;
#ifdef __WXMSW__
    OutputDebugStringA("MediaPlayCtrl::SetStatus: ");
    OutputDebugStringA(msg.ToUTF8().data());
    OutputDebugStringA("\n");
#endif // __WXMSW__
    m_label_status->SetLabel(msg);
    m_label_status->Wrap(GetSize().GetWidth() - 120 - m_label_stat->GetSize().GetWidth());
    long style = m_label_status->GetWindowStyle() & ~LB_HYPERLINK;
    if (hyperlink) {
        style |= LB_HYPERLINK;
    }
    m_label_status->SetWindowStyle(style);
    m_label_status->InvalidateBestSize();
    Layout();
}

bool MediaPlayCtrl::IsStreaming() const { return m_streaming; }

void MediaPlayCtrl::load()
{
    m_last_state = MEDIASTATE_LOADING;
    SetStatus(_L("Loading..."));
    if (wxGetApp().app_config->get("internal_developer_mode") == "true") {
        std::string file_h264 = data_dir() + "/video.h264";
        std::string file_info = data_dir() + "/video.info";
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl dump video to " << file_h264;
        // closed by BambuSource
        FILE *dump_h264_file = boost::nowide::fopen(file_h264.c_str(), "wb");
        FILE *dump_info_file = boost::nowide::fopen(file_info.c_str(), "wb");
        m_url                = m_url + "&dump_h264=" + boost::lexical_cast<std::string>(dump_h264_file);
        m_url                = m_url + "&dump_info=" + boost::lexical_cast<std::string>(dump_info_file);
    }
    boost::unique_lock lock(m_mutex);
    m_tasks.push_back(m_url);
    m_cond.notify_all();
}

void MediaPlayCtrl::on_show_hide(wxShowEvent &evt)
{
    evt.Skip();
    if (m_isBeingDeleted) return;
    m_failed_retry = 0;
    if (m_next_retry.IsValid()) // Try open 2 seconds later, to avoid quick play/stop
        m_next_retry = wxDateTime::Now() + wxTimeSpan::Seconds(2);
    // Ultra: do NOT auto-play on show. The Bambu camera's WMP/DirectShow graph rebuild
    // AV-crashes around print sends (closed MS/BambuSource code we can't patch). Stop the
    // graph when the panel is hidden; require an explicit Play click when it's shown.
    if (!IsShownOnScreen())
        Stop();
}

void MediaPlayCtrl::media_proc()
{
    boost::unique_lock lock(m_mutex);
    while (true) {
        while (m_tasks.empty() && !m_exiting) {
            m_cond.wait(lock);
        }
        if (m_exiting)
            break; // ~MediaPlayCtrl is waiting; queued tasks would only drive a player being destroyed
        wxString url = m_tasks.front();
        if (m_tasks.size() >= 2 && !url.IsEmpty() && url[0] != '<' && m_tasks[1] == "<stop>") {
            // Not the URL itself: a LAN one carries the printer's access code ("passwd=", "bblp:<code>@").
            BOOST_LOG_TRIVIAL(trace) << "MediaPlayCtrl: busy, skipped a queued url";
            m_tasks.pop_front();
            m_tasks.pop_front();
            continue;
        }
        lock.unlock();
        if (url.IsEmpty()) {
            break;
        }
        else if (url == "<stop>") {
            BOOST_LOG_TRIVIAL(info) <<  "MediaPlayCtrl: start stop";
            m_media_ctrl->Stop();
            BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: end stop";
        }
        else if (url == "<exit>") {
            break;
        }
        else if (url == "<play>") {
            m_media_ctrl->Play();
        }
        else {
            BOOST_LOG_TRIVIAL(info) <<  "MediaPlayCtrl: start load";
            m_media_ctrl->Load(wxURI(url));
            BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl: end load";
        }
        lock.lock();
        m_tasks.pop_front();
        wxMediaEvent theEvent(wxEVT_MEDIA_STATECHANGED, m_media_ctrl->GetId());
        theEvent.SetId(0);
        m_media_ctrl->GetEventHandler()->AddPendingEvent(theEvent);
    }
}

bool MediaPlayCtrl::start_stream_service(bool *need_install)
{
    if (Slic3r::AgentTestMode::refuse("starting the camera stream tools")) return false;
#ifdef __WIN32__
    auto tools_dir = boost::nowide::widen(data_dir())  + L"\\cameratools\\";
    auto file_source = tools_dir + L"bambu_source.exe";
    auto file_ffmpeg = tools_dir + L"ffmpeg.exe";
    auto file_ff_cfg = tools_dir + L"ffmpeg.cfg";
#else
    auto tools_dir   = data_dir() + "/cameratools/";
    auto file_source = tools_dir + "bambu_source";
    auto file_ffmpeg = tools_dir + "ffmpeg";
    auto file_ff_cfg = tools_dir + "ffmpeg.cfg";
#endif
    if (!boost::filesystem::exists(file_source) || !boost::filesystem::exists(file_ffmpeg) || !boost::filesystem::exists(file_ff_cfg)) {
        if (need_install) *need_install = true;
        return false;
    }
    std::string file_url  = data_dir() + "/cameratools/url.txt";
    if (!boost::filesystem::exists(file_url)) {
        boost::nowide::ofstream file(file_url);
        file.close();
    }
    wxString file_url2 = L"bambu:///camera/" + from_u8(file_url);
    file_url2.Replace("\\", "/");
    file_url2 = wxURI(file_url2).BuildURI();
    try {
        std::string configs;
        load_string_file(file_ff_cfg, configs);
        std::vector<std::string> configss;
        boost::algorithm::split(configss, configs, boost::algorithm::is_any_of("\r\n"));
        configss.erase(std::remove(configss.begin(), configss.end(), std::string()), configss.end());
        boost::process::pipe intermediate;
        boost::filesystem::path start_dir(boost::filesystem::path(data_dir()) / "plugins");
#ifdef __WXMSW__
        auto plugins_dir = boost::nowide::widen(data_dir()) + L"\\plugins\\";
        for (auto dll : {L"BambuSource.dll", L"live555.dll"}) {
            auto file_dll  = tools_dir + dll;
            auto file_dll2 = plugins_dir + dll;
            if (!boost::filesystem::exists(file_dll2))
                continue;
            // Ultra (live view): BambuSource in our plug-ins folder may be the ~9.7 KB placeholder
            // we ship so NetworkAgent's LoadLibrary probe succeeds - it is not Bambu's DirectShow
            // filter and cannot be registered. Copying it over cameratools would destroy a real
            // filter the user downloaded, so decide per file instead of blindly stamping.
            const bool is_source = std::wstring(dll) == L"BambuSource.dll";
            if (is_source) {
                const boost::filesystem::path src(file_dll2), dst(file_dll);
                bool same_time = false;
                if (boost::filesystem::exists(dst)) {
                    boost::system::error_code ec;
                    same_time = boost::filesystem::last_write_time(dst, ec) == boost::filesystem::last_write_time(src, ec) && !ec;
                }
                const auto decision = camera_tools_copy_decision(is_ultranet_bambusource_stub(src),
                                                                 exports_dll_register_server(dst),
                                                                 same_time);
                if (decision == CameraToolsCopy::SkipStubMissingComponent) {
                    BOOST_LOG_TRIVIAL(info) << "[UltraNet] cameratools: plug-ins BambuSource is our stub, not copying; "
                                               "live view needs Bambu's camera component";
                    if (need_install) *need_install = false;
                    return false;
                }
                if (decision == CameraToolsCopy::KeepExisting)
                    continue;
            } else if (boost::filesystem::exists(file_dll) &&
                       boost::filesystem::last_write_time(file_dll) == boost::filesystem::last_write_time(file_dll2)) {
                continue;
            }
            boost::filesystem::copy_file(file_dll2, file_dll, boost::filesystem::copy_option::overwrite_if_exists);
        }
        boost::process::child process_source(file_source, file_url2.ToStdWstring(), boost::process::start_dir(tools_dir), 
                                             boost::process::windows::create_no_window, 
                                             boost::process::std_out > intermediate, boost::process::limit_handles);
        boost::process::child process_ffmpeg(file_ffmpeg, configss, boost::process::windows::create_no_window, 
                                             boost::process::std_in < intermediate, boost::process::limit_handles);
#else
        boost::filesystem::permissions(file_source, boost::filesystem::owner_exe | boost::filesystem::add_perms);
        boost::filesystem::permissions(file_ffmpeg, boost::filesystem::owner_exe | boost::filesystem::add_perms);
        boost::process::child process_source(file_source, file_url2.data().AsInternal(), boost::process::start_dir(start_dir), 
                                             boost::process::std_out > intermediate, boost::process::limit_handles);
        boost::process::child process_ffmpeg(file_ffmpeg, configss, boost::process::std_in < intermediate, boost::process::limit_handles);
#endif
        process_source.detach();
        process_ffmpeg.detach();
    } catch (std::exception &e) {
        BOOST_LOG_TRIVIAL(info) << "MediaPlayCtrl failed to start camera stream: " << decode_path(e.what());
        return false;
    }
    return true;
}

bool MediaPlayCtrl::get_stream_url(std::string *url)
{
#ifdef __WIN32__
    HANDLE shm = ::OpenFileMapping(FILE_MAP_READ, FALSE, L"bambu_stream_url");
    if (shm == NULL) return false;
    if (url) {
        char *addr = (char *) MapViewOfFile(shm, FILE_MAP_READ, 0, 0, 0);
        if (addr) {
            *url = addr;
            UnmapViewOfFile(addr);
            url = nullptr;
        }
    }
    CloseHandle(shm);
#else
    std::string file_url = data_dir() + "/cameratools/url.txt";
    key_t key = ::ftok(file_url.c_str(), 1000);
    int shm = ::shmget(key, 1024, 0);
    if (shm == -1) return false;
    struct shmid_ds ds;
    ::shmctl(shm, IPC_STAT, &ds);
    if (ds.shm_nattch == 0) {
        return false;
    }
    if (url) {
        char *addr = (char *) ::shmat(shm, nullptr, 0);
        if (addr != (void*) -1) {
            *url = addr;
            ::shmdt(addr);
            url = nullptr;
        }
    }
#endif
    return url == nullptr;
}

}}

void wxMediaCtrl2::DoSetSize(int x, int y, int width, int height, int sizeFlags)
{
#ifdef __WXMAC__
    wxWindow::DoSetSize(x, y, width, height, sizeFlags);
#else
    wxMediaCtrl::DoSetSize(x, y, width, height, sizeFlags);
#endif
    if (sizeFlags & wxSIZE_USE_EXISTING) return;
    wxSize size = m_video_size;
    int maxHeight = (width * size.GetHeight() + size.GetHeight() - 1) / size.GetWidth();
    if (maxHeight != GetMaxHeight()) {
        // BOOST_LOG_TRIVIAL(info) << "wxMediaCtrl2::DoSetSize: width: " << width << ", height: " << height << ", maxHeight: " << maxHeight;
        SetMaxSize({-1, maxHeight});
        CallAfter([this] {
            if (auto p = GetParent()) {
                p->Layout();
                p->Refresh();
            }
        });
    }
}

