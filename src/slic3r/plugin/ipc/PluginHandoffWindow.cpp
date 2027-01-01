#include "PluginHandoffWindow.hpp"

#include <libslic3r/Config.hpp>

#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <wct.h>

#include <boost/nowide/convert.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <mutex>
#include <random>
#include <thread>
#endif

namespace Slic3r::plugin_ipc {

bool parse_handoff_command(const std::string& utf8, std::vector<std::string>& paths, std::string& why)
{
    paths.clear();
    std::vector<std::string> items;
    if (utf8.empty() || !unescape_strings_cstyle(utf8, items)) {
        why = "not a command line";
        return false;
    }
    std::vector<std::string> out;
    for (std::size_t i = 1; i < items.size(); ++i) { // the first item is the program, as in argv
        const std::string& item = items[i];
        if (item.empty() || item.front() == '-' || item.find("://") != std::string::npos)
            continue;
        if (out.size() == k_handoff_max_files) {
            why = "more than " + std::to_string(k_handoff_max_files) + " files in one message";
            return false;
        }
        out.push_back(item);
    }
    if (out.empty()) {
        why = "no file in the message";
        return false;
    }
    paths = std::move(out);
    return true;
}

#ifdef _WIN32

namespace {

using Clock = std::chrono::steady_clock;

constexpr DWORD k_start_wait_ms   = 5000;
// A released thread shows at once or a moment later; the shorter this is, the less room there is for a
// send that ends by its own time limit just then. Looked at three times at least.
constexpr DWORD k_release_wait_ms = 50;
// After a message from elsewhere, or one that could not be checked, none is taken for this long. A
// sender that gives up (SendMessageTimeout) looks like one that got its answer, and it gives up only
// when it had to wait, which is when such messages came before it.
constexpr DWORD k_distrust_ms = 1000;
constexpr UINT  k_msg_stop        = WM_APP + 1;

enum class WaitState
{
    Sending, // in a send to the window thread
    Other,
    Unknown, // Windows could not say
};

// A thread of this process that was waiting in a send to the window when its message was read.
struct Sender
{
    DWORD  tid      = 0;
    HANDLE thread   = nullptr; // SYNCHRONIZE: tells a thread that has ended from one that cannot be read
    DWORD  switches = 0;       // its context switches then: unchanged while it stays in that same wait
};

WaitState wait_state(HWCT session, DWORD tid, DWORD window_tid, DWORD& switches)
{
    WAITCHAIN_NODE_INFO nodes[WCT_MAX_NODE_COUNT] = {};
    DWORD               count                     = WCT_MAX_NODE_COUNT;
    BOOL                cycle                     = FALSE;
    if (!::GetThreadWaitChain(session, 0, 0 /* this process only */, tid, &count, nodes, &cycle) || count == 0)
        return WaitState::Unknown;
    if (nodes[0].ObjectType != WctThreadType || nodes[0].ObjectStatus == WctStatusNoAccess || nodes[0].ObjectStatus == WctStatusError ||
        nodes[0].ObjectStatus == WctStatusUnknown)
        return WaitState::Unknown;
    switches = nodes[0].ThreadObject.ContextSwitches;
    return count >= 3 && nodes[1].ObjectType == WctSendMessageType && nodes[2].ObjectType == WctThreadType &&
                   nodes[2].ThreadObject.ThreadId == window_tid ?
               WaitState::Sending :
               WaitState::Other;
}

std::vector<Sender> own_senders(HWCT session, DWORD window_tid)
{
    std::vector<Sender> out;
    const HANDLE        snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return out;
    const DWORD   pid = ::GetCurrentProcessId();
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL ok = ::Thread32First(snapshot, &entry); ok; ok = ::Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != pid || entry.th32ThreadID == window_tid)
            continue;
        // Only a thread that uses windows can be in a send. Asking for the others' wait chains costs
        // about 1 ms each in the sandbox and 20 ms outside it, and number libraries have dozens.
        GUITHREADINFO gui{};
        gui.cbSize = sizeof(gui);
        if (!::GetGUIThreadInfo(entry.th32ThreadID, &gui))
            continue;
        Sender s;
        s.tid = entry.th32ThreadID;
        if (wait_state(session, s.tid, window_tid, s.switches) != WaitState::Sending)
            continue;
        s.thread = ::OpenThread(SYNCHRONIZE, FALSE, s.tid);
        out.push_back(s);
    }
    ::CloseHandle(snapshot);
    return out;
}

