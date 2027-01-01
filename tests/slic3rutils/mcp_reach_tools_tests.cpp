#include <catch2/catch.hpp>

// Edge, MCP settings reach (2026-12-12): the commands as this build registers them (edge_commands()), and the
// arguments their schemas take and refuse. It lives here, not in automation_tests, because the tool families are
// part of libslic3r_gui. Nothing here runs a command: that needs the app (tools/mcp/edge_mcp.py on a test copy).

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpArguments.hpp"
#include "slic3r/GUI/Mcp/McpCustomView.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"
#include "slic3r/GUI/Mcp/McpReach.hpp"
#include "slic3r/GUI/Mcp/McpSettingRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/RemoteAccess.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Slicing.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <limits>
#include <string>
#include <vector>

using nlohmann::json;
using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;

namespace {

const NativeCommand& tool(const char* name)
{
    const NativeCommand* found = edge_commands().find(name);
    INFO(name);
    REQUIRE(found != nullptr);
    return *found;
}

// Empty when the schema takes the arguments.
std::string check(const char* name, const char* args) { return validate_arguments(tool(name).input_schema, json::parse(args)); }

} // namespace

TEST_CASE("the settings reach commands are registered as reads and changes", "[Mcp][McpReach]")
{
    for (const char* name : {"settings_list_pages", "settings_groups", "project_get_settings"}) {
        INFO(name);
        CHECK(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Inspect);
    }
    for (const char* name : {"settings_page_select", "settings_group_fold", "project_set_settings", "view_set", "window_set", "settings_set", "project_open"}) {
        INFO(name);
        CHECK_FALSE(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Mutate);
    }
    for (const char* name : {"settings_list_pages", "settings_page_select", "settings_groups", "settings_group_fold", "project_get_settings", "project_set_settings"}) {
        INFO(name);
        CHECK(tool(name).listed);
        CHECK(tool(name).description.size() > 100);
    }
}

TEST_CASE("settings_get and settings_set take an object, part or height range target", "[Mcp][McpReach]")
{
    CHECK(check("settings_get", R"({"target": "object", "object": 0})").empty());
    CHECK(check("settings_get", R"({"target": "object", "keys": ["wall_loops"]})").empty());
    CHECK(check("settings_get", R"({"target": "part", "object": 1, "part": 0})").empty());
    CHECK(check("settings_get", R"({"target": "height_range", "object": 0, "min_z": 1.0, "max_z": 2.5})").empty());
    CHECK(check("settings_set", R"({"target": "object", "object": 0, "values": {"wall_loops": 4, "brim_type": null}})").empty());
    CHECK(check("settings_set", R"({"values": {"layer_height": 0.12}})").empty());

    CHECK_FALSE(check("settings_get", R"({"target": "volume"})").empty());
    CHECK_FALSE(check("settings_get", R"({"target": "object", "object": -1})").empty());
    CHECK_FALSE(check("settings_get", R"({"target": "object", "object": "0"})").empty());
    CHECK_FALSE(check("settings_set", R"({"target": "object", "object": 0})").empty()); // values is required
    CHECK_FALSE(check("settings_set", R"({"target": "object", "values": {"wall_loops": 3}, "layer": 2})").empty());
}

TEST_CASE("settings_list_pages and settings_page_select take the panel's words", "[Mcp][McpReach]")
{
    CHECK(check("settings_list_pages", "{}").empty());
    CHECK(check("settings_list_pages", R"({"type": "object"})").empty());
    CHECK_FALSE(check("settings_list_pages", R"({"type": "filament"})").empty());

    CHECK(check("settings_page_select", R"({"region": "objects", "object": 0, "page": "Support"})").empty());
    CHECK(check("settings_page_select", R"({"region": "global", "page": "Quality"})").empty());
    CHECK(check("settings_page_select", R"({"object": 0, "part": 1, "page": "Strength"})").empty());
    CHECK(check("settings_page_select", R"({"object": 0, "min_z": 0, "max_z": 4})").empty());
    CHECK_FALSE(check("settings_page_select", R"({"region": "object"})").empty());
    CHECK_FALSE(check("settings_page_select", R"({"page": 3})").empty());
    CHECK_FALSE(check("settings_page_select", R"({"tab": "Support"})").empty());
    CHECK(check("settings_page_select", R"({"region": "global", "setting": "seam_position"})").empty());
    CHECK_FALSE(check("settings_page_select", R"({"setting": 1})").empty());
}

TEST_CASE("settings_groups and settings_group_fold take a window and a group", "[Mcp][McpReach]")
{
    CHECK(check("settings_groups", "{}").empty());
    CHECK(check("settings_groups", R"({"where": "filament"})").empty());
    CHECK_FALSE(check("settings_groups", R"({"where": "object"})").empty());

    CHECK(check("settings_group_fold", R"({"expanded": false})").empty());
    CHECK(check("settings_group_fold", R"({"group": "Seam", "expanded": true, "where": "process"})").empty());
    CHECK_FALSE(check("settings_group_fold", R"({"group": "Seam"})").empty()); // expanded is required
    CHECK_FALSE(check("settings_group_fold", R"({"expanded": "no"})").empty());
    CHECK(gcode_viewer_rule("settings_group_fold") == GcodeViewerRule::Runs);
}

TEST_CASE("project_get_settings and project_set_settings take a plate and the tower keys", "[Mcp][McpReach]")
{
    CHECK(check("project_get_settings", "{}").empty());
    CHECK(check("project_get_settings", R"({"plate": 1, "keys": ["wipe_tower_y"]})").empty());
    CHECK(check("project_get_settings", R"({"keys": ["flush_volumes_matrix", "flush_multiplier", "filament_map"]})").empty());
    CHECK(check("project_set_settings", R"({"plate": 0, "values": {"wipe_tower_y": 120}})").empty());
    CHECK(check("project_set_settings", R"({"values": {"wipe_tower_x": {"index": 2, "value": 30}}})").empty());
    CHECK(check("project_set_settings", R"({"values": {"flush_multiplier": 1.25}})").empty());
    CHECK(check("project_set_settings", R"({"values": {"filament_map": [1, 2], "filament_map_mode": "Manual"}})").empty());
    CHECK_FALSE(check("project_set_settings", R"({"plate": 0})").empty());
    CHECK_FALSE(check("project_set_settings", R"({"plate": -1, "values": {"wipe_tower_y": 1}})").empty());
    // Every key it moves is a real per-plate project setting.
    for (const std::string& key : plate_position_keys()) {
        INFO(key);
        REQUIRE(Slic3r::print_config_def.has(key));
        CHECK(Slic3r::print_config_def.get(key)->type == Slic3r::coFloats);
        CHECK(refused_write_class(key).empty());
    }
    for (const std::string& key : project_config_keys()) {
        INFO(key);
        REQUIRE(Slic3r::print_config_def.has(key));
        CHECK(is_project_config_key(key));
        CHECK(is_project_setting_key(key));
        CHECK(refused_write_class(key).empty());
    }
}

