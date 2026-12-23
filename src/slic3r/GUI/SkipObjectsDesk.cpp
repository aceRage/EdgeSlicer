#include "SkipObjectsDesk.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Slic3r { namespace GUI { namespace SkipObjects { namespace Desk {

using nlohmann::json;

// File-local, in a named namespace: the GUI library is a unity build.
namespace desk_detail {

bool num_of(const json& j, double& out)
{
    if (!j.is_number()) return false;
    out = j.get<double>();
    return std::isfinite(out);
}

bool point_of(const json& j, Point& out)
{
    if (!j.is_array() || j.size() < 2) return false;
    return num_of(j[0], out.x) && num_of(j[1], out.y);
}

std::string str_of(const json& j, const char* key)
{
    if (!j.is_object() || !j.contains(key) || !j[key].is_string()) return std::string();
    return j[key].get<std::string>();
}

bool bool_of(const json& j, const char* key)
{
    return j.is_object() && j.contains(key) && j[key].is_boolean() && j[key].get<bool>();
}

void grow(Bed& b, const Point& p)
{
    if (!b.known) {
        b.known = true;
        b.min = b.max = p;
        return;
    }
    b.min.x = std::min(b.min.x, p.x);
    b.min.y = std::min(b.min.y, p.y);
    b.max.x = std::max(b.max.x, p.x);
    b.max.y = std::max(b.max.y, p.y);
}

} // namespace desk_detail

// ---- the list ------------------------------------------------------------------------------------------------

int View::left() const
{
    int n = 0;
    for (const Item& i : items)
        if (!i.skipped) ++n;
    return n;
}

int View::skipped() const { return int(items.size()) - left(); }

int View::find(const std::string& id) const
{
    for (size_t i = 0; i < items.size(); ++i)
        if (items[i].id == id) return int(i);
    return -1;
}

View parse_view(int status, const std::string& body)
{
    using namespace desk_detail;
    View v;
    json j;
    try {
        j = json::parse(body);
    } catch (...) {
        j = json();
    }
    if (!j.is_object()) {
        v.message = FALLBACK_MESSAGE;
        return v;
    }
    if (status != 200) {
        v.status  = status;
        v.error   = str_of(j, "error");
        v.message = str_of(j, "message");
        if (v.message.empty()) v.message = FALLBACK_MESSAGE;
        return v;
    }
    if (!j.contains("objects") || !j["objects"].is_array()) {
        v.message = FALLBACK_MESSAGE;
        return v;
    }
    v.status = 200;
    if (j.contains("printer") && j["printer"].is_object()) {
        v.printer_id   = str_of(j["printer"], "id");
        v.printer_name = str_of(j["printer"], "name");
        v.kind         = str_of(j["printer"], "kind");
    }
    v.source   = str_of(j, "source");
    v.printing = bool_of(j, "printing");
    v.can_skip = bool_of(j, "can_skip");
    if (!v.can_skip) {
        v.reason  = str_of(j, "reason");
        v.message = str_of(j, "message");
        if (v.message.empty()) v.message = FALLBACK_MESSAGE;
    }
    if (j.contains("bed") && j["bed"].is_object()) {
        Point lo, hi;
        if (point_of(j["bed"].value("min", json()), lo) && point_of(j["bed"].value("max", json()), hi) && hi.x > lo.x && hi.y > lo.y) {
            v.bed.known = true;
            v.bed.min   = lo;
            v.bed.max   = hi;
        }
    }
    for (const json& o : j["objects"]) {
        if (!o.is_object()) continue;
        Item it;
        it.id = str_of(o, "id");
        if (it.id.empty()) continue; // nothing a skip could name
        it.name = str_of(o, "name");
        if (it.name.empty()) it.name = it.id;
        it.has_center = o.contains("center") && point_of(o["center"], it.center);
        if (o.contains("polygon") && o["polygon"].is_array())
            for (const json& p : o["polygon"]) {
                Point pt;
                if (point_of(p, pt)) it.polygon.push_back(pt);
            }
        it.skipped = bool_of(o, "skipped");
        it.current = bool_of(o, "current");
        v.items.push_back(std::move(it));
    }
    return v;
}

// ---- geometry ------------------------------------------------------------------------------------------------

Bed drawing_extent(const View& v, double margin_mm)
{
    if (v.bed.known) return v.bed;
    Bed b;
    for (const Item& it : v.items) {
        for (const Point& p : it.polygon) desk_detail::grow(b, p);
        if (it.has_center) desk_detail::grow(b, it.center);
    }
    if (!b.known) return b;
    const double m = std::max(1.0, margin_mm);
    b.min.x -= m;
    b.min.y -= m;
    b.max.x += m;
    b.max.y += m;
    return b;
}

