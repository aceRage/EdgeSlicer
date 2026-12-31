// Per-nozzle process P7 - see NozzleOverride.hpp.

#include "NozzleOverride.hpp"
#include "LocalesUtils.hpp"

#include "PrintConfig.hpp"
#include "ToolSlots.hpp"
#include "BambuDualNozzleSync.hpp"
#include "NozzleProcess.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <set>
#include <sstream>

namespace Slic3r {

namespace {

// A nozzle size we accept from the app config, a picker or a printer report.
bool plausible_size(double d) { return d > 0.05 && d < 3.; }

} // namespace

std::vector<double> nozzle_diameter_override_values(const ConfigBase &config)
{
    if (const auto *opt = dynamic_cast<const ConfigOptionFloats *>(config.option(NOZZLE_DIAMETER_OVERRIDE_KEY)))
        return opt->values;
    return {};
}

bool has_nozzle_diameter_override(const ConfigBase &config)
{
    const std::vector<double> values = nozzle_diameter_override_values(config);
    return std::any_of(values.begin(), values.end(), [](double v) { return v > 0.; });
}

std::vector<double> nozzle_diameters_with_override(std::vector<double> preset, const std::vector<double> &override_values)
{
    for (size_t e = 0; e < std::min(preset.size(), override_values.size()); ++e)
        if (override_values[e] > 0.)
            preset[e] = override_values[e];
    return preset;
}

std::vector<double> effective_nozzle_diameters(const ConfigBase &config)
{
    std::vector<double> preset;
    if (const auto *nozzles = dynamic_cast<const ConfigOptionFloats *>(config.option("nozzle_diameter")))
        preset = nozzles->values;
    return nozzle_diameters_with_override(std::move(preset), nozzle_diameter_override_values(config));
}

bool apply_nozzle_diameter_override(DynamicPrintConfig &config)
{
    if (!has_nozzle_diameter_override(config))
        return false;
    auto *nozzles = config.option<ConfigOptionFloats>("nozzle_diameter");
    if (nozzles == nullptr || nozzles->values.empty())
        return false;
    const std::vector<double> before = nozzles->values;
    const std::vector<double> after  = nozzle_diameters_with_override(before, nozzle_diameter_override_values(config));
    bool changed = false;
    for (size_t e = 0; e < before.size(); ++e)
        changed |= !same_nozzle_diameter(before[e], after[e]);
    if (!changed)
        return false;
    // The size the process's mm widths were made for (P6) is the preset's. A printer preset that names no size in its
    // printer_variant (a custom printer) gave it by its first extruder's nozzle, which the override is about to change:
    // keep it on the process.
    if (auto *reference = config.option<ConfigOptionFloat>("line_width_nozzle_diameter"); reference != nullptr && !(reference->value > 0.)) {
        const auto *variant = config.option<ConfigOptionString>("printer_variant");
        if (variant == nullptr || printer_variant_sizes(variant->value).empty())
            reference->value = line_width_reference_diameter(config);
    }
    nozzles->values = after;

    // The layer-height limits of an extruder come with its nozzle size: the preset's limits are for the preset's size.
    auto *max_lh = config.option<ConfigOptionFloats>("max_layer_height");
    auto *min_lh = config.option<ConfigOptionFloats>("min_layer_height");
    for (size_t e = 0; e < before.size(); ++e) {
        if (same_nozzle_diameter(before[e], after[e]) || !(before[e] > 0.))
            continue;
        const double ratio = after[e] / before[e];
        if (max_lh != nullptr && max_lh->values.size() == before.size() && max_lh->values[e] > 0.) {
            max_lh->values[e] = std::round(max_lh->values[e] * ratio * 1000.) / 1000.;
            if (min_lh != nullptr && min_lh->values.size() == before.size() && min_lh->values[e] > max_lh->values[e])
                min_lh->values[e] = max_lh->values[e];
        }
    }
    return true;
}

std::vector<double> nozzle_diameter_override_stored(std::vector<double> values, const std::vector<double> &preset)
{
    bool any = false;
    for (size_t e = 0; e < values.size(); ++e) {
        if (!(values[e] > 0.)) {
            values[e] = 0.;
            continue;
        }
        if (e >= preset.size())
            values[e] = 0.;
        else if (!same_nozzle_diameter(values[e], preset[e]))
            any = true;
    }
    if (!any)
        return { 0. };
    if (values.size() > preset.size())
        values.resize(preset.size());
    return values;
}

std::vector<double> set_tool_nozzle_diameter(std::vector<double> override_values, const std::vector<double> &preset, size_t tool, double diameter)
{
    if (tool >= preset.size())
        return nozzle_diameter_override_stored(std::move(override_values), preset);
    override_values.resize(preset.size(), 0.);
    // Keep the other tools' sizes as they are now, whether the preset's or overridden.
    override_values[tool] = diameter > 0. ? diameter : 0.;
    return nozzle_diameter_override_stored(std::move(override_values), preset);
}

std::vector<double> printer_variant_sizes(const std::string &printer_variant)
{
    std::vector<double> out;
    size_t pos = 0;
    while (pos < printer_variant.size()) {
        const size_t start = printer_variant.find_first_of("0123456789.", pos);
        if (start == std::string::npos)
            break;
        size_t end = printer_variant.find_first_not_of("0123456789.", start);
        if (end == std::string::npos)
            end = printer_variant.size();
        try {
            const double d = string_to_double_decimal_point(printer_variant.substr(start, end - start));
            if (plausible_size(d))
                out.push_back(d);
        } catch (...) {
        }
        pos = end;
    }
    return out;
}

namespace {
// "Bambu Lab H2D 0.4 nozzle" -> ("Bambu Lab H2D # nozzle", 0.4); "Snapmaker U1 (0.4 nozzle)" likewise. False without a size.
bool split_printer_nozzle_name(const std::string &name, std::string &stem, double &size)
{
    const size_t word = name.rfind(" nozzle");
    if (word == std::string::npos || word == 0)
        return false;
    size_t start = word;
    while (start > 0 && (std::isdigit(static_cast<unsigned char>(name[start - 1])) || name[start - 1] == '.'))
        --start;
    if (start == word)
        return false;
    try {
        size = string_to_double_decimal_point(name.substr(start, word - start));
    } catch (...) {
        return false;
    }
    if (!plausible_size(size))
        return false;
    stem = name.substr(0, start) + "#" + name.substr(word);
    return true;
}
} // namespace

bool process_fits_finest_project_nozzle(const std::vector<std::string> &compatible_printers, const std::string &printer_system_name,
                                        const std::vector<double> &effective_sizes)
{
    double finest = 0.;
    for (double d : effective_sizes)
        if (d > 0. && (finest <= 0. || d < finest))
            finest = d;
    std::string own_stem;
    double      own_size = 0.;
    if (!(finest > 0.) || !has_mixed_nozzle_diameters(effective_sizes) || !split_printer_nozzle_name(printer_system_name, own_stem, own_size))
        return false;
    for (const std::string &name : compatible_printers) {
        std::string stem;
        double      size = 0.;
        if (split_printer_nozzle_name(name, stem, size) && stem == own_stem && same_nozzle_diameter(size, finest))
            return true;
    }
    return false;
}

double project_plate_nozzle_size(const std::vector<double> &preset_sizes, const std::vector<double> &effective_sizes)
{
    if (preset_sizes.empty() || !(preset_sizes.front() > 0.) || has_mixed_nozzle_diameters(preset_sizes) || effective_sizes.empty())
        return 0.;
    double finest = 0.;
    for (double d : effective_sizes)
        if (d > 0. && (finest <= 0. || d < finest))
            finest = d;
    if (!(finest > 0.))
        return 0.;
    if (has_mixed_nozzle_diameters(effective_sizes))
        return finest;
    // One size on every nozzle: the preset's own (its list as it is), or another one the preset was not cut for.
    return same_nozzle_diameter(finest, preset_sizes.front()) ? 0. : finest;
}

double finest_nozzle_plate_process_size(const ConfigBase &config)
{
    const auto *variant = dynamic_cast<const ConfigOptionString *>(config.option("printer_variant"));
    if (variant == nullptr)
        return 0.;
    const std::vector<double> variant_sizes = printer_variant_sizes(variant->value);
    if (variant_sizes.size() != 1)
        return 0.; // a printer preset cut for mixed sizes (U1 0.4+0.6) has processes of its own
    const std::vector<double> sizes  = effective_nozzle_diameters(config);
    const double              finest = project_plate_nozzle_size(variant_sizes, sizes);
    if (!(finest > 0.) || same_nozzle_diameter(finest, variant_sizes.front()))
        return 0.;
    // Owner bug 2026-12-14: one size on every nozzle other than the preset's (H2D 0.4 preset with two 0.8 nozzles), only on the
    // printers whose Plate lists that size's processes (PresetBundle::plate_process_nozzle). A single-nozzle printer keeps today's
    // reference (the printer_variant's size).
    if (!has_mixed_nozzle_diameters(sizes) && !supports_nozzle_processes(config))
        return 0.;
    // The size every named printer gives, 0 when they name none or disagree.
    auto named_size = [](const std::vector<std::string> &names) {
        double size = 0.;
        for (const std::string &name : names) {
            std::string stem;
            double      s = 0.;
            if (!split_printer_nozzle_name(name, stem, s))
                continue;
            if (size > 0. && !same_nozzle_diameter(size, s))
                return 0.;
            size = s;
        }
        return size;
    };
    double size = 0.;
    if (const auto *compatible = dynamic_cast<const ConfigOptionStrings *>(config.option("print_compatible_printers")))
        size = named_size(compatible->values);
    if (!(size > 0.)) {
        // A process that lists no printers (a user preset relying on its parent): its name, else its parent's.
        std::vector<std::string> names;
        if (const auto *id = dynamic_cast<const ConfigOptionString *>(config.option("print_settings_id")))
            names.push_back(id->value);
        size = named_size(names);
        if (!(size > 0.))
            if (const auto *inherits = dynamic_cast<const ConfigOptionStrings *>(config.option("inherits_group"));
                inherits != nullptr && !inherits->values.empty())
                size = named_size({ inherits->values.front() });
    }
    return size > 0. && same_nozzle_diameter(size, finest) ? finest : 0.;
}

std::vector<double> nozzle_size_choices(const std::vector<double> &current, const std::vector<std::string> &printer_variants)
{
    std::vector<double> out;
    auto add = [&out](double d) {
        if (plausible_size(d) && std::none_of(out.begin(), out.end(), [d](double s) { return same_nozzle_diameter(s, d); }))
            out.push_back(std::round(d * 1000.) / 1000.);
    };
    for (double d : { 0.2, 0.4, 0.6, 0.8 })
        add(d);
    for (const std::string &variant : printer_variants)
        for (double d : printer_variant_sizes(variant))
            add(d);
    for (double d : current)
        add(d);
    std::sort(out.begin(), out.end());
    return out;
}

std::string serialize_nozzle_diameter_override(const std::vector<double> &values)
{
    if (std::none_of(values.begin(), values.end(), [](double v) { return v > 0.; }))
        return std::string();
    std::string out;
    for (size_t e = 0; e < values.size(); ++e) {
        if (e > 0)
            out += ",";
        out += values[e] > 0. ? format_diameter_to_str(values[e]) : std::string("0");
    }
    return out;
}

std::vector<double> parse_nozzle_diameter_override(const std::string &text)
{
    std::vector<double> out;
    std::stringstream   ss(text);
    std::string         item;
    while (std::getline(ss, item, ',')) {
        const size_t a = item.find_first_not_of(" \t");
        const size_t b = item.find_last_not_of(" \t");
        if (a == std::string::npos)
            return {};
        item = item.substr(a, b - a + 1);
        try {
            size_t      used = 0;
            const double d   = string_to_double_decimal_point(item, &used);
            if (used != item.size() || !(d == 0. || plausible_size(d)))
                return {};
            out.push_back(d);
        } catch (...) {
            return {};
        }
    }
    if (std::none_of(out.begin(), out.end(), [](double v) { return v > 0.; }))
        return {};
    return out;
}

std::vector<double> nozzle_diameter_override_from_reported(const std::vector<double> &preset, const std::vector<double> &current_override,
                                                           const std::vector<double> &reported)
{
    std::vector<double> values = nozzle_diameters_with_override(preset, current_override);
    for (size_t e = 0; e < std::min(values.size(), reported.size()); ++e)
        if (plausible_size(reported[e]))
            values[e] = reported[e];
    return nozzle_diameter_override_stored(std::move(values), preset);
}

std::vector<NozzleSizeMismatch> nozzle_size_mismatches(const std::vector<double> &sliced, const std::vector<double> &reported,
                                                       const std::vector<size_t> &used_tools)
{
    std::vector<NozzleSizeMismatch> out;
    auto check = [&](size_t tool) {
        if (tool >= sliced.size() || tool >= reported.size())
            return;
        if (!plausible_size(reported[tool]) || !(sliced[tool] > 0.))
            return;
        if (!same_nozzle_diameter(sliced[tool], reported[tool]))
            out.push_back({ tool, sliced[tool], reported[tool] });
    };
    if (used_tools.empty()) {
        for (size_t t = 0; t < sliced.size(); ++t)
            check(t);
    } else {
        std::vector<size_t> tools = used_tools;
        std::sort(tools.begin(), tools.end());
        tools.erase(std::unique(tools.begin(), tools.end()), tools.end());
        for (size_t t : tools)
            check(t);
    }
    return out;
}

std::string describe_nozzle_size_mismatches(const std::vector<NozzleSizeMismatch> &mismatches)
{
    std::string out;
    for (const NozzleSizeMismatch &m : mismatches) {
        if (!out.empty())
            out += ", ";
        out += "T" + std::to_string(m.tool + 1) + " " + format_nozzle_diameter_word(m.sliced) + " mm (printer: " +
               format_nozzle_diameter_word(m.reported) + " mm)";
    }
    return out;
}

std::vector<double> reported_extruder_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders)
{
    std::vector<double> out(extruders, 0.);
    for (const DualNozzleSync::PrinterNozzle &nozzle : state.nozzles) {
        if (nozzle.on_rack())
            continue;
        const int logical = state.logical_extruder_of(nozzle);
        if (logical < 0 || size_t(logical) >= extruders)
            continue;
        try {
            const double d = string_to_double_decimal_point(nozzle.diameter); // "0.4" in any UI locale
            if (plausible_size(d))
                out[size_t(logical)] = d;
        } catch (...) {
        }
    }
    return out;
}

