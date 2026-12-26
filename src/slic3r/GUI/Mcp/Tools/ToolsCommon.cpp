// What the tool files share: the catalog, schema helpers and argument access.
// Edge, the MCP port: the part of OrcaSlicer's Tools/ToolsCommon.cpp (#17819) the registered commands use.

#include "slic3r/GUI/Mcp/McpTools.hpp"

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>

#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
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

NativeCommand change_tool(std::string name, std::string title, std::string group, std::string description, json schema, CommandFn handler)
{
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
