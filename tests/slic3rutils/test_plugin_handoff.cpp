// Plugins that hand a model to the slicer in OrcaSlicer's own ways: a message to its window, or a start
// of its program with the file. Covered: the command line in the message, the helper's hidden window
// (who may send, what is taken, one call for files that come together), files outside the storage folder
// (grants, the mode without the sandbox, hostile paths), one rate limit for all routes, a plugin that is
// switched off, and both routes end to end through a real edge-plugin-host. The user interface is a
// fake; the plugins here are written for these tests and only imitate what real ones do.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostBindings.hpp>
#include <slic3r/plugin/ipc/PluginHandoffWindow.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace pi = Slic3r::plugin_import;
using json   = nlohmann::json;
using plugin_ipc::PluginHandoffWindow;
using Strings = std::vector<std::string>;

namespace {

void write_bytes(const fs::path& p, const std::string& bytes)
{
    fs::create_directories(p.parent_path());
    boost::nowide::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string stl_bytes()
{
    std::string s(80, 'h');
    s += std::string("\x01\x00\x00\x00", 4);
    return s + std::string(50, 'a');
}

struct ScopedImportsRoot
{
    ScopedTemporaryDir tmp;
    explicit ScopedImportsRoot(const std::string& tag) : tmp("handoff-" + tag) { pi::set_imports_root_for_testing(tmp.path() / "PluginImports"); }
    ~ScopedImportsRoot() { pi::set_imports_root_for_testing({}); }
};

// Stands in for the question, the window checks, the load and the notification.
struct FakeUi : pi::ImportUi
{
    std::mutex       mutex;
    pi::UiState      st;
    pi::DialogAnswer answer;
    int              asks = 0, loads = 0;
    Strings          asked_names, asked_plugins, loaded_names, failures;

    FakeUi()
    {
        st.has_plater   = true;
        st.window_shown = true;
    }
    pi::UiState      state() override { return st; }
    pi::DialogAnswer ask(const pi::DialogRequest& r) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++asks;
        asked_plugins.push_back(r.plugin_name);
        for (const pi::StagedFile& f : r.files)
            asked_names.push_back(f.source_name);
        return answer;
    }
    bool load(const pi::LoadRequest& r, std::string&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        ++loads;
        for (const fs::path& f : r.files)
            loaded_names.push_back(f.filename().string());
        return true;
    }
    bool project_has_object_settings(const fs::path&) override { return false; }
    void report_failure(const std::string& plugin, const std::string& reason) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        failures.push_back(plugin + ": " + reason);
    }
};

struct ImportFixture
{
    ScopedDataDir     data;
    ScopedImportsRoot imports;
    FakeUi            ui;

    explicit ImportFixture(const std::string& tag) : data("handoff-" + tag), imports(tag)
    {
        pi::set_import_ui_for_testing(&ui);
        pi::set_modal_wait_for_testing(std::chrono::milliseconds(0));
        pi::ImportGate::instance().reset_for_testing();
    }
    ~ImportFixture()
    {
        pi::set_import_ui_for_testing(nullptr);
        pi::set_modal_wait_for_testing(std::chrono::milliseconds(60000));
        pi::set_limits_for_testing(nullptr);
        pi::ImportGate::instance().reset_for_testing();
    }
};

// A junction on Windows (no right needed), a symbolic link elsewhere.
bool make_directory_link(const fs::path& target, const fs::path& link)
{
    boost::system::error_code ec;
#ifdef _WIN32
    const std::string cmd = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    return std::system(cmd.c_str()) == 0 && fs::exists(link, ec);
#else
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}

bool inside(const fs::path& root, const fs::path& p)
{
    boost::system::error_code ec;
    const std::string r = fs::weakly_canonical(root, ec).string(), s = fs::weakly_canonical(p, ec).string();
    return s.size() > r.size() && s.compare(0, r.size(), r) == 0;
}

} // namespace

