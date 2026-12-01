#include "MultiAceLoadout.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>

#include <boost/algorithm/string.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r {
namespace MultiAce {

using nlohmann::json;

namespace {

const char* const VERSION_PATH  = "/multiace/api/version";
const char* const LIVEDATA_PATH = "/multiace/api/preflight/livedata";
const char* const STATE_PATH    = "/multiace/api/state";

// A short, single-line text field; empty for anything that is not a string.
std::string text_of(const json& j, const char* key)
{
    if (!j.is_object())
        return {};
    auto it = j.find(key);
    if (it == j.end() || !it->is_string())
        return {};
    std::string s = it->get<std::string>();
    for (char& c : s)
        if (c == '\r' || c == '\n' || c == '\t')
            c = ' ';
    boost::trim(s);
    if (s.size() > 80)
        s.resize(80);
    return s;
}

// An integer field (a whole number, or a string holding one); `fallback` otherwise.
int int_of(const json& j, const char* key, int fallback)
{
    if (!j.is_object())
        return fallback;
    auto it = j.find(key);
    if (it == j.end())
        return fallback;
    if (it->is_number_integer())
        return it->get<int>();
    if (it->is_number_float()) {
        const double d = it->get<double>();
        return d == double(int(d)) ? int(d) : fallback;
    }
    if (it->is_string()) {
        const std::string s = it->get<std::string>();
        char*             end = nullptr;
        const long        v   = std::strtol(s.c_str(), &end, 10);
        return (!s.empty() && end != nullptr && *end == '\0') ? int(v) : fallback;
    }
    return fallback;
}

// The first of several keys that holds an integer.
int int_of_any(const json& j, std::initializer_list<const char*> keys, int fallback)
{
    for (const char* k : keys) {
        const int v = int_of(j, k, INT_MIN);
        if (v != INT_MIN)
            return v;
    }
    return fallback;
}

std::string text_of_any(const json& j, std::initializer_list<const char*> keys)
{
    for (const char* k : keys) {
        std::string v = text_of(j, k);
        if (!v.empty())
            return v;
    }
    return {};
}

std::string material_of(const std::string& s)
{
    std::string m = boost::to_upper_copy(boost::trim_copy(s));
    if (m == "NONE" || m == "?" || m == "-")
        return {};
    return m;
}

std::string hex2(int v)
{
    char buf[3];
    std::snprintf(buf, sizeof(buf), "%02x", std::clamp(v, 0, 255));
    return buf;
}

std::string colour_of_json(const json& j)
{
    if (j.is_string())
        return colour_of(j.get<std::string>());
    if (j.is_array() && j.size() >= 3) {
        std::string out = "#";
        for (size_t i = 0; i < 3; ++i) {
            if (!j[i].is_number())
                return {};
            const double d = j[i].get<double>();
            if (d < 0 || d > 255)
                return {};
            out += hex2(int(d + 0.5));
        }
        return out;
    }
    return {};
}

std::string colour_field(const json& j)
{
    if (!j.is_object())
        return {};
    for (const char* k : { "color", "colour", "color_hex" }) {
        auto it = j.find(k);
        if (it != j.end()) {
            std::string c = colour_of_json(*it);
            if (!c.empty())
                return c;
        }
    }
    return {};
}

// A JSON array, or the values of a string-keyed object ({"0": ..., "1": ...}), each paired with the index it stands
// at (the array position, or the key).
std::vector<std::pair<int, const json*>> indexed_items(const json& j)
{
    std::vector<std::pair<int, const json*>> out;
    if (j.is_array()) {
        for (size_t i = 0; i < j.size(); ++i)
            out.emplace_back(int(i), &j[i]);
    } else if (j.is_object()) {
        for (auto it = j.begin(); it != j.end(); ++it) {
            char*      end = nullptr;
            const long v   = std::strtol(it.key().c_str(), &end, 10);
            if (!it.key().empty() && end != nullptr && *end == '\0')
                out.emplace_back(int(v), &it.value());
        }
    }
    return out;
}

const json* member(const json& j, const char* key)
{
    if (!j.is_object())
        return nullptr;
    auto it = j.find(key);
    return it == j.end() ? nullptr : &*it;
}

ToolSlot::Source source_of(const std::string& s)
{
    const std::string v = boost::to_lower_copy(s);
    if (v == "rfid")
        return ToolSlot::Source::Rfid;
    if (v == "override" || v == "manual" || v == "user")
        return ToolSlot::Source::Override;
    if (v == "derived")
        return ToolSlot::Source::Derived;
    return ToolSlot::Source::None;
}

bool is_empty_status(const std::string& s)
{
    const std::string v = boost::to_lower_copy(s);
    return v == "empty" || v == "no_spool" || v == "none";
}

ToolSlot* changer_row(std::vector<ToolSlot>& tools, int ace, int slot)
{
    const int t = tool_for_slot(ace, slot);
    return t < 0 ? nullptr : &tools[size_t(t)];
}

// A hand-fed or side-feeder head, from {head|idx|index, material, color}.
void take_head(std::vector<ToolSlot>& tools, const json& e, int fallback_head)
{
    const int head = e.is_number_integer() ? e.get<int>() : int_of_any(e, { "head", "idx", "index" }, fallback_head);
    if (head < 0 || head >= HEAD_COUNT)
        return;
    ToolSlot&         row      = tools[size_t(head)];
    const std::string material = material_of(text_of_any(e, { "material", "type" }));
    const std::string colour   = colour_field(e);
    if (material.empty() && colour.empty())
        return; // a feeder head the printer names without saying what it holds
    if (!row.loaded) {
        row.loaded = true;
        row.source = ToolSlot::Source::HandFed;
    }
    if (row.material.empty())
        row.material = material;
    if (row.colour.empty())
        row.colour = colour;
    if (row.brand.empty())
        row.brand = text_of(e, "brand");
}

int head_index_of(const json& e, int fallback_head)
{
    return e.is_number_integer() ? e.get<int>() : int_of_any(e, { "head", "idx", "index" }, fallback_head);
}

Loadout::Head* head_info(Loadout& out, int head)
{
    return (head >= 0 && size_t(head) < out.heads.size()) ? &out.heads[size_t(head)] : nullptr;
}

// A number field; `fallback` for anything else.
double number_of(const json& j, const char* key, double fallback)
{
    const json* v = member(j, key);
    return v != nullptr && v->is_number() ? v->get<double>() : fallback;
}

// What head `head` holds now, from a record naming ace_index (or ace) and slot. Anything else is left alone.
void take_head_source(Loadout& out, int head, const json& e)
{
    Loadout::Head* info = head_info(out, head);
    if (info == nullptr || !e.is_object())
        return;
    const int a  = int_of_any(e, { "ace_index", "ace" }, -1);
    const int sl = int_of_any(e, { "slot", "slot_index" }, -1);
    if (tool_for_slot(a, sl) >= 0) {
        info->loaded_ace  = a;
        info->loaded_slot = sl;
    }
}

// A unit's dryer as the printer words it: "dryer" (LOADOUT_API) or "dryer_status" (the engine's status object), a
// string, a {state|status} record, or a running flag. Empty when off or not reported.
std::string dryer_of(const json& unit)
{
    const char* key = member(unit, "dryer") != nullptr ? "dryer" : "dryer_status";
    const json* d   = member(unit, key);
    if (d == nullptr)
        return {};
    if (d->is_string()) {
        const std::string t = text_of(unit, key);
        const std::string l = boost::to_lower_copy(t);
        return (l == "off" || l == "idle" || l == "stop" || l == "stopped") ? std::string() : t;
    }
    if (d->is_boolean())
        return d->get<bool>() ? std::string("on") : std::string();
    if (d->is_object()) {
        std::string s = text_of_any(*d, { "state", "status" });
        if (s.empty()) {
            const json* on = member(*d, "active");
            if (on == nullptr)
                on = member(*d, "running");
            if (on != nullptr && on->is_boolean() && on->get<bool>())
                s = "on";
        }
        const std::string l = boost::to_lower_copy(s);
        return (l == "off" || l == "idle" || l == "stop" || l == "stopped") ? std::string() : s;
    }
    return {};
}

} // namespace

int tool_for_slot(int ace, int slot)
{
    if (ace < 0 || ace >= ACE_COUNT || slot < 0 || slot >= SLOTS_PER_ACE)
        return -1;
    return HEAD_COUNT + ace * SLOTS_PER_ACE + slot;
}

std::string version_url(const std::string& origin) { return origin + VERSION_PATH; }
std::string livedata_url(const std::string& origin) { return origin + LIVEDATA_PATH; }
std::string state_url(const std::string& origin) { return origin + STATE_PATH; }

std::string colour_of(const std::string& text_in)
{
    std::string text = boost::trim_copy(text_in);
    if (!text.empty() && text.front() == '[') {
        const json j = json::parse(text, nullptr, false);
        return j.is_discarded() ? std::string() : colour_of_json(j);
    }
    if (!text.empty() && text.front() == '#')
        text.erase(0, 1);
    if (!std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }))
        return {};
    if (text.size() == 3)
        text = { text[0], text[0], text[1], text[1], text[2], text[2] };
    else if (text.size() == 8)
        text.resize(6);
    if (text.size() != 6)
        return {};
    return "#" + boost::to_lower_copy(text);
}

