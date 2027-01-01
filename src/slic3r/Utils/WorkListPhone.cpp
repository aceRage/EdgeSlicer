#include "WorkListPhone.hpp"

#include <set>

namespace Slic3r {
namespace WorkList {
namespace Phone {

using json = nlohmann::json;

static Reply refuse(int status, const std::string& code, const std::string& text)
{
    return Reply{ status, json{ { "error", text }, { "code", code } } };
}

const std::vector<std::string>& actions()
{
    static const std::vector<std::string> a = { "list", "history", "hold", "move", "remove", "requeue", "plate_clear", "pause", "start" };
    return a;
}

const std::vector<std::string>& pc_only()
{
    static const std::vector<std::string> p = { "auto_start", "resume_lane", "settings", "add", "hand_off", "export", "printed", "settle_unknown" };
    return p;
}

static const char* const PC_ONLY_TEXT = "This can only be done in EdgeSlicer on the PC.";

Gate route(const std::string& method, const std::string& rest)
{
    Gate g;
    g.route = parse_route(method, rest);
    switch (g.route.kind) {
    case Route::Kind::List:
    case Route::Kind::History:
    case Route::Kind::Edit:
    case Route::Kind::Move:
    case Route::Kind::Remove:
    case Route::Kind::Pause:
    case Route::Kind::PlateClear:
    case Route::Kind::Start:
    case Route::Kind::Requeue:
        g.status = 200;
        g.code.clear();
        g.text.clear();
        return g;
    // D13: the switch that lets a printer start by itself, the lane pause after a failure and the
    // schedule are set at the PC only (PR 7); so are adding a file (a local path), Hand off and
    // "It printed".
    case Route::Kind::Rule:
        g.status = 403; g.code = "pc_only";
        g.text   = "Automatic start can only be switched on or off in EdgeSlicer on the PC.";
        break;
    case Route::Kind::Resume:
        g.status = 403; g.code = "pc_only";
        g.text   = "A paused lane can only be resumed in EdgeSlicer on the PC, after checking the printer.";
        break;
    case Route::Kind::Settings:
        g.status = 403; g.code = "pc_only";
        g.text   = "Quiet hours can only be changed in EdgeSlicer on the PC.";
        break;
    case Route::Kind::Add:
    case Route::Kind::HandOff:
    case Route::Kind::Printed:
        g.status = 403; g.code = "pc_only"; g.text = PC_ONLY_TEXT;
        break;
    // The executor's routes (the ticket, its outcome, the file's path) do not exist on this plane.
    case Route::Kind::Redeem:
    case Route::Kind::Outcome:
    case Route::Kind::Payload:
    case Route::Kind::None:
    default: break;
    }
    g.route = Route();
    return g;
}

static void copy_key(const json& in, json& out, const char* key)
{
    if (in.contains(key)) out[key] = in[key];
}

Reply body(Route::Kind kind, const json& in, json& out)
{
    out = json::object();
    if (!in.is_object()) return refuse(400, "bad_request", "The request must be a JSON object.");
    switch (kind) {
    case Route::Kind::Edit: {
        // D13: Hold / Release only. The start rule (manual / automatic), the target, not-before and
        // the note are changed at the PC.
        for (auto it = in.begin(); it != in.end(); ++it)
            if (it.key() != "rev" && it.key() != "hold")
                return refuse(403, "pc_only", "Only Hold / Release can be changed from the phone; change \"" + it.key() + "\" in EdgeSlicer on the PC.");
        if (!in.contains("hold")) return refuse(400, "bad_request", "hold must be true or false.");
        copy_key(in, out, "rev");
        copy_key(in, out, "hold");
        break;
    }
    case Route::Kind::Move:
        copy_key(in, out, "rev");
        copy_key(in, out, "before");
        break;
    case Route::Kind::Remove:
    case Route::Kind::Requeue:
        copy_key(in, out, "rev");
        break;
    case Route::Kind::Pause:
        copy_key(in, out, "paused");
        break;
    case Route::Kind::PlateClear:
        break; // the printer is in the path; who said it is the phone
    case Route::Kind::Start:
        // The confirm sheet's ticks and the mapping the person picked. Never a dry run, never a
        // window of the phone's choosing, never forced, no accepted warning (accept_warnings: the phone
        // shows none, so a send that meets one comes back with the reason): those keys are not copied.
        for (const char* k : { "rev", "printer", "confirm", "plate_clear", "mapping", "ams_mapping" }) copy_key(in, out, k);
        out["by"] = "phone";
        break;
    default: return refuse(404, "not_found", "No such Work List route.");
    }
    return Reply{ 200, json{ { "ok", true } } };
}

Reply job_gate(Route::Kind kind, const Job* job)
{
    if (job != nullptr && job->state == State::Unknown && (kind == Route::Kind::Remove || kind == Route::Kind::Requeue))
        return refuse(403, "pc_only",
                      "Nobody knows whether this job printed. Settle it in EdgeSlicer on the PC (It printed / Queue again), after checking the printer.");
    return Reply{ 200, json{ { "ok", true } } };
}

static std::string sval(const json& o, const char* key)
{
    return o.is_object() && o.contains(key) && o[key].is_string() ? o[key].get<std::string>() : std::string();
}

json list(const json& store_list, const json& rows, Time now)
{
    json o = store_list.is_object() ? store_list : json::object();
    // A dry run is the PC's test tool (PR 5); the phone never makes one.
    if (o.contains("jobs") && o["jobs"].is_array())
        for (json& j : o["jobs"]) {
            if (!j.is_object()) continue;
            j.erase("dry_run");
            // A Start that came back to waiting (a warning only the PC can accept): the app shows a waiting
            // job's auto_wait.text, not its attempt's error, so the reason goes there.
            const std::string why = j.contains("attempt") ? sval(j["attempt"], "error") : std::string();
            if (!why.empty() && is_waiting(state_from_name(sval(j, "state"))) && !j.contains("auto_wait"))
                j["auto_wait"] = { { "reason", "returned" }, { "printer_name", "" }, { "text", why } };
        }
    const json rules  = o.contains("rules") && o["rules"].is_object() ? o["rules"] : json::object();
    const json tokens = o.contains("plate_tokens") && o["plate_tokens"].is_object() ? o["plate_tokens"] : json::object();

    json printers = json::array();
    std::set<std::string> seen;
    if (rows.is_array())
        for (const json& row : rows) {
            if (!row.is_object()) continue;
            const Printer p = printer_from_row(row, now);
            if (p.id.empty() || !valid_target_id(p.id) || !capability(p).can_target || !seen.insert(p.id).second) continue;
            std::string name = sval(row, "alias");
            if (name.empty()) name = sval(row, "name");
            if (name.empty()) name = p.id;
            const bool stale = row.contains("stale") && !(row["stale"].is_boolean() && !row["stale"].get<bool>());
            json e;
            e["id"]            = p.id;
            e["name"]          = name;
            e["model"]         = p.model;
            e["kind"]          = p.kind;
            e["online"]        = p.online;
            e["watched"]       = p.watched;
            e["state"]         = p.state;
            // "Plate is clear" is offered only while the printer is idle / finished and its status
            // is fresh (design 4.5); the hub checks again when the person taps it.
            e["plate_offered"] = !stale && can_confirm_plate(p);
            e["can_start"]     = capability(p).can_send;
            const json r       = rules.contains(p.id) && rules[p.id].is_object() ? rules[p.id] : json::object();
            // Read-only here (D13): set at the PC.
            e["auto_start"]        = r.value("auto_start", false);
            e["lane_paused"]       = r.value("lane_paused", false);
            e["lane_pause_reason"] = r.value("lane_pause_reason", std::string());
            if (tokens.contains(p.id) && tokens[p.id].is_object()) {
                const json& t = tokens[p.id];
                e["plate_token"] = { { "active", t.value("active", false) }, { "age_s", t.value("age_s", 0LL) }, { "by", t.value("by", std::string()) } };
            } else {
                e["plate_token"] = nullptr;
            }
            printers.push_back(e);
        }
    o["printers"] = printers;
    o["phone"]    = { { "api", API_VERSION }, { "actions", actions() }, { "pc_only", pc_only() } };
    return o;
}

} // namespace Phone
} // namespace WorkList
} // namespace Slic3r
