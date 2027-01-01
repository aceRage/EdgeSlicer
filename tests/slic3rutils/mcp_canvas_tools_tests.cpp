#include <catch2/catch.hpp>

// Edge: canvas_state, canvas_click, canvas_drag, canvas_key and the typing behind widget_set (Mcp/Tools/CanvasTools.cpp),
// widget_key and the wheel of widget_click (Mcp/Tools/GuiTools.cpp), and the simulated pointer behind the canvas ones
// (AgentPointer.hpp, CanvasInput.hpp): what is refused before the UI is touched, and that outside agent test mode the
// pointer never stands in for the real one. The input itself runs in the hidden test copy.

#include "slic3r/GUI/AgentPointer.hpp"
#include "slic3r/GUI/CanvasInput.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/PrintBase.hpp"

#include <nlohmann/json.hpp>

#include <functional>
#include <set>
#include <stdexcept>
#include <string>

using nlohmann::json;
using namespace Slic3r;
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

json example_args(const std::string& name)
{
    if (name == "canvas_click")
        return json::parse(R"({"at": {"object": 0, "direction": "top"}, "ctrl": true})");
    if (name == "canvas_key")
        return json::parse(R"({"key": "left", "shift": true, "repeat": 3})");
    if (name == "canvas_field_set")
        return json::parse(R"({"ref": "g1", "text": "12.5", "commit": "enter"})");
    if (name == "widget_key")
        return json::parse(R"({"ref": "w1", "key": "down", "repeat": 2})");
    if (name == "widget_drag")
        return json::parse(R"({"from": {"ref": "w1", "down": 0.2}, "to": {"x": 300, "y": 200}, "steps": 5, "hold": true})");
    if (name == "widget_click")
        return json::parse(R"({"ref": "w1", "button": "wheel", "notches": -3})");
    if (name == "canvas_drag")
        return json::parse(R"({"path": [{"handle": "x"}, {"handle": "x", "offset": [20, 0, 0]}], "shift": true, "steps": 5})");
    return json::parse(R"({"at": {"x": 10, "y": 20}, "toolbars": true})");
}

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

std::string code_of(const std::string& name, const json& args, ToolContext& ctx)
{
    try {
        tool(name).run(args, ctx);
    } catch (const ToolFailure& e) {
        return e.details.is_object() ? e.details.value("code", std::string()) : std::string();
    }
    return "ran";
}

AgentPointer::State somewhere()
{
    AgentPointer::State s;
    s.x = 30., s.y = 40.;
    s.inside = s.shift = s.left = true;
    return s;
}

// Leaves no simulated pointer behind for another test.
struct PointerGuard
{
    ~PointerGuard()
    {
        AgentPointer::end_input();
        AgentPointer::let_go();
    }
};

} // namespace

TEST_CASE("canvas commands: one reads, the others change, and their arguments are valid", "[Mcp][McpCanvas]")
{
    CHECK(tool("canvas_state").read_only);
    CHECK(tool("canvas_state").guard == GuardClass::Inspect);
    for (const char* name : {"canvas_click", "canvas_drag", "canvas_key", "canvas_field_set"}) {
        INFO(name);
        CHECK_FALSE(tool(name).read_only);
        // Refused behind a dialog and while a slice or job holds the project, before every closure of the call.
        CHECK(tool(name).guard == GuardClass::Mutate);
        CHECK_FALSE(tool(name).allowed_during_operation);
        CHECK_FALSE(tool(name).inline_call);
    }
    CHECK(tool("canvas_key").listed);
    CHECK_FALSE(tool("canvas_field_set").listed); // widget_set is the way in
    CHECK(tool("widget_key").guard == tool("widget_click").guard);
    CHECK_FALSE(tool("widget_key").read_only);
    for (const char* name : {"canvas_state", "canvas_click", "canvas_drag", "canvas_key", "canvas_field_set", "widget_key", "widget_click", "widget_drag"}) {
        INFO(name);
        CHECK(validate_arguments(tool(name).input_schema, example_args(name)).empty());
    }
    CHECK_FALSE(validate_arguments(tool("canvas_drag").input_schema, json::parse(R"({"path": [{"handle": "x"}]})")).empty());
    CHECK_FALSE(validate_arguments(tool("canvas_click").input_schema, json::parse(R"({"at": {"x": 1, "y": 2, "z": 3}})")).empty());
}