TEST_CASE("a plate's own filament map keys are project settings the plate modes parse", "[Mcp][McpReach]")
{
    CHECK(check("project_set_settings", R"({"plate": 0, "values": {"filament_map": [2, 1]}})").empty());
    CHECK(check("project_set_settings", R"({"plate": 0, "values": {"filament_map_mode": "Auto For Flush"}})").empty());
    for (const std::string& key : plate_map_keys()) {
        INFO(key);
        CHECK(is_project_config_key(key));
    }
    // The names resolve_plate_map() knows are the config's own.
    for (const char* mode : {"Manual", "Auto For Flush"}) {
        INFO(mode);
        Slic3r::DynamicPrintConfig config;
        CHECK_NOTHROW(config.set_deserialize_strict("filament_map_mode", mode));
        CHECK(config.opt_serialize("filament_map_mode") == mode);
    }
}

TEST_CASE("plate_slice takes no_dialog", "[Mcp][McpReach]")
{
    CHECK(check("plate_slice", R"({"no_dialog": true})").empty());
    CHECK(check("plate_slice", R"({"plates": "all", "no_dialog": false})").empty());
    CHECK_FALSE(check("plate_slice", R"({"no_dialog": "yes"})").empty());
}

TEST_CASE("a slice goes without the filament arrangement question only in agent test mode and only for its scope", "[Mcp][AgentTestMode]")
{
    SECTION("in agent test mode")
    {
        Slic3r::AgentTestMode::ScopedForTests on;
        CHECK(RemoteAccess::asks_for_arrangement());
        {
            RemoteAccess::NoArrangementDialogScope quiet;
            CHECK_FALSE(RemoteAccess::asks_for_arrangement());
            // No other dialog is answered for the agent.
            CHECK(RemoteAccess::dialog_mode() == RemoteAccess::Mode::Interactive);
        }
        CHECK(RemoteAccess::asks_for_arrangement());
    }
    SECTION("outside it the scope does nothing")
    {
        Slic3r::AgentTestMode::ScopedForTests off(false);
        const bool                            asks = RemoteAccess::asks_for_arrangement();
        RemoteAccess::NoArrangementDialogScope quiet;
        CHECK(RemoteAccess::asks_for_arrangement() == asks);
        CHECK(asks == (RemoteAccess::dialog_mode() == RemoteAccess::Mode::Interactive));
    }
}

TEST_CASE("project_set_settings checks flush and filament-map values before it applies any", "[Mcp][McpReach]")
{
    // The limits mirror the app's own.
    CHECK(kMaxFlushVolume == double(Slic3r::g_max_flush_volume));
    CHECK(kFlushDiagonalEpsilon == Slic3r::FLUSH_MATRIX_DIAGONAL_EPSILON);

    const double nan = std::numeric_limits<double>::quiet_NaN(), inf = std::numeric_limits<double>::infinity();
    using V = std::vector<double>;
    // A 2-filament project on a 1-extruder printer, then on a 2-extruder one.
    CHECK(check_project_config_value("flush_volumes_matrix", V{0, 120, 140, 0}, 2, 1).empty());
    CHECK(check_project_config_value("flush_volumes_matrix", V{0, 120, 140, 0, 0, 90, 80, 0}, 2, 2).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, 120, 140, 0, 0, 90, 80, 0}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{1, 2}, 2, 1).empty());            // size
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, 120, 140, 0, 5}, 2, 1).empty()); // size
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, -1, 140, 0}, 2, 1).empty());   // negative
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, nan, 140, 0}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, inf, 140, 0}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, 20001, 140, 0}, 2, 1).empty()); // too large
    CHECK(check_project_config_value("flush_volumes_matrix", V{0, 20000, 140, 0}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{50, 120, 140, 0}, 2, 1).empty()); // diagonal
    CHECK_FALSE(check_project_config_value("flush_volumes_matrix", V{0, 120, 140, 0, 0, 90, 80, 7}, 2, 2).empty());
    CHECK(check_project_config_value("flush_volumes_matrix", V{0.25, 120, 140, 0}, 2, 1).empty()); // float noise

    CHECK(check_project_config_value("flush_multiplier", V{0}, 2, 1).empty());
    CHECK(check_project_config_value("flush_multiplier", V{3}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_multiplier", V{3.5}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_multiplier", V{-0.1}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("flush_multiplier", V{nan}, 2, 1).empty());

    CHECK(check_project_config_value("filament_map", V{1, 2}, 2, 2).empty());
    CHECK_FALSE(check_project_config_value("filament_map", V{1, 2}, 2, 1).empty());    // no extruder 2
    CHECK_FALSE(check_project_config_value("filament_map", V{0, 1}, 2, 2).empty());    // 1-based
    CHECK_FALSE(check_project_config_value("filament_map", V{99, 1}, 2, 2).empty());
    // The app's own state: a new 2-filament project holds filament_map "1" (seen in the 2026-12-18 self-check);
    // writing it back must pass. Empty or absurdly long maps do not.
    CHECK(check_project_config_value("filament_map", V{1}, 2, 2).empty());
    CHECK(check_project_config_value("filament_map", V{1}, 2, 1).empty());
    CHECK_FALSE(check_project_config_value("filament_map", V{}, 2, 2).empty());
    CHECK_FALSE(check_project_config_value("filament_map", V(65, 1.), 2, 2).empty());
    CHECK_FALSE(check_project_config_value("filament_map", V{1.5, 1}, 2, 2).empty());  // whole numbers
    for (const char* key : {"filament_map_2", "filament_volume_map", "filament_nozzle_map"}) {
        INFO(key);
        CHECK(check_project_config_value(key, V{0, 3}, 2, 1).empty());
        CHECK(check_project_config_value(key, V{0}, 2, 1).empty());
        CHECK(check_project_config_value(key, V{1}, 2, 1).empty());
        CHECK_FALSE(check_project_config_value(key, V{0, -1}, 2, 1).empty());
        CHECK_FALSE(check_project_config_value(key, V{0, 65}, 2, 1).empty());
        CHECK_FALSE(check_project_config_value(key, V{}, 2, 1).empty());
    }
    // An enum has nothing to check beyond its parse.
    CHECK(check_project_config_value("filament_map_mode", V{}, 2, 1).empty());
}

