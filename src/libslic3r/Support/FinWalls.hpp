#pragma once

// Overhang fin walls: breakaway walls standing on the build plate under an overhang (support fins phase 1,
// tests/design_overhang_fin_walls.md, PR 1: Auto, walls standing on the bed).
//
// Credit: the technique is Slant3D's "designed-in supports", as specified by Support Fins
// (gittrahan/support-fins, printfins.com, MIT), whose overhang-wall primitive this follows: a thin vertical
// wall from the plate, contoured to the overhang above it and stopping a gap below it, in rows across the
// overhang and along its free edge. This is EdgeSlicer's own native implementation, written from the
// published description; no code was taken from that project or from the OrcaSlicer fin pull requests
// (#15839, #17234).
//
// A wall is the same machinery as an edge fin (Fins.hpp): it is planned on layer outlines, sliced layer by
// layer with the fins' own band slicer (slice_band: the gap off the part on its layer and on the layers up to
// the gap above, never growing, standing on the bed), printed as support extrusions on the object's own
// layers and kept out of other support. Only the placement is new: a wall's centre line lies under the
// part. Because a wall section never grows and is cut by the part up to the gap above it, each station of
// the wall stops one gap (rounded up to whole object layers) under the underside above it, so the wall's
// top follows the underside by itself. The top WALL_TIP_HEIGHT under the ceiling narrows to one bead. Where
// a row meets a sloped underside from the side, its end takes the fins' tines (one bead, one object layer,
// tine_depth into the part); under a level ceiling nothing faces a wall sideways, so it gets none.
//
// Walls win the overhangs they hold (owner D3 a): they are planned before the support generators, and the
// ceiling area within half the wall spacing of a wall's top becomes a support blocker
// (PrintObject::append_fin_wall_blockers). Support still covers everything the walls do not hold, cut back
// from the walls' footprint by the fin gap (displace_supports_for_fins).

#include "Fins.hpp"

#include <functional>
#include <memory>
#include <vector>

