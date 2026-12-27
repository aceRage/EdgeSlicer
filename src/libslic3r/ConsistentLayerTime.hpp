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

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r {

class ConfigBase;
class PrintConfig;

// PR 4: the mode asks for the single-filament time tower: consistent_layer_time and consistent_layer_time_tower on,
// a target above 0 or the automatic target (0, PR 7; not in Low RAM mode, which refuses it), no spiral vase, not
// printing by object. Reads any config (a DynamicPrintConfig before normalize_fdm_2 too). Whether the plate then gets one also needs enable_prime_tower
// (Print::consistent_layer_time_tower()).
bool consistent_layer_time_tower_requested(const ConfigBase &config);

// The one rule that decides whether a plate prints the time tower (review #1528 (c)): requested, exactly one filament
// in use (stage 1, owner 2026-12-17: never on a multi-filament print), and every tower layer printed (sparse layers
// neither skipped nor combined). Either tower type: Type 1 (Bambu-style, PR 4) or Type 2 (WipeTower2, PR 5). Print::
// consistent_layer_time_tower() and normalize_fdm_2's keep-the-tower rule both call it.
bool consistent_layer_time_tower_possible(const ConfigBase &config, size_t used_filaments);

// PR 4: the comment lines around the time tower's paced loops. Between them, every extrusion move that names a feed
// rate may be slowed down to the pace (F = min(own, pace)); moves without one follow it. The tower writes the first
// extrusion of a paced stretch and the first move after it with an explicit F.
inline constexpr const char *CLT_PACE_START_TAG = ";CLT_PACE_START";
inline constexpr const char *CLT_PACE_END_TAG   = ";CLT_PACE_END";

// Appended to a ";_EXTRUDE_SET_SPEED" comment by the generator for a segment it slowed below its path's own speed
// (overhang and curled-perimeter slowdowns): the mode never retimes such a block. Written only while the mode acts;
// CoolingBuffer strips it.
inline constexpr const char *CLT_FIXED_SPEED_MARKER = ";_CLT_FIXED";

// PR 7 (task B): around G-code that only the mode prints - the single-filament time tower's visits, the move over it
// and the mode's wait block. CoolingBuffer times each layer without them (and with the filament's own cooling
// slowdown) for the "Time added" baseline: the same print with the mode off. Written only while the mode acts.
inline constexpr const char *CLT_ONLY_START_TAG = ";CLT_ONLY_START";
inline constexpr const char *CLT_ONLY_END_TAG   = ";CLT_ONLY_END";

// The target a print uses, in seconds: consistent_layer_time_target raised to the longest slow_down_layer_time of the
// given filaments (0-based) whose cooling slowdown is on (design 6.1: the mode never undercuts a filament's cooling
// floor). 0 when the mode is off or does nothing in this print: spiral vase, printing by object, more than one
// filament in use (stage 1 is single-filament only), or a target of 0 (automatic: see consistent_layer_time_auto()).
float consistent_layer_time_effective_target(const PrintConfig &config, const std::vector<unsigned int> &filaments);

// The mode is on where it cannot even out the speeds (more than one filament in use, or printing by object) but can still
// make short layers wait. Not in spiral vase mode. The wait itself may be off: see consistent_layer_time_wait_target().
bool consistent_layer_time_wait_only(const PrintConfig &config, const std::vector<unsigned int> &filaments);
// There: the seconds a short layer waits up to, else 0. consistent_layer_time_target raised to the cooling floor; with
// the automatic target (0), which needs the single-filament solver, the cooling floor itself. 0 when the wait is off or
// nothing gives a time. Cooling slowdown, speeds and fan stay as with the mode off (consistent_layer_time_effective_target()
// is 0 there).
float consistent_layer_time_wait_target(const PrintConfig &config, const std::vector<unsigned int> &filaments);

// PR 7: the longest slow_down_layer_time of the given filaments whose cooling slowdown is on (0 if none): the lowest
// target the mode ever uses.
float consistent_layer_time_cooling_floor(const PrintConfig &config, const std::vector<unsigned int> &filaments);

// PR 7 (design 5.2, 6.1): the mode acts with an automatic target: on, target 0, not spiral vase, not by object, one
// filament, and not in Low RAM mode (the automatic target buffers the whole print; Low RAM refuses it, and the mode
// then does nothing, with a notice asking for a target).
bool consistent_layer_time_auto(const PrintConfig &config, const std::vector<unsigned int> &filaments);
// The automatic target is asked for (mode on, target 0) and refused because Low RAM mode is on. Reads
// low_memory_mode().
bool consistent_layer_time_auto_refused_low_ram(const ConfigBase &config);

// PR 7: what the probe pass measured for one layer, in seconds, by CoolingBuffer's layer timer.
struct ConsistentLayerTimeProbe
{
    // The layer is one the mode controls (start layer and above).
    bool   controlled = false;
    // Controlled layers: as written (inner features at factor 1, tower loops at their speed, no wait), and at the
    // fastest the solver may make it (inner features at the speed-up cap). t_max: the slowest without a wait (inner
    // features at the slowdown cap, tower loops at their slowest); infinity when the layer has a wait block.
    double t_raw  = 0.;
    double t_min  = 0.;
    double t_max  = 0.;
    // A layer the mode does not control: its time as it is printed (its tower included).
    double t_on   = 0.;
    // The layer as a print with the mode off would print it: no time tower, no wait, the filament's own cooling
    // slowdown (the "Time added" baseline, PR 7 task B).
    double t_off  = 0.;
};

struct ConsistentLayerTimeAutoParams
{
    // consistent_layer_time_auto_percentile / 100: the share of the controlled layers the target must reach.
    double share          = 0.9;
    double tolerance      = 2.;
    // The filaments' cooling floor (consistent_layer_time_cooling_floor()).
    double cooling_floor  = 0.;
    // consistent_layer_time_max_time_increase / 100, against the mode-off time of the layers.
    double max_increase   = 1.;
    // The ramp's largest change between neighbouring controlled layers (design 6.3: 2 %).
    double ramp_variation = 0.02;
};

struct ConsistentLayerTimeAutoPlan
{
    // The constant target the share asks for, rounded up to 0.1 s, at or above the cooling floor.
    double              target = 0.;
    // One target per probe (0 for a layer the mode does not control): the constant target, or the ramp's.
    std::vector<double> targets;
    bool                ramp = false;
    // The time the constant target would add, and the time the plan adds (the ramp's when ramp), against the
    // mode-off time of the layers (base), all predicted from the probes.
    double              added_constant = 0.;
    double              added          = 0.;
    double              base           = 0.;
    // The plan still adds more than the budget (a ramp over the budget: no further fallback).
    bool                over_budget = false;
};

// The time a controlled layer ends with at target T (the solver's outcome, predicted from the probe): a layer that
// cannot get within the tolerance even at the speed-up cap is left as it is (long); a layer longer than the band is
// brought to T; one in the band stays; a shorter one is brought to T, or only up to its t_max without a wait.
double consistent_layer_time_predict(const ConsistentLayerTimeProbe &probe, double target, double tolerance);

// Design 6.1 / 6.3 (D4, D6): the automatic target. T = the share-th smallest t_min of the controlled layers minus the
// tolerance (so that share of the layers reach the band), rounded up to 0.1 s and raised to the cooling floor (and
// to 1 s). If holding T adds more than max_increase of the mode-off time, a ramp: per layer, the target follows the
// layers down, never above T and never changing more than ramp_variation between neighbouring controlled layers (the
// layer time speed smoothing's slowdown solver over the layers' lowest reachable targets).
ConsistentLayerTimeAutoPlan plan_consistent_layer_time_auto(const std::vector<ConsistentLayerTimeProbe> &probes,
                                                            const ConsistentLayerTimeAutoParams &params);

// The comment after the layers while the mode acts, ending with '\n':
// "; CONSISTENT_LAYER_TIME_SUMMARY time_added=140.2 time_off=1612.0 target=13.40 mode=auto"
// mode: manual / auto / ramp; " over_budget=1" when a ramp still adds more than the budget. time_added is the print
// time with the mode on minus the same print with it off (both by the layer timer: start G-code and prepare time are
// never in it); time_off is the mode-off time of the layers.
std::string consistent_layer_time_summary_comment(double time_added, double time_off, double target, const char *mode, bool over_budget);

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
    // PR 4: the speed cap of the time tower's paced loops, mm/s, as the layer prints them; < 0 when the layer has no
    // paced loops (the comment then has no pace field).
    double                    pace = -1.;
};