std::vector<std::vector<double>> reported_available_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders)
{
    std::vector<std::vector<double>> out(extruders);
    for (const DualNozzleSync::PrinterNozzle &nozzle : state.nozzles) {
        if ((nozzle.on_rack() && !nozzle.normal) || !nozzle.size_reported)
            continue;
        const int logical = state.logical_extruder_of(nozzle);
        if (logical < 0 || size_t(logical) >= extruders)
            continue;
        try {
            const double d = string_to_double_decimal_point(nozzle.diameter); // "0.4" in any UI locale
            if (plausible_size(d))
                out[size_t(logical)].push_back(d);
        } catch (...) {
        }
    }
    return out;
}

std::vector<size_t> extruders_of_used_filaments(const std::vector<int> &used_filaments, const std::vector<int> &filament_map, size_t extruders)
{
    std::set<size_t> out;
    for (int filament : used_filaments) {
        if (filament < 1 || extruders == 0)
            continue;
        const size_t f = size_t(filament - 1);
        if (extruders == 1)
            out.insert(0);
        else if (f < filament_map.size() && filament_map[f] >= 1 && size_t(filament_map[f]) <= extruders)
            out.insert(size_t(filament_map[f] - 1));
        else if (f < extruders)
            out.insert(f);
    }
    return { out.begin(), out.end() };
}

