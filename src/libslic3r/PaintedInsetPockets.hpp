#ifndef slic3r_PaintedInsetPockets_hpp_
#define slic3r_PaintedInsetPockets_hpp_

// EdgeSlicer, painted inset (tests/design_painted_inset.md): what PrintObject::make_painted_insets() cut, written down for
// "Apply Inset" (PaintedInsetPermanent.hpp). In the coordinates of the print object, before any compensation.

#include "ExPolygon.hpp"
#include "PaintedInset.hpp"
#include "PaintedInsetSweep.hpp"
#include "Point.hpp"
#include "Polygon.hpp"

#include <array>
#include <cstddef>
#include <map>
#include <vector>

namespace Slic3r {

class ModelVolume;

namespace PaintedInset {

// A pocket in a level top: the same outline on every layer from `bottom` to `top`.
struct LevelPocket
{
    const ModelVolume           *volume{ nullptr };
    int                          slot{ 1 };
    size_t                       bottom{ 0 }, top{ 0 };
    double                       depth{ 0. };     // mm below the painted face: as asked, or what the floor allows
    ExPolygons                   area;
    Vec3d                        point{ Vec3d::Zero() }, normal{ Vec3d::UnitZ() }; // the painted face
    std::vector<SweepFace>       faces; // what is painted there
    // Layers that lose more than that: strips too thin to print, where the part gets wider below its top.
    std::map<size_t, ExPolygons> wider;
};

// The pocket of a stroke in slopes and sides.
struct SlopePocket
{
    const ModelVolume              *volume{ nullptr };
    int                             stroke{ 0 };
    std::vector<SweepFace>          faces; // what goes down
    std::vector<SweepFace>          tops;  // level tops of the stroke that have gone down already
    std::array<double, MAX_SLOTS + 1> depths{}; // mm by slot, as asked or as far as it could go
    std::map<size_t, ExPolygons>    cuts;  // by layer
    // Somewhere less deep than that, to leave the part thick enough.
    bool                            held_back{ false };
    double                          edge_wall{ 0. }; // mm, what is kept along the edges of the paint where that is widest, if it is asked for
    double                          wall{ 0. }; // mm, as most layers keep it along the edge of the part, if that is asked for
};

struct Pockets
{
    struct LayerOutline
    {
        double     bottom_z, slice_z, print_z;
        ExPolygons outline; // as sliced, all parts together
        Polygons   cut;     // by all pockets
    };
    std::vector<LevelPocket>  level;
    std::vector<SlopePocket>  slopes;
    std::vector<LayerOutline> layers;
    Transform3d               trafo{ Transform3d::Identity() }; // of the object
    PaintedInsetSummary       summary;
};

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetPockets_hpp_
