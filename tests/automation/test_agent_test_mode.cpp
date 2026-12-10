// Edge: agent test mode, the --mcp launch guard, the launch wrapper and app_log's reader (MCP port phase 2,
// OrcaSlicer #17819; tests/design_orca_mcp_port.md sections 4.2, 6 and 11).
#include <catch2/catch.hpp>

#include "automation_test_utils.hpp"
#include "common_func/McpLaunchGuard.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/GUI/Mcp/McpLogTail.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>

#include <cctype>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace Guard = Slic3r::McpLaunchGuard;

TEST_CASE("Agent test mode: only a host spelled as this computer is loopback", "[AgentTestMode]")
{
    for (const char* host : {"localhost", "LOCALHOST", "127.0.0.1", "127.1.2.3", "::1", "[::1]"})
        CHECK(AgentTestMode::loopback_host(host));
    for (const char* host : {"", "localhost.example.com", "127.0.0.1.example.com", "127.0.0", "127.0.0.256", "128.0.0.1", "0.0.0.0",
                             "192.168.1.10", "example.com", "::2", "0x7f.0.0.1", "127.0.0.1 ", "2130706433"})
        CHECK_FALSE(AgentTestMode::loopback_host(host));
}

TEST_CASE("Agent test mode: a URL is loopback by its host, not by what it carries elsewhere", "[AgentTestMode]")
{
    for (const char* url : {"http://127.0.0.1:13619/mcp", "http://localhost/x", "https://[::1]:8443/", "ws://127.0.0.1:7125/websocket",
                            "127.0.0.1:8080", "localhost", "http://user:pw@127.0.0.1/x"})
        CHECK(AgentTestMode::loopback_url(url));
    for (const char* url : {"http://127.0.0.1@example.com/", "http://127.0.0.1.example.com/", "http://example.com/?u=http://127.0.0.1/",
                            "http://example.com/#@127.0.0.1", "https://192.0.2.1/", "mqtt://192.168.1.5:1883", "http://", "",
                            "http://localhost.evil.test/", "http://127.0.0.1%2eexample.com/", "http://exa mple/"})
        CHECK_FALSE(AgentTestMode::loopback_url(url));
}

TEST_CASE("Agent test mode: off refuses nothing, on refuses everything but the loopback and counts it", "[AgentTestMode]")
{
    {
        AgentTestMode::ScopedForTests off(false);
        CHECK_FALSE(AgentTestMode::enabled());
        CHECK_FALSE(AgentTestMode::refuse("a send"));
        CHECK_FALSE(AgentTestMode::refuse_url("https://192.0.2.1/", "a request"));
        CHECK_FALSE(AgentTestMode::refuse_host("192.0.2.1", "a connection"));
    }
    {
        AgentTestMode::ScopedForTests on;
        CHECK(AgentTestMode::enabled());
        const unsigned long before = AgentTestMode::refused_count();
        CHECK(AgentTestMode::refuse("a send"));
        CHECK(AgentTestMode::refuse_url("https://192.0.2.1/", "a request"));
        CHECK(AgentTestMode::refuse_host("printer.local", "a connection"));
        CHECK(AgentTestMode::refused_count() == before + 3);
        // The loopback stays open: the page server, the instance API and the MCP endpoint live there.
        CHECK_FALSE(AgentTestMode::refuse_url("http://127.0.0.1:13619/", "a request"));
        CHECK_FALSE(AgentTestMode::refuse_host("localhost", "a connection"));
        CHECK(AgentTestMode::refused_count() == before + 3);
        CHECK(AgentTestMode::refusal("a send") == "Refused in agent test mode: a send");
    }
    // The scope put back what was there.
    CHECK_FALSE(AgentTestMode::enabled());
}

TEST_CASE("--mcp: the ports EdgeSlicer uses for something else are refused", "[McpLaunchGuard]")
{
    for (int port : {13618, 13619, 13640, 13650, 13659})
        CHECK(Guard::port_reserved(port));
    for (int port : {0, 80, 13617, 13620, 13639, 13660, 50000})
        CHECK_FALSE(Guard::port_reserved(port));
}

