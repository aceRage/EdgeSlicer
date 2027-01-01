#include "WorkListCompat.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <set>

namespace Slic3r {
namespace WorkList {

using json = nlohmann::json;

// ---- small readers (own names: the unity build joins this file with WorkList.cpp) -------------------

static std::string wlc_str(const json& j, const char* key)
{
    if (!j.is_object()) return std::string();
    auto it = j.find(key);
    if (it == j.end()) return std::string();
    if (it->is_string()) return it->get<std::string>();
    if (it->is_number_integer()) return std::to_string(it->get<long long>());
    return std::string();
}

static bool wlc_bool(const json& j, const char* key, bool def)
{
    if (!j.is_object()) return def;
    auto it = j.find(key);
    return it != j.end() && it->is_boolean() ? it->get<bool>() : def;
}

static bool wlc_stale(const json& row) { return row.contains("stale") && !(row["stale"].is_boolean() && !row["stale"].get<bool>()); }

static std::string wlc_mm(double d)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", d);
    std::string s = buf;
    while (s.size() > 3 && s.back() == '0') s.pop_back(); // 0.40 -> 0.4, 0.25 stays
    return s + " mm";
}

static std::string wlc_mm_list(const std::vector<double>& v)
{
    std::string out;
    std::set<long> seen;
    for (double d : v) {
        const long k = std::lround(d * 100);
        if (!seen.insert(k).second) continue;
        if (!out.empty()) out += ", ";
        out += wlc_mm(d);
    }
    return out;
}

// ---- keys ---------------------------------------------------------------------------------------------

std::string type_key(const std::string& type)
{
    std::string out;
    for (unsigned char c : type) {
        if (std::isspace(c) || c == '-' || c == '_') continue;
        out += (char) std::toupper(c);
    }
    // A Bambu tray shows support filament as "Sup.PLA" / "Sup.PA" (AmsTray::get_display_filament_type);
    // the slice says "PLA-S" / "PA-S".
    if (out.compare(0, 4, "SUP.") == 0) out = out.substr(4) + "S";
    return out;
}

std::string colour_key(const std::string& colour)
{
    std::string s = colour;
    while (!s.empty() && std::isspace((unsigned char) s.back())) s.pop_back();
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char) s[b])) ++b;
    s = s.substr(b);
    if (!s.empty() && s[0] == '#') s = s.substr(1);
    if (s.size() != 6 && s.size() != 8) return std::string();
    for (char c : s)
        if (!std::isxdigit((unsigned char) c)) return std::string();
    std::string out = "#";
    for (size_t i = 0; i < 6; ++i) out += (char) std::toupper((unsigned char) s[i]);
    return out;
}

static double wlc_colour_distance(const std::string& a, const std::string& b)
{
    auto ch = [](const std::string& k, size_t i) { return (double) std::stoi(k.substr(1 + 2 * i, 2), nullptr, 16); };
    double sum = 0;
    for (size_t i = 0; i < 3; ++i) {
        const double d = ch(a, i) - ch(b, i);
        sum += d * d;
    }
    return std::sqrt(sum);
}

static constexpr double WLC_CLOSE_COLOUR = 80.0; // RGB distance (of 441) "closest" still calls the same colour

ColourPolicy colour_policy(const Job& j)
{
    const std::string p = j.options.is_object() ? wlc_str(j.options, "colour_match") : std::string();
    if (p == "ignore") return ColourPolicy::Ignore;
    if (p == "closest") return ColourPolicy::Closest;
    return ColourPolicy::Exact;
}

std::vector<Filament> used_filaments(const Job& j, bool* known)
{
    std::vector<Filament> out;
    for (const Filament& f : j.filaments)
        if (f.grams > 0) out.push_back(f);
    if (!out.empty() || j.filaments.size() <= 1) {
        if (out.empty()) out = j.filaments;
        if (known) *known = !out.empty();
        return out;
    }
    if (known) *known = false;
    return j.filaments;
}

