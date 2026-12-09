// The place The GUI: what is on screen, read as an agent names it.
// Edge, phase 3 of the MCP port (OrcaSlicer #17819), first slice: widget_list only, from upstream's
// Tools/GuiTools.cpp. Its other commands (widget_click, widget_set_value, keyboard_press, mouse_gesture,
// dialog_answer, dialog_auto_answer, page_buttons) come with the dialog and input slices.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

void register_gui_tools(CommandCatalog& catalog)
{
    NativeCommand list = inspect_tool(
        "widget_list", L("List what is on screen"),
        "Reads the windows of the app as text, one element per line: `[ref] kind \"label\" = value (class) name option "
        "state`, indented by nesting. It only reads: nothing is clicked, focused, scrolled or opened. `target`: all "
        "(default: the main window, other windows, then open modal dialogs), main, dialog (the innermost open modal "
        "dialog: read it to see its message and buttons) or popup (open drop-down lists). The main window's menus are "
        "listed with their items, each enabled or disabled as it would show (their update handlers run, as when a person "
        "opens the menu); `menus: false` leaves them out. `query` keeps the elements whose label, value, name, class or "
        "option holds the text, or whose kind is it (button, checkbox, text, combo, list, row, tab, menu_item, dialog, html: a "
        "dialog's message...). "
        "A setting field carries its config option key. A list's rows follow it (at most 200 per list). A field that "
        "holds a secret shows no value. A 3D canvas and a web page are each one element here: what is inside them is not "
        "listed yet, and a dialog the system draws (a file or message box) cannot be read. `max_nodes` (default 400, max "
        "2000) bounds the reply; `omitted` says how much was left out. Refs are for the commands that act on an element, "
        "which this build does not have yet. The reply also carries `dialogs`, the open modal dialogs as app_state "
        "lists them.",
        object_schema({{"target", enum_prop({"all", "main", "dialog", "popup"}, "What to read; default all")},
                       {"query", prop("string", "Keep only elements matching this text or kind")},
                       {"menus", prop("boolean", "List the main menus; default true")},
                       {"max_nodes", prop("integer", "Most elements to list; default 400, max 2000")}}),
        [](const json& args, ToolContext& ctx) {
            SnapshotOptions options;
            options.root          = arg_string(args, "target", "all");
            options.query         = arg_string(args, "query");
            options.max_nodes     = std::clamp(arg_int(args, "max_nodes", 400), 1, 2000);
            options.include_menus = !(args.is_object() && args.contains("menus") && args["menus"].is_boolean() && !args["menus"].get<bool>());
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime, options] { return runtime.inspector().snapshot(options); }));
        });
    list.group = "The GUI";
    catalog.add(list);
}

}}} // namespace Slic3r::GUI::Mcp
