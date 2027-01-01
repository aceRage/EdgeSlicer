// What the tool files share: the catalog, schema helpers and argument access.
// Edge, the MCP port: the part of OrcaSlicer's Tools/ToolsCommon.cpp (#17819) the registered commands use.

#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/AgentTestMode.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/Model.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

const CommandCatalog& edge_commands()
{
    // Built once, under the lock of a function-local static.
    static const CommandCatalog* const catalog = [] {
        auto* built = new CommandCatalog();
        register_app_tools(*built);
        register_gui_tools(*built);
        register_view_tools(*built);
        register_project_tools(*built);
        register_object_tools(*built);
        register_scene_tools(*built);
        register_height_range_tools(*built);
        register_plate_tools(*built);
        register_preview_tools(*built);
        register_export_tools(*built);
        register_painting_tools(*built);
        register_preset_tools(*built);
        register_reach_tools(*built);
        register_sample_tools(*built);
        register_pretend_printer_tools(*built);
        register_private_hub_tools(*built);
        register_web_tools(*built);
        register_held_tools(*built);
        register_canvas_tools(*built);
        built->seal();
        return built;
    }();
    return *catalog;
}

json object_schema(std::initializer_list<Property> properties, std::vector<std::string> required)
{
    json props = json::object();
    for (const auto& [name, schema] : properties)
        props[name] = schema;
    json out{{"type", "object"}, {"properties", std::move(props)}, {"additionalProperties", false}};
    if (!required.empty())
        out["required"] = std::move(required);
    return out;
}

json prop(const char* type, const std::string& description) { return {{"type", type}, {"description", description}}; }

json enum_prop(std::vector<std::string> values, const std::string& description)
{
    return {{"type", "string"}, {"enum", std::move(values)}, {"description", description}};
}

NativeCommand inspect_tool(std::string name, std::string title, std::string description, json schema, CommandFn handler)
{
    NativeCommand d;
    d.key          = std::move(name);
    d.title        = std::move(title);
    d.group        = "The app";
    d.input_schema = std::move(schema);
    d.run          = std::move(handler);
    d.description  = std::move(description);
    d.inline_call  = true;
    d.listed       = true;
    d.read_only    = true;
    d.idempotent   = true;
    d.guard        = GuardClass::Inspect;
    d.journal      = false;
    return d;
}

GcodeViewerRule gcode_viewer_rule(const std::string& command)
{
    // What the app itself still offers then: its windows and controls, the presets, another project.
    static const std::set<std::string> runs{
        "job_cancel", "app_quit", "widget_click", "widget_set", "widget_key", "widget_drag", "dialog_answer", "menu_choose", "canvas_click", "canvas_drag",
        "canvas_key", "canvas_field_set", "window_set", "view_set", "web_click", "web_set", "web_scroll", "layer_command", "plate_select",
        "preset_add_system", "preset_select", "settings_set", "settings_page_select", "settings_group_fold", "project_new", "project_open", "project_select",
        "project_close", "skip_objects_sample", "pretend_printer_load", "pretend_printer_report", "pretend_printer_remove",
        "private_hub_printers", "private_hub_request"};
    static const std::set<std::string> refused{
        "project_import", "project_save", "undo", "redo", "project_set_settings", "add_shape", "add_volume", "transform_objects",
        "set_instance_count", "delete_objects", "add_height_range", "move_height_range", "delete_height_ranges", "set_layer_height_profile",
        "object_select", "object_menu", "object_menu_click", "paint_facets", "clear_painting", "apply_inset", "plate_slice", "plate_arrange", "plate_add", "plate_delete",
        "export_gcode"};
    return runs.count(command) != 0 ? GcodeViewerRule::Runs : refused.count(command) != 0 ? GcodeViewerRule::Refused : GcodeViewerRule::Unlisted;
}

bool viewing_sliced_file(Plater& plater) { return plater.only_gcode_mode() || plater.using_exported_file(); }

void refuse_in_gcode_viewer()
{
    if (Plater* plater = wxGetApp().plater(); plater != nullptr && viewing_sliced_file(*plater))
        fail("gcode_viewer", std::string("A ") + (plater->only_gcode_mode() ? ".gcode file" : ".gcode.3mf file") +
                                 " is open to look at, which has no project to work on: project_new or project_open first");
}