std::vector<ToolSlot> empty_tools()
{
    std::vector<ToolSlot> tools(static_cast<size_t>(TOOL_COUNT));
    for (int t = 0; t < TOOL_COUNT; ++t) {
        ToolSlot& r = tools[size_t(t)];
        r.tool      = t;
        if (t < HEAD_COUNT) {
            r.kind = ToolSlot::Kind::Head;
            r.head = t;
        } else {
            r.kind = ToolSlot::Kind::ChangerSlot;
            r.ace  = (t - HEAD_COUNT) / SLOTS_PER_ACE;
            r.slot = (t - HEAD_COUNT) % SLOTS_PER_ACE;
        }
    }
    return tools;
}

int Loadout::reliable_count() const
{
    return int(std::count_if(tools.begin(), tools.end(), [](const ToolSlot& t) { return t.reliable(); }));
}

int Loadout::hint_count() const
{
    return int(std::count_if(tools.begin(), tools.end(), [](const ToolSlot& t) { return t.hint(); }));
}

int Loadout::highest_loaded(bool with_hints) const
{
    for (int t = int(tools.size()) - 1; t >= 0; --t)
        if (tools[size_t(t)].reliable() || (with_hints && tools[size_t(t)].hint()))
            return t;
    return -1;
}

std::string version_of(const std::string& body)
{
    const std::string trimmed = boost::trim_copy(body);
    if (trimmed.empty())
        return {};
    const json j = json::parse(trimmed, nullptr, false);
    std::string v;
    if (j.is_discarded()) {
        if (trimmed.front() == '<')
            return {}; // an HTML page
        v = trimmed;
    } else if (j.is_string()) {
        v = j.get<std::string>();
    } else if (j.is_number()) {
        v = trimmed; // "1.90" as written, not as the number it parses to
    } else if (j.is_object()) {
        v = text_of_any(j, { "version", "multiace", "multiace_version" });
    }
    boost::trim(v);
    if (v.size() > 40 || v.find_first_of("\r\n<") != std::string::npos)
        return {};
    return v;
}

