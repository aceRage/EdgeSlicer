#include "SkipObjects.hpp"

#include "libslic3r/Geometry/ConvexHull.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/miniz_extension.hpp"
#include "libslic3r/Utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>
#include <boost/nowide/fstream.hpp>

#include <expat.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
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

std::string control_form(const std::vector<std::string>& ids, bool dry_run)
{
    static const char* hex = "0123456789ABCDEF";
    std::string        csv;
    for (size_t i = 0; i < ids.size(); ++i) {
        if (i) csv += ',';
        for (char ch : ids[i]) {
            const unsigned char c = (unsigned char) ch;
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || c == '~') {
                csv += ch;
            } else {
                csv += '%';
                csv += hex[c >> 4];
                csv += hex[c & 15];
            }
        }
    }
    return "action=skip_objects&ids=" + csv + "&confirm=1" + (dry_run ? "&dry_run=1" : "");
}

// ---- the shared calls --------------------------------------------------------------------------------

Answer objects_call(const json& printer, const ReadFn& read)
{
    Answer  a;
    Reading reading;
    Refusal r = read ? read(reading) : refuse(502, "printer_error", "the printer could not be read");
    if (!r.refused()) r = objects_refusal(reading.state, reading.skip);
    if (r.refused()) {
        a.status = r.status;
        a.body   = error_json(r);
        return a;
    }
    a.body = objects_json(printer, reading.state, reading.skip, reading.bed);
    return a;
}

Refusal skip_call(const std::vector<std::string>& ids, const ReadFn& read, Reading& reading, std::vector<std::string>& named)
{
    named.clear();
    reading = Reading();
    const Refusal r = read ? read(reading) : refuse(502, "printer_error", "the printer could not be read");
    if (r.refused()) return r;
    return check_against(ids, reading.state, reading.skip, named);
}

json row_of_refusal(const Refusal& r)
{
    static const char* known[] = { "not_printing", "labels_off", "unsupported", "not_from_edgeslicer", "offline" };
    for (const char* code : known)
        if (r.code == code) return unavailable_json(r.code, r.message.empty() ? std::string(Msg::OFFLINE) : r.message);
    return unavailable_json("offline", Msg::OFFLINE);
}

json row_call(const std::string& printer_id, const Refusal& target, const ReadFn& read)
{
    if (target.refused()) return row_of_refusal(target);
    if (read_only_target(printer_id)) return unavailable_json("unsupported", Msg::READ_ONLY);
    Reading       reading;
    const Refusal r = read ? read(reading) : refuse(502, "printer_error", "the printer could not be read");
    // A printer the status read could not reach is offline for the row, whatever the read said
    // (describe_hosts answers the same for one its poll could not read).
    if (r.refused()) return unavailable_json("offline", Msg::OFFLINE);
    return host_row_json(printer_id, reading.state, reading.skip);
}

// ==== P1: Bambu printers ============================================================================

namespace Bambu {

namespace bdetail {

std::string lower(const std::string& s)
{
    std::string out = s;
    for (char& c : out) c = ascii_lower(c);
    return out;
}

bool ends_with_ci(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() && lower(s.substr(s.size() - tail.size())) == lower(tail);
}

// The last path component.
std::string base_name(const std::string& s)
{
    const size_t slash = s.find_last_of("/\\");
    return slash == std::string::npos ? s : s.substr(slash + 1);
}

// A name as the printer and the archive may spell it: the file name without the folder and the
// extension, lower case, without the characters a reprint drops from a print name, trimmed.
std::string name_key(const std::string& raw)
{
    std::string n = base_name(raw);
    for (const char* ext : { ".gcode.3mf", ".3mf", ".gcode" })
        if (ends_with_ci(n, ext)) { n.resize(n.size() - std::strlen(ext)); break; }
    std::string out;
    for (char c : n)
        if (!std::strchr("<>[]:/\\|?*\"", c)) out += ascii_lower(c);
    const size_t a = out.find_first_not_of(" \t");
    if (a == std::string::npos) return std::string();
    const size_t b = out.find_last_not_of(" \t");
    return out.substr(a, b - a + 1);
}

int int_of(const json& j, int fallback)
{
    if (j.is_number_integer()) return j.get<int>();
    if (j.is_number()) return (int) j.get<double>();
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (all_digits(s, 0, s.size()) && s.size() <= 9) return std::atoi(s.c_str());
    }
    return fallback;
}

// ---- slice_info.config ----

struct SliceParse
{
    std::vector<SlicePlate> plates;
    SlicePlate              cur;
    bool                    in_plate { false };
};

const char* attr(const XML_Char** atts, const char* key)
{
    for (int i = 0; atts && atts[i]; i += 2)
        if (std::strcmp(atts[i], key) == 0) return atts[i + 1];
    return nullptr;
}

void XMLCALL slice_start(void* user, const XML_Char* name, const XML_Char** atts)
{
    SliceParse* p = static_cast<SliceParse*>(user);
    if (std::strcmp(name, "plate") == 0) {
        p->cur      = SlicePlate();
        p->in_plate = true;
    } else if (p->in_plate && std::strcmp(name, "metadata") == 0) {
        const char* k = attr(atts, "key");
        const char* v = attr(atts, "value");
        if (!k || !v) return;
        if (std::strcmp(k, "index") == 0) {
            const std::string s(v);
            if (all_digits(s, 0, s.size()) && s.size() <= 6) p->cur.index = std::atoi(v);
        } else if (std::strcmp(k, "label_object_enabled") == 0) {
            p->cur.label_objects = std::strcmp(v, "true") == 0;
        }
    } else if (p->in_plate && std::strcmp(name, "object") == 0) {
        const char* id = attr(atts, "identify_id");
        if (!id) return;
        const std::string ids(id);
        if (!all_digits(ids, 0, ids.size()) || ids.size() > 9) return;
        SliceObject o;
        o.identify_id = std::atoi(id);
        if (const char* n = attr(atts, "name")) o.name = n;
        if (const char* sk = attr(atts, "skipped")) o.skipped = std::strcmp(sk, "true") == 0;
        p->cur.objects.push_back(std::move(o));
    }
}

void XMLCALL slice_end(void* user, const XML_Char* name)
{
    SliceParse* p = static_cast<SliceParse*>(user);
    if (p->in_plate && std::strcmp(name, "plate") == 0) {
        p->plates.push_back(std::move(p->cur));
        p->cur      = SlicePlate();
        p->in_plate = false;
    }
}

// ---- the archive ----

bool read_entry(mz_zip_archive& zip, const char* name, std::string& out, size_t limit)
{
    const int idx = mz_zip_reader_locate_file(&zip, name, nullptr, 0);
    if (idx < 0) return false;
    mz_zip_archive_file_stat st;
    if (!mz_zip_reader_file_stat(&zip, (mz_uint) idx, &st) || st.m_uncomp_size > limit) return false;
    size_t size = 0;
    void*  data = mz_zip_reader_extract_to_heap(&zip, (mz_uint) idx, &size, 0);
    if (!data) return false;
    out.assign(static_cast<const char*>(data), size);
    mz_free(data);
    return true;
}

size_t feed_footprints(void* opaque, mz_uint64 /*ofs*/, const void* buf, size_t n)
{
    static_cast<Footprints*>(opaque)->feed(static_cast<const char*>(buf), n);
    return n;
}

double round2(double v) { return std::round(v * 100.0) / 100.0; }

} // namespace bdetail