TEST_CASE("view_set takes the camera, fit, zoom and layer fields, and no longer needs a tab", "[Mcp][McpReach]")
{
    CHECK(check("view_set", R"({"tab": "preview"})").empty());
    CHECK(check("view_set", R"({"camera": "top", "fit": "plate", "zoom": 1.5})").empty());
    CHECK(check("view_set", R"({"tab": "preview", "layer_range": [12, 12]})").empty());
    CHECK(check("view_set", R"({"layer": 3})").empty());
    CHECK(check("view_set", R"({"layer_z": 2.4})").empty());
    CHECK(check("view_set", R"({"layer_z_range": [0.2, 1.0]})").empty());
    CHECK(check("view_set", R"({"tab": "prepare", "gizmo": "move", "zoom": 2})").empty());
    CHECK(check("view_set", R"({"gizmo": "move", "zoom": 10, "zoom_at": [0.9, 0.5]})").empty());
    CHECK(check("view_set", R"({"view_type": "layer_time_linear"})").empty());
    CHECK(check("view_set", R"({"view_type": "speed", "tab": "preview"})").empty());
    CHECK(check("view_set", R"({"user_mode": "advanced"})").empty());
    CHECK(check("view_set", R"({"user_mode": "simple"})").empty());
    CHECK_FALSE(check("view_set", R"({"zoom": 2, "zoom_at": [1.5, 0.5]})").empty());
    CHECK_FALSE(check("view_set", R"({"zoom": 2, "zoom_at": [0.5]})").empty());
    CHECK_FALSE(check("view_set", R"({"camera": "topfront"})").empty());
    CHECK_FALSE(check("view_set", R"({"fit": "everything"})").empty());
    CHECK_FALSE(check("view_set", R"({"layer": 0})").empty());
    CHECK_FALSE(check("view_set", R"({"layer_range": [1]})").empty());
    CHECK_FALSE(check("view_set", R"({"layer_z": -1})").empty());
    CHECK_FALSE(check("view_set", R"({"view_type": "summary"})").empty());
    CHECK(check("view_set", R"({"user_mode": "develop"})").empty());
    CHECK_FALSE(check("view_set", R"({"user_mode": "expert"})").empty());
    CHECK(check("view_set", R"({"settings_view": "custom"})").empty());
    CHECK_FALSE(check("view_set", R"({"settings_view": "simple"})").empty());
    CHECK(check("view_set", R"({"custom_view": {"base": "bambu", "reset": true, "hide": [{"page": "Others"}], "show": [{"type": "printer", "setting": "nozzle_type"}]}})").empty());
    CHECK_FALSE(check("view_set", R"({"custom_view": {"base": "custom"}})").empty());
    CHECK_FALSE(check("view_set", R"({"custom_view": {"hide": ["Others"]}})").empty());
    CHECK_FALSE(check("view_set", R"({"custom_view": {"order": []}})").empty());
}

