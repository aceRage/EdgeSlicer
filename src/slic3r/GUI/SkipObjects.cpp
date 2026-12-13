#include "SkipObjects.hpp"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <utility>

namespace Slic3r { namespace GUI { namespace SkipObjects {

using nlohmann::json;

// File-local, in a named namespace: the GUI library is a unity build (see PrinterTimelapse.cpp).
namespace detail {

constexpr size_t MAX_IDS     = 500;
constexpr size_t MAX_ID_LEN  = 255;
constexpr size_t MAX_CSV_LEN = 64 * 1024;

char ascii_upper(char c) { return (c >= 'a' && c <= 'z') ? char(c - 'a' + 'A') : c; }
char ascii_lower(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }

std::string upper(const std::string& s)
{
    std::string out = s;
    for (char& c : out) c = ascii_upper(c);
    return out;
}

bool same_id(const std::string& a, const std::string& b) { return a.size() == b.size() && upper(a) == upper(b); }

bool all_digits(const std::string& s, size_t from, size_t to)
{
    if (from >= to) return false;
    for (size_t i = from; i < to; ++i)
        if (s[i] < '0' || s[i] > '9') return false;
    return true;
}

// The number at the end of an id, at most 18 digits so it fits.
bool number_of(const std::string& s, size_t from, size_t to, long long& out)
{
    if (!all_digits(s, from, to) || to - from > 18) return false;
    out = std::strtoll(s.substr(from, to - from).c_str(), nullptr, 10);
    return true;
}

bool num(const json& j, double& out)
{
    if (!j.is_number()) return false;
    out = j.get<double>();
    return true;
}

bool point_of(const json& j, Point& out)
{
    if (!j.is_array() || j.size() < 2) return false;
    return num(j[0], out.x) && num(j[1], out.y);
}

json point_json(const Point& p) { return json::array({ p.x, p.y }); }

} // namespace detail

using namespace detail;

std::string moonraker_query() { return "exclude_object&toolhead=axis_minimum,axis_maximum"; }

// ---- the printer's answer ------------------------------------------------------------------------

bool State::is_excluded(const std::string& id) const
{
    for (const std::string& e : excluded)
        if (same_id(e, id)) return true;
    return false;
}

int State::skipped_count() const
{
    int n = 0;
    for (const Object& o : objects)
        if (is_excluded(o.id)) ++n;
    return n;
}

State parse_status(const json& status)
{
    State s;
    if (!status.is_object() || !status.contains("exclude_object")) return s;
    const json& eo = status["exclude_object"];
    // A printer without the module: the object is left out, null, or {} (Klipper's answer for an
    // object it does not have). With it, "objects" is always there, empty before a labelled print.
    if (!eo.is_object() || !eo.contains("objects") || !eo["objects"].is_array()) return s;
    s.supported = true;
    for (const json& o : eo["objects"]) {
        if (!o.is_object() || !o.contains("name") || !o["name"].is_string()) continue;
        Object obj;
        obj.id = o["name"].get<std::string>();
        if (obj.id.empty()) continue;
        if (o.contains("center")) obj.has_center = point_of(o["center"], obj.center);
        if (o.contains("polygon") && o["polygon"].is_array())
            for (const json& p : o["polygon"]) {
                Point pt;
                if (point_of(p, pt)) obj.polygon.push_back(pt);
            }
        s.objects.push_back(std::move(obj));
    }
    if (eo.contains("excluded_objects") && eo["excluded_objects"].is_array())
        for (const json& e : eo["excluded_objects"])
            if (e.is_string()) s.excluded.push_back(e.get<std::string>());
    if (eo.contains("current_object") && eo["current_object"].is_string()) s.current = eo["current_object"].get<std::string>();
    return s;
}

Bed parse_bed(const json& status)
{
    Bed b;
    if (!status.is_object() || !status.contains("toolhead") || !status["toolhead"].is_object()) return b;
    const json& th = status["toolhead"];
    if (!th.contains("axis_minimum") || !th.contains("axis_maximum")) return b;
    Point lo, hi;
    if (!point_of(th["axis_minimum"], lo) || !point_of(th["axis_maximum"], hi)) return b;
    if (!(hi.x > lo.x) || !(hi.y > lo.y)) return b;
    b.known = true;
    b.min   = lo;
    b.max   = hi;
    return b;
}

Bed bed_from_shape(const std::vector<Point>& shape)
{
    Bed b;
    if (shape.size() < 3) return b;
    Point lo = shape.front(), hi = shape.front();
    for (const Point& p : shape) {
        lo.x = std::min(lo.x, p.x);
        lo.y = std::min(lo.y, p.y);
        hi.x = std::max(hi.x, p.x);
        hi.y = std::max(hi.y, p.y);
    }
    if (!(hi.x > lo.x) || !(hi.y > lo.y)) return b;
    b.known = true;
    b.min   = lo;
    b.max   = hi;
    return b;
}

json bed_json(const Bed& bed)
{
    if (!bed.known) return nullptr;
    return json{ { "min", point_json(bed.min) }, { "max", point_json(bed.max) } };
}

bool is_printing_state(const std::string& state) { return state == "printing" || state == "paused"; }

// ---- display names ---------------------------------------------------------------------------------

bool parse_label(const std::string& id, std::string& base, long long& object_id, long long& copy)
{
    // From the end: <digits> "_COPY_" <digits> "_ID_" - the last such suffix, which is where
    // get_instance_name puts it.
    const std::string u = upper(id);
    size_t            e = u.size();
    size_t            d = e;
    while (d > 0 && u[d - 1] >= '0' && u[d - 1] <= '9') --d;
    if (d == e || d < 6 || u.compare(d - 6, 6, "_COPY_") != 0) return false;
    if (!number_of(u, d, e, copy)) return false;
    e = d - 6;
    d = e;
    while (d > 0 && u[d - 1] >= '0' && u[d - 1] <= '9') --d;
    if (d == e || d < 4 || u.compare(d - 4, 4, "_ID_") != 0) return false;
    if (!number_of(u, d, e, object_id)) return false;
    base = id.substr(0, d - 4);
    return !base.empty();
}

std::string title_words(const std::string& base)
{
    std::string out, word;
    auto flush = [&]() {
        if (word.empty()) return;
        if (!out.empty()) out += ' ';
        out += ascii_upper(word[0]);
        for (size_t i = 1; i < word.size(); ++i) out += ascii_lower(word[i]);
        word.clear();
    };
    for (char c : base) {
        if (c == '_') flush();
        else word += c;
    }
    flush();
    return out;
}

std::vector<std::string> display_names(const std::vector<std::string>& ids)
{
    struct Parsed
    {
        bool        ok { false };
        std::string name;
        long long   object_id { 0 }, copy { 0 };
    };
    std::vector<Parsed> parsed(ids.size());
    // The copies of one object: same base (as the printer spells it, case-insensitively) and same
    // object id, ranked by copy number, then by the printer's order.
    std::map<std::pair<std::string, long long>, std::vector<size_t>> groups;
    for (size_t i = 0; i < ids.size(); ++i) {
        std::string base;
        Parsed&     p = parsed[i];
        if (parse_label(ids[i], base, p.object_id, p.copy)) {
            p.name = title_words(base);
            p.ok   = !p.name.empty();
        }
        if (p.ok) groups[{ upper(base), p.object_id }].push_back(i);
    }
    std::vector<std::string> out(ids.size());
    for (size_t i = 0; i < ids.size(); ++i) out[i] = parsed[i].ok ? parsed[i].name : ids[i];
    for (auto& kv : groups) {
        std::vector<size_t>& members = kv.second;
        std::stable_sort(members.begin(), members.end(), [&](size_t a, size_t b) { return parsed[a].copy < parsed[b].copy; });
        for (size_t k = 1; k < members.size(); ++k) out[members[k]] += " (" + std::to_string(k + 1) + ")";
    }
    return out;
}

// ---- answers ----------------------------------------------------------------------------------------

Refusal refuse(int status, const std::string& code, const std::string& message)
{
    Refusal r;
    r.status  = status;
    r.code    = code;
    r.message = message;
    return r;
}

json error_json(const Refusal& r) { return json{ { "error", r.code }, { "code", r.status }, { "message", r.message } }; }

json available_json(int total, int skipped) { return json{ { "available", true }, { "total", total }, { "skipped", skipped } }; }

json unavailable_json(const std::string& reason, const std::string& message)
{
    return json{ { "available", false }, { "reason", reason }, { "message", message } };
}

json row_json(const std::string& state, const State& s)
{
    // Not printing first: a reading whose status query timed out has no state and no module, and
    // the button is only shown while printing anyway.
    if (!is_printing_state(state)) return unavailable_json("not_printing", Msg::NOT_PRINTING);
    if (!s.supported) return unavailable_json("unsupported", Msg::NO_MODULE);
    if (s.objects.empty()) return unavailable_json("labels_off", Msg::LABELS_OFF);
    return available_json((int) s.objects.size(), s.skipped_count());
}

bool read_only_target(const std::string& printer_id) { return printer_id.compare(0, 3, "ph:") == 0; }

Refusal target_refusal(const std::string& printer_id)
{
    if (read_only_target(printer_id)) return refuse(501, "unsupported", Msg::READ_ONLY);
    return Refusal();
}

json host_row_json(const std::string& printer_id, const std::string& state, const State& s)
{
    if (read_only_target(printer_id)) return unavailable_json("unsupported", Msg::READ_ONLY);
    return row_json(state, s);
}

// ---- GET /api/printers/{id}/objects -----------------------------------------------------------------

Refusal objects_refusal(const std::string& state, const State& s)
{
    if (!s.supported) return refuse(501, "unsupported", Msg::NO_MODULE);
    if (is_printing_state(state) && s.objects.empty()) return refuse(409, "labels_off", Msg::LABELS_OFF);
    return Refusal();
}

json objects_json(const json& printer, const std::string& state, const State& s, const Bed& bed)
{
    const bool printing = is_printing_state(state);
    json       j;
    j["printer"]  = printer;
    j["source"]   = "moonraker";
    j["printing"] = printing;
    j["bed"]      = bed_json(bed);
    j["can_skip"] = printing;
    if (!printing) {
        j["reason"]  = "not_printing";
        j["message"] = Msg::NOT_PRINTING;
    }
    std::vector<std::string> ids;
    ids.reserve(s.objects.size());
    for (const Object& o : s.objects) ids.push_back(o.id);
    const std::vector<std::string> names = display_names(ids);
    j["objects"] = json::array();
    for (size_t i = 0; i < s.objects.size(); ++i) {
        const Object& o = s.objects[i];
        json          poly = json::array();
        for (const Point& p : o.polygon) poly.push_back(point_json(p));
        j["objects"].push_back(json{ { "id", o.id },
                                     { "name", names[i] },
                                     { "center", o.has_center ? point_json(o.center) : json(nullptr) },
                                     { "polygon", poly },
                                     { "skipped", s.is_excluded(o.id) },
                                     { "current", !s.current.empty() && same_id(s.current, o.id) } });
    }
    return j;
}

bool match_route(const std::string& path, std::string& printer)
{
    static const std::string head = "/printers/", tail = "/objects";
    if (path.size() <= head.size() + tail.size()) return false;
    if (path.compare(0, head.size(), head) != 0) return false;
    if (path.compare(path.size() - tail.size(), tail.size(), tail) != 0) return false;
    const std::string id = path.substr(head.size(), path.size() - head.size() - tail.size());
    if (id.empty() || id.find('/') != std::string::npos) return false;
    printer = id;
    return true;
}

// ---- POST .../control action=skip_objects ----------------------------------------------------------

bool valid_id(const std::string& id)
{
    if (id.empty() || id.size() > MAX_ID_LEN) return false;
    for (char ch : id) {
        const unsigned char c = (unsigned char) ch;
        if (c <= 0x20 || c == 0x7f || c == ';' || c == '#') return false;
    }
    return true;
}

std::vector<std::string> split_ids(const std::string& csv)
{
    std::vector<std::string> out;
    if (csv.empty()) return out;
    size_t start = 0;
    for (;;) {
        const size_t comma = csv.find(',', start);
        std::string  piece = csv.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t a     = piece.find_first_not_of(" \t");
        const size_t b     = piece.find_last_not_of(" \t");
        out.push_back(a == std::string::npos ? std::string() : piece.substr(a, b - a + 1));
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

Refusal check_form(const std::string& ids_csv, bool confirm, std::vector<std::string>& ids)
{
    ids.clear();
    if (ids_csv.size() > MAX_CSV_LEN) return refuse(400, "bad_ids", "Too many objects in one request.");
    const std::vector<std::string> pieces = split_ids(ids_csv);
    if (pieces.empty() || (pieces.size() == 1 && pieces[0].empty())) return refuse(400, "bad_ids", Msg::NO_IDS);
    for (const std::string& id : pieces) {
        if (!valid_id(id)) return refuse(400, "bad_ids", Msg::BAD_ID);
        bool dup = false;
        for (const std::string& seen : ids)
            if (same_id(seen, id)) { dup = true; break; }
        if (!dup) ids.push_back(id);
    }
    if (ids.size() > MAX_IDS) return refuse(400, "bad_ids", "Too many objects in one request.");
    if (!confirm) return refuse(400, "confirm", Msg::CONFIRM);
    return Refusal();
}

Refusal check_against(const std::vector<std::string>& ids, const std::string& state, const State& s, std::vector<std::string>& out)
{
    out.clear(); // filled only when every check passes
    if (!s.supported) return refuse(501, "unsupported", Msg::NO_MODULE);
    if (!is_printing_state(state)) return refuse(409, "not_printing", Msg::NOT_PRINTING);
    if (s.objects.empty()) return refuse(409, "labels_off", Msg::LABELS_OFF);
    std::vector<std::string> named;
    std::set<size_t>         picked; // indices into s.objects
    for (const std::string& id : ids) {
        size_t found = s.objects.size();
        for (size_t i = 0; i < s.objects.size(); ++i)
            if (same_id(s.objects[i].id, id)) { found = i; break; }
        if (found == s.objects.size()) return refuse(409, "unknown_object", "Object " + id + " isn't in this print.");
        if (s.is_excluded(s.objects[found].id)) return refuse(409, "already_skipped", "Object " + s.objects[found].id + " is already skipped.");
        if (picked.insert(found).second) named.push_back(s.objects[found].id);
    }
    // Every object not yet skipped would go: that is Stop, not a skip.
    bool left = false;
    for (size_t i = 0; i < s.objects.size(); ++i)
        if (!s.is_excluded(s.objects[i].id) && picked.count(i) == 0) { left = true; break; }
    if (!left) return refuse(400, "would_skip_all", Msg::WOULD_SKIP_ALL);
    out = std::move(named);
    return Refusal();
}

std::string script(const std::vector<std::string>& ids)
{
    std::string s;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i) s += '\n';
        s += "EXCLUDE_OBJECT NAME=" + ids[i];
    }
    return s;
}

}}} // namespace Slic3r::GUI::SkipObjects
