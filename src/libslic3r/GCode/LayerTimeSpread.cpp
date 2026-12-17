#include "LayerTimeSpread.hpp"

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

} // namespace Slic3r