bool parse_loadout(const std::string& livedata_body, const std::string& state_body, Loadout& out)
{
    out       = Loadout();
    out.tools = empty_tools();
    out.units.assign(size_t(ACE_COUNT), Loadout::Unit());
    out.heads.assign(size_t(HEAD_COUNT), Loadout::Head());

    const json live = json::parse(livedata_body, nullptr, false);
    if (live.is_discarded() || !live.is_object())
        return false;

    const json  no_ctx;
    const json* ctx_ptr = member(live, "head_ctx");
    const json& ctx     = ctx_ptr != nullptr && ctx_ptr->is_object() ? *ctx_ptr : no_ctx;
    out.mode            = boost::to_lower_copy(text_of(ctx, "mode"));

    if (const json* c = member(ctx, "connected_aces"); c != nullptr && c->is_array()) {
        out.connected_known = true;
        for (const json& a : *c)
            if (a.is_number_integer())
                out.connected_aces.push_back(a.get<int>());
    }
    if (const json* n = member(ctx, "head_nozzles")) {
        for (const auto& [head, value] : indexed_items(*n)) {
            if (head < 0 || head >= HEAD_COUNT || !value->is_number())
                continue;
            if (out.head_nozzles.size() <= size_t(head))
                out.head_nozzles.resize(size_t(head) + 1, 0.);
            out.head_nozzles[size_t(head)] = value->get<double>();
        }
    }

    // Changer slots whose identity is known.
    if (const json* slots = member(live, "live_slots"); slots != nullptr && slots->is_array()) {
        for (const json& s : *slots) {
            ToolSlot* row = changer_row(out.tools, int_of(s, "ace", -1), int_of(s, "slot", -1));
            if (row == nullptr || row->loaded)
                continue; // out of range, or a duplicate (the first one stands)
            row->loaded   = true;
            row->source   = ToolSlot::Source::Known;
            row->material = material_of(text_of_any(s, { "material", "type" }));
            row->colour   = colour_field(s);
            row->brand    = text_of(s, "brand");
        }
    }
    // Heads with a spool of their own: hand-fed (multi mode) and side-feeder heads (head mode).
    if (const json* manual = member(ctx, "manual_heads"))
        for (const auto& [i, e] : indexed_items(*manual)) {
            take_head(out.tools, *e, manual->is_object() ? i : -1);
            if (Loadout::Head* h = head_info(out, head_index_of(*e, manual->is_object() ? i : -1)))
                h->manual = true;
        }
    if (const json* feeders = member(ctx, "feeders"))
        for (const auto& [i, e] : indexed_items(*feeders)) {
            take_head(out.tools, *e, feeders->is_object() ? i : -1);
            if (Loadout::Head* h = head_info(out, head_index_of(*e, feeders->is_object() ? i : -1)))
                h->feeder = true;
        }
    // Head mode wiring: head -> unit (not the reverse).
    if (const json* ha = member(ctx, "head_ace"))
        for (const auto& [head, value] : indexed_items(*ha))
            if (Loadout::Head* h = head_info(out, head); h != nullptr && value->is_number_integer()) {
                const int ace = value->get<int>();
                h->ace        = (ace >= 0 && ace < ACE_COUNT) ? ace : -1;
            }

    // The dashboard state: how each identity was established, brands, and the hints.
    if (!state_body.empty()) {
        const json st = json::parse(state_body, nullptr, false);
        if (!st.is_discarded() && st.is_object()) {
            out.state_read          = true;
            out.display_index_base = std::clamp(int_of(st, "display_index_base", 1), 0, 1);
            if (out.mode.empty())
                out.mode = boost::to_lower_copy(text_of(st, "mode"));

            if (const json* aces = member(st, "aces")) {
                for (const auto& [pos, a] : indexed_items(*aces)) {
                    const int ace = int_of_any(*a, { "idx", "index" }, pos);
                    if (ace < 0 || ace >= ACE_COUNT)
                        continue;
                    const json* conn = member(*a, "connected");
                    Loadout::Unit& unit = out.units[size_t(ace)];
                    unit.listed         = true;
                    if (conn != nullptr && conn->is_boolean())
                        unit.connected = conn->get<bool>() ? 1 : 0;
                    unit.protocol    = text_of(*a, "protocol");
                    unit.humidity    = number_of(*a, "humidity", -1.);
                    unit.temperature = number_of(*a, "temp", -1.);
                    unit.dryer       = dryer_of(*a);
                    unit.name        = text_of(*a, "unit_name");
                    const bool  unit_off =
                        (conn != nullptr && conn->is_boolean() && !conn->get<bool>()) ||
                        (out.connected_known && std::find(out.connected_aces.begin(), out.connected_aces.end(), ace) == out.connected_aces.end());
                    const json* slots = member(*a, "slots");
                    if (slots == nullptr)
                        continue;
                    for (const auto& [spos, s] : indexed_items(*slots)) {
                        ToolSlot* row = changer_row(out.tools, ace, int_of_any(*s, { "idx", "index", "slot" }, spos));
                        if (row == nullptr)
                            continue;
                        const ToolSlot::Source src    = source_of(text_of(*s, "source"));
                        const std::string      status = text_of_any(*s, { "state", "status" });
                        row->status                   = boost::to_lower_copy(status);
                        if (row->loaded) {
                            // A known slot: say how it is known, and fill what livedata does not carry.
                            if (src == ToolSlot::Source::Rfid || src == ToolSlot::Source::Override)
                                row->source = src;
                            if (row->brand.empty())
                                row->brand = text_of(*s, "brand");
                            if (row->subtype.empty())
                                row->subtype = text_of(*s, "subtype");
                            if (row->material.empty())
                                row->material = material_of(text_of_any(*s, { "material", "type" }));
                            if (row->colour.empty())
                                row->colour = colour_field(*s);
                            continue;
                        }
                        if (is_empty_status(status)) {
                            row->empty_reported = true;
                            continue;
                        }
                        if (unit_off)
                            continue;
                        const std::string material = material_of(text_of_any(*s, { "material", "type" }));
                        if (material.empty())
                            continue; // nothing to show: a spool with no label
                        row->loaded   = true;
                        // RFID and set-by-hand identities are trustworthy even when livedata left them out; anything
                        // else (derived, or no source at all) is a hint.
                        row->source   = (src == ToolSlot::Source::Rfid || src == ToolSlot::Source::Override) ? src :
                                                                                                             ToolSlot::Source::Derived;
                        row->material = material;
                        row->colour   = colour_field(*s);
                        row->brand    = text_of(*s, "brand");
                        row->subtype  = text_of(*s, "subtype");
                    }
                }
            }
            // What each head holds, as the engine's status object words it: head_source {"0": {ace_index, slot} | null}.
            if (const json* hs = member(st, "head_source"))
                for (const auto& [head, e] : indexed_items(*hs))
                    take_head_source(out, head, *e);
            // Side-feeder heads as the dashboard lists them.
            if (const json* heads = member(st, "toolheads")) {
                for (const auto& [pos, h] : indexed_items(*heads)) {
                    const json* feeder = member(*h, "feeder");
                    const json* manual = member(*h, "manual");
                    const bool  own    = (feeder != nullptr && feeder->is_boolean() && feeder->get<bool>()) ||
                                     (manual != nullptr && manual->is_boolean() && manual->get<bool>());
                    const int   head   = int_of_any(*h, { "idx", "index", "head" }, pos);
                    if (own)
                        take_head(out.tools, *h, head);
                    // What the head holds now (Device tab only). LOADOUT_API lists toolheads[] without naming its
                    // keys: read the engine status object's names (head_source: ace_index, slot) and the plain ones.
                    take_head_source(out, head, *h);
                    if (const json* src = member(*h, "source"); src != nullptr && src->is_object())
                        take_head_source(out, head, *src);
                }
            }
        }
    }
    return true;
}