const GCodeProcessorResult* plate_gcode(Plater& plater, int index)
{
    PartPlateList& plates = plater.get_partplate_list();
    PartPlate*     plate  = index >= 0 && index < plates.get_plate_count() ? plates.get_plate(index) : nullptr;
    if (plate == nullptr || plate->get_slice_result() == nullptr)
        return nullptr;
    const GCodeProcessorResult* result = plate->get_slice_result();
    const bool viewed = plater.only_gcode_mode() && index == plates.get_curr_plate_index() && !result->moves.empty();
    return viewed || plate->is_slice_result_valid() ? result : nullptr;
}

NativeCommand change_tool(std::string name, std::string title, std::string group, std::string description, json schema, CommandFn handler)
{
    if (gcode_viewer_rule(name) != GcodeViewerRule::Runs)
        handler = [inner = std::move(handler)](const json& args, ToolContext& ctx) {
            if (AgentTestMode::enabled())
                ctx.run_ui([] {
                    refuse_in_gcode_viewer();
                    return json();
                });
            return inner(args, ctx);
        };
    NativeCommand d;
    d.key          = std::move(name);
    d.title        = std::move(title);
    d.group        = std::move(group);
    d.input_schema = std::move(schema);
    d.run          = std::move(handler);
    d.description  = std::move(description);
    d.inline_call  = false;
    d.listed       = true;
    d.read_only    = false;
    d.idempotent   = false;
    d.guard        = GuardClass::Mutate;
    d.journal      = false;
    return d;
}

void fail(const std::string& code, const std::string& message) { throw ToolFailure(message, {{"code", code}}); }

ObjectLookup object_lookup(Plater& plater)
{
    return [&plater](std::size_t object_id, std::size_t instance_id) -> std::optional<NamedObject> {
        const ModelObjectPtrs& objects = plater.model().objects;
        for (std::size_t i = 0; i < objects.size(); ++i) {
            if (objects[i]->id().id != object_id)
                continue;
            NamedObject found{int(i), objects[i]->name, -1};
            for (std::size_t n = 0; instance_id != 0 && n < objects[i]->instances.size(); ++n)
                if (objects[i]->instances[n]->id().id == instance_id)
                    found.instance = int(n);
            return found;
        }
        return std::nullopt;
    };
}

Plater& ui_plater()
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr)
        fail("not_ready", "The main window is not up yet");
    return *plater;
}

std::string arg_string(const json& args, const char* key, const std::string& fallback)
{
    if (!args.is_object())
        return fallback;
    auto it = args.find(key);
    return it != args.end() && it->is_string() ? it->get<std::string>() : fallback;
}

bool arg_bool(const json& args, const char* key, bool fallback)
{
    if (!args.is_object())
        return fallback;
    auto it = args.find(key);
    return it != args.end() && it->is_boolean() ? it->get<bool>() : fallback;
}

int arg_int(const json& args, const char* key, int fallback)
{
    if (!args.is_object())
        return fallback;
    auto it = args.find(key);
    if (it == args.end() || !it->is_number())
        return fallback;
    // Checked before it is narrowed: get<int>() would turn 4294967296 into 0, and a float past int's range into
    // undefined behavior.
    constexpr auto lo = std::numeric_limits<int>::min(), hi = std::numeric_limits<int>::max();
    const bool     fits = it->is_number_unsigned() ? it->get<std::uint64_t>() <= std::uint64_t(hi) :
                          it->is_number_integer()  ? it->get<std::int64_t>() >= lo && it->get<std::int64_t>() <= hi :
                                                     std::isfinite(it->get<double>()) && it->get<double>() >= lo && it->get<double>() <= hi;
    if (!fits)
        throw ToolFailure(std::string(key) + " " + it->dump() + " is out of range", {{"code", "invalid_argument"}});
    return it->get<int>();
}

double arg_double(const json& args, const char* key, double fallback)
{
    if (!args.is_object())
        return fallback;
    auto it = args.find(key);
    return it != args.end() && it->is_number() ? it->get<double>() : fallback;
}

}}} // namespace Slic3r::GUI::Mcp