namespace Slic3r {

class PrintObject;
class PrintObjectConfig;

namespace fins {

// The top this many mm under the ceiling narrows to one bead (D11).
static constexpr double WALL_TIP_HEIGHT        = 1.;
// Rows and rim pieces shorter than this are dropped, mm.
static constexpr double WALL_MIN_LENGTH        = 3.;
// Full: the short walls under small overhangs and the fill rows may be this short, mm.
static constexpr double WALL_MIN_LENGTH_FULL   = 1.5;
// Full: no walls under the ceiling of a hole or slot whose free opening under it is narrower than this, mm (a wall
// inside one cannot be pulled out).
static constexpr double WALL_SMALL_HOLE        = 6.;
// A rim piece is at most this long and turns at most this much, so no rim is a ring that cannot be pulled
// out; pieces are WALL_RIM_BREAK apart.
static constexpr double WALL_RIM_MAX_LENGTH    = 40.;
static constexpr double WALL_RIM_MAX_TURN_DEG  = 90.;
static constexpr double WALL_RIM_BREAK         = 1.5;
// Rows stop this far short of the rim, mm (on top of a wall thickness).
static constexpr double WALL_ROW_RIM_CLEARANCE = 1.5;
// Overhang specks under this are dropped, mm^2.
static constexpr double OVERHANG_MIN_AREA      = 1.;
// A layer's overhang band at least layer height / tan(this) wide counts as level, degrees.
static constexpr double LEVEL_SLOPE_DEG        = 10.;
// A sloped region whose overhang drifts less than this in plan per mm of height has no downhill direction
// (a cone around a post): it gets level placement, unless it is curved (below).
static constexpr double SLOPE_MIN_DRIFT        = 0.2;
// Curved undersides (an inverted cone, a round ledge, an arc, a part tipped on its edge): a sloped region whose local
// downhill direction spreads over more than CURVED_MIN_SPREAD_DEG (the narrowest arc of directions holding
// CURVED_SPREAD_SHARE of the underside's edge) and opens out from the region (CURVED_MIN_DIVERGING of that edge rises
// away from the region's centre) gets rows that follow the local downhill direction, seeded along its uphill rim.
// A ridge or a dome (directions closing in) keeps the placement it had.
static constexpr double CURVED_MIN_SPREAD_DEG  = 25.;
static constexpr double CURVED_SPREAD_SHARE    = 0.9;
static constexpr double CURVED_MIN_DIVERGING   = 0.8;
// A rim edge faces uphill when its outward normal is within this of the local uphill direction, degrees.
static constexpr double CURVED_RIM_MAX_DEG     = 45.;
// A row cast downhill from the rim stops where the local uphill direction turns more than this from its own, degrees.
static constexpr double CURVED_ROW_MAX_TURN_DEG = 60.;
// Rows that converge stop where they come within half the spacing of a row kept before them; rows meeting head on
// (a tipped part's two faces) only keep this much more than a wall apart, mm.
static constexpr double CURVED_HEAD_ON_GAP     = 1.5;
// A curved region's shadow is closed by this before its rows are placed (cracks where a thin band came out in specks),
// and Full's fill rows there keep a wall and CURVED_HEAD_ON_GAP off its rows, mm.
static constexpr double CURVED_SHADOW_CLOSING  = 1.;

// Cutouts (support_fin_wall_cutouts, PR 4): diamond windows in each wall's own (s, z) plane, s along its centre
// line. The rails, posts, webs and the 55 degree roof rule are Support Fins' (gittrahan/support-fins, MIT); the
// layout below is our own. A window is CUTOUT_MIN_HOLE to CUTOUT_MAX_HOLE wide, its roof rises at CUTOUT_ROOF_DEG
// (steeper than the CUTOUT_ROOF_MIN_DEG rule, so a layer never reaches further over the window than
// layer height / tan(55 degrees)), with solid CUTOUT_FOOT_RAIL above the wall's foot, CUTOUT_TIP_RAIL under its full
// body's top (the one-bead tip above stays whole), CUTOUT_END_POST at each end and corner of a wall and CUTOUT_WEB
// between windows. A wall without room for a CUTOUT_MIN_HOLE window stays solid, and no window comes within
// CUTOUT_END_POST along the wall or CUTOUT_TIP_RAIL in height of a tine's attachment.
static constexpr double CUTOUT_FOOT_RAIL       = 1.2;
static constexpr double CUTOUT_TIP_RAIL        = 1.2;
static constexpr double CUTOUT_END_POST        = 2.;
static constexpr double CUTOUT_WEB             = 1.6;
static constexpr double CUTOUT_ROOF_MIN_DEG    = 55.;
static constexpr double CUTOUT_ROOF_DEG        = 60.;
static constexpr double CUTOUT_MIN_HOLE        = 3.;
static constexpr double CUTOUT_MAX_HOLE        = 6.;
// A wall's centre line is cut into straight runs where it turns more than this from the run's first direction; each
// run gets its own windows and end posts, mm and degrees.
static constexpr double CUTOUT_RUN_MAX_TURN_DEG = 6.;
// The wall's height profile is sampled this often along a run, mm.
static constexpr double CUTOUT_STATION         = 0.25;

struct WallSettings
{
    SupportFinWallsMode   mode    = sfwOff;
    double                spacing = 10.;   // largest distance between neighbouring walls, mm
    SupportFinWallCutouts cutouts = sfwcNone;
    // Thickness, gap, tine rhythm and depth, line width: the fins' own keys.
    FinSettings         fin;

    bool on() const { return mode != sfwOff; }