using namespace bdetail;

// ---- the push ----

bool partskip_flag(const std::string& fun)
{
    if (fun.empty() || fun.size() > 16) return false; // the bit is within the 64 a "fun" string carries
    unsigned long long v = 0;
    for (char c : fun) {
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        v = (v << 4) | (unsigned long long) d;
    }
    return ((v >> FUN_BIT_PARTSKIP) & 1ULL) != 0;
}

bool parse_s_obj(const json& print, std::vector<int>& out)
{
    if (!print.is_object() || !print.contains("s_obj") || !print["s_obj"].is_array()) return false;
    out.clear();
    for (const json& v : print["s_obj"]) {
        const int id = int_of(v, -1);
        if (id >= 0 && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    }
    return true;
}

int plate_from_push(const json& print)
{
    if (!print.is_object() || !print.contains("plate_idx")) return -1;
    const int n = int_of(print["plate_idx"], -1);
    return n >= 1 ? n : -1;
}

int plate_from_gcode_file(const std::string& gcode_file)
{
    const std::string n = lower(base_name(gcode_file));
    if (n.compare(0, 6, "plate_") != 0 || !ends_with_ci(n, ".gcode")) return -1;
    const size_t end = n.size() - 6;
    if (!all_digits(n, 6, end) || end - 6 > 6) return -1;
    const int v = std::atoi(n.substr(6, end - 6).c_str());
    return v >= 1 ? v : -1;
}

json skip_command(const std::vector<int>& ids, const std::string& sequence_id)
{
    json j;
    j["print"]["command"]     = "skip_objects";
    j["print"]["obj_list"]    = ids;
    j["print"]["sequence_id"] = sequence_id;
    return j;
}

json push_to_json(const Push& p)
{
    return json{ { "dev_id", p.dev_id },          { "name", p.name },
                 { "found", p.found },            { "online", p.online },
                 { "connected", p.connected },    { "supported", p.supported },
                 { "print_status", p.print_status }, { "subtask_name", p.subtask_name },
                 { "gcode_file", p.gcode_file },  { "plate", p.plate },
                 { "skipped", p.skipped } };
}

Push push_from_json(const json& j)
{
    Push p;
    if (!j.is_object()) return p;
    p.dev_id       = j.value("dev_id", std::string());
    p.name         = j.value("name", std::string());
    p.found        = j.value("found", false);
    p.online       = j.value("online", false);
    p.connected    = j.value("connected", false);
    p.supported    = j.value("supported", false);
    p.print_status = j.value("print_status", std::string());
    p.subtask_name = j.value("subtask_name", std::string());
    p.gcode_file   = j.value("gcode_file", std::string());
    p.plate        = j.contains("plate") ? int_of(j["plate"], -1) : -1;
    if (j.contains("skipped") && j["skipped"].is_array())
        for (const json& v : j["skipped"]) {
            const int id = int_of(v, -1);
            if (id >= 0) p.skipped.push_back(id);
        }
    return p;
}

bool is_printing(const Push& p) { return p.print_status == "RUNNING" || p.print_status == "PAUSE"; }

// ---- the archived job ----

std::vector<SlicePlate> parse_slice_info(const std::string& xml)
{
    SliceParse p;
    XML_Parser parser = XML_ParserCreate(nullptr);
    if (!parser) return {};
    XML_SetUserData(parser, &p);
    XML_SetElementHandler(parser, slice_start, slice_end);
    const bool ok = XML_Parse(parser, xml.data(), (int) xml.size(), 1) == XML_STATUS_OK;
    XML_ParserFree(parser);
    if (!ok) return {};
    return p.plates;
}

Bed bed_from_project_settings(const std::string& json_text)
{
    const json j = json::parse(json_text, nullptr, false);
    if (!j.is_object() || !j.contains("printable_area") || !j["printable_area"].is_array()) return Bed();
    std::vector<Point> shape;
    for (const json& v : j["printable_area"]) {
        if (!v.is_string()) return Bed();
        const std::string s = v.get<std::string>();
        const size_t      x = s.find('x');
        if (x == std::string::npos) return Bed();
        char*        end = nullptr;
        const double a   = std::strtod(s.substr(0, x).c_str(), &end);
        const double b   = std::strtod(s.substr(x + 1).c_str(), &end);
        if (!std::isfinite(a) || !std::isfinite(b)) return Bed();
        shape.push_back({ a, b });
    }
    return bed_from_shape(shape);
}

// The G-code is read line by line: positions follow G0-G3 (G90 / G91 for X and Y, M82 / M83 and G92
// for E), and a move that extrudes inside an object's labels adds its ends - and, for an arc, points
// along it - to that object's points, kept small by folding them into their hull as they grow.
struct Footprints::Impl
{
    std::string line;
    bool        abs_xy { true }, abs_e { false };
    double      x { 0 }, y { 0 }, e { 0 };
    int         current { -1 };
    std::map<int, Slic3r::Points> pts;
    std::map<int, std::vector<Point>> done;
    bool finished { false };

    void add(double px, double py)
    {
        Slic3r::Points& v = pts[current];
        v.emplace_back(Slic3r::Point::new_scale(px, py));
        if (v.size() > 4096) {
            const Slic3r::Polygon hull = Slic3r::Geometry::convex_hull(v);
            v                          = hull.points;
        }
    }

    static bool starts(const std::string& s, const char* head) { return s.compare(0, std::strlen(head), head) == 0; }

    void label(const std::string& l)
    {
        static const char* start = "; start printing object, unique label id:";
        static const char* stop  = "; stop printing object, unique label id:";
        if (starts(l, start)) {
            current = std::atoi(l.c_str() + std::strlen(start));
            if (current < 0) current = -1;
        } else if (starts(l, stop)) {
            current = -1;
        }
    }

    void move(const std::string& l, int g)
    {
        double nx = x, ny = y, de = 0, i = 0, j = 0;
        bool   has_e = false, has_ij = false;
        size_t k     = 0;
        while (k < l.size()) {
            const char c = l[k];
            if (c == ';') break;
            if ((c == 'X' || c == 'Y' || c == 'E' || c == 'I' || c == 'J') && k + 1 < l.size()) {
                char*        end = nullptr;
                const double v   = std::strtod(l.c_str() + k + 1, &end);
                if (end != l.c_str() + k + 1 && std::isfinite(v)) {
                    if (c == 'X') nx = abs_xy ? v : x + v;
                    else if (c == 'Y') ny = abs_xy ? v : y + v;
                    else if (c == 'E') { has_e = true; de = abs_e ? v - e : v; if (abs_e) e = v; }
                    else if (c == 'I') { i = v; has_ij = true; }
                    else { j = v; has_ij = true; }
                    k = end - l.c_str();
                    continue;
                }
            }
            ++k;
        }
        if (current >= 0 && has_e && de > 0 && (nx != x || ny != y || ((g == 2 || g == 3) && has_ij))) {
            add(x, y);
            if ((g == 2 || g == 3) && has_ij) {
                // Points along the arc, around the centre (x + I, y + J): clockwise for G2.
                const double cx = x + i, cy = y + j, r = std::hypot(i, j);
                double a0 = std::atan2(y - cy, x - cx), a1 = std::atan2(ny - cy, nx - cx);
                const double two_pi = 2.0 * PI;
                double sweep = g == 3 ? a1 - a0 : a0 - a1;
                while (sweep <= 0) sweep += two_pi;
                const int steps = std::max(2, std::min(64, int(sweep / (PI / 16.0)) + 1));
                for (int s = 1; s < steps; ++s) {
                    const double a = g == 3 ? a0 + sweep * s / steps : a0 - sweep * s / steps;
                    add(cx + r * std::cos(a), cy + r * std::sin(a));
                }
            }
            add(nx, ny);
        }
        x = nx;
        y = ny;
    }

    void process(const std::string& raw)
    {
        size_t a = raw.find_first_not_of(" \t\r");
        if (a == std::string::npos) return;
        std::string l = raw.substr(a);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ' || l.back() == '\t')) l.pop_back();
        if (l[0] == ';') { label(l); return; }
        for (char& c : l) c = ascii_upper(c);
        auto is_cmd = [&l](const char* cmd) {
            const size_t n = std::strlen(cmd);
            return l.compare(0, n, cmd) == 0 && (l.size() == n || l[n] == ' ' || l[n] == '\t' || l[n] == ';');
        };
        if (is_cmd("G0") || is_cmd("G1") || is_cmd("G00") || is_cmd("G01")) move(l, 1);
        else if (is_cmd("G2") || is_cmd("G02")) move(l, 2);
        else if (is_cmd("G3") || is_cmd("G03")) move(l, 3);
        else if (is_cmd("G90")) abs_xy = true;
        else if (is_cmd("G91")) abs_xy = false;
        else if (is_cmd("M82")) abs_e = true;
        else if (is_cmd("M83")) abs_e = false;
        else if (is_cmd("G92")) {
            // Setting a position: only the axes named.
            for (size_t k = 3; k < l.size() && l[k] != ';'; ++k) {
                const char c = l[k];
                if (c != 'X' && c != 'Y' && c != 'E') continue;
                char*        end = nullptr;
                const double v   = std::strtod(l.c_str() + k + 1, &end);
                if (end == l.c_str() + k + 1) continue;
                if (c == 'X') x = v; else if (c == 'Y') y = v; else e = v;
            }
        }
    }
};

Footprints::Footprints() : m(new Impl) {}
Footprints::~Footprints() { delete m; }

void Footprints::feed(const char* data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        const char c = data[i];
        if (c == '\n') {
            m->process(m->line);
            m->line.clear();
        } else if (m->line.size() < 4096) {
            m->line += c;
        }
    }
}

