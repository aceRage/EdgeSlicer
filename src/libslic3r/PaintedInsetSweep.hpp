#ifndef slic3r_PaintedInsetSweep_hpp_
#define slic3r_PaintedInsetSweep_hpp_

// EdgeSlicer, painted inset on slopes and side faces (tests/design_painted_inset.md, sections 3 and 4): painted triangles pushed
// into the part, and the cross-sections of what they pass through. Geometry only, no layers or settings.

#include "Point.hpp"
#include "Polygon.hpp"

#include <array>
#include <cstddef>
#include <functional>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {
namespace PaintedInset {

// How a painted face lies on the plate: a top (level to within half a degree), an underside, or anything between them.
enum class Facing { Level, Slope, Underside };

// The triangles of a model as they stand on the plate. Paint is told by the triangle it lies on: the painted ones can be too small.
class PaintedSurface
{
public:
    struct Face
    {
        Vec3d  normal{ Vec3d::Zero() }; // unit length, zero for a triangle without an area
        Facing facing{ Facing::Slope };
    };

    PaintedSurface(const indexed_triangle_set &its, const Transform3d &trafo);
    // Worked out at the first call.
    const Face &face(int triangle);

private:
    const indexed_triangle_set &m_its;
    const Transform3d           m_trafo;
    const double                m_sign; // mirrored parts turn the triangles over
    std::vector<Face>           m_faces;
    std::vector<char>           m_known;
};

// A painted triangle, in mm.
struct SweepFace
{
    std::array<Vec3d, 3> v;
    // Corners with the same id are the same point of the painted surface.
    std::array<int, 3>   id{ -1, -1, -1 };
    // Unit normal of the model's triangle it lies on: the painted ones can be too small for it.
    Vec3d                normal{ Vec3d::UnitZ() };
    // The depth slot it is painted with.
    int                  slot{ 1 };
    // That triangle, in the mesh of the part.
    int                  source{ -1 };
};

// The unit normal at each corner of each face, averaged over the faces that meet there.
std::vector<std::array<Vec3d, 3>> corner_normals(const std::vector<SweepFace> &faces);

// An edge of the painted area: it runs along one painted triangle only.
struct SweepEdge
{
    Vec3d a, b;
    Vec3d normal;  // of the triangle
    Vec3d outward; // in the plane of the triangle, away from it
    int   slot;    // of the triangle
};
std::vector<SweepEdge> open_edges(const std::vector<SweepFace> &faces);

// A small convex solid, given by its corners and by the pairs of them its edges join.
struct ConvexSolid
{
    std::array<Vec3d, 8>               points;
    std::array<std::array<char, 2>, 12> edges;
    int                                num_points{ 0 };
    int                                num_edges{ 0 };

    double min_z() const;
    double max_z() const;
    // The cross-section at height `z`, counter-clockwise, empty where the solid does not reach.
    Polygon section(double z) const;
};
// The face moved into the part along its own normal, from depth `from` to depth `to`. Negative depths lie outside the part.
ConvexSolid prism(const SweepFace &face, double from, double to);
// The face to its floor, where each corner sinks along its own normal: three solids. Neighbours that share corners leave no gap.
std::array<ConvexSolid, 3> skewed_prism(const SweepFace &face, const std::array<Vec3d, 3> &normals, double depth);
// A strip of `width` beyond an open edge, from depth `from` to depth `to`.
ConvexSolid collar(const SweepEdge &edge, double width, double from, double to);

// The cross-sections of many solids at many heights (ascending), in parallel. `make(i, add)` calls `add(solid)` for each solid
// of item `i`; it runs twice for an item, from any thread.
using AddSolid = std::function<void(const ConvexSolid &)>;
std::vector<Polygons> sections(size_t num_items, const std::function<void(size_t, const AddSolid &)> &make, const std::vector<double> &heights,
                               const std::function<void()> &throw_on_cancel);

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetSweep_hpp_
