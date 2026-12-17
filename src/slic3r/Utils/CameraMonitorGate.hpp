#pragma once

// Stops a U1 camera monitor nobody can see (Snapmaker Device page, camera.start_monitor).
//
// The Device page's live view asks the printer for camera.start_monitor; the printer stops a
// monitor by itself after a few minutes unless it is asked again, and the page asks again every
// 5 minutes for as long as its player is "playing" - also while the Device tab is hidden (the page
// is told "inactive" but keeps its player running). On 2026-12-07/08 one live view started during a
// print ran for about 9 hours behind a hidden tab, 4.5 of them after the print had finished: the
// printer wrote and deleted its monitor image about 2.7 times a second and sent a
// notify_filelist_changed for each (about 20,000 an hour) to every client, until the owner closed
// the view. The printer's screen showed "System Anomaly" 0003-0522 that morning, which Snapmaker
// puts down to accumulated server messages (the link is likely, not proven).
//
// The gate, per process:
//   - while the Device tab is shown, or hidden for less than hidden_grace_ms, nothing changes;
//   - once it has been hidden that long, a monitor this process started is stopped once
//     (due_stop), and the page's renewals are answered here instead of reaching the printer
//     (allow_start false);
//   - when the tab is shown again, the page's next start goes through at once.
//
// Plain logic with an injected clock, so it can be tested without a printer.

#include <chrono>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace Slic3r {
namespace CameraMonitorGate {

struct Timing
{
    long long hidden_grace_ms { 120000 }; // hidden this long = the live view is not being watched
};

class Gate
{
public:
    explicit Gate(Timing timing = {}) : m_timing(timing) {}

    // The Device tab was shown (true) or left (false).
    void set_page_visible(bool visible, long long now);
    bool page_visible() const;
    // The page asks for camera.start_monitor: true = send it, false = answer it here.
    bool allow_start(long long now) const;
    // A camera.start_monitor / camera.stop_monitor for `domain` went to the printer.
    void note_started(const std::string& domain);
    void note_stopped(const std::string& domain);
    // The monitors to stop now (the tab hidden past the grace while they run). They count as
    // stopped from here on.
    std::vector<std::string> due_stop(long long now);
    // How long the tab has been hidden, 0 while shown.
    long long hidden_for(long long now) const;

private:
    bool hidden_long_locked(long long now) const;

    Timing                m_timing;
    mutable std::mutex    m_mtx;
    bool                  m_visible { true }; // unknown at start: nothing is held back
    long long             m_hidden_since { 0 };
    std::set<std::string> m_running;
};

// The app's gate (one Device page per process) and its clock.
Gate&     app_gate();
long long now_ms();

} // namespace CameraMonitorGate
} // namespace Slic3r