// Leaves those that are still in that same wait.
void keep_waiting(HWCT session, DWORD window_tid, std::vector<Sender>& senders)
{
    for (auto it = senders.begin(); it != senders.end();) {
        DWORD switches = 0;
        if (wait_state(session, it->tid, window_tid, switches) == WaitState::Sending && switches == it->switches)
            ++it;
        else {
            if (it->thread != nullptr)
                ::CloseHandle(it->thread);
            it = senders.erase(it);
        }
    }
}

// The message has been answered: was one of `senders` let go by that? Only the sender of this message
// is; every other one waits for its own, which this thread has not read yet.
bool one_was_released(HWCT session, DWORD window_tid, const std::vector<Sender>& senders)
{
    const auto deadline = Clock::now() + std::chrono::milliseconds(k_release_wait_ms);
    for (int looks = 1; !senders.empty(); ++looks) {
        for (const Sender& s : senders) {
            if (s.thread != nullptr && ::WaitForSingleObject(s.thread, 0) == WAIT_OBJECT_0)
                return true;
            DWORD switches = 0;
            switch (wait_state(session, s.tid, window_tid, switches)) {
            case WaitState::Other: return true;
            case WaitState::Sending:
                if (switches != s.switches)
                    return true; // released, and already in its next send
                break;
            case WaitState::Unknown: break;
            }
        }
        if (looks >= 3 && Clock::now() >= deadline)
            break;
        ::Sleep(1);
    }
    return false;
}

DWORD random_nonzero()
{
    std::random_device rd;
    for (;;)
        if (const DWORD v = DWORD(rd()); v != 0)
            return v;
}

} // namespace

struct PluginHandoffWindow::Impl
{
    Options      options;
    std::wstring class_name;
    HANDLE       ready = nullptr;
    std::thread  window_thread, delivery_thread;

    // Window thread only, after the start.
    HWCT  session    = nullptr;
    DWORD window_tid = 0;
    Clock::time_point distrust_until{};

    std::mutex              mutex;
    std::condition_variable cv;
    HWND                    hwnd = nullptr;
    std::string             start_error;
    std::deque<std::string> queued;
    Clock::time_point       first_at{}, last_at{};
    // Messages whose check has begun and has ended, in this order; a sender may run again before its
    // check has ended.
    std::uint64_t           checks_begun = 0, checks_ended = 0;
    bool                    delivering = false;
    int                     flushing   = 0;
    bool                    stopping   = false;
    bool                    window_done = false, delivery_done = false;

    ~Impl()
    {
        if (ready != nullptr)
            ::CloseHandle(ready);
    }