void override_mapping(Job& j, const json& body)
{
    if (!body.is_object()) return;
    // The sheet's own checks judge the slot the person picked (a type that differs is its warning, an
    // empty toolhead its refusal, and the send checks again); the job's stored fixed mapping no longer
    // applies, so the check goes back to "some loaded slot has the type".
    for (const char* key : { "ams_mapping", "mapping" })
        if (body.contains(key) && body[key].is_string()) j.mapping = json("auto");
}

// ---- loaded slots ---------------------------------------------------------------------------------------

Loaded loaded_from_row(const json& row)
{
    Loaded l;
    if (!row.is_object()) return l;
    if (row.contains("toolheads") && row["toolheads"].is_array() && !row["toolheads"].empty()) {
        l.known = true;
        l.kind  = "toolheads";
        int i   = 0;
        for (const json& t : row["toolheads"]) {
            Slot s;
            s.label  = "T" + std::to_string(i + 1);
            s.wire   = std::to_string(i);
            s.loaded = wlc_bool(t, "loaded", false);
            s.type   = s.loaded ? wlc_str(t, "type") : std::string();
            s.colour = s.loaded ? colour_key(wlc_str(t, "color")) : std::string();
            if (t.is_object() && t.contains("nozzle") && t["nozzle"].is_number()) {
                const double d = t["nozzle"].get<double>();
                if (std::isfinite(d) && d > 0 && d < 5) s.nozzle = d;
            }
            s.flow = wlc_str(t, "flow");
            l.slots.push_back(s);
            ++i;
        }
        return l;
    }
    const bool has_ams = row.contains("ams") && row["ams"].is_array() && !row["ams"].empty();
    const bool has_ext = row.contains("ext_spools") && row["ext_spools"].is_array() && !row["ext_spools"].empty();
    // A Bambu printer with an AMS that has not reported it yet: nothing to compare with.
    if (!has_ams && wlc_bool(row, "has_ams", false)) return l;
    // PR 8b: a Bambu row that says no full report (AMS / spools) has come in on its session yet: the
    // slots it lists are what an earlier session left, not what is loaded now.
    if (wlc_str(row, "kind") == "bambu" && row.contains("full_report") && !wlc_bool(row, "full_report", false)) return l;
    if (!has_ams && !has_ext) return l;
    l.known = true;
    int unit_no = 0, position = 0;
    if (has_ams)
        for (const json& u : row["ams"]) {
            if (!u.is_object()) continue;
            ++unit_no;
            const bool  canvas = wlc_str(u, "type") == "canvas";
            l.kind             = canvas ? "canvas" : "ams";
            std::string name   = wlc_str(u, "name");
            if (name.empty()) name = (canvas ? "CANVAS " : "AMS ") + std::to_string(unit_no);
            const std::string uid = wlc_str(u, "id");
            if (!u.contains("trays") || !u["trays"].is_array()) continue;
            for (const json& t : u["trays"]) {
                Slot s;
                const std::string tid = wlc_str(t, "id");
                int               tn  = 0;
                try { tn = std::stoi(tid); } catch (...) { tn = 0; }
                s.label  = name + " slot " + std::to_string(tn + 1);
                s.wire   = canvas ? std::to_string(position) : uid + "-" + tid;
                s.loaded = wlc_bool(t, "exists", false);
                s.type   = s.loaded ? wlc_str(t, "type") : std::string();
                s.colour = s.loaded ? colour_key(wlc_str(t, "color")) : std::string();
                l.slots.push_back(s);
                ++position;
            }
        }
    if (l.kind.empty()) l.kind = "ams";
    if (has_ext)
        for (const json& t : row["ext_spools"]) {
            if (!t.is_object()) continue;
            Slot s;
            const std::string side = wlc_str(t, "side");
            s.label  = std::string("External spool") + (side.empty() ? "" : " (" + side + ")");
            s.wire   = wlc_str(t, "ams_id") + "-0";
            s.loaded = wlc_bool(t, "exists", false);
            s.type   = s.loaded ? wlc_str(t, "type") : std::string();
            s.colour = s.loaded ? colour_key(wlc_str(t, "color")) : std::string();
            l.slots.push_back(s);
        }
    return l;
}

// ---- the checks ------------------------------------------------------------------------------------------