TEST_CASE("Plugin hand-off: the command line in a message", "[PluginHandoff]")
{
    Strings     paths;
    std::string why;
    const auto  parse = [&](const std::string& text) { return plugin_ipc::parse_handoff_command(text, paths, why); };

    CHECK(parse(R"("orca-slicer";"C:\\a\\x.stl")"));
    CHECK(paths == Strings{R"(C:\a\x.stl)"});
    CHECK(parse(R"(orca-slicer;C:\a b\x.stl)")); // not escaped: some plugins send it like this
    CHECK(paths == Strings{R"(C:\a b\x.stl)"});
    CHECK(parse(R"("x";"C:\\a.stl";"C:\\b;c.3mf")"));
    CHECK(paths == Strings{R"(C:\a.stl)", R"(C:\b;c.3mf)"});

    // The first item is the program, whatever it says; options and links are never files.
    CHECK_FALSE(parse(R"("C:\\only.stl")"));
    CHECK_FALSE(parse(R"(orca-slicer;--datadir;https://example.com/x.stl;orcaslicer://open?file=x)"));
    CHECK(paths.empty());
    CHECK(parse(R"(orca-slicer;--single-instance;C:\a.stl)"));
    CHECK(paths == Strings{R"(C:\a.stl)"});

    CHECK_FALSE(parse(""));
    CHECK_FALSE(parse(R"("open quote)"));
    CHECK_FALSE(parse(R"("a" b)"));
    std::string many = "orca-slicer";
    for (std::size_t i = 0; i < plugin_ipc::k_handoff_max_files; ++i)
        many += ";C:/f" + std::to_string(i) + ".stl";
    CHECK(parse(many));
    CHECK(paths.size() == plugin_ipc::k_handoff_max_files);
    CHECK_FALSE(parse(many + ";C:/one_more.stl"));
    CHECK(paths.empty());
}

#ifdef _WIN32
namespace {

std::wstring command_for(const std::string& path) { return L"orca-slicer;" + boost::nowide::widen(path); }

// What a plugin does through ctypes. mode 0: SendMessage; 1: SendMessageTimeout without a result.
LRESULT send_copydata(HWND hwnd, const void* bytes, std::size_t size, ULONG_PTR id = 1, int mode = 0)
{
    COPYDATASTRUCT data{id, DWORD(size), const_cast<void*>(bytes)};
    if (mode == 1)
        return ::SendMessageTimeoutW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, 30000, nullptr);
    return ::SendMessageW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data));
}

LRESULT send_text(HWND hwnd, const std::wstring& text, int mode = 0)
{
    return send_copydata(hwnd, text.c_str(), (text.size() + 1) * sizeof(wchar_t), 1, mode);
}

struct Delivered
{
    std::mutex              mutex;
    std::condition_variable cv;
    std::vector<Strings>    calls;

    PluginHandoffWindow::Options options(int quiet_ms)
    {
        PluginHandoffWindow::Options o;
        o.class_name  = "EdgeHandoffTest";
        o.quiet_ms    = quiet_ms;
        o.max_wait_ms = 5 * quiet_ms;
        o.deliver     = [this](const Strings& paths) {
            std::lock_guard<std::mutex> lock(mutex);
            calls.push_back(paths);
            cv.notify_all();
        };
        return o;
    }
    Strings all()
    {
        std::lock_guard<std::mutex> lock(mutex);
        Strings                     out;
        for (const Strings& c : calls)
            out.insert(out.end(), c.begin(), c.end());
        return out;
    }
    std::size_t count()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return calls.size();
    }
};

struct WindowSearch
{
    DWORD             pid;
    std::wstring      class_name;
    bool              any_marks;
    std::vector<HWND> found;
};