    // `support_line_width` is the object's support material flow width, mm.
    static WallSettings from_config(const PrintObjectConfig &cfg, double support_line_width);
};

WallSettings wall_settings_of(const PrintObject &object);

// Per object layer: how far (mm) past the layer below the part must reach to be an overhang. The normal
// supports' own rule (normal_support_lower_layer_offset, enforce layers left out), so support_threshold_angle
// 0 means what it means for support (the overlap rule). Layer 0 stands on the bed: 0.
std::vector<double> overhang_offsets(const PrintObject &object);
// For plain layers: layer height / tan(threshold_deg) (threshold_deg > 0).
std::vector<double> overhang_offsets(const std::vector<FinLayer> &layers, double threshold_deg);

// The overhang of each layer: what lies further than offsets[i] past the layer below, specks under
// OVERHANG_MIN_AREA dropped. Layer 0 has none.
std::vector<ExPolygons> detect_overhangs(const std::vector<FinLayer> &layers, const std::vector<double> &offsets);

// Overhangs joined across consecutive layers where they touch in plan: one underside.
struct OverhangRegion
{
    size_t     first  = 0;   // its lowest and highest object layer
    size_t     last   = 0;
    ExPolygons shadow;       // its plan view
    double     area   = 0.;  // the overhang area, mm^2
    bool       level  = true;
    Vec2d      uphill = Vec2d::Zero();  // sloped: unit, the way the underside rises (away from the part)
    // Full: the ceiling of a hole or slot too narrow to pull a wall out of (WALL_SMALL_HOLE): no walls.
    bool       small_hole = false;
    // Curved (CURVED_MIN_SPREAD_DEG): rows follow the local downhill direction. `level` and `uphill` keep what the
    // region would be otherwise: the placement used when no curved row fits. The local direction: points on the
    // part's edge under the underside (mm) and the unit way the underside rises there.
    bool               curved = false;
    std::vector<Vec2d> slope_at;
    std::vector<Vec2d> slope_up;
};

// Two layers' overhangs belong to one region when they lie within the layer's offset (the strip between them)
// plus half a millimetre of each other.
std::vector<OverhangRegion> overhang_regions(const std::vector<FinLayer> &layers, const std::vector<ExPolygons> &overhangs,
                                             const std::vector<double> &offsets);

// One wall: its centre line (scaled), from the bed up to its region's top.
struct FinWall
{
    Polyline centre;
    size_t   region    = 0;
    bool     rim       = false;
    // A row under a sloped underside: its first point faces the part, and it takes tines there on the tine
    // layers from tine_from to tine_to (the region's layers).
    bool     tined     = false;
    size_t   tine_from = 0;
    size_t   tine_to   = 0;
    double   top_z     = 0.;
    // Asked for by a fin spot painted on a downward face (D8): it must reach up to under `spot`.
    bool     painted   = false;
    Vec3d    spot      = Vec3d::Zero();
};

// What the planner and the slicer did, for the warnings and the tests.
struct WallReport
{
    bool   refused_raft     = false;
    size_t regions          = 0;
    size_t level_regions    = 0;
    size_t curved_regions   = 0;  // regions whose rows follow the local downhill direction
    size_t rows             = 0;
    size_t rims             = 0;
    size_t blocked          = 0;  // walls removed by painted support blockers
    size_t walls_standing   = 0;  // walls with a first layer
    size_t tines            = 0;
    size_t tines_skipped    = 0;  // tines left out where other support prints
    // The live generator's count of what other support (stabilizers, edge fins) took.
    size_t walls_lost       = 0;
    size_t tines_lost       = 0;
    // What the edge fins took at planning (the walls keep out of the fins' footprint): walls and tines that stand
    // without the fins and not with them.
    size_t walls_lost_to_fins = 0;
    size_t tines_lost_to_fins = 0;
    // Fin spots painted on downward faces (D8): placed as walls, already under an automatic wall, or out of reach.
    size_t painted          = 0;
    size_t painted_placed   = 0;
    size_t painted_on_auto  = 0;
    std::vector<Vec3d> painted_unreachable;
    // Full: walls whose lowest layer stands on the part's top (not the bed), fill rows under what the first pass left
    // bare, and overhang regions left out as small holes.
    size_t on_part          = 0;
    size_t fill_rows        = 0;
    size_t small_holes      = 0;
    // Cutouts: diamond windows cut, and the walls that got any.
    size_t windows          = 0;
    size_t cut_walls        = 0;
    double held_area        = 0.;  // mm^2, summed over the layers
    double bare_area        = 0.;  // overhang no wall holds, mm^2
    double bare_z           = -1.; // the lowest layer with bare overhang (its print_z), -1 for none
    double beyond_footprint = 0.;  // how far the walls reach beyond the object's own footprint, mm
};

// One object layer of walls: the wall sections (concentric loops), the one-bead tops (WALL_TIP_HEIGHT under
// the ceiling) and the tines, each open path with its footprint.
struct WallSlice
{
    ExPolygons body;
    Polylines  tips;
    ExPolygons tip_areas;
    Polylines  tines;
    ExPolygons tine_areas;
    // Cutouts: what the windows took out of `body`. Not printed; the walls' footprint and held areas count it, so
    // support never fills a window and the held areas are those of the solid walls.
    ExPolygons cuts;
};

struct WallPlan
{
    std::vector<ExPolygons>     overhangs;
    std::vector<OverhangRegion> regions;
    std::vector<FinWall>        walls;
    std::vector<size_t>         tine_layers;
    // Sliced with nothing but support blockers in the way: what the walls print with no stabilizers or edge
    // fins about. The held areas, the footprint and the blockers for support come from these.
    std::vector<WallSlice>      slices;
    // Per object layer: the ceiling a wall holds (within half the spacing of a wall's top, one gap and a
    // layer under it), and everything the walls print.
    std::vector<ExPolygons>     held;
    std::vector<ExPolygons>     footprint;
    // The walls' clearance off the part (part_clearance by the layers' bottoms), computed once and reused by the live
    // slicing.
    std::vector<ExPolygons>     clip;
    // Full: per layer, where a wall may start on the part's top one gap (whole layers) above it; empty for Auto.
    std::vector<ExPolygons>     standable;
    WallReport                  report;
};

// Overhangs, regions and wall placement (Auto: rim and rows under a level underside, rows downhill under a
// sloped one), and the tine layers. Fills plan.overhangs, regions, walls, tine_layers and the report counts.
// `painted` (may be null): fin spots painted on downward faces, each a wall under it unless an automatic wall
// stands within half the spacing of it.
void place_walls(const std::vector<FinLayer> &layers, const WallSettings &settings, const std::vector<double> &offsets, WallPlan &plan,
                 const std::vector<stabilizers::PaintedSpot> *painted = nullptr);

// The walls' sections at the layers, by the fins' rules (slice_band): `obstacles[i]` (other support on
// overlapping Z ranges, blocker volumes) are kept out of by half a line, and a wall that touches
// `blockers[i]` (painted support blockers) on any layer is left out whole. Either may be null.
// `clip` (may be null) is plan.clip when the plan has one.
// With settings.cutouts diamond, each wall is first sliced solid (what each layer stands on), then its windows are
// laid out on its own height profile and taken out of the printed bodies only (WallSlice::cuts); tips and tines stay.
std::vector<WallSlice> slice_walls(const std::vector<FinLayer> &layers, const WallSettings &settings, const WallPlan &plan,
                                   const std::vector<ExPolygons> *obstacles, const std::vector<ExPolygons> *blockers,
                                   WallReport *report, const std::function<void()> &throw_if_canceled,
                                   const std::vector<ExPolygons> *clip = nullptr);

// Full: per layer i, the part's top surfaces a wall section on layer i may stand on: the outline of the highest layer
// whose top is at least `gap` under layer i's bottom, less whatever lies on it up to layer i (grown by the gap).
std::vector<ExPolygons> part_tops(const std::vector<FinLayer> &layers, double gap);

// Per object layer i with an overhang: the part of layer i's overhang (everything past the layer below) within
// half the spacing of a wall section that stands at most a gap and a layer under layer i's bottom, or within half
// the spacing of the part on the layer below and the spacing of such a wall (it bridges from the part to the wall).
std::vector<ExPolygons> held_areas(const std::vector<FinLayer> &layers, const WallSettings &settings, const std::vector<WallSlice> &slices);

// Everything the walls take per layer (bodies, tips and tines, and the cutouts' windows, so it is the solid walls'
// footprint).
std::vector<ExPolygons> wall_footprints(const std::vector<WallSlice> &slices);

// The whole plan for plain layers: placement, slicing (with `obstacles` and `blockers`, either may be null),
// held areas, footprint and the bare area. `fin_obstacles` (may be null): the edge fins' footprint on the same
// object, which the walls keep out of like other obstacles (one plan for fins and walls); what it takes is counted
// in walls_lost_to_fins. `painted` as for place_walls.
WallPlan plan_walls(const std::vector<FinLayer> &layers, const WallSettings &settings, const std::vector<double> &offsets,
                    const std::vector<ExPolygons> *obstacles, const std::vector<ExPolygons> *blockers,
                    const std::function<void()> &throw_if_canceled,
                    const std::vector<stabilizers::PaintedSpot> *painted = nullptr, const std::vector<ExPolygons> *fin_obstacles = nullptr);

// The walls' sections as the fins' FinSlice, for emit_fin_slices (tips and tines are open paths).
std::vector<FinSlice> to_fin_slices(std::vector<WallSlice> slices);

// The plan of a PrintObject, with its support blockers, the edge fins' footprint (FinStepPlan) and its fin spots
// painted on downward faces (null unless PrintObject::fin_walls_active()).
std::shared_ptr<WallPlan> plan_fin_walls(const PrintObject &object, const std::function<void()> &throw_if_canceled);

} // namespace fins

// Generates the overhang fin walls of `object` into its support layers (after the support generators, the
// side stabilizers and the edge fins, which they keep out of), inserting support layers at object layer
// heights where none exist. No-op unless support_fin_walls is on; refused (report.refused_raft) with a raft.
fins::WallReport generate_fin_wall_supports(PrintObject &object, const std::function<void()> &throw_if_canceled);

} // namespace Slic3r
