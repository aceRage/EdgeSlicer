#pragma once

// EDGE (consistent layer time, design tests/design_consistent_layer_time.md, PR 1): how inconsistent the
// layer times of a print are, before anything changes them. Pure maths on the per-layer estimate table
// (PrintEstimatedStatistics::Mode::layers_times, or libvgcode's per-layer times in the preview), so the
// G-code comment written by the GCodeProcessor post-process and the preview legend line read the same numbers.

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r {

struct LayerTimeSpread
{
    // Entries in the input table (one per layer of the G-code).
    size_t total_layers{ 0 };
    // Layers counted: the first and the last layer are left out (the first carries the machine start G-code
    // and its own first-layer speeds, the last carries the machine end G-code), and so are layers with no
    // time. 0 = nothing to report.
    size_t layers{ 0 };
    // 1-based layer numbers of the counted range (as the layer slider shows them).
    size_t first_layer{ 0 };
    size_t last_layer{ 0 };

    float  min{ 0.f };
    float  p10{ 0.f };
    float  median{ 0.f };
    float  p90{ 0.f };
    float  max{ 0.f };
    // 1-based layer numbers of the shortest and the longest counted layer (the first one on a tie).
    size_t min_layer{ 0 };
    size_t max_layer{ 0 };

    // Half width of the band around the median, in seconds, and the counted layers inside it (|t - median| <= band).
    float  band{ 2.f };
    size_t in_band{ 0 };

    bool  valid() const { return layers > 0; }
    // Share of the counted layers within the band, 0..100.
    float in_band_percent() const { return layers > 0 ? 100.f * float(in_band) / float(layers) : 0.f; }
    // Longest over shortest counted layer; 0 when the shortest layer has no time.
    float max_over_min() const { return min > 0.f ? max / min : 0.f; }
};

// Percentile of an ascending sorted table, linear interpolation between the closest ranks
// (position p * (n - 1), as numpy's default). p is clamped to 0..1; an empty table gives 0.
float layer_time_percentile(const std::vector<float> &sorted, float p);

// The spread of a per-layer time table (seconds, index = layer). band_s: half width of the "in band" check.
LayerTimeSpread compute_layer_time_spread(const std::vector<float> &layer_times, float band_s = 2.f);

// The G-code comment line, ending with '\n'. One line, "; layer time spread: ...", with no " = " so no
// "; key = value" config reader takes it for a setting.
std::string format_layer_time_spread_comment(const LayerTimeSpread &spread);

} // namespace Slic3r