ReadResult read_loadout(const std::string& origin, const Transport& transport, const std::function<bool()>& cancelled)
{
    ReadResult r;
    auto       get = [&](const std::string& url) {
        Request req;
        req.method = Request::Method::Get;
        req.url    = url;
        return transport(req, UploadProgressFn());
    };
    auto stop = [&]() { return cancelled && cancelled(); };

    if (stop()) {
        r.outcome = ReadOutcome::Cancelled;
        return r;
    }
    const Reply version = get(version_url(origin));
    if (version.cancelled || stop()) {
        r.outcome = ReadOutcome::Cancelled;
        return r;
    }
    if (version.status == 0) {
        r.outcome = ReadOutcome::NetworkError;
        r.error   = version.error;
        return r;
    }
    if (version.status >= 200 && version.status < 300) {
        r.version_answered = true;
        r.loadout.version  = version_of(version.body);
    }

    const Reply live = get(livedata_url(origin));
    if (live.cancelled || stop()) {
        r.outcome = ReadOutcome::Cancelled;
        return r;
    }
    r.status = live.status;
    if (live.status == 0) {
        r.outcome = ReadOutcome::NetworkError;
        r.error   = live.error;
        return r;
    }
    if (live.status == 404) {
        r.outcome = ReadOutcome::NoLoadout;
        r.detail  = detail_of(live.body);
        return r;
    }
    if (live.status < 200 || live.status >= 300) {
        r.outcome = ReadOutcome::HttpError;
        r.detail  = detail_of(live.body);
        return r;
    }

    // The dashboard state is optional: without it the sync shows the known slots and no hints.
    std::string state_body;
    {
        const Reply st = get(state_url(origin));
        if (st.cancelled || stop()) {
            r.outcome = ReadOutcome::Cancelled;
            return r;
        }
        if (st.status >= 200 && st.status < 300)
            state_body = st.body;
    }

    const std::string version_text = r.loadout.version;
    if (!parse_loadout(live.body, state_body, r.loadout)) {
        r.outcome = ReadOutcome::BadReply;
        return r;
    }
    r.loadout.version = version_text;
    r.outcome         = r.loadout.mode == "normal" ? ReadOutcome::NormalMode : ReadOutcome::Ok;
    return r;
}