static std::string wlc_filament_words(const Filament& f)
{
    std::string s = f.type.empty() ? std::string("filament") : f.type;
    const std::string c = colour_key(f.colour);
    if (!c.empty()) s += " " + c;
    return s + " (filament " + std::to_string(f.index + 1) + ")";
}

// "0.6 mm", "High Flow", "0.6 mm High Flow": the nozzle a filament needs or a toolhead has.
static std::string wlc_nozzle_words(double d, const std::string& flow)
{
    std::string s = d > 0 ? wlc_mm(d) : std::string();
    if (flow == "high_flow") s += std::string(s.empty() ? "" : " ") + "High Flow";
    return s;
}

static std::string wlc_loaded_words(const Loaded& l, bool nozzles = false)
{
    std::string out;
    for (const Slot& s : l.slots) {
        if (!s.loaded) continue;
        if (!out.empty()) out += ", ";
        out += s.label + " " + (s.type.empty() ? std::string("(not identified)") : s.type);
        if (!s.colour.empty()) out += " " + s.colour;
        const std::string n = nozzles ? wlc_nozzle_words(s.nozzle, s.flow) : std::string();
        if (!n.empty()) out += " (" + n + ")";
    }
    return out.empty() ? std::string("nothing loaded") : out;
}

static bool wlc_colour_ok(ColourPolicy policy, const std::string& want, const std::string& have)
{
    if (policy == ColourPolicy::Ignore) return true;
    if (want.empty() || have.empty()) return false;
    if (policy == ColourPolicy::Exact) return want == have;
    return wlc_colour_distance(want, have) <= WLC_CLOSE_COLOUR;
}

// The fixed mapping's wire for filament `index` ("" = none / automatic for it).
static std::string wlc_fixed_target(const Job& j, const Loaded& l, int index)
{
    if (!j.mapping.is_object()) return std::string();
    const std::string kind = wlc_str(j.mapping, "kind"), wire = wlc_str(j.mapping, "wire");
    // A mapping made for another kind of printer says nothing about this one.
    if ((kind == "ams") != (l.kind == "ams")) return std::string();
    // A CANVAS position counts the printer's own slot list, which the row may order differently.
    if (l.kind == "canvas") return std::string();
    if (kind != "ams" && kind != "slots") return std::string();
    size_t pos = 0;
    while (pos < wire.size()) {
        const size_t      comma = wire.find(',', pos);
        const std::string item  = wire.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos                     = comma == std::string::npos ? wire.size() : comma + 1;
        const size_t colon      = item.find(':');
        if (colon == std::string::npos) continue;
        int f = -1;
        try { f = std::stoi(item.substr(0, colon)); } catch (...) { continue; }
        if (f != index) continue;
        const std::string t = item.substr(colon + 1);
        if (t.empty() || t[0] == '-') return std::string(); // "-1": none
        return t;
    }
    return std::string();
}

double wanted_nozzle(const Job& j, const Filament& f)
{
    if (f.nozzle > 0) return f.nozzle;
    if (j.nozzles.empty()) return 0;
    for (double d : j.nozzles)
        if (std::fabs(d - j.nozzles.front()) >= 0.01) return 0; // which tool it prints from is not known
    return j.nozzles.front();
}

// Whether filament `f` can print from slot `s` of a U1, by the send's own rule (SnapmakerLan::nozzle_misfit:
// another diameter, or a High Flow slice on a Standard nozzle, never prints; a Standard slice may use
// either). NotChecked when the file or the printer leaves something open. Slots of any other printer: Ok.
static Check wlc_nozzle_fit(const Job& j, const Filament& f, const Loaded& l, const Slot& s)
{
    if (l.kind != "toolheads") return Check::Ok;
    const double want = wanted_nozzle(j, f);
    if (want > 0 && s.nozzle > 0 && std::fabs(want - s.nozzle) >= 0.01) return Check::Mismatch;
    const bool head_standard = !s.flow.empty() && s.flow != "high_flow";
    if (f.flow == "high_flow" && head_standard) return Check::Mismatch;
    if (want <= 0 || s.nozzle <= 0) return Check::NotChecked;
    if (f.flow == "high_flow" && s.flow.empty()) return Check::NotChecked;
    if (f.flow.empty() && head_standard) return Check::NotChecked;
    return Check::Ok;
}

