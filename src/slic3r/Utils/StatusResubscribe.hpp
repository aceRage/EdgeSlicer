#pragma once

// Keeps the Device page's printer status stream alive (U1 / Moonraker over MQTT or the U1
// local-first WebSocket route).
//
// The Snapmaker Device page subscribes its printer objects once. After that the only thing
// that refreshes temperatures, progress and layers is the notify_status_update stream. The page
// never subscribes again while its heartbeats succeed, and any incoming notification counts as a
// successful heartbeat. So if the printer stops sending status while request/response and
// notifications still work, the page freezes on its last snapshot and nothing notices. This can
// happen when Moonraker drops its subscriptions on a Klippy restart, when an MQTT session is
// silently re-established, or for reasons we cannot see from here.
//
// The Resubscriber remembers the page's last printer.objects.subscribe and
// printer.objects.setSubscribeFilter requests. It sends them again:
//   - on notify_klippy_ready (Moonraker expects clients to re-subscribe then);
//   - when no status has arrived for a while (the stall, see Timing) while a subscription exists;
//   - when asked (the Device tab is shown again, the MQTT session reconnected).
// The subscribe answer carries the full status; it goes back to the page as one
// notify_status_update, so the page gets a full snapshot at once.
//
// Plain logic behind a Transport, so it can be tested without a broker or a printer.

#include <nlohmann/json.hpp>

#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {
namespace StatusResubscribe {

// How long a silence counts as a stall. Moonraker only sends status when something changes: a
// printing U1 sends several a second, an idle one a few a minute with gaps well over 30 s. The
// first keep-alive replayed its subscription after every such idle gap (up to 90 full-status
// subscribes an hour on an idle printer), so the stall now depends on what the stream did before:
//   - busy (busy_count statuses within busy_window_ms just before it went silent): stall_ms;
//   - quiet: quiet_stall_ms;
//   - each stall replay in a row with no busy stream in between doubles the wait, up to
//     stall_max_ms. A busy stream starts over at stall_ms.
// Klippy ready and asked-for refreshes (Device tab shown, reconnect) are not stalls: unchanged.
struct Timing
{
    long long stall_ms { 30000 };          // a busy stream silent this long = replay
    long long quiet_stall_ms { 300000 };   // a quiet stream silent this long = replay
    long long stall_max_ms { 600000 };     // the longest wait between stall replays
    long long busy_window_ms { 10000 };    // busy_count statuses within this = a busy stream
    int       busy_count { 5 };
    long long refresh_min_gap_ms { 3000 }; // an asked-for refresh this soon after a replay waits
};

// printer.objects.subscribe or printer.objects.setSubscribeFilter.
bool is_subscribe_method(const std::string& method);

// The answer to printer.objects.subscribe (a JSON-RPC answer with "result", or the bare result)
// as the notify_status_update the page understands; null when it carries no status.
nlohmann::json status_notification_from_answer(const nlohmann::json& answer);

class Transport
{
public:
    virtual ~Transport() = default;
    // Send a JSON-RPC request ({"method", "params"}; the transport adds jsonrpc and id).
    // on_result gets the answer (with "result" or "error"), or null when none came.
    virtual bool send(const nlohmann::json& request, std::function<void(const nlohmann::json& answer)> on_result) = 0;
    // Give the page a status message, as if the printer had sent it.
    virtual void push_status(const nlohmann::json& notify_status_update) = 0;
};

// A Transport made of two functions (Moonraker_Mqtt builds one per tick).
class FunctionTransport : public Transport
{
public:
    using SendFn = std::function<bool(const nlohmann::json&, std::function<void(const nlohmann::json&)>)>;
    using PushFn = std::function<void(const nlohmann::json&)>;
    FunctionTransport(SendFn send_fn, PushFn push_fn) : m_send(std::move(send_fn)), m_push(std::move(push_fn)) {}
    bool send(const nlohmann::json& request, std::function<void(const nlohmann::json&)> on_result) override
    {
        return m_send ? m_send(request, std::move(on_result)) : false;
    }
    void push_status(const nlohmann::json& note) override
    {
        if (m_push)
            m_push(note);
    }

private:
    SendFn m_send;
    PushFn m_push;
};

class Resubscriber
{
public:
    explicit Resubscriber(Timing timing = {}) : m_timing(timing) {}

    // A request on its way to the printer: subscribe / filter requests are remembered.
    void note_request(const nlohmann::json& request, long long now);
    // A notify_status_update reached the page.
    void note_status(long long now);
    // Any other notification; notify_klippy_ready asks for a replay.
    void note_notification(const std::string& method, long long now);
    // Replay at the next tick (Device tab shown, session reconnected). `why` goes to the log.
    void request_refresh(const std::string& why);
    // The connection is gone: forget the remembered requests.
    void forget();

    bool has_subscription() const;
    // Why a replay is due now, or "" when none is.
    std::string due(long long now) const;
    // How long a silence must last now before it counts as a stall (tests, logs).
    long long stall_wait() const;
    // Replay when due and connected. Returns the reason, or "" when nothing was sent.
    // The transport is kept alive by the answer callbacks until they have run.
    std::string tick(long long now, bool connected, const std::shared_ptr<Transport>& transport);

private:
    std::string due_locked(long long now) const;

    Timing             m_timing;
    mutable std::mutex m_mtx;
    nlohmann::json     m_subscribe;      // last printer.objects.subscribe {method, params}
    nlohmann::json     m_filter;         // last printer.objects.setSubscribeFilter
    long long          m_last_seen { 0 }; // last status, replay or first subscription
    long long          m_last_replay { -1 };
    std::deque<long long> m_recent;           // the last busy_count status times
    bool               m_busy { false };      // the stream was busy when it last sent status
    int                m_stall_replays { 0 }; // stall replays in a row with no busy stream

    long long stall_wait_locked() const;
    std::string        m_pending;        // a replay asked for (klippy ready, refresh)
};

} // namespace StatusResubscribe
} // namespace Slic3r
