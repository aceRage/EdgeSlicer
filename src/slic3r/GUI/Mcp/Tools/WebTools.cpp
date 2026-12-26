// Edge: the app's own web pages (Home, the setup wizard, the Stream tab, the Printers and Work List pages, the plugin
// dialogs), read and clicked by refs as widget_list and widget_click do for native controls: web_list, web_read,
// web_click, web_set, web_scroll, web_wait. Upstream's commands for web pages (OrcaSlicer #17819, WebPages.cpp) are
// not ported; this is a much smaller set of our own.
//
// The limits, all of them asked again on every call:
// - agent test mode only: outside it every command refuses, whatever else holds;
// - the app's own pages only (page_verdict()): the view's address is checked on the UI thread as the script is sent,
//   and the script compares it with the page it finds itself in, so a page that moved on in between is not read;
// - one fixed script (WebPageScript.cpp); a caller's words reach it as data;
// - every string that comes back is masked (mask_page_json()) before anything else is done with it, the search and
//   the wait for a text included, so neither can be used to guess at a secret;
// - a click runs the page's own handlers, so what it starts is stopped where everything in test mode is stopped: at
//   the functions that open a connection, start a send or start a program (AgentTestMode.hpp).

#include "slic3r/GUI/Mcp/AutomationRuntime.hpp"
#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/ModalTracker.hpp"
#include "slic3r/GUI/Mcp/PollUntil.hpp"
#include "slic3r/GUI/Mcp/UiInspector.hpp"
#include "slic3r/GUI/Mcp/WebPageRules.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PageServerSecurity.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <nlohmann/json.hpp>

#include <wx/dialog.h>
#include <wx/toplevel.h>
#include <wx/weakref.h>
#include <wx/webview.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr std::chrono::milliseconds kScriptTimeout{5000};

void require_test_mode()
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "The web page commands work only in agent test mode");
}

std::string page_secret()
{
    std::string token;
    page_server::strip_token_param(wxGetApp().page_url("/web/"), &token);
    return token;
}

// ---- the views. UI thread. ----

struct KnownView
{
    wxWeakRef<wxWebView> view;
    std::uint64_t        id = 0;
};

// The live views with their numbers, which are never reused.
std::vector<KnownView>& known_views()
{
    static std::vector<KnownView> views;
    static std::uint64_t          next = 0;
    views.erase(std::remove_if(views.begin(), views.end(), [](const KnownView& k) { return k.view.get() == nullptr; }), views.end());
    for (wxWebView* view : WebView::LiveViews())
        if (view != nullptr && !hidden_from_automation(view) &&
            std::none_of(views.begin(), views.end(), [view](const KnownView& k) { return k.view.get() == view; })) {
            KnownView k;
            k.view = view;
            k.id   = ++next;
            views.push_back(k);
        }
    return views;
}

std::string address_of(wxWebView& view) { return std::string(view.GetCurrentURL().ToUTF8().data()); }

PageVerdict verdict_of(wxWebView& view)
{
    const std::string url = address_of(view);
    return page_verdict(url, wxGetApp().is_own_page_url(url));
}

json view_json(const KnownView& known)
{
    wxWebView&        view    = *known.view;
    const PageVerdict verdict = verdict_of(view);
    json              out{{"view", "p" + std::to_string(known.id)}, {"readable", verdict.allowed}, {"shown", view.IsShownOnScreen()}};
    if (wxWindow* top = owning_window(&view))
        out["window"] = label_of(top);
    if (verdict.allowed)
        out["page"] = verdict.page;
    else {
        out["code"]   = verdict.code;
        out["reason"] = verdict.message;
    }
    return out;
}

json views_json()
{
    json out = json::array();
    for (const KnownView& known : known_views())
        out.push_back(view_json(known));
    return out;
}