    void log(const std::string& text) const
    {
        if (options.log)
            options.log("plugin hand-off: " + text);
    }

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
    {
        if (message == WM_NCCREATE)
            ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                                reinterpret_cast<LONG_PTR>(reinterpret_cast<const CREATESTRUCTW*>(lparam)->lpCreateParams));
        Impl* const self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (message) {
        case WM_COPYDATA:
            if (self == nullptr)
                return FALSE;
            try {
                return self->on_copydata(reinterpret_cast<const COPYDATASTRUCT*>(lparam));
            } catch (const std::exception&) {
                return FALSE;
            }
        case WM_CLOSE: return 0; // other programs may post it; the window goes with the helper
        default: return ::DefWindowProcW(hwnd, message, wparam, lparam);
        }
    }

    LRESULT on_copydata(const COPYDATASTRUCT* data)
    {
        if (data == nullptr || data->dwData != 1 || data->lpData == nullptr || data->cbData < sizeof(wchar_t) ||
            data->cbData % sizeof(wchar_t) != 0 || data->cbData > k_handoff_max_bytes)
            return FALSE;
        // Up to the first NUL, or all of it: some plugins leave the NUL out of the count.
        std::wstring text(data->cbData / sizeof(wchar_t), L'\0');
        std::copy_n(static_cast<const char*>(data->lpData), data->cbData, reinterpret_cast<char*>(text.data()));
        if (const std::size_t nul = text.find(L'\0'); nul != std::wstring::npos)
            text.resize(nul);

        if (!::InSendMessage()) // this thread itself never sends
            return FALSE;
        struct Checking
        {
            Impl& impl;
            explicit Checking(Impl& i) : impl(i)
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                ++impl.checks_begun;
            }
            ~Checking()
            {
                std::lock_guard<std::mutex> lock(impl.mutex);
                ++impl.checks_ended;
                impl.cv.notify_all();
            }
        } in_check{*this};
        std::vector<Sender> senders = own_senders(session, window_tid);
        struct CloseSenders
        {
            std::vector<Sender>& senders;
            ~CloseSenders()
            {
                for (const Sender& s : senders)
                    if (s.thread != nullptr)
                        ::CloseHandle(s.thread);
            }
        } close_senders{senders};
        // The answer, at once as OrcaSlicer gives it. `data` is gone from here on.
        keep_waiting(session, window_tid, senders);
        ::ReplyMessage(TRUE);
        if (!one_was_released(session, window_tid, senders)) {
            distrust_until = Clock::now() + std::chrono::milliseconds(k_distrust_ms);
            log("a message that did not come from this plugin was dropped");
            return TRUE;
        }
        if (Clock::now() < distrust_until) {
            log("a message was dropped: another program has just sent one");
            return TRUE;
        }
        std::vector<std::string> paths;
        std::string              why;
        if (!parse_handoff_command(boost::nowide::narrow(text), paths, why)) {
            log("a message was dropped: " + why);
            return TRUE;
        }
        std::lock_guard<std::mutex> lock(mutex);
        if (stopping)
            return TRUE;
        if (queued.size() + paths.size() > k_handoff_max_queued) {
            log("a message was dropped: too many files are waiting");
            return TRUE;
        }
        last_at = Clock::now();
        if (queued.empty())
            first_at = last_at;
        queued.insert(queued.end(), paths.begin(), paths.end());
        cv.notify_all();
        return TRUE;
    }

    // Also runs after a failure, so nothing waits for a window that never came.
    void finish_window()
    {
        if (session != nullptr)
            ::CloseThreadWaitChainSession(session);
        session = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            hwnd        = nullptr;
            window_done = true;
        }
        cv.notify_all();
        ::SetEvent(ready);
    }

    void run_window()
    {
        const auto fail = [this](const char* what) {
            const DWORD                 error = ::GetLastError();
            std::lock_guard<std::mutex> lock(mutex);
            start_error = std::string(what) + " failed (error " + std::to_string(error) + ")";
        };
        window_tid                 = ::GetCurrentThreadId();
        const HINSTANCE instance   = ::GetModuleHandleW(nullptr);
        HWND            window     = nullptr;
        bool            registered = false;
        // Without the wait chains no sender can be checked: then no window.
        session = ::OpenThreadWaitChainSession(0, nullptr);
        if (session == nullptr)
            fail("OpenThreadWaitChainSession");
        else {
            WNDCLASSW wc{};
            wc.lpfnWndProc   = &Impl::window_proc;
            wc.hInstance     = instance;
            wc.lpszClassName = class_name.c_str();
            registered       = ::RegisterClassW(&wc) != 0;
            if (!registered)
                fail("RegisterClassW");
        }
        if (registered) {
            // A top-level window (EnumWindows does not list message-only ones), never shown.
            window = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, class_name.c_str(), L"OrcaSlicer plugin hand-off", WS_POPUP, 0, 0,
                                       0, 0, nullptr, nullptr, instance, this);
            if (window == nullptr)
                fail("CreateWindowExW");
        }
        if (window != nullptr) {
            // OrcaSlicer's main window carries the hash of its instance here; plugins look only
            // whether there is one. Random, so no second start takes this window for its instance.
            const bool marked = ::SetPropW(window, L"Instance_Hash_Minor", reinterpret_cast<HANDLE>(ULONG_PTR(random_nonzero()))) &&
                                ::SetPropW(window, L"Instance_Hash_Major", reinterpret_cast<HANDLE>(ULONG_PTR(random_nonzero())));
            if (!marked)
                fail("SetPropW");
            else {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    hwnd = window;
                }
                ::SetEvent(ready);
                MSG message;
                while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
                    if (message.hwnd == nullptr && message.message == k_msg_stop)
                        break;
                    ::DispatchMessageW(&message);
                }
            }
            ::RemovePropW(window, L"Instance_Hash_Minor");
            ::RemovePropW(window, L"Instance_Hash_Major");
            ::DestroyWindow(window);
        }
        if (registered)
            ::UnregisterClassW(class_name.c_str(), instance);
        finish_window();
    }

    void run_delivery()
    {
        std::unique_lock<std::mutex> lock(mutex);
        for (;;) {
            cv.wait(lock, [this] { return stopping || !queued.empty(); });
            // A little time for the next file of the same export, unless somebody waits for this one.
            while (!stopping && flushing == 0) {
                const auto latest = first_at + std::chrono::milliseconds(options.max_wait_ms);
                const auto due    = checks_begun != checks_ended ? latest : // the next one may be this plugin's
                                                                   std::min(last_at + std::chrono::milliseconds(options.quiet_ms), latest);
                if (Clock::now() >= due)
                    break;
                cv.wait_until(lock, due);
            }
            if (stopping)
                break;
            const std::size_t        n = std::min(queued.size(), k_handoff_max_files);
            std::vector<std::string> batch(queued.begin(), queued.begin() + n);
            queued.erase(queued.begin(), queued.begin() + n);
            delivering = true;
            lock.unlock();
            try {
                log("handing over " + std::to_string(batch.size()) + " file(s)");
                if (options.deliver)
                    options.deliver(batch);
            } catch (const std::exception& ex) {
                log(std::string("not added: ") + ex.what());
            }
            lock.lock();
            delivering = false;
            cv.notify_all();
        }
        queued.clear();
        delivery_done = true;
        cv.notify_all();
    }
};

