#ifndef slic3r_PrivateHubRules_hpp_
#define slic3r_PrivateHubRules_hpp_

// The private phone hub of an agent's test copy (common_func/PrivateHubGuard.hpp says when there is one): which of the
// hub's routes it answers, and the made-up printers it shows. Pure rules, so the unit tests run them as they are.

#include <nlohmann/json.hpp>

#include <algorithm>
#include <initializer_list>
#include <string>
#include <vector>

namespace Slic3r { namespace PrivateHubRules {

namespace detail {
inline bool in(const std::string& s, std::initializer_list<const char*> list)
{
    return std::any_of(list.begin(), list.end(), [&s](const char* one) { return s == one; });
}
inline bool starts(const std::string& s, const std::string& with) { return s.compare(0, with.size(), with) == 0; }
inline bool digits(const std::string& s)
{
    return !s.empty() && s.size() <= 10 && s.find_first_not_of("0123456789") == std::string::npos;
}
// "/<one>/<two>" cut in two; false when there is not exactly that.
inline bool two_parts(const std::string& s, std::string& one, std::string& two)
{
    const size_t slash = s.find('/', 1);
    if (s.empty() || s[0] != '/' || slash == std::string::npos || slash < 2)
        return false;
    one = s.substr(1, slash - 1);
    two = s.substr(slash + 1);
    return !two.empty() && two.find('/') == std::string::npos;
}
} // namespace detail

// The Work List's routes, `rest` being what follows ".../worklist": reading the list and changing what it stores. Named
// one by one so that a route a later version adds is refused until it is judged here. "start", "handoff", "tickets" and
// a job's "payload" (the open Work List pull requests) lead to a send and are left out.
inline bool worklist_route_allowed(const std::string& method, const std::string& rest)
{
    using namespace detail;
    if (method == "GET")
        return in(rest, {"", "/", "/history"});
    if (method != "POST")
        return false;
    if (in(rest, {"/jobs", "/pause", "/settings"}))
        return true;
    std::string id, verb;
    if (starts(rest, "/jobs/")) {
        const std::string tail = rest.substr(5);
        if (tail.size() > 1 && tail.find('/', 1) == std::string::npos)
            return true; // edit one job
        return two_parts(tail, id, verb) && in(verb, {"move", "remove", "outcome", "requeue", "printed"});
    }
    if (starts(rest, "/printers/"))
        return two_parts(rest.substr(9), id, verb) && in(verb, {"plate_clear", "rule", "resume"});
    return false;
}

// What of a slicer window's own API (/r/<token>/i/<pid>/api/...) goes through: reading the project, its plates, presets
// and settings, and changing them. No sending, no printer, no file, no window and no quitting.
inline bool window_route_allowed(const std::string& method, const std::string& api)
{
    using namespace detail;
    const bool get = method == "GET", post = method == "POST";
    if (get && in(api, {"/api", "/api/", "/api/info", "/api/plates", "/api/plates/loose", "/api/jobs", "/api/presets", "/api/events",
                        "/api/settings/process", "/api/settings/filament"}))
        return true;
    if (post && in(api, {"/api/plates/add", "/api/objects/transform", "/api/objects/printable", "/api/objects/delete", "/api/objects/duplicate",
                         "/api/undo", "/api/slice", "/api/presets/select", "/api/presets/filament_color", "/api/presets/filament_add",
                         "/api/presets/filament_remove", "/api/settings/process", "/api/settings/process/revert", "/api/settings/filament",
                         "/api/settings/filament/revert"}))
        return true;
    std::string index, what;
    if (starts(api, "/api/plates/") && two_parts(api.substr(11), index, what) && digits(index))
        return (post && in(what, {"arrange", "orient", "prime_tower", "delete", "rename", "bed_type"})) || (get && in(what, {"layout", "result"}));
    if (starts(api, "/api/jobs/")) {
        const std::string tail = api.substr(9);
        if (two_parts(tail, index, what))
            return post && digits(index) && what == "cancel";
        return get && digits(tail.substr(1));
    }
    return false;
}

// `path` of a request without its query. `control`: the hub's own loopback listener (/hub/...); otherwise the listener a
// phone would use, `path` then being what follows "/r/<token>". Everything not named is refused: cameras and their
// relays, pushes, pairing, the phone and remote switches, the printers' thumbnails, uploads, starting and ending
// windows, and /hub/quit.
inline bool route_allowed(bool control, const std::string& method, const std::string& path)
{
    using namespace detail;
    const bool get = method == "GET", post = method == "POST";
    if (path.size() > 1024 || path.find("..") != std::string::npos || path.find('\\') != std::string::npos)
        return false;
    if (control) {
        if (path == "/hub/worklist" || starts(path, "/hub/worklist/"))
            return worklist_route_allowed(method, path.substr(13));
        if (get)
            return in(path, {"/hub/info", "/hub/instances", "/hub/state", "/hub/events", "/hub/printers"});
        if (!post)
            return false;
        std::string id, verb;
        return path == "/hub/event" || (starts(path, "/hub/printers/") && two_parts(path.substr(13), id, verb) && verb == "forget");
    }
    if (path == "/worklist" || starts(path, "/worklist/"))
        return worklist_route_allowed(method, path.substr(9));
    if (starts(path, "/i/")) {
        const size_t slash = path.find('/', 3);
        return slash != std::string::npos && digits(path.substr(3, slash - 3)) && window_route_allowed(method, path.substr(slash));
    }
    return get && in(path, {"/state", "/events", "/summary", "/api", "/api/", "/api/instances", "/ping.gif"});
}

// A request path as the hub's listener sees it, without the token: "/r/<token>/state" -> "/state". "" when there is none.
inline std::string without_token(const std::string& path)
{
    if (!detail::starts(path, "/r/"))
        return {};
    const size_t slash = path.find('/', 3);
    return slash == std::string::npos ? std::string() : path.substr(slash);
}

// ---- made-up printers -----------------------------------------------------------------------------------------------

constexpr size_t MAX_PRINTERS = 16;

struct Printers
{
    bool                        ok = false;
    std::string                 why; // when not ok
    std::vector<nlohmann::json> list; // what row() takes, each with its made-up "id"
};

// `asked`: [{name, model, kind?, state?, online?, age_s?, job?, error?, host_type?, nozzles?}]. The ids are made here
// ("sm:TEST-1", "ph:TEST-2", "TEST0003"), so no row can carry a real printer's; an address, a code or any other member is refused.
inline Printers check_printers(const nlohmann::json& asked)
{
    using nlohmann::json;
    Printers out;
    auto     no = [&out](const std::string& why) {
        out.why = why;
        out.list.clear();
        return out;
    };
    if (!asked.is_array())
        return no("printers is a list");
    if (asked.size() > MAX_PRINTERS)
        return no("at most " + std::to_string(MAX_PRINTERS) + " printers");
    for (const json& one : asked) {
        const std::string number = std::to_string(out.list.size() + 1);
        const std::string where  = "printer " + number + ": ";
        if (!one.is_object())
            return no(where + "an object is needed");
        for (const auto& [key, value] : one.items()) {
            if (detail::in(key, {"name", "model", "kind", "state", "job", "error", "host_type"})) {
                if (!value.is_string() || value.get_ref<const std::string&>().size() > 120)
                    return no(where + key + " is a text of at most 120 characters");
                if (value.get_ref<const std::string&>().find("://") != std::string::npos)
                    return no(where + key + " holds an address");
            } else if (key == "online") {
                if (!value.is_boolean())
                    return no(where + "online is true or false");
            } else if (key == "age_s") {
                if (!value.is_number_integer() || value.get<long long>() < 0 || value.get<long long>() > 1000000)
                    return no(where + "age_s is a number of seconds");
            } else if (key == "nozzles") {
                if (!value.is_array() || value.size() > 32 || std::any_of(value.begin(), value.end(), [](const json& n) { return !n.is_number(); }))
                    return no(where + "nozzles is a list of diameters");
            } else
                return no(where + "unknown member " + key.substr(0, 40));
        }
        json p = one;
        if (p.value("name", std::string()).empty() || p.value("model", std::string()).empty())
            return no(where + "name and model are needed");
        const std::string kind = p.value("kind", std::string("snapmaker"));
        if (!detail::in(kind, {"snapmaker", "bambu", "printhost"}))
            return no(where + "kind is snapmaker, bambu or printhost");
        const std::string state = p.value("state", std::string("idle"));
        if (!detail::in(state, {"idle", "preparing", "printing", "paused", "finished", "failed", "cancelled", "unknown"}))
            return no(where + "state is idle, preparing, printing, paused, finished, failed, cancelled or unknown");
        p["kind"]  = kind;
        p["state"] = state;
        p["id"]    = kind == "bambu" ? "TEST" + std::string(4 - std::min<size_t>(number.size(), 4), '0') + number :
                                       (kind == "snapmaker" ? "sm:TEST-" : "ph:TEST-") + number;
        out.list.push_back(std::move(p));
    }
    out.ok = true;
    return out;
}

// One of check_printers' entries as the row a slicer window reports for a printer (GET /api/printers), `now` being
// unix seconds. It names no address, so nothing can be asked of it.
inline nlohmann::json row(const nlohmann::json& printer, long long now)
{
    const std::string state = printer.value("state", std::string("idle"));
    const long long   age   = printer.value("age_s", 0LL);
    nlohmann::json    r{{"id", printer.at("id")},
                     {"kind", printer.at("kind")},
                     {"name", printer.at("name")},
                     {"model", printer.at("model")},
                     {"online", printer.value("online", true)},
                     {"watched", true},
                     {"print_status", state},
                     {"status", state},
                     {"status_at", now - age},
                     {"printing", detail::in(state, {"preparing", "printing", "paused"})},
                     {"made_up", true}};
    // How old the printer's own report is, which is what makes a row stale (BambuCloudWatch::row_freshness).
    r["report_age_s"] = age;
    if (r["kind"] == "bambu") {
        r["status_source"] = "report";
        r["lan_mode"]      = true;
    }
    if (const std::string job = printer.value("job", std::string()); !job.empty())
        r["task"] = job;
    if (const std::string error = printer.value("error", std::string()); !error.empty())
        r["print_error"] = {{"code", "test"}, {"message", error}};
    if (printer.contains("host_type"))
        r["host_type"] = printer["host_type"];
    if (printer.contains("nozzles"))
        for (const nlohmann::json& d : printer["nozzles"])
            r["nozzles"].push_back({{"diameter", d}});
    return r;
}

// `answer` is a window's GET /api/printers: the made-up printers join its rows and its list of set-up printers.
inline void add_rows(nlohmann::json& answer, const std::vector<nlohmann::json>& printers, long long now)
{
    if (!answer.is_object() || !answer.contains("printers") || !answer["printers"].is_array())
        return;
    for (const nlohmann::json& p : printers) {
        answer["printers"].push_back(row(p, now));
        if (answer.contains("configured") && answer["configured"].is_array())
            answer["configured"].push_back(p.at("id"));
    }
}

}} // namespace Slic3r::PrivateHubRules

#endif // slic3r_PrivateHubRules_hpp_