static Need wlc_need(const Job& j, const Filament& f, const Loaded& l, ColourPolicy policy)
{
    Need n;
    n.index  = f.index;
    n.type   = f.type;
    n.colour = colour_key(f.colour);
    const std::string want = type_key(f.type);
    const std::string fixed = wlc_fixed_target(j, l, f.index);
    if (!fixed.empty()) {
        const Slot* s = nullptr;
        for (const Slot& x : l.slots)
            if (x.wire == fixed) s = &x;
        if (!s) { n.verdict = "slot_missing"; n.slot = fixed; return n; }
        n.slot = s->label;
        if (!s->loaded) { n.verdict = "slot_empty"; return n; }
        n.nozzle = wlc_nozzle_fit(j, f, l, *s);
        if (n.nozzle == Check::Mismatch) { n.verdict = "slot_nozzle"; return n; }
        if (want.empty() || s->type.empty()) { n.verdict = "type_unknown"; return n; }
        if (type_key(s->type) != want) { n.verdict = "slot_changed"; return n; }
        if (policy == ColourPolicy::Ignore) n.verdict = "ok";
        else if (n.colour.empty() || s->colour.empty()) n.verdict = "colour_unknown";
        else n.verdict = wlc_colour_ok(policy, n.colour, s->colour) ? "ok" : "colour_differs";
        return n;
    }
    if (want.empty()) { n.verdict = "type_unknown"; return n; }
    // The best slot of its type on a nozzle that fits: the right colour first (then a colour that is not
    // known, then another one), a nozzle that was checked before one that was not, else slot order.
    const Slot* best = nullptr;
    int         best_rank = 0;
    bool        unidentified = false, loaded = false, fits = false, type_misfit = false;
    for (const Slot& s : l.slots) {
        if (!s.loaded) continue;
        loaded          = true;
        const Check fit = wlc_nozzle_fit(j, f, l, s);
        if (fit == Check::Mismatch) {
            type_misfit |= type_key(s.type) == want;
            continue;
        }
        fits = true;
        if (s.type.empty()) { unidentified = true; continue; }
        if (type_key(s.type) != want) continue;
        int rank = 4;
        if (policy == ColourPolicy::Ignore || (!n.colour.empty() && !s.colour.empty() && wlc_colour_ok(policy, n.colour, s.colour))) rank = 0;
        else if (n.colour.empty() || s.colour.empty()) rank = 2;
        rank += fit == Check::Ok ? 0 : 1;
        if (!best || rank < best_rank) {
            best      = &s;
            best_rank = rank;
            n.nozzle  = fit;
        }
    }
    if (!best) {
        if (loaded && (!fits || (type_misfit && !unidentified))) {
            n.verdict = "no_nozzle";
            n.nozzle  = Check::Mismatch;
        } else
            n.verdict = unidentified ? "type_unknown" : "no_type";
        return n;
    }
    n.verdict = best_rank < 2 ? "ok" : best_rank < 4 ? "colour_unknown" : "colour_differs";
    n.slot    = best->label;
    return n;
}