TEST_CASE("--mcp: refused unless --datadir is a scratch folder outside every folder with real profiles", "[McpLaunchGuard]")
{
    ScopedTemporaryDir          dir("edge-mcp-guard");
    const std::filesystem::path base(dir.path().string());
    const std::filesystem::path appdata = base / "AppData" / "Roaming";
    const std::filesystem::path portable = base / "app" / "data_dir";
    const std::filesystem::path scratch = base / "scratch" / "dd";
    std::filesystem::create_directories(appdata / "EdgeSlicer" / "user");
    std::filesystem::create_directories(portable);
    std::filesystem::create_directories(scratch);
    const std::vector<std::filesystem::path> roots{appdata, portable};

    auto ask = [&](const std::filesystem::path& datadir, bool given = true) {
        Guard::Request request;
        request.mcp     = true;
        request.datadir = given ? datadir.generic_u8string() : std::string();
        return Guard::refusal(request, datadir, roots);
    };

    SECTION("without --mcp nothing is refused, whatever the data folder")
    {
        Guard::Request request;
        request.datadir = (appdata / "EdgeSlicer").generic_u8string();
        CHECK(Guard::refusal(request, appdata / "EdgeSlicer", roots).empty());
        CHECK(Guard::refusal(Guard::Request{}, {}, roots).empty());
    }
    SECTION("a scratch folder is accepted, existing or not")
    {
        CHECK(ask(scratch).empty());
        CHECK(ask(base / "scratch" / "not-made-yet" / "dd").empty());
    }
    SECTION("no --datadir, or a relative one")
    {
        CHECK_FALSE(ask({}, false).empty());
        CHECK_FALSE(ask("relative/dd").empty());
    }
    SECTION("the default folder, anything inside it, and its parent's other folders")
    {
        CHECK_FALSE(ask(appdata / "EdgeSlicer").empty());
        CHECK_FALSE(ask(appdata / "EdgeSlicer" / "user").empty());
        CHECK_FALSE(ask(appdata / "EdgeSlicer" / "new" / "deeper").empty());
        CHECK_FALSE(ask(appdata / "BambuStudio").empty());
        CHECK_FALSE(ask(appdata).empty());
        CHECK_FALSE(ask(portable).empty());
        CHECK_FALSE(ask(portable / "x").empty());
    }
    SECTION("another spelling of a protected folder")
    {
        CHECK_FALSE(ask(appdata / "EdgeSlicer" / ".." / "EdgeSlicer").empty());
        CHECK_FALSE(ask(base / "scratch" / ".." / "AppData" / "Roaming" / "EdgeSlicer").empty());
#ifdef _WIN32
        std::string upper = (appdata / "EdgeSlicer").generic_u8string();
        for (char& c : upper)
            c = char(std::toupper(static_cast<unsigned char>(c)));
        CHECK_FALSE(ask(std::filesystem::u8path(upper)).empty());
#endif
    }
    SECTION("a folder whose name only starts like a protected one is not inside it")
    {
        std::filesystem::create_directories(base / "AppData" / "RoamingScratch");
        CHECK(ask(base / "AppData" / "RoamingScratch" / "dd").empty());
    }
    SECTION("the port")
    {
        Guard::Request request;
        request.mcp      = true;
        request.datadir  = scratch.generic_u8string();
        request.has_port = true;
        request.port     = 0;
        CHECK(Guard::refusal(request, scratch, roots).empty());
        request.port = 47123;
        CHECK(Guard::refusal(request, scratch, roots).empty());
        for (int port : {13619, 13618, 13640, 70000, -1}) {
            request.port = port;
            CHECK_FALSE(Guard::refusal(request, scratch, roots).empty());
        }
        request.port    = 47123;
        request.port_ok = false; // "--mcp-port abc"
        CHECK_FALSE(Guard::refusal(request, scratch, roots).empty());
    }
}

