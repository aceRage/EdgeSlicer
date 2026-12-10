// The place The view: the app's windows.
// Edge, phase 3 of the MCP port (OrcaSlicer #17819), first slice: window_list only, from upstream's
// Tools/ViewTools.cpp. view_set and the window size and position commands are not ported.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <nlohmann/json.hpp>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

void register_view_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "window_list", L("List the windows"),
        "The shown top-level windows: the main window first, then other windows, then the open modal dialogs in the "
        "order they opened. Each: `title`, `kind` (main, dialog, window, panel), `modal`, and for a window wx draws "
        "its `ref`, position (`x`, `y`: screen pixels of the desktop the copy runs on), `width`, `height`, `state` "
        "(normal, maximized, minimized, fullscreen) and `resizable`. A dialog the system draws has `native: true` and "
        "nothing else. It only reads.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime] { return json{{"windows", runtime.inspector().windows()}}; }));
        });
    list.group = "The view";
    catalog.add(list);
}

}}} // namespace Slic3r::GUI::Mcp
