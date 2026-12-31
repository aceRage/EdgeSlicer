#ifndef slic3r_NoTopLayers_hpp_
#define slic3r_NoTopLayers_hpp_

// EdgeSlicer, "No top layers" paint (tests/design_no_top_layers.md): a painted level top prints open. Its walls and its sparse infill
// go up to the surface, with no top skin, no solid layers under it and no ironing. For faces that will be covered.
//
// PrintObject::make_open_tops() runs at the end of the slicing step. It turns the paint (ModelVolume::open_top_facets) into a mask per
// layer, Layer::open_tops. PrintObject::detect_surfaces_type() takes the mask out of the top surfaces and notes what that opened in
// Layer::open_tops_made; all the later steps read the top surfaces, so they need no change. The wall step uses the mask to keep all the
// walls there, and the support generators still land on the opened areas as on a top.

#include <map>
#include <string>
#include <vector>

#include "ExPolygon.hpp"
#include "Point.hpp"

struct indexed_triangle_set;

namespace Slic3r {

class TriangleSelector;

// What became of the paint of one object.
struct NoTopLayersSummary
{
    bool   enabled{ false };    // the object has such paint, more than specks
    bool   vase{ false };       // spiral vase wins: nothing is opened
    int    not_level{ 0 };      // strokes with paint on slopes, sides or undersides
    int    in_pocket{ 0 };      // level areas sunk by an inset or a resin well, or the floor of a sealed well
    // Level areas that print solid all the same, by reason.
    int    too_small{ 0 };      // closed by the skin around them, or what that leaves is under the minimum sparse infill area
    int    other_solid{ 0 };    // in the bottom shell, for instance
    int    support{ 0 };        // open areas that supports stand on

    int         not_made() const { return not_level + in_pocket; }
    int         solid() const { return too_small + other_solid; }
    // The one line shown for the object, empty when all of the paint worked and no support stands on it.
    std::string notice() const;
};

namespace NoTopLayers {

// One connected painted area that is level.
struct Area
{
    // Where it is the top of a layer, by the index of the layer.
    std::map<size_t, ExPolygons> tops;
};

// Whether some of the paint of a part lies on a slope, a side or an underside, where it does nothing. What a stroke spills over an edge
// does not count. `its` is the mesh `selector` was made for, `trafo` places it on the plate.
bool painted_off_level(const TriangleSelector &selector, const indexed_triangle_set &its, const Transform3d &trafo);

} // namespace NoTopLayers
} // namespace Slic3r

#endif // slic3r_NoTopLayers_hpp_