void Footprints::finish()
{
    if (m->finished) return;
    if (!m->line.empty()) m->process(m->line);
    m->line.clear();
    for (auto& kv : m->pts) {
        if (kv.second.empty()) continue;
        const Slic3r::Polygon hull = Slic3r::Geometry::convex_hull(kv.second);
        std::vector<Point>    out;
        for (const Slic3r::Point& p : hull.points) out.push_back({ round2(unscale<double>(p.x())), round2(unscale<double>(p.y())) });
        m->done[kv.first] = std::move(out);
    }
    m->pts.clear();
    m->finished = true;
}

std::map<int, std::vector<Point>> Footprints::hulls() const { return m->done; }

std::map<int, std::vector<Point>> footprints_of_gcode(const std::string& gcode)
{
    Footprints f;
    f.feed(gcode.data(), gcode.size());
    f.finish();
    return f.hulls();
}

Job load_job(const std::string& path, int plate, bool footprints)
{
    Job            job;
    mz_zip_archive zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, path)) { job.error = Msg::JOB_UNREADABLE; return job; }
    try {
        std::string xml;
        if (!read_entry(zip, "Metadata/slice_info.config", xml, 16u << 20)) throw std::runtime_error("no slice_info");
        const std::vector<SlicePlate> plates = parse_slice_info(xml);
        const SlicePlate*             found  = nullptr;
        for (const SlicePlate& p : plates)
            if (plate >= 1 && p.index == plate) found = &p;
        if (!found && plates.size() == 1 && (plate < 1 || plates.front().index < 1)) found = &plates.front();
        if (!found) throw std::runtime_error("no such plate");
        job.plate         = found->index >= 1 ? found->index : plate;
        job.label_objects = found->label_objects;
        job.objects       = found->objects;
        std::string settings;
        if (read_entry(zip, "Metadata/project_settings.config", settings, 16u << 20)) job.bed = bed_from_project_settings(settings);
        if (footprints) {
            int idx = -1;
            if (job.plate >= 1) idx = mz_zip_reader_locate_file(&zip, ("Metadata/plate_" + std::to_string(job.plate) + ".gcode").c_str(), nullptr, 0);
            if (idx < 0) {
                // The only plate G-code in the file, whatever its number.
                int count = 0;
                for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
                    mz_zip_archive_file_stat st;
                    if (!mz_zip_reader_file_stat(&zip, i, &st)) continue;
                    if (plate_from_gcode_file(st.m_filename) >= 1 && std::strncmp(st.m_filename, "Metadata/", 9) == 0) { idx = (int) i; ++count; }
                }
                if (count != 1) idx = -1;
            }
            if (idx >= 0) {
                Footprints f;
                if (mz_zip_reader_extract_to_callback(&zip, (mz_uint) idx, feed_footprints, &f, 0)) {
                    f.finish();
                    job.footprints     = f.hulls();
                    job.has_footprints = true;
                }
            }
        }
    } catch (...) {
        job       = Job();
        job.error = Msg::JOB_UNREADABLE;
    }
    close_zip_reader(&zip);
    return job;
}

