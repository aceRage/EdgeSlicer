#ifndef slic3r_ResinWells_hpp_
#define slic3r_ResinWells_hpp_

// EdgeSlicer, resin wells (tests/design_resin_wells.md): flat areas and recesses that hold poured resin.
//
// PrintObject::make_resin_wells() runs at the end of the slicing step. It cuts pockets into the layer outlines (the
// "Lower" modes) or adds a wall around the backdrop (Border), then looks at the finished outlines and notes on each
// Layer which voids hold liquid. From there on a well is an ordinary recess; the later steps only read those notes to
// print at least two walls around it, close their seams and make the floor solid.

#include "BoundingBox.hpp"
#include "ExPolygon.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

class Flow;
class PrintRegionConfig;
enum class ResinWellMode;

// What make_resin_wells() did to one object.
struct ResinWellsSummary
{
    bool enabled{ false }; // a part of the object asks for wells
    bool vase{ false };    // spiral vase wins: no wells
    int  made{ 0 };
    // Areas left as they are, by reason.
    int  too_narrow{ 0 };
    int  sloped{ 0 };
    int  too_thin{ 0 };
    int  drained{ 0 };
    int  not_closed{ 0 };
    // Wells made with a limit.
    int  shallower{ 0 };
    int  thin_walls{ 0 };
    // Features off for this object because of its wells.
    bool zaa_off{ false };
    bool curved_tops_off{ false };
    bool offset_layers_off{ false };

    int         left_out() const { return too_narrow + sloped + too_thin + drained + not_closed; }
    // "2 too narrow, 1 sloped top", empty when nothing was left out.
    std::string reasons() const;
    // The one line shown for the object, empty when every area worked and nothing was changed on the way.
    std::string notice() const;
};

namespace ResinWells {

// The tick box "Seal for resin" of the Inset tool: on is Seal in the object's own setting.
struct SealBox
{
    bool ticked{ false };
    // Not for this box to change: a painted part has a setting of its own, or wells are on through the process or with another mode.
    bool by_part{ false };
    bool by_other{ false };
};
// From the setting of the process and those the object and each painted part have themselves.
SealBox seal_box(ResinWellMode process, const std::optional<ResinWellMode> &object, const std::vector<std::optional<ResinWellMode>> &painted_parts);
// The object's own setting after a click on the box, none to take it away. `replaced` is what ticking it replaced, as far as known.
std::optional<ResinWellMode> seal_box_clicked(bool on, ResinWellMode process, const std::optional<ResinWellMode> &replaced);

// Outline differences up to this wide are not steps, and gaps up to this wide between parts are closed.
constexpr double TOLERANCE_MM = 0.05;
// The narrowest pool worth cutting.
constexpr double MIN_POOL_MM = 0.8;
// Solid layers that must remain below a lowered top.
constexpr int    MIN_FLOOR_LAYERS = 3;
// Well depth used when a mode is on and the stored depth is 0.
constexpr int    DEFAULT_DEPTH = 3;

// Walls between a well and the outside, the infill or a hole: at least two.
int     wall_loops(const PrintRegionConfig &config);
// Width of a free standing wall of `loops` lines, an outer wall line on both sides.
coord_t wall_width(const Flow &external, const Flow &internal, int loops);

// A void of one layer that is closed all around on that layer.
struct AirPocket
{
    ExPolygon   area;
    BoundingBox bbox;
    bool        open{ false };  // open to the sky, or to a pocket that is
    bool        tight{ false }; // everything below it is closed: it holds liquid
    int         body{ -1 };     // pockets of one connected void share the body
    bool        holds_resin() const { return open && tight; }
};

// The closed voids of every layer of a stack of outlines, bottom layer first. Pockets connected through the layers
// share a body when both hold resin or both do not.
std::vector<std::vector<AirPocket>> air_pockets(const std::vector<ExPolygons> &outlines, const std::function<void()> &throw_on_cancel = {});

} // namespace ResinWells
} // namespace Slic3r

#endif // slic3r_ResinWells_hpp_