Report check_job(const Job& j, const Printer& p, const Loaded& l, const std::string& name_in)
{
    Report            r;
    const std::string name = name_in.empty() ? p.id : name_in;
    // The model (D8): the file's, or the pool's when the file does not say.
    const std::string jm = j.model.empty() ? j.target_model : j.model;
    if (jm.empty() || p.model.empty()) r.model = Check::NotChecked;
    else r.model = model_matches(jm, p.model) ? Check::Ok : Check::Mismatch;
    if (r.model == Check::Mismatch) {
        r.block = Block::ModelMismatch;
        r.state = "mismatch";
        r.text  = "This file was sliced for " + jm + ", and " + name + " is " + (p.model.empty() ? std::string("another model") : "a " + p.model) + ".";
        r.nozzle = r.filament = Check::NotChecked;
        return r;
    }
    if (r.model == Check::NotChecked)
        r.notes.push_back(jm.empty() ? "Model not checked: the file does not say which printer it was sliced for."
                                     : "Model not checked: " + name + " does not say which model it is.");
    // Nothing a row says counts unless somebody is watching the printer right now.
    if (!p.online || !p.watched) {
        r.nozzle = r.filament = Check::NotChecked;
        r.colour              = Check::Ok;
        r.state               = "unknown";
        r.text = !p.online ? "Can't check the nozzle and filament: " + name + " is offline."
                           : "Can't check the nozzle and filament: " + name + "'s status is not known right now.";
        return r;
    }

    const ColourPolicy policy = colour_policy(j);
    bool               usage_known = false;
    const std::vector<Filament> used = used_filaments(j, &usage_known);
    // A U1: each filament goes to a toolhead the mapping picks, so each is checked against the nozzle of
    // that toolhead (wlc_need); the two lists are not compared position by position.
    const bool by_toolhead = l.known && l.kind == "toolheads";
    std::vector<Need> needs;
    if (l.known && usage_known && !j.filaments.empty())
        for (const Filament& f : used) needs.push_back(wlc_need(j, f, l, policy));

    // The nozzle(s).
    if (!by_toolhead) r.nozzle = nozzle_check(j.nozzles, p.nozzles, p.nozzles_unordered);
    else if (needs.empty()) {
        // Which filaments print is not known: only a size no toolhead has is certain.
        r.nozzle = nozzle_check(j.nozzles, p.nozzles, true) == Check::Mismatch && wanted_nozzle(j, Filament()) > 0 ? Check::Mismatch
                                                                                                                   : Check::NotChecked;
        if (r.nozzle != Check::Mismatch && nozzle_check(j.nozzles, p.nozzles, false) == Check::Ok) r.nozzle = Check::Ok;
    } else {
        r.nozzle = p.nozzles.empty() ? Check::NotChecked : Check::Ok;
        for (const Need& n : needs)
            if (n.nozzle == Check::NotChecked && r.nozzle == Check::Ok) r.nozzle = Check::NotChecked;
        for (size_t i = 0; i < needs.size(); ++i)
            if (needs[i].verdict == "no_nozzle" && r.nozzle != Check::Mismatch) {
                const Filament& f = used[i];
                r.nozzle = Check::Mismatch;
                r.block  = Block::NozzleMismatch;
                r.state  = "mismatch";
                r.text   = name + " has no " + (f.type.empty() ? std::string("filament") : f.type) + " on a toolhead with a " +
                         wlc_nozzle_words(wanted_nozzle(j, f), f.flow) + " nozzle, which " + wlc_filament_words(f) +
                         " was sliced for. Loaded: " + wlc_loaded_words(l, true) + ".";
            }
    }
    if (r.nozzle == Check::Mismatch && !r.text.empty()) {
        // said above, filament by filament
    } else if (r.nozzle == Check::Mismatch) {
        r.block = Block::NozzleMismatch;
        r.state = "mismatch";
        r.text  = name + " has " + (p.nozzles.size() == 1 ? "a " : "") + wlc_mm_list(p.nozzles) + (p.nozzles.size() == 1 ? " nozzle" : " nozzles") +
                 "; the file needs " + wlc_mm_list(j.nozzles) + ".";
    } else if (r.nozzle == Check::NotChecked) {
        if (p.nozzles.empty()) r.notes.push_back("Nozzle not checked: " + name + " does not report its nozzle.");
        else if (j.nozzles.empty()) r.notes.push_back("Nozzle not checked: the file does not say which nozzle it was sliced for.");
        else if (by_toolhead && !needs.empty())
            r.notes.push_back("Nozzle not checked: the file or " + name + " does not say enough about the nozzle size or flow type.");
        else r.notes.push_back("Nozzle not checked: " + name + " has " + wlc_mm_list(p.nozzles) + "; it depends on the toolhead the job is mapped to.");
    }

    // The filaments.
    if (j.filaments.empty()) {
        r.filament = Check::NotChecked;
        r.notes.push_back("Filament not checked: the file does not list its filaments.");
    } else if (!usage_known) {
        r.filament = Check::NotChecked;
        r.notes.push_back("Filament not checked: the file does not say which of its " + std::to_string(j.filaments.size()) +
                          " filaments it uses.");
    } else if (!l.known) {
        r.filament = Check::NotChecked;
        r.notes.push_back("Filament not checked: " + name + " does not report its loaded filament.");
    } else {
        bool mismatch = false, unknown = false, colour_bad = false, colour_unknown = false;
        for (size_t i = 0; i < needs.size(); ++i) {
            const Filament& f = used[i];
            const Need&     n = needs[i];
            if (n.verdict == "no_nozzle") {
                // The nozzle's own block (above); whether its type is loaded elsewhere does not matter.
            } else if (n.verdict == "no_type" || n.verdict == "slot_empty" || n.verdict == "slot_changed" || n.verdict == "slot_missing" ||
                       n.verdict == "slot_nozzle") {
                if (!mismatch && r.nozzle != Check::Mismatch) {
                    if (n.verdict == "no_type")
                        r.text = name + " has no " + f.type + " loaded for " + wlc_filament_words(f) + ". Loaded: " + wlc_loaded_words(l) + ".";
                    else if (n.verdict == "slot_empty")
                        r.text = n.slot + " of " + name + " is empty; the job's mapping puts " + wlc_filament_words(f) + " there.";
                    else if (n.verdict == "slot_missing")
                        r.text = name + " has no slot " + n.slot + "; the job's mapping puts " + wlc_filament_words(f) + " there.";
                    else if (n.verdict == "slot_nozzle") {
                        std::string has;
                        for (const Slot& s : l.slots)
                            if (s.label == n.slot) has = wlc_nozzle_words(s.nozzle, s.flow);
                        r.text = n.slot + " of " + name + " has a " + (has.empty() ? std::string("Standard") : has) + " nozzle; the job's mapping puts " +
                                 wlc_filament_words(f) + " there, which was sliced for " + wlc_nozzle_words(wanted_nozzle(j, f), f.flow) + ".";
                    } else {
                        std::string holds;
                        for (const Slot& s : l.slots)
                            if (s.label == n.slot) holds = s.type;
                        r.text = n.slot + " of " + name + " now holds " + holds + "; the job's mapping puts " + wlc_filament_words(f) + " there.";
                    }
                }
                mismatch = true;
            } else if (n.verdict == "type_unknown") {
                if (!unknown)
                    r.notes.push_back(f.type.empty() ? "Filament not checked: the file does not say the type of filament " + std::to_string(f.index + 1) + "."
                                                     : "Filament not checked: " + name + " has filament it does not identify, and no " + f.type + " it does.");
                unknown = true;
            } else if (n.verdict == "colour_differs") {
                if (!colour_bad)
                    r.notes.push_back("Colour differs: " + wlc_filament_words(f) + " would print from " + n.slot +
                                      ". The confirm sheet shows the mapping.");
                colour_bad = true;
            } else if (n.verdict == "colour_unknown") {
                if (!colour_unknown) r.notes.push_back("Colour not checked for " + wlc_filament_words(f) + ".");
                colour_unknown = true;
            }
            r.needs.push_back(n);
        }
        r.filament = mismatch ? Check::Mismatch : (unknown ? Check::NotChecked : Check::Ok);
        if (policy == ColourPolicy::Ignore) r.colour = Check::Ok;
        else r.colour = colour_bad ? Check::Mismatch : (colour_unknown ? Check::NotChecked : Check::Ok);
    }

    if (r.nozzle == Check::Mismatch) {
        // r.text says the nozzle; a filament mismatch is a note then.
    } else if (r.filament == Check::Mismatch) {
        r.block = Block::FilamentMismatch;
        r.state = "mismatch";
    }
    if (r.block != Block::None) return r;
    const bool checked = r.model == Check::Ok && r.nozzle == Check::Ok && r.filament == Check::Ok;
    // Everything fits but a colour: a person's Start is fine (the sheet shows the mapping), an
    // automatic one waits (D9).
    if (checked) r.state = r.colour == Check::Ok ? "ok" : (r.colour == Check::Mismatch ? "warning" : "not_checked");
    else r.state = "not_checked";
    if (r.state != "ok" && r.text.empty() && !r.notes.empty()) r.text = r.notes.front();
    return r;
}

