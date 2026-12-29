#ifndef slic3r_PaintedInsetColour_hpp_
#define slic3r_PaintedInsetColour_hpp_

// EdgeSlicer, painted inset and colour paint (tests/design_painted_inset.md, D10): the floor of a pocket prints in the colour
// painted on the surface above it, carried straight down along the way that surface sinks. From there on the colour goes as deep
// as it does anywhere else. The walls of the pocket are not painted.
//
// PrintObject::slice_volumes() splits the layers by colour before the pockets are cut, so it asks here what they will be.

#include "AABBTreeLines.hpp"
#include "ExPolygon.hpp"
#include "Line.hpp"
#include "Point.hpp"
#include "Polygon.hpp"
#include "TriangleMesh.hpp"

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

namespace Slic3r {

class ModelVolume;
class PrintObject;

namespace PaintedInset {

struct Pockets;
struct SweepFace;

// The colour paint of one part, looked up from the floors of its pockets: along the way the painted surface sinks.
class FloorPaint
{
public:
    // `trafo`: from the mesh of the part to the coordinates used here.
    FloorPaint(const ModelVolume &volume, const Transform3d &trafo);
    ~FloorPaint();
    FloorPaint(FloorPaint &&) noexcept;
    FloorPaint &operator=(FloorPaint &&) noexcept;

    // The faces of one pocket and how deep each is, in mm, give or take `slack`. `held_back`: less deep in places, to leave the part thick
    // enough. `edge_wall`: mm, what the pocket keeps along the edges of the paint.
    void add(const std::vector<SweepFace> &faces, const std::function<double(const SweepFace &)> &depth_of, double slack = 0., bool held_back = false, double edge_wall = 0.);
    // After the last of them. Whether there is colour paint on the faces.
    bool finish();

    struct Spot
    {
        int    colour{ 0 };
        int    piece{ -1 }; // of the paint
        double area{ 0. };  // of that piece, mm2
    };
    // The paint at a point of a floor. Nothing on a wall, or anywhere else. `outward`: the way a pocket solid faces there, which
    // tells floors from walls. Without it that is told by the distance to the painted surface.
    Spot at(const Vec3d &point, const Vec3d *outward = nullptr) const;
    // The same at a point where the outline of a layer runs along a cut, for a floor that is held back: it can be at any depth. `facing`: the
    // way the outline faces there, of length 1.
    Spot at_held_back(const Vec3d &point, const Vec2d &facing) const;

    // The painted faces moved to their floors, by colour. Those of each depth of a triangle, so some are inside the part or in the air.
    std::map<size_t, indexed_triangle_set> floors() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;

    Spot colour_on(const Vec3f &on) const;
};

// In the coordinates of the print object. Colours are the states of the colour paint, 0 for surface without any.
class SunkColour
{
public:
    // Nothing where no colour paint is on a sunk surface. `cuts`: what the pockets take out of each layer. `floors`: those of the
    // pockets in level tops, with the layer each is the top of.
    static std::unique_ptr<SunkColour> find(const PrintObject &object, const Pockets &pockets, const std::vector<std::pair<size_t, ExPolygons>> &floors,
                                            std::vector<Polygons> cuts, const std::function<void()> &throw_on_cancel);

    const Polygons &cut(size_t layer) const { return m_cuts[layer]; }

    // The floors in one colour. Those of pockets in level tops from above, by the layer they are the top of ...
    const std::map<size_t, Polygons> &level_floors(size_t colour) const;
    // ... and those in slopes as triangles. Where they are inside the part or in the air they mean nothing.
    const indexed_triangle_set       &slope_floors(size_t colour) const;

    bool has_slopes() const { return !m_slopes.empty(); }
    // The colour of the floor of a pocket in a slope at a point of the outline of a layer, which faces `facing` there. 0 as well where that is
    // no floor.
    int  at(const Vec3d &point, size_t layer, const Vec2d &facing) const;

    // Gives the layers their pockets back, which are still to be cut. By layer and colour, as segmentation_by_painting() returns them.
    void fill_pockets(std::vector<std::vector<ExPolygons>> &colours) const;

private:
    SunkColour() = default;

    std::vector<Polygons>                             m_cuts;
    std::vector<double>                               m_foot; // mm, what the elephant foot compensation takes off, by layer
    std::map<size_t, std::map<size_t, Polygons>>      m_level_floors; // by colour
    std::map<size_t, indexed_triangle_set>            m_slope_floors;
    struct Slopes
    {
        FloorPaint                                             paint;
        // The outlines of the cuts, mm, in the layers where one of the pockets is held back.
        std::map<size_t, AABBTreeLines::LinesDistancer<Linef>> held_back;
    };
    std::vector<Slopes>                               m_slopes; // by part
};

// Whether some triangle of a part has both inset and colour paint. A quick look, for objects where there is nothing to do.
bool may_have_sunk_colour(const PrintObject &object);

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInsetColour_hpp_
