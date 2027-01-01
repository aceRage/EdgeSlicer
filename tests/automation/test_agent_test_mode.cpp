// Edge: agent test mode, the --mcp launch guard, the launch wrapper and app_log's reader (MCP port phase 2,
// OrcaSlicer #17819; tests/design_orca_mcp_port.md sections 4.2, 6 and 11).
#include <catch2/catch.hpp>

#include "libslic3r/AsciiCtype.hpp"
#include "automation_test_utils.hpp"
#include "common_func/McpLaunchGuard.hpp"
#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/GUI/Mcp/McpLogTail.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <map>
#include <regex>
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

TEST_CASE("--mcp-instance: a name that is safe as part of a folder name, and only with --mcp", "[McpLaunchGuard]")
{
    for (const char* good : {"a", "B2", "second-copy", "x_1", "nul", "0123456789abcdef0123456789ABCDEF"}) {
        INFO(good);
        CHECK(Guard::instance_name_ok(good));
    }
    for (const char* bad : {"", "-a", "_a", "a b", "a/b", "a\\b", "..", "a.b", "a:b", "\xc3\xa9", "0123456789abcdef0123456789ABCDEF0"}) {
        INFO(bad);
        CHECK_FALSE(Guard::instance_name_ok(bad));
    }
    ScopedTemporaryDir          dir("edge-mcp-instance");
    const std::filesystem::path scratch(dir.path().string());
    Guard::Request              request;
    request.mcp          = true;
    request.datadir      = scratch.generic_u8string();
    request.has_instance = true;
    request.instance     = "b";
    CHECK(Guard::refusal(request, scratch, {}).empty());
    request.instance = "../b";
    CHECK(Guard::refusal(request, scratch, {}).find("--mcp-instance") == 0);
    request.instance = "";
    CHECK(Guard::refusal(request, scratch, {}).find("--mcp-instance") == 0);
    request.instance = "b";
    request.mcp      = false;
    CHECK(Guard::refusal(request, scratch, {}).find("needs --mcp") != std::string::npos);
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
            c = Slic3r::ascii_toupper(c);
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
    for (const char* served : {"app_state", "app_wait", "app_log", "app_quit", "widget_list", "window_list", "window_set", "dialog_answer", "widget_click", "widget_set {", "window_screenshot",
                               "project_new", "project_open", "project_import", "project_save", "project_list", "project_select",
                               "project_close", "undo", "redo", "object_list", "object_select", "object_menu", "object_menu_click",
                               "add_shape", "add_volume", "transform_objects", "set_instance_count", "delete_objects",
                               "add_height_range", "move_height_range", "delete_height_ranges", "get_layer_height_profile",
                               "set_layer_height_profile", "paint_facets", "clear_painting",
                               "get_painting", "plate_add", "plate_delete", "plate_arrange", "plate_list",
                               "plate_select", "plate_slice", "get_gcode_layers", "get_gcode_text", "layer_command", "export_gcode", "job_cancel", "view_set", "vendor_list", "preset_add_system",
                               "preset_list", "preset_select", "settings_get", "settings_set",
                               "settings_list_pages", "settings_page_select", "settings_groups", "settings_group_fold", "project_get_settings", "project_set_settings",
                               "skip_objects_sample", "pretend_printer_load", "pretend_printer_report", "pretend_printer_state", "pretend_printer_remove", "web_list", "web_read", "web_click", "web_set", "web_scroll", "web_wait",
                               "canvas_state", "canvas_click", "canvas_drag", "canvas_key", "widget_key", "widget_drag", "menu_list", "menu_choose"})
        CHECK(text.find(served) != std::string::npos);
    // Upstream's commands the port has not brought yet.
    for (const char* absent : {"dialog_auto_answer", "tool_call", "tool_list", "tool_describe", "window_save_screenshot", "recording_",
                               "widget_set_value", "keyboard_press", "mouse_gesture", "page_buttons", "script_run", "replay_", "action_run", "preset_save", "preset_delete", "preferences_", "object_settings", "project_export", "plate_export", "export_sla"})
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

// Edge: a menu or a multi-file picker reached past the helpers would run a loop of the system's own in a test copy, or
// give its opener an empty list there (AgentMenu.hpp, AgentPicker.hpp).
TEST_CASE("Edge: no call site opens a popup menu or reads a picker's files past the helpers", "[AgentTestMode][Edge]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src" / "slic3r";
    REQUIRE(fs::is_directory(root / "GUI"));
    // Plater::PopupMenu() wraps popup_menu(): its declarations and the calls of it are fine.
    static const std::vector<std::string> wrapper{"bool Plater::PopupMenu(", "bool PopupMenu(wxMenu", "plater()->PopupMenu(", "plater->PopupMenu(", "q->PopupMenu("};
    std::vector<std::string> raw;
    int                      wrapped = 0;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const fs::path&   file = it->path();
        const std::string ext  = file.extension().string();
        if (!fs::is_regular_file(file) || (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm"))
            continue;
        if (file.stem() == "AgentMenu" || file.stem() == "AgentPicker")
            continue;
        boost::nowide::ifstream in(file.string().c_str());
        std::string             line;
        for (int number = 1; std::getline(in, line); ++number) {
            const std::string code  = line.substr(0, line.find("//"));
            const std::size_t at    = code.find("PopupMenu(");
            const bool        opens = at != std::string::npos && (at == 0 || !Slic3r::is_ascii_alnum(static_cast<unsigned char>(code[at - 1])));
            const bool        known = opens && std::any_of(wrapper.begin(), wrapper.end(), [&code](const std::string& w) { return code.find(w) != std::string::npos; });
            wrapped += known ? 1 : 0;
            if ((opens && !known) || code.find("GetPopupMenuSelectionFromUser(") != std::string::npos || code.find(".GetPaths(") != std::string::npos ||
                code.find("->GetPaths(") != std::string::npos)
                raw.push_back(file.string() + ":" + std::to_string(number));
        }
    }
    INFO("use popup_menu / popup_menu_selection (AgentMenu.hpp) and AgentPicker::picked_paths (AgentPicker.hpp)");
    CHECK(raw == std::vector<std::string>{});
    CHECK(wrapped >= 5); // the scan read the files
}

// Edge: what the two searches and the sandbox preference do differently in a test copy hangs on the mode, so a normal
// start keeps a search closing by itself and the checkbox taking the user's click.
TEST_CASE("Edge: the two searches and the sandbox preference change in agent test mode only", "[AgentTestMode][Edge]")
{
    const auto text = [](const char* file) {
        boost::nowide::ifstream in((boost::filesystem::path(EDGE_SOURCE_DIR) / "src" / "slic3r" / "GUI" / file).string().c_str());
        std::string             all, line;
        while (std::getline(in, line)) {
            line = line.substr(0, line.find("//"));
            for (char c : line)
                if (c != ' ' && c != '\r')
                    all += c;
        }
        return all;
    };
    const auto count = [](const std::string& all, const std::string& what) {
        int n = 0;
        for (std::size_t at = all.find(what); at != std::string::npos; at = all.find(what, at + 1))
            ++n;
        return n;
    };
    const std::string search = text("Search.cpp");
    // Once in the settings search (SearchDialog), once in the object list's (SearchObjectDialog).
    const std::size_t second = search.find("SearchObjectDialog::SearchObjectDialog(");
    REQUIRE(second != std::string::npos);
    for (const std::string& part : {search.substr(0, second), search.substr(second)}) {
        CHECK(count(part, "if(AgentTestMode::enabled()&&search_line->IsShownOnScreen())return;") == 1);
        CHECK(count(part, "if(AgentTestMode::enabled())Bind(wxEVT_CLOSE_WINDOW,") == 1);
        CHECK(count(part, "wxEVT_CLOSE_WINDOW") == 1);
    }
    CHECK(count(text("Preferences.cpp"), "[](boolwant,bool){returnwant&&!AgentTestMode::refuse(") == 1);
}

// A reply that tells the agent to call a command must name one this build registers. Upstream's texts name commands
// the port has not brought; the scan is of the code (comments cut off) of the MCP sources that are wired in.
TEST_CASE("Edge: no agent-facing text names a command this build does not register", "[Mcp][Edge]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src" / "slic3r" / "GUI" / "Mcp";
    REQUIRE(fs::is_directory(root / "Tools"));
    static const std::vector<std::string> absent{"dialog_auto_answer", "tool_describe", "tool_list", "widget_set_value", "keyboard_press",
                                                 "mouse_gesture", "page_buttons", "script_run", "replay_export", "replay_run", "action_run",
                                                 "recording_", "preferences_get", "preferences_set", "project_export", "window_open",
                                                 "window_save_screenshot", "object_fix", "webview_run", "preset_save", "preset_delete"};
    std::vector<std::string> named;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const fs::path&   file = it->path();
        const std::string ext  = file.extension().string();
        const std::string stem = file.stem().string();
        if (!fs::is_regular_file(file) || (ext != ".cpp" && ext != ".hpp"))
            continue;
        // Upstream's replay and journal are compiled and tested but not wired to any command.
        if (stem == "McpReplay" || stem == "McpJournal")
            continue;
        boost::nowide::ifstream in(file.string().c_str());
        std::string             line;
        for (int number = 1; std::getline(in, line); ++number) {
            const std::string code = line.substr(0, line.find("//"));
            for (const std::string& name : absent)
                if (code.find(name) != std::string::npos)
                    named.push_back(file.filename().string() + ":" + std::to_string(number) + " " + name);
        }
    }
    CHECK(named == std::vector<std::string>{});
}

// MCP port phase 3: the automation acts inside the app (wx events, handlers called in-process). Nothing in the
// source tree may drive the desktop's own pointer or keyboard, which would reach whatever the person has in front.
// The scan is of every source file, so an input command added later cannot bring such a call in unseen.
namespace {

bool scan_ident(char c) { return Slic3r::is_ascii_alnum(static_cast<unsigned char>(c)) || c == '_'; }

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

// Every call that opens a socket or a client's connection has an AgentTestMode::refuse not far above it, or is on the
// list below with the reason it needs none: a page of the app or a plug-in can lead to any of them. A scan of the text:
// it looks for the spellings in `raw` and at the lines above, not at which function they are in, so it catches a new
// call with no refusal near it and does not prove that a refusal is the right one.
TEST_CASE("Agent test mode: a connect call without a refusal near it is a known one", "[AgentTestMode]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src" / "slic3r";
    REQUIRE(fs::is_directory(root / "GUI"));
    static const std::map<std::string, int> allowed{
        {"DiscordIPC.cpp", 1},         // a local socket file
        {"ElegooCc2.cpp", 1},          // the transport's own connect() asks (ElegooCc2Net.cpp)
        {"ElegooLink.cpp", 1},         // WebSocketClient asks
        {"HttpServer.cpp", 1},         // this process's own page server
        {"LoopbackAcceptLoop.cpp", 1}, // loopback
        {"MoonRaker.cpp", 1},          // UDP, asks the system for the own address; sends nothing
        {"RemoteHub.cpp", 2},          // the same, and go2rtc on 127.0.0.1
        {"RemoteSnapmaker.cpp", 1},    // the same as MoonRaker.cpp
        {"SSWCP.cpp", 1},              // the log console on 127.0.0.1
        {"U1MoonrakerProbe.cpp", 1},   // run(), the only way in, asks for the host
        {"U1WsRoute.cpp", 1},          // MoonrakerWs asks
    };
    const std::regex             raw(R"(\basync_connect\(|\b(asio|net)::connect\(|(^|[^\w.>])::connect\(\w+, *(\(|reinterpret)|\w\.connect\(|\b(client_|m_client|ws)->connect\()");
    static constexpr std::size_t kAbove = 75; // lines
    std::vector<std::string>     open;
    std::map<std::string, int>   listed;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const std::string ext = it->path().extension().string();
        if (!fs::is_regular_file(it->path()) || (ext != ".cpp" && ext != ".hpp" && ext != ".mm"))
            continue;
        boost::nowide::ifstream in(it->path().string().c_str());
        std::size_t             asked = 0, number = 0;
        for (std::string line; std::getline(in, line);) {
            ++number;
            const std::string code = line.substr(0, line.find("//"));
            if (code.find("AgentTestMode::refuse") != std::string::npos)
                asked = number;
            if (code.find("connect(") == std::string::npos || !std::regex_search(code, raw) || (asked != 0 && number - asked <= kAbove))
                continue;
            const std::string name = it->path().filename().string();
            if (const auto known = allowed.find(name); known == allowed.end() || ++listed[name] > known->second)
                open.push_back(name + ":" + std::to_string(number));
        }
    }
    INFO("ask AgentTestMode::refuse_host() before connecting (libslic3r/AgentTestMode.hpp)");
    CHECK(open == std::vector<std::string>{});
}

// Functions a unit test cannot run without the app, a hub or a printer: their source asks first.
TEST_CASE("Agent test mode: what only the running app reaches asks before it acts", "[AgentTestMode]")
{
    struct Site
    {
        const char *file, *function, *asks, *acts;
    };
    for (const Site& site : {
             Site{"GUI/RemoteHub.cpp", "static long spawn_process(", "refuse(\"starting a hub helper program\")", "CreateProcessW("},
             Site{"GUI/RemoteHub.cpp", "static void relay_h264(", "refuse_host(host, \"camera stream relay\")", "resolver.resolve("},
             Site{"GUI/RemoteTimelapse.cpp", "void moon_video(", "refuse_host(ht.host, \"timelapse video from a printer\")", "tcp::socket "},
             Site{"GUI/NetworkTestDialog.cpp", "::test_telnet(", "refuse_host(server.ToStdString(), \"network test connection\")", "async_connect("},
             Site{"GUI/GUI_App.cpp", "int GUI_App::download_plugin(", "refuse(\"downloading a plug-in\")", "Http::get("},
             Site{"GUI/Widgets/WebView.cpp", "bool WebView::RunScriptForResult(", "AgentTestMode::enabled()", "->ExecuteScript("},
             Site{"GUI/GLCanvas3D.cpp", "bool GLCanvas3D::agent_send_mouse(", "AgentTestMode::enabled()", "HandleWindowEvent("},
             Site{"GUI/GLCanvas3D.cpp", "bool GLCanvas3D::agent_send_key(", "AgentTestMode::enabled()", "HandleWindowEvent("},
         }) {
        INFO(site.file << " " << site.function);
        boost::nowide::ifstream in((boost::filesystem::path(EDGE_SOURCE_DIR) / "src" / "slic3r" / site.file).string().c_str());
        REQUIRE(in);
        const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::size_t from = text.find(site.function);
        REQUIRE(from != std::string::npos);
        const std::size_t asks = text.find(site.asks, from), acts = text.find(site.acts, from);
        REQUIRE(asks != std::string::npos);
        REQUIRE(acts != std::string::npos);
        CHECK(asks < acts);
    }
}
#endif

// MCP port phase 4: a screenshot is made from the app's own windows (a framebuffer render of the 3D view, and a
// window printing itself into memory). Nothing in the source tree may read the screen, the desktop, a monitor or
// another program's window. The scan is of every source file, so a capture path added later cannot bring one in.
#ifdef EDGE_SOURCE_DIR
namespace {

std::string without_spaces(const std::string& code)
{
    std::string out;
    for (char c : code)
        if (c != ' ' && c != '\t')
            out += c;
    return out;
}

// Whether `name(` is called in the line (spaces removed): not as part of a longer identifier.
bool calls(const std::string& packed, const std::string& name)
{
    for (std::size_t at = packed.find(name + "("); at != std::string::npos; at = packed.find(name + "(", at + 1))
        if (at == 0 || !scan_ident(packed[at - 1]))
            return true;
    return false;
}

// An API whose only use is to capture a screen, a monitor or a window through the window system: Windows Graphics
// Capture, desktop duplication, CoreGraphics and ScreenCaptureKit captures, X11 and GDK reads of a window or the
// root window. Any use at all.
bool capture_api(const std::string& code)
{
    static const std::vector<std::string> names{"GraphicsCaptureItem", "GraphicsCaptureSession", "Direct3D11CaptureFramePool",
                                                "CreateForMonitor", "IDXGIOutputDuplication", "DuplicateOutput",
                                                "CGWindowListCreateImage", "CGDisplayCreateImage", "CGDisplayStream",
                                                "SCScreenshotManager", "SCStream", "SCShareableContent", "XGetImage",
                                                "XShmGetImage", "XCompositeNameWindowPixmap", "gdk_pixbuf_get_from_window",
                                                "gdk_get_default_root_window", "gdk_screen_get_root_window"};
    for (const std::string& name : names)
        if (code.find(name) != std::string::npos)
            return true;
    return false;
}

// A device context of the whole screen or of a window's frame, or the desktop window's handle.
bool holds_screen_dc(const std::string& code)
{
    const std::string packed = without_spaces(code);
    if (packed.find("wxScreenDC") != std::string::npos)
        return true;
    for (const char* whole : {"GetDC(nullptr)", "GetDC(NULL)", "GetDC(0)"})
        for (std::size_t at = packed.find(whole); at != std::string::npos; at = packed.find(whole, at + 1))
            if (at == 0 || !scan_ident(packed[at - 1]))
                return true;
    for (const char* name : {"GetDesktopWindow", "GetWindowDC", "CreateDC", "CreateDCW", "CreateDCA"})
        if (calls(packed, name))
            return true;
    return false;
}

// A call that copies pixels out of a device context.
bool copies_pixels(const std::string& code)
{
    const std::string packed = without_spaces(code);
    for (const char* name : {"BitBlt", "StretchBlt", "Blit", "StretchBlit", "GetPixel", "GetDIBits", "GetAsBitmap"})
        if (calls(packed, name))
            return true;
    return false;
}

bool prints_window(const std::string& code) { return calls(without_spaces(code), "PrintWindow"); }

} // namespace

TEST_CASE("Phase 4: the scan for screen reads finds them and leaves look-alikes", "[AgentTestMode][Mcp]")
{
    for (const char* api : {"auto item = GraphicsCaptureItem::CreateFromVisual(v);", "interop->CreateForMonitor(monitor, iid, &item);",
                            "CGImageRef image = CGWindowListCreateImage(bounds, option, id, kCGWindowImageDefault);",
                            "[SCShareableContent getShareableContentWithCompletionHandler:handler];",
                            "XImage* image = XGetImage(display, root, 0, 0, w, h, AllPlanes, ZPixmap);",
                            "GdkPixbuf* p = gdk_pixbuf_get_from_window(gdk_get_default_root_window(), 0, 0, w, h);",
                            "hr = output->DuplicateOutput(device, &duplication);"}) {
        INFO(api);
        CHECK(capture_api(api));
    }
    for (const char* dc : {"wxScreenDC dc;", "HDC screen = ::GetDC(nullptr);", "HDC hDC = GetDC(NULL);", "HDC dc = GetDC( 0 );",
                           "HWND desktop = ::GetDesktopWindow();", "HDC frame = GetWindowDC(hwnd);",
                           "HDC display = CreateDCW(L\"DISPLAY\", nullptr, nullptr, nullptr);"}) {
        INFO(dc);
        CHECK(holds_screen_dc(dc));
    }
    for (const char* copy : {"::BitBlt(memory, 0, 0, w, h, screen, x, y, SRCCOPY);", "memdc.Blit({0, 0}, sz, &dc, {0, 0});",
                             "StretchBlt(dst, 0, 0, w, h, src, 0, 0, sw, sh, SRCCOPY);", "COLORREF c = GetPixel(dc, x, y);",
                             "wxBitmap shot = dc.GetAsBitmap();"}) {
        INFO(copy);
        CHECK(copies_pixels(copy));
    }
    CHECK(prints_window("const bool ok = ::PrintWindow(hwnd, memory, flags) != 0;"));
    // Look-alikes: a window's own DC, a memory DC, a client DC, our own functions.
    for (const char* other : {"HDC memory = ::CreateCompatibleDC(nullptr);", "HDC dc = ::GetDC(hwnd);", "wxClientDC dc(this);",
                              "wxMemoryDC memdc;", "bool print_window(HWND hwnd, int width, int height);", "HDC dc = GetDC(m_hwnd);",
                              "image.GetSubImage(rect);", "ok = MyPrintWindow(hwnd);"}) {
        INFO(other);
        CHECK_FALSE(capture_api(other));
        CHECK_FALSE(holds_screen_dc(other));
        CHECK_FALSE(copies_pixels(other));
        CHECK_FALSE(prints_window(other));
    }
}

TEST_CASE("Phase 4: no call site reads the screen, the desktop or another program's window", "[AgentTestMode][Mcp]")
{
    namespace fs = boost::filesystem;
    const fs::path root = fs::path(EDGE_SOURCE_DIR) / "src";
    REQUIRE(fs::is_directory(root / "slic3r" / "GUI" / "Mcp"));
    // Files that hold a screen DC or the desktop window today, none of them to copy pixels: text measuring
    // (FlashForge widgets), a font's metrics (Emboss), the system DPI (GUI_Utils) and dark mode's theme calls.
    // A new file here is a new reader of the screen and needs a look before it joins the list.
    const std::vector<std::string> screen_dc_files{"Emboss.cpp", "DeviceListPanel.cpp", "FFWebViewPanel.cpp", "GUI_Utils.cpp", "FFButton.cpp",
                                                   "dark_mode.cpp"};
    // DeviceListPanel.cpp measures text with a screen DC in one function and, in another, copies its own paint DC
    // into a bitmap. No other file with a screen DC may copy pixels at all.
    const std::string screen_dc_with_copy = "DeviceListPanel.cpp";
    // PrintWindow asks one window to draw itself into a bitmap. Both callers pass the handle of a wx window of this
    // process: the AMS preview tool, and the MCP window capture, which also checks the handle's process.
    const std::vector<std::string> print_window_files{"AmsUiPreview.cpp", "WindowCapture.cpp"};

    const auto listed = [](const std::vector<std::string>& names, const fs::path& file) {
        return std::find(names.begin(), names.end(), file.filename().string()) != names.end();
    };
    std::vector<std::string> apis, screen_dcs, copies, prints;
    for (fs::recursive_directory_iterator it(root), end; it != end; ++it) {
        const fs::path&   file = it->path();
        const std::string ext  = file.extension().string();
        if (!fs::is_regular_file(file) || (ext != ".cpp" && ext != ".hpp" && ext != ".h" && ext != ".mm" && ext != ".m"))
            continue;
        boost::nowide::ifstream  in(file.string().c_str());
        std::string              line;
        bool                     has_screen_dc = false;
        std::vector<std::string> file_copies;
        for (int number = 1; std::getline(in, line); ++number) {
            const std::string code  = line.substr(0, line.find("//"));
            const std::string where = file.string() + ":" + std::to_string(number);
            if (capture_api(code))
                apis.push_back(where);
            if (holds_screen_dc(code)) {
                has_screen_dc = true;
                if (!listed(screen_dc_files, file))
                    screen_dcs.push_back(where);
            }
            if (copies_pixels(code))
                file_copies.push_back(where);
            if (prints_window(code) && !listed(print_window_files, file))
                prints.push_back(where);
        }
        if (has_screen_dc && file.filename().string() != screen_dc_with_copy)
            copies.insert(copies.end(), file_copies.begin(), file_copies.end());
        if (has_screen_dc && file.filename().string() == screen_dc_with_copy)
            CHECK(file_copies.size() <= 1);
    }
    INFO("a picture comes from the app's own windows: GLCanvas3D::render_and_capture() and Mcp/WindowCapture.cpp");
    CHECK(apis == std::vector<std::string>{});
    CHECK(screen_dcs == std::vector<std::string>{});
    CHECK(copies == std::vector<std::string>{});
    CHECK(prints == std::vector<std::string>{});
}
#endif