std::vector<NozzleSizeMismatch> rack_nozzle_size_mismatches(const std::vector<double> &sliced, const std::vector<std::vector<double>> &available,
                                                            const std::vector<size_t> &used_tools)
{
    std::vector<NozzleSizeMismatch> out;
    std::vector<size_t>             tools = used_tools;
    if (tools.empty())
        for (size_t t = 0; t < sliced.size(); ++t)
            tools.push_back(t);
    std::sort(tools.begin(), tools.end());
    tools.erase(std::unique(tools.begin(), tools.end()), tools.end());
    for (size_t t : tools) {
        if (t >= sliced.size() || t >= available.size() || available[t].empty() || !(sliced[t] > 0.))
            continue;
        if (std::none_of(available[t].begin(), available[t].end(), [&](double d) { return same_nozzle_diameter(d, sliced[t]); }))
            out.push_back({ t, sliced[t], available[t].front() });
    }
    return out;
}

SendNozzleCheck check_send_nozzles(const std::vector<double> &sliced, const std::vector<std::vector<double>> &available,
                                   const std::vector<size_t> &used_extruders, bool rack_printer, const std::vector<std::string> &slot_problems)
{
    SendNozzleCheck out;
    if (used_extruders.empty())
        return out; // the comparisons below read "none" as "every extruder"
    if (rack_printer) {
        out.sizes = rack_nozzle_size_mismatches(sliced, available, used_extruders);
        out.slots = slot_problems;
    } else {
        std::vector<double> mounted;
        for (const std::vector<double> &sizes : available)
            mounted.push_back(sizes.empty() ? 0. : sizes.front());
        out.sizes = nozzle_size_mismatches(sliced, mounted, used_extruders);
    }
    if (!out.sizes.empty() || !out.slots.empty())
        out.level = rack_printer && available.size() > 1 ? SendNozzleCheck::Level::Refuse : SendNozzleCheck::Level::Warn;
    return out;
}