// The search the plugins do: every top-level window, own process, class, both marks. From another
// process the marks of a helper's window cannot be read (its job has names of its own): any_marks.
std::vector<HWND> find_windows(DWORD pid, const std::wstring& class_name, bool any_marks = false)
{
    WindowSearch search{pid, class_name, any_marks, {}};
    ::EnumWindows(
        [](HWND hwnd, LPARAM param) -> BOOL {
            auto& s     = *reinterpret_cast<WindowSearch*>(param);
            DWORD owner = 0;
            ::GetWindowThreadProcessId(hwnd, &owner);
            wchar_t name[64] = {};
            ::GetClassNameW(hwnd, name, 64);
            if (owner == s.pid && s.class_name == name &&
                (s.any_marks || (::GetPropW(hwnd, L"Instance_Hash_Minor") != nullptr && ::GetPropW(hwnd, L"Instance_Hash_Major") != nullptr)))
                s.found.push_back(hwnd);
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.found;
}

} // namespace

TEST_CASE("Plugin hand-off: the window is found as OrcaSlicer's is, stays hidden and takes the plugins' messages", "[PluginHandoff][windows]")
{
    Delivered           delivered;
    PluginHandoffWindow window;
    std::string         error;
    REQUIRE(window.start(delivered.options(100), error));
    const std::vector<HWND> found = find_windows(::GetCurrentProcessId(), L"EdgeHandoffTest");
    REQUIRE(found.size() == 1);
    const HWND hwnd = found.front();
    CHECK(hwnd == window.native_handle());
    CHECK_FALSE(::IsWindowVisible(hwnd));

    CHECK(send_text(hwnd, LR"("orca-slicer";"C:\\a\\quoted.stl")") != 0);
    CHECK(send_text(hwnd, command_for(R"(C:\a\plain.stl)"), 1) != 0);
    // From a thread that ends right after the send.
    std::thread([hwnd] { send_text(hwnd, command_for(R"(C:\a\thread.stl)")); }).join();
    window.flush(); // returns when everything sent so far has been handed over
    CHECK(delivered.all() == Strings{R"(C:\a\quoted.stl)", R"(C:\a\plain.stl)", R"(C:\a\thread.stl)"});

    // Without the closing NUL in the count.
    const std::wstring bare = command_for(R"(C:\a\bare.stl)");
    CHECK(send_copydata(hwnd, bare.data(), bare.size() * sizeof(wchar_t)) != 0);
    window.flush();
    CHECK(delivered.all().back() == R"(C:\a\bare.stl)");

    window.request_stop();
    window.join();
    CHECK(find_windows(::GetCurrentProcessId(), L"EdgeHandoffTest").empty());
    CHECK(window.native_handle() == nullptr);
}

TEST_CASE("Plugin hand-off: files sent one after the other are one call", "[PluginHandoff][windows]")
{
    Delivered           delivered;
    PluginHandoffWindow window;
    std::string         error;
    REQUIRE(window.start(delivered.options(400), error));
    const HWND hwnd = static_cast<HWND>(window.native_handle());
    for (const char* name : {"C:/a.stl", "C:/b.stl", "C:/c.stl"})
        send_text(hwnd, command_for(name));
    {
        std::unique_lock<std::mutex> lock(delivered.mutex);
        delivered.cv.wait_for(lock, std::chrono::seconds(20), [&] { return !delivered.calls.empty(); });
    }
    window.flush();
    CHECK(delivered.count() == 1);
    CHECK(delivered.all() == Strings{"C:/a.stl", "C:/b.stl", "C:/c.stl"});
}

TEST_CASE("Plugin hand-off: anything that is not such a message is dropped and the window lives on", "[PluginHandoff][windows]")
{
    Delivered           delivered;
    PluginHandoffWindow window;
    std::string         error;
    REQUIRE(window.start(delivered.options(50), error));
    const HWND         hwnd = static_cast<HWND>(window.native_handle());
    const std::wstring good = command_for("C:/good.stl");

    CHECK(send_copydata(hwnd, good.c_str(), (good.size() + 1) * 2, 2) == 0); // another kind of message
    CHECK(send_copydata(hwnd, good.c_str(), 7) == 0);                        // half a character
    CHECK(send_copydata(hwnd, nullptr, 0) == 0);
    const std::wstring huge(plugin_ipc::k_handoff_max_bytes / 2 + 1, L'x');
    CHECK(send_copydata(hwnd, huge.data(), huge.size() * 2) == 0);
    send_text(hwnd, L"");
    send_text(hwnd, L"orca-slicer");
    send_text(hwnd, L"orca-slicer;https://example.com/a.stl");
    ::SendMessageW(hwnd, WM_CLOSE, 0, 0);
    window.flush();
    CHECK(delivered.count() == 0);

    REQUIRE(::IsWindow(hwnd));
    send_text(hwnd, good);
    window.flush();
    CHECK(delivered.all() == Strings{"C:/good.stl"});
}
#endif

TEST_CASE("Plugin hand-off: files outside the storage folder need a grant, and the opened file decides", "[PluginHandoff][PluginImport]")
{
    ScopedImportsRoot  imports("paths");
    ScopedTemporaryDir tmp("handoff-paths");
    const fs::path     storage = tmp.path() / "plugin_data" / "Handoff";
    const fs::path     granted = tmp.path() / "granted folder";
    const fs::path     secret  = tmp.path() / "secret";
    fs::create_directories(storage);
    write_bytes(granted / "sub" / "a.stl", stl_bytes());
    write_bytes(granted / "b.gcode", "G1 X1\n");
    write_bytes(secret / "s.stl", stl_bytes());

    pi::SourceAccess access{storage, [&](const fs::path& p) { return inside(granted, p); }};
    // "" when the file was taken, else the reason.
    const auto take = [&](const std::string& path) {
        const pi::StageResult r = pi::stage_files("Handoff", access, {path});
        const std::string     out = !r.ok ? "call refused: " + r.error : r.skipped.empty() ? std::string() : r.skipped[0].reason;
        const bool            one = r.ok && r.files.size() == 1;
        pi::discard_batch(r);
        return one ? std::string() : out.empty() ? std::string("nothing taken") : out;
    };

    CHECK(take((granted / "sub" / "a.stl").string()) == "");
    CHECK(take((granted / "b.gcode").string()).find("not a model file") != std::string::npos);

    SECTION("without a grant: the same answer whether the file exists or not")
    {
        const std::string there = take((secret / "s.stl").string());
        CHECK_FALSE(there.empty());
        CHECK(there == take((secret / "missing.stl").string()));
        access.may_read = {};
        CHECK(take((granted / "sub" / "a.stl").string()).find("storage folder") != std::string::npos);
    }
    SECTION("spellings that lead elsewhere")
    {
        CHECK_FALSE(take((granted / ".." / "secret" / "s.stl").string()).empty());
        CHECK_FALSE(take("granted folder/sub/a.stl").empty());
        CHECK_FALSE(take((granted / "sub" / "a.stl").string() + std::string("\0.stl", 5)).empty());
#ifdef _WIN32
        const std::string a = (granted / "sub" / "a.stl").string();
        CHECK_FALSE(take(a + ":evil.stl").empty());
        CHECK_FALSE(take(R"(\\?\)" + a).empty());
        CHECK_FALSE(take(R"(\\.\)" + a).empty());
        CHECK_FALSE(take(R"(\\localhost\)" + a.substr(0, 1) + "$" + a.substr(2)).empty());
        CHECK_FALSE(take((granted / "sub." / "a.stl").string()).empty());
        CHECK_FALSE(take((granted / "su*" / "a.stl").string()).empty());
        CHECK_FALSE(take((granted / "con.stl").string()).empty());
#endif
    }
    SECTION("a link out of the granted folder")
    {
        boost::system::error_code ec;
        fs::create_symlink(secret / "s.stl", granted / "link.stl", ec);
        if (!ec)
            CHECK_FALSE(take((granted / "link.stl").string()).empty());
        else
            WARN("no right to make symbolic links here; that case was left out");
        const bool made = make_directory_link(secret, granted / "door");
        REQUIRE(made);
        CHECK_FALSE(take((granted / "door" / "s.stl").string()).empty());
        // A link that stays inside the granted folder is fine.
        const bool made_inner = make_directory_link(granted / "sub", granted / "inner");
        REQUIRE(made_inner);
#ifdef _WIN32
        CHECK(take((granted / "inner" / "a.stl").string()) == "");
#endif
    }
    SECTION("a second name of a file (hard link)")
    {
        boost::system::error_code ec;
        fs::create_hard_link(secret / "s.stl", granted / "hard.stl", ec);
        if (ec)
            WARN("hard links unavailable here; case left out");
        else
            CHECK_FALSE(take((granted / "hard.stl").string()).empty());
    }
#ifdef _WIN32
    SECTION("short 8.3 names, for the granted and the storage folder")
    {
        write_bytes(storage / "long folder name" / "own model file.stl", stl_bytes());
        const auto short_of = [](const fs::path& p) {
            wchar_t     buf[1024];
            const DWORD n = ::GetShortPathNameW(p.wstring().c_str(), buf, 1024);
            return n > 0 && n < 1024 ? boost::nowide::narrow(buf) : std::string();
        };
        const std::string a = short_of(granted / "sub" / "a.stl"), own = short_of(storage / "long folder name" / "own model file.stl");
        if (a.find('~') == std::string::npos || own.find('~') == std::string::npos)
            WARN("this drive has no short names; case left out");
        else {
            CHECK(take(a) == "");
            CHECK(take(own) == "");
            CHECK_FALSE(take(short_of(secret / "s.stl")).empty());
        }
    }
    SECTION("a file that is still being written")
    {
        const HANDLE h = ::CreateFileW((granted / "sub" / "a.stl").wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                       OPEN_EXISTING, 0, nullptr);
        REQUIRE(h != INVALID_HANDLE_VALUE);
        const std::string busy = take((granted / "sub" / "a.stl").string());
        ::CloseHandle(h);
        CHECK_FALSE(busy.empty());
    }
#endif
}

TEST_CASE("Plugin hand-off: one rate limit for every route, and failures the plugin cannot see reach the user", "[PluginHandoff][PluginImport]")
{
    ImportFixture  fx("gate");
    const fs::path storage = fx.data.plugin_scratch_dir("Handoff");
    write_bytes(storage / "a.stl", stl_bytes());
    const auto call = [&](const char* via, const fs::path& path) {
        pi::ImportCall c;
        c.plugin_key     = "Handoff";
        c.plugin_name    = "Hand-off test";
        c.plugin_version = "1.0";
        c.storage_dir    = storage;
        c.args           = json{{"paths", {path.string()}}};
        if (via != nullptr)
            c.args["via"] = via;
        return pi::run_import(c);
    };
    fx.ui.answer.import = true;

    SECTION("the seventh call in a minute is refused, whichever way it comes")
    {
        const std::vector<const char*> routes = {nullptr, "window", "program"};
        for (std::size_t i = 0; i < pi::limits().max_calls_per_minute; ++i)
            CHECK(call(routes[i % routes.size()], storage / "a.stl").ok);
        for (const char* via : routes)
            CHECK_FALSE(call(via, storage / "a.stl").ok);
        CHECK(fx.ui.asks == int(pi::limits().max_calls_per_minute));
        CHECK(fx.ui.asked_plugins.front() == "Hand-off test");
        CHECK(fx.ui.failures.empty()); // a refusal by the limit says nothing: it would be a flood of its own
    }
    SECTION("No is remembered for the other routes too")
    {
        fx.ui.answer.import = false;
        CHECK(call("window", storage / "a.stl").ok);
        CHECK_FALSE(call("program", storage / "a.stl").ok);
        CHECK(fx.ui.asks == 1);
        CHECK(fx.ui.loads == 0);
    }
    SECTION("nothing usable: a notification for the two routes without an answer, none for import_files")
    {
        CHECK(call(nullptr, storage / "missing.stl").ok);
        CHECK(fx.ui.failures.empty());
        CHECK(call("window", storage / "missing.stl").ok);
        REQUIRE(fx.ui.failures.size() == 1);
        CHECK(fx.ui.failures[0].find("Hand-off test: missing.stl") == 0);
        CHECK(call("something else", storage / "missing.stl").ok); // not one of the two words: ignored
        CHECK(fx.ui.failures.size() == 1);
        CHECK(fx.ui.asks == 0);
    }
}

// ---- end to end -----------------------------------------------------------------------------------

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-handoff-python"};
    bool          initialized = PluginManager::instance().initialize();
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct ScopedPlater
{
    ScopedPlater() { host_bindings::set_plater_for_testing(true); }
    ~ScopedPlater() { host_bindings::set_plater_for_testing(false); }
};

struct ScopedAllowUnconfined
{
    ScopedAllowUnconfined()
    {
        plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, 1);
        std::string error;
        plugin_trust::set_unconfined_allowed(true, error);
    }
    ~ScopedAllowUnconfined() { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, -1); }
};