// ---- matching ----

namespace bdetail {

// The 1-based plate of a send: the sidecar's plate is 0-based, a reprint entry's the file's own.
int sent_plate(const json& j, bool reprint)
{
    if (!j.is_object() || !j.contains("plate")) return -1;
    const int v = int_of(j["plate"], -1);
    if (reprint) return v >= 1 ? v : -1;
    return v >= 0 ? v + 1 : -1;
}

// When this record went to `dev_id` last, and with which plate; false when it never did.
bool sent_to(const ArchiveEntry& r, const std::string& dev_id, long long& when, int& plate)
{
    bool hit = false;
    when     = 0;
    plate    = -1;
    const json& j = r.json;
    if (j.contains("printer") && j["printer"].is_object() && j["printer"].value("id", std::string()) == dev_id) {
        hit   = true;
        when  = r.time;
        plate = sent_plate(j, false);
    }
    if (j.contains("reprints") && j["reprints"].is_array())
        for (const json& e : j["reprints"]) {
            if (!e.is_object() || !e.contains("printer") || !e["printer"].is_object()) continue;
            if (e["printer"].value("id", std::string()) != dev_id) continue;
            long long t = 0;
            if (e.contains("time") && e["time"].is_number()) t = e["time"].get<long long>();
            if (!hit || t >= when) {
                hit   = true;
                when  = t;
                plate = sent_plate(e, true);
                if (plate < 0) plate = sent_plate(j, false); // the same file, the same plate
            }
        }
    return hit;
}

} // namespace bdetail

int record_plate(const Push& push, const ArchiveEntry& record)
{
    long long when  = 0;
    int       plate = -1;
    return sent_to(record, push.dev_id, when, plate) ? plate : -1;
}

namespace bdetail {

// The job's names. A gcode_file that only names the plate's G-code ("/data/Metadata/plate_1.gcode")
// says nothing about which file it came from.
std::vector<std::string> job_keys(const Push& push)
{
    std::vector<std::string> keys;
    for (const std::string& n : { push.subtask_name, push.gcode_file }) {
        if (plate_from_gcode_file(n) >= 1) continue;
        const std::string k = name_key(n);
        if (!k.empty() && std::find(keys.begin(), keys.end(), k) == keys.end()) keys.push_back(k);
    }
    return keys;
}

// One of `names` is one of the job's names.
bool named_as(const std::vector<std::string>& keys, const std::vector<std::string>& names)
{
    for (const std::string& n : names) {
        const std::string k = name_key(n);
        if (!k.empty() && std::find(keys.begin(), keys.end(), k) != keys.end()) return true;
    }
    return false;
}

} // namespace bdetail

bool has_job_name(const Push& push) { return !job_keys(push).empty(); }

bool is_job_named(const Push& push, const std::string& file_name) { return named_as(job_keys(push), { file_name }); }

int match_record(const Push& push, const std::vector<ArchiveEntry>& records)
{
    if (push.dev_id.empty()) return -1;
    const std::vector<std::string> keys = job_keys(push);
    if (keys.empty()) return -1;
    int       best      = -1;
    long long best_time = 0;
    for (size_t i = 0; i < records.size(); ++i) {
        const ArchiveEntry& r = records[i];
        if (!r.file_present || r.path.empty()) continue;
        long long when  = 0;
        int       plate = -1;
        if (!sent_to(r, push.dev_id, when, plate)) continue;
        if (push.plate >= 1 && plate >= 1 && push.plate != plate) continue;
        if (!named_as(keys, { r.json.value("sent_name", std::string()), r.json.value("file", std::string()) })) continue;
        if (best < 0 || when > best_time) { best = (int) i; best_time = when; }
    }
    return best;
}

std::vector<std::string> copy_names(const std::vector<std::string>& names)
{
    std::vector<std::string> out(names.size());
    std::map<std::string, int> seen;
    for (size_t i = 0; i < names.size(); ++i) {
        std::string n = names[i];
        const size_t a = n.find_first_not_of(" \t");
        n = a == std::string::npos ? std::string() : n.substr(a, n.find_last_not_of(" \t") - a + 1);
        const int k = ++seen[n];
        out[i]      = k == 1 ? n : n + " (" + std::to_string(k) + ")";
    }
    return out;
}

// ---- answers ----

