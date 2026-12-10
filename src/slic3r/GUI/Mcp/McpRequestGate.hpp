#pragma once

// MCP port (OrcaSlicer #17819), EdgeSlicer's own: the gate between the HTTP request threads and what they call.
//
// A request thread can outlive the server it came from, and the object it calls (the protocol, and through it the
// runtime and the core) is owned by the application. The thread therefore takes the object from this gate and gives
// it back when it has returned; shut() stops handing it out, and wait_idle() tells the owner when no thread is
// inside it any more, which is the earliest moment the object may be destroyed.

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace Slic3r { namespace GUI { namespace Mcp {

template<class T> class McpRequestGate
{
public:
    // What requests are handed from now on; nullptr hands out nothing (the same as shut()).
    void set(T* target)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_target = target;
    }

    // From now on enter() returns nullptr. Requests already inside are not interrupted.
    void shut() { set(nullptr); }

    // The target, counted as in use until leave(); nullptr when the gate is shut (then do not call leave()).
    T* enter()
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_target != nullptr)
            ++m_active;
        return m_target;
    }

    void leave()
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            --m_active;
        }
        m_cv.notify_all();
    }

    // Shuts the gate and waits until no request is inside; false when one still is after `timeout`.
    bool wait_idle(std::chrono::milliseconds timeout)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        m_target = nullptr;
        return m_cv.wait_for(lock, timeout, [this] { return m_active == 0; });
    }

    int active() const
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_active;
    }

    // enter() now, leave() at the end of the scope.
    class Pass
    {
    public:
        explicit Pass(McpRequestGate& gate) : m_gate(gate), m_target(gate.enter()) {}
        ~Pass()
        {
            if (m_target != nullptr)
                m_gate.leave();
        }
        Pass(const Pass&)            = delete;
        Pass& operator=(const Pass&) = delete;
        T* get() const { return m_target; }

    private:
        McpRequestGate& m_gate;
        T*              m_target;
    };

private:
    mutable std::mutex      m_mutex;
    std::condition_variable m_cv;
    T*                      m_target = nullptr;
    int                     m_active = 0;
};

}}} // namespace Slic3r::GUI::Mcp