// A hub row as the checks read it: a row the hub marks stale (as Store::plate_clear) or one older than
// FOLLOW_FRESH_S says nothing about what is loaded now.
static Printer wlc_printer(const json& row, Time now)
{
    Printer p = printer_from_row(row, now);
    if (wlc_stale(row)) p.watched = false;
    if (p.status_at <= 0 || p.status_at > now + CLOCK_SKEW_S || now - p.status_at > FOLLOW_FRESH_S) p.watched = false;
    return p;
}

std::string row_name(const json& row)
{
    std::string n = wlc_str(row, "alias");
    if (n.empty()) n = wlc_str(row, "name");
    if (n.empty()) n = wlc_str(row, "id");
    return n;
}

Report check_job_row(const Job& j, const json& row, Time now)
{
    Printer p = wlc_printer(row, now);
    return check_job(j, p, loaded_from_row(row), row_name(row));
}

json report_json(const Report& r)
{
    json needs = json::array();
    for (const Need& n : r.needs)
        needs.push_back({ { "index", n.index }, { "type", n.type }, { "colour", n.colour }, { "verdict", n.verdict }, { "slot", n.slot } });
    return { { "state", r.state },
             { "block", block_name(r.block) },
             { "text", r.text },
             { "notes", r.notes },
             { "model", check_name(r.model) },
             { "nozzle", check_name(r.nozzle) },
             { "filament", check_name(r.filament) },
             { "colour", check_name(r.colour) },
             { "needs", needs } };
}

