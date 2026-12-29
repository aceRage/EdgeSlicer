#ifndef slic3r_PaintedInsetGhost_hpp_
#define slic3r_PaintedInsetGhost_hpp_

// EdgeSlicer, painted inset (tests/design_painted_inset.md, section 6): the sketch the Inset tool shows of its result. The painted
// surface is moved into the part by the depth asked for. It is worked out from the paint alone, before slicing: edge walls, layers
// and pockets that come out shallower are not in it.

#include "PaintedInset.hpp"
#include "PaintedInsetSweep.hpp"
#include "Point.hpp"
#include "Polygon.hpp"

#include <array>
#include <cstddef>
#include <vector>

struct indexed_triangle_set;

namespace Slic3r {

class TriangleSelector;

namespace PaintedInset {

class Ghost
{
public:
    // Adds the paint of all slots on a part. `trafo` takes the mesh `its` to where it stands on the plate.
    void add(const TriangleSelector &selector, const indexed_triangle_set &its, const Transform3d &trafo);
    // Adds painted triangles. The ids of their corners count from 0 in each call.
    void add(const std::vector<SweepFace> &faces, const std::vector<Facing> &facing);
    void clear() { *this = Ghost(); }
    bool empty() const { return m_faces.empty() && m_undersides.empty(); }

    // The corners in mm: first all of them where they are painted, then all of them where they end up.
    const std::vector<Vec3d>              &points() const { return m_points; }
    // Triangles of points(), counter-clockwise seen from the air: the walls face into the pocket. Paint on undersides stays where it is.
    const std::vector<std::array<int, 3>> &floor() const { return m_floor; }
    const std::vector<std::array<int, 3>> &walls() const { return m_walls; }
    const std::vector<std::array<int, 3>> &undersides() const { return m_undersides; }

    // Sinks the paint: on level tops by `level`, elsewhere by `slope`. Only moves points(), the triangles stay.
    void set_depth(double level, double slope);

    // What a ghost of one part was made from, to tell what has to be done again.
    struct Key
    {
        size_t      paint{ 0 }; // the revision of the paint, 0 for none yet
        Transform3d trafo{ Transform3d::Identity() };
        double      level{ -1. }, slope{ -1. }; // the depths
    };
    enum class Change { None, Depth, Paint };
    static Change change(const Key &was, const Key &now);

    // What a plane cuts out of the pockets. `to_plane` turns that plane into z = 0.
    Polygons section(const Transform3d &to_plane) const;

private:
    // How a corner moves: `level` times the depth on level tops plus `slope` times the depth elsewhere.
    struct Move
    {
        Vec3d level{ Vec3d::Zero() }, slope{ Vec3d::Zero() };
    };

    std::vector<SweepFace>          m_faces; // the ones that sink; ids are places in points()
    std::vector<Move>               m_moves; // of the first half of points()
    std::vector<Vec3d>              m_points;
    std::vector<std::array<int, 3>> m_floor, m_walls, m_undersides;
};

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetGhost_hpp_
