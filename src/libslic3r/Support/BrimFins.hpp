#pragma once

// Brim fins (tests/design_brim_upgrades.md section 2, phase BF-1).
//
// A brim fin is a low cone-shaped wedge standing on the build plate at a corner of the part's first layer, a gap away
// from the part, joined to it by webs: thin vertical ribs, one bead wide, that cross the gap on every layer of the fin
// (the first included) and end on the part's wall (web gap 0) or just short of it. The fin holds a lifting corner
// down; the webs tear off along the wall when the fin is bent away.
//
// - Its own switch (brim_fins), never a brim type: any brim, or none, prints as today. The fin prints its own foot on
//   the first layer and the brim, planned later, keeps out of first-layer support (Brim.cpp), so it stops at the foot
//   and nothing prints twice. That keep-out runs for objects that use the support filament, which is why brim fins
//   count as a support add-on (PrintObject::has_support_addons).
// - The support fins family: the fin's body is carried up through the layers by fins::slice_band (it never grows,
//   keeps the gap off the part on its layer and the one above, so it never prints under an overhang), and is emitted
//   by fins::emit_fin_slices into the object's support layers at the object's own layer heights. In v1 it prints as
//   support: the support filament, speed and flow, and "Support" in the preview (design D1, D6).
// - One geometry source: brim_fin_slices() returns the per-layer bodies and webs as fins::FinSlice, so the bake
//   (BF-3) can build the same sections into a mesh with append_fin_bake_slices.
// - Corners are found along each first-layer outline (the outer contours; holes later): a corner turns by more than
//   brim_fin_corner_angle allows, and a corner rounded up to brim_fin_corner_radius still counts. With brim_fin_count
//   set, the corner farthest from the island's middle is taken first and the others are spread evenly along the
//   outline (anchors::outline_pick): picked along the outline, never by distance from one centre.
// - Painted sites (BF-2, design D4 (a)): the Brim Ears gizmo's points (ModelObject::brim_points, already in the 3MF),
//   each a fin of its own radius. Auto adds them to the corners; Painted uses them alone. No new paint state.
//
// Off: nothing here runs and no brim fin key is read beyond the mode.

#include "../ExPolygon.hpp"
#include "../Polyline.hpp"
#include "../PrintConfig.hpp"
#include "Fins.hpp"

#include <functional>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;
class Model;
class PrintObject;
class PrintObjectConfig;

namespace brimfins {

// --- defaults that print P0 decides (design 5.1, D3, D9): kept in one place so they are easy to change ---------------

// Where the webs stand at a corner (D9, BF-4 brim_fin_web_layout): one web into the apex along the corner's bisector
// (Corner tip, the default: the least visible place), two flank webs each square to one side of the corner and
// flank_offset (brim_fin_web_offset) from its apex (Side pair, BF-1's layout), or all three (Both).
enum class WebLayout { Flank, Bisector, Both };
static constexpr WebLayout WEB_LAYOUT      = WebLayout::Bisector;
// A flank web's distance from the corner's apex, along the side, mm (brim_fin_web_offset's default).
static constexpr double    FLANK_OFFSET    = 1.5;
// The fin's top radius (r_top), mm. Raised where the flank webs need more body to start in on the top layer.
static constexpr double    TOP_RADIUS      = 1.5;
// How far a web at web gap 0 runs into the part, mm (D3: 0 = ends on the outline; P0 piece B4 tries 0.3).
static constexpr double    WEB_PENETRATION = 0.;
// A web bridges at most the fin gap plus this, mm (the fins' tine rule); a wider opening gets no web on that layer.
static constexpr double    WEB_MAX_EXTRA_SPAN = fins::TINE_MAX_EXTRA_SPAN;
// A fin whose foot loses more than this share to other support is left out (design 2.7, D12 keep out).
static constexpr double    MIN_FOOT_SHARE  = 0.5;

struct BrimFinSettings
{
    BrimFinsMode mode          = bfmOff;
    double       radius        = 6.;    // the foot's radius on the bed, from the corner, mm
    double       height        = 2.;    // how high the fin stands, mm
    double       gap           = 0.2;   // body to part, every layer, mm (0: the body touches and no web is made)
    double       web_gap       = 0.;    // web end to part, mm
    double       web_width     = 0.;    // web thickness, mm; 0 = one line
    double       corner_angle  = 125.;  // the largest corner angle that gets a fin, degrees
    double       corner_radius = 2.;    // a corner rounded up to this radius counts, mm
    int          count         = 0;     // most fins per outline, 0 = all
    double       line_width    = 0.42;  // the support line width, mm

