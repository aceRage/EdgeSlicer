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
    using Triangles = std::vector<std::array<int, 3>>;

    // Adds the paint of all slots on a part. `trafo` takes the mesh `its` to where it stands on the plate.
    void add(const TriangleSelector &selector, const indexed_triangle_set &its, const Transform3d &trafo);
    // Adds painted triangles. The ids of their corners count from 0 in each call.
    void add(const std::vector<SweepFace> &faces, const std::vector<Facing> &facing);
    void clear() { *this = Ghost(); }
    bool empty() const { return m_faces.empty() && !m_has_undersides; }

    // The corners in mm: first all of them where they are painted, then all of them where they end up. A corner where two slots meet
    // is there once for each.
    const std::vector<Vec3d> &points() const { return m_points; }
    // Triangles of points() for a slot, counter-clockwise seen from the air: the walls face into the pocket. Paint on undersides stays
    // where it is.
    const Triangles &floor(int slot = 1) const { return m_parts[index(slot)].floor; }
    const Triangles &walls(int slot = 1) const { return m_parts[index(slot)].walls; }
    const Triangles &undersides(int slot = 1) const { return m_parts[index(slot)].undersides; }

    // The steps between areas of two slots that touch. Which of them is the deeper one depends on the depths, so both sides are there.
    struct Steps
    {
        int       slot, other;
        Triangles triangles;
    };
    const std::vector<Steps> &steps() const { return m_steps; }

    // How deep a slot goes.
    struct SlotDepth
    {
        double level{ 0. }, slope{ 0. }; // on level tops, elsewhere
        bool   operator==(const SlotDepth &other) const { return level == other.level && slope == other.slope; }
        bool   operator!=(const SlotDepth &other) const { return !(*this == other); }
    };
    using SlotDepths = std::array<SlotDepth, MAX_SLOTS>; // from slot 1
    // Sinks the paint. Only moves points(), the triangles stay.
    void set_depth(const SlotDepths &depths);
    // All slots alike.
    void set_depth(double level, double slope);

    // What a ghost of one part was made from, to tell what has to be done again.
    struct Key
    {
        size_t      paint{ 0 }; // the revision of the paint, 0 for none yet
        Transform3d trafo{ Transform3d::Identity() };
        SlotDepths  depths;
    };
    enum class Change { None, Depth, Paint };
    static Change change(const Key &was, const Key &now);

    // What a plane cuts out of the pockets of a slot. `to_plane` turns that plane into z = 0.
    Polygons section(const Transform3d &to_plane, int slot = 1) const;

private:
    static size_t index(int slot) { return size_t(slot - 1); }

    // How a corner moves: `level` times the depth of its slot on level tops plus `slope` times the depth elsewhere.
    struct Move
    {
        Vec3d level{ Vec3d::Zero() }, slope{ Vec3d::Zero() };
        int   slot{ 1 };
    };
    // And at a corner where slots meet, `by` times a depth of another slot.
    struct MoveMore
    {
        int   point;
        int   slot;
        bool  level;
        Vec3d by;
    };
    struct Part
    {
        Triangles floor, walls, undersides;
    };

    std::vector<SweepFace>      m_faces; // the ones that sink; ids are places in points()
    std::vector<Move>           m_moves; // of the first half of points()
    std::vector<MoveMore>       m_more;  // in the order of the points
    std::vector<Vec3d>          m_points;
    std::array<Part, MAX_SLOTS> m_parts;
    std::vector<Steps>          m_steps;
    bool                        m_has_undersides{ false };
};

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetGhost_hpp_