std::string send_nozzle_sentence(const SendNozzleCheck &check, const std::string &printer_name, bool two_extruders)
{
    std::string out;
    auto        add = [&out](std::string text) {
        while (!text.empty() && (text.back() == '.' || text.back() == ' '))
            text.pop_back();
        out += (out.empty() ? "" : "; ") + text;
    };
    for (const NozzleSizeMismatch &m : check.sizes)
        add("this job was sliced for a " + format_nozzle_diameter_word(m.sliced) + " mm nozzle" +
            (two_extruders ? std::string(m.tool == 0 ? " on the left extruder" : " on the right extruder") : std::string()) + ", and " + printer_name +
            (check.level == SendNozzleCheck::Level::Refuse ? std::string(" has no nozzle of that size") :
                                                             " has " + format_nozzle_diameter_word(m.reported) + " mm") +
            (two_extruders ? " there" : ""));
    for (const std::string &slot : check.slots)
        add(slot);
    return out;
}

std::vector<std::vector<RackNozzle>> reported_rack_nozzles(const DualNozzleSync::PrinterState &state, size_t extruders)
{
    // Per logical extruder: (order key, nozzle); the mounted nozzle sorts first, rack positions after it in their order.
    std::vector<std::vector<std::pair<int, RackNozzle>>> found(extruders);
    std::vector<std::vector<int>>                        positional_rack(extruders); // positions named by addr
    for (const DualNozzleSync::PrinterNozzle &nozzle : state.nozzles) {
        const int logical = state.logical_extruder_of(nozzle);
        if (logical >= 0 && size_t(logical) < extruders && nozzle.on_rack() && nozzle.addr >= 0)
            positional_rack[size_t(logical)].push_back(nozzle.addr);
        if (nozzle.on_rack() && !nozzle.normal)
            continue;
        if (logical < 0 || size_t(logical) >= extruders)
            continue;
        try {
            const double d = string_to_double_decimal_point(nozzle.diameter); // "0.4" in any UI locale
            if (!plausible_size(d))
                continue;
            RackNozzle n;
            n.diameter     = d;
            n.volume_type  = nozzle.volume;
            n.volume_given = true;
            found[size_t(logical)].emplace_back(nozzle.on_rack() ? 1 + nozzle.rack_slot() : 0, n);
        } catch (...) {
        }
    }
    std::vector<std::vector<RackNozzle>> out(extruders);
    for (size_t e = 0; e < extruders; ++e) {
        std::stable_sort(found[e].begin(), found[e].end(), [](const auto &a, const auto &b) { return a.first < b.first; });
        // Only an extruder with rack nozzles has a rack to describe.
        if (std::none_of(found[e].begin(), found[e].end(), [](const auto &n) { return n.first > 0; }))
            continue;
        // A positional rack (H3C: every nozzle names its rack position, none is mounted) keeps each nozzle at its
        // position: a position the printer did not report becomes a gap (diameter 0) instead of moving the rest up.
        const bool positional = !positional_rack[e].empty() &&
                                std::none_of(found[e].begin(), found[e].end(), [](const auto &n) { return n.first == 0; });
        int next = 1;
        for (const auto &n : found[e]) {
            if (positional)
                for (; next < n.first; ++next)
                    out[e].push_back(RackNozzle{});
            out[e].push_back(n.second);
            next = n.first + 1;
        }
    }
    return out;
}

std::vector<double> reported_sync_nozzle_sizes(const DualNozzleSync::PrinterState &state, size_t extruders)
{
    std::vector<double>                        out  = reported_extruder_nozzle_sizes(state, extruders);
    const std::vector<std::vector<RackNozzle>> rack = reported_rack_nozzles(state, extruders);
    for (size_t e = 0; e < extruders && e < rack.size(); ++e) {
        if (out[e] > 0.)
            continue;
        for (const RackNozzle &n : rack[e])
            if (n.diameter > 0.) {
                out[e] = n.diameter;
                break;
            }
    }
    return out;
}

std::vector<std::vector<double>> reported_rack_layout(const DualNozzleSync::PrinterState &state, size_t extruders)
{
    const std::vector<std::vector<RackNozzle>> nozzles = reported_rack_nozzles(state, extruders);
    std::vector<std::vector<double>>           out(nozzles.size());
    for (size_t e = 0; e < nozzles.size(); ++e)
        for (const RackNozzle &n : nozzles[e])
            if (n.diameter > 0.) // not the gaps of a positional rack
                out[e].push_back(n.diameter);
    return out;
}

} // namespace Slic3r