bool point_in_polygon(const std::vector<Point>& poly, const Point& p)
{
    if (poly.size() < 3) return false;
    bool inside = false;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) {
        const Point& a = poly[i];
        const Point& b = poly[j];
        if ((a.y > p.y) != (b.y > p.y)) {
            const double x = a.x + (p.y - a.y) * (b.x - a.x) / (b.y - a.y);
            if (p.x < x) inside = !inside;
        }
    }
    return inside;
}

bool item_center(const Item& item, Point& out)
{
    if (item.has_center) {
        out = item.center;
        return true;
    }
    if (item.polygon.empty()) return false;
    Bed b;
    for (const Point& p : item.polygon) desk_detail::grow(b, p);
    out = { (b.min.x + b.max.x) / 2, (b.min.y + b.max.y) / 2 };
    return true;
}

double polygon_area(const std::vector<Point>& poly)
{
    if (poly.size() < 3) return 0;
    double a = 0;
    for (size_t i = 0, j = poly.size() - 1; i < poly.size(); j = i++) a += (poly[j].x + poly[i].x) * (poly[j].y - poly[i].y);
    return std::abs(a) / 2;
}

int hit_test(const View& v, const Point& mm, double radius_mm)
{
    // Inside an outline: a pickable object before a skipped one, then the smallest (a small object
    // inside a big one's hull stays reachable).
    int    best = -1;
    bool   best_skipped = true;
    double best_area    = std::numeric_limits<double>::max();
    for (size_t i = 0; i < v.items.size(); ++i) {
        const Item& it = v.items[i];
        if (!point_in_polygon(it.polygon, mm)) continue;
        const double area = polygon_area(it.polygon);
        if (best < 0 || (best_skipped && !it.skipped) || (best_skipped == it.skipped && area < best_area)) {
            best         = int(i);
            best_skipped = it.skipped;
            best_area    = area;
        }
    }
    if (best >= 0) return best;
    // Else the nearest centre within the radius, a pickable object first.
    double best_d = std::numeric_limits<double>::max();
    best_skipped  = true;
    for (size_t i = 0; i < v.items.size(); ++i) {
        Point c;
        if (!item_center(v.items[i], c)) continue;
        const double d = std::hypot(c.x - mm.x, c.y - mm.y);
        if (d > radius_mm) continue;
        const bool sk = v.items[i].skipped;
        if (best < 0 || (best_skipped && !sk) || (best_skipped == sk && d < best_d)) {
            best         = int(i);
            best_skipped = sk;
            best_d       = d;
        }
    }
    return best;
}

void Transform::to_px(const Point& mm, double& x, double& y) const
{
    x = ox + (mm.x - extent.min.x) * scale;
    y = oy + (extent.max.y - mm.y) * scale;
}

Point Transform::to_mm(double x, double y) const
{
    if (!valid || scale <= 0) return {};
    return { extent.min.x + (x - ox) / scale, extent.max.y - (y - oy) / scale };
}

Transform fit(const Bed& extent, double width_px, double height_px, double margin_px)
{
    Transform t;
    const double w = extent.max.x - extent.min.x, h = extent.max.y - extent.min.y;
    const double aw = width_px - 2 * margin_px, ah = height_px - 2 * margin_px;
    if (!extent.known || w <= 0 || h <= 0 || aw <= 0 || ah <= 0) return t;
    t.valid  = true;
    t.extent = extent;
    t.scale  = std::min(aw / w, ah / h);
    t.ox     = (width_px - w * t.scale) / 2;
    t.oy     = (height_px - h * t.scale) / 2;
    return t;
}

// ---- selection -----------------------------------------------------------------------------------------------

bool selectable(const View& v, int index)
{
    return v.ok() && v.can_skip && index >= 0 && index < int(v.items.size()) && !v.items[index].skipped;
}

bool toggle(Selection& sel, const View& v, int index)
{
    if (!selectable(v, index)) return false;
    const std::string& id = v.items[index].id;
    if (sel.erase(id) == 0) sel.insert(id);
    return true;
}

void keep_valid(Selection& sel, const View& v)
{
    for (auto it = sel.begin(); it != sel.end();) {
        const int i = v.find(*it);
        if (i < 0 || !selectable(v, i)) it = sel.erase(it);
        else ++it;
    }
}

