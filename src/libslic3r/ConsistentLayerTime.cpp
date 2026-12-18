#include "ConsistentLayerTime.hpp"
#include "PrintConfig.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace Slic3r {

float consistent_layer_time_effective_target(const PrintConfig &config, const std::vector<unsigned int> &filaments)
{
    if (!config.consistent_layer_time.value || config.consistent_layer_time_target.value <= 0. || config.spiral_mode.value ||
        config.print_sequence.value == PrintSequence::ByObject)
        return 0.f;
    // Stage 1 is single-filament only (owner 2026-12-17): with more than one filament in use the mode does nothing and
    // the G-code is as with it off (Print::validate warns). The layer timer leaves filament change times out, so a
    // multi-filament layer brought to T by it would really take T plus its changes.
    if (filaments.size() > 1)
        return 0.f;
    double target = config.consistent_layer_time_target.value;
    for (const unsigned int filament : filaments)
        if (config.slow_down_for_layer_cooling.get_at(filament))
            target = std::max(target, config.slow_down_layer_time.get_at(filament));
    return float(target);
}

bool consistent_layer_time_tower_requested(const ConfigBase &config)
{
    const auto on = [&config](const char *key) {
        const ConfigOption *opt = config.option(key);
        return opt != nullptr && opt->getBool();
    };
    if (!on("consistent_layer_time") || !on("consistent_layer_time_tower") || on("spiral_mode"))
        return false;
    const ConfigOption *target = config.option("consistent_layer_time_target");
    if (target == nullptr || target->getFloat() <= 0.)
        return false;
    const ConfigOption *sequence = config.option("print_sequence");
    return sequence == nullptr || sequence->getInt() != int(PrintSequence::ByObject);
}

bool consistent_layer_time_tower_possible(const ConfigBase &config, bool type1_tower, size_t used_filaments)
{
    if (!type1_tower || used_filaments != 1 || !consistent_layer_time_tower_requested(config))
        return false;
    const auto on = [&config](const char *key) {
        const ConfigOption *opt = config.option(key);
        return opt != nullptr && opt->getBool();
    };
    // wipe_tower_sparse_layers_skipped() / wipe_tower_sparse_layers_combined() on any config.
    const ConfigOption *timelapse = config.option("timelapse_type");
    const bool          smooth    = timelapse != nullptr && timelapse->getInt() == int(TimelapseType::tlSmooth);
    const bool          skipped   = on("wipe_tower_no_sparse_layers") && !smooth;
    const bool          combined  = on("wipe_tower_sparse_layers_combination") && !skipped && !smooth;
    return !skipped && !combined;
}

namespace {

struct Sample
{
    double f;
    double t;
};

// Finds a factor whose time lies in [lo, hi], with a.f < b.f and a.t >= aim >= b.t (the time is non-increasing in
// the factor). Illinois false position on g = 1 / f: an eligible line takes length / (F f), so the layer time is
// close to linear in 1 / f until the lines clamp, and the search usually lands in two or three timer runs.
// Out of runs: the end inside [lo, hi] if there is one, else the long end (a) when prefer_long, else the end
// closest to aim.
Sample bracket_solve(Sample a, Sample b, double aim, double lo, double hi, bool prefer_long, int &budget,
                     const std::function<double(double)> &eval)
{
    double wa = 1., wb = 1.;
    int    last_replaced = 0;
    while (budget > 0) {
        const double ga = 1. / a.f, gb = 1. / b.f;
        const double ya = (a.t - aim) * wa, yb = (b.t - aim) * wb;
        double g = ya - yb > 1e-12 ? ga + (gb - ga) * ya / (ya - yb) : 0.5 * (ga + gb);
        // Strictly inside the bracket, so every run narrows it.
        const double gmin = std::min(ga, gb), gmax = std::max(ga, gb), margin = 0.01 * (gmax - gmin);
        g = std::clamp(g, gmin + margin, gmax - margin);
        if (!(gmax - gmin > 1e-9))
            break;
        --budget;
        const Sample m{ 1. / g, eval(1. / g) };
        if (m.t >= lo && m.t <= hi)
            return m;
        if (m.t > aim) {
            a  = m;
            wa = 1.;
            if (last_replaced == 1)
                wb *= 0.5;
            last_replaced = 1;
        } else {
            b  = m;
            wb = 1.;
            if (last_replaced == -1)
                wa *= 0.5;
            last_replaced = -1;
        }
    }
    const bool a_in = a.t >= lo && a.t <= hi, b_in = b.t >= lo && b.t <= hi;
    if (a_in)
        return a;
    if (b_in)
        return b;
    if (prefer_long)
        return a;
    return std::abs(a.t - aim) <= std::abs(b.t - aim) ? a : b;
}

} // namespace

const char *consistent_layer_time_status_name(ConsistentLayerTimeStatus status)
{
    switch (status) {
    case ConsistentLayerTimeStatus::Ok:    return "ok";
    case ConsistentLayerTimeStatus::Long:  return "long";
    case ConsistentLayerTimeStatus::Short: return "short";
    }
    return "ok";
}

