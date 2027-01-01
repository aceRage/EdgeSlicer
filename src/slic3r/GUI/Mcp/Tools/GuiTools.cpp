// The commands of the GUI: what is on screen, read as an agent names it, a click on it and a value for it.
// Edge, the MCP port (OrcaSlicer #17819): widget_list, dialog_answer, widget_click (clicks only, by ref) and
// widget_set (Edge's cut of upstream's set-value command: by ref, queued, no list rows; Edge types into an ImGui
// input by canvas_field_set) and Edge's widget_key,
// from upstream's Tools/GuiTools.cpp. Not ported: keyboard_press,
// mouse_gesture, dialog_auto_answer, page_buttons.

#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/PersonOnly.hpp"
#include "slic3r/GUI/Mcp/KeyRules.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/PollUntil.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/weakref.h>
#include <wx/window.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

DragPlace drag_place(const json& value, const std::string& name)
{
    const bool has_ref = value.is_object() && value.contains("ref");
    const bool has_x   = value.is_object() && value.contains("x") && value.contains("y");
    if (has_ref == has_x || (has_x && (value.contains("across") || value.contains("down"))))
        fail("invalid_argument", name + " is {ref, across, down} or {x, y}");
    DragPlace place;
    if (has_x) {
        place.x = arg_int(value, "x", 0);
        place.y = arg_int(value, "y", 0);
        return place;
    }
    place.ref = arg_string(value, "ref");
    for (auto [key, number] : {std::pair<const char*, double*>{"across", &place.across}, {"down", &place.down}})
        if (value.contains(key)) {
            if (!value[key].is_number() || value[key].get<double>() < 0. || value[key].get<double>() > 1.)
                fail("invalid_argument", name + "." + key + " is 0 to 1");
            *number = value[key].get<double>();
        }
    return place;
}

// Edge: what widget_click {button:"wheel"}, {button:"focus"} or {button:"left_slow"} and widget_key share: `queue` puts the input on its way, as a click is, and
// the reply waits for what came of it, unless a dialog it opened keeps the handler.
ToolResult send_and_read(ToolContext& ctx, const std::function<json(UiInspector&, const std::shared_ptr<SentInput>&)>& queue)
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "The wheel, keys and the focus are sent only in agent test mode");
    AutomationRuntime& runtime = ctx.runtime();
    const auto         sent    = std::make_shared<SentInput>();
    const json         asked   = ctx.run_ui([&]() -> json {
        runtime.modals().require_not_held();
        runtime.core().guard_input_target(runtime.modals().in_dialog());
        json out       = queue(runtime.inspector(), sent);
        out["dialogs"] = runtime.modals().opened();
        return out;
    });
    json reply = asked;
    reply.erase("dialogs");
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
        const json now = ctx.observe_ui([&]() -> json {
            const bool dialog = runtime.modals().any_open() && runtime.modals().opened() != asked["dialogs"].get<std::uint64_t>();
            // A dialog the input opened runs a loop of its own: this is asked in it, before the input is done.
            return {{"done", sent->done}, {"result", sent->result}, {"dialog", dialog}};
        });
        if (now["dialog"].get<bool>()) {
            reply.update(now["result"]);
            reply["dialog_open"] = true; // app_state.dialogs, dialog_answer
            return ToolResult::ok(reply);
        }
        if (now["done"].get<bool>()) {
            reply.update(now["result"]);
            return ToolResult::ok(reply);
        }
        if (std::chrono::steady_clock::now() > until || ctx.cancelled()) {
            reply["queued"] = true; // not run yet
            return ToolResult::ok(reply);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
}