Pick check(const Selection& sel, const View& v)
{
    if (!v.ok() || !v.can_skip) return Pick::CannotSkip;
    int picked = 0;
    for (size_t i = 0; i < v.items.size(); ++i)
        if (!v.items[i].skipped && sel.count(v.items[i].id)) ++picked;
    if (picked == 0) return Pick::Nothing;
    if (picked >= v.left()) return Pick::WouldSkipAll;
    return Pick::Ok;
}

std::vector<std::string> ordered(const Selection& sel, const View& v)
{
    std::vector<std::string> out;
    for (const Item& it : v.items)
        if (!it.skipped && sel.count(it.id)) out.push_back(it.id);
    return out;
}

// ---- the Device tab's button ----------------------------------------------------------------------------------

ButtonState button_state(const json& row)
{
    using namespace desk_detail;
    ButtonState b;
    if (!row.is_object() || !row.contains("available") || !row["available"].is_boolean()) {
        b.message = FALLBACK_MESSAGE;
        return b;
    }
    b.known  = true;
    b.enable = row["available"].get<bool>();
    if (b.enable) {
        if (row.contains("total") && row["total"].is_number_integer()) b.total = row["total"].get<int>();
        if (row.contains("skipped") && row["skipped"].is_number_integer()) b.skipped = row["skipped"].get<int>();
    } else {
        b.reason  = str_of(row, "reason");
        b.message = str_of(row, "message");
        if (b.message.empty()) b.message = FALLBACK_MESSAGE;
    }
    return b;
}

bool Throttle::due(const std::string& k, long long now_ms, long long period_ms) const
{
    return at < 0 || k != key || now_ms - at >= period_ms || now_ms < at;
}

void Throttle::mark(const std::string& k, long long now_ms)
{
    key = k;
    at  = now_ms;
}

std::string push_key(const Bambu::Push& p)
{
    std::string k = p.dev_id + "\n" + p.print_status + "\n" + (p.found ? "f" : "-") + (p.online ? "o" : "-") +
                    (p.connected ? "c" : "-") + (p.supported ? "s" : "-") + "\n" + p.subtask_name + "\n" + p.gcode_file + "\n" +
                    std::to_string(p.plate) + "\n";
    for (int id : p.skipped) k += std::to_string(id) + ",";
    return k;
}

// ---- the skip -------------------------------------------------------------------------------------------------

SendAnswer parse_send(int status, const std::string& body)
{
    using namespace desk_detail;
    SendAnswer a;
    json       j;
    try {
        j = json::parse(body);
    } catch (...) {
        j = json();
    }
    if (status == 200 && j.is_object() && j.contains("job") && j["job"].is_number_integer()) {
        a.ok      = true;
        a.job     = j["job"].get<int>();
        a.dry_run = bool_of(j, "dry_run");
        return a;
    }
    // A skip refusal is {error: code, code, message}; the route's other refusals (busy before the
    // action is known, the agent test mode) are {error: text}.
    a.message = str_of(j, "message");
    if (j.is_object() && j.contains("message")) a.code = str_of(j, "error");
    if (a.message.empty()) a.message = str_of(j, "error");
    if (a.message.empty()) a.message = REFUSED_MESSAGE;
    return a;
}

JobAnswer parse_job(int status, const std::string& body)
{
    using namespace desk_detail;
    JobAnswer a;
    json      j;
    try {
        j = json::parse(body);
    } catch (...) {
        j = json();
    }
    if (status != 200 || !j.is_object()) {
        // The job is gone (the list keeps the last 50): nothing more to wait for.
        a.finished = true;
        a.message  = str_of(j, "error");
        return a;
    }
    const std::string state = str_of(j, "state");
    if (state == "running" || state.empty()) return a;
    a.finished = true;
    a.ok       = state == "done";
    if (!a.ok) {
        a.message = str_of(j, "error");
        if (a.message.empty()) a.message = REFUSED_MESSAGE;
    }
    return a;
}

// ---- targets --------------------------------------------------------------------------------------------------

std::string printhost_target(const std::string& preset_address, const std::string& picked_id, const std::string& picked_address)
{
    if (picked_id.empty() || picked_address.empty()) return "host";
    if (!preset_address.empty() && picked_address == preset_address) return "host";
    return "ph:" + picked_id;
}

std::string snapmaker_target(bool connect_on_lan, const std::string& lan_id)
{
    if (connect_on_lan || lan_id.empty()) return "connect";
    return lan_id;
}

}}}} // namespace Slic3r::GUI::SkipObjects::Desk