// Runs the steps in <storage>/steps.json and answers with what each one gave.
const char* const HANDOFF_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Handoff Probe"
# version = "1.0"
# type = "script"
# ///
import ctypes, json, os, pathlib, shutil, subprocess, sys, orca

STL = b"h" * 80 + (1).to_bytes(4, "little") + b"a" * 50

def slicer_window():
    from ctypes import wintypes
    user32 = ctypes.WinDLL("user32")
    proc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumWindows.argtypes = [proc, wintypes.LPARAM]
    user32.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.GetPropW.argtypes = [wintypes.HWND, wintypes.LPCWSTR]
    user32.GetPropW.restype = wintypes.HANDLE
    found = []
    def check(hwnd, _):
        pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(pid))
        name = ctypes.create_unicode_buffer(64)
        user32.GetClassNameW(hwnd, name, 64)
        if (pid.value == os.getpid() and name.value == "wxWindowNR" and user32.GetPropW(hwnd, "Instance_Hash_Minor")
                and user32.GetPropW(hwnd, "Instance_Hash_Major")):
            found.append(hwnd)
        return True
    user32.EnumWindows(proc(check), 0)
    return user32, found

def by_window(path, quoted=True, timeout=False, short=False):
    from ctypes import wintypes
    class CopyData(ctypes.Structure):
        _fields_ = [("dwData", ctypes.c_size_t), ("cbData", wintypes.DWORD), ("lpData", ctypes.c_void_p)]
    user32, found = slicer_window()
    if len(found) != 1:
        return "windows: %d" % len(found)
    if quoted:
        command = ";".join('"%s"' % s.replace("\\", "\\\\") for s in ("orca-slicer", path))
    else:
        command = "orca-slicer;" + path
    text = ctypes.create_unicode_buffer(command)
    data = CopyData(1, ctypes.sizeof(text), ctypes.addressof(text))
    if timeout:
        user32.SendMessageTimeoutW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, ctypes.c_void_p, wintypes.UINT, wintypes.UINT, ctypes.c_void_p]
        return bool(user32.SendMessageTimeoutW(found[0], 0x004A, 0, ctypes.byref(data), 0 if short else 0x0003, 300 if short else 5000, None))
    user32.SendMessageW.argtypes = [wintypes.HWND, wintypes.UINT, ctypes.c_void_p, ctypes.c_void_p]
    user32.SendMessageW.restype = ctypes.c_ssize_t
    return bool(user32.SendMessageW(found[0], 0x004A, None, ctypes.byref(data)))