ConsistentLayerTimeResult solve_consistent_layer_time(double t_raw, const std::function<double(double)> &time_at_factor,
                                                      const ConsistentLayerTimeParams &params)
{
    ConsistentLayerTimeResult res;
    res.time = t_raw;

    const double T     = params.target;
    const double tol   = std::max(0., params.tolerance);
    // The search aims inside a quarter of the tolerance, so the processor's whole-file times (which join the layers'
    // moves) still find the layer inside the band.
    const double acc   = std::max(0.05, 0.25 * tol);
    const double floor_s = std::max(0., params.cooling_floor);
    int          budget = std::max(0, params.max_estimates);

    const auto eval = [&](double f) {
        ++res.estimates;
        return time_at_factor(f);
    };
    const auto take = [&res](const Sample &s) {
        res.factor = s.f;
        res.time   = s.t;
    };
    const Sample raw{ 1., t_raw };

    if (T > 0. && std::abs(t_raw - T) > tol) {
        if (t_raw > T) {
            // Too long: speed the eligible lines up. The aim never goes under the cooling floor.
            const double f_cap = 1. + std::max(0., params.max_speedup);
            if (f_cap > 1. + 1e-9 && budget > 0) {
                --budget;
                const Sample cap{ f_cap, eval(f_cap) };
                const double lo = std::max(T - acc, std::min(floor_s, T));
                const double hi = T + acc;
                if (cap.t > T + tol) {
                    // Unreachable (owner 2026-12-17): the layer is left untouched, status "long". Speeding its inner
                    // features up would change most of a wide part for no gain; later work adds other ways to shorten
                    // such layers.
                } else if (cap.t >= lo)
                    take(cap);
                else
                    take(bracket_solve(raw, cap, 0.5 * (lo + hi), lo, hi, false, budget, eval));
            }
        } else {
            // Too short: slow the eligible lines down.
            const double f_cap = 1. / (1. + std::max(0., params.max_slowdown));
            Sample       cap   = raw;
            if (f_cap < 1. - 1e-9 && budget > 0) {
                --budget;
                cap = Sample{ f_cap, eval(f_cap) };
            }
            if (cap.t >= T - acc) {
                if (cap.t <= T + acc)
                    take(cap);
                else
                    take(bracket_solve(cap, raw, T, T - acc, T + acc, false, budget, eval));
            } else if (cap.t > t_raw + 1e-6)
                // Unreachable (or within the tolerance at the cap): as close as the cap allows.
                take(cap);
        }
    }

    // The cooling floor: a layer the solve leaves under the filament's minimum layer time is slowed further, down to
    // the lines' minimum print speed. Never by the outer wall.
    if (floor_s > 0. && res.time < floor_s - 1e-6 && budget > 0 && params.floor_factor < res.factor) {
        const double acc_floor = std::max(0.05, 0.25 * tol);
        const Sample cur{ res.factor, res.time };
        --budget;
        const Sample deep{ params.floor_factor, eval(params.floor_factor) };
        if (deep.t > cur.t + 1e-6) {
            res.cooling_floor = true;
            if (deep.t <= floor_s + acc_floor)
                take(deep);
            else
                take(bracket_solve(deep, cur, floor_s + 0.5 * acc_floor, floor_s, floor_s + acc_floor, true, budget, eval));
        }
    }

    res.status = consistent_layer_time_status(res.time, T, tol);
    return res;
}

ConsistentLayerTimePace solve_consistent_layer_time_pace(double t_now, double f_min, const std::function<double(double)> &time_at_pace,
                                                         double target, double tolerance, double cooling_floor, int max_estimates)
{
    ConsistentLayerTimePace res;
    res.time = t_now;
    const double tol = std::max(0., tolerance);
    const double acc = std::max(0.05, 0.25 * tol);
    // Review #1528 (e): one-sided at the cooling floor, so a paced layer never ends under the filament's minimum layer
    // time (with the target at that minimum, the usual case, the band is [T, T + acc]).
    const double lo  = std::max(target - acc, std::min(std::max(0., cooling_floor), target));
    const double hi  = target + acc;
    f_min            = std::clamp(f_min, 1e-3, 1.);
    int budget       = std::max(0, max_estimates);
    if (target <= 0. || t_now >= lo || f_min > 1. - 1e-9 || budget <= 0)
        return res;
    const auto eval = [&](double f) {
        ++res.estimates;
        return time_at_pace(f);
    };
    --budget;
    const Sample slow{ f_min, eval(f_min) };
    if (slow.t <= t_now + 1e-6)
        // The loops are no slower at the cap (already at or under the slowest speed): nothing to pace.
        return res;
    if (slow.t <= hi) {
        // Still short (or just in reach) at the slowest pace: the wait covers the rest.
        res.factor = slow.f;
        res.time   = slow.t;
        return res;
    }
    // Out of runs: the long end (over the band rather than under the floor).
    const Sample found = bracket_solve(slow, Sample{ 1., t_now }, 0.5 * (lo + hi), lo, hi, true, budget, eval);
    res.factor = found.f;
    res.time   = found.t;
    return res;
}

ConsistentLayerTimeStatus consistent_layer_time_status(double time, double target, double tolerance)
{
    const double tol = std::max(0., tolerance);
    if (target > 0. && time > target + tol)
        return ConsistentLayerTimeStatus::Long;
    if (target > 0. && time < target - tol)
        return ConsistentLayerTimeStatus::Short;
    return ConsistentLayerTimeStatus::Ok;
}

std::string consistent_layer_time_comment(double t_raw, double target, const ConsistentLayerTimeResult &result)
{
    char buf[200];
    std::snprintf(buf, sizeof(buf), "; CONSISTENT_LAYER_TIME t_raw=%.2f t_out=%.2f target=%.2f speed=%.3f status=%s%s", t_raw,
                  result.time, target, result.factor, consistent_layer_time_status_name(result.status),
                  result.cooling_floor ? " cooling_floor=1" : "");
    std::string out(buf);
    if (result.pace >= 0.) {
        std::snprintf(buf, sizeof(buf), " pace=%.1f", result.pace);
        out += buf;
    }
    if (result.wait >= 0.) {
        std::snprintf(buf, sizeof(buf), " wait=%.2f", result.wait);
        out += buf;
    }
    out += '\n';
    return out;
}

} // namespace Slic3r