// The view a call names, or, when it names none, the only readable page a person could work with now: in the
// innermost dialog while one is open, else on screen.
const KnownView& pick_view(const std::string& ref, wxDialog* modal)
{
    std::vector<KnownView>& views = known_views();
    if (!ref.empty()) {
        const std::optional<std::uint64_t> id = parse_view_ref(ref);
        for (const KnownView& known : views)
            if (id && known.id == *id)
                return known;
        throw ToolFailure("No such web view; call web_list again", {{"code", "no_such_view"}, {"views", views_json()}});
    }
    const KnownView* found = nullptr;
    int              count = 0;
    for (const KnownView& known : views)
        if (known.view->IsShownOnScreen() && (modal == nullptr || owning_window(known.view.get()) == modal) && verdict_of(*known.view).allowed) {
            found = &known;
            ++count;
        }
    if (count != 1)
        throw ToolFailure(count == 0 ? "No page of the app is on screen (in the open dialog, while one is open)" : "Several pages are on screen: give `view`",
                          {{"code", count == 0 ? "no_page" : "which_view"}, {"views", views_json()}});
    return *found;
}

// ---- running the script ----

// Shared with the callback, which may come after the call has given up.
struct Pending
{
    std::mutex              mutex;
    std::condition_variable ready;
    bool                    done = false, ok = false;
    std::string             result;
};

struct PageReply
{
    json          body; // masked
    std::uint64_t view = 0, document = 0;
    std::string   page;

    std::string revision() const { return std::to_string(document) + "." + std::to_string(body.value("rev", std::uint64_t(0))); }
};

// Sends one operation to a page and waits for its answer, off the UI thread. `view` names the page ("" for the one on
// screen). `input`: the operation clicks or changes something, so the page must be on screen, in the innermost dialog
// when one is open, and, without a dialog, no operation may hold the project.
PageReply run_in_page(ToolContext& ctx, const std::string& view, json request, bool input)
{
    require_test_mode();
    AutomationRuntime& runtime = ctx.runtime();
    const auto         pending = std::make_shared<Pending>();
    PageReply          out;
    std::string        secret;
    ctx.run_ui([&]() -> json {
        wxDialog* const  modal = runtime.modals().top();
        const KnownView& known = pick_view(view, modal);
        wxWebView&       web   = *known.view;
        if (input) {
            if (modal != nullptr && owning_window(&web) != modal)
                throw ToolFailure("A modal dialog is open; only its own page can be clicked or set",
                                  {{"code", "dialog_open"}, {"dialogs", runtime.modals().snapshot()}});
            if (!web.IsShownOnScreen())
                fail("not_shown", "That page is not on screen: open its tab or window first");
            runtime.modals().require_not_held();
            runtime.core().guard_input_target(modal != nullptr);
        }
        const std::string url     = address_of(web);
        const PageVerdict verdict = page_verdict(url, wxGetApp().is_own_page_url(url));
        if (!verdict.allowed)
            fail(verdict.code, verdict.message);
        // A number for the document the script finds itself in, taken only by one it has not been in before.
        static std::uint64_t s_document = 0;
        request["page"]                 = page_address(url);
        request["doc"]                  = ++s_document;
        out.view                        = known.id;
        out.page                        = verdict.page;
        secret                          = page_secret();
#ifndef __WIN32__
        fail("unsupported", "Web pages can be read and clicked on Windows only so far; window_screenshot shows them");
#endif
        if (!WebView::RunScriptForResult(&web, page_script(request), [pending](bool ok, const std::string& result) {
                {
                    std::lock_guard<std::mutex> lock(pending->mutex);
                    pending->done   = true;
                    pending->ok     = ok;
                    pending->result = result;
                }
                pending->ready.notify_all();
            }))
            fail("not_ready", "The web view is still starting; try again");
        return json();
    });

    {
        std::unique_lock<std::mutex> lock(pending->mutex);
        const auto                   until = std::chrono::steady_clock::now() + kScriptTimeout;
        while (!pending->done && std::chrono::steady_clock::now() < until && !ctx.cancelled())
            pending->ready.wait_for(lock, std::chrono::milliseconds(100));
        if (!pending->done)
            fail("page_busy", "The page did not answer within 5 s: it is still loading, busy, or gone");
        out.body = pending->ok ? json::parse(pending->result, nullptr, false) : json();
    }
    // No object: the page went away under the script.
    if (!out.body.is_object())
        fail("page_changed", "The page is being replaced by another one; read it again");
    out.body = mask_page_json(std::move(out.body), secret);
    if (out.body.contains("error"))
        throw ToolFailure(out.body.value("message", std::string("The page refused the call")), {{"code", out.body.value("error", std::string())}});
    out.document = out.body.value("doc", std::uint64_t(0));
    return out;
}