PluginHandoffWindow::PluginHandoffWindow() = default;

PluginHandoffWindow::~PluginHandoffWindow()
{
    request_stop();
    join();
}

bool PluginHandoffWindow::start(Options options, std::string& error)
{
    if (m_impl) {
        error = "already started";
        return false;
    }
    auto impl        = std::make_shared<Impl>();
    impl->options    = std::move(options);
    impl->class_name = boost::nowide::widen(impl->options.class_name);
    impl->ready      = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (impl->ready == nullptr) {
        error = "CreateEventW failed";
        return false;
    }
    // The threads keep the state alive: join() may have to leave one behind.
    impl->window_thread = std::thread([impl] { impl->run_window(); });
    const bool in_time  = ::WaitForSingleObject(impl->ready, k_start_wait_ms) == WAIT_OBJECT_0;
    m_impl              = impl;
    {
        std::lock_guard<std::mutex> lock(impl->mutex);
        if (impl->hwnd == nullptr)
            error = in_time ? impl->start_error : "the window did not come up in time";
    }
    if (!error.empty()) {
        request_stop();
        join();
        m_impl.reset();
        return false;
    }
    impl->delivery_thread = std::thread([impl] { impl->run_delivery(); });
    return true;
}

void PluginHandoffWindow::flush()
{
    if (!m_impl)
        return;
    Impl&                        impl = *m_impl;
    std::unique_lock<std::mutex> lock(impl.mutex);
    ++impl.flushing;
    impl.cv.notify_all();
    // Only what was sent before: another program's messages must not hold this up.
    const std::uint64_t begun = impl.checks_begun;
    impl.cv.wait(lock, [&impl, begun] { return impl.stopping || (impl.checks_ended >= begun && impl.queued.empty() && !impl.delivering); });
    --impl.flushing;
}

void PluginHandoffWindow::request_stop()
{
    if (!m_impl)
        return;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->stopping = true;
    }
    m_impl->cv.notify_all();
    if (m_impl->window_tid != 0)
        ::PostThreadMessageW(m_impl->window_tid, k_msg_stop, 0, 0);
}

void PluginHandoffWindow::join()
{
    if (!m_impl)
        return;
    Impl& impl = *m_impl;
    bool  window_done = false, delivery_done = false;
    {
        std::unique_lock<std::mutex> lock(impl.mutex);
        const bool                   delivers = impl.delivery_thread.joinable();
        impl.cv.wait_for(lock, std::chrono::seconds(2), [&] { return impl.window_done && (!delivers || impl.delivery_done); });
        window_done   = impl.window_done;
        delivery_done = impl.delivery_done;
    }
    // The process ends next: never hang its end on a thread that is stuck.
    const auto end = [](std::thread& t, bool done) {
        if (t.joinable())
            done ? t.join() : t.detach();
    };
    end(impl.window_thread, window_done);
    end(impl.delivery_thread, delivery_done);
}

void* PluginHandoffWindow::native_handle() const
{
    if (!m_impl)
        return nullptr;
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->hwnd;
}

#else // other systems: OrcaSlicer takes files there by D-Bus or a distributed notification (not covered)

struct PluginHandoffWindow::Impl
{
};

PluginHandoffWindow::PluginHandoffWindow()  = default;
PluginHandoffWindow::~PluginHandoffWindow() = default;

bool PluginHandoffWindow::start(Options, std::string& error)
{
    error = "only on Windows";
    return false;
}
void  PluginHandoffWindow::flush() {}
void  PluginHandoffWindow::request_stop() {}
void  PluginHandoffWindow::join() {}
void* PluginHandoffWindow::native_handle() const { return nullptr; }

#endif

} // namespace Slic3r::plugin_ipc
