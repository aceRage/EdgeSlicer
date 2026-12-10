// The place The GUI: what is on screen, read as an agent names it.
// Edge, phase 3 of the MCP port (OrcaSlicer #17819): widget_list (3a) and dialog_answer (3b), from upstream's
// Tools/GuiTools.cpp. Its other commands (widget_click, widget_set_value, keyboard_press, mouse_gesture,
// dialog_auto_answer, page_buttons) come with the input slice or not at all.

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <algorithm>
#include <cstdint>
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

    NativeCommand answer = inspect_tool(
        "dialog_answer", L("Answer a dialog"),
        "Presses one button of the innermost open modal dialog, so the dialog's own handler runs. `button`: yes, no, ok, "
        "cancel, close, apply, save, the button's label, or its numeric id; app_state.dialogs and the reply's `buttons` "
        "list what the dialog has. cancel or close on a dialog without such a button ends it as its close box does. "
        "The press happens inside the app (the button's click event is handed to its handler): no pointer moves and no "
        "key is sent. It is queued and runs right after the reply, because a button may open another dialog: follow "
        "with `app_wait {for:\"no_dialog\"}` or app_state. Refused: a disabled button (the dialog disabled it on "
        "purpose), a button the dialog does not show, and a dialog the system draws (a message or colour box), which "
        "has no wx buttons. `dialog` (an id from app_state.dialogs) makes the call fail unless that dialog is still the "
        "innermost one. Rule for files: a file or folder picker never opens in a test copy. It is cancelled as it "
        "opens and counted as a refusal, and no command hands a path to a dialog; a button that saves writes where "
        "the app already points, which is the scratch data folder or a file the caller opened.",
        object_schema({{"button", prop("string", "yes, no, ok, cancel, close, apply, save, a button label or a numeric id")},
                       {"dialog", prop("integer", "The dialog's id from app_state.dialogs; default the innermost dialog")}},
                      {"button"}),
        [](const json& args, ToolContext& ctx) {
            const std::string  name   = arg_string(args, "button");
            const int          wanted = arg_int(args, "dialog", 0);
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime, name, wanted]() -> json {
                ModalTracker& modals = runtime.modals();
                wxDialog*     dialog = modals.top();
                if (dialog == nullptr)
                    throw ToolFailure("No modal dialog is open", {{"code", "no_dialog"}});
                const std::uint64_t serial = modals.serial(dialog);
                if (wanted != 0 && std::uint64_t(wanted) != serial)
                    throw ToolFailure("That dialog is not the innermost open one", {{"code", "not_innermost"}, {"dialogs", modals.snapshot()}});
                const std::string title = std::string(dialog->GetTitle().ToUTF8().data());
                if (is_native_dialog(dialog))
                    throw ToolFailure("The system draws this dialog: it has no buttons this command can press",
                                      {{"code", "native_dialog"}, {"title", title}});
                const json buttons = dialog_buttons(dialog);
                int        id      = resolve_dialog_button(dialog, name);
                if (id == wxID_NONE) {
                    // cancel and close end a dialog that has no such button; nothing else stands in for a button.
                    id = standard_dialog_button(name);
                    if (id != wxID_CANCEL && id != wxID_CLOSE)
                        throw ToolFailure("The dialog shows no such button", {{"code", "no_such_button"}, {"title", title}, {"buttons", buttons}});
                }
                wxWindow* button = find_dialog_button(dialog, id);
                if (button != nullptr && !button->IsEnabled())
                    throw ToolFailure("That button is disabled", {{"code", "button_disabled"}, {"title", title}, {"buttons", buttons}});
                // Queued: the handler may open another modal dialog, whose loop would hold this call's reply.
                wxWeakRef<wxDialog> weak(dialog);
                wxGetApp().CallAfter([weak, id] {
                    if (wxDialog* still = weak.get(); still != nullptr && still->IsModal())
                        press_dialog_button(still, id);
                });
                return {{"queued", true},
                        {"dialog", serial},
                        {"title", title},
                        {"button", id},
                        {"label", button != nullptr ? std::string(wxStripMenuCodes(button->GetLabel()).ToUTF8().data()) : std::string()},
                        {"ends_without_button", button == nullptr},
                        {"buttons", buttons}};
            }));
        });
    answer.group      = "The GUI";
    answer.read_only  = false;
    answer.idempotent = false;
    answer.guard      = GuardClass::Recover;
    catalog.add(answer);
}

}}} // namespace Slic3r::GUI::Mcp