TEST_CASE("view_set edits the Custom settings view by name", "[Mcp][McpReach][CustomView]")
{
    using namespace Slic3r;
    CustomViewCatalogue catalogue;
    catalogue.process = {{"Quality", {{"Layer height", {{{"layer_height"}, comSimple}}}, {"#1", {{{"seam_gap", "seam_position"}, comAdvanced}}}}},
                         {"Others", {{"Notes", {{{"notes"}, comAdvanced}}}}}};
    catalogue.printer = {{"extruder", {{"Retraction", {{{"retraction_length#0"}, comSimple}}}}}, {"Motion ability", {{"Speed", {{{"machine_max_speed_x"}, comSimple}}}}}};
    CustomViewEditor editor(catalogue, {}, false, false);
    const auto       edit = [&editor](const char* text) { return edit_custom_view(editor, json::parse(text)).code; };

    CHECK(edit(R"({"base": "basic", "hide": [{"page": "others"}, {"page": "quality", "section": "#1"}, {"type": "printer", "setting": "retraction_length"}]})").empty());
    CHECK(editor.layout().base == ViewChoice::Basic);
    CHECK(editor.layout().process.page_hidden("Others"));
    CHECK(editor.layout().process.section_hidden("Quality", "#1"));
    CHECK(editor.layout().printer.hidden_keys == std::set<std::string>{"retraction_length"});
    // The last page can go when another one comes in the same call.
    CHECK(edit(R"({"hide": [{"page": "Quality"}]})") == "last_page");
    CHECK(edit(R"({"hide": [{"page": "Quality"}], "show": [{"page": "Others"}]})").empty());
    // A row by its second setting: the row goes, under the name of its first.
    CHECK(edit(R"({"reset": true, "base": "advanced", "hide": [{"setting": "seam_position"}]})").empty());
    CHECK(editor.layout().process.hidden_keys == std::set<std::string>{"seam_gap"});
    CHECK(editor.layout().printer.empty());

    CHECK(edit(R"({"hide": [{"page": "Speed"}]})") == "no_such_page");
    CHECK(edit(R"({"hide": [{"page": "Quality", "section": "Ironing"}]})") == "no_such_section");
    CHECK(edit(R"({"hide": [{"setting": "wall_loops"}]})") == "no_such_setting");
    CHECK(edit(R"({"hide": [{}]})") == "invalid_argument");
    CHECK(edit(R"({"hide": [{"page": "Quality", "setting": "layer_height"}]})") == "invalid_argument");
    CHECK(edit(R"({"base": "custom"})") == "invalid_argument");
    CHECK(edit("{}") == "invalid_argument");
}

TEST_CASE("window_set takes state and/or geometry", "[Mcp][McpReach]")
{
    CHECK(check("window_set", R"({"state": "maximized"})").empty());
    CHECK(check("window_set", R"({"target": "w3", "state": "closed"})").empty());
    CHECK_FALSE(check("window_set", R"({"target": "w3", "state": "gone"})").empty());
    CHECK(check("window_set", R"({"state": "normal"})").empty());
    CHECK(check("window_set", R"({"state": "minimized"})").empty());
    CHECK(check("window_set", R"({"target": "main", "width": 1280, "height": 800})").empty());
    CHECK(check("window_set", R"({"x": 10, "y": 20, "width": 1000, "height": 700})").empty());
    CHECK_FALSE(check("window_set", R"({"state": "fullscreen"})").empty());
    CHECK_FALSE(check("window_set", R"({"width": 0, "height": 800})").empty());
    // Bounds (review fix 2026-12-18): 320..16384 for a size, -32768..32767 for a position.
    CHECK(check("window_set", R"({"width": 320, "height": 16384})").empty());
    CHECK(check("window_set", R"({"x": -32768, "y": 32767})").empty());
    CHECK_FALSE(check("window_set", R"({"width": 100000, "height": 800})").empty());
    CHECK_FALSE(check("window_set", R"({"width": 1200, "height": 16385})").empty());
    CHECK_FALSE(check("window_set", R"({"width": 319, "height": 800})").empty());
    CHECK_FALSE(check("window_set", R"({"x": 40000, "y": 0})").empty());
    CHECK_FALSE(check("window_set", R"({"x": 0, "y": -32769})").empty());
    CHECK(kWindowMinSize == 320);
    CHECK(kWindowMaxSize == 16384);
}

TEST_CASE("layer height profile get/set takes object, profile or action", "[Mcp][McpReach]")
{
    CHECK(tool("get_layer_height_profile").read_only);
    CHECK_FALSE(tool("set_layer_height_profile").read_only);
    CHECK(check("get_layer_height_profile", R"({"object": 0})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "action": "reset"})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "action": "adaptive", "quality": 0.5})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "action": "smooth", "radius": 5, "keep_min": true})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "profile": [[0, 0.2], [20, 0.2]]})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "profile": []})").empty());
    // Neither / both, and quality / radius / keep_min with another action, are refused by the handler, not by the
    // JSON schema; the profile's values are checked against the object (check_layer_height_profile, automation_tests).
    CHECK(check("set_layer_height_profile", R"({"object": 0})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "action": "adaptive", "profile": []})").empty());
    CHECK(check("set_layer_height_profile", R"({"object": 0, "action": "reset", "quality": 0.5})").empty());
    CHECK_FALSE(check("set_layer_height_profile", R"({"object": 0, "action": "smooth", "radius": 11})").empty());
    // The argument check does not look inside nested items: a pair of three numbers is refused by the handler.
    CHECK(check("set_layer_height_profile", R"({"object": 0, "profile": [[0, 0.2, 1]]})").empty());
    // The description's example is the one shape the check takes for a 20 mm object.
    CHECK(tool("set_layer_height_profile").description.find("[[0, 0.2], [20, 0.2]] for a 20 mm object") != std::string::npos);
    CHECK_FALSE(check("get_layer_height_profile", "{}").empty());
    CHECK_FALSE(check("set_layer_height_profile", R"({"object": 0, "action": "bounce"})").empty());
    CHECK_FALSE(check("set_layer_height_profile", R"({"object": 0, "action": "adaptive", "quality": 2})").empty());
}

TEST_CASE("project_open takes whose presets the project opens on", "[Mcp][McpReach]")
{
    CHECK(check("project_open", R"({"path": "C:/x/a.3mf", "presets": "project"})").empty());
    CHECK(check("project_open", R"({"path": "C:/x/a.3mf", "presets": "preferences", "discard": true})").empty());
    CHECK_FALSE(check("project_open", R"({"path": "C:/x/a.3mf", "presets": "keep"})").empty());
}

TEST_CASE("project strip list/select/close and project_new slot", "[Mcp][McpReach]")
{
    CHECK(check("project_list", "{}").empty());
    CHECK(check("project_select", R"({"id": 0})").empty());
    CHECK(check("project_close", R"({"id": 1, "discard": true})").empty());
    CHECK(check("project_new", R"({"slot": "new", "discard": true})").empty());
    CHECK(check("project_new", R"({"slot": "replace"})").empty());
    CHECK_FALSE(check("project_select", "{}").empty());
    CHECK_FALSE(check("project_close", "{}").empty());
    CHECK_FALSE(check("project_select", R"({"id": -1})").empty());
    CHECK_FALSE(check("project_new", R"({"slot": "other"})").empty());
}

TEST_CASE("an object takes the keys its settings tab shows", "[Mcp][McpReach]")
{
    // TabPrintObject is built from the object and region settings, TabPrintPart from the region and part support
    // settings, TabPrintLayer from layer_height and the region settings (Tab.cpp): every one of them is taken.
    for (const std::string& key : Slic3r::PrintObjectConfig().keys()) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
    }
    for (const std::string& key : Slic3r::PrintRegionConfig().keys()) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
        CHECK(override_target_takes(OverrideTarget::Part, key));
        CHECK(override_target_takes(OverrideTarget::HeightRange, key));
    }
    for (const std::string& key : Slic3r::part_support_keys()) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Part, key));
    }
    // None of them is a key settings_set refuses for every target.
    for (const std::string& key : Slic3r::PrintObjectConfig().keys()) {
        INFO(key);
        CHECK(refused_write_class(key).empty());
    }
}

TEST_CASE("the settings with one value per extruder or flow type are known", "[Mcp][McpReach]")
{
    // The gap's own setting, a process speed, a printer's retraction, a machine limit (normal, silent), and lists of texts
    // and points with one entry per extruder.
    for (const char* key : {"override_process_overhang_speed", "outer_wall_speed", "overhang_1_4_speed", "nozzle_temperature", "retraction_length",
                            "z_hop_types", "machine_max_speed_x", "nozzle_diameter", "extruder_offset", "extruder_colour"}) {
        INFO(key);
        CHECK(is_per_slot_setting(key));
    }
    // One value, and lists of any length.
    for (const char* key : {"layer_height", "wall_loops", "compatible_printers", "printable_area", "bed_exclude_area", "default_filament_profile",
                            "post_process", "filament_start_gcode", "no_such_setting"}) {
        INFO(key);
        CHECK_FALSE(is_per_slot_setting(key));
    }
    // Every setting the app edits per flow type or extruder is one of them, whatever is added later.
    for (const std::vector<std::string>& keys : {Slic3r::filament_flow_variant_options(), Slic3r::process_flow_variant_options()})
        for (const std::string& key : keys) {
            INFO(key);
            CHECK(is_per_slot_setting(key));
        }
}

TEST_CASE("an object, a part and a height range take the keys their rows offer", "[Mcp][McpReach]")
{
    // Region settings: all three.
    for (const char* key : {"wall_loops", "sparse_infill_density", "top_shell_layers", "extruder"}) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
        CHECK(override_target_takes(OverrideTarget::Part, key));
        CHECK(override_target_takes(OverrideTarget::HeightRange, key));
    }
    // Object settings: the object only (layer_height also a height range).
    for (const char* key : {"enable_support", "support_type", "brim_type", "brim_fins", "raft_layers"}) {
        INFO(key);
        CHECK(override_target_takes(OverrideTarget::Object, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::HeightRange, key));
    }
    CHECK_FALSE(override_target_takes(OverrideTarget::Part, "enable_support"));
    CHECK(override_target_takes(OverrideTarget::Object, "layer_height"));
    CHECK(override_target_takes(OverrideTarget::HeightRange, "layer_height"));
    CHECK_FALSE(override_target_takes(OverrideTarget::Part, "layer_height"));
    // Printer, filament and project keys: none of them, and Global takes nothing by this rule.
    for (const char* key : {"nozzle_diameter", "nozzle_temperature", "wipe_tower_x", "print_host", "no_such_key", ""}) {
        INFO(key);
        CHECK_FALSE(override_target_takes(OverrideTarget::Object, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::Part, key));
        CHECK_FALSE(override_target_takes(OverrideTarget::HeightRange, key));
    }
    CHECK_FALSE(override_target_takes(OverrideTarget::Global, "wall_loops"));
}

