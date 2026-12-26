#ifndef slic3r_FilamentMapDecisionCache_hpp_
#define slic3r_FilamentMapDecisionCache_hpp_

// What Print keeps between two decisions of an automatic filament map (FilamentMapDecision.hpp). Never changes a decision.

#include "BrimSkirtReach.hpp"
#include "ObjectID.hpp"
#include "Point.hpp"
#include "Polygon.hpp"
#include "PrintConfig.hpp"
#include "TriangleMesh.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

struct PaintedArea
{
    Polygon                                hull;
    // Sorted, not overlapping.
    std::vector<std::pair<double, double>> z;
};

struct FilamentMapDecisionCache
{
    struct PaintedVolume
    {
        uint64_t                            paint_timestamp { 0 };
        std::shared_ptr<const TriangleMesh> mesh;
        Transform3d                         trafo { Transform3d::Identity() };
        // By paint state.
        std::vector<PaintedArea>            areas;
    };
    std::map<ObjectID, PaintedVolume> painted;

    // The outline of a volume from above; a round dense mesh has a hull as dense.
    struct VolumeOutline
    {
        std::shared_ptr<const TriangleMesh> mesh;
        std::shared_ptr<const TriangleMesh> convex_hull;
        Transform3d                         trafo { Transform3d::Identity() };
        Polygon                             outline;
    };
    std::map<ObjectID, VolumeOutline> outlines;

    // One grouping: everything it was made from, and the map.
    struct Grouping
    {
        PrintConfig                                  config;
        std::vector<std::vector<unsigned int>>       layers;
        std::vector<std::set<int>>                   limits;
        std::vector<ReachDemand>                     supports;
        std::vector<ReachDemand>                     brims;
        std::vector<std::vector<DynamicPrintConfig>> spools;
        std::vector<std::string>                     ams_count;
        FilamentMapMode                              mode { fmmAutoForFlush };
        // The limit of the search (ClusteringBudget::max_work): with another one the map can be another.
        int64_t                                      max_work { 0 };
        std::vector<int>                             map;

        bool same_question(const Grouping &other) const;
    };
    // The plate with and without the tower's own size, and the state before the last edit.
    static constexpr size_t GROUPINGS = 4;
    std::vector<Grouping>   groupings;
};

} // namespace Slic3r

#endif // slic3r_FilamentMapDecisionCache_hpp_