json reply_head(const PageReply& r)
{
    json out{{"view", "p" + std::to_string(r.view)}, {"page", r.page}, {"revision", r.revision()}};
    if (r.body.value("loading", false))
        out["loading"] = true;
    if (r.body.contains("boxes"))
        out["script_boxes"] = r.body["boxes"];
    return out;
}

WebRef element_ref(const json& args)
{
    const std::optional<WebRef> ref = parse_web_ref(arg_string(args, "ref"));
    if (!ref)
        fail("stale_ref", "Not an element's ref; web_read gives them, for example p3.7.12");
    return *ref;
}

json input_reply(ToolContext& ctx, const json& args, json request)
{
    require_test_mode();
    const WebRef ref   = element_ref(args);
    request["element"] = ref.element;
    request["refDoc"]  = ref.document;
    const PageReply r  = run_in_page(ctx, "p" + std::to_string(ref.view), std::move(request), true);
    json            out = reply_head(r);
    for (const char* key : {"queued", "changed", "target"})
        if (r.body.contains(key))
            out[key] = r.body[key];
    return out;
}

const char* const kRefHelp  = "The element's ref from web_read, for example p3.7.12";
const char* const kViewHelp = "The page's view from web_list, for example p3; default the one page on screen";

} // namespace

void register_web_tools(CommandCatalog& catalog)
{
    const char* const group = "Web pages";

    NativeCommand list = inspect_tool(
        "web_list", L("List the web pages"),
        "The web views the app has open now: `view` (for web_read), the `window` it is in, whether it is `shown`, and "
        "`readable` with its `page` (home/index.html, guide/21/index.html, orca/stream_center.html ...). A view that is "
        "not readable says why (`code`, `reason`) and never its address: foreign_page (another site, a printer's own "
        "page, a page another process such as the hub serves), login_page, canvas_page (the bundled Flutter pages, the "
        "U1's Device tab among them, are drawn on a canvas) or empty_page.",
        object_schema({}), [](const json&, ToolContext& ctx) {
            require_test_mode();
            return ToolResult::ok({{"views", ctx.run_ui([] { return views_json(); })}});
        });
    list.group = group;
    catalog.add(list);

    NativeCommand read = inspect_tool(
        "web_read", L("Read a web page"),
        "Reads one of the app's own web pages as text, one element per line: `[ref] role \"name\" #id = \"value\" tip "
        "\"tooltip\" (states)`, indented by nesting: buttons, links, fields, selects with their rows, checkboxes, tabs, "
        "anything that takes a click (role clickable), and the text between. Only what the page shows is listed; "
        "\"scrolled out\" marks what lies outside the window. It only reads. A secret is never listed: a field for a "
        "password, an access code, a token or a key says (secret) and no value, and addresses, tokens and serial numbers "
        "in the text are [masked]. A frame is named, never read. `query` keeps the lines that contain it; `under` reads "
        "below one element. The reply's `revision` is for web_wait. `script_boxes`: what the page asked by confirm(), "
        "alert() or prompt(); each was cancelled at once.",
        object_schema({{"view", prop("string", kViewHelp)},
                       {"under", prop("string", "Read only below this element's ref")},
                       {"query", prop("string", "Keep only lines that contain this text")},
                       {"max_nodes", prop("integer", "Most elements to list; default 300, max 1000")}}),
        [](const json& args, ToolContext& ctx) {
            require_test_mode();
            json        request{{"op", "read"}};
            std::string view = arg_string(args, "view");
            if (const std::string under = arg_string(args, "under"); !under.empty()) {
                const WebRef ref  = element_ref({{"ref", under}});
                request["under"]  = ref.element;
                request["refDoc"] = ref.document;
                view              = "p" + std::to_string(ref.view);
            }
            const PageReply r = run_in_page(ctx, view, std::move(request), false);
            std::size_t     shown = 0, omitted = 0;
            json            out  = reply_head(r);
            const std::string tree = format_page_nodes(r.body.value("nodes", json::array()), r.view, r.document, arg_string(args, "query"),
                                                       std::size_t(std::clamp(arg_int(args, "max_nodes", 300), 1, 1000)), shown, omitted);
            out["title"] = r.body.value("title", std::string());
            out["nodes"] = shown;
            if (omitted += r.body.value("cut", std::size_t(0)); omitted > 0)
                out["omitted"] = omitted;
            out["tree"] = tree;
            return ToolResult::ok(std::move(out));
        });
    read.group = group;
    catalog.add(read);

    NativeCommand click = inspect_tool(
        "web_click", L("Click in a web page"),
        "Clicks one element of one of the app's own web pages by its `ref` from web_read. It is scrolled into view first; "
        "the page's own click handlers run, inside the app: no pointer moves and no key is sent. Queued: it runs right "
        "after the reply, because it may open a dialog or another page; follow with web_wait, web_read or app_state (a "
        "picture taken in the same moment can still show the page as it was). "
        "What a click starts is held to the test copy's limits as everything else is: nothing is sent, printed, "
        "downloaded or opened outside the app. Refused: a stale ref, an element that is disabled, not shown or covered "
        "by something else on the page (`covered`), a file field, a page that is not on screen, and, while a modal dialog "
        "is open, every page outside it.",
        object_schema({{"ref", prop("string", kRefHelp)}}, {"ref"}),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(input_reply(ctx, args, {{"op", "click"}})); });

    NativeCommand set = inspect_tool(
        "web_set", L("Set a field in a web page"),
        "Gives a field of one of the app's own web pages a value by its `ref` from web_read, as an edit by hand does: the "
        "page's input and change handlers run. `value`: a string or a number for a text field, a row's label or its index "
        "from 0 for a select, true or false for a checkbox, a switch or a radio button. `enter` presses Enter in the field "
        "before it is left (the page alone sees the key). Queued as web_click is; `changed: false` when it is so already. "
        "Refused as web_click refuses, and: a field that holds a secret (`secret_field`), a read-only field, a value the "
        "field cannot take.",
        object_schema({{"ref", prop("string", kRefHelp)},
                       {"value", json{{"type", json::array({"string", "number", "boolean"})},
                                      {"description", "The text, the number, true or false, or a row's label or index"}}},
                       {"enter", prop("boolean", "Press Enter in the field too; default false")}},
                      {"ref", "value"}),
        [](const json& args, ToolContext& ctx) {
            return ToolResult::ok(input_reply(
                ctx, args, {{"op", "set"}, {"value", args.is_object() ? args.value("value", json()) : json()}, {"enter", arg_bool(args, "enter", false)}}));
        });

    NativeCommand scroll = inspect_tool(
        "web_scroll", L("Scroll a web page"),
        "Scrolls one of the app's own web pages until the element `ref` (from web_read) is in view, so a picture shows it "
        "and a list that fills as it is scrolled goes on. Refused as web_click refuses a page.",
        object_schema({{"ref", prop("string", kRefHelp)}}, {"ref"}),
        [](const json& args, ToolContext& ctx) { return ToolResult::ok(input_reply(ctx, args, {{"op", "scroll"}})); });

    for (NativeCommand* command : {&click, &set, &scroll}) {
        command->group      = group;
        command->read_only  = false;
        command->idempotent = false;
        // Recover, as widget_click: a dialog's own page (the setup wizard) must take a click while the dialog is open.
        // run_in_page() refuses every page outside it and asks the mutate guard when there is no dialog.
        command->guard   = GuardClass::Recover;
        // An element's number comes from the order the page was read in, so a recorded ref means nothing in a replay.
        command->journal = false;
        catalog.add(*command);
    }

    NativeCommand wait = inspect_tool(
        "web_wait", L("Wait for a web page"),
        "Waits until one of the app's own web pages has changed or `timeout_s` passes. `for`: change (default: anything "
        "changed, or another page was loaded, since the `revision` given in `since`; without `since`, from now on), text "
        "/ no_text (a line of web_read contains `text`, or none does; masked text never matches) or loaded. Without `view` "
        "it also waits for a page to come on screen, for example after a tab was clicked. Reply: "
        "`satisfied`, `waited_ms`, `revision`. On timeout `satisfied` is false: read the page, or call again.",
        object_schema({{"view", prop("string", kViewHelp)},
                       {"for", enum_prop({"change", "text", "no_text", "loaded"}, "What to wait for; default change, or text when `text` is given")},
                       {"text", prop("string", "The text, for text and no_text")},
                       {"since", prop("string", "The `revision` of an earlier reply, for change")},
                       {"timeout_s", {{"type", "number"}, {"minimum", 0}, {"maximum", 50}, {"description", "Default 10."}}}}),
        [](const json& args, ToolContext& ctx) {
            require_test_mode();
            std::string       view  = arg_string(args, "view");
            std::string       since = arg_string(args, "since");
            const std::string text  = arg_string(args, "text");
            const std::string what  = arg_string(args, "for", text.empty() ? "change" : "text");
            const bool        texts = what == "text" || what == "no_text";
            if (texts && text.empty())
                fail("invalid_arguments", "Give `text` to wait for");
            const auto step    = std::chrono::milliseconds(250);
            const auto timeout = std::chrono::milliseconds(int(arg_double(args, "timeout_s", 10) * 1000));
            const auto start   = std::chrono::steady_clock::now();
            json       last    = json::object();
            std::optional<ToolFailure> missing;
            const auto attempt = [&]() -> std::optional<json> {
                if (std::chrono::steady_clock::now() - start > timeout + step)
                    return std::nullopt; // the scripts' own time counts too
                PageReply r;
                try {
                    r = run_in_page(ctx, view, {{"op", texts ? "read" : "state"}}, false);
                } catch (const ToolFailure& e) {
                    // Between two pages: go on. Anything else is an answer.
                    const std::string code = e.details.is_object() ? e.details.value("code", std::string()) : std::string();
                    if (code == "page_changed" || code == "page_busy" || code == "not_ready" || (code == "no_page" && view.empty())) {
                        missing = e; // the tab or the dialog may be about to show one
                        return std::nullopt;
                    }
                    throw;
                }
                view = "p" + std::to_string(r.view); // the same view to the end
                last = reply_head(r);
                bool holds = false;
                if (texts) {
                    std::size_t shown = 0, omitted = 0;
                    format_page_nodes(r.body.value("nodes", json::array()), r.view, r.document, text, 1, shown, omitted);
                    holds = (shown > 0) == (what == "text");
                } else if (what == "loaded")
                    holds = !r.body.value("loading", false);
                else if (since.empty())
                    since = r.revision();
                else
                    holds = r.revision() != since;
                return holds ? std::optional<json>(last) : std::nullopt;
            };
            const std::optional<json> met = poll_until(attempt, timeout, step, [&ctx](std::chrono::milliseconds pause) {
                if (ctx.cancelled())
                    fail("cancelled", "The call was stopped (the app is closing)");
                std::this_thread::sleep_for(pause);
            });
            if (!met && last.empty() && missing)
                throw *missing; // no page answered in all that time: say why
            json out         = met ? *met : last;
            out["satisfied"] = met.has_value();
            out["waited_ms"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
            return ToolResult::ok(std::move(out));
        });
    wait.group = group;
    catalog.add(wait);
}

}}} // namespace Slic3r::GUI::Mcp