// Edge: skip_objects_sample opens the Skip objects window on a sample plate (SkipObjectsSample.hpp). It opens a window, so
// it is a change: a job under the mutate guard, refused behind another dialog.
TEST_CASE("skip_objects_sample is registered as a change and takes a printer type and a state", "[Mcp][SkipObjects]")
{
    const NativeCommand& sample = tool("skip_objects_sample");
    CHECK(sample.listed);
    CHECK_FALSE(sample.read_only);
    CHECK_FALSE(sample.inline_call);
    CHECK(sample.guard == GuardClass::Mutate);
    CHECK(sample.group == "The GUI");
    CHECK(sample.description.size() > 100);
    CHECK(sample.description.find("Skip objects (sample)") != std::string::npos);

    CHECK(check("skip_objects_sample", "{}").empty());
    CHECK(check("skip_objects_sample", R"({"printer_type": "bambu"})").empty());
    CHECK(check("skip_objects_sample", R"({"printer_type": "moonraker", "state": "labels_off"})").empty());
    CHECK(check("skip_objects_sample", R"({"state": "not_printing"})").empty());
    CHECK_FALSE(check("skip_objects_sample", R"({"printer_type": "elegoo"})").empty());
    CHECK_FALSE(check("skip_objects_sample", R"({"state": "paused"})").empty());
    CHECK_FALSE(check("skip_objects_sample", R"({"empty": true})").empty());
    CHECK_FALSE(check("skip_objects_sample", R"({"printer": "host"})").empty());
}

// Edge (mcp gaps PR-04 / Y2): scene edit + plate_arrange schemas.
TEST_CASE("scene edit tools are registered as changes with Edge object indexes", "[Mcp][Scene]")
{
    for (const char* name : {"add_shape", "add_volume", "transform_objects", "set_instance_count", "delete_objects", "plate_arrange"}) {
        INFO(name);
        CHECK(tool(name).listed);
        CHECK_FALSE(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Mutate);
        CHECK(tool(name).description.size() > 80);
    }

    CHECK(check("add_shape", R"({"shape": "cube"})").empty());
    CHECK(check("add_shape", R"({"shape": "sphere"})").empty());
    CHECK_FALSE(check("add_shape", R"({"shape": "torus"})").empty());
    CHECK_FALSE(check("add_shape", "{}").empty());

    CHECK(check("add_volume", R"({"object": 0, "volume_type": "modifier", "shape": "cube", "size": [10, 10, 10]})").empty());
    CHECK(check("add_volume",
                R"({"object": 1, "volume_type": "part", "shape": "cylinder", "size": [5, 5, 20], "position": [0, 0, 5]})")
              .empty());
    CHECK_FALSE(check("add_volume", R"({"object": 0, "volume_type": "modifier", "shape": "cube"})").empty());

    CHECK(check("transform_objects", R"({"objects": [0], "translate": [1, 0, 0]})").empty());
    CHECK(check("transform_objects", R"({"objects": [0, 1], "rotate": [0, 0, 90], "scale": [1, 1, 2], "place_on_bed": false})").empty());
    CHECK_FALSE(check("transform_objects", R"({"objects": []})").empty());
    CHECK_FALSE(check("transform_objects", R"({"translate": [1, 0, 0]})").empty());

    CHECK(check("set_instance_count", R"({"object": 0, "count": 3})").empty());
    CHECK_FALSE(check("set_instance_count", R"({"object": 0, "count": 0})").empty());
    CHECK_FALSE(check("set_instance_count", R"({"object": 0})").empty());

    CHECK(check("delete_objects", R"({"objects": [0, 2]})").empty());
    CHECK_FALSE(check("delete_objects", R"({"objects": []})").empty());

    CHECK(check("plate_arrange", "{}").empty());
    CHECK(check("plate_arrange", R"({"plate": 0, "timeout_s": 30})").empty());
    CHECK_FALSE(check("plate_arrange", R"({"plate": -1})").empty());
}

// Edge (mcp gaps PR-05 / Y4): height-range CRUD schemas (options stay on settings_set).
TEST_CASE("height range CRUD tools are registered as changes", "[Mcp][HeightRange]")
{
    for (const char* name : {"add_height_range", "move_height_range", "delete_height_ranges"}) {
        INFO(name);
        CHECK(tool(name).listed);
        CHECK_FALSE(tool(name).read_only);
        CHECK(tool(name).guard == GuardClass::Mutate);
        CHECK(tool(name).description.size() > 80);
    }

    CHECK(check("add_height_range", R"({"object": 0, "min_z": 0, "max_z": 5})").empty());
    CHECK(check("add_height_range", R"({"object": 0, "min_z": 1})").empty());
    CHECK_FALSE(check("add_height_range", R"({"object": 0})").empty());
    CHECK_FALSE(check("add_height_range", R"({"min_z": 0, "max_z": 5})").empty());

    CHECK(check("move_height_range", R"({"object": 0, "min_z": 0, "max_z": 5, "new_max_z": 8})").empty());
    CHECK(check("move_height_range", R"({"object": 0, "min_z": 0, "max_z": 5, "new_min_z": 1, "new_max_z": 4})").empty());
    // new_min_z / new_max_z are optional in the schema; the handler refuses when neither is given.
    CHECK(check("move_height_range", R"({"object": 0, "min_z": 0, "max_z": 5})").empty());
    CHECK_FALSE(check("move_height_range", R"({"object": 0, "min_z": 0})").empty());

    CHECK(check("delete_height_ranges", R"({"object": 0, "min_z": 0, "max_z": 5})").empty());
    CHECK(check("delete_height_ranges", R"({"object": 0, "all": true})").empty());
    // object alone is schema-valid; the handler refuses without min_z/max_z or all.
    CHECK(check("delete_height_ranges", R"({"object": 0})").empty());
}

// Edge (mcp gaps PR-06 / Y6): export_gcode schema (name-only write under mcp/out).
TEST_CASE("export_gcode is registered as a change", "[Mcp][Export]")
{
    CHECK(tool("export_gcode").listed);
    CHECK_FALSE(tool("export_gcode").read_only);
    CHECK(tool("export_gcode").guard == GuardClass::Mutate);
    CHECK(tool("export_gcode").description.size() > 80);

    CHECK(check("export_gcode", R"({"name": "cube"})").empty());
    CHECK(check("export_gcode", R"({"name": "cube.gcode", "overwrite": true, "plate": 0})").empty());
    CHECK_FALSE(check("export_gcode", "{}").empty());
    CHECK_FALSE(check("export_gcode", R"({"overwrite": true})").empty());
}

