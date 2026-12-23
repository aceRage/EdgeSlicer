#include "CameraMonitorGate.hpp"

namespace Slic3r {
namespace CameraMonitorGate {

void Gate::set_page_visible(bool visible, long long now)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    if (visible == m_visible)
        return;
    m_visible      = visible;
    m_hidden_since = visible ? 0 : now;
}

bool Gate::page_visible() const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_visible;
}

bool Gate::hidden_long_locked(long long now) const
{
    return !m_visible && now - m_hidden_since >= m_timing.hidden_grace_ms;
}

bool Gate::allow_start(long long now) const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return !hidden_long_locked(now);
}

void Gate::note_started(const std::string& domain)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_running.insert(domain);
}

void Gate::note_stopped(const std::string& domain)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    m_running.erase(domain);
}

std::vector<std::string> Gate::due_stop(long long now)
{
    std::lock_guard<std::mutex> lk(m_mtx);
    if (!hidden_long_locked(now) || m_running.empty())
        return {};
    std::vector<std::string> out(m_running.begin(), m_running.end());
    m_running.clear();
    return out;
}

long long Gate::hidden_for(long long now) const
{
    std::lock_guard<std::mutex> lk(m_mtx);
    return m_visible ? 0 : now - m_hidden_since;
}

Gate& app_gate()
{
    static Gate gate;
    return gate;
}

long long now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace CameraMonitorGate
} // namespace Slic3r