TEST_CASE("window_set closes a window in agent test mode only", "[Mcp][McpReach][AgentTestMode]")
{
    const json args{{"target", "w3"}, {"state", "closed"}};
    {
        AgentTestMode::ScopedForTests off(false);
        NoUi                          ctx;
        CHECK(code_of("window_set", args, ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    AgentTestMode::ScopedForTests on;
    NoUi                          ctx;
    CHECK(code_of("window_set", json{{"state", "closed"}}, ctx) == "invalid_argument"); // main is app_quit's
    CHECK(code_of("window_set", json{{"target", "w3"}, {"state", "closed"}, {"x", 1}, {"y", 1}}, ctx) == "invalid_argument");
    CHECK(ctx.ui_calls == 0);
}

TEST_CASE("canvas commands: refused outside agent test mode, before anything else", "[Mcp][McpCanvas][AgentTestMode]")
{
    for (const char* name : {"canvas_state", "canvas_click", "canvas_drag", "canvas_key", "canvas_field_set"}) {
        INFO(name);
        {
            AgentTestMode::ScopedForTests off(false);
            NoUi                          ctx;
            CHECK(code_of(name, example_args(name), ctx) == "not_test_mode");
            CHECK(ctx.ui_calls == 0);
        }
        AgentTestMode::ScopedForTests on;
        NoUi                          ctx;
#ifdef _WIN32
        CHECK(code_of(name, example_args(name), ctx) == "no_ui");
#else
        CHECK(code_of(name, example_args(name), ctx) == "unsupported");
        CHECK(ctx.ui_calls == 0);
#endif
    }
}

#ifdef _WIN32
TEST_CASE("canvas commands: a wrong argument is refused before the UI is touched", "[Mcp][McpCanvas]")
{
    AgentTestMode::ScopedForTests on;
    const auto                    refused = [](const char* name, const char* args) {
        NoUi              ctx;
        const std::string code = code_of(name, json::parse(args), ctx);
        INFO(name << " " << args);
        CHECK(code == "invalid_argument");
        CHECK(ctx.ui_calls == 0);
    };
    refused("canvas_click", R"({})");
    refused("canvas_click", R"({"at": {"object": 0}})");
    refused("canvas_click", R"({"at": {"x": 1, "y": 1}, "hold_ms": 10001})");
    refused("canvas_click", R"({"at": {"x": 1, "y": 1}, "button": "wheel"})");
    refused("canvas_click", R"({"at": {"x": 1, "y": 1}, "button": "wheel", "notches": 51})");
    refused("canvas_click", R"({"at": {"x": 1, "y": 1}, "button": "wheel", "notches": 1, "double": true})");
    refused("canvas_click", R"({"at": {"x": 1, "y": 1}, "notches": 1})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}, {"x": 2, "y": 1}], "button": "wheel"})");
    refused("canvas_key", R"({"key": "paste"})");
    refused("canvas_key", R"({"key": "a", "action": "down"})");
    refused("canvas_key", R"({"key": "shift", "action": "down", "ctrl": true})");
    refused("canvas_key", R"({"key": "shift", "action": "down", "repeat": 2})");
    refused("canvas_key", R"({"key": "left", "repeat": 0})");
    refused("canvas_key", R"({"key": "left", "repeat": 51})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}]})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}, {"x": 1}]})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}, {"x": 2, "y": 1}], "steps": 0})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}, {"x": 2, "y": 1}], "step_ms": 1001})");
    refused("canvas_drag", R"({"path": [{"x": 1, "y": 1}, {"x": 2, "y": 1}], "button": "none"})");
    refused("canvas_state", R"({"at": {"direction": "top"}})");
}

TEST_CASE("canvas_key: a shortcut of the window is refused before the UI is touched", "[Mcp][McpCanvas][McpKeys]")
{
    AgentTestMode::ScopedForTests on;
    const auto                    code = [](const json& args) {
        NoUi              ctx;
        const std::string out = code_of("canvas_key", args, ctx);
        CHECK(ctx.ui_calls == (out == "no_ui" ? 1 : 0));
        return out;
    };
    // Send and print, export, slice, save, quit, close, preferences, the 3D mouse settings, reload.
    for (const char* key : {"g", "r", "s", "q", "w", "p", "m", "n", "o", "i", "j"}) {
        INFO(key);
        CHECK(code({{"key", key}, {"ctrl", true}}) == "refused_shortcut");
        CHECK(code({{"key", key}, {"ctrl", true}, {"shift", true}}) == "refused_shortcut");
    }
    CHECK(code({{"key", "f5"}}) == "refused_shortcut");
    CHECK(code({{"key", "f"}, {"alt", true}}) == "refused_shortcut");
    CHECK(code({{"key", "z"}, {"ctrl", true}}) == "no_ui"); // the view's own
    CHECK(code({{"key", "delete"}}) == "no_ui");
}
#endif

TEST_CASE("widget_key and the wheel: refused outside agent test mode and for a wrong argument", "[Mcp][McpKeys][AgentTestMode]")
{
    for (const char* name : {"widget_key", "widget_click", "widget_drag"}) {
        INFO(name);
        AgentTestMode::ScopedForTests off(false);
        NoUi                          ctx;
        CHECK(code_of(name, example_args(name), ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    AgentTestMode::ScopedForTests on;
    NoUi                          ctx;
    CHECK(code_of("widget_click", {{"ref", "w1"}, {"button", "wheel"}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_click", {{"ref", "w1"}, {"button", "wheel"}, {"notches", 0}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_click", {{"ref", "w1"}, {"notches", 1}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_click", {{"ref", "w1"}, {"button", "focus"}, {"notches", 1}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_key", {{"ref", "w1"}, {"key", "click"}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_key", {{"ref", "w1"}, {"key", "down"}, {"repeat", 51}}, ctx) == "invalid_argument");
    for (const char* args : {R"({"from": {"ref": "w1"}})", R"({"to": {}})", R"({"to": {"x": 1}})", R"({"to": {"ref": "w1", "x": 1, "y": 1}})",
                             R"({"to": {"x": 1, "y": 1, "down": 0.5}})", R"({"to": {"ref": "w1", "across": 1.5}})",
                             R"({"to": {"x": 1, "y": 1}, "steps": 0})", R"({"to": {"x": 1, "y": 1}, "steps": 101})"}) {
        INFO(args);
        CHECK(code_of("widget_drag", json::parse(args), ctx) == "invalid_argument");
    }
    CHECK(ctx.ui_calls == 0);
}

TEST_CASE("the focus, Enter without leaving a field, and the Assembly View: in agent test mode only", "[Mcp][McpReach][AgentTestMode]")
{
    const json focus{{"ref", "w1"}, {"button", "focus"}};
    const json enter{{"ref", "w1"}, {"value", "400"}, {"commit", "enter_stay"}};
    const json assemble{{"tab", "assemble"}};
    {
        AgentTestMode::ScopedForTests off(false);
        NoUi                          ctx;
        CHECK(code_of("widget_click", focus, ctx) == "not_test_mode");
        CHECK(code_of("widget_set", enter, ctx) == "not_test_mode");
        CHECK(code_of("view_set", assemble, ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    AgentTestMode::ScopedForTests on;
    NoUi                          ctx;
    // They go on to the app, which a test has not.
    CHECK_THROWS_AS(code_of("widget_click", focus, ctx), std::logic_error);
    CHECK_THROWS_AS(code_of("widget_set", enter, ctx), std::logic_error);
    CHECK(code_of("view_set", assemble, ctx) == "no_ui");
    const int asked = ctx.ui_calls;
    CHECK(code_of("view_set", {{"tab", "assemble"}, {"gizmo", "move"}}, ctx) == "invalid_argument");
    CHECK(code_of("view_set", {{"tab", "assemble"}, {"layer", 1}}, ctx) == "invalid_argument");
    CHECK(code_of("view_set", {{"tab", "assemble"}, {"fit", "plate"}}, ctx) == "invalid_argument");
    CHECK(ctx.ui_calls == asked);
}

TEST_CASE("a press and a release sent apart: in agent test mode only", "[Mcp][McpReach][AgentTestMode]")
{
    const json slow{{"ref", "w1"}, {"button", "left_slow"}};
    CHECK(validate_arguments(tool("widget_click").input_schema, slow).empty());
    CHECK_FALSE(validate_arguments(tool("widget_click").input_schema, json{{"ref", "w1"}, {"button", "slow"}}).empty());
    {
        AgentTestMode::ScopedForTests off(false);
        NoUi                          ctx;
        CHECK(code_of("widget_click", slow, ctx) == "not_test_mode");
        CHECK(ctx.ui_calls == 0);
    }
    AgentTestMode::ScopedForTests on;
    NoUi                          ctx;
    CHECK(code_of("widget_click", {{"ref", "w1"}, {"button", "left_slow"}, {"notches", 1}}, ctx) == "invalid_argument");
    CHECK(code_of("widget_click", {{"ref", "n12.close"}, {"button", "left_slow"}}, ctx) == "invalid_argument");
    CHECK(ctx.ui_calls == 0);
    CHECK_THROWS_AS(code_of("widget_click", slow, ctx), std::logic_error); // goes on to the app, which a test has not
}

TEST_CASE("held modifiers: kept for the next command, forgotten with the pointer", "[Mcp][McpCanvas][McpKeys][AgentTestMode]")
{
    const PointerGuard guard;
    {
        AgentTestMode::ScopedForTests off(false);
        CHECK_FALSE(AgentPointer::hold({true, false, false}));
        CHECK_FALSE(AgentPointer::held().any());
    }
    {
        AgentTestMode::ScopedForTests on;
        REQUIRE(AgentPointer::set(somewhere()));
        REQUIRE(AgentPointer::hold({false, true, false}));
        CHECK(AgentPointer::held().ctrl);
        CHECK_FALSE(AgentPointer::held().shift);
        AgentPointer::begin_input();
        AgentPointer::end_input(); // a command that ends keeps it
        CHECK(AgentPointer::held().ctrl);
    }
    {
        AgentTestMode::ScopedForTests off(false);
        CHECK_FALSE(AgentPointer::held().any());
    }
    AgentTestMode::ScopedForTests on;
    AgentPointer::let_go();
    CHECK_FALSE(AgentPointer::held().any());
}

TEST_CASE("canvas tools of the 3D view: each has one name", "[Mcp][McpCanvas]")
{
    std::set<std::string> names;
    for (int i = 0; i < int(GLGizmosManager::Undefined); ++i) {
        const std::string name = canvas_tool_name(i);
        INFO(name);
        CHECK(names.insert(name).second);
        CHECK(canvas_tool_type(name) == i);
    }
    CHECK(canvas_tool_name(int(GLGizmosManager::Undefined)) == "none");
    CHECK(canvas_tool_type("none") == int(GLGizmosManager::Undefined));
    CHECK(canvas_tool_name(int(GLGizmosManager::Move)) == "move");
    CHECK(canvas_tool_name(int(GLGizmosManager::FdmSupports)) == "supports");
    CHECK(canvas_tool_name(int(GLGizmosManager::MmSegmentation)) == "color");
    CHECK(canvas_tool_name(int(GLGizmosManager::PaintSplit)) == "paint_split");
    CHECK(canvas_tool_name(int(GLGizmosManager::Inset)) == "inset");
    CHECK(canvas_tool_name(int(GLGizmosManager::NoTopLayers)) == "no_top_layers");
    // Every name view_set offers is a tool's.
    for (const json& name : tool("view_set").input_schema["properties"]["gizmo"]["enum"]) {
        INFO(name.dump());
        CHECK((name == "none" || names.count(name.get<std::string>()) == 1));
    }
}

TEST_CASE("A slicing warning opens the tool it is about", "[NoTopLayers]")
{
    CHECK(GLGizmosManager::tool_for_slicing_warning(PrintStateBase::SlicingNoTopLayers) == GLGizmosManager::NoTopLayers);
    CHECK(GLGizmosManager::tool_for_slicing_warning(PrintStateBase::SlicingDefaultNotification) == GLGizmosManager::Undefined);
    CHECK(GLGizmosManager::tool_for_slicing_warning(PrintStateBase::SlicingPaintedInsets) == GLGizmosManager::Undefined);
    // The tool shows its own paint, like the other paint tools.
    CHECK(GLGizmosManager::owns_mesh_annotations(GLGizmosManager::NoTopLayers));
}

TEST_CASE("simulated pointer: nothing takes hold outside agent test mode", "[Mcp][McpCanvas][AgentTestMode]")
{
    const PointerGuard            guard;
    AgentTestMode::ScopedForTests off(false);
    CHECK_FALSE(AgentPointer::set(somewhere()));
    CHECK_FALSE(AgentPointer::engaged());
    AgentPointer::begin_input();
    CHECK_FALSE(AgentPointer::input_active());
    CHECK_FALSE(AgentPointer::defer_menu("object", [] {})); // the right-click menu opens
    CHECK_FALSE(AgentPointer::take_deferred_menu().open);
}

TEST_CASE("simulated pointer: it answers for keys and button only while it stands in", "[Mcp][McpCanvas][AgentTestMode]")
{
    const PointerGuard guard;
    {
        AgentTestMode::ScopedForTests on;
        REQUIRE(AgentPointer::set(somewhere()));
        CHECK(AgentPointer::engaged());
        CHECK(canvas_key_down(WXK_SHIFT));
        CHECK_FALSE(canvas_key_down(WXK_CONTROL));
        CHECK_FALSE(canvas_key_down(WXK_ALT));
        CHECK(canvas_left_button_down());

        AgentPointer::begin_input();
        int opened = 0;
        CHECK(AgentPointer::defer_menu("plate", [&opened] { ++opened; }));
        const AgentPointer::DeferredMenu menu = AgentPointer::take_deferred_menu();
        CHECK(menu.name == "plate");
        CHECK(opened == 0); // the command opens it once its gesture is over
        REQUIRE(menu.open);
        menu.open();
        CHECK(opened == 1);
        CHECK_FALSE(AgentPointer::take_deferred_menu().open);
        AgentPointer::end_input();
        CHECK_FALSE(AgentPointer::defer_menu("plate", [] {}));
    }
    {
        AgentTestMode::ScopedForTests off(false); // a state left over from the mode is not used
        CHECK_FALSE(AgentPointer::engaged());
    }
    AgentTestMode::ScopedForTests on;
    CHECK(AgentPointer::engaged());
    AgentPointer::let_go();
    CHECK_FALSE(AgentPointer::engaged());
    CHECK_FALSE(AgentPointer::state().shift);
}