// Edge (mcp gaps PR-17): a click on a button of a notification (app_state's `notifications`), queued as any click is.
// What the button leads to was judged when it was listed (NotificationManager::link_refusal) and is judged again here.
ToolResult press_notification(ToolContext& ctx, const NotificationRef& ref)
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "A notification's buttons are pressed only in agent test mode");
    AutomationRuntime& runtime = ctx.runtime();
    return ToolResult::ok(ctx.run_ui([&runtime, ref]() -> json {
        runtime.modals().require_not_held();
        if (runtime.modals().in_dialog())
            fail("dialog_open", "A modal dialog is open; only its own elements can be clicked");
        runtime.core().guard_input_target(false);
        const NotificationManager* manager = ui_plater().get_notification_manager();
        const NotificationManager::ShownButton* found = nullptr;
        const auto shown = manager != nullptr ? manager->shown_notifications() : std::vector<NotificationManager::ShownNotification>();
        for (const auto& one : shown)
            if (one.serial == ref.serial)
                for (const auto& button : one.buttons)
                    if (button.id == ref.button)
                        found = &button;
        if (found == nullptr)
            fail("stale_ref", "No such notification button is on screen any more; read app_state again");
        if (!found->refused.empty())
            fail("refused_link", found->refused);
        wxGetApp().CallAfter([&runtime, ref] {
            if (runtime.modals().any_open()) // a dialog or a menu opened between the reply and this
                return;
            if (Plater* plater = wxGetApp().plater(); plater != nullptr && plater->get_notification_manager() != nullptr)
                plater->get_notification_manager()->press_notification(ref.serial, ref.button);
        });
        return {{"queued", true}, {"clicked", reply_text(found->label, 200)}, {"kind", "notification_button"}};
    }));
}

} // namespace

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
        "A setting field carries its config option key. The orange arrow beside a setting is a `revert` with that key: `changed` (another "
        "value than the saved preset's; the arrow puts the saved one back) or `own value` (drawn with a lock: an object, part, height range or plate has "
        "a value of its own; it goes back to the global one); a row without an arrow has none listed. A list's rows follow it (at most 200 per list). An open "
        "drop-down list of the app's own kind is a `popup` (target popup lists only those): in agent test mode its rows follow it in order, each a `row` with "
        "`[checked]` on the picked one and `[disabled]` on a grey one, a group's title a `heading`, and after a preset's row its "
        "`favorite_star`, in the sidebar's preset lists with `[checked]` or `[unchecked]`; the popup's line says which rows its scrolling shows and the text typed to filter it; a list of filaments can need `max_nodes` 1000. "
        "widget_click takes a row or a star. A field that "
        "holds a secret shows no value. A 3D canvas lists the ImGui buttons, menus and sliders of its last frame by name, "
        "with a menu item's eye as `[checked]` or `[unchecked]`; canvas_click clicks one by its place, in the "
        "canvas's own pixels. The texts its panels and tooltips show are `imgui_text` lines (query imgui_text) among them, in reading "
        "order, a wrapped text whole, with the marks `[warning]`, `[orange]`, `[red]`, `[grey]` for its colour, `[disabled]`, `[clipped]` "
        "(scrolled out), `[partly clipped]`, `[cut]` (longer than 1000 bytes). Text drawn by hand is not listed, nor are the G-code "
        "lines beside the Preview (get_gcode_text). canvas_state lists a tool's handles, web_read reads what is in a web page, and a message box the system draws cannot "
        "be read. An open popup menu is no window: menu_list reads it."
        "  `max_nodes` (default 600, max "
        "2000) bounds the reply; `omitted` says how much was left out. `widget_click` and `widget_set` take a ref. A "
        "combo box or choice shows its picked row as its value, `selected=N` (0-based index, for duplicate labels), and "
        "names its rows after `options:`, in order; a long list is cut after 12 rows and says how many more there are "
        "(a widget_set with a value that is no row answers with up to 200 of them); `row tooltip:` is the picked row's hover text. An element a person "
        "could not see where it is carries a mark: `[scrolled out]` (out of its scrolling panel: widget_click scrolls it "
        "into view first) or `[off-screen]` (no room for it in the window, or past the window's edge: widget_click "
        "refuses it). The buttons of the title bar (File, Account, Calibration, save, undo...) are listed under "
        "`toolbar` as `tool` lines with their label, or `name=` for an icon, and `[disabled]` as drawn; they are "
        "apart from the `menu` lines, which hold the menus' items, and are not clicked yet. The "
        "reply also carries `dialogs`, the open modal dialogs as app_state "
        "lists them.",
        object_schema({{"target", enum_prop({"all", "main", "dialog", "popup"}, "What to read; default all")},
                       {"query", prop("string", "Keep only elements matching this text or kind")},
                       {"menus", prop("boolean", "List the main menus; default true")},
                       {"max_nodes", prop("integer", "Most elements to list; default 600, max 2000")}}),
        [](const json& args, ToolContext& ctx) {
            SnapshotOptions options;
            options.root          = arg_string(args, "target", "all");
            options.query         = arg_string(args, "query");
            options.max_nodes     = std::clamp(arg_int(args, "max_nodes", 600), 1, 2000);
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
        "list what the dialog has. cancel or close on a dialog without such a button closes it as its close box does: "
        "the dialog's own close handler runs, so what it saves on closing is saved, and it may stay open or ask. "
        "The press happens inside the app (the button's click event is handed to its handler): no pointer moves and no "
        "key is sent. It is queued and runs right after the reply, because a button may open another dialog: follow "
        "with `app_wait {for:\"no_dialog\"}` or app_state. Refused: a disabled button (the dialog disabled it on "
        "purpose), a button the dialog does not show, and a colour or font box the system draws, which has no "
        "buttons to press. A message box the system draws is answered too, by yes, no, ok or cancel as its buttons "
        "are (Windows and macOS); one that was just asked for is waited for up to 1 s, until its window is there. `dialog` (an id from app_state.dialogs) makes the call fail unless that dialog is still the "
        "innermost one. A file or folder picker (app_state.dialogs shows it with `picker`: mode open, save or folder, `filters`, the name it "
        "starts with) is never drawn in a test copy: it waits for `path`, or for button cancel. Open: the full path of a local "
        "file of a type in `filters` (`paths` for several, when `multiple`); a .3mf is copied into the data folder first, so the "
        "caller's file is never written. Save: a name, which goes to <datadir>/mcp/out/; an existing file needs `overwrite: true`. "
        "Folder: \".\" for <datadir>/mcp/out, or a name in it. Refused, and the picker stays open: a network path, a link that leads "
        "to one, a program, a file of the data folder of the slicer in daily use, any other place to save, and a picker whose "
        "file sets something settings_set refuses (refused_key; `picker.refused` says so). A menu is answered by menu_choose.",
        object_schema({{"button", prop("string", "yes, no, ok, cancel, close, apply, save, a button label or a numeric id; not needed with path")},
                       {"dialog", prop("integer", "The dialog's id from app_state.dialogs; default the innermost dialog")},
                       {"path", prop("string", "Picker: the file to open (full path), the name to save under, or the folder")},
                       {"paths", json{{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Picker of several files: full paths"}}},
                       {"filter", prop("integer", "Picker: the row of `filters` to use, from 0; default the first that fits")},
                       {"overwrite", prop("boolean", "Save picker: replace an existing file; default false")}}),
        [](const json& args, ToolContext& ctx) {
            const std::string  name   = arg_string(args, "button");
            const int          wanted = arg_int(args, "dialog", 0);
            AutomationRuntime& runtime = ctx.runtime();
            const bool         with_path = args.is_object() && (args.contains("path") || args.contains("paths"));
            // A held picker or menu waits in a loop of ours, so the UI thread answers. Any other dialog may hold it on
            // macOS, so nothing is asked there unless the published stack says something is held.
            std::optional<PickerInfo> picker;
            const json                open = runtime.modals().published();
            if (open.is_array() && !open.empty() && (open.back().contains("picker") || open.back().value("menu", false)))
                ctx.run_ui([&runtime, &picker]() -> json {
                    picker = runtime.modals().picker();
                    if (!picker)
                        runtime.modals().require_not_held();
                    return json();
                });
            if (picker)
                return answer_held_picker(ctx, args, *picker);
            if (with_path)
                fail("no_picker", "No file or folder picker is waiting");
            if (name.empty())
                fail("invalid_argument", "button is required");
#ifdef __APPLE__
            // macOS: an open system message box runs none of wx's events, so no UI call reaches it. Its button is
            // pressed from this thread instead, in this process (ModalTracker.hpp, press_open_message_box).
            if (std::optional<json> box = press_open_message_box(runtime.modals().published(), name, wanted)) {
                if (box->contains("code")) {
                    const std::string why = box->value("error", std::string());
                    box->erase("error");
                    throw ToolFailure(why, std::move(*box));
                }
                return ToolResult::ok(std::move(*box));
            }
#endif
            // One try at the press, on the UI thread. A system message box is on the modal stack from the moment
            // it is asked for, a little before its window exists: such a box comes back as {box_not_shown} and is
            // tried again below, from this thread, so the UI thread is never held waiting for it.
            json       not_shown;
            const auto press_once = [&ctx, &runtime, &not_shown, name, wanted]() -> std::optional<json> {
              json reply = ctx.run_ui([&runtime, name, wanted]() -> json {
                ModalTracker& modals = runtime.modals();
                wxDialog*     dialog = modals.top();
                if (dialog == nullptr)
                    throw ToolFailure("No modal dialog is open", {{"code", "no_dialog"}});
                const std::uint64_t serial = modals.serial(dialog);
                if (wanted != 0 && std::uint64_t(wanted) != serial)
                    throw ToolFailure("That dialog is not the innermost open one", {{"code", "not_innermost"}, {"dialogs", modals.snapshot()}});
                const std::string title = std::string(dialog->GetTitle().ToUTF8().data());
                const json buttons = dialog_buttons(dialog);
                // A message box the system draws is answered by the buttons its style gives it; any other such
                // dialog (a colour or font box) has nothing this command can press.
                const bool box = is_native_dialog(dialog);
                if (box && buttons.empty())
                    throw ToolFailure("The system draws this dialog: it has no buttons this command can press",
                                      {{"code", "native_dialog"}, {"title", title}});
                int id = resolve_dialog_button(dialog, name);
                if (id == wxID_NONE) {
                    // cancel and close stand for the close box of a wx dialog that has no such button; nothing else
                    // stands in for a button.
                    id = standard_dialog_button(name);
                    if (box || (id != wxID_CANCEL && id != wxID_CLOSE))
                        throw ToolFailure("The dialog shows no such button", {{"code", "no_such_button"}, {"title", title}, {"buttons", buttons}});
                }
                wxWindow* button = box ? nullptr : find_dialog_button(dialog, id);
                std::string label = button != nullptr ? std::string(wxStripMenuCodes(button->GetLabel()).ToUTF8().data()) : std::string();
                for (const json& b : buttons)
                    if (box && b["id"].get<int>() == id)
                        label = b["label"].get<std::string>();
                if (const std::string why = person_only_reason(button); !why.empty())
                    throw ToolFailure(why, {{"code", "person_only"}, {"title", title}, {"buttons", buttons}});
                if (button != nullptr && !button->IsEnabled())
                    throw ToolFailure("That button is disabled", {{"code", "button_disabled"}, {"title", title}, {"buttons", buttons}});
                // A dialog of the Device tab may ask before it sends a command ("not at home"); closing one sends nothing.
                if (id != wxID_CANCEL && id != wxID_CLOSE && id != wxID_NO)
                    refuse_real_device(dialog);
                if (box) {
                    // Pressed here: the press is itself a message queued to the box's window, so nothing runs before the
                    // reply, and wx does not count a system box as modal, which the queued press below asks about.
                    if (press_dialog_button(dialog, id, modals) != DialogPress::Pressed)
                        return {{"box_not_shown", true}, {"title", title}, {"buttons", buttons}};
                } else {
                    // Queued: the handler may open another modal dialog, whose loop would hold this call's reply.
                    wxWeakRef<wxDialog> weak(dialog);
                    wxGetApp().CallAfter([weak, id, &modals] {
                        if (wxDialog* still = weak.get(); still != nullptr && still->IsModal())
                            press_dialog_button(still, id, modals);
                    });
                }
                return {{"queued", true},
                        {"dialog", serial},
                        {"title", title},
                        {"button", id},
                        {"label", label},
                        {"native", box},
                        {"ends_without_button", !box && button == nullptr},
                        {"buttons", buttons}};
              });
              if (reply.value("box_not_shown", false)) {
                  not_shown = std::move(reply);
                  return std::nullopt;
              }
              return reply;
            };
            const auto wait = std::chrono::milliseconds(1000);
            int        tries = 0;
            const std::optional<json> pressed = poll_until(press_once, wait, std::chrono::milliseconds(50), [&ctx](std::chrono::milliseconds step) {
                if (ctx.cancelled())
                    throw ToolFailure("The call was stopped (job_cancel, or the app is closing)", {{"code", "cancelled"}});
                std::this_thread::sleep_for(step);
            }, &tries);
            if (!pressed)
                throw ToolFailure("The message box did not come on screen within 1 s, so its button could not be pressed; read app_state again",
                                  {{"code", "box_not_shown"}, {"waited_ms", wait.count()}, {"tries", tries},
                                   {"title", not_shown.value("title", std::string())}, {"buttons", not_shown.value("buttons", json::array())}});
            json out = *pressed;
            if (tries > 1)
                out["waited_for_box_ms"] = (tries - 1) * 50;
            return ToolResult::ok(std::move(out));
        });
    NativeCommand click = inspect_tool(
        "widget_click", L("Click an element"),
        "Clicks one element by its `ref` from widget_list, or a notification's button by its `ref` from app_state's notifications: a menu item, a button, a checkbox, switch or toggle, a "
        "notebook tab, or a static text / Label that listens for a mouse click (e.g. the Nozzles row's \"Settings ›\"), "
        "a `revert` arrow beside a setting, "
        "or a combo box of the app's own kind (its list opens, or closes; widget_set picks a row), or a `tab` of the sidebar's settings pages (its value says how many settings are changed there), "
        "or a `row` of an open drop-down list (picks it and closes the list; one scrolled out is scrolled to first) or its `favorite_star` (adds or removes the favourite; the list stays open). "
        "The click happens inside the app: the element's own click event is handed to its handler. No "
        "pointer moves, no key is sent, and nothing on the screen outside the app is touched. It is queued and runs "
        "right after the reply, because a click may open a dialog: follow with app_state or widget_list. Refused: a "
        "stale ref (call widget_list again), an element that is not shown, disabled or hidden from automation, any "
        "other kind of element (fields take a value by widget_set; the rows of other lists, a drop-down list's headings and its rows that start the setup wizard, and toolbar buttons "
        "are not clicked yet: `unsupported`; canvas_click clicks in the 3D canvas, web_click clicks in a web page), and, "
        "while a modal dialog is open, any element outside that dialog. With no dialog open a click is a change like "
        "any other: it is refused while a slice or another operation holds the project (app_wait first). It types nothing: widget_set does. "
        "An element a person could not see is not clicked: one scrolled out of its panel is first scrolled into view by "
        "the panel's own scrolling (the reply then has `scrolled: true`); one with no room in its window or past its "
        "edge is refused with `not_shown` (widget_list marks it `[off-screen]`). "
        "A checkbox or switch bound to a setting settings_set refuses (bbl_use_printhost ...) is refused with "
        "refused_key, as widget_set refuses it. A control that takes its answer from the person at the computer only "
        "(running a plug-in without the sandbox) is refused with person_only, here and in widget_set. A static text gets only a mouse press and release: one that listens "
        "for none does nothing (the reply still says queued), and a link label cannot open a page, since every "
        "browser launch goes through the app's one launcher, which refuses in this mode (link controls are not "
        "clicked at all). "
        "A control of the Bambu Device tab is clicked only while the pretend printer is selected (`not_pretend_printer`; "
        "pretend_printer_load lists them), and what it would send is read in pretend_printer_state. "
        "What a click leads to is still under the test copy's cuts: sends to printers, printer control, cloud "
        "sign-in, downloads and browser launches are refused. A popup menu it opens waits for menu_choose, a file picker for "
        "dialog_answer {path}. `button: \"right\"` sends a right-click instead: to a project_tile or nozzle_tile, a preset "
        "list or any other element that shows a menu of its own (menu_list reads it); an element without one ignores it. "
        "The 3D view's menu is canvas_click's. `button: \"wheel\"` turns the mouse wheel over the element by `notches` (1 up, -1 down): "
        "the control under it scrolls or passes it on to the panel around it, as with a real wheel; give any control of a page to "
        "scroll that page. The reply has `scrolled` (what moved, `before` and `after`), the element's value before and after, and "
        "`moved: false` when nothing did; the 3D view's wheel is canvas_click's, a web page's web_scroll. `button: \"focus\"` (agent test mode only) "
        "clicks nothing and puts the keyboard focus on the control, as Tab or a click there would (a button, a field, a list): the field that had it is left, which stores "
        "what was typed there, and an open drop-down list closes. The reply has `focused`, and `focus_on` when something else has it. Leaving a temperature field sends its value even when nothing was typed, at whatever call moves the focus on, and may open a "
        "message there. `button: \"left_slow\"` (agent test mode only) presses a button of the app's own kind, lets the events the press caused run, and only then "
        "releases it, where a plain click does both in one go: the field that had the focus is left first, and a message it opens comes "
        "between the two and takes the release (`released: false`, dialog_open: true). `acted` says whether the button's own click was raised all the same (left out while a dialog that click opened is up)."
        " A combo_button \"Edit preset\" (the pencil in the sidebar's printer box) opens the Printer settings "
        "window, \"Edit\" in a filament row's menu the Filament one: its pages are its TabCtrl selector, its rows take widget_set, and "
        "window_set {state: \"closed\"} closes it. The button \"Search in preset\" there opens the search field: widget_set types in it, and its "
        "search_result rows are clicked. The object list's search opens with `button: \"focus\"` on the text field above the list "
        "(settings_page_select {region: \"objects\"} shows it): widget_set {commit: \"none\"} filters, a click on a search_result selects "
        "the object, window_set {state: \"closed\"} closes the list, and so does another tab, but not going back to region global. A notification's button (n12.link, n12.more, n12.minimize, n12.close; agent test mode only) does "
        "what a click on it does: \"Jump to\" selects the object and opens the setting. One listed with `refused` (it opens a web page or a "
        "folder, stores a preference, starts an update, ...) is refused with refused_link; the ref is stale once the text changes.",
        object_schema({{"ref", prop("string", "The element's ref from widget_list, for example w12 or m7, or a notification button's from app_state, for example n12.link")},
                       {"button", enum_prop({"left", "right", "wheel", "focus", "left_slow"}, "The mouse button, focus to give the control the keyboard, or left_slow for a press and a later release; default left")},
                       {"notches", prop("integer", "Needed with button wheel: 1 to 50 up, -1 to -50 down")}},
                      {"ref"}),
        [](const json& args, ToolContext& ctx) {
            const std::string  ref     = arg_string(args, "ref");
            if (const std::optional<NotificationRef> notification = parse_notification_ref(ref)) {
                if (arg_string(args, "button", "left") != "left" || args.contains("notches"))
                    fail("invalid_argument", "A notification's button takes a left click only");
                return press_notification(ctx, *notification);
            }
            if (arg_string(args, "button", "left") == "wheel") {
                const int notches = arg_int(args, "notches", 0);
                if (!valid_notches(notches))
                    fail("invalid_argument", "Give notches with button wheel: 1 to 50 or -1 to -50");
                return send_and_read(ctx, [ref, notches](UiInspector& inspector, const std::shared_ptr<SentInput>& sent) {
                    return inspector.turn_wheel(ref, notches, sent);
                });
            }
            if (args.is_object() && args.contains("notches"))
                fail("invalid_argument", "notches goes with button wheel");
            if (arg_string(args, "button", "left") == "focus")
                return send_and_read(ctx, [ref](UiInspector& inspector, const std::shared_ptr<SentInput>& sent) { return inspector.take_focus(ref, sent); });
            if (arg_string(args, "button", "left") == "left_slow")
                return send_and_read(ctx, [ref](UiInspector& inspector, const std::shared_ptr<SentInput>& sent) { return inspector.press_then_release(ref, sent); });
            const bool         right   = arg_string(args, "button", "left") == "right";
            AutomationRuntime& runtime = ctx.runtime();
            return ToolResult::ok(ctx.run_ui([&runtime, ref, right] {
                // With a dialog open the inspector keeps the click inside it; without one the target is in the
                // main window, and a click there is a change like any other.
                runtime.modals().require_not_held();
                runtime.core().guard_input_target(runtime.modals().in_dialog());
                return right ? runtime.inspector().right_click(ref) : runtime.inspector().click(ref);
            }));
        });
    click.group      = "The GUI";
    click.read_only  = false;
    click.idempotent = false;
    // Recover, not Mutate: a dialog's own checkbox or button must be clickable while the dialog is open. The
    // inspector refuses every element outside the innermost dialog (UiInspector::click()), and a click outside a
    // dialog gets the mutate guard and the operation admission in the handler (McpCore::guard_input_target).
    click.guard   = GuardClass::Recover;
    click.journal = true; // an action, as upstream records it
    catalog.add(click);

    NativeCommand set = inspect_tool(
        "widget_set", L("Set a control's value"),
        "Gives one control a value by its `ref` from widget_list, the way a person's edit does: the control takes "
        "the value and its own change events are handed to its handlers, so what an edit by hand sets off runs (a "
        "setting field marks its preset modified, a preset list switches the preset, a Preferences choice is "
        "stored). It happens inside the app: no pointer moves, no key is sent and nothing is focused. `value` by "
        "kind: a text field takes a string (or a number, written as text); a number field (spin) and a slider a "
        "whole number; a checkbox, switch, toggle or radio button true or false; a combo box, choice, list box, "
        "radio group or page tabs one of its rows, by its label as widget_list shows it or by its index from 0 (a label that "
        "several rows carry needs the index — widget_list shows `selected=N` for the current row; headings and the "
        "rows of a preset list that start the setup wizard are no choice). An editable combo also takes free text "
        "that is not a row (`typed: true` in the reply); secret fields stay refused. `commit`, for a text or number "
        "field: focus (default: the field is left, which is when a "
        "setting field stores what was typed), enter (Enter first, then left), enter_stay (agent test mode only: Enter, and the field is not left, so a warning "
        "Enter opens stays to be read: widget_list {target:\"popup\"}) or none (the text only, nothing "
        "stored). It is queued and runs right after the reply, because a change may open a dialog (a preset "
        "switch asks about unsaved changes, a field refuses a value): the reply says what was asked "
        "(`value_before`, and `value`, `checked` or `index` + `selected`), not what came of it. Follow with "
        "app_state, widget_list or settings_get, and window_list or app_state.dialogs for a dialog. A checkbox "
        "that is as asked already gets nothing (`changed: false`). Refused as widget_click refuses: a stale ref, "
        "an element that is not shown, disabled (`disabled`), hidden from automation, with no room in its window "
        "(`not_shown`; one scrolled out of its panel is scrolled into view first, `scrolled: true`), outside the "
        "open modal dialog, or, with no dialog open, while a slice or another operation holds the project. Also "
        "refused: a value the control cannot take (`invalid_arguments`, with the rows of a list in `options`; so is text that is not a row of a read-only combo), a "
        "read-only field (`read_only`), and with `unsupported` and the control's `class`: a field that holds a "
        "secret (a password, an access code, a key), a checkbox with three states, "
        "and every other kind of element (menu items, notebook tabs, list and table rows, toolbar buttons, colour "
        "pickers, the 3D canvas; web_set sets a field in a web page). An `input` of a panel in the 3D view (kind imgui, class input: "
        "position_x, rotation_z, size_y ...) is typed into for real: it is clicked, its text selected and typed over, and `commit` "
        "leaves it or presses Enter; the reply waits for that and has `value_before`, `value` as the field shows it then, and "
        "`changes` with the undo steps, as canvas_click's. Text the field does not take is `invalid_arguments` and leaves it as it was; "
        "a field scrolled out of its panel is `not_shown`. A field bound to a setting settings_set refuses (where a printer is "
        "reached, a program to run, a file to load: print_host, host_type, post_process, bed_custom_texture ...) is "
        "refused before anything is queued, with code refused_key, its `key` and `class`, whatever kind of field it "
        "is (text, combo, number, slider, checkbox).",
        object_schema({{"ref", prop("string", "The control's ref from widget_list, for example w12")},
                       {"value", json{{"type", json::array({"string", "number", "boolean"})},
                                      {"description", "The text, the number, true or false, or a row's label or index"}}},
                       {"commit", enum_prop({"focus", "enter", "enter_stay", "none"}, "How a text or number field stores the text; default focus")}},
                      {"ref", "value"}),
        [](const json& args, ToolContext& ctx) {
            const std::string  ref     = arg_string(args, "ref");
            const std::string  commit  = arg_string(args, "commit", "focus");
            const json         value   = args.is_object() && args.contains("value") ? args["value"] : json();
            if (commit == "enter_stay" && !AgentTestMode::enabled())
                fail("not_test_mode", "commit enter_stay works in agent test mode only");
            AutomationRuntime& runtime = ctx.runtime();
            // An item of a panel in the 3D view is worked by the mouse and keys of the canvas commands.
            const bool in_canvas = ctx.run_ui([&runtime, &ref]() -> json {
                runtime.modals().require_not_held();
                return runtime.inspector().imgui_target(ref).has_value();
            }).get<bool>();
            if (in_canvas) {
                if (commit == "enter_stay")
                    fail("invalid_arguments", "commit enter_stay is for the fields of a window; an input of the 3D view takes focus, enter or none");
                const std::optional<std::string> text = wanted_text(value);
                if (!text || value.is_boolean())
                    fail("invalid_arguments", "Give a string or a number for an input of the 3D view (canvas_click works a checkbox there)");
                return ctx.call_child("canvas_field_set", {{"ref", ref}, {"text", *text}, {"commit", commit}});
            }
            return ToolResult::ok(ctx.run_ui([&runtime, ref, value, commit] {
                // As for a click: inside an open dialog the inspector keeps the change to that dialog; without one
                // it is a change like any other.
                runtime.modals().require_not_held();
                runtime.core().guard_input_target(runtime.modals().in_dialog());
                return runtime.inspector().set_value(ref, value, commit);
            }));
        });
    set.group      = "The GUI";
    set.read_only  = false;
    set.idempotent = false;
    set.guard      = GuardClass::Recover; // as widget_click: a dialog's own fields must take a value
    set.journal    = true;
    catalog.add(set);

    NativeCommand key = inspect_tool(
        "widget_key", L("Press a key on a control"),
        "Presses a key on one control by its `ref` from widget_list, as if it had the keyboard; the focus stays where it is and no real "
        "key is pressed. `key` by kind: a combo box of the app's own kind takes the arrows (the next row), enter or space (opens the "
        "list), and in a list that filters escape, backspace and a character; page tabs the arrows; a number field up and down; a text field "
        "up, down, pageup, pagedown and escape; the tree of \"Customize view\" the arrows, home, end, pageup, pagedown and space (its box); a list the arrows, home, end, pageup, pagedown and escape (`shift` extends the "
        "selection), and the list of objects also delete and a digit (the filament), which act on the rows selected in the list: "
        "the selection of the 3D view does not follow the arrows here, object_select sets both. `repeat` holds the key down for that many "
        "presses. The reply has the value or the selected rows before and after, and `taken: false` when the control uses no such "
        "key. Refused: Ctrl and Alt combinations, function keys and other shortcuts of the window (`refused_shortcut`), every key on a button, "
        "checkbox, switch or tab (`unsupported`: widget_click clicks, and refuses what may not be clicked), typing and Enter in a field "
        "(widget_set does both), a field widget_set refuses (a secret, `refused_key`), an arrow onto a row of a preset list that starts the "
        "setup wizard (`refused_row`), and what widget_click refuses of any element. canvas_key presses a key in the 3D view.",
        object_schema({{"ref", prop("string", "The control's ref from widget_list")},
                       {"key", prop("string", "down, up, left, right, home, end, pageup, pagedown, enter, space, escape, backspace, delete or a character")},
                       {"shift", prop("boolean", "Hold Shift")},
                       {"repeat", prop("integer", "Presses before the release, 1 to 50; default 1")}},
                      {"ref", "key"}),
        [](const json& args, ToolContext& ctx) {
            const std::string ref    = arg_string(args, "ref");
            const int         repeat = arg_int(args, "repeat", 1);
            KeyPress          pressed;
            std::string       err;
            if (!parse_key(arg_string(args, "key"), arg_bool(args, "shift", false), false, false, pressed, err))
                fail("invalid_argument", err);
            if (repeat < 1 || repeat > kMaxKeyRepeat)
                fail("invalid_argument", "repeat is 1 to 50");
            return send_and_read(ctx, [ref, pressed, repeat](UiInspector& inspector, const std::shared_ptr<SentInput>& sent) {
                return inspector.press_key(ref, pressed, repeat, sent);
            });
        });
    key.group      = "The GUI";
    key.read_only  = false;
    key.idempotent = false;
    key.guard      = GuardClass::Recover; // as widget_click
    key.journal    = true;
    catalog.add(key);

    const json drag_place_schema = {{"type", "object"},
                                    {"properties",
                                     {{"ref", prop("string", "An element from widget_list")},
                                      {"across", prop("number", "0 (its left edge) to 1 (its right edge); default 0.5")},
                                      {"down", prop("number", "0 (its top) to 1 (its bottom); default 0.5")},
                                      {"x", prop("integer", "Without ref: pixels from the left of the main window, as widget_list counts")},
                                      {"y", prop("integer", "Without ref: pixels from the top")}}},
                                    {"additionalProperties", false}};
    NativeCommand drag = inspect_tool(
        "widget_drag", L("Drag with the mouse"),
        "Presses the left mouse button at `from`, moves to `to` in `steps` and lets go there, outside the 3D view (canvas_drag): a title of a sidebar "
        "section, the dotted grip above a docked column, the edge between two columns. The events go to the window under `from`, or to the one that takes the "
        "mouse meanwhile; no real pointer moves. `hold: true` leaves the button down at `to`, for a window_screenshot of what the drag shows; the next "
        "widget_drag without `from` goes on from there. The reply has `pressed_on` and `released` or `held`. Not reached: the title bar of a window, "
        "which the system drags (window_set moves one), and whatever asks the system where the real pointer is. Refused as widget_click refuses. "
        "Agent test mode only.",
        object_schema({{"from", drag_place_schema},
                       {"to", drag_place_schema},
                       {"steps", prop("integer", "Mouse moves, 1 to 100; default 8")},
                       {"shift", prop("boolean", "Hold Shift")},
                       {"ctrl", prop("boolean", "Hold Ctrl")},
                       {"alt", prop("boolean", "Hold Alt")},
                       {"hold", prop("boolean", "Keep the button down at the end")}},
                      {"to"}),
        [](const json& args, ToolContext& ctx) {
            DragCall call;
            if (args.contains("from"))
                call.from = drag_place(args["from"], "from");
            call.to    = drag_place(args.contains("to") ? args["to"] : json(), "to");
            call.steps = arg_int(args, "steps", 8);
            if (call.steps < 1 || call.steps > 100)
                fail("invalid_argument", "steps is 1 to 100");
            call.shift = arg_bool(args, "shift", false);
            call.ctrl  = arg_bool(args, "ctrl", false);
            call.alt   = arg_bool(args, "alt", false);
            call.hold  = arg_bool(args, "hold", false);
            return send_and_read(ctx, [call](UiInspector& inspector, const std::shared_ptr<SentInput>& sent) { return inspector.drag(call, sent); });
        });
    drag.group      = "The GUI";
    drag.read_only  = false;
    drag.idempotent = false;
    drag.guard      = GuardClass::Recover; // as widget_click
    drag.journal    = true;
    catalog.add(drag);

    answer.group      = "The GUI";
    answer.read_only  = false;
    answer.idempotent = false;
    answer.guard      = GuardClass::Recover;
    answer.journal    = true;
    catalog.add(answer);
}

}}} // namespace Slic3r::GUI::Mcp