struct ConsistentLayerTimePace
{
    // The pace as a share of the loops' normal speed, in [f_min, 1]; 1 = untouched.
    double factor    = 1.;
    // Layer time at that pace.
    double time      = 0.;
    int    estimates = 0;
};

// PR 4: the pace of the time tower's loops for a layer that takes t_now seconds with them at their normal speed and is
// still short of the target. time_at_pace(f) is the layer time with the loops capped at f times their normal speed;
// f_min is the slowest share allowed (the slowest tower speed over the normal one). The pace aims inside a quarter of
// the tolerance of the target, as the inner-feature solve does, but never under cooling_floor (the filament's minimum
// layer time, <= target): the band is [max(target - acc, cooling_floor), target + acc], and out of runs the search
// keeps its long end. A layer that is still short at f_min is left there (the wait covers the rest), a layer already
// in the band or longer is left at 1.
ConsistentLayerTimePace solve_consistent_layer_time_pace(double t_now, double f_min, const std::function<double(double)> &time_at_pace,
                                                         double target, double tolerance, double cooling_floor = 0.,
                                                         int max_estimates = 6);

// t_raw: the layer time at factor 1. time_at_factor(f): the layer time with the eligible lines at factor f.
ConsistentLayerTimeResult solve_consistent_layer_time(double t_raw, const std::function<double(double)> &time_at_factor,
                                                      const ConsistentLayerTimeParams &params);

// The per-layer G-code comment, ending with '\n':
// "; CONSISTENT_LAYER_TIME t_raw=12.30 t_out=20.10 target=20.00 speed=0.612 status=ok"
// plus " cooling_floor=1" when the cooling floor applied, " pace=12.5" (mm/s, the tower loops' speed cap) when the
// layer has paced tower loops, and " wait=4.20" (seconds, included in t_out) when the wait is on.
std::string consistent_layer_time_comment(double t_raw, double target, const ConsistentLayerTimeResult &result);

} // namespace Slic3r
