#include "LayerTimeSpread.hpp"

#include "libslic3r/LocalesUtils.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace Slic3r {

float layer_time_percentile(const std::vector<float> &sorted, float p)
{
    if (sorted.empty())
        return 0.f;
    p = std::clamp(p, 0.f, 1.f);
    const double pos  = double(p) * double(sorted.size() - 1);
    const size_t lo   = size_t(std::floor(pos));
    const size_t hi   = std::min(lo + 1, sorted.size() - 1);
    const double frac = pos - double(lo);
    return float(double(sorted[lo]) + (double(sorted[hi]) - double(sorted[lo])) * frac);
}

LayerTimeSpread compute_layer_time_spread(const std::vector<float> &layer_times, float band_s)
{
    LayerTimeSpread out;
    out.total_layers = layer_times.size();
    out.band         = band_s;
    // First and last layer left out: start / end G-code and first-layer speeds.
    if (layer_times.size() < 3)
        return out;

    std::vector<float> counted;
    counted.reserve(layer_times.size() - 2);
    for (size_t i = 1; i + 1 < layer_times.size(); ++i) {
        const float t = layer_times[i];
        if (!(t > 0.f)) // no moves on this layer id (or NaN)
            continue;
        if (counted.empty()) {
            out.first_layer = i + 1;
            out.min = out.max = t;
            out.min_layer = out.max_layer = i + 1;
        } else {
            if (t < out.min) { out.min = t; out.min_layer = i + 1; }
            if (t > out.max) { out.max = t; out.max_layer = i + 1; }
        }
        out.last_layer = i + 1;
        counted.push_back(t);
    }
    if (counted.empty())
        return out;

    out.layers = counted.size();
    std::vector<float> sorted = counted;
    std::sort(sorted.begin(), sorted.end());
    out.p10    = layer_time_percentile(sorted, 0.1f);
    out.median = layer_time_percentile(sorted, 0.5f);
    out.p90    = layer_time_percentile(sorted, 0.9f);
    for (float t : counted)
        if (std::abs(t - out.median) <= band_s)
            ++out.in_band;
    return out;
}

std::string format_layer_time_spread_comment(const LayerTimeSpread &s)
{
    char buf[512];
    if (!s.valid()) {
        std::snprintf(buf, sizeof(buf), "; layer time spread: none (%zu layers, first and last left out)\n", s.total_layers);
        return buf;
    }
    std::snprintf(buf, sizeof(buf),
                  "; layer time spread: layers %zu-%zu of %zu (%zu counted), min %.1f s (layer %zu), p10 %.1f s, median %.1f s, "
                  "p90 %.1f s, max %.1f s (layer %zu), max/min %.1fx, within %.1f s of median %zu/%zu (%.0f%%)\n",
                  s.first_layer, s.last_layer, s.total_layers, s.layers, s.min, s.min_layer, s.p10, s.median, s.p90, s.max,
                  s.max_layer, s.max_over_min(), s.band, s.in_band, s.layers, s.in_band_percent());
    return buf;
}

namespace {

// The value of " key=" in the record's fields, read as a '.'-decimal number. False when the key is missing or its
// value is not a finite number.
bool clt_field(std::string_view fields, std::string_view key, float &value)
{
    size_t at = 0;
    while ((at = fields.find(key, at)) != std::string_view::npos) {
        // A whole word: at the start or after a space, followed by '='.
        const bool word_start = at == 0 || fields[at - 1] == ' ';
        const size_t eq       = at + key.size();
        if (word_start && eq < fields.size() && fields[eq] == '=') {
            size_t           pos = 0;
            const double     v   = string_to_double_decimal_point(fields.substr(eq + 1), &pos);
            if (pos == 0 || !std::isfinite(v))
                return false;
            value = float(v);
            return true;
        }
        at = eq;
    }
    return false;
}

std::string_view clt_word(std::string_view fields, std::string_view key)
{
    size_t at = 0;
    while ((at = fields.find(key, at)) != std::string_view::npos) {
        const bool   word_start = at == 0 || fields[at - 1] == ' ';
        const size_t eq         = at + key.size();
        if (word_start && eq < fields.size() && fields[eq] == '=') {
            const size_t begin = eq + 1;
            size_t       end   = fields.find_first_of(" \t\r\n", begin);
            if (end == std::string_view::npos)
                end = fields.size();
            return fields.substr(begin, end - begin);
        }
        at = eq;
    }
    return {};
}

} // namespace