// Edge (mcp gaps PR-07 / Y1): rule-based painting schemas.
TEST_CASE("painting tools are registered", "[Mcp][Painting]")
{
    CHECK(tool("paint_facets").listed);
    CHECK_FALSE(tool("paint_facets").read_only);
    CHECK(tool("paint_facets").guard == GuardClass::Mutate);
    CHECK(tool("clear_painting").listed);
    CHECK_FALSE(tool("clear_painting").read_only);
    CHECK(tool("get_painting").listed);
    CHECK(tool("get_painting").read_only);

    CHECK(check("paint_facets",
                R"({"object": 0, "kind": "supports", "state": "enforcer", "select": "all"})")
              .empty());
    CHECK(check("paint_facets",
                R"({"object": 0, "kind": "supports", "state": "enforcer", "select": "height_band", "z_min": 0, "z_max": 5})")
              .empty());
    CHECK_FALSE(check("paint_facets", R"({"object": 0, "kind": "supports"})").empty());
    CHECK(check("paint_facets", R"({"object": 0, "kind": "inset", "state": "inset", "slot": 4, "select": "all"})").empty());
    CHECK(check("paint_facets", R"({"object": 0, "kind": "inset", "state": "none", "select": "painted_with", "painted_state": "inset", "painted_slot": 2})").empty());
    CHECK_FALSE(check("paint_facets", R"({"object": 0, "kind": "inset", "state": "inset", "slot": 5, "select": "all"})").empty());
    CHECK_FALSE(check("paint_facets", R"({"object": 0, "kind": "inset", "state": "inset", "slot": 0, "select": "all"})").empty());
    CHECK(check("paint_facets", R"({"object": 0, "kind": "open_top", "state": "open_top", "select": "all"})").empty());
    CHECK(check("paint_facets", R"({"object": 0, "kind": "open_top", "state": "none", "select": "painted_with", "painted_state": "open_top"})").empty());
    CHECK(check("clear_painting", R"({"object": 0, "kind": "open_top"})").empty());
    CHECK(check("clear_painting", R"({"object": 0, "kind": "seam"})").empty());
    CHECK_FALSE(check("clear_painting", R"({"object": 0})").empty());
    CHECK(check("get_painting", R"({"object": 0})").empty());
    CHECK_FALSE(check("get_painting", "{}").empty());
    CHECK(tool("apply_inset").listed);
    CHECK_FALSE(tool("apply_inset").read_only);
    CHECK(tool("apply_inset").guard == GuardClass::Mutate);
    CHECK(check("apply_inset", R"({"object": 0})").empty());
    CHECK(check("apply_inset", R"({"object": 0, "part": 1})").empty());
    CHECK_FALSE(check("apply_inset", "{}").empty());
}

// Review fix (#1538 a, c): sizes, moves, turns, scale factors and copies have upper bounds; huge and infinite
// numbers are refused by the schema before a handler runs.
TEST_CASE("add_volume without a position takes the centre of the object's parts", "[Mcp][Scene]")
{
    Slic3r::Model        model;
    Slic3r::ModelObject* object = model.add_object();
    // One part from 0 to 20 mm, one from 40 to 60 in x, and a modifier far off that does not count.
    object->add_volume(Slic3r::make_cube(20., 20., 10.), Slic3r::ModelVolumeType::MODEL_PART, false);
    object->add_volume(Slic3r::make_cube(20., 20., 10.), Slic3r::ModelVolumeType::MODEL_PART, false)->set_offset(Slic3r::Vec3d(40., 0., 0.));
    object->add_volume(Slic3r::make_cube(5., 5., 5.), Slic3r::ModelVolumeType::PARAMETER_MODIFIER, false)->set_offset(Slic3r::Vec3d(0., 0., 500.));
    // Where the object stands on the plate and how it is turned makes no difference.
    Slic3r::ModelInstance* instance = object->add_instance();
    instance->set_offset(Slic3r::Vec3d(128., 100., 5.));
    instance->set_rotation(Slic3r::Vec3d(0., 0., 0.5));

    const Slic3r::Vec3d centre = object_parts_centre(*object);
    CHECK(std::abs(centre.x() - 30.) < 1e-4);
    CHECK(std::abs(centre.y() - 10.) < 1e-4);
    CHECK(std::abs(centre.z() - 5.) < 1e-4);
}

TEST_CASE("scene edit tools refuse absurd sizes, moves and counts", "[Mcp][Scene]")
{
    CHECK(check("add_volume", R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [10000, 1, 1]})").empty());
    CHECK(check("add_volume", R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [1, 1, 1], "position": [-10000, 0, 10000]})").empty());
    for (const char* bad : {R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [10001, 1, 1]})",
                            R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [1e300, 1, 1]})",
                            R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [0, 1, 1]})",
                            R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [1, 1, 1], "position": [0, 0, 10001]})",
                            R"({"object": 0, "volume_type": "part", "shape": "cube", "size": [1, 1, 1], "position": [-1e300, 0, 0]})"}) {
        INFO(bad);
        CHECK_FALSE(check("add_volume", bad).empty());
    }

    CHECK(check("transform_objects", R"({"objects": [0], "translate": [10000, -10000, 0], "rotate": [3600, 0, -3600], "scale": [100, 0.001, 1]})").empty());
    for (const char* bad : {R"({"objects": [0], "translate": [10001, 0, 0]})", R"({"objects": [0], "translate": [0, -1e300, 0]})",
                            R"({"objects": [0], "rotate": [3601, 0, 0]})",
                            R"({"objects": [0], "scale": [101, 1, 1]})", R"({"objects": [0], "scale": [1e300, 1e300, 1e300]})",
                            R"({"objects": [0], "scale": [0, 1, 1]})", R"({"objects": [0], "scale": [-1, 1, 1]})"}) {
        INFO(bad);
        CHECK_FALSE(check("transform_objects", bad).empty());
    }

    CHECK(check("set_instance_count", R"({"object": 0, "count": 100})").empty());
    CHECK_FALSE(check("set_instance_count", R"({"object": 0, "count": 101})").empty());
    CHECK_FALSE(check("set_instance_count", R"({"object": 0, "count": 1000})").empty());
}

