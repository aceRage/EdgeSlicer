#ifndef slic3r_GCode_ExtruderReachCheck_hpp_
#define slic3r_GCode_ExtruderReachCheck_hpp_

// After export: the finished G-code against what each nozzle of a printer with several nozzles reaches (ExtruderAreas).
//
// The checks before slicing (Print::validate) and the filament grouping look at the objects only. Support, brim and
// skirt are laid later and can end up in a strip their nozzle does not reach. Idea and rules after Bambu Studio's
// GCodeProcessor::check_multi_extruder_gcode_valid(); this one tests every point instead of a bounding box per object.

#include "../ExtruderAreas.hpp"
#include "../Point.hpp"
#include "GCodeProcessor.hpp"

#include <functional>
#include <optional>
#include <vector>

namespace Slic3r {

class Print;

enum class ReachPart { Walls, Infill, Support, Brim, Skirt };

// The part a role belongs to; none for what is not checked: custom G-code and the prime tower, which has its own check.
std::optional<ReachPart> reach_part_of(ExtrusionRole role);

// What one nozzle prints of one part with one filament where it cannot reach.
struct ReachMiss
{
    int                filament = -1; // 0-based
    int                extruder = -1; // 0-based
    ReachPart          part     = ReachPart::Walls;
    size_t             moves    = 0;
    double             outside  = 0.; // mm, the furthest
    Vec3d              furthest = Vec3d::Zero(); // plate-local
    std::vector<Vec2d> spots;  // plate-local, about one per 5 mm, to find the objects by
};

struct ReachCheckResult
{
    size_t                 moves_checked = 0;
    std::vector<ReachMiss> misses; // in the order they are printed
};

// Slack at the edge of a nozzle's area and height: what the checks before slicing allow (footprint_within(),
// PrintObject::detect_extruder_geometric_unprintables()), so what they let pass is not refused here.
constexpr double REACH_TOLERANCE_XY = 0.1;
constexpr double REACH_TOLERANCE_Z  = 0.01;

// `moves` are in the plate grid, `areas` plate-local. `extruder_of` gives the 0-based extruder of a 0-based filament on
// a 0-based layer, -1 when unknown (not checked).
ReachCheckResult find_reach_misses(const std::vector<GCodeProcessorResult::MoveVertex> &moves, const ExtruderAreas &areas,
                                   const Vec2d &plate_origin, const std::function<int(int, int)> &extruder_of);

// Whether the check runs for this print: Bambu's grouping printers with a strip or a height only one nozzle reaches, and
// printers whose filaments keep their own tool (Sovol M1D) when the tools reach different parts of the bed, or when Copy or
// Mirror keeps a part of it free (Print::fixed_tool_areas()).
bool extruder_reach_check_applies(const Print &print);

// Throws SlicingError naming the part, its object and the nozzle when the G-code extrudes where the nozzle cannot reach.
void check_gcode_extruder_reach(const Print &print, const GCodeProcessorResult &result);

} // namespace Slic3r

#endif // slic3r_GCode_ExtruderReachCheck_hpp_
