#pragma once

// EDGE (consistent layer time, design tests/design_consistent_layer_time.md, PR 1): how inconsistent the
// layer times of a print are, before anything changes them. Pure maths on the per-layer estimate table
// (PrintEstimatedStatistics::Mode::layers_times, or libvgcode's per-layer times in the preview), so the
// G-code comment written by the GCodeProcessor post-process and the preview legend line read the same numbers.

#include <cstddef>
#include <string>
#include <string_view>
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

// EDGE (consistent layer time PR 6, design 9.2): the preview side of the mode. The G-code stage writes one
// "; CONSISTENT_LAYER_TIME t_raw=.. t_out=.. target=.. speed=.. status=..[ cooling_floor=1][ pace=..][ wait=..]"
// line per controlled layer (consistent_layer_time_comment()). The GCodeProcessor reads them back into one record
// per layer, so the Layer Time legend and the layer slider strip work for a fresh slice and a loaded G-code alike.

// The layer's state as the slicer solved it (the comment's status).
enum class LayerTimeBandState : unsigned char {
    None,    // no comment: not a controlled layer (mode off, below the start layer, first layer)
    InBand,  // status=ok: within target +- tolerance
    Short,   // status=short: still under the band (no wait or tower left to fill it)
    Long,    // status=long: over the band even at the speed-up cap, left untouched (unreachable long layer)
    Other,   // a status this build does not know (a newer slicer's file)
};

struct ConsistentLayerTimeRecord
{
    float              t_raw{ 0.f };
    float              t_out{ 0.f };
    float              target{ 0.f };
    float              speed{ 1.f };
    // Optional fields: < 0 when the comment has none.
    float              pace{ -1.f };
    float              wait{ -1.f };
    bool               cooling_floor{ false };
    LayerTimeBandState state{ LayerTimeBandState::None };
};

// Parses one comment. Accepts the line with or without the leading ';' and spaces (the processor hands its tag
// reader the comment without the ';'). Only "CONSISTENT_LAYER_TIME t_raw=" lines are taken: the wait block's
// ";CONSISTENT_LAYER_TIME_WAIT..." tags are not records. Numbers are read with '.' as the decimal point whatever the
// locale. Returns false (and leaves out alone) when the line is not a record or t_out / target are missing.
bool parse_consistent_layer_time_comment(std::string_view comment, ConsistentLayerTimeRecord &out);

// EDGE (consistent layer time PR 7): the "; CONSISTENT_LAYER_TIME_SUMMARY time_added=.. time_off=.. target=.. mode=..[
// over_budget=1]" line the G-code stage writes after the layers (consistent_layer_time_summary_comment()).
struct ConsistentLayerTimeExportSummary
{
    bool        valid{ false };
    // Seconds: the print time with the mode on minus the same print with it off, and the mode-off time of the layers.
    float       time_added{ 0.f };
    float       time_off{ 0.f };
    float       target{ 0.f };
    // "manual", "auto" or "ramp".
    std::string mode;
    bool        over_budget{ false };
};

// Parses the summary line (with or without the leading ';' and spaces). False (out untouched) for any other line.
bool parse_consistent_layer_time_summary(std::string_view comment, ConsistentLayerTimeExportSummary &out);

struct ConsistentLayerTimeSummary
{
    // Layers with a record (index = layer, as the preview's layer slider counts them, 0-based).
    size_t controlled{ 0 };
    size_t in_band{ 0 };
    size_t short_layers{ 0 };
    size_t long_layers{ 0 };
    size_t other{ 0 };
    // 1-based layer numbers of the first and the last long layer (0 = none).
    size_t first_long{ 0 };
    size_t last_long{ 0 };
    // The target of the records (min and max: one value unless a later PR varies it per layer).
    float  target_min{ 0.f };
    float  target_max{ 0.f };
    // From the config (consistent_layer_time_tolerance); < 0 when the file does not carry it.
    float  tolerance{ -1.f };
    // Seconds: the waits written, and the time the mode added: the print time with the mode on minus the same print
    // with it off (PR 7, from the summary line; negative when the speed-up took out more than the mode put in).
    // time_added_known is false for a G-code without the summary line (made before PR 7): the preview then shows no
    // figure rather than the old sum of t_out - t_raw, which left out the cooling slowdown a mode-off print has.
    float  wait_total{ 0.f };
    size_t wait_layers{ 0 };
    float  time_added{ 0.f };
    bool   time_added_known{ false };
    // PR 7: how the target was chosen ("manual", "auto", "ramp"; empty without the summary line).
    std::string target_mode;
    bool   over_budget{ false };
    // Layers whose time tower loops were paced (pace= field).
    size_t paced_layers{ 0 };

    bool  valid() const { return controlled > 0; }
    float in_band_percent() const { return controlled > 0 ? 100.f * float(in_band) / float(controlled) : 0.f; }
};

// records: one entry per layer (state None for a layer without a comment). tolerance: < 0 when unknown.
// export_summary: the summary line, if the G-code has one (time added, target mode).
ConsistentLayerTimeSummary compute_consistent_layer_time_summary(const std::vector<ConsistentLayerTimeRecord> &records, float tolerance,
                                                                 const ConsistentLayerTimeExportSummary &export_summary = {});

// The per-layer states of the records, for the layer slider strip.
std::vector<LayerTimeBandState> consistent_layer_time_states(const std::vector<ConsistentLayerTimeRecord> &records);

} // namespace Slic3r