def by_program(path, how):
    exe = shutil.which("orca-slicer") or shutil.which("OrcaSlicer")
    if not exe or not pathlib.Path(exe).is_file():
        return "no program"
    if how == "run":
        r = subprocess.run([exe, path], capture_output=True, text=True, timeout=10)
        return [r.returncode, r.stdout + r.stderr]
    if how == "startfile":
        return os.startfile(exe, arguments='"%s"' % path)
    if how == "no file":
        return subprocess.Popen([exe, "--help"]).wait()
    return subprocess.Popen([exe, path]).wait()

class HandoffProbe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "HandoffProbe"
    def execute(self):
        st = orca.host.plugin.storage()
        with open(os.path.join(st, "steps.json"), encoding="utf-8") as f:
            steps = json.load(f)
        out = []
        for step in steps:
            kind, path = step[0], step[1]
            if not os.path.isabs(path):
                path = os.path.join(st, path)
                if path.endswith(".stl"):
                    with open(path, "wb") as f:
                        f.write(STL)
            try:
                if kind == "window":
                    out.append(by_window(path))
                elif kind == "window plain":
                    out.append(by_window(path, quoted=False, timeout=True))
                elif kind == "window many":
                    out.append(len([by_window(path, timeout=True, short=True) for _ in range(int(step[2]))]))
                else:
                    out.append(by_program(path, kind))
            except Exception as e:
                out.append(type(e).__name__ + ": " + str(e))
        return orca.ExecutionResult.success(json.dumps(out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(HandoffProbe)
)PY";

const char* const k_plugin = "Handoff_Probe";

json run_steps(const std::vector<Strings>& given)
{
    json steps = json::array();
    for (const Strings& step : given)
        steps.push_back(json(step));
    PluginManager& manager = PluginManager::instance();
    write_bytes(fs::path(manager.get_storage_dir(k_plugin)) / "steps.json", steps.dump());
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(k_plugin, "HandoffProbe", [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
    INFO(completion.error);
    REQUIRE(completion.error.empty());
    return json::parse(completion.result.message);
}

bool load_probe(const ScopedDataDir& data, std::string& error)
{
    write_bytes(data.plugins_dir() / k_plugin / (std::string(k_plugin) + ".py"), HANDOFF_SOURCE);
    PluginAuditManager::instance().add_global_allowed_root(data_dir()); // as install_hook does in the app
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    if (!approve_plugin_for_test(k_plugin, error))
        return false;
    manager.load_plugin(k_plugin, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(k_plugin, std::chrono::seconds(150), error);
}

} // namespace

TEST_CASE("Plugin hand-off: window and program route end in the import question, from storage and granted folders only",
          "[PluginHandoff][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    HelperImport  helper_import;
    ScopedPlater  plater;
    ImportFixture fx("hosted");
    pi::Limits    limits;
    limits.max_calls_per_minute = 1000;
    pi::set_limits_for_testing(&limits);

    ScopedTemporaryDir outside("handoff-outside");
    write_bytes(outside.path() / "granted" / "granted.stl", stl_bytes());
    write_bytes(outside.path() / "closed" / "closed.stl", stl_bytes());

    std::string error;
    REQUIRE(load_probe(fx.data, error));
    PluginPermissionMutation grant;
    grant.add.push_back({PluginPermissionCategory::FsRead, (outside.path() / "granted").string() + "/*"});
    REQUIRE(PluginManager::instance().mutate_plugin_permissions(k_plugin, grant));
    fx.ui.answer.import = true;

    // The program route, on every system.
    json out = run_steps({{"popen", "popen.stl"}, {"run", "run.stl"}, {"no file", "x"}, {"popen", (outside.path() / "granted" / "granted.stl").string()},
                          {"popen", (outside.path() / "closed" / "closed.stl").string()}, {"popen", "part.gcode"}});
    INFO(out.dump());
    CHECK(out[0] == 0);
    CHECK(out[1] == json::array({0, ""}));
    CHECK(out[2].get<std::string>().rfind("PermissionError", 0) == 0);
    CHECK(out[3] == 0);
    CHECK(out[4] != 0);
    CHECK(out[5] != 0);
    CHECK(fx.ui.asked_names == Strings{"popen.stl", "run.stl", "granted.stl"});
    CHECK(fx.ui.asked_plugins == Strings(3, "Handoff Probe"));
    CHECK(fx.ui.loaded_names == Strings{"popen.stl", "run.stl", "granted.stl"});
    CHECK(fx.ui.failures.size() == 1); // the closed folder; the G-code never was a start with model files

#ifdef _WIN32
    fx.ui.asked_names.clear();
    fx.ui.failures.clear();
    // Files sent in one run: one question, answered before the run's result is back.
    out = run_steps({{"window", "w1.stl"}, {"window plain", "w2.stl"}, {"window", (outside.path() / "granted" / "granted.stl").string()},
                     {"startfile", "start file.stl"}});
    INFO(out.dump());
    CHECK(out == json::array({true, true, true, nullptr}));
    std::sort(fx.ui.asked_names.begin(), fx.ui.asked_names.end());
    CHECK(fx.ui.asked_names == Strings{"granted.stl", "start file.stl", "w1.stl", "w2.stl"});

    fx.ui.asked_names.clear();
    out = run_steps({{"window", (outside.path() / "closed" / "closed.stl").string()}});
    CHECK(out[0] == true); // the message is taken, as OrcaSlicer's window takes it; the file is not
    CHECK(fx.ui.asked_names.empty());
    CHECK(fx.ui.failures.size() == 1);

    // "No": nothing is loaded.
    const int loads     = fx.ui.loads;
    fx.ui.answer.import = false;
    pi::ImportGate::instance().reset_for_testing();
    run_steps({{"window", "no.stl"}});
    CHECK(fx.ui.asked_names == Strings{"no.stl"});
    CHECK(fx.ui.loads == loads);
#endif

    PluginManager::instance().unload_plugin(k_plugin);
}

#ifdef _WIN32
TEST_CASE("Plugin hand-off: another program's message is never taken, also while the plugin's own sends run out of time",
          "[PluginHandoff][PluginIpc][Python][spawn][slow][windows]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    HelperImport  helper_import;
    ScopedPlater  plater;
    ImportFixture fx("outsider");
    pi::Limits    limits;
    limits.max_calls_per_minute = 1000;
    pi::set_limits_for_testing(&limits);
    fx.ui.answer.import = true;

    std::string error;
    REQUIRE(load_probe(fx.data, error));
    // A file the plugin itself could hand over, so only the sender can be the reason for a refusal.
    const fs::path outsider = fs::path(PluginManager::instance().get_storage_dir(k_plugin)) / "outsider.stl";
    write_bytes(outsider, stl_bytes());

    // This test program is the other program: many senders at once, all the time, so the plugin's sends
    // (300 ms at most) give up in the middle of its messages.
    run_steps({{"window", "first.stl"}});
    const std::int64_t pid = plugin_ipc::PluginHostClient::instance().child_pid_for_testing();
    REQUIRE(pid > 0);
    const std::vector<HWND> found = find_windows(DWORD(pid), L"wxWindowNR", true);
    REQUIRE(found.size() == 1);
    std::atomic<bool> stop{false};
    std::atomic<int>  sent{0};
    std::vector<std::thread> senders;
    struct EndSenders
    {
        std::atomic<bool>&        stop;
        std::vector<std::thread>& senders;
        void                      end()
        {
            stop.store(true);
            for (std::thread& t : senders)
                t.join();
            senders.clear();
        }
        ~EndSenders() { end(); }
    } end_senders{stop, senders};
    for (int i = 0; i < 8; ++i)
        senders.emplace_back([&] {
            while (!stop.load())
                if (send_text(found.front(), command_for(outsider.string())) != 0)
                    ++sent;
        });
    const json out = run_steps({{"window many", "mine.stl", "20"}});
    std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // alone, and time for a wrong one to arrive
    end_senders.end();
    INFO(out.dump());
    CHECK(out[0] == 20);
    CHECK(sent.load() > 20);
    // Nothing is taken for a second after another program's message; then the plugin's are again.
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    CHECK(run_steps({{"window", "after.stl"}})[0] == true);

    std::lock_guard<std::mutex> lock(fx.ui.mutex);
    CHECK(std::count(fx.ui.asked_names.begin(), fx.ui.asked_names.end(), "outsider.stl") == 0);
    REQUIRE_FALSE(fx.ui.asked_names.empty());
    CHECK(fx.ui.asked_names.front() == "first.stl");
    CHECK(fx.ui.asked_names.back() == "after.stl");
    PluginManager::instance().unload_plugin(k_plugin);
}
#endif

TEST_CASE("Plugin hand-off: without the sandbox any folder but EdgeSlicer's own secrets, and a switched-off plugin adds nothing",
          "[PluginHandoff][PluginUnconfined][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    HelperImport          helper_import;
    ScopedPlater          plater;
    ImportFixture         fx("unconfined");
    ScopedAllowUnconfined allow;
    ScopedTemporaryDir    outside("handoff-anywhere");
    const std::string     anywhere = (outside.path() / "any.stl").string();
    const std::string     project  = (outside.path() / "p.3mf").string();
    const std::string     hub      = (fx.data.dir / "hub" / "h.stl").string();
    write_bytes(anywhere, stl_bytes());
    write_bytes(project, std::string("PK\x03\x04", 4) + std::string(60, 'z'));
    write_bytes(hub, stl_bytes());

    std::string error;
    REQUIRE(load_probe(fx.data, error));
    REQUIRE(plugin_ipc::choose_unconfined(k_plugin, error));
    fx.ui.answer.import = false;

    json out = run_steps({{"popen", anywhere}, {"popen", hub}, {"popen", project}});
    INFO(out.dump());
    CHECK(plugin_ipc::PluginHostClient::instance().helper_runs_without_sandbox(k_plugin));
    CHECK(out[0] == 0);
    CHECK(out[1] != 0);
    CHECK(out[2] != 0);                               // asked, answered No
    CHECK(fx.ui.asked_names == Strings{"p.3mf"});     // a model file is added with an Undo, as with import_files in this mode
    CHECK(fx.ui.loaded_names == Strings{"any.stl"});

#ifdef _WIN32
    pi::ImportGate::instance().reset_for_testing();
    out = run_steps({{"window", anywhere}});
    CHECK(out[0] == true);
    CHECK(fx.ui.loaded_names == Strings{"any.stl", "any.stl"});
#endif

    // Switched off: a call that still arrives is refused, whatever it names.
    PluginManager::instance().unload_plugin(k_plugin);
    REQUIRE_FALSE(PluginManager::instance().is_plugin_loaded(k_plugin));
    pi::ImportGate::instance().reset_for_testing();
    const int            loads = fx.ui.loads;
    plugin_ipc::HostCall call;
    call.plugin_key = k_plugin;
    call.method     = pi::k_method_import_files;
    call.args       = json{{"paths", {anywhere}}, {"via", "window"}};
    call.unconfined = true;
    ScopedPluginAuditContext audit(k_plugin);
    const auto               refused = plugin_ipc::handle_host_call(call);
    CHECK_FALSE(refused.ok);
    CHECK(refused.error.find("switched off") != std::string::npos);
    CHECK(fx.ui.loads == loads);
}