// Owner D3 (2026-12-18): clear_painting is the way out of the paint-depth refusal; paint_facets keeps it.
TEST_CASE("clearing paint is never refused for paint depth, painting is", "[Mcp][Painting]")
{
    // Unlimited depth: nothing is refused.
    for (bool mm_painted : {false, true})
        for (bool mm_kind : {false, true})
            for (bool clearing : {false, true})
                CHECK(paint_depth_refusal(false, mm_painted, mm_kind, clearing).empty());
    // Bounded depth: clearing any kind of an MM-painted object goes on.
    for (bool mm_kind : {false, true}) {
        CHECK(paint_depth_refusal(true, true, mm_kind, true).empty());
        CHECK(paint_depth_refusal(true, false, mm_kind, true).empty());
    }
    // Bounded depth: painting an MM-painted object, or starting MM paint, is refused; other paint is not.
    CHECK_FALSE(paint_depth_refusal(true, true, false, false).empty());
    CHECK_FALSE(paint_depth_refusal(true, true, true, false).empty());
    CHECK_FALSE(paint_depth_refusal(true, false, true, false).empty());
    CHECK(paint_depth_refusal(true, false, false, false).empty());
    CHECK(paint_depth_refusal(true, true, false, false).find("clear_painting") != std::string::npos);

    CHECK(tool("clear_painting").description.find("D3") != std::string::npos);
    // A direction too large to normalise is refused by the schema.
    CHECK_FALSE(check("paint_facets", R"({"object": 0, "kind": "seam", "state": "enforcer", "select": "normal_direction", "max_angle": 10,
                                          "direction": [1e308, 1e308, 0]})").empty());
    CHECK(check("paint_facets", R"({"object": 0, "kind": "seam", "state": "enforcer", "select": "normal_direction", "max_angle": 10,
                                    "direction": [0, 0, -1]})").empty());
}

// MCP gaps-08: object_list reports the icons an object list row draws beside its name.
TEST_CASE("object list row name icons are read from the bitmap key", "[Mcp][Objects]")
{
    using V = std::vector<std::string>;
    CHECK(name_icons_from_key("", "", false, false).empty());
    CHECK(name_icons_from_key("obj_warning-lm", "obj_warning", false, false) == V{"warning"});
    CHECK(name_icons_from_key("cut_-dm", "", true, false) == V{"cut"});
    CHECK(name_icons_from_key("spool-lm", "", false, false) == V{"filament_overrides"});
    CHECK(name_icons_from_key("obj_warningcut_spool-dm", "obj_warning", true, false) == V{"warning", "cut", "filament_overrides"});
    // A volume's key carries its type digits; an unknown badge is listed by its icon name.
    CHECK(name_icons_from_key("obj_warning2-lm", "obj_warning", false, true) == V{"warning"});
    CHECK(name_icons_from_key("cut_star-lm", "", true, false) == V{"cut", "star"});
    CHECK(tool("object_list").read_only);
    CHECK(tool("object_list").description.find("icon_tooltip") != std::string::npos);
}

// MCP gaps-08: the object list's right-click menu, listed and clicked without showing it.
TEST_CASE("object_menu and object_menu_click take an object, a part and an entry path", "[Mcp][Objects]")
{
    // Both select the row as a right-click does, so neither is read-only.
    CHECK_FALSE(tool("object_menu").read_only);
    CHECK_FALSE(tool("object_menu_click").read_only);
    CHECK(check("object_menu", R"({"object": 0})").empty());
    CHECK(check("object_menu", R"({"object": 2, "part": 1})").empty());
    CHECK_FALSE(check("object_menu", "{}").empty());
    CHECK_FALSE(check("object_menu", R"({"object": -1})").empty());
    CHECK_FALSE(check("object_menu", R"({"object": 0, "part": -2})").empty());
    CHECK_FALSE(check("object_menu", R"({"object": 0, "path": "Delete"})").empty());
    CHECK(check("object_menu_click", R"({"object": 0, "path": "Split>To objects"})").empty());
    CHECK(check("object_menu_click", R"({"object": 0, "part": 1, "path": "Delete"})").empty());
    CHECK_FALSE(check("object_menu_click", R"({"object": 0})").empty());
    CHECK_FALSE(check("object_menu_click", R"({"path": "Delete"})").empty());
    CHECK_FALSE(check("object_menu_click", R"({"object": 0, "path": 3})").empty());
}

// ---- set_layer_height_profile: profiles the app makes itself pass check_layer_height_profile (McpReach) ----

namespace {

// The profile as get_layer_height_profile's client reads it: [[z, h], ...] through the reply's number rounding.
std::vector<double> as_client_reads(const std::vector<double>& profile)
{
    json pairs = json::array();
    for (std::size_t i = 0; i + 1 < profile.size(); i += 2)
        pairs.push_back(json::array({profile[i], profile[i + 1]}));
    const std::string text =
        McpProtocol::result_to_json(Slic3r::GUI::ToolResult::ok(json{{"profile", pairs}}))["content"][0]["text"];
    std::vector<double> out;
    const json read = json::parse(text); // kept: a range-for over .at() of a temporary would dangle
    for (const json& pair : read.at("profile")) {
        out.push_back(pair.at(0).get<double>());
        out.push_back(pair.at(1).get<double>());
    }
    return out;
}

// A 20 mm cube standing on the bed, and the slicing parameters the Prepare editor would use for it.
struct CubeObject
{
    Slic3r::Model              model;
    Slic3r::ModelObject*       object = nullptr;
    Slic3r::SlicingParameters  params;

    explicit CubeObject(const Slic3r::DynamicPrintConfig& config, const Slic3r::Vec3d& shrinkage = Slic3r::Vec3d::Ones(),
                        double height = 20.)
    {
        object = model.add_object();
        // Not centred: the box spans z 0..height and stands on the bed.
        object->add_volume(Slic3r::make_cube(20., 20., height), Slic3r::ModelVolumeType::MODEL_PART, false);
        object->add_instance();
        params = Slic3r::PrintObject::slicing_parameters(config, *object, float(object->max_z()), shrinkage);
    }
};

} // namespace

