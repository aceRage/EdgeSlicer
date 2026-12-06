#pragma once

// Support anchors (tests/design_support_anchor_tines.md, phase SA-1): vertical tines of support interface
// material that fill the support's top Z gap under a few points of a part the build plate does not hold, so
// the part's first layer is laid onto material that touches it.
//
// A pass after the support generators (and after the fins, fin walls and stabilizers), like those add-ons:
// it reads what the generators printed (support_layer_util::support_coverage), so it works with every
// support style without touching a generator, and it never changes what they made. It only adds pure
// erSupportMaterialInterface collections to the support layers at the object's own layer heights.
//
// Sites: the automatic one (Auto: the lowest supported point of a floating object, or of one resting on the bed on a
// point or a sliver, SA-1) and the patches painted with the anchor state (Auto and Painted, SA-2). Vertical tines (dots in
// the top Z gap) and horizontal tines (beads across the XY gap from the support beside the part, SA-3), as
// support_anchor_direction says; a painted steep side always asks for a horizontal one.

#include "../ExPolygon.hpp"
#include "../ExtrusionEntity.hpp"
#include "../Point.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class Flow;
class Model;
class PrintObject;
class PrintObjectConfig;

namespace anchors {

// Design constants (D6): not settings.
// Diameter the tine's cone widens to under the tip, when the top Z distance spans several layers.
constexpr double ANCHOR_SHAFT_DIAMETER  = 2.0;
// Height above the lowest supported layer whose underside may take the extra anchors of an automatic site.
constexpr double ANCHOR_FIELD_HEIGHT    = 2.0;
// A bed contact under this area (mm2) and under ANCHOR_MIN_BED_SHARE of the object's largest slice does not hold it.
constexpr double ANCHOR_MIN_BED_CONTACT = 25.0;
constexpr double ANCHOR_MIN_BED_SHARE   = 0.10;
// How far below the tip the support top is looked for: the top Z distance plus this many layers.
constexpr int    ANCHOR_SCAN_EXTRA_LAYERS = 2;
// A tip that loses more than this share of its disc to the part's clearance or to other support is dropped.
constexpr double ANCHOR_TIP_MIN_SHARE   = 0.5;
// The shortest loop a tip prints as a loop (mm); a shorter one becomes a stroke.
constexpr double ANCHOR_MIN_LOOP_LENGTH = 0.5;
// The shortest stroke (mm).
constexpr double ANCHOR_MIN_STROKE      = 0.3;
// Horizontal tines (SA-3): made on the first this many layers of a site that have support beside the part,
constexpr size_t ANCHOR_SIDE_LAYERS     = 3;
// looked for this high (mm) above the site's lowest layer,
constexpr double ANCHOR_SIDE_SCAN_HEIGHT = 5.0;
// and reaching at most the support XY distance plus this much (mm) from the part's wall to the support.
constexpr double ANCHOR_SIDE_REACH      = 1.5;
// A painted facet asks for a vertical tine when its normal points at most 45 degrees from straight down.
constexpr double ANCHOR_DOWN_FACING     = 0.7071;
// A painted facet's projection is grown by this much (mm) to meet the underside it paints.
constexpr double ANCHOR_PAINT_GROW      = 0.05;

// Why the object gets automatic anchors.
enum class SiteKind {
    None,      // the bed holds it
    Floating,  // its first layer is empty and its first real layer is higher up (case a)
    Contact    // it rests on the bed on a point or a sliver (case b)
};

// One tine: the anchor point, the object layer whose underside it holds (its tip is under that layer's bottom),
// and the slab it prints on each object layer, from the tip down.
struct Tine
{
    Point                  point;
    size_t                 base_layer { 0 };   // object layer index the tine holds up
    size_t                 site       { 0 };
    // Object layer index -> the slab printed there (already clear of the part and of other support).
    std::vector<std::pair<size_t, ExPolygons>> slabs;
    // 1-based support interface filament the tine prints with; 0 = "don't care" (follows the object).
    int                    filament   { 0 };
    // True when it goes into SupportLayer::interface_by_extruder[filament - 1] (a support group pinning its own
    // interface filament), false when into support_fills.
    bool                   group_bucket { false };
    // Object layers of gap between its tip and the part (support_anchor_gap rounded up).
    size_t                 gap_layers { 0 };
    // Placed for a painted patch rather than for the automatic site.
    bool                   painted { false };
    // A horizontal tine (SA-3): `point` is where it meets the part's wall on `base_layer`, `slabs` is empty and `beads`
    // holds its one or two beads (centrelines), from the part outwards into the support.
    bool                   horizontal { false };
    std::vector<std::pair<size_t, Polylines>> beads;
};

// A patch painted with the anchor state (paint state 5, EnforcerBlockerType::ANCHOR), in the object's layer frame.
struct PaintedSite
{
    // Object layer index -> the patch's downward-facing part over the underside new on that layer (not inset), bottom up.
    std::vector<std::pair<size_t, ExPolygons>> field;
    // The patch's lowest point (mm, the object's slicing frame).
    double z_min { 0. };
    // Its steep part (facets more than 45 degrees from facing down), which asks for horizontal tines: the area-weighted
    // centre, the outward horizontal normal there (unit) and the part's height range. `side` false when there is none.
    bool   side { false };
    Vec3d  side_pos { Vec3d::Zero() };
    Vec2d  side_normal { Vec2d::Zero() };
    double side_zmin { 0. };
    double side_zmax { 0. };
};

struct AnchorPlan
{
    SiteKind           kind { SiteKind::None };
    size_t             sites { 0 };
    std::vector<Tine>  tines;
    // Points that were picked but could not take a tine (no support under them, or the tip cut by the clearance).
    size_t             dropped { 0 };
    // Object layers of gap between a tip and the part (support_anchor_gap rounded up), at the automatic site.
    size_t             gap_layers { 0 };
    // Painted patches that got no tine (no support within reach under them, or no downward-facing paint), and the
    // height of the first.
    size_t             painted_unreachable { 0 };
    double             first_unreachable_z { 0. };
    // Horizontal tines were asked for the automatic site (direction Horizontal or Both) and none could be made: a flat
    // bottom has no support beside it.
    bool               no_side { false };
};

struct AnchorReport
{
    size_t tines { 0 };
    size_t sites { 0 };
    size_t dropped { 0 };
    // D7: a tip at gap 0 in the part's own material type, or with no interface filament set.
    bool   weld { false };
    // ... of which: printed with a "don't care" interface filament (may become any of the object's filaments).
    bool   weld_any_filament { false };
    size_t painted_unreachable { 0 };
    double first_unreachable_z { 0. };
    size_t horizontal { 0 };
    bool   no_side { false };
};

// --- pure helpers, exposed for the unit tests -----------------------------------------------------------------

// Farthest-point sampling: start from `primary` (an index into `points`), then keep adding the point farthest from
// all chosen ones until `count` are chosen or the best is closer than `spacing` (scaled). Ties (within 10 um) go to
// points on `layers[primary]`, then to the lower index. `accept` (optional) may turn a pick down (it then leaves the
// pool and does not count). Returns indices in pick order, `primary` first.
std::vector<size_t> farthest_point_pick(const Points &points, const std::vector<size_t> &layers, size_t primary,
                                        size_t count, double spacing, const std::function<bool(size_t)> &accept = {});

// A point on an island's outline where a horizontal tine may start: the point, its outward normal (unit) and its
// distance (scaled) along the outline from the outline's first point.
struct OutlineSpot
{
    Point  p;
    Vec2d  normal;
    double s;
};

// Spots every `step` (scaled) along the closed `contour` (either orientation), the first half a step from its first
// point, each with the outward normal of the edge it lies on.
std::vector<OutlineSpot> outline_spots(const Polygon &contour, double step);

// Horizontal tine spots, spread along the outline (design 2.2: count and spacing apply along it, distances measured
// along the closed outline of `length`, scaled): the first is the spot nearest `target` that `accept` takes; then as
// many as fit at `spacing` (scaled), at most `count`, in even slots round the outline from the first; slots no spot
// could fill are made up by farthest-point sampling while the best keeps the spacing. `accept` (optional) may turn a
// spot down; it then leaves the pool. Returns indices into `spots` in pick order.
std::vector<size_t> outline_pick(const std::vector<OutlineSpot> &spots, double length, const Point &target, size_t count,
                                 double spacing, const std::function<bool(size_t)> &accept = {});

// The point farthest inside `island` (a pole of inaccessibility found by shrinking it until it vanishes).
Point deepest_point(const ExPolygon &island);

// The extrusions of one tine slab piece `area` with the interface `flow`: concentric loops from the outside in, a
// piece too small for a loop of ANCHOR_MIN_LOOP_LENGTH prints as one stroke of at least ANCHOR_MIN_STROKE. A piece
// that prints as one loop or one stroke (a dot) gets its flow scaled so it lays the slab's volume
// (area x layer height), clamped to 0.8-1.25 of the nominal flow. Appended to `out` as erSupportMaterialInterface.
void tine_extrusions(const ExPolygons &area, const Flow &flow, ExtrusionEntitiesPtr &out);

// Extruded volume (mm3) of a set of extrusion entities (recursing into collections).
double extruded_volume(const ExtrusionEntitiesPtr &entities);

// --- the pass ----------------------------------------------------------------------------------------------------

// What kind of automatic site the object has. Needs posSlice.
SiteKind auto_site_kind(const PrintObject &object);

// The object's patches painted with the anchor state, one per connected patch.
std::vector<PaintedSite> painted_anchor_sites(const PrintObject &object);

// Plan the object's tines from its layers and its current support layers. Reads nothing when support_anchors is Off.
AnchorPlan plan_support_anchors(const PrintObject &object, const std::function<void()> &throw_if_canceled = {});
// The same with the anchor settings read from `cfg` instead of the object's own (tests plan on a print sliced without them).
AnchorPlan plan_support_anchors(const PrintObject &object, const PrintObjectConfig &cfg, const std::function<void()> &throw_if_canceled = {});

// Plan and add the tines to the object's support layers (inserting layers at object layer heights where none exist).
// Call after the support generators and the other add-ons, never on a shared object copy.
AnchorReport generate_support_anchors(PrintObject &object, const std::function<void()> &throw_if_canceled = {});

// Names of the objects with support anchors on (their own value or the print's), for the export warnings.
std::vector<std::string> objects_with_live_anchors(const Model &model, const DynamicPrintConfig &print_config);

} // namespace anchors
} // namespace Slic3r