    // The P0 defaults, here so the tests can try the alternatives.
    WebLayout    web_layout      = WEB_LAYOUT;
    double       flank_offset    = FLANK_OFFSET;
    double       top_radius      = TOP_RADIUS;
    double       web_penetration = WEB_PENETRATION;

    bool   enabled() const { return mode != bfmOff; }
    // Beads across a web: one per line width, at least one.
    size_t web_beads() const;
    // The top radius the fin is built to: top_radius, raised so a flank web (Side pair, Both) still starts inside the
    // body on the top layer. A tip web's own need is added per fin by brim_fin_slices.
    bool   has_flank_webs() const { return web_layout != WebLayout::Bisector; }
    bool   has_tip_web() const { return web_layout != WebLayout::Flank; }
    double effective_top_radius() const;

    // `support_line_width` is the object's support material flow width, mm. The gap is not clamped: 0 is allowed.
    static BrimFinSettings from_config(const PrintObjectConfig &cfg, double support_line_width);
};

BrimFinSettings settings_of(const PrintObject &object);

// One web of a fin: it starts on the part's outline at `anchor` (the first layer's) and runs out along `dir` (unit,
// away from the part). On each layer it is laid from inside the fin's body to that layer's own outline.
// A tip web (`tip`) runs into a corner's apex along its bisector. There the fin gap is wider on the web's centre line
// than the gap (the part's clearance is mitred, up to 3 x gap at an acute corner) and the body's sides reach past the
// apex beside it, so it is measured on its centre line alone and may cross that wider gap.
struct BrimFinWeb
{
    Vec2d anchor = Vec2d::Zero();
    Vec2d dir    = Vec2d(1., 0.);
    bool  tip    = false;
};

// One corner the planner found on a closed outline.
struct Corner
{
    Vec2d  apex     = Vec2d::Zero();  // the sharp corner, or where the sides of a rounded one meet
    Vec2d  in_dir   = Vec2d(1., 0.);  // unit direction of the side leading into the corner (outline order, CCW)
    Vec2d  out_dir  = Vec2d(0., 1.);  // unit direction of the side leading out of it
    Vec2d  bisector = Vec2d(1., -1.); // unit, outward
    double turn     = 0.;             // how far the outline turns there, radians
    double s        = 0.;             // distance along the outline from its first point to the corner, mm
};

// The convex corners of a closed outline (either orientation, treated as an outer contour): runs of vertices that turn
// the same way and are no rounder than `corner_radius` (mm) together turn by at least 180 - corner_angle degrees.
// A round outline, or one too small to have sides, has none.
std::vector<Corner> detect_corners(const Polygon &contour, double corner_angle_deg, double corner_radius);

// One fin: its foot is a disc of `radius` centred on `centre`, minus the part and its gap; `webs` join it to the part.
struct BrimFinSite
{
    Vec2d                   centre   = Vec2d::Zero();
    double                  radius   = 6.;
    Vec2d                   bisector = Vec2d(1., 0.);
    std::vector<BrimFinWeb> webs;
};

struct BrimFinPlan
{
    std::vector<BrimFinSite> sites;
};

// What the planner and the slicer did, for the warnings and the tests.
struct BrimFinReport
{
    bool   refused_raft     = false;
    size_t corners          = 0;   // corners found on the first layer's outlines
    size_t sites            = 0;   // fins planned (after brim_fin_count)
    size_t fins_standing    = 0;   // fins printed (a foot on the first layer)
    size_t fins_dropped     = 0;   // fins left out: other support took more than half the foot
    size_t points           = 0;   // BF-2: Brim Ears points that became a fin (or took over a corner's fin)
    size_t points_skipped   = 0;   // BF-2: Brim Ears points left out: farther from the outline than their radius
    size_t webs             = 0;   // web beads printed, all layers
    size_t webs_skipped     = 0;   // web beads left out on a layer (the part drew away, or other support is there)
    double beyond_footprint = 0.;  // how far the fins reach beyond the object's own footprint, mm
    ExPolygons foot;               // generate_brim_fins: the first layer's bodies and webs (object coordinates)
};

// The fins for the layers' first outline: in Auto one per corner of each island's outer contour (up to brim_fin_count
// per outline, spread along it), each with its webs; in Painted none. `sites` are added as given.
BrimFinPlan plan_brim_fins(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &settings,
                           const std::vector<BrimFinSite> &sites = {}, BrimFinReport *report = nullptr);

// --- BF-2: painted sites, from the Brim Ears gizmo's points (design D4 (a)) ----------------------------------------

// A Brim Ears point on the bed, in the object's layer coordinates (those of PrintObject::layers()), with its radius.
struct BrimFinPoint
{
    Vec2d  pos    = Vec2d::Zero();
    double radius = 6.;
};

// A painted point's fin radius is the point's own, kept to the brim_fin_radius range so the fin has a body to print.
static constexpr double POINT_RADIUS_MIN = 2.;
static constexpr double POINT_RADIUS_MAX = 20.;
// A point this close to a corner the planner finds takes over that corner's fin (one fin, the corner's webs in the
// web layout, the point's radius): max(POINT_SNAP_MIN, POINT_SNAP_SHARE * radius), never more than the radius.
static constexpr double POINT_SNAP_MIN   = 2.;
static constexpr double POINT_SNAP_SHARE = 0.5;
// Two painted fins on the outline closer than this are one (the larger radius kept), so no web prints twice, mm.
static constexpr double POINT_MERGE      = 0.5;

// The Brim Ears points of `object` that stand on the bed, in its layer coordinates: the same frame and the same test
// (world z above 0 is left out) as the painted brim ears in Brim.cpp, so an ear and its fin share the spot.
std::vector<BrimFinPoint> brim_fin_points_of(const PrintObject &object);

// plan_brim_fins with Brim Ears points (Auto and Painted). Each point within its radius of an island's outer contour
// becomes a fin of its own radius: near a corner it takes over that corner (centred on the apex, with the corner's webs
// in the web layout), in Auto replacing the automatic fin there, so a point on a corner gives one fin, not two; elsewhere it is
// centred where it projects onto the outline, with one web square to the outline. brim_fin_count limits the automatic
// corners only. Points farther from the outline than their radius are left out and counted (points_skipped).
BrimFinPlan plan_brim_fins_with_points(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &settings,
                                       const std::vector<BrimFinPoint> &points, BrimFinReport *report = nullptr);

// The plan for a live object: its layers, its settings and its Brim Ears points (generate_brim_fins uses it). The bake
// (BF-3) should plan through this too, so painted fins bake as they print.
BrimFinPlan plan_brim_fins_of(const PrintObject &object, const std::vector<fins::FinLayer> &layers, const BrimFinSettings &settings,
                              BrimFinReport *report = nullptr);

// The one geometry source (the live fins and the bake): the plan's bodies and webs on every fin layer. The body on a
// layer is the union of its fins' discs (radius narrowing from `radius` on the bed to the top radius at
// brim_fin_height) minus the part's clearance (fins::part_clearance with the fin gap), never wider than the layer
// below; a fin whose foot loses more than MIN_FOOT_SHARE to `obstacles` (may be null; other support, blockers) is left
// out whole. Webs are 2-point paths in FinSlice::tines with their footprints in tine_areas, on every layer.
std::vector<fins::FinSlice> brim_fin_slices(const std::vector<fins::FinLayer> &layers, const BrimFinSettings &settings,
                                            const BrimFinPlan &plan, const std::vector<ExPolygons> *obstacles,
                                            BrimFinReport *report, const std::function<void()> &throw_if_canceled = {});

// The objects whose brim fins are on (their own value or the print's): an export for Bambu Studio drops the setting.
std::vector<std::string> objects_with_live_brim_fins(const Model &model, const DynamicPrintConfig &print_config);

} // namespace brimfins

// Generates the brim fins of `object` into its support layers, inserting support layers at object layer heights where
// none exist, and records their first-layer footprint (PrintObject::brim_fin_foot). No-op unless brim_fins is on;
// refused (report.refused_raft) with a raft. Runs in the support step after the other support and add-ons, which it
// keeps out of.
brimfins::BrimFinReport generate_brim_fins(PrintObject &object, const std::function<void()> &throw_if_canceled);

} // namespace Slic3r
