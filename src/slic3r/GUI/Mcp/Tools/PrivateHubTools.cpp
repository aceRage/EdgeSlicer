// Edge: the private phone hub of a test copy (RemoteHub::PrivateHub): private_hub_state, private_hub_printers,
// private_hub_request. Only in a copy started with edge_mcp.py start --private-hub; checked here and again where the hub
// starts, listens and answers.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/RemoteHub.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

constexpr size_t MAX_ANSWER = 256 * 1024;

void need_private_hub()
{
    if (!AgentTestMode::enabled())
        fail("not_test_mode", "A private hub works only in agent test mode");
    const json state = RemoteHub::PrivateHub::state();
    if (!state.value("running", false))
        fail("no_private_hub", state.value("why", std::string("This copy has no private hub")));
}

ToolResult hub_state(const json&, ToolContext&) { return ToolResult::ok(RemoteHub::PrivateHub::state()); }

ToolResult hub_printers(const json& args, ToolContext&)
{
    need_private_hub();
    if (const std::string why = RemoteHub::PrivateHub::set_printers(args.at("printers")); !why.empty())
        fail("invalid_argument", why);
    return ToolResult::ok(RemoteHub::PrivateHub::state());
}

// Not on the UI thread: the hub may ask this copy's own window for the answer.
ToolResult hub_request(const json& args, ToolContext&)
{
    need_private_hub();
    const bool        control = arg_string(args, "side") == "control";
    const std::string method  = arg_string(args, "method", "GET");
    std::pair<int, std::string> answer = RemoteHub::PrivateHub::request(control, method, arg_string(args, "path"),
                                                                        args.contains("body") ? args["body"].dump() : std::string());
    if (answer.first == 0)
        fail("no_answer", answer.second);
    json out{{"status", answer.first}};
    if (answer.second.size() > MAX_ANSWER) {
        out["too_long"] = answer.second.size();
    } else {
        json parsed = json::parse(answer.second, nullptr, false);
        if (!parsed.is_discarded())
            out["body"] = std::move(parsed);
        else
            out["text"] = json(answer.second).dump(-1, ' ', false, json::error_handler_t::replace);
    }
    return ToolResult::ok(std::move(out));
}

} // namespace

void register_private_hub_tools(CommandCatalog& catalog)
{
    catalog.add(inspect_tool(
        "private_hub_state", L("Read the private phone hub"),
        "Whether this copy has a phone hub of its own, and if not why. Normally a test copy has none and only shows the hub "
        "of the main install, so the Work List is read-only. `edge_mcp.py start --private-hub`, on a data folder that does "
        "not exist yet, gives it one: inside this process, on 127.0.0.1 and ports the system picks, its files in "
        "the scratch data folder, ended with the copy. Then the Work List tab (view_set {user_mode:\"develop\"}) and its add, "
        "move, remove, pause and plate buttons work as in the main install. It has no phone link, cameras, notifications or "
        "remote access and never sends a job: starting one stays refused.",
        object_schema({}), hub_state));
    catalog.add(change_tool(
        "private_hub_printers", L("Give the private phone hub made-up printers"), "The GUI",
        "The made-up printers the private hub shows beside this copy's own, all of them: each call replaces the last, [] "
        "takes them away. They are lanes of the Work List tab and targets for its jobs; a job needs a printer of the model it "
        "was sliced for. Each is {name, model (as in the printer preset, \"Snapmaker U1\"), kind: snapmaker (default), bambu "
        "or printhost, state: idle (default), preparing, printing, paused, finished, failed, cancelled or unknown, online, "
        "age_s (seconds since it last reported; an old report makes it stale), job, error, host_type (printhost: moonraker), nozzles "
        "[0.4]}. Replies as private_hub_state, with their ids (sm:TEST-1, TEST0002, ph:TEST-3, by place in the list). "
        "They have no address: nothing can be sent to them.",
        object_schema({{"printers", {{"type", "array"}, {"items", {{"type", "object"}}}, {"description", "Every made-up printer"}}}}, {"printers"}),
        hub_printers));
    catalog.add(change_tool(
        "private_hub_request", L("Send the private phone hub a request"), "The GUI",
        "One request to the private hub, over its own listener. side \"phone\": as the phone app sends it, `path` being what "
        "follows the phone link: /summary, /state, /events, /api/instances, and /i/<pid>/api/... for this copy's window (pid "
        "from private_hub_state; for example POST /i/<pid>/api/plates/add, whose new plate then shows in plate_list). side "
        "\"control\": as the app's own pages send it: /hub/worklist, POST /hub/worklist/jobs, /hub/worklist/jobs/<id>/move, "
        "/hub/worklist/pause, /hub/worklist/printers/<id>/plate_clear, /hub/printers, /hub/events. A Work List change "
        "names the list's `rev`. The link's token is added for you and never shown. Replies {status, body}. Cameras, pairing, "
        "notifications, sending, uploads and quitting are refused (not_in_private_hub).",
        object_schema({{"side", enum_prop({"phone", "control"}, "Which of the hub's two listeners")},
                       {"method", enum_prop({"GET", "POST"}, "GET by default")},
                       {"path", prop("string", "The path, with its query")},
                       {"body", prop("object", "The JSON body of a POST")}},
                      {"side", "path"}),
        hub_request));
}

}}} // namespace Slic3r::GUI::Mcp
