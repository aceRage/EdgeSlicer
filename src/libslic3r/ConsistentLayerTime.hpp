#pragma once

// EDGE (consistent layer time, tests/design_consistent_layer_time.md, PR 2): the per-layer solver of the G stage.
//
// One layer at a time (streaming, no whole-print buffer). The caller owns the layer's G-code and an exact timer for
// it (CoolingBuffer's processor-based layer timer, the one the cooling slowdown uses); this file only decides which
// factor to try next. A factor f scales the speed of the layer's eligible lines (inner walls, sparse and internal
// solid infill, support body); every other line - the outer wall above all - keeps its speed, so the layer time is
// t(f) = t_fixed + t_flexible(f), non-increasing in f. Each line is also clamped by the caller (the filament's
// maximum volumetric speed when sped up, its minimum print speed when slowed down), so t(f) flattens where every
// eligible line is clamped.
//
// Order (design 6.2, PR 2 has inner-feature speed only):
//  - within the tolerance: left alone (one estimate);
//  - too long: speed up, f in [1, 1 + max_speedup]; still too long at the cap = "long", left untouched (factor 1,
//    owner 2026-12-17: no speed-up at all for a layer that cannot reach the target);
//  - too short: slow down, f in [1 / (1 + max_slowdown), 1]; still too short at the cap = "short", left at the cap,
//    unless the layer is then still under the filament's cooling floor (its minimum layer time): there the eligible
//    lines are slowed further, down to their minimum print speed, until the floor is reached. That keeps the cooling
//    the filament's slowdown gives today, without the outer wall (which today's slowdown also slows).

#include <functional>
#include <string>
#include <vector>

namespace Slic3r {

class PrintConfig;

// Appended to a ";_EXTRUDE_SET_SPEED" comment by the generator for a segment it slowed below its path's own speed
// (overhang and curled-perimeter slowdowns): the mode never retimes such a block. Written only while the mode acts;
// CoolingBuffer strips it.
inline constexpr const char *CLT_FIXED_SPEED_MARKER = ";_CLT_FIXED";

// The target a print uses, in seconds: consistent_layer_time_target raised to the longest slow_down_layer_time of the
// given filaments (0-based) whose cooling slowdown is on (design 6.1: the mode never undercuts a filament's cooling
// floor). 0 when the mode is off or does nothing in this print: target 0 (automatic, not available before PR 7),
// spiral vase, printing by object, or more than one filament in use (stage 1 is single-filament only).
float consistent_layer_time_effective_target(const PrintConfig &config, const std::vector<unsigned int> &filaments);

enum class ConsistentLayerTimeStatus {
    // Within the tolerance of the target.
    Ok,
    // Longer than the target + tolerance even at the speed-up cap: left untouched.
    Long,
    // Shorter than the target - tolerance even at the slowdown cap (and the cooling floor, if it applied).
    Short,
};

const char *consistent_layer_time_status_name(ConsistentLayerTimeStatus status);

// The status of a layer of `time` seconds for `target` and `tolerance` (target 0: always Ok).
ConsistentLayerTimeStatus consistent_layer_time_status(double time, double target, double tolerance);

struct ConsistentLayerTimeParams
{
    // Seconds.
    double target    = 0.;
    double tolerance = 2.;
    // 0.5 = up to 1.5 x speed of the eligible lines.
    double max_speedup  = 0.5;
    // 1.0 = down to 1 / 2 of the speed of the eligible lines.
    double max_slowdown = 1.0;
    // The filament's minimum layer time (slow_down_layer_time) when its cooling slowdown is on, else 0. A layer still
    // under it after the slowdown cap is slowed further (factor down to floor_factor, the lines clamp at their
    // minimum print speed) until it reaches it.
    double cooling_floor = 0.;
    double floor_factor  = 0.02;
    // Timer runs after the first (the caller's own run at factor 1 is not counted).
    int    max_estimates = 8;
};

struct ConsistentLayerTimeResult
{
    // Factor for the eligible lines: > 1 faster, < 1 slower, 1 untouched.
    double                    factor = 1.;
    // Layer time at that factor, by the caller's timer.
    double                    time   = 0.;
    ConsistentLayerTimeStatus status = ConsistentLayerTimeStatus::Ok;
    // The cooling floor slowed the layer past max_slowdown.
    bool                      cooling_floor = false;
    // Timer runs used, not counting the run at factor 1.
    int                       estimates = 0;
    // PR 3: the wait at the end of the layer, in seconds, included in `time`; < 0 when the wait is off (the comment
    // then has no wait field).
    double                    wait = -1.;
};

// t_raw: the layer time at factor 1. time_at_factor(f): the layer time with the eligible lines at factor f.
ConsistentLayerTimeResult solve_consistent_layer_time(double t_raw, const std::function<double(double)> &time_at_factor,
                                                      const ConsistentLayerTimeParams &params);

// The per-layer G-code comment, ending with '\n':
// "; CONSISTENT_LAYER_TIME t_raw=12.30 t_out=20.10 target=20.00 speed=0.612 status=ok"
// plus " cooling_floor=1" when the cooling floor applied, and " wait=4.20" (seconds, included in t_out) when the
// wait is on.
std::string consistent_layer_time_comment(double t_raw, double target, const ConsistentLayerTimeResult &result);

} // namespace Slic3r
