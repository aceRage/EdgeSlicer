#include "StatusResubscribe.hpp"

#include <algorithm>

namespace Slic3r {
namespace StatusResubscribe {

using nlohmann::json;

bool is_subscribe_method(const std::string& method)
{
    return method == "printer.objects.subscribe" || method == "printer.objects.setSubscribeFilter";
}

json status_notification_from_answer(const json& answer)
{
    if (!answer.is_object())
        return nullptr;
    const json* result = &answer;
    if (answer.contains("result"))
        result = &answer["result"];
    else if (answer.contains("data")) // Moonraker_Mqtt's own answer shape
        result = &answer["data"];
    if (!result->is_object() || !result->contains("status") || !(*result)["status"].is_object())
        return nullptr;
    json params = json::array({ (*result)["status"] });
    if (result->contains("eventtime") && (*result)["eventtime"].is_number())
        params.push_back((*result)["eventtime"]);
    return json({ { "jsonrpc", "2.0" }, { "method", "notify_status_update" }, { "params", params } });
}

void Resubscriber::note_request(const json& request, long long now)
{
    if (!request.is_object() || !request.contains("method") || !request["method"].is_string())
        return;
    const std::string method = request["method"].get<std::string>();
    if (!is_subscribe_method(method))
        return;
    json kept = { { "method", method } };
    if (request.contains("params"))
        kept["params"] = request["params"];
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_subscribe.is_null() && m_filter.is_null())
        m_last_seen = now; // the stall clock starts with the first subscription
    (method == "printer.objects.subscribe" ? m_subscribe : m_filter) = std::move(kept);
}

void Resubscriber::note_status(long long now)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    if (now > m_last_seen)
        m_last_seen = now;
    m_recent.push_back(now);
    while ((int) m_recent.size() > (std::max)(1, m_timing.busy_count))
        m_recent.pop_front();
    const bool busy_now = (int) m_recent.size() >= m_timing.busy_count &&
                          m_recent.back() - m_recent.front() <= m_timing.busy_window_ms;
    if (busy_now) {
        // A busy stream (printing): a silence is suspicious again after stall_ms.
        m_busy          = true;
        m_stall_replays = 0;
    } else if (m_stall_replays == 0) {
        // Sparse status with no stall run going (the print ended, an idle printer). A replay's own
        // snapshot during a stall run does not count: it says nothing about the stream.
        m_busy = false;
    }
}

void Resubscriber::note_notification(const std::string& method, long long)
{
    if (method != "notify_klippy_ready")
        return;
    std::lock_guard<std::mutex> lk(m_mtx);
    m_pending = "Klippy ready";
}

void Resubscriber::request_refresh(const std::string& why)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    if (m_pending.empty())
        m_pending = why.empty() ? std::string("refresh") : why;
}

void Resubscriber::forget()
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_subscribe   = nullptr;
    m_filter      = nullptr;
    m_pending.clear();
    m_last_seen     = 0;
    m_last_replay   = -1;
    m_recent.clear();
    m_busy          = false;
    m_stall_replays = 0;
}

bool Resubscriber::has_subscription() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return !m_subscribe.is_null() || !m_filter.is_null();
}

std::string Resubscriber::due_locked(long long now) const
{
    if (m_subscribe.is_null() && m_filter.is_null())
        return {};
    if (!m_pending.empty()) {
        if (m_pending == "Klippy ready" || m_last_replay < 0 || now - m_last_replay >= m_timing.refresh_min_gap_ms)
            return m_pending;
        return {};
    }
    if (now - m_last_seen >= stall_wait_locked())
        return "no status for " + std::to_string((now - m_last_seen) / 1000) + " s";
    return {};
}

long long Resubscriber::stall_wait_locked() const
{
    long long wait = m_busy ? m_timing.stall_ms : m_timing.quiet_stall_ms;
    for (int i = 0; i < m_stall_replays && wait < m_timing.stall_max_ms; ++i)
        wait *= 2;
    return (std::min)(wait, (std::max)(m_timing.stall_max_ms, m_timing.stall_ms));
}

long long Resubscriber::stall_wait() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return stall_wait_locked();
}

std::string Resubscriber::due(long long now) const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return due_locked(now);
}

std::string Resubscriber::tick(long long now, bool connected, const std::shared_ptr<Transport>& transport)
{
    if (!connected || !transport)
        return {};
    std::string why;
    json        subscribe, filter;
    {
        std::lock_guard<std::mutex> lk(m_mtx);
        why = due_locked(now);
        if (why.empty())
            return {};
        if (m_pending.empty())
            ++m_stall_replays; // a stall, not an asked-for replay: the next one waits longer
        m_pending.clear();
        m_last_replay = now;
        m_last_seen   = now; // the next stall is measured from this replay
        subscribe     = m_subscribe;
        filter        = m_filter;
    }
    // The subscribe first (its answer is the full snapshot), then the filter the page set on it.
    if (!subscribe.is_null()) {
        transport->send(subscribe, [transport](const json& answer) {
            const json note = status_notification_from_answer(answer);
            if (!note.is_null())
                transport->push_status(note);
        });
    }
    if (!filter.is_null()) {
        transport->send(filter, [transport, subscribed = !subscribe.is_null()](const json& answer) {
            if (subscribed)
                return;
            // Only a filter was seen: on Moonraker_Mqtt it is the subscribe, and its answer the snapshot.
            const json note = status_notification_from_answer(answer);
            if (!note.is_null())
                transport->push_status(note);
        });
    }
    return why;
}

} // namespace StatusResubscribe
} // namespace Slic3r