// ---- pools ------------------------------------------------------------------------------------------------

static std::string wlc_short(Block b)
{
    switch (b) {
    case Block::PrinterBusy: return "busy";
    case Block::PrinterOffline: return "offline";
    case Block::StatusUnknown: return "status not known";
    case Block::LanePaused: return "lane paused after a failed print";
    case Block::ManualOnly: return "cannot be started from the Work List";
    case Block::NeedsAttention: return "reports an error";
    case Block::PlateNotCleared: return "plate cannot be confirmed now";
    default: return block_name(b);
    }
}

static bool wlc_compat_block(Block b) { return b == Block::ModelMismatch || b == Block::NozzleMismatch || b == Block::FilamentMismatch; }

// The Device tab's connection (the "connect" row) to a printer of this model that has no card of its own:
// through the Snapmaker account the row carries no address the Work List could send to. "" = none.
static std::string wlc_connected_without_address(const json& rows, const std::string& model)
{
    if (!rows.is_array()) return std::string();
    for (const json& row : rows) {
        if (!row.is_object() || wlc_str(row, "id") != "connect" || !model_matches(model, printer_from_row(row, 0).model)) continue;
        const std::string name = wlc_str(row, "alias").empty() ? wlc_str(row, "name") : wlc_str(row, "alias");
        // PR 12: a U1 that answers through the cloud has a row of its own (apply_cloud_routes); this one does not.
        if (wlc_str(row, "via") == "cloud")
            return (name.empty() ? "A " + model : name) + " cannot be reached through the Snapmaker cloud right now. Check that it is on, or enter "
                   "its address on your network.";
        return (name.empty() ? "A " + model : name) + " is connected on the Device tab. The Work List needs its address on your network.";
    }
    return std::string();
}

