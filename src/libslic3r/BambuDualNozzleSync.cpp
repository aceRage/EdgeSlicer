#include "BambuDualNozzleSync.hpp"
#include "libslic3r/AsciiCtype.hpp"
#include "BambuExtruderMap.hpp"
#include "I18N.hpp"
#include "LocalesUtils.hpp"
#include "NozzleOverride.hpp"
#include "ToolSlots.hpp"
#include "format.hpp"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <tuple>

namespace Slic3r { namespace DualNozzleSync {

namespace {

// "#rrggbbaa" / "RRGGBB" -> "RRGGBB" (upper case, alpha dropped); "" when unparseable.
std::string norm_color(const std::string &in)
{
    std::string s;
    for (char c : in)
        if (c != '#' && !Slic3r::is_ascii_space((unsigned char) c))
            s.push_back((char) Slic3r::ascii_toupper((unsigned char) c));
    if (s.size() < 6)
        return "";
    s.resize(6);
    for (char c : s)
        if (!std::isxdigit((unsigned char) c))
            return "";
    return s;
}

bool rgb_of(const std::string &in, int &r, int &g, int &b)
{
    const std::string s = norm_color(in);
    if (s.empty())
        return false;
    r = (int) std::strtol(s.substr(0, 2).c_str(), nullptr, 16);
    g = (int) std::strtol(s.substr(2, 2).c_str(), nullptr, 16);
    b = (int) std::strtol(s.substr(4, 2).c_str(), nullptr, 16);
    return true;
}

std::string upper(std::string s)
{
    for (char &c : s) c = (char) Slic3r::ascii_toupper((unsigned char) c);
    return s;
}

bool same_diameter(const std::string &reported, double preset)
{
    if (reported.empty() || preset <= 0.)
        return true; // nothing to compare against
    size_t       used = 0;
    const double d    = string_to_double_decimal_point(reported, &used); // the printer's "0.4", in any UI locale
    if (used == 0)
        return true;
    return std::abs(d - preset) < 0.01;
}

const PrinterState::TrayOnSide *find_tray(const std::vector<PrinterState::TrayOnSide> &trays, const TrayRef &ref)
{
    for (const auto &t : trays)
        if (t.tray.ams_id == ref.ams_id && t.tray.slot_id == ref.slot_id)
            return &t;
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------------------------------------

bool AmsUnit::external() const { return BambuExtruderMap::is_external_spool_ams_id(ams_id); }

int PrinterState::logical_extruder_of(const AmsUnit &unit) const
{
    // An external spool holder feeds the extruder its id names, whatever the unit says.
    const int physical = unit.external() ? BambuExtruderMap::external_spool_physical_extruder(unit.ams_id) : unit.physical_extruder;
    if (physical < 0)
        return -1;
    return BambuExtruderMap::physical_to_logical(physical_extruder_map, physical);
}

int PrinterState::logical_extruder_of(const PrinterNozzle &nozzle) const
{
    const int physical = nozzle.on_rack() ? 0 : nozzle.pos;
    if (physical < 0)
        return -1;
    return BambuExtruderMap::physical_to_logical(physical_extruder_map, physical);
}

std::vector<PrinterState::TrayOnSide> PrinterState::all_trays() const
{
    std::vector<TrayOnSide> out;
    // AMS trays first, then the external spools: trays_for_extruder lists them in this order.
    for (int pass = 0; pass < 2; ++pass)
        for (const AmsUnit &unit : ams) {
            if (unit.external() != (pass == 1))
                continue;
            const int side = logical_extruder_of(unit);
            for (const Tray &t : unit.trays)
                out.push_back({ t, side, unit.external() ? 1 : unit.slot_count, unit.external() });
        }
    return out;
}

bool PrinterState::has_loaded_ams_tray(int logical_extruder) const
{
    for (const AmsUnit &unit : ams)
        if (!unit.external() && !unit.trays.empty() && logical_extruder_of(unit) == logical_extruder)
            return true;
    return false;
}

// ---------------------------------------------------------------------------------------------

std::vector<std::string> save_extruder_ams_count_to_string(const std::vector<std::map<int, int>> &extruder_ams_count)
{
    std::vector<std::string> out;
    for (const auto &item : extruder_ams_count) {
        std::ostringstream oss;
        for (auto it = item.begin(); it != item.end(); ++it) {
            oss << it->first << "#" << it->second;
            if (std::next(it) != item.end())
                oss << "|";
        }
        out.push_back(oss.str());
    }
    return out;
}

std::vector<std::string> save_extruder_nozzle_stats_to_string(const std::vector<std::map<NozzleVolumeType, int>> &stats)
{
    std::vector<std::string> out;
    for (const auto &item : stats) {
        std::ostringstream oss;
        for (auto it = item.begin(); it != item.end(); ++it) {
            oss << get_nozzle_volume_type_string(it->first) << "#" << it->second;
            if (std::next(it) != item.end())
                oss << "|";
        }
        out.push_back(oss.str());
    }
    return out;
}

std::vector<std::map<int, int>> extruder_ams_counts(const PrinterState &state, size_t extruder_count)
{
    std::vector<std::map<int, int>> counts(extruder_count, std::map<int, int>{ { 1, 0 }, { 4, 0 } });
    for (const AmsUnit &unit : state.ams) {
        if (BambuExtruderMap::is_external_spool_ams_id(unit.ams_id))
            continue;
        const int side = state.logical_extruder_of(unit);
        if (side < 0 || side >= (int) extruder_count)
            continue;
        counts[size_t(side)][unit.slot_count == 1 ? 1 : 4] += 1;
    }
    return counts;
}

std::vector<std::string> extruder_ams_count_strings(const PrinterState &state, size_t extruder_count)
{
    return save_extruder_ams_count_to_string(extruder_ams_counts(state, extruder_count));
}

std::vector<std::map<NozzleVolumeType, int>> extruder_nozzle_stats(const PrinterState &state, size_t extruder_count,
                                                                   const std::vector<double> &preset_diameters)
{
    std::vector<std::map<NozzleVolumeType, int>> stats(extruder_count);
    for (const PrinterNozzle &n : state.nozzles) {
        if (!n.normal)
            continue;
        const int side = state.logical_extruder_of(n);
        if (side < 0 || side >= (int) extruder_count)
            continue;
        const double preset = size_t(side) < preset_diameters.size() ? preset_diameters[size_t(side)] : 0.;
        if (!same_diameter(n.diameter, preset))
            continue;
        stats[size_t(side)][n.volume] += 1;
    }
    return stats;
}

std::vector<std::string> extruder_nozzle_stats_strings(const PrinterState &state, size_t extruder_count,
                                                       const std::vector<double> &preset_diameters)
{
    return save_extruder_nozzle_stats_to_string(extruder_nozzle_stats(state, extruder_count, preset_diameters));
}

std::vector<std::string> project_nozzle_stats_strings(const PrinterState &state, size_t extruder_count, const std::vector<double> &preset_diameters)
{
    std::vector<std::map<NozzleVolumeType, int>> stats = extruder_nozzle_stats(state, extruder_count, preset_diameters);
    for (size_t e = 0; e < stats.size(); ++e) {
        const std::optional<NozzleShortfall> missing = nozzle_shortfall(state, int(e), preset_diameters);
        if (!missing || missing->rack)
            continue;
        NozzleVolumeType type = nvtStandard;
        for (const PrinterNozzle &n : state.nozzles)
            if (state.logical_extruder_of(n) == int(e))
                type = n.volume;
        stats[e] = { { type, 1 } };
    }
    return save_extruder_nozzle_stats_to_string(stats);
}

std::optional<NozzleShortfall> nozzle_shortfall(const PrinterState &state, int extruder, const std::vector<double> &preset_diameters)
{
    if (!state.has_report || state.nozzles.empty() || extruder < 0)
        return {};
    NozzleShortfall out;
    out.extruder = extruder;
    out.wanted   = size_t(extruder) < preset_diameters.size() ? preset_diameters[size_t(extruder)] : 0.;
    for (const PrinterNozzle &n : state.nozzles) {
        if (state.logical_extruder_of(n) != extruder)
            continue;
        if (n.normal && same_diameter(n.diameter, out.wanted))
            return {};
        out.rack |= n.on_rack();
    }
    // The sizes as the send step reads them.
    const std::vector<std::vector<double>> reported = reported_available_nozzle_sizes(state, size_t(extruder) + 1);
    for (double d : reported[size_t(extruder)])
        if (std::none_of(out.sizes.begin(), out.sizes.end(), [d](double s) { return same_nozzle_diameter(s, d); }))
            out.sizes.push_back(d);
    return out;
}

// The size is there, but the printer reports that nozzle as not usable.
static bool only_unusable(const NozzleShortfall &shortfall)
{
    return std::any_of(shortfall.sizes.begin(), shortfall.sizes.end(), [&](double d) { return same_nozzle_diameter(d, shortfall.wanted); });
}

std::string nozzle_shortfall_text(const NozzleShortfall &shortfall)
{
    const std::string side   = shortfall.extruder == 0 ? _u8L("left") : _u8L("right");
    const std::string wanted = format_nozzle_diameter_word(shortfall.wanted);
    if (!(shortfall.wanted > 0.) || only_unusable(shortfall))
        return Slic3r::format(_u8L("The %1% extruder has no usable nozzle. Check it before you print."), side);
    if (shortfall.rack)
        return Slic3r::format(_u8L("The %1% extruder and its rack have no usable %2% mm nozzle, which this project uses. Add one before you print."), side, wanted);
    if (shortfall.sizes.empty())
        return Slic3r::format(_u8L("The printer reports no nozzle size for the %1% extruder. This project uses %2% mm: check the nozzle before you print."), side, wanted);
    return Slic3r::format(_u8L("The %1% extruder has a %2% mm nozzle, this project uses %3% mm. Change it before you print."), side,
                  format_nozzle_diameter_word(shortfall.sizes.front()), wanted);
}

std::string nozzle_shortfall_label(const NozzleShortfall &shortfall)
{
    if (!(shortfall.wanted > 0.) || shortfall.sizes.empty() || only_unusable(shortfall))
        return _u8L("no usable nozzle");
    std::string sizes;
    for (double d : shortfall.sizes)
        sizes += (sizes.empty() ? "" : ", ") + format_nozzle_diameter_word(d);
    return Slic3r::format(_u8L("has %1% mm, needs %2% mm"), sizes, format_nozzle_diameter_word(shortfall.wanted));
}

std::string state_fingerprint(const PrinterState &state)
{
    if (!state.has_report)
        return "";
    std::vector<std::string> ams_parts;
    for (const AmsUnit &unit : state.ams) {
        if (unit.external()) {
            // A loaded external spool can carry a filament of the arrangement; an empty holder adds
            // nothing, so a printer fed by its AMS units alone keeps the fingerprint it always had.
            std::vector<std::string> trays;
            for (const Tray &t : unit.trays)
                trays.push_back(norm_color(t.color) + ":" + upper(t.type));
            if (trays.empty())
                continue;
            std::sort(trays.begin(), trays.end());
            std::string s = "e" + std::to_string(unit.ams_id) + "@" + std::to_string(state.logical_extruder_of(unit)) + "[";
            for (const auto &t : trays) s += t + ",";
            ams_parts.push_back(s + "]");
            continue;
        }
        std::vector<std::string> trays;
        for (const Tray &t : unit.trays)
            trays.push_back(std::to_string(t.slot_id) + ":" + norm_color(t.color) + ":" + upper(t.type));
        std::sort(trays.begin(), trays.end());
        std::string s = "a" + std::to_string(unit.ams_id) + "@" + std::to_string(state.logical_extruder_of(unit)) + "x" +
                        std::to_string(unit.slot_count) + "[";
        for (const auto &t : trays) s += t + ",";
        ams_parts.push_back(s + "]");
    }
    std::sort(ams_parts.begin(), ams_parts.end());
    // Nozzles by the extruder they serve, not by where they sit: the H2C swaps nozzles between its
    // hotend and the rack slots during a print, which changes nothing a slice depends on (the
    // G-code reads extruder_nozzle_stats, the per-extruder count of each diameter and flow type).
    std::vector<std::string> noz_parts;
    for (const PrinterNozzle &n : state.nozzles)
        noz_parts.push_back("n" + std::to_string(state.logical_extruder_of(n)) + ":" + n.diameter + ":" +
                            get_nozzle_volume_type_string(n.volume) + (n.normal ? "" : ":bad"));
    std::sort(noz_parts.begin(), noz_parts.end());
    std::string fp = "dev=" + state.dev_id + ";";
    for (const auto &s : ams_parts) fp += s + ";";
    for (const auto &s : noz_parts) fp += s + ";";
    return fp;
}

// ---------------------------------------------------------------------------------------------

double color_distance(const std::string &a, const std::string &b)
{
    int r1, g1, b1, r2, g2, b2;
    if (!rgb_of(a, r1, g1, b1) || !rgb_of(b, r2, g2, b2))
        return 1000.;
    const double rmean = (r1 + r2) / 2.0;
    const double dr = r1 - r2, dg = g1 - g2, db = b1 - b2;
    return std::sqrt((2.0 + rmean / 256.0) * dr * dr + 4.0 * dg * dg + (2.0 + (255.0 - rmean) / 256.0) * db * db);
}

std::vector<Tray> trays_for_extruder(const PrinterState &state, int logical_extruder)
{
    std::vector<Tray> out;
    for (const auto &t : state.all_trays())
        if (t.logical_extruder == logical_extruder)
            out.push_back(t.tray);
    return out;
}

Arrangement propose_arrangement(const PrinterState &state, const std::vector<ProjectFilament> &used,
                                size_t filament_count, const std::vector<int> &prior_map,
                                const std::vector<std::set<int>> &keep_off, const std::vector<double> &preset_diameters)
{
    const auto kept_off = [&keep_off](int filament, int extruder) {
        return keep_off.size() == 2 && (extruder == 0 || extruder == 1) && keep_off[size_t(extruder)].count(filament) != 0 &&
               keep_off[size_t(1 - extruder)].count(filament) == 0;
    };
    Arrangement arr;
    arr.filament_map.assign(filament_count, 1);
    for (size_t i = 0; i < filament_count && i < prior_map.size(); ++i)
        arr.filament_map[i] = (prior_map[i] == 2) ? 2 : 1;
    for (const ProjectFilament &f : used)
        if (f.index >= 0 && size_t(f.index) < filament_count && kept_off(f.index, arr.filament_map[size_t(f.index)] - 1))
            arr.filament_map[size_t(f.index)] = 3 - arr.filament_map[size_t(f.index)];
    if (!state.has_report)
        return arr;

    const auto trays = state.all_trays();
    if (trays.empty())
        return arr;

    // Cost of putting filament f on tray t: colour distance, plus a penalty when both name a
    // filament type and the types differ (the printer would refuse a PETG spool for a PLA part).
    struct Cand { double cost; size_t f; size_t t; };
    // The extruder that would need another nozzle first: its spools count as this much worse in colour. An about equal spool on the
    // other extruder then wins; a clearly closer colour, or the right filament type, still decides.
    constexpr double OTHER_NOZZLE_COST = 60.;
    const bool       short_of[2]       = { nozzle_shortfall(state, 0, preset_diameters).has_value(), nozzle_shortfall(state, 1, preset_diameters).has_value() };
    std::vector<Cand> cands;
    for (size_t f = 0; f < used.size(); ++f)
        for (size_t t = 0; t < trays.size(); ++t) {
            if (trays[t].logical_extruder < 0)
                continue;
            // An extruder's external spool only stands in for an AMS it does not have.
            if (trays[t].external && state.has_loaded_ams_tray(trays[t].logical_extruder))
                continue;
            if (kept_off(used[f].index, trays[t].logical_extruder))
                continue;
            double cost = color_distance(used[f].color, trays[t].tray.color);
            if (!used[f].type.empty() && !trays[t].tray.type.empty() && upper(used[f].type) != upper(trays[t].tray.type))
                cost += 500.;
            if (short_of[0] != short_of[1] && trays[t].logical_extruder < 2 && short_of[trays[t].logical_extruder])
                cost += OTHER_NOZZLE_COST;
            cands.push_back({ cost, f, t });
        }
    std::stable_sort(cands.begin(), cands.end(), [](const Cand &a, const Cand &b) {
        return std::tie(a.cost, a.f, a.t) < std::tie(b.cost, b.f, b.t);
    });

    std::vector<int>  tray_of(used.size(), -1);
    std::vector<bool> tray_used(trays.size(), false);
    for (const Cand &c : cands)
        if (tray_of[c.f] < 0 && !tray_used[c.t]) {
            tray_of[c.f]    = int(c.t);
            tray_used[c.t] = true;
        }
    // More filaments than trays: the rest share their closest tray, which still picks a side.
    for (const Cand &c : cands)
        if (tray_of[c.f] < 0)
            tray_of[c.f] = int(c.t);

    for (size_t f = 0; f < used.size(); ++f) {
        const int idx = used[f].index;
        if (idx < 0 || tray_of[f] < 0)
            continue;
        const auto &t = trays[size_t(tray_of[f])];
        if (size_t(idx) < arr.filament_map.size())
            arr.filament_map[size_t(idx)] = t.logical_extruder + 1;
        arr.trays[idx] = TrayRef{ t.tray.ams_id, t.tray.slot_id };
    }
    return arr;
}

bool all_on_one_side_with_trays_on_both(const Arrangement &arr, const PrinterState &state,
                                        const std::vector<ProjectFilament> &used)
{
    if (used.size() < 2 || !state.has_report)
        return false;
    std::set<int> tray_sides;
    for (const auto &t : state.all_trays())
        if (t.logical_extruder >= 0)
            tray_sides.insert(t.logical_extruder);
    if (tray_sides.size() < 2)
        return false;
    std::set<int> used_sides;
    for (const auto &f : used)
        if (f.index >= 0 && size_t(f.index) < arr.filament_map.size())
            used_sides.insert(arr.filament_map[size_t(f.index)]);
    return used_sides.size() == 1;
}

std::vector<Issue> validate_arrangement(const Arrangement &arr, const PrinterState &state,
                                        const std::vector<ProjectFilament> &used, size_t extruder_count,
                                        const std::vector<double> &preset_diameters)
{
    std::vector<Issue> issues;
    const auto trays = state.all_trays();
    std::set<int> sides_used;
    for (const auto &f : used) {
        if (f.index < 0 || size_t(f.index) >= arr.filament_map.size())
            continue;
        const int side = arr.filament_map[size_t(f.index)] - 1;
        sides_used.insert(side);
        auto it = arr.trays.find(f.index);
        if (it == arr.trays.end() || !it->second.valid())
            continue;
        const auto *t = find_tray(trays, it->second);
        if (!t) {
            if (state.has_report)
                issues.push_back({ Issue::Kind::TrayMissing, f.index, it->second, side, {} });
            continue;
        }
        if (t->logical_extruder >= 0 && t->logical_extruder != side)
            issues.push_back({ Issue::Kind::TrayOnOtherExtruder, f.index, it->second, side, {} });
    }
    for (int side : sides_used)
        if (side < int(extruder_count))
            if (const auto missing = nozzle_shortfall(state, side, preset_diameters))
                issues.push_back({ Issue::Kind::NoNozzleOnExtruder, -1, TrayRef{}, side, *missing });
    return issues;
}

// ---------------------------------------------------------------------------------------------

std::string Confirmation::serialize() const
{
    nlohmann::json j;
    j["v"]      = 1;
    j["dev"]    = dev_id;
    j["state"]  = state_fp;
    j["fils"]   = filaments_fp;
    j["map"]    = filament_map;
    j["synced"] = synced;
    nlohmann::json trays_j = nlohmann::json::object();
    for (const auto &kv : trays)
        if (kv.second.valid())
            trays_j[std::to_string(kv.first)] = { kv.second.ams_id, kv.second.slot_id };
    j["trays"] = trays_j;
    return j.dump();
}

Confirmation Confirmation::deserialize(const std::string &s)
{
    Confirmation c;
    if (s.empty())
        return c;
    try {
        const auto j = nlohmann::json::parse(s);
        if (!j.is_object() || j.value("v", 0) != 1)
            return c;
        c.dev_id       = j.value("dev", std::string());
        c.state_fp     = j.value("state", std::string());
        c.filaments_fp = j.value("fils", std::string());
        c.synced       = j.value("synced", false);
        if (j.contains("map") && j["map"].is_array())
            for (const auto &v : j["map"])
                c.filament_map.push_back(v.is_number_integer() ? v.get<int>() : 1);
        if (j.contains("trays") && j["trays"].is_object())
            for (auto it = j["trays"].begin(); it != j["trays"].end(); ++it)
                if (it.value().is_array() && it.value().size() == 2)
                    c.trays[std::atoi(it.key().c_str())] = TrayRef{ it.value()[0].get<int>(), it.value()[1].get<int>() };
    } catch (...) {
        return Confirmation();
    }
    return c;
}

std::string filaments_fingerprint(const std::vector<ProjectFilament> &used)
{
    std::vector<ProjectFilament> sorted = used;
    std::sort(sorted.begin(), sorted.end(), [](const ProjectFilament &a, const ProjectFilament &b) { return a.index < b.index; });
    std::string fp;
    for (const auto &f : sorted)
        fp += std::to_string(f.index) + ":" + norm_color(f.color) + ":" + upper(f.type) + ";";
    return fp;
}

bool only_project_nozzles_mounted(const std::string &old_fp, const PrinterState &state, const std::vector<double> &preset_diameters)
{
    if (!state.has_report || std::any_of(state.nozzles.begin(), state.nozzles.end(), [](const PrinterNozzle &n) { return n.on_rack(); }))
        return false;
    // The fingerprint this printer had with the old sizes: put each extruder's old size back in turn.
    PrinterState before = state;
    bool         any    = false;
    for (PrinterNozzle &n : before.nozzles) {
        const int side = state.logical_extruder_of(n);
        if (side < 0 || size_t(side) >= preset_diameters.size() || !(preset_diameters[size_t(side)] > 0.) || !n.size_reported)
            continue;
        const std::string head = ";n" + std::to_string(side) + ":";
        const size_t      at   = old_fp.find(head);
        const size_t      end  = at == std::string::npos ? at : old_fp.find(':', at + head.size());
        if (end == std::string::npos)
            return false;
        const std::string old = old_fp.substr(at + head.size(), end - at - head.size());
        if (old == n.diameter)
            continue;
        if (!same_diameter(n.diameter, preset_diameters[size_t(side)]))
            return false;
        n.diameter = old;
        any        = true;
    }
    return any && state_fingerprint(before) == old_fp;
}

ConfirmReason needs_confirmation(const Confirmation &stored, const PrinterState &state,
                                 const std::vector<ProjectFilament> &used, const std::vector<int> &current_map,
                                 const std::vector<double> &preset_diameters)
{
    if (stored.empty())
        return ConfirmReason::NeverConfirmed;
    if (current_map.empty())
        return ConfirmReason::MapChanged;
    for (const auto &f : used) {
        if (f.index < 0)
            continue;
        const size_t i = size_t(f.index);
        const int cur = i < current_map.size() ? current_map[i] : 1;
        const int was = i < stored.filament_map.size() ? stored.filament_map[i] : 1;
        if (cur != was)
            return ConfirmReason::MapChanged;
    }
    if (filaments_fingerprint(used) != stored.filaments_fp)
        return ConfirmReason::FilamentsChanged;
    if (!state.has_report)
        return ConfirmReason::None; // offline: the stored confirmation stands
    if (!stored.synced)
        return ConfirmReason::NowSynced;
    if (stored.dev_id != state.dev_id)
        return ConfirmReason::PrinterChanged;
    if (stored.state_fp != state_fingerprint(state) && !only_project_nozzles_mounted(stored.state_fp, state, preset_diameters))
        return ConfirmReason::PrinterStateChanged;
    return ConfirmReason::None;
}

bool confirmed_tray_fits(const Confirmation &stored, const std::string &dev_id, const std::string &filament_type, const std::string &tray_type)
{
    return stored.dev_id == dev_id && filament_type == tray_type;
}

SliceGate slice_gate(ConfirmReason reason, SliceTrigger trigger)
{
    if (reason == ConfirmReason::None)
        return SliceGate::Proceed;
    switch (trigger) {
    case SliceTrigger::User: return SliceGate::ShowDialog;
    case SliceTrigger::Background: return SliceGate::Defer;
    case SliceTrigger::Remote: return SliceGate::Proceed;
    }
    return SliceGate::ShowDialog;
}

bool slice_invalidated_by(const std::string &sliced_dev, const std::string &sliced_fp, const PrinterState &state,
                          const std::vector<double> &preset_diameters)
{
    if (!state.has_report)
        return false;
    if (sliced_dev.empty() || sliced_dev != state.dev_id)
        return true;
    return sliced_fp != state_fingerprint(state) && !only_project_nozzles_mounted(sliced_fp, state, preset_diameters);
}

}} // namespace Slic3r::DualNozzleSync
