#ifndef slic3r_FilamentMapDecision_hpp_
#define slic3r_FilamentMapDecision_hpp_

// The automatic filament map of a two-nozzle Bambu printer (H2D / H2D Pro / H2C / X2D), decided before the plate is sliced.
//
// The grouping (ToolOrdering) runs once everything is cut. With nozzles of two sizes, or a process of its own per nozzle,
// that is too late: the widths and settings of a part are those of the nozzle its filament was on when it was cut. Such a
// plate (automatic_map_before_cut()) has its map decided by Print::apply() from the model instead, by the same grouping
// engine, and the slice keeps that map as it keeps a manual one.
//
// The decision never reads the map the settings carry: that is the previous slice's, so a plate would slice differently
// the second time. Design: tests/design_h2d_reach_and_nozzle_size.md, option A.

#include "BrimSkirtReach.hpp"

#include <set>
#include <vector>

namespace Slic3r {

class Print;
class PrintConfig;
struct FilamentMapDecisionCache;

// What a plate prints with each filament, as far as the model tells.
struct PlannedFilamentUse
{
    // The filaments (0-based, sorted) of every layer, bottom to top; by object, one object after the other.
    std::vector<std::vector<unsigned int>> layers;
    // Per nozzle, the filaments that print walls, infill or support of their own where it does not reach. The prime tower is
    // not part of it.
    std::vector<std::set<int>>             out_of_reach;
    // Support without a filament of its own, and brims, that not every nozzle reaches.
    std::vector<ReachDemand>               supports;
    std::vector<ReachDemand>               brims;
};
// Needs an applied Print, not a sliced one. `cache` keeps the painted areas, which are slow to read; may be null.
PlannedFilamentUse plan_filament_use(const Print &print, FilamentMapDecisionCache *cache = nullptr);

// Per nozzle, the filaments to keep off it on a map the user arranges: `use.out_of_reach`, every filament when the prime
// tower is out of the nozzle's reach, and those a brim or a support of the plate needs on the other one. A filament that
// would be kept off both nozzles keeps only what its walls and infill ask, or nothing.
std::vector<std::set<int>> filaments_to_keep_off(const Print &print);

// The 1-based nozzle of every filament. `config`: the print's settings with nothing in them that follows a filament map.
// Throws what the grouping throws.
std::vector<int> decide_filament_map(Print &print, const PrintConfig &config, FilamentMapDecisionCache &cache);

} // namespace Slic3r

#endif // slic3r_FilamentMapDecision_hpp_