State state_of(const Job& job, const Push& push)
{
    State s;
    s.supported = true;
    for (const SliceObject& o : job.objects) {
        Object obj;
        obj.id   = std::to_string(o.identify_id);
        auto fit = job.footprints.find(o.identify_id);
        if (fit != job.footprints.end() && !fit->second.empty()) {
            obj.polygon = fit->second;
            Point lo = obj.polygon.front(), hi = obj.polygon.front();
            for (const Point& p : obj.polygon) {
                lo.x = std::min(lo.x, p.x);
                lo.y = std::min(lo.y, p.y);
                hi.x = std::max(hi.x, p.x);
                hi.y = std::max(hi.y, p.y);
            }
            obj.has_center = true;
            obj.center     = { round2((lo.x + hi.x) / 2), round2((lo.y + hi.y) / 2) };
        }
        s.objects.push_back(std::move(obj));
        const bool pushed = std::find(push.skipped.begin(), push.skipped.end(), o.identify_id) != push.skipped.end();
        if (o.skipped || pushed) s.excluded.push_back(std::to_string(o.identify_id));
    }
    return s;
}

Refusal refusal(const Push& push, const Job* job)
{
    if (!push.online) return refuse(409, "offline", SkipObjects::Msg::OFFLINE);
    if (!is_printing(push)) return refuse(409, "not_printing", SkipObjects::Msg::NOT_PRINTING);
    if (!push.supported) return refuse(501, "unsupported", Msg::UNSUPPORTED);
    if (!job) return refuse(409, "not_from_edgeslicer", Msg::NOT_FROM_EDGESLICER);
    if (job->unavailable.refused()) return job->unavailable;
    if (!job->error.empty()) return refuse(502, "printer_error", job->error);
    if (!job->label_objects || job->objects.empty()) return refuse(409, "labels_off", SkipObjects::Msg::LABELS_OFF);
    if (job->objects.size() > MAX_OBJECTS) return refuse(501, "unsupported", Msg::TOO_MANY);
    return Refusal();
}

json row_json(const Push& push, const Job* job)
{
    const Refusal r = refusal(push, job);
    if (r.refused()) {
        // A file that cannot be read is, for the button, a print it cannot skip objects in.
        if (r.code == "printer_error") return unavailable_json("not_from_edgeslicer", r.message);
        return unavailable_json(r.code, r.message);
    }
    const State s = state_of(*job, push);
    return available_json((int) s.objects.size(), s.skipped_count());
}

ObjectsAnswer objects_answer(const json& printer, const Push& push, const Job* job)
{
    ObjectsAnswer a;
    const Refusal r = refusal(push, job);
    const bool    printing = is_printing(push);
    if (r.refused() && !(r.code == "not_printing")) {
        a.status = r.status;
        a.body   = error_json(r);
        return a;
    }
    json j;
    j["printer"]  = printer;
    j["source"]   = "bambu";
    j["printing"] = printing;
    j["bed"]      = bed_json(job ? job->bed : Bed());
    j["can_skip"] = printing;
    if (!printing) {
        j["reason"]  = "not_printing";
        j["message"] = SkipObjects::Msg::NOT_PRINTING;
    }
    j["objects"] = json::array();
    if (job && job->error.empty() && job->label_objects) {
        const State              s = state_of(*job, push);
        std::vector<std::string> raw;
        for (const SliceObject& o : job->objects) raw.push_back(o.name.empty() ? std::to_string(o.identify_id) : o.name);
        const std::vector<std::string> names = job->display_names ? raw : copy_names(raw);
        for (size_t i = 0; i < s.objects.size(); ++i) {
            const Object& o    = s.objects[i];
            json          poly = json::array();
            for (const Point& p : o.polygon) poly.push_back(point_json(p));
            j["objects"].push_back(json{ { "id", o.id },
                                         { "name", names[i] },
                                         { "center", o.has_center ? point_json(o.center) : json(nullptr) },
                                         { "polygon", poly },
                                         { "skipped", s.is_excluded(o.id) },
                                         // A Bambu printer does not say which object it is printing.
                                         { "current", false } });
        }
    }
    a.body = j;
    return a;
}

Refusal check_against(const std::vector<std::string>& ids, const Push& push, const Job* job, std::vector<int>& out)
{
    out.clear();
    Refusal r = refusal(push, job);
    if (r.refused()) return r;
    std::vector<std::string> named;
    r = SkipObjects::check_against(ids, "printing", state_of(*job, push), named);
    if (r.refused()) return r;
    for (const std::string& id : named) out.push_back(std::atoi(id.c_str()));
    return Refusal();
}

// ---- the shared calls ----

bool wants_job(const Push& p) { return p.online && p.supported; }

ObjectsAnswer objects_call(const json& printer, const Push& push, const JobFn& job)
{
    ObjectsAnswer a;
    if (!push.found) {
        const Refusal r = refuse(404, "no_printer", "no such printer: " + push.dev_id);
        a.status        = r.status;
        a.body          = error_json(r);
        return a;
    }
    std::shared_ptr<const Job> j;
    if (wants_job(push) && job) j = job(push, true);
    return objects_answer(printer, push, j.get());
}

Refusal skip_call(const std::vector<std::string>& ids, const Push& push, const JobFn& job, std::vector<int>& out)
{
    out.clear();
    if (!push.found) return refuse(404, "no_printer", "no such printer: " + push.dev_id);
    std::shared_ptr<const Job> j;
    if (wants_job(push) && is_printing(push) && job) j = job(push, false);
    const Refusal r = check_against(ids, push, j.get(), out);
    if (r.refused()) return r;
    if (!push.connected) {
        out.clear();
        return refuse(409, "offline", Msg::NOT_CONNECTED);
    }
    return Refusal();
}

json row_call(const Push& push, const JobFn& job)
{
    std::shared_ptr<const Job> j;
    if (wants_job(push) && is_printing(push) && job) j = job(push, false);
    return row_json(push, j.get());
}

// ---- the skip index ----

