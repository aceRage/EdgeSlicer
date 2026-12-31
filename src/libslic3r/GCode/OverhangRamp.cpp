#include "OverhangRamp.hpp"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "libslic3r/libslic3r.h"

namespace Slic3r {

namespace {

bool is_slowed(const OverhangRampMove &move) { return move.wall_speed - move.speed >= OVERHANG_RAMP_MIN_SLOWDOWN - 1e-3; }

// The part of a zone on the fast side of a speed step: what the head needs from the squared speed `v2`, which it has at the
// step, to the speed of the moves there, with the margin. Those are `first` and the moves after it with step 1, or before
// it with step -1. It ends at the first corner that is taken no faster than the head is at the step. That can be less than
// the speed on the slow side: after several small steps the head is still behind.
double lead_length(const std::vector<OverhangRampMove> &moves, bool closed, size_t first, int step, double v2, double acceleration)
{
    const int    n          = int(moves.size());
    const double step_speed = std::sqrt(v2) + EPSILON;
    double       walked     = 0.;
    double       lead       = std::numeric_limits<double>::infinity();
    for (int k = 0; k < n && walked < lead; ++k) {
        int i = int(first) + step * k;
        if (i < 0 || i >= n) {
            if (!closed)
                break;
            i = (i + n) % n;
        }
        // The corner the head comes to before this move.
        if (moves[step > 0 ? i : (i + 1) % n].corner_speed <= step_speed)
            return walked;
        if (std::isinf(lead)) {
            const double need = (moves[i].speed * moves[i].speed - v2) / (2. * acceleration);
            if (need <= moves[i].length)
                lead = std::max(OVERHANG_RAMP_MARGIN * (walked + std::max(need, 0.)), OVERHANG_RAMP_PAD);
            v2 += 2. * acceleration * moves[i].length;
        }
        walked += moves[i].length;
    }
    return std::isinf(lead) ? std::max(OVERHANG_RAMP_MARGIN * walked, OVERHANG_RAMP_PAD) : lead;
}

} // namespace

double overhang_ramp_corner_speed(const Vec2d &from, const Vec2d &to, double jerk)
{
    const double change = (to - from).norm(); // 2 * sin(turn / 2)
    if (change < 1e-6)
        return std::numeric_limits<double>::infinity();
    // Jerk: the speed of either axis may change by that much at once. At most, for a turn that both axes share.
    const double by_jerk = std::sqrt(2.) / change;
    // Junction deviation, as Klipper derives it from the square corner velocity.
    const double cos_half = std::sqrt(std::max(0., 1. - 0.25 * change * change));
    const double by_deviation = std::sqrt((std::sqrt(2.) - 1.) * cos_half / std::max(1. - cos_half, 1e-12));
    return jerk * std::max(by_jerk, by_deviation);
}

std::vector<OverhangRampZone> overhang_ramp_zones(const std::vector<OverhangRampMove> &all_moves, bool closed, double acceleration, double width)
{
    std::vector<OverhangRampZone> zones;
    // Moves of no length have no speed.
    std::vector<OverhangRampMove> moves;
    std::copy_if(all_moves.begin(), all_moves.end(), std::back_inserter(moves), [](const OverhangRampMove &move) { return move.length > EPSILON; });
    const size_t n = moves.size();
    if (!(acceleration > 0.) || std::none_of(moves.begin(), moves.end(), is_slowed))
        return zones;

    // The ends of the moves.
    std::vector<double> ends(n + 1, 0.);
    for (size_t i = 0; i < n; ++i)
        ends[i + 1] = ends[i] + moves[i].length;
    const double total = ends.back();

    // The squared speed the head can have, at `acceleration`, where it leaves a move and (backwards) where it enters one: a
    // short, faster move after a slow stretch is not printed at its full speed. Twice round a loop.
    std::vector<double> out2(n), in2(n);
    for (size_t i = 0; i < (closed ? 2 * n : n); ++i) {
        const auto pass = [&moves, acceleration, i, n](std::vector<double> &speed2, size_t move, size_t from) {
            const double own2 = moves[move].speed * moves[move].speed;
            speed2[move]      = i == 0 ? own2 : std::min(own2, speed2[from] + 2. * acceleration * moves[move].length);
        };
        const size_t back = n - 1 - i % n;
        pass(out2, i % n, (i + n - 1) % n);
        pass(in2, back, (back + 1) % n);
    }

    const double snap = 0.25 * width;
    const auto   add  = [&zones, &ends, total, snap](double start, double end) {
        const auto to_move_end = [&ends, snap](double pos) {
            auto next = std::lower_bound(ends.begin(), ends.end(), pos);
            if (next == ends.end())
                return ends.back();
            double nearest = *next;
            if (next != ends.begin() && pos - *(next - 1) < nearest - pos)
                nearest = *(next - 1);
            return std::abs(nearest - pos) <= snap ? nearest : pos;
        };
        start = to_move_end(std::max(start, 0.));
        end   = to_move_end(std::min(end, total));
        if (end > start)
            zones.push_back({ start, end });
    };

    // The speed steps: at the start of each move, but for the first one of an open wall.
    for (size_t i = closed ? 0 : 1; i < n; ++i) {
        const size_t before = (i + n - 1) % n;
        const double change = moves[i].speed - moves[before].speed;
        if (std::abs(change) <= OVERHANG_RAMP_MIN_STEP || (!is_slowed(moves[i]) && !is_slowed(moves[before])))
            continue;
        const double lead = change > 0. ? lead_length(moves, closed, i, 1, out2[before], acceleration) :
                                          lead_length(moves, closed, before, -1, in2[i], acceleration);
        if (lead <= 0.)
            continue; // the step is at such a corner
        const double start = ends[i] - (change > 0. ? OVERHANG_RAMP_PAD : lead);
        const double end   = ends[i] + (change > 0. ? lead : OVERHANG_RAMP_PAD);
        if (closed && end - start >= total)
            return { { 0., total } };
        add(start, end);
        if (closed && start < 0.)
            add(start + total, total);
        if (closed && end > total)
            add(0., end - total);
    }

    std::sort(zones.begin(), zones.end(), [](const OverhangRampZone &a, const OverhangRampZone &b) { return a.start < b.start; });
    std::vector<OverhangRampZone> merged;
    for (const OverhangRampZone &zone : zones)
        if (!merged.empty() && zone.start - merged.back().end < OVERHANG_RAMP_MIN_GAP)
            merged.back().end = std::max(merged.back().end, zone.end);
        else
            merged.push_back(zone);
    // The same across the first point of a loop.
    if (closed && !merged.empty() && merged.front().start + (total - merged.back().end) < OVERHANG_RAMP_MIN_GAP) {
        merged.front().start = 0.;
        merged.back().end    = total;
    }
    return merged;
}

} // namespace Slic3r
