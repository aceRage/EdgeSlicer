#include "OverhangRamp.hpp"

#include <algorithm>
#include <cmath>

namespace Slic3r {

namespace {

bool is_slowed(const OverhangRampMove &move) { return move.wall_speed - move.speed >= OVERHANG_RAMP_MIN_SLOWDOWN - 1e-3; }

// The length the printer needs from the end of a slowed stretch, left at the squared speed `v2`, to the wall's speed:
// through the moves after `last` with step 1, or backwards through those before it with step -1.
double lead_length(const std::vector<OverhangRampMove> &moves, bool closed, size_t last, int step, double v2, double acceleration)
{
    const int n      = int(moves.size());
    double    length = 0.;
    for (int k = 1; k < n; ++k) {
        int i = int(last) + step * k;
        if (i < 0 || i >= n) {
            if (!closed)
                break;
            i = (i + n) % n;
        }
        if (is_slowed(moves[i]))
            break; // the next stretch: its own zone goes on from here
        const double need = (moves[i].speed * moves[i].speed - v2) / (2. * acceleration);
        if (need <= moves[i].length)
            return length + std::max(need, 0.);
        length += moves[i].length;
        v2 += 2. * acceleration * moves[i].length;
    }
    return length;
}

} // namespace

std::vector<OverhangRampZone> overhang_ramp_zones(const std::vector<OverhangRampMove> &moves, bool closed, double acceleration, double width)
{
    std::vector<OverhangRampZone> zones;
    const size_t                  n = moves.size();
    if (n == 0 || !(acceleration > 0.) || std::none_of(moves.begin(), moves.end(), is_slowed))
        return zones;

    // The ends of the moves.
    std::vector<double> ends(n + 1, 0.);
    for (size_t i = 0; i < n; ++i)
        ends[i + 1] = ends[i] + moves[i].length;
    const double total = ends.back();

    // Start behind a move at the wall's own speed, so that no stretch is cut in two by the start of a loop.
    size_t first = 0;
    if (closed) {
        while (first < n && is_slowed(moves[first]))
            ++first;
        if (first == n)
            return { { 0., total } };
    }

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

    for (size_t k = 0; k < n;) {
        if (!is_slowed(moves[(first + k) % n])) {
            ++k;
            continue;
        }
        const size_t from   = first + k;
        size_t       to     = from; // the last move of the stretch
        double       length = 0.;
        for (; k < n && is_slowed(moves[(first + k) % n]); ++k) {
            to = first + k;
            length += moves[to % n].length;
        }
        const double start = ends[from % n] - OVERHANG_RAMP_MARGIN * lead_length(moves, closed, from % n, -1, in2[from % n], acceleration);
        const double end   = ends[from % n] + length + OVERHANG_RAMP_MARGIN * lead_length(moves, closed, to % n, 1, out2[to % n], acceleration);
        if (!closed)
            add(start, end);
        else if (end - start >= total)
            return { { 0., total } };
        else {
            add(start, end);
            if (start < 0.)
                add(start + total, total);
            if (end > total)
                add(0., end - total);
        }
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