namespace bdetail {

namespace bfs = boost::filesystem;

constexpr int INDEX_VERSION = 1;

// The indexing threads record_send starts, and the lock that keeps this process's writes and prunes
// one at a time (two sends finishing together must not prune each other's half-written entry).
// Never destroyed: a thread wait_for_pending gave up on may still touch it while the app's statics
// are torn down.
struct Pending
{
    std::mutex              m;
    std::condition_variable cv;
    size_t                  count { 0 };
    std::atomic<bool>       quiet { false }; // the app is exiting: log nothing more, start nothing more
    std::mutex              index_mutex;
};
Pending& pending()
{
    static Pending* p = new Pending();
    return *p;
}

// Boost.Log may already be gone once wait_for_pending timed out.
bool may_log() { return !pending().quiet.load(); }

// FNV-1a, 64 bits, as hex: what makes two entries of one second distinct.
std::string fnv_hex(const std::string& data)
{
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : data) {
        h ^= c;
        h *= 1099511628211ULL;
    }
    static const char* digits = "0123456789abcdef";
    std::string        out(16, '0');
    for (int i = 15; i >= 0; --i, h >>= 4) out[i] = digits[h & 0xF];
    return out;
}

json polygon_json(const std::vector<Point>& poly)
{
    json out = json::array();
    for (const Point& p : poly) out.push_back(point_json(p));
    return out;
}

Bed bed_of_json(const json& j)
{
    Bed b;
    if (j.is_object() && j.contains("min") && j.contains("max") && point_of(j["min"], b.min) && point_of(j["max"], b.max))
        b.known = true;
    return b;
}

// "<time>_<hash>" -> time; false when the stem does not start that way.
bool time_of_stem(const std::string& stem, long long& t)
{
    const size_t us = stem.find('_');
    if (us == std::string::npos || us == 0 || us > 18 || !all_digits(stem, 0, us)) return false;
    t = std::atoll(stem.substr(0, us).c_str());
    return true;
}

bool write_file_atomic(const bfs::path& path, const std::string& data)
{
    const bfs::path tmp = path.string() + ".part";
    {
        boost::nowide::ofstream f(tmp.string().c_str(), std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), (std::streamsize) data.size());
        if (!f) return false;
    }
    boost::system::error_code ec;
    bfs::rename(tmp, path, ec);
    if (ec) { bfs::remove(tmp, ec); return false; }
    return true;
}

bool read_file(const bfs::path& path, std::string& out, size_t limit)
{
    boost::system::error_code ec;
    const auto size = bfs::file_size(path, ec);
    if (ec || size > limit) return false;
    boost::nowide::ifstream f(path.string().c_str(), std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    return true;
}

// build_index then write_index, reading `read_path` but recording `file_name` as the sent file.
bool record_built(const std::string& root, const std::string& dev_id, const std::string& read_path, const std::string& file_name,
                  const std::string& sent_name, int plate, long long time)
{
    try {
        IndexEntry  e;
        std::string error;
        if (!build_index(read_path, dev_id, sent_name, plate, time, e, error)) {
            if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed: " << error;
            return false;
        }
        if (!file_name.empty()) e.file = file_name;
        if (!write_index(root, e, error)) {
            if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed: " << error;
            return false;
        }
        if (may_log()) BOOST_LOG_TRIVIAL(info) << "SkipObjects: indexed a send, " << e.job.objects.size() << " objects, as " << e.id;
        return true;
    } catch (const std::exception& ex) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed: " << ex.what();
    } catch (...) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed";
    }
    return false;
}

} // namespace bdetail

json index_json(const IndexEntry& e)
{
    json j;
    j["version"]              = INDEX_VERSION;
    j["dev_id"]               = e.dev_id;
    j["sent_name"]            = e.sent_name;
    j["file"]                 = e.file;
    j["plate"]                = e.plate;
    j["time"]                 = e.time;
    j["label_object_enabled"] = e.job.label_objects;
    j["bed"]                  = bed_json(e.job.bed);
    j["has_footprints"]       = e.job.has_footprints;
    if (e.fetched) j["fetched"] = true;
    j["objects"]              = json::array();
    j["skipped"]              = json::array();
    for (const SliceObject& o : e.job.objects) {
        auto fit = e.job.footprints.find(o.identify_id);
        j["objects"].push_back(json{ { "identify_id", o.identify_id },
                                     { "name", o.name },
                                     { "polygon", polygon_json(fit != e.job.footprints.end() ? fit->second : std::vector<Point>()) } });
        if (o.skipped) j["skipped"].push_back(o.identify_id);
    }
    return j;
}

bool index_from_json(const json& j, IndexEntry& out)
{
    out = IndexEntry();
    if (!j.is_object()) return false;
    const int version = j.contains("version") ? int_of(j["version"], -1) : -1;
    if (version < 1 || version > INDEX_VERSION) return false;
    if (!j.contains("dev_id") || !j["dev_id"].is_string() || j["dev_id"].get<std::string>().empty()) return false;
    if (!j.contains("objects") || !j["objects"].is_array()) return false;
    out.dev_id    = j["dev_id"].get<std::string>();
    out.sent_name = j.value("sent_name", std::string());
    out.file      = j.value("file", std::string());
    out.plate     = j.contains("plate") ? int_of(j["plate"], -1) : -1;
    if (out.plate < 1) out.plate = -1;
    if (j.contains("time") && j["time"].is_number()) out.time = j["time"].get<long long>();
    out.job.plate          = out.plate;
    out.job.label_objects  = j.contains("label_object_enabled") && j["label_object_enabled"].is_boolean() &&
                            j["label_object_enabled"].get<bool>();
    out.job.bed            = j.contains("bed") ? bed_of_json(j["bed"]) : Bed();
    out.job.has_footprints = j.contains("has_footprints") && j["has_footprints"].is_boolean() && j["has_footprints"].get<bool>();
    out.job.display_names  = true;
    out.fetched            = j.contains("fetched") && j["fetched"].is_boolean() && j["fetched"].get<bool>();
    std::set<int> skipped;
    if (j.contains("skipped") && j["skipped"].is_array())
        for (const json& v : j["skipped"]) {
            const int id = int_of(v, -1);
            if (id >= 0) skipped.insert(id);
        }
    for (const json& o : j["objects"]) {
        if (!o.is_object() || !o.contains("identify_id")) return false;
        SliceObject so;
        so.identify_id = int_of(o["identify_id"], -1);
        if (so.identify_id < 0) return false;
        so.name    = o.value("name", std::string());
        so.skipped = skipped.count(so.identify_id) != 0;
        std::vector<Point> poly;
        if (o.contains("polygon") && o["polygon"].is_array())
            for (const json& pt : o["polygon"]) {
                Point p;
                if (point_of(pt, p)) poly.push_back(p);
            }
        if (!poly.empty()) out.job.footprints[so.identify_id] = std::move(poly);
        out.job.objects.push_back(std::move(so));
    }
    return true;
}

