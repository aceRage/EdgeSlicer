#ifndef slic3r_GCode_OverhangRamp_hpp_
#define slic3r_GCode_OverhangRamp_hpp_

#include <limits>
#include <vector>

#include "../Point.hpp"

namespace Slic3r {

// Acceleration near overhangs (overhang_ramp_acceleration): where along an outer wall the lower acceleration applies.
// Pure geometry and speeds, no G-code: GCode::plan_overhang_ramp() feeds it, GCode::_extrude() writes the result.

// The lowest acceleration (mm/s2) the setting asks for. 30 entered for 30 % would make a print several times longer.
constexpr double OVERHANG_RAMP_MIN_ACCELERATION = 500.;
// A wall that prints at least this much slower than its own speed (mm/s) is a slowed stretch.
constexpr double OVERHANG_RAMP_MIN_SLOWDOWN = 10.;
// A change of speed of more than this (mm/s) is a speed step. Smaller ones are not written to the G-code.
constexpr double OVERHANG_RAMP_MIN_STEP = 1.;
// How much longer than the speed change itself the zone is made.
constexpr double OVERHANG_RAMP_MARGIN = 1.25;
// What the zone holds at least on either side of a speed step (mm), so on its slow side too.
constexpr double OVERHANG_RAMP_PAD = 1.;
// Two zones nearer to each other than this (mm) are one: the acceleration is not switched back and forth for less.
constexpr double OVERHANG_RAMP_MIN_GAP = 5.;
// The turn at a move shorter than this (mm) is not read as a corner: its direction is mostly rounding.
constexpr double OVERHANG_RAMP_MIN_CORNER_MOVE = 0.05;

struct OverhangRampMove
{
    double length;     // mm
    double speed;      // mm/s it prints at
    double wall_speed; // mm/s, the wall's own speed there
    // mm/s, the highest speed at which the printer takes the corner where the move starts.
    double corner_speed { std::numeric_limits<double>::infinity() };
};

// mm from the start of the wall.
struct OverhangRampZone
{
    double start;
    double end;
};

// The highest speed (mm/s) at which a printer goes from one direction into the other, both of length 1. `jerk`: mm/s, the
// speed it takes a 90 degree corner at (jerk, or Klipper's square corner velocity). The faster one of the two rules
// firmwares have, so that a corner is not called harder than it is.
double overhang_ramp_corner_speed(const Vec2d &from, const Vec2d &to, double jerk);

// The zones of a wall. A speed step of a slowed stretch (into it, inside it or out of it) has one: on the fast side the
// length the printer needs at `acceleration` (mm/s2) to change between the speeds, with a margin, on the slow side the pad.
// Where the speed is constant for long, slowed or not, there is none. A zone ends at a corner the printer takes no faster
// than the slow side of the step: the speed change ends there, what follows is that corner's own.
// Sorted, apart from each other, inside the wall.
// `closed`: the moves go round a loop, so a zone runs on across its first point (it is then returned as two).
// `width`: the line width. A zone edge within a quarter of it from the end of a move is put there, so that no short move
// is cut off.
std::vector<OverhangRampZone> overhang_ramp_zones(const std::vector<OverhangRampMove> &moves, bool closed, double acceleration, double width);

} // namespace Slic3r

#endif // slic3r_GCode_OverhangRamp_hpp_