TEST_CASE("app_log: the newest whole entries at or above a level", "[Mcp][Edge]")
{
    const std::string log = "[info]\t1 start\n"
                            "[warning]\t2 careful\r\n"
                            "  continued\r\n"
                            "[debug]\t3 detail\n"
                            "[error]\t4 broke\n"
                            "  at line 1\n"
                            "  at line 2\n"
                            "[info]\t5 end\n";
    using Lines = std::vector<std::string>;
    {
        std::istringstream in(log);
        // Whole entries only: the error entry's three lines and the last line do not fit in three together.
        CHECK(GUI::Mcp::log_tail(in, "trace", 3) == Lines{"[info]\t5 end"});
    }
    {
        std::istringstream in(log);
        CHECK(GUI::Mcp::log_tail(in, "trace", 4) == Lines{"[error]\t4 broke", "  at line 1", "  at line 2", "[info]\t5 end"});
    }
    {
        std::istringstream in(log);
        CHECK(GUI::Mcp::log_tail(in, "warning", 50) == Lines{"[warning]\t2 careful", "  continued", "[error]\t4 broke", "  at line 1", "  at line 2"});
    }
    {
        // An entry longer than the limit gives its first lines.
        std::istringstream in(log);
        CHECK(GUI::Mcp::log_tail(in, "error", 2) == Lines{"[error]\t4 broke", "  at line 1"});
    }
    {
        std::istringstream in(log);
        CHECK(GUI::Mcp::log_tail(in, "fatal", 50).empty());
    }
}

TEST_CASE("Edge: the server instructions name only what this build serves", "[Mcp][Edge]")
{
    const std::string text = GUI::Mcp::server_info().instructions;
    CHECK(text.size() < 4096);
    for (const char* served : {"app_state", "app_wait", "app_log", "app_quit", "widget_list", "window_list"})
        CHECK(text.find(served) != std::string::npos);
    // Upstream's commands the port has not brought yet.
    for (const char* absent : {"dialog_answer", "dialog_auto_answer", "tool_call", "tool_list", "tool_describe", "window_screenshot",
                               "widget_click", "widget_set_value", "keyboard_press", "mouse_gesture", "page_buttons", "script_run", "replay_", "action_run", "object_list", "plate_slice", "settings_", "job_cancel"})
        CHECK(text.find(absent) == std::string::npos);
}