bool build_index(const std::string& gcode_3mf, const std::string& dev_id, const std::string& sent_name, int plate, long long time,
                 IndexEntry& out, std::string& error)
{
    out = IndexEntry();
    if (dev_id.empty()) { error = "no printer"; return false; }
    Job job = load_job(gcode_3mf, plate, true);
    // The send's plate number is the project's; a file that holds one plate under another number is
    // still that plate.
    if (!job.error.empty() && plate >= 1) job = load_job(gcode_3mf, -1, true);
    if (!job.error.empty()) { error = "the sent file can't be read"; return false; }
    if (!index_job(std::move(job), dev_id, sent_name, base_name(gcode_3mf), plate, time, out)) { error = "the sent file can't be read"; return false; }
    return true;
}

bool index_job(Job job, const std::string& dev_id, const std::string& sent_name, const std::string& file, int plate, long long time,
               IndexEntry& out)
{
    out = IndexEntry();
    if (dev_id.empty() || !job.error.empty() || job.unavailable.refused()) return false;
    if (!job.display_names) {
        std::vector<std::string> raw;
        for (const SliceObject& o : job.objects) raw.push_back(o.name.empty() ? std::to_string(o.identify_id) : o.name);
        const std::vector<std::string> names = copy_names(raw);
        for (size_t i = 0; i < job.objects.size(); ++i) job.objects[i].name = names[i];
        job.display_names = true;
    }
    out.dev_id    = dev_id;
    out.sent_name = sent_name;
    out.file      = file;
    out.plate     = job.plate >= 1 ? job.plate : (plate >= 1 ? plate : -1);
    out.time      = time;
    job.plate     = out.plate;
    out.job       = std::move(job);
    return true;
}

std::vector<SlicePlate> plates_of(const std::string& gcode_3mf)
{
    std::vector<SlicePlate> plates;
    mz_zip_archive          zip;
    mz_zip_zero_struct(&zip);
    if (!open_zip_reader(&zip, gcode_3mf)) return plates;
    try {
        std::string xml;
        if (read_entry(zip, "Metadata/slice_info.config", xml, 16u << 20)) plates = parse_slice_info(xml);
    } catch (...) {
        plates.clear();
    }
    close_zip_reader(&zip);
    return plates;
}

std::string index_dir_name(const std::string& dev_id)
{
    if (dev_id.empty() || dev_id.size() > 128) return std::string();
    std::string out;
    for (char c : dev_id) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        out += ok ? c : '_';
    }
    if (out.find_first_not_of('.') == std::string::npos) return std::string();
    return out;
}

bool write_index(const std::string& root, IndexEntry& e, std::string& error)
{
    try {
        const std::string dir_name = index_dir_name(e.dev_id);
        if (root.empty() || dir_name.empty()) { error = "no index folder"; return false; }
        std::lock_guard<std::mutex> lock(pending().index_mutex);
        const bfs::path             dir = bfs::path(root) / dir_name;
        boost::system::error_code   ec;
        bfs::create_directories(dir, ec);
        if (ec) { error = "the index folder can't be made"; return false; }
        const std::string body = index_json(e).dump();
        e.id                   = std::to_string(e.time) + "_" + fnv_hex(body);
        if (!write_file_atomic(dir / (e.id + ".json"), body)) { error = "the index entry can't be written"; return false; }
    } catch (...) {
        error = "the index entry can't be written";
        return false;
    }
    prune_index(root, std::max(e.time, (long long) std::time(nullptr)));
    return true;
}

size_t prune_index(const std::string& root, long long now, long long max_age_s, size_t max_entries)
{
    size_t removed = 0;
    try {
        std::lock_guard<std::mutex> lock(pending().index_mutex);
        boost::system::error_code   ec;
        if (root.empty() || !bfs::is_directory(root, ec)) return 0;
        struct Found { long long time; std::string name; bfs::path path; };
        std::vector<Found>     all;
        std::vector<bfs::path> dirs;
        for (bfs::directory_iterator d(root, ec), end; !ec && d != end; d.increment(ec)) {
            if (!bfs::is_directory(d->path(), ec)) continue;
            dirs.push_back(d->path());
            boost::system::error_code fe;
            for (bfs::directory_iterator f(d->path(), fe), fend; !fe && f != fend; f.increment(fe)) {
                if (f->path().extension() != ".json") continue;
                long long t = 0;
                if (!time_of_stem(f->path().stem().string(), t)) {
                    boost::system::error_code te;
                    const std::time_t mt = bfs::last_write_time(f->path(), te);
                    t = te ? 0 : (long long) mt;
                }
                all.push_back({ t, f->path().filename().string(), f->path() });
            }
        }
        std::sort(all.begin(), all.end(), [](const Found& a, const Found& b) {
            return a.time != b.time ? a.time > b.time : a.name > b.name;
        });
        size_t kept = 0;
        for (const Found& f : all) {
            const bool old = now - f.time > max_age_s;
            if (!old && kept < max_entries) { ++kept; continue; }
            boost::system::error_code re;
            if (bfs::remove(f.path, re) && !re) ++removed;
        }
        for (const bfs::path& d : dirs) {
            boost::system::error_code de;
            if (bfs::is_empty(d, de) && !de) bfs::remove(d, de);
        }
    } catch (...) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: pruning the skip index failed";
    }
    if (removed > 0 && may_log()) BOOST_LOG_TRIVIAL(info) << "SkipObjects: pruned " << removed << " skip index entries";
    return removed;
}

