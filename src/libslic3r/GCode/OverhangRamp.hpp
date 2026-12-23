#ifndef slic3r_GCode_OverhangRamp_hpp_
#define slic3r_GCode_OverhangRamp_hpp_

#include <vector>

namespace Slic3r {

// Acceleration near overhangs (overhang_ramp_acceleration): where along an outer wall the lower acceleration applies.
// Pure geometry and speeds, no G-code: GCode::plan_overhang_ramp() feeds it, GCode::_extrude() writes the result.

// A wall that prints at least this much slower than its own speed (mm/s) is a slowed stretch.
constexpr double OVERHANG_RAMP_MIN_SLOWDOWN = 10.;
// How much longer than the speed change itself the zone is made, on either side.
constexpr double OVERHANG_RAMP_MARGIN = 1.25;
// Two zones nearer to each other than this (mm) are one: the acceleration is not switched back and forth for less.
constexpr double OVERHANG_RAMP_MIN_GAP = 2.;

struct OverhangRampMove
{
    double length;     // mm
    double speed;      // mm/s it prints at
    double wall_speed; // mm/s, the wall's own speed there
};

// mm from the start of the wall.
struct OverhangRampZone
{
    double start;
    double end;
};

// The zones of a wall: every slowed stretch, plus on both sides the length the printer needs at `acceleration` (mm/s2) to
// change between the speeds, with a margin. Sorted, apart from each other, inside the wall.
// `closed`: the moves go round a loop, so a zone runs on across its first point (it is then returned as two).
// `width`: the line width. A zone edge within a quarter of it from the end of a move is put there, so that no short move
// is cut off.
std::vector<OverhangRampZone> overhang_ramp_zones(const std::vector<OverhangRampMove> &moves, bool closed, double acceleration, double width);

} // namespace Slic3r

#endif // slic3r_GCode_OverhangRamp_hpp_
