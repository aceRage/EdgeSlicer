#include <catch2/catch.hpp>

// Edge: the web page commands (Mcp/Tools/WebTools.cpp) - what they refuse, which page they may touch, what is masked
// - and that what a click in one of the app's own pages can start reaches nothing outside this computer in agent test
// mode. The page script itself runs against the shipped pages in tests/phone/mcp_web_pages_gate.js.

#include "slic3r/GUI/AgentLaunch.hpp"
#include "slic3r/GUI/BambuCamRelay.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/ElegooCamRelay.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/WebPageRules.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/Utils/Http.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <boost/asio.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

const std::vector<const char*> kWebTools{"web_list", "web_read", "web_click", "web_set", "web_scroll", "web_wait"};

const NativeCommand& tool(const char* name)
{
    const NativeCommand* found = edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

json example_args(const std::string& name)
{
    if (name == "web_click" || name == "web_scroll")
        return {{"ref", "p1.1.1"}};
    if (name == "web_set")
        return {{"ref", "p1.1.1"}, {"value", "x"}};
    return json::object();
}

// Records whether a handler got as far as the UI thread; nothing runs there.
struct NoUi : ToolContext
{
    int         ui_calls = 0;
    std::string id;
    json        run_ui(const std::function<json()>&) override
    {
        ++ui_calls;
        throw ToolFailure("no ui", {{"code", "no_ui"}});
    }
    json              observe_ui(const std::function<json()>& fn) override { return run_ui(fn); }
    const std::string& job_id() const override { return id; }
    bool               cancelled() const override { return false; }
    ToolResult         call_child(const std::string&, const json&) override { return ToolResult::error("no child"); }
    std::set<std::string> lineage() const override { return {}; }
    void                  set_journal_args(json) override {}
    void                  begin_operation() override {}
};

std::string code_of(const char* name, ToolContext& ctx)
{
    try {
        tool(name).run(example_args(name), ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", std::string()) : std::string();
    } catch (const std::logic_error&) {
        return "needs_runtime"; // past the mode check, where the running app's parts are asked for
    }
    return "ran";
}

std::string verdict(const std::string& url, bool own = true)
{
    const PageVerdict v = page_verdict(url, own);
    CHECK(v.allowed == v.code.empty());
    CHECK(v.allowed == v.message.empty());
    return v.allowed ? v.page : v.code;
}

std::string masked(const std::string& text) { return mask_page_text(text, "0a1b2c3d4e5f"); }

// What an HTTP server on this computer answers to `request`; empty when it did not answer in time.
std::string ask_loopback(int port, const std::string& request)
{
    namespace asio = boost::asio;
    asio::io_context      ioc;
    asio::ip::tcp::socket s(ioc);
    s.connect({asio::ip::make_address("127.0.0.1"), (unsigned short) port});
    asio::write(s, asio::buffer(request));
    std::string               out;
    char                      buf[1024];
    boost::system::error_code result;
    std::function<void()>     more = [&] {
        s.async_read_some(asio::buffer(buf), [&](const boost::system::error_code& ec, std::size_t n) {
            result = ec;
            out.append(buf, n);
            if (!ec)
                more();
        });
    };
    more();
    ioc.run_for(std::chrono::seconds(5));
    return out;
}

} // namespace

TEST_CASE("web page commands: registered as reads and as input", "[Mcp][McpWeb]")
{
    for (const char* name : {"web_list", "web_read", "web_wait"}) {
        INFO(name);
        CHECK(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Inspect);
    }
    for (const char* name : {"web_click", "web_set", "web_scroll"}) {
        INFO(name);
        CHECK_FALSE(tool(name).read_only);
        // As widget_click: an open dialog's own page takes a click; the handler refuses every other page then.
        CHECK(tool(name).guard == GuardClass::Recover);
        CHECK_FALSE(tool(name).journal); // its refs mean nothing in a replay
    }
    // No argument takes a script, a selector or an address.
    for (const char* name : kWebTools)
        for (const char* key : {"script", "javascript", "js", "expression", "selector", "url", "href"}) {
            INFO(name << " " << key);
            CHECK_FALSE(tool(name).input_schema["properties"].contains(key));
            json args = example_args(name);
            args[key] = "x";
            CHECK_FALSE(validate_arguments(tool(name).input_schema, args).empty());
        }
    for (const char* name : kWebTools)
        CHECK(validate_arguments(tool(name).input_schema, example_args(name)).empty());
}

TEST_CASE("web page commands: refused outside agent test mode, before anything else", "[Mcp][McpWeb][AgentTestMode]")
{
    for (const char* name : kWebTools) {
        INFO(name);
        {
            AgentTestMode::ScopedForTests off(false);
            NoUi                          ctx;
            CHECK(code_of(name, ctx) == "not_test_mode");
            CHECK(ctx.ui_calls == 0);
        }
        // The same call gets past that check in the mode, so the refusal above is the mode's.
        AgentTestMode::ScopedForTests on;
        NoUi                          ctx;
        const std::string             code = code_of(name, ctx);
        CHECK((code == "no_ui" || code == "needs_runtime"));
    }
}

TEST_CASE("web page commands: only the app's own pages", "[Mcp][McpWeb]")
{
    CHECK(verdict("http://localhost:13618/web/orca/stream_center.html?edge_page_token=abc#x") == "orca/stream_center.html");
    CHECK(verdict("http://127.0.0.1:13618/web/dialog/PluginsConfig/index.html") == "dialog/PluginsConfig/index.html");
    CHECK(verdict("file:///C:/Program%20Files/EdgeSlicer/resources/web/home/index.html") == "home/index.html");
    CHECK(verdict("file:///opt/EdgeSlicer/resources/web/guide/21/index.html?x=1") == "guide/21/index.html");

    // Not own: whatever the address looks like (a printer, a vendor site, the hub on this computer).
    for (const char* url : {"http://192.0.2.1/", "https://example.invalid/web/home/index.html", "http://127.0.0.1:13640/web/orca/hub.html",
                            "http://localhost:13618/web/home/index.html", "file:///C:/resources/web/home/index.html"}) {
        INFO(url);
        CHECK(verdict(url, false) == "foreign_page");
    }
    // Own server or folder, but no page of resources/web.
    for (const char* url : {"http://localhost:13618/localfile/C:/x.html", "http://localhost:13618/", "http://localhost:13618",
                            "http://localhost:13618/web/../localfile/x.html", "http://localhost:13618/web/%2e%2e/localfile/x.html",
                            "http://localhost:13618/web/..%5clocalfile", "https://localhost:13618/web/home/index.html",
                            "file:///C:/other/index.html", "javascript:alert(1)", "data:text/html,x"}) {
        INFO(url);
        CHECK(verdict(url) == "foreign_page");
    }
    CHECK(verdict("") == "empty_page");
    CHECK(verdict("about:blank") == "empty_page"); // what a plug-in's own window shows
    CHECK(verdict("about:blank", false) == "empty_page");
    CHECK(verdict("http://localhost:13618/web/login/index.html") == "login_page");
    CHECK(verdict("http://localhost:13618/web/Login/error.html") == "login_page");
    CHECK(verdict("http://localhost:13618/web/flutter_web/index.html?path=discovery") == "canvas_page");
    // A refusal does not say the address.
    CHECK(page_verdict("http://192.0.2.77/ui?token=t0k", false).message.find("192") == std::string::npos);
    CHECK(page_address("http://h/web/a.html?t=1#b") == "http://h/web/a.html");
}

TEST_CASE("web page commands: refs", "[Mcp][McpWeb]")
{
    const auto r = parse_web_ref("p3.7.12");
    REQUIRE(r);
    CHECK((r->view == 3 && r->document == 7 && r->element == 12));
    CHECK(format_web_ref(*r) == "p3.7.12");
    for (const char* bad : {"", "p", "p3", "p3.7", "w12", "p3.7.12.1", "p3.7.x", "p0.1.1", " p3.7.12", "p3.7.12 ", "p-3.7.12", "p99999999999999999999.1.1"})
        CHECK_FALSE(parse_web_ref(bad));
    CHECK(parse_view_ref("p3") == std::optional<std::uint64_t>(3));
    for (const char* bad : {"", "p", "3", "p3.7.12", "p3;", "w3"})
        CHECK_FALSE(parse_view_ref(bad));
}

TEST_CASE("web page commands: a caller's words reach the page as data only", "[Mcp][McpWeb]")
{
    const std::string nasty = "\"}); alert(1); //\n</script>'`${x}\xE2\x80\xA8";
    const json        request{{"op", "set"}, {"value", nasty}};
    const std::string script = page_script(request), plain = page_script(json::object());
    const std::string code = plain.substr(0, plain.size() - 4); // without "({})"
    REQUIRE(script.compare(0, code.size(), code) == 0);          // the code is the same whatever is asked
    const std::string argument = script.substr(code.size());
    REQUIRE((argument.front() == '(' && argument.back() == ')'));
    CHECK(json::parse(argument.substr(1, argument.size() - 2)) == request);
    for (char c : argument)
        CHECK((c >= 0x20 && c < 0x7f));
    for (const char* never : {"localStorage", "sessionStorage", "indexedDB", "document.cookie", "eval(", "new Function", "fetch(", "XMLHttpRequest",
                              "WebSocket", "postMessage", "contentDocument", "contentWindow", "location.search"}) {
        INFO(never);
        CHECK(code.find(never) == std::string::npos);
    }
    CHECK(code.find("innerHTML") == std::string::npos);
}

// An apostrophe in one of the script's messages ends its string, and then no page can be read or clicked at all.
// tests/phone/mcp_web_pages_gate.js runs the script; this catches the slip without a browser.
TEST_CASE("web page commands: the script's strings are closed on their line", "[Mcp][McpWeb]")
{
    std::istringstream lines(page_script(json::object()));
    for (std::string line; std::getline(lines, line);) {
        int quotes = 0;
        for (std::size_t i = 0; i < line.size(); ++i) {
            if (line[i] == '\\')
                ++i; // an escaped character, in a string or a pattern
            else if (line.compare(i, 2, "//") == 0 && (i == 0 || line[i - 1] == ' '))
                break; // a comment
            else if (line[i] == '\'')
                ++quotes;
        }
        INFO(line);
        CHECK(quotes % 2 == 0);
    }
}

TEST_CASE("web page commands: secrets in a page's text are masked", "[Mcp][McpWeb]")
{
    CHECK(masked("x 0a1b2c3d4e5f y") == "x [masked] y"); // the page server's own token
    CHECK(masked("Open http://user:pw@192.0.2.1:1984/r/abc/cam?t=1 now") == "Open http://192.0.2.1:1984/[masked] now");
    CHECK(masked("https://example.com/ and rtsps://bblp:12345678@h/streaming") == "https://example.com/ and rtsps://h/[masked]");
    CHECK(masked("host:13640/r/shorttok/index") == "host:13640/r/[masked]/index");
    CHECK(masked("Access code: 12345678, ok") == "Access code: [masked], ok");
    CHECK(masked("token=abc&x=1") == "token=[masked]&x=1");
    CHECK(masked("API key : \"k1\"") == "API key : \"[masked]\"");
    CHECK(masked("PIN: 0042") == "PIN: [masked]");
    CHECK(masked("Serial number | 5") == "Serial number | 5");
    CHECK(masked("01P00A123456789") == "[masked]");                      // a printer's serial number
    CHECK(masked("k 9f86d081884c7d659a2feaa0c55ad015 k") == "k [masked] k");
    CHECK(masked("AbCd3fGh1jKlMn0pQrStUv-x_yZ12345") == "[masked]");
    CHECK(masked("part_9f86d081884c7d659a2feaa0c55ad015.stl") == "part_[masked].stl");
    // What a page says every day stays.
    for (const char* same : {"3DBenchy_PLA_0.2mm_1h20m.gcode.3mf", "Bambu Lab H2C 0.4 nozzle", "Oct 12 14:03", "Spin: 3", "The access code is on the printer",
                             "Snapmaker U1 (0.4 nozzle)", "0.20mm Standard @Snapmaker", "1.234.567", "FilamentSettingsOverrides", "20231201", "Vendors",
                             "D:/Models/Calibration cubes/cube.stl"}) {
        INFO(same);
        CHECK(masked(same) == same);
    }
    const json reply = mask_page_json({{"nodes", json::array({{{"n", 3u}, {"name", "Access code: 87654321"}, {"state", json::array({"0a1b2c3d4e5f"})}}})},
                                       {"boxes", json::array({{{"text", "token=q1"}}})}},
                                      "0a1b2c3d4e5f");
    CHECK(reply.dump().find("87654321") == std::string::npos);
    CHECK(reply.dump().find("0a1b2c3d4e5f") == std::string::npos);
    CHECK(reply.dump().find("q1") == std::string::npos);
    CHECK(reply["nodes"][0]["n"] == 3u);
}

TEST_CASE("web page commands: the lines of a page", "[Mcp][McpWeb]")
{
    const json nodes = json::array({{{"n", 1u}, {"role", "button"}, {"name", "Vendors"}, {"id", "rail"}, {"depth", 0u}, {"state", json::array({"selected"})}},
                                    {{"n", 2u}, {"role", "field"}, {"name", "Search\nhere"}, {"value", ""}, {"tip", "Find"}, {"depth", 1u}, {"state", json::array()}},
                                    {{"role", "frame"}, {"name", "Plugin"}, {"note", "not read"}, {"depth", 0u}}});
    std::size_t shown = 0, omitted = 0;
    CHECK(format_page_nodes(nodes, 3, 7, "", 10, shown, omitted) == "[p3.7.1] button \"Vendors\" #rail (selected)\n"
                                                                     "  [p3.7.2] field \"Search here\" = \"\" tip \"Find\"\n"
                                                                     "frame \"Plugin\" not read\n");
    CHECK((shown == 3 && omitted == 0));
    CHECK(format_page_nodes(nodes, 3, 7, "SEARCH", 10, shown, omitted) == "[p3.7.2] field \"Search here\" = \"\" tip \"Find\"\n");
    format_page_nodes(nodes, 3, 7, "", 2, shown, omitted);
    CHECK((shown == 2 && omitted == 1));
    CHECK(format_page_nodes(json("x"), 3, 7, "", 2, shown, omitted).empty());
}

TEST_CASE("web page commands: the script channel is shut outside agent test mode", "[Mcp][McpWeb][AgentTestMode]")
{
    AgentTestMode::ScopedForTests off(false);
    bool                          called = false;
    CHECK_FALSE(WebView::RunScriptForResult(nullptr, "1", [&](bool, const std::string&) { called = true; }));
    CHECK_FALSE(called);
}

// What a click in one of the app's own pages can start. Each case is one of the functions such an action ends in; the
// others have their own tests: HTTP in general (agent_test_mode_http_tests.cpp), Bambu Connect (bambu_connect_tests.cpp),
// post-processing programs (post_processor_tests.cpp), and the web views' own network (webview2_args_tests.cpp).
TEST_CASE("Agent test mode: what a web page can start stays on this computer", "[Mcp][McpWeb][AgentTestMode]")
{
    AgentTestMode::ScopedForTests on;
    const auto                    start  = std::chrono::steady_clock::now();
    unsigned long                 before = AgentTestMode::refused_count();
    const auto                    refused = [&before] {
        const unsigned long now = AgentTestMode::refused_count();
        const bool          one = now > before;
        before                  = now;
        return one;
    };

    SECTION("Printers page: pause, resume and stop")
    {
        for (const char* action : {"pause", "resume", "stop"}) {
            const auto reply = RemoteAccess::get().monitor_control("any", action, true);
            CHECK(reply.first == 403);
            CHECK(reply.second.find(AgentTestMode::refusal("printer control")) != std::string::npos);
            CHECK(refused());
        }
    }
    SECTION("Stream page: a FlashForge printer's details; Home: a vendor's or a vault's request")
    {
        for (const char* url : {"http://192.0.2.1:8898/detail", "https://example.invalid/api/v1/models"}) {
            std::string error;
            Http::post(url).on_error([&](std::string, std::string e, unsigned) { error = e; }).perform_sync();
            CHECK(error == AgentTestMode::refusal("HTTP request to another host"));
            CHECK(refused());
        }
    }
    SECTION("Stream page: a Bambu camera through the relay")
    {
        const int port = BambuCamRelay::get().port();
        REQUIRE(port > 0);
        const std::string reply = ask_loopback(port, "GET /bambu?ip=192.0.2.1&code=12345678 HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
        CHECK(reply.rfind("HTTP/1.1 403", 0) == 0);
        CHECK(refused());
    }
    SECTION("Stream page: an Elegoo camera through the relay")
    {
        namespace asio = boost::asio;
        asio::io_context        ioc;
        asio::ip::tcp::acceptor acceptor(ioc, {asio::ip::make_address("127.0.0.1"), 0});
        asio::ip::tcp::socket   client(ioc), server(ioc);
        client.connect(acceptor.local_endpoint());
        acceptor.accept(server);
        ElegooCam::serve_client(server, "/elegoo?ip=192.0.2.1");
        boost::system::error_code ec;
        server.close(ec);
        std::string reply;
        asio::read(client, asio::dynamic_buffer(reply), ec);
        CHECK(reply.rfind("HTTP/1.1 503", 0) == 0);
        CHECK(refused());
    }
    SECTION("Links and folders")
    {
        CHECK_FALSE(launch_default_browser("https://example.invalid/"));
        CHECK(refused());
        CHECK_FALSE(launch_default_application("https://example.invalid/"));
        CHECK(refused());
        desktop_open_any_folderEx("C:/nowhere/at/all.stl");
        CHECK(refused());
        desktop_open_folder("C:/nowhere/at/all");
        CHECK(refused());
    }
    // Refused, not failed: a connection to the TEST-NET address would hang until its timeout.
    CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
}