std::vector<IndexEntry> read_index(const std::string& root, const std::string& dev_id)
{
    std::vector<IndexEntry> out;
    try {
        const std::string dir_name = index_dir_name(dev_id);
        if (root.empty() || dir_name.empty()) return out;
        const bfs::path           dir = bfs::path(root) / dir_name;
        boost::system::error_code ec;
        if (!bfs::is_directory(dir, ec)) return out;
        for (bfs::directory_iterator f(dir, ec), end; !ec && f != end; f.increment(ec)) {
            if (f->path().extension() != ".json") continue;
            std::string text;
            if (!read_file(f->path(), text, 4u << 20)) continue;
            const json j = json::parse(text, nullptr, false);
            IndexEntry e;
            if (j.is_discarded() || !index_from_json(j, e) || e.dev_id != dev_id) continue;
            e.id = f->path().stem().string();
            out.push_back(std::move(e));
        }
    } catch (...) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: reading the skip index failed";
    }
    std::sort(out.begin(), out.end(), [](const IndexEntry& a, const IndexEntry& b) {
        return a.time != b.time ? a.time > b.time : a.id > b.id;
    });
    return out;
}

int match_index(const Push& push, const std::vector<IndexEntry>& entries)
{
    if (push.dev_id.empty()) return -1;
    const std::vector<std::string> keys = job_keys(push);
    if (keys.empty()) return -1;
    int best = -1;
    for (size_t i = 0; i < entries.size(); ++i) {
        const IndexEntry& e = entries[i];
        if (e.dev_id != push.dev_id) continue;
        if (push.plate >= 1 && e.plate >= 1 && push.plate != e.plate) continue;
        if (!named_as(keys, { e.sent_name, e.file })) continue;
        if (best < 0 || e.time > entries[best].time) best = (int) i;
    }
    return best;
}

JobLookup lookup_job(const Push& push, const std::string& root, const std::function<std::vector<ArchiveEntry>()>& archive)
{
    JobLookup out;
    try {
        std::vector<IndexEntry> entries = read_index(root, push.dev_id);
        const int               i       = match_index(push, entries);
        if (i >= 0) {
            out.source = JobLookup::Source::Index;
            out.id     = entries[i].id;
            out.job    = std::move(entries[i].job);
            return out;
        }
        if (!archive) return out;
        const std::vector<ArchiveEntry> records = archive();
        const int                       r       = match_record(push, records);
        if (r >= 0) {
            out.source = JobLookup::Source::Archive;
            out.id     = records[r].id;
            out.path   = records[r].path;
            out.plate  = push.plate >= 1 ? push.plate : record_plate(push, records[r]);
        }
    } catch (...) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: looking up the running job failed";
        out = JobLookup();
    }
    return out;
}

bool record_send_now(const std::string& root, const std::string& dev_id, const std::string& gcode_3mf, const std::string& sent_name,
                     int plate, long long time)
{
    return record_built(root, dev_id, gcode_3mf, std::string(), sent_name, plate, time);
}

std::string index_root()
{
    try {
        const std::string d = data_dir();
        if (d.empty()) return std::string();
        return (bfs::path(d) / "skip_index").string();
    } catch (...) {
        return std::string();
    }
}

void record_send(const std::string& dev_id, const std::string& gcode_3mf, const std::string& sent_name, int plate, const std::string& root)
{
    bfs::path copy;
    bool      counted = false;
    try {
        if (dev_id.empty() || gcode_3mf.empty() || pending().quiet) return;
        const std::string dir = root.empty() ? index_root() : root;
        if (dir.empty()) return;
        // The caller may delete or rewrite its file as soon as this returns (the plater re-exports it
        // on the next slice): the thread reads a copy of its own.
        boost::system::error_code ec;
        copy = bfs::temp_directory_path(ec);
        if (ec) { BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed: no temp folder"; return; }
        copy /= bfs::unique_path("edgeslicer-skip-%%%%-%%%%-%%%%.3mf", ec);
        if (!ec) bfs::copy_file(gcode_3mf, copy, ec);
        if (ec) {
            BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed: the sent file can't be copied";
            bfs::remove(copy, ec);
            return;
        }
        const std::string file = base_name(gcode_3mf);
        const long long   time = (long long) std::time(nullptr);
        {
            std::lock_guard<std::mutex> lock(pending().m);
            ++pending().count;
            counted = true;
        }
        // Tracked, not waited for here: wait_for_pending() at exit gives it a bounded time to finish.
        std::thread([dir, dev_id, copy, file, sent_name, plate, time]() {
            try { record_built(dir, dev_id, copy.string(), file, sent_name, plate, time); } catch (...) {}
            boost::system::error_code e;
            bfs::remove(copy, e);
            Pending& p = pending();
            std::lock_guard<std::mutex> lock(p.m);
            --p.count;
            p.cv.notify_all();
        }).detach();
    } catch (...) {
        if (may_log()) BOOST_LOG_TRIVIAL(warning) << "SkipObjects: the send was not indexed";
        boost::system::error_code e;
        if (!copy.empty()) bfs::remove(copy, e);
        if (counted) {
            std::lock_guard<std::mutex> lock(pending().m);
            --pending().count;
            pending().cv.notify_all();
        }
    }
}

bool pending_begin()
{
    Pending&                    p = pending();
    std::lock_guard<std::mutex> lock(p.m);
    if (p.quiet) return false;
    ++p.count;
    return true;
}

void pending_end()
{
    Pending&                    p = pending();
    std::lock_guard<std::mutex> lock(p.m);
    if (p.count > 0) --p.count;
    p.cv.notify_all();
}

bool exiting() { return pending().quiet.load(); }

size_t pending_count()
{
    std::lock_guard<std::mutex> lock(pending().m);
    return pending().count;
}

bool wait_for_pending(std::chrono::milliseconds max)
{
    Pending&                     p = pending();
    std::unique_lock<std::mutex> lock(p.m);
    const bool                   done = p.cv.wait_for(lock, max, [&p]() { return p.count == 0; });
    if (!done) {
        // What is still running may outlive Boost.Log and the app's other statics: from here on it
        // stays silent, and no new send is indexed.
        if (may_log())
            BOOST_LOG_TRIVIAL(warning) << "SkipObjects: " << p.count << " skip index job(s) still running at exit, left to finish quietly";
        p.quiet = true;
    }
    return done;
}

} // namespace Bambu

}}} // namespace Slic3r::GUI::SkipObjects
