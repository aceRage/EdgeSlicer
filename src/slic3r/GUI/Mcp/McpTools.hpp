#pragma once

// The commands EdgeSlicer's MCP server offers, and the helpers its tool files share.
//
// Edge, phase 2 of the MCP port: the part of OrcaSlicer's McpTools.hpp (#17819) that app_state, app_wait and
// app_log need, under upstream's names. Upstream builds one process-wide catalog (NativeCommands::instance()) that
// also feeds its Speed Dial; EdgeSlicer has neither, so edge_commands() builds the catalog here.

#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"

#include <nlohmann/json.hpp>

#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// The catalog of the commands this build registers, sealed. Built on first use; any thread afterwards.
const CommandCatalog& edge_commands();

// ---- tool families (Tools/*.cpp) --------------------------------------------------------------
void register_app_tools(CommandCatalog& catalog);  // The app: app_state, app_wait, app_log, app_quit
void register_gui_tools(CommandCatalog& catalog);  // The GUI: widget_list, dialog_answer, widget_click
void register_view_tools(CommandCatalog& catalog); // The view: window_list, window_screenshot

// ---- schema helpers (Tools/ToolsCommon.cpp) ---------------------------------------------------

using Property = std::pair<const char*, nlohmann::json>;

// {"type":"object","properties":{...},"required":[...],"additionalProperties":false}
nlohmann::json object_schema(std::initializer_list<Property> properties, std::vector<std::string> required = {});
nlohmann::json prop(const char* type, const std::string& description);
nlohmann::json enum_prop(std::vector<std::string> values, const std::string& description);

// Pure observation: listed, inline, read-only, inspect guard, not journaled.
NativeCommand inspect_tool(std::string name, std::string title, std::string description, nlohmann::json schema, CommandFn handler);

// Typed argument access with defaults; schema validation has already checked the types. arg_int() refuses a
// number that is no int. arg_string() gives the fallback for a missing or non-string member.
std::string arg_string(const nlohmann::json& args, const char* key, const std::string& fallback = {});
bool        arg_bool(const nlohmann::json& args, const char* key, bool fallback);
int         arg_int(const nlohmann::json& args, const char* key, int fallback);
double      arg_double(const nlohmann::json& args, const char* key, double fallback);

}}} // namespace Slic3r::GUI::Mcp
