#ifndef slic3r_PaintedInset_hpp_
#define slic3r_PaintedInset_hpp_

// EdgeSlicer, painted inset (tests/design_painted_inset.md): an area painted on the part is sunk into it by a depth in mm.
//
// PrintObject::make_painted_insets() runs in the slicing step, right before the resin wells. It turns the paint
// (ModelVolume::inset_facets) into patches, works out for each layer what to take away and cuts that out of the layer outlines.
// From there on a pocket is an ordinary recess: the resin wells can seal it, the shells close its floor.
//
// Level tops are sunk by whole layers, with straight walls and a level floor. Slopes and sides are sunk square to their surface:
// each painted triangle is pushed into the part (PaintedInsetSweep.hpp). Paint on undersides is counted and left alone.

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "ExPolygon.hpp"

namespace Slic3r {

class PrintObject;
class PrintObjectConfig;

// What make_painted_insets() did to one object.
struct PaintedInsetSummary
{
    bool   enabled{ false }; // a part of the object has inset paint, more than specks
    bool   vase{ false };    // spiral vase wins: no insets
    int    made{ 0 };
    // Patches left as they are, by reason.
    int    too_narrow{ 0 };
    int    too_thin{ 0 };
    int    covered{ 0 };     // under another part, or cut away by a negative part
    int    underside{ 0 };
    // Patches made with a limit.
    int    shallower{ 0 };
    double shallow_min{ 0. }; // depths of the shallower ones, mm
    double shallow_max{ 0. };
    int    trimmed{ 0 };      // cut only where enough remains behind it
    int    unsealed{ 0 };     // on slopes and sides, while the object asks for resin wells
    // Features off for this object because of its insets.
    bool   zaa_off{ false };
    bool   curved_tops_off{ false };
    bool   offset_layers_off{ false };

    int         left_out() const { return too_narrow + too_thin + covered + underside; }
    // "2 too narrow, 1 too thin", empty when nothing was left out.
    std::string reasons() const;
    // The one line shown for the object, empty when every patch worked and nothing was changed on the way.
    std::string notice() const;
};

namespace PaintedInset {

// Solid layers that must remain below a pocket.
constexpr int    MIN_FLOOR_LAYERS = 3;
// The painted outline is closed and opened by this much, against the zigzag of the brush.
constexpr double SMOOTHING_MM = 0.1;
// Paint states 1 to MAX_SLOTS are depth slots: areas painted with different ones are sunk by different depths.
constexpr int    MAX_SLOTS = 4;
// Paint facing down more steeply than 45 degrees is on an underside.
constexpr double UNDERSIDE_NORMAL_Z = -0.70710678;

// A connected painted area of one part (PaintedInset.cpp).
struct Patch;
struct Pockets;
struct DepthChoice;
class SunkColour;

// The setting with the depth of a slot: "inset_depth", "inset_depth_2" and so on.
const char *depth_key(int slot);
// The depth of a slot that has `own` in its setting, mm. The ones after the first can be 0, not set: they are as deep as the first.
double depth_of_slot(double own, double first);
double depth_of_slot(const PrintObjectConfig &config, int slot);

struct Depth
{
    int    layers{ 0 };
    double mm{ 0. };
};
// `depth` as whole layers of one height: at least one, half a layer rounds up.
Depth  round_depth(double depth, double layer_height);
// The same for layers of different heights, given from the painted top downwards: the nearest total.
Depth  round_depth(double depth, const std::vector<double> &heights_down);

// "0.4", "0.64": at most two decimals, for the texts people read.
std::string mm_text(double mm);

// A connected area with "No top layers" paint (NoTopLayers.hpp), which is read just as the inset paint is.
struct PaintedTop
{
    int                          stroke{ 0 };  // areas whose paint touches, however they face
    bool                         level{ false };
    double                       area{ 0. };   // mm2, on the surface
    std::map<size_t, ExPolygons> tops;         // level ones: where they are the top of a layer, smoothed
};
std::vector<PaintedTop> painted_open_tops(const PrintObject &object, const std::function<void()> &cancel);

} // namespace PaintedInset
} // namespace Slic3r

#endif // slic3r_PaintedInset_hpp_
