#pragma once

// Many OrcaSlicer plugins give a finished model to the slicer as a second OrcaSlicer start does: they
// look for a top-level window of their own process (class wxWindowNR, window properties
// Instance_Hash_Minor / Instance_Hash_Major) and send it WM_COPYDATA with a command line. In
// EdgeSlicer plugins run in edge-plugin-host, which had no such window. This is that window: hidden,
// never shown, in the helper process (Windows only). What it gets goes to EdgeSlicer as an ordinary
// host.plater.import_files call, which checks the files, asks the user and loads them.
//
// Nothing here is trusted by EdgeSlicer: the helper only names files, as with import_files itself.
//
// Who may send: only a thread of this process. Windows does not tell a window who sent a message
// (the hooks that claim to say so answer "yes" for every other thread, of any process), so the
// window checks it itself: before it answers, a thread of this process must be waiting in a send to
// this window, and after it has answered that thread must have been released. Another program's
// message releases only that program. A message that cannot be checked is dropped, and so is every
// message in the second after one from elsewhere: while another program sends all the time, this window
// takes nothing.

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r::plugin_ipc {

// Limits on one message; EdgeSlicer applies its own on the call again.
inline constexpr std::size_t k_handoff_max_bytes  = 512 * 1024; // the whole command line, UTF-16
inline constexpr std::size_t k_handoff_max_files  = 32;         // files in one message and in one call
inline constexpr std::size_t k_handoff_max_queued = 64;         // files waiting for the next call

// The command line of a second start, as InstanceCheck / GUI_App read it: items separated by ';',
// quoted and escaped or plain; the first one is the program. Options and links are left out (a link is
// never opened or fetched from here). False with `why` when the text is no such command line or names
// no file or too many.
bool parse_handoff_command(const std::string& utf8, std::vector<std::string>& paths, std::string& why);

class PluginHandoffWindow
{
public:
    struct Options
    {
        // The class a wxWidgets main window has. Tests use a name of their own: the test program has
        // wxWidgets in it, which registers the real one.
        std::string class_name = "wxWindowNR";
        // Files that arrive within quiet_ms of each other go into one call, so a plugin that sends
        // three files one by one gets one question, not one question and two refusals.
        int quiet_ms    = 400;
        int max_wait_ms = 2000;
        // Hands the files over (the helper: call_host import_files). Runs on a thread of this class,
        // may block as long as the user takes.
        std::function<void(const std::vector<std::string>&)> deliver;
        std::function<void(const std::string&)>              log;
    };

    PluginHandoffWindow();
    ~PluginHandoffWindow();
    PluginHandoffWindow(const PluginHandoffWindow&)            = delete;
    PluginHandoffWindow& operator=(const PluginHandoffWindow&) = delete;

    // False with `error` where there is no such window (not Windows) or it could not be made. The
    // helper then runs on without it.
    bool start(Options options, std::string& error);
    // Returns when every file sent so far has been handed over (the user has answered).
    void flush();
    // No message is taken from here on and nothing that still waits is handed over. Does not wait for
    // a call in progress.
    void request_stop();
    // After request_stop(), once a call in progress can end (the channel is closed).
    void join();

    void* native_handle() const; // HWND; nullptr when not running

private:
    struct Impl;
    std::shared_ptr<Impl> m_impl;
};

} // namespace Slic3r::plugin_ipc