bool parse_consistent_layer_time_comment(std::string_view comment, ConsistentLayerTimeRecord &out)
{
    size_t i = 0;
    while (i < comment.size() && (comment[i] == ';' || comment[i] == ' ' || comment[i] == '\t'))
        ++i;
    comment.remove_prefix(i);
    static constexpr std::string_view tag = "CONSISTENT_LAYER_TIME ";
    if (comment.substr(0, tag.size()) != tag)
        return false;
    const std::string_view fields = comment.substr(tag.size());
    if (fields.substr(0, 6) != "t_raw=")
        return false;

    ConsistentLayerTimeRecord rec;
    if (!clt_field(fields, "t_raw", rec.t_raw) || !clt_field(fields, "t_out", rec.t_out) || !clt_field(fields, "target", rec.target))
        return false;
    clt_field(fields, "speed", rec.speed);
    clt_field(fields, "pace", rec.pace);
    clt_field(fields, "wait", rec.wait);
    float floor = 0.f;
    rec.cooling_floor = clt_field(fields, "cooling_floor", floor) && floor != 0.f;
    const std::string_view status = clt_word(fields, "status");
    rec.state = status == "ok"    ? LayerTimeBandState::InBand :
                status == "short" ? LayerTimeBandState::Short :
                status == "long"  ? LayerTimeBandState::Long :
                                    LayerTimeBandState::Other;
    out = rec;
    return true;
}

bool parse_consistent_layer_time_summary(std::string_view comment, ConsistentLayerTimeExportSummary &out)
{
    size_t i = 0;
    while (i < comment.size() && (comment[i] == ';' || comment[i] == ' ' || comment[i] == '\t'))
        ++i;
    comment.remove_prefix(i);
    static constexpr std::string_view tag = "CONSISTENT_LAYER_TIME_SUMMARY ";
    if (comment.substr(0, tag.size()) != tag)
        return false;
    const std::string_view fields = comment.substr(tag.size());
    ConsistentLayerTimeExportSummary s;
    if (!clt_field(fields, "time_added", s.time_added))
        return false;
    clt_field(fields, "time_off", s.time_off);
    clt_field(fields, "target", s.target);
    s.mode = std::string(clt_word(fields, "mode"));
    float over = 0.f;
    s.over_budget = clt_field(fields, "over_budget", over) && over != 0.f;
    s.valid       = true;
    out           = std::move(s);
    return true;
}

ConsistentLayerTimeSummary compute_consistent_layer_time_summary(const std::vector<ConsistentLayerTimeRecord> &records, float tolerance,
                                                                 const ConsistentLayerTimeExportSummary &export_summary)
{
    ConsistentLayerTimeSummary s;
    s.tolerance = tolerance;
    if (export_summary.valid) {
        s.time_added       = export_summary.time_added;
        s.time_added_known = true;
        s.target_mode      = export_summary.mode;
        s.over_budget      = export_summary.over_budget;
    }
    for (size_t i = 0; i < records.size(); ++i) {
        const ConsistentLayerTimeRecord &r = records[i];
        if (r.state == LayerTimeBandState::None)
            continue;
        if (s.controlled == 0) {
            s.target_min = s.target_max = r.target;
        } else {
            s.target_min = std::min(s.target_min, r.target);
            s.target_max = std::max(s.target_max, r.target);
        }
        ++s.controlled;
        switch (r.state) {
        case LayerTimeBandState::InBand: ++s.in_band; break;
        case LayerTimeBandState::Short:  ++s.short_layers; break;
        case LayerTimeBandState::Long:
            ++s.long_layers;
            if (s.first_long == 0)
                s.first_long = i + 1;
            s.last_long = i + 1;
            break;
        default: ++s.other; break;
        }
        if (r.wait > 0.f) {
            s.wait_total += r.wait;
            ++s.wait_layers;
        }
        if (r.pace >= 0.f)
            ++s.paced_layers;
    }
    return s;
}

std::vector<LayerTimeBandState> consistent_layer_time_states(const std::vector<ConsistentLayerTimeRecord> &records)
{
    std::vector<LayerTimeBandState> out;
    out.reserve(records.size());
    for (const ConsistentLayerTimeRecord &r : records)
        out.push_back(r.state);
    return out;
}

} // namespace Slic3r
