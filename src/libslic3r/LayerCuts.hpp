#ifndef slic3r_LayerCuts_hpp_
#define slic3r_LayerCuts_hpp_

// EdgeSlicer: what the resin wells and the painted insets share to look at and change the outlines of sliced layers.
// Internal to ResinWells.cpp and PaintedInset.cpp.

#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "ExPolygon.hpp"
#include "Polygon.hpp"

#include <utility>
#include <vector>

namespace Slic3r {

class LayerRegion;

namespace ResinWells {

// The polygons of a layer with their extents, to work on what lies around one small shape instead of on the whole layer. Keeps
// pointers: the shapes must outlive it.
class Nearby
{
public:
    Nearby() = default;
    explicit Nearby(const ExPolygons &shapes)
    {
        for (const ExPolygon &shape : shapes) {
            this->add(shape.contour);
            for (const Polygon &hole : shape.holes)
                this->add(hole);
        }
    }
    explicit Nearby(const Polygons &shapes)
    {
        for (const Polygon &shape : shapes)
            this->add(shape);
    }
    bool     empty() const { return m_polygons.empty(); }
    // Good for clipping anything inside `bbox`.
    Polygons around(const BoundingBox &bbox) const
    {
        const BoundingBox box = bbox.inflated(scaled(0.1));
        Polygons          out;
        for (const auto &[extents, polygon] : m_polygons)
            if (box.contains(extents))
                out.push_back(*polygon);
            else if (box.overlap(extents))
                if (Polygon part = ClipperUtils::clip_clipper_polygon_with_subject_bbox(*polygon, box); !part.empty())
                    out.push_back(std::move(part));
        return out;
    }
    Polygons around(const ExPolygon &shape) const { return this->around(get_extents(shape)); }

private:
    void add(const Polygon &polygon) { m_polygons.emplace_back(get_extents(polygon), &polygon); }
    std::vector<std::pair<BoundingBox, const Polygon *>> m_polygons;
};

// Cuts `cut` out of the region's slices, or joins `add` to them. Surfaces neither touches keep their flags.
void change_slices(LayerRegion &layerm, const Polygons &cut, const ExPolygons &add);

} // namespace ResinWells
} // namespace Slic3r

#endif // slic3r_LayerCuts_hpp_