std::string preset_query_name(const ToolSlot& slot)
{
    if (slot.material.empty())
        return {};
    std::string name = (slot.brand.empty() ? std::string("Generic") : slot.brand) + " " + slot.material;
    if (!slot.subtype.empty() && !boost::iequals(slot.subtype, "basic") && !boost::iequals(slot.subtype, "standard"))
        name += " " + slot.subtype;
    return name;
}

FilamentSyncMatch::Match match_slot_preset(const std::vector<FilamentSyncMatch::Candidate>& candidates, const ToolSlot& slot)
{
    const std::string name = preset_query_name(slot);
    if (name.empty())
        return {};
    FilamentSyncMatch::Match m = FilamentSyncMatch::match_preset(candidates, name, slot.material, slot.brand, slot.colour);
    if (m.index < 0 && !slot.subtype.empty()) {
        // "Brand PLA Silk" with no preset of that name and no colour to pick by: try the plain material.
        ToolSlot plain = slot;
        plain.subtype.clear();
        m = FilamentSyncMatch::match_preset(candidates, preset_query_name(plain), slot.material, slot.brand, slot.colour);
    }
    return m;
}

std::vector<bool> default_take(const Loadout& loadout)
{
    std::vector<bool> take(loadout.tools.size(), false);
    for (size_t t = 0; t < loadout.tools.size(); ++t)
        take[t] = loadout.tools[t].reliable();
    return take;
}

ApplyPlan plan_apply(const Loadout& loadout, const std::vector<bool>& take, size_t current_count, bool may_shrink,
                     const std::vector<FilamentSyncMatch::Candidate>& candidates)
{
    ApplyPlan plan;
    int       highest = -1;
    for (size_t t = 0; t < loadout.tools.size() && t < size_t(TOOL_COUNT); ++t) {
        const ToolSlot& row = loadout.tools[t];
        if (!row.loaded || t >= take.size() || !take[t])
            continue;
        FilamentChange c;
        c.index  = t;
        c.colour = row.colour;
        c.preset = match_slot_preset(candidates, row).index;
        plan.changes.push_back(std::move(c));
        highest = int(t);
    }
    const size_t wanted = highest < 0 ? current_count : size_t(highest) + 1;
    plan.filament_count = (may_shrink || wanted > current_count) ? wanted : current_count;
    plan.filament_count = std::clamp<size_t>(plan.filament_count, 1, size_t(TOOL_COUNT));
    // A project with more filaments than the profile has tools keeps them (the slice refuses it, with its own message).
    if (!may_shrink && current_count > plan.filament_count)
        plan.filament_count = current_count;
    return plan;
}

} // namespace MultiAce
} // namespace Slic3r