Pool resolve_pool(const Job& j, const json& rows, const Document& d, Time now)
{
    Pool pool;
    const std::string model = j.target_model.empty() ? j.model : j.target_model;
    Context ctx;
    ctx.now                = now;
    ctx.executor_available = true; // whether a window can send is the Start's own question
    if (rows.is_array())
        for (const json& row : rows) {
            if (!row.is_object()) continue;
            const Printer p = wlc_printer(row, now);
            if (!valid_target_id(p.id) || !model_matches(model, p.model)) continue;
            Candidate c;
            c.id     = p.id;
            c.name   = row_name(row);
            c.report = check_job(j, p, loaded_from_row(row), c.name);
            const bool ours_on_it = std::any_of(d.jobs.begin(), d.jobs.end(), [&](const Job& x) {
                return (x.state == State::Sending || x.state == State::Printing) && x.attempt.printer == p.id;
            });
            const auto       rit   = d.rules.find(p.id);
            const Rule       rule  = rit == d.rules.end() ? Rule() : rit->second;
            const PlateToken token = make_token(p, "desktop", now); // the tick the person would give
            Job              asked = j;
            asked.state            = State::Queued; // the job's stored verdict is not the question
            const Decision   dec   = ours_on_it ? Decision::no(Block::PrinterBusy)
                                                : decide(asked, p, rule, can_confirm_plate(p) ? &token : nullptr, c.report.compat(), ctx, Trigger::Manual);
            c.eligible = dec.start;
            c.reason   = dec.reason;
            if (!dec.start) c.text = wlc_compat_block(dec.reason) && !c.report.text.empty() ? c.report.text : wlc_short(dec.reason);
            pool.candidates.push_back(c);
        }
    if (pool.candidates.empty()) {
        pool.block = Block::NoPrinterOfModel;
        pool.state = "none";
        pool.text  = wlc_connected_without_address(rows, model);
        pool.needs_address = !pool.text.empty();
        if (pool.needs_address) return pool;
        pool.text  = "No " + (model.empty() ? std::string("printer of this model") : model) + " is set up on this PC.";
        return pool;
    }
    const Candidate* best = nullptr;
    for (const Candidate& c : pool.candidates)
        if (c.eligible && (!best || (best->report.state != "ok" && c.report.state == "ok"))) best = &c;
    if (best) {
        pool.printer = best->id;
        pool.state   = "ok";
        pool.text    = "Next free: " + best->name + ".";
        if (best->report.state != "ok" && !best->report.notes.empty()) pool.text += " " + best->report.notes.front();
        return pool;
    }
    const bool all_compat = std::all_of(pool.candidates.begin(), pool.candidates.end(), [](const Candidate& c) { return wlc_compat_block(c.reason); });
    pool.block = pool.candidates.front().reason;
    pool.state = all_compat ? "mismatch" : "waiting";
    std::string why;
    for (const Candidate& c : pool.candidates) {
        if (!why.empty()) why += " ";
        why += c.name + ": " + c.text + (c.text.empty() || c.text.back() == '.' ? "" : ".");
    }
    pool.text = (all_compat ? "No " + model + " here can print this file. " : "No " + model + " is free right now. ") + why;
    return pool;
}

json pool_json(const Pool& p)
{
    json c = json::array();
    for (const Candidate& x : p.candidates)
        c.push_back({ { "id", x.id }, { "name", x.name }, { "eligible", x.eligible }, { "reason", block_name(x.reason) }, { "text", x.text },
                      { "compat", report_json(x.report) } });
    return { { "pool", true }, { "state", p.state }, { "printer", p.printer }, { "block", block_name(p.block) }, { "text", p.text }, { "candidates", c },
             { "needs_address", p.needs_address } };
}

void annotate_list(json& list, const Document& d, const json& rows, Time now)
{
    if (!list.is_object() || !list.contains("jobs") || !list["jobs"].is_array()) return;
    for (json& row : list["jobs"]) {
        if (!row.is_object()) continue;
        const std::string id = wlc_str(row, "id");
        const auto        it = std::find_if(d.jobs.begin(), d.jobs.end(), [&](const Job& x) { return x.id == id; });
        if (it == d.jobs.end() || !is_waiting(it->state)) continue;
        if (is_pool(*it)) {
            row["compat"] = pool_json(resolve_pool(*it, rows, d, now));
            continue;
        }
        const json* prow = nullptr;
        if (rows.is_array())
            for (const json& r : rows)
                if (r.is_object() && wlc_str(r, "id") == it->target_printer) prow = &r;
        if (prow) row["compat"] = report_json(check_job_row(*it, *prow, now));
        else
            row["compat"] = { { "state", "unknown" }, { "block", "" }, { "text", "Can't check: this hub does not know the printer right now." },
                              { "notes", json::array() }, { "model", "not_checked" }, { "nozzle", "not_checked" }, { "filament", "not_checked" },
                              { "colour", "ok" }, { "needs", json::array() } };
    }
}

} // namespace WorkList
} // namespace Slic3r