#ifdef EDGE_SOURCE_DIR
TEST_CASE("D15: no call site opens a browser or another program past the wrapper", "[AgentTestMode]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src";
    REQUIRE(fs::is_directory(root / "slic3r"));
    std::vector<std::string> raw;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const fs::path& file = it->path();
        const std::string ext = file.extension().string();
        if (!fs::is_regular_file(file) || (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm"))
            continue;
        if (file.filename() == "AgentLaunch.hpp")
            continue;
        boost::nowide::ifstream in(file.string().c_str());
        std::string             line;
        for (int number = 1; std::getline(in, line); ++number) {
            const std::string code = line.substr(0, line.find("//"));
            if (code.find("wxLaunchDefaultBrowser(") != std::string::npos || code.find("wxLaunchDefaultApplication(") != std::string::npos)
                raw.push_back(file.string() + ":" + std::to_string(number));
        }
    }
    INFO("use Slic3r::GUI::launch_default_browser / launch_default_application (slic3r/GUI/AgentLaunch.hpp)");
    CHECK(raw == std::vector<std::string>{});
}

// MCP port phase 3: the automation acts inside the app (wx events, handlers called in-process). Nothing in the
// source tree may drive the desktop's own pointer or keyboard, which would reach whatever the person has in front.
// The scan is of every source file, so an input command added later cannot bring such a call in unseen.
namespace {

bool scan_ident(char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; }

// Whether a line of code (its comment cut off) drives the system's pointer or keyboard. `simulator` says the hit
// is wxUIActionSimulator and nothing else, which one old file may hold.
bool drives_system_input(const std::string& code, bool& simulator)
{
    // Calls: a name followed by "(", not part of a longer identifier and not a member or a namespace's own
    // (ImGui::SetCursorPos is ImGui's layout cursor; `const wxMouseEvent& mouse_event)` is a parameter).
    static const std::vector<std::string> calls{"SendInput", "mouse_event", "keybd_event", "SetCursorPos", "SetPhysicalCursorPos"};
    // Any use at all.
    static const std::vector<std::string> names{"CGEventPost", "CGEventCreateMouseEvent", "CGEventCreateKeyboardEvent",
                                                "CGWarpMouseCursorPosition", "CGDisplayMoveCursorToPoint", "XTestFake",
                                                "WarpPointer", "gdk_device_warp", "gdk_display_warp_pointer"};
    simulator = false;
    bool hit  = false;
    for (const std::string& name : names)
        hit = hit || code.find(name) != std::string::npos;
    for (const std::string& name : calls)
        for (std::size_t at = code.find(name + "("); at != std::string::npos; at = code.find(name + "(", at + 1)) {
            if (at > 0 && scan_ident(code[at - 1]))
                continue; // a longer name
            std::size_t before = at;
            while (before > 0 && code[before - 1] == ' ')
                --before;
            const bool colons = before >= 2 && code.compare(before - 2, 2, "::") == 0;
            const bool global = colons && (before == 2 || !scan_ident(code[before - 3]));
            const bool scoped = colons && !global;
            const bool member = before >= 1 && (code[before - 1] == '.' || (before >= 2 && code.compare(before - 2, 2, "->") == 0));
            // `Type name(` declares a parameter or a function of ours; a call follows no type name.
            bool declared = before >= 1 && before < at && (code[before - 1] == '&' || code[before - 1] == '*' || code[before - 1] == '>');
            if (before >= 1 && before < at && scan_ident(code[before - 1])) {
                std::size_t word = before;
                while (word > 0 && scan_ident(code[word - 1]))
                    --word;
                const std::string prior = code.substr(word, before - word);
                declared = prior != "return" && prior != "else" && prior != "do" && prior != "co_return";
            }
            if (!scoped && !member && !declared)
                hit = true;
        }
    if (!hit && code.find("wxUIActionSimulator") != std::string::npos) {
        simulator = true;
        return true;
    }
    return hit;
}

} // namespace

TEST_CASE("Phase 3: the scan for system input calls finds them and leaves look-alikes", "[AgentTestMode][Mcp]")
{
    bool simulator = false;
    for (const char* call : {"    ::SendInput(1, &in, sizeof(in));", "return SetCursorPos(x, y);", "win->WarpPointer(1, 2);",
                             "    SendInput(2, inputs, sizeof(INPUT));", "if (ok) mouse_event(MOUSEEVENTF_LEFTDOWN, 0, 0, 0, 0);",
                             "keybd_event(VK_RETURN, 0, 0, 0);", "CGEventPost(kCGHIDEventTap, event);",
                             "XTestFakeButtonEvent(display, 1, True, 0);", "else SetPhysicalCursorPos(1, 2);",
                             "gdk_device_warp(device, screen, 1, 2);"}) {
        INFO(call);
        CHECK(drives_system_input(call, simulator));
        CHECK_FALSE(simulator);
    }
    CHECK(drives_system_input("        wxUIActionSimulator sim;", simulator));
    CHECK(simulator);
    for (const char* other : {"ImGui::SetCursorPos(p);", "ImGui::SetCursorPosX(4.f);", "bool on_mouse(const wxMouseEvent& mouse_event)",
                              "bool use_grabbers(const wxMouseEvent &mouse_event) {", "if (mouse_event.LeftDown()) {",
                              "void post_mouse_event(int x);", "imgui.SetCursorPos(a);"}) {
        INFO(other);
        CHECK_FALSE(drives_system_input(other, simulator));
    }
}

TEST_CASE("Phase 3: no call site drives the system pointer or keyboard", "[AgentTestMode][Mcp]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src";
    REQUIRE(fs::is_directory(root / "slic3r" / "GUI" / "Mcp"));
    // One use predates the port: on GTK and macOS the object list ends a cell's edit by a simulated Return key
    // (Windows takes another path). It is no automation path; anything else must not appear.
    const std::string        allowed_file = "GUI_ObjectList.cpp";
    std::vector<std::string> found;
    int                      allowed_hits = 0;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const fs::path&   file = it->path();
        const std::string ext  = file.extension().string();
        if (!fs::is_regular_file(file) || (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm" && ext != ".m"))
            continue;
        boost::nowide::ifstream in(file.string().c_str());
        std::string             line;
        for (int number = 1; std::getline(in, line); ++number) {
            bool simulator = false;
            if (!drives_system_input(line.substr(0, line.find("//")), simulator))
                continue;
            if (simulator && file.filename() == allowed_file)
                ++allowed_hits;
            else
                found.push_back(file.string() + ":" + std::to_string(number));
        }
    }
    INFO("in-app input only: synthesize wx events or call the handler; never the system's pointer or keyboard");
    CHECK(found == std::vector<std::string>{});
    CHECK(allowed_hits <= 1);
}
#endif