TEST_CASE("an accepted profile at the edges of the rules slices to a bounded layer series", "[Mcp][McpReach][VLH]")
{
    // The finding behind the check: a height of 0 (or a tiny one) made generate_object_layers loop without end.
    // Whatever passes the check gives at most about height / min height layers, all finite.
    CubeObject cube(Slic3r::DynamicPrintConfig::full_print_config());
    const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
    const double             top    = limits.object_height;
    const double             lo     = limits.min_height;
    const double             hi     = limits.max_height;
    REQUIRE(lo > 0.);
    REQUIRE(top == Approx(20.));
    const double tol = kLayerProfileHeightTolerance;

    const std::vector<std::vector<double>> profiles = {
        // three equal z in a row, and the top twice
        {0, lo, top / 2, lo, top / 2, hi, top / 2, lo, top, hi, top, lo},
        // every height at the minimum, and just under it within the tolerance
        {0, lo, top, lo},
        {0, lo - 0.9 * tol, top, lo - 0.9 * tol},
        // first and last z at the edge of the z tolerance
        {kLayerProfileZTolerance * 0.9, hi, top - kLayerProfileZTolerance * 0.9, hi},
        {0, hi, top + kLayerProfileZTolerance * 0.9, lo},
    };
    for (const std::vector<double>& profile : profiles) {
        const LayerProfileCheck check = check_layer_height_profile(profile, limits);
        INFO(check.message);
        REQUIRE(check.ok());
        const std::vector<double> series = Slic3r::generate_object_layers(cube.params, profile, false);
        REQUIRE(series.size() % 2 == 0);
        CHECK(series.size() / 2 <= std::size_t(top / (lo - tol)) + 2);
        CHECK(series.size() / 2 + 2 >= std::size_t(top / (hi + tol)));
        for (double z : series)
            CHECK(std::isfinite(z));
        REQUIRE_FALSE(series.empty());
        CHECK(series.back() <= top + hi + tol);
    }
}

TEST_CASE("profiles the app makes itself pass the check (get then set round trip)", "[Mcp][McpReach][VLH]")
{
    Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();

    // Both the stored numbers and what a client reads back (4 decimals) pass.
    auto passes = [](const std::vector<double>& profile, const LayerProfileLimits& limits) {
        const LayerProfileCheck check = check_layer_height_profile(profile, limits);
        INFO(check.message);
        CHECK(check.ok());
        const std::vector<double> read = as_client_reads(profile);
        REQUIRE(read.size() == profile.size());
        const LayerProfileCheck read_check = check_layer_height_profile(read, limits);
        INFO(read_check.message);
        CHECK(read_check.ok());
    };

    SECTION("plain cube")
    {
        CubeObject cube(config);
        REQUIRE(cube.params.valid);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        CHECK(limits.object_height == Approx(20.));
        CHECK(limits.min_height <= cube.params.min_layer_height);
        CHECK(limits.max_height >= cube.params.max_layer_height);

        for (float quality : {0.f, 0.5f, 1.f}) {
            const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, quality);
            passes(adaptive, limits);
            for (bool keep_min : {false, true}) {
                const std::vector<double> smoothed =
                    Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, keep_min});
                passes(smoothed, limits);
            }
        }

        // What the editor starts from (no stored profile, no ranges), and an editor stroke on it.
        std::vector<double> flat = Slic3r::layer_height_profile_from_ranges(cube.params, cube.object->layer_config_ranges);
        passes(flat, limits);
        Slic3r::adjust_layer_height_profile(*cube.object, cube.params, flat, 10., 0.05, 4.,
                                            Slic3r::LAYER_HEIGHT_EDIT_ACTION_INCREASE);
        passes(flat, limits);
        Slic3r::adjust_layer_height_profile(*cube.object, cube.params, flat, 5., 0.05, 4.,
                                            Slic3r::LAYER_HEIGHT_EDIT_ACTION_DECREASE);
        passes(flat, limits);
    }

    SECTION("a height range whose layer height is outside the printer's min / max")
    {
        CubeObject cube(config);
        Slic3r::ModelConfig range_config;
        range_config.set_key_value("layer_height", new Slic3r::ConfigOptionFloat(0.04));
        cube.object->layer_config_ranges[{5., 10.}].assign_config(range_config);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {0.04});
        CHECK(limits.min_height == Approx(0.04));
        passes(Slic3r::layer_height_profile_from_ranges(cube.params, cube.object->layer_config_ranges), limits);
        passes(Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f), limits);
    }

    SECTION("a first layer height above the printer's max layer height")
    {
        config.set_deserialize_strict({{"max_layer_height", "0.28"}, {"initial_layer_print_height", "0.35"}});
        CubeObject cube(config);
        REQUIRE(cube.params.first_object_layer_height > cube.params.max_layer_height);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        CHECK(limits.max_height == Approx(0.35));
        const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f);
        passes(adaptive, limits);
        passes(Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, true}), limits);
    }

    SECTION("a raft and Z shrinkage compensation")
    {
        config.set_deserialize_strict({{"raft_layers", "3"}});
        CubeObject cube(config, Slic3r::Vec3d(1., 1., 1.1));
        REQUIRE(cube.params.object_print_z_min > 0.);
        const LayerProfileLimits limits = layer_profile_limits(cube.params, {});
        // The profile is measured without the raft and without the compensation.
        CHECK(limits.object_height == Approx(20.));
        const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(cube.params, *cube.object, 0.5f);
        passes(adaptive, limits);
        passes(Slic3r::smooth_height_profile(adaptive, cube.params, Slic3r::HeightProfileSmoothingParams{5, false}), limits);
    }
}

TEST_CASE("Adaptive on an object shorter than its first layer gives a profile the check refuses", "[Mcp][McpReach][VLH]")
{
    // set_layer_height_profile runs Adaptive / Smooth results through the same check and refuses this one (no_height):
    // it ends above the object's top, so the slicer would drop it while the reply said it was set.
    Slic3r::DynamicPrintConfig config = Slic3r::DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({{"layer_height", "0.2"}, {"initial_layer_print_height", "0.2"}});
    CubeObject thin(config, Slic3r::Vec3d::Ones(), 0.1);
    REQUIRE(thin.params.first_object_layer_height_fixed());
    const LayerProfileLimits  limits   = layer_profile_limits(thin.params, {});
    CHECK(limits.object_height == Approx(0.1));
    const std::vector<double> adaptive = Slic3r::layer_height_profile_adaptive(thin.params, *thin.object, 0.5f);
    REQUIRE(adaptive.size() >= 4);
    CHECK(adaptive[adaptive.size() - 2] == Approx(0.2)); // [[0, 0.2], [0.2, 0.2]]
    CHECK(check_layer_height_profile(adaptive, limits).rule == "last_z");
    std::vector<double> stored;
    Slic3r::PrintObject::update_layer_height_profile(*thin.object, thin.params, stored);
    CHECK(check_layer_height_profile(Slic3r::smooth_height_profile(stored, thin.params, Slic3r::HeightProfileSmoothingParams{5, false}),
                                     limits).rule == "last_z");

    // A normal object just above the first layer still passes.
    CubeObject low(config, Slic3r::Vec3d::Ones(), 1.);
    const LayerProfileLimits low_limits = layer_profile_limits(low.params, {});
    CHECK(check_layer_height_profile(Slic3r::layer_height_profile_adaptive(low.params, *low.object, 0.5f), low_limits).ok());
}
