#include <catch2/catch.hpp>

// Edge (mcp gaps PR-16): layer_command and get_gcode_text as this build registers them, and what is refused while a
// .gcode file is open in the viewer. Nothing here runs the app: the slider's own functions are checked live.

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/LayerCommandRules.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/UiInvoker.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <functional>
#include <set>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

const NativeCommand& tool(const std::string& name)
{
    const NativeCommand* found = edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

std::string check(const char* name, const char* args) { return validate_arguments(tool(name).input_schema, json::parse(args)); }

// Counts the closures that would have reached the app and runs none.
struct NoUi : ToolContext
{
    int         ui_calls = 0;
    std::string id;
    json        run_ui(const std::function<json()>&) override
    {
        ++ui_calls;
        throw ToolFailure("no ui", {{"code", "no_ui"}});
    }
    json               observe_ui(const std::function<json()>& fn) override { return run_ui(fn); }
    const std::string& job_id() const override { return id; }
    bool               cancelled() const override { return false; }
    ToolResult         call_child(const std::string&, const json&) override { return ToolResult::error("no child"); }
    std::set<std::string> lineage() const override { return {}; }
    void                  set_journal_args(json) override {}
    void                  begin_operation() override {}
};

std::string code_of(const std::string& name, const json& args, ToolContext& ctx)
{
    try {
        tool(name).run(args, ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", std::string()) : std::string();
    }
    return "ran";
}

} // namespace

TEST_CASE("layer_command changes, get_gcode_text reads, and their arguments are bounded", "[Mcp][McpPreview]")
{
    CHECK(tool("layer_command").guard == GuardClass::Mutate);
    CHECK_FALSE(tool("layer_command").read_only);
    CHECK(tool("get_gcode_text").guard == GuardClass::Inspect);
    CHECK(tool("get_gcode_text").read_only);
    // Gated the same way.
    CHECK(tool("get_gcode_text").guard == tool("get_gcode_layers").guard);

    CHECK(check("layer_command", R"({"action": "add", "layer": 10, "type": "pause"})").empty());
    CHECK(check("layer_command", R"({"action": "change", "layer": 10, "gcode": "M117 hi"})").empty());
    CHECK(check("layer_command", R"({"action": "remove", "layer": 10})").empty());
    CHECK_FALSE(check("layer_command", R"({"action": "add"})").empty());
    CHECK_FALSE(check("layer_command", R"({"layer": 3})").empty());
    CHECK_FALSE(check("layer_command", R"({"action": "add", "layer": 0, "type": "pause"})").empty());
    CHECK_FALSE(check("layer_command", R"({"action": "add", "layer": 2, "type": "post_process"})").empty());
    CHECK_FALSE(check("layer_command", R"({"action": "add", "layer": 2, "plate": 1})").empty()); // the current plate only

    CHECK(check("get_gcode_text", "{}").empty());
    CHECK(check("get_gcode_text", R"({"plate": 0, "layer": 0, "search": "M600", "max_lines": 1000})").empty());
    CHECK_FALSE(check("get_gcode_text", R"({"max_lines": 1001})").empty());
    CHECK_FALSE(check("get_gcode_text", R"({"first_line": 0})").empty());
    CHECK_FALSE(check("get_gcode_text", R"({"path": "C:/a.gcode"})").empty()); // never a path
    CHECK_FALSE(check("get_gcode_text", R"({"file": "a.gcode"})").empty());
}

TEST_CASE("layer_command does nothing outside agent test mode", "[Mcp][McpPreview]")
{
    const Slic3r::AgentTestMode::ScopedForTests off(false);
    for (const char* args : {R"({"action": "add", "layer": 2, "type": "pause"})", R"({"action": "change", "layer": 2, "gcode": "M1"})",
                             R"({"action": "remove", "layer": 2})"}) {
        NoUi ctx;
        CHECK(code_of("layer_command", json::parse(args), ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    // A .gcode file is refused by its type, as before, before the app is asked anything.
    NoUi ctx;
#ifdef _WIN32
    CHECK(code_of("project_open", {{"path", "C:\\nowhere\\plate_1.gcode"}}, ctx) == "unsupported_type");
    CHECK(code_of("project_open", {{"path", "C:\\nowhere\\plate_1.gcode.3mf"}}, ctx) == "unsupported_type");
#else
    CHECK(code_of("project_open", {{"path", "/nowhere/plate_1.gcode"}}, ctx) == "unsupported_type");
    CHECK(code_of("project_open", {{"path", "/nowhere/plate_1.gcode.3mf"}}, ctx) == "unsupported_type");
#endif
    CHECK(ctx.ui_calls == 0);
}

// Edge (mcp gaps 23)
TEST_CASE("get_layer_shape reads, in agent test mode only, and its arguments are bounded", "[Mcp][McpPreview]")
{
    CHECK(tool("get_layer_shape").guard == GuardClass::Inspect);
    CHECK(tool("get_layer_shape").read_only);

    CHECK(check("get_layer_shape", R"({"object": 0, "layer": 1})").empty());
    CHECK(check("get_layer_shape", R"({"object": 1, "instance": 1, "plate": 0, "z": 0.45, "what": ["surfaces", "lines"], "only": ["top", "Outer wall"],
                                       "points": true, "max_points": 5000, "at": [[1, 2.5], [-3, 4]]})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"layer": 1})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 0})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 1, "what": ["volumes"]})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 1, "only": ["outer wall"]})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 1, "max_points": 5001})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 1, "at": [[1]]})").empty());
    CHECK_FALSE(check("get_layer_shape", R"({"object": 0, "layer": 1, "at": [["1", 2]]})").empty());

    const json by_layer = json::parse(R"({"object": 0, "layer": 1})");
    {
        const Slic3r::AgentTestMode::ScopedForTests off(false);
        NoUi ctx;
        CHECK(code_of("get_layer_shape", by_layer, ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    const Slic3r::AgentTestMode::ScopedForTests on(true);
    NoUi ctx;
    CHECK(code_of("get_layer_shape", json::parse(R"({"object": 0})"), ctx) == "invalid_argument");
    CHECK(code_of("get_layer_shape", json::parse(R"({"object": 0, "layer": 1, "z": 0.2})"), ctx) == "invalid_argument");
    CHECK(code_of("get_layer_shape", json::parse(R"({"object": 0, "layer": 1, "at": [[1, 2, 3]]})"), ctx) == "invalid_argument");
    CHECK(code_of("get_layer_shape", json::parse(R"({"object": 0, "layer": 1, "at": [[1e300, 2]]})"), ctx) == "invalid_argument");
    CHECK(code_of("get_layer_shape", {{"object", 0}, {"layer", 1}, {"at", json(101, json::array({1, 2}))}}, ctx) == "invalid_argument");
    CHECK(ctx.ui_calls == 0);
    CHECK(code_of("get_layer_shape", by_layer, ctx) == "no_ui");
    CHECK(ctx.ui_calls == 1);
}

TEST_CASE("in agent test mode layer_command goes on to the app, and the viewer check comes first", "[Mcp][McpPreview]")
{
    const json pause = json::parse(R"({"action": "add", "layer": 2, "type": "pause"})");
    {
        const Slic3r::AgentTestMode::ScopedForTests on(true);
        NoUi ctx;
        CHECK(code_of("layer_command", pause, ctx) == "no_ui");
        CHECK(ctx.ui_calls == 1);
    }
    // Outside it the check for an open .gcode file is not made: a command's own refusals come first, as before.
    const Slic3r::AgentTestMode::ScopedForTests off(false);
    NoUi ctx;
    CHECK(code_of("plate_slice", {{"no_dialog", true}}, ctx) == "not_test_mode");
    CHECK(ctx.ui_calls == 0);
}

// Edge (mcp gaps 20): the names runs_while_starting() goes by are commands there are, and none of them works on the project.
TEST_CASE("what runs while the file of the command line still opens are commands of the catalog", "[Mcp][McpPreview]")
{
    std::vector<std::string> running;
    for (const NativeCommand& command : edge_commands().commands()) {
        INFO(command.key);
        if (command.guard == GuardClass::Mutate)
            CHECK_FALSE(runs_while_starting(command.key, true));
        else if (runs_while_starting(command.key, true))
            running.push_back(command.key);
    }
    std::sort(running.begin(), running.end());
    CHECK(running == std::vector<std::string>{"app_log", "app_state", "app_wait", "dialog_answer", "menu_choose", "menu_list", "widget_click",
                                              "widget_key", "widget_list", "widget_set", "window_list", "window_screenshot"});
}

TEST_CASE("every command that changes something is sorted for the G-code viewer", "[Mcp][McpPreview]")
{
    int refused = 0;
    for (const NativeCommand& command : edge_commands().commands()) {
        if (command.guard != GuardClass::Mutate)
            continue;
        INFO(command.key);
        CHECK(gcode_viewer_rule(command.key) != GcodeViewerRule::Unlisted);
        refused += gcode_viewer_rule(command.key) == GcodeViewerRule::Refused ? 1 : 0;
    }
    CHECK(refused == 25);
    CHECK(gcode_viewer_rule("add_shape") == GcodeViewerRule::Refused);
    CHECK(gcode_viewer_rule("project_import") == GcodeViewerRule::Refused);
    CHECK(gcode_viewer_rule("project_new") == GcodeViewerRule::Runs);
    CHECK(gcode_viewer_rule("some_new_command") == GcodeViewerRule::Unlisted);
}
