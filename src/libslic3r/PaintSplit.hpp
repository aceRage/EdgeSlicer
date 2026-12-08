#pragma once
// Paint Split (tests/design_paint_split.md): split a part by a painted or picked REGION. The user selects
// surface with a one-state mask (ENFORCER = "goes with the piece"); each connected component of the mask
// becomes one closed piece, cut out by a closed cutter solid (P1: the Plane style) through ONE Manifold
// Split, after which the keep-connected rule (design 4.2) decides which cut components really leave the body.
//
// No GUI dependencies; everything here is testable headless (tests/libslic3r/test_paint_split.cpp).
#include "BoundingBox.hpp"
#include "DrawCut.hpp"
#include "Point.hpp"
#include "TriangleSelector.hpp"
#include <admesh/stl.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {

class PaintSplitEngine; // PaintSplitEngine.hpp

// Refusals and failures. paint_split_error_message() gives the (translatable) text; nothing here throws.
enum class PaintSplitError {
    None,
    OpenMesh,      // no longer returned: open parts are repaired while splitting (RepairFailed when that fails)
    NonManifold,   // closed, but Manifold does not accept it (self-touching, non-manifold edges)
    EmptyMask,     // nothing selected
    NoBoundary,    // a component covers a whole closed shell: there is no boundary to cut along
    Band,          // no longer returned: a band is cut as one cut per edge (owner 2026-11-25, D7 reversed)
    MultiLoop,     // no longer returned: a region with several edges is cut once per edge
    BadComponent,  // the component index is out of range
    BooleanFailed, // Manifold failed during the split
    EmptyPiece,    // no cut component carries the selection (the cutter misses the region)
    EmptyBody,     // the piece would take the whole part
    RepairFailed,  // the part has holes or slivers that the automatic repair could not close
    VoxelFailed,      // the nearest-skin field could not be meshed (no OpenVDB in this build, or a broken claim)
};
const char* paint_split_error_message(PaintSplitError err);

// Non-fatal findings, listed in the panel's Output Log.
enum class PaintSplitWarning {
    PlaneFarFromBoundary, // design 4.3b guard: the fitted plane is far from a twisted boundary loop
    VolumeMismatch,       // piece + body + loose != source within 1e-6 relative (kerf 0 only)
    ReunionSeam,          // the re-union left cut faces inside the body; the subtract fallback was used
    ComponentsReturned,   // some cut components carried no selection and went back to the body
    PiecesAttached,       // some body-side material hung only from the piece and was attached to it (D18)
    LoosePieces,          // ... or was broken off as loose parts
    Repaired,             // the part had holes or slivers; they were closed for the split (owner 2026-11-25)
};
const char* paint_split_warning_message(PaintSplitWarning w);

// ---------------------------------------------------------------------------------------------------------
// Region and boundary (design 4.1)
// ---------------------------------------------------------------------------------------------------------

// ---------------------------------------------------------------------------------------------------------
// Repair while splitting (owner hand test 2026-11-25: "Repair" first dropped the painting and blocked the
// split). An open part is closed here instead, for the split only: the volume's own mesh and painting are not
// touched, and the halves take the painting back by the Cut's spatial remap.
// ---------------------------------------------------------------------------------------------------------

struct PaintSplitRepairStats
{
    bool needed{ false };          // the input was not a closed, welded mesh
    bool ok{ true };               // the output is closed (every edge used by exactly two faces)
    int  welded{ 0 };              // vertices merged by the tolerance weld (float slivers)
    int  degenerate_removed{ 0 };  // faces dropped because the weld collapsed them
    int  holes_filled{ 0 };        // boundary loops closed with a fan
    int  faces_added{ 0 };
    int  nonmanifold_edges{ 0 };   // edges used by more than two faces after the repair (then ok == false)
};

// Welds exact and near-coincident vertices (float slivers), drops the faces that collapse, and closes every
// boundary loop with a fan around its centroid. The kept faces stay in their input order and the added ones
// come after them; `old_to_new` (input facet -> output facet, -1 = dropped) lets a mask follow. Returns
// stats.ok. A closed, welded input comes back unchanged with stats.needed == false.
bool paint_split_repair(const indexed_triangle_set& in, indexed_triangle_set& out, std::vector<int>* old_to_new,
                        PaintSplitRepairStats& stats);
// A one-state mask (or any painting) of the input, carried onto paint_split_repair()'s output: dropped facets
// lose their entries, added facets are unpainted.
TriangleSelector::TriangleSplittingData paint_split_remap_mask(const TriangleSelector::TriangleSplittingData& mask,
                                                               const std::vector<int>& old_to_new);

struct PaintSplitLoop
{
    std::vector<DrawCutSample> pts;   // closed: the last sample connects back to the first
    double                     length{ 0. };
    bool                       is_outer{ false };
    // From the unselected skin just across this edge to the selected skin just inside it (a few facet rings
    // on each side). It says which side of this edge's cut the piece is on, locally, which the whole region
    // cannot say for a band or a hole.
    Vec3d                      inward{ Vec3d::Zero() };
    // Centroids of the unselected facets just across the edge: the cut must part them from the piece.
    std::vector<Vec3d>         across;
};

struct PaintSplitRegionParams
{
    // Unselected islands inside a component (eyes inside a painted face) of at most this share of the
    // component's selected area are filled, i.e. join the selection (design D7: 10 %).
    double fill_holes_pct{ 10. };
    // R4 "Select every colour" (design 8.4 G3): the mask carries the painted states themselves (see
    // paint_split_every_colour_mask), and a component is a connected patch of ONE state, so patches of two colours
    // that touch are two components (two pieces). Off: any selected state joins any other, as one region.
    // With it, a patch under min_colour_area (mm squared, before the hole fill) is a speck and stays with the rest,
    // and when the patches cover the whole part the biggest one is left as the body (the rest must keep something).
    bool   by_colour{ false };
    double min_colour_area{ 4. };
};

struct PaintSplitRegion
{
    PaintSplitError       error{ PaintSplitError::None };
    // The strict retriangulation of the mask (the same one extract_color_patches() builds): the mask's
    // sub-facets as real triangles over the source surface, closed.
    indexed_triangle_set  surface;
    std::vector<int>      facet_comp;    // per surface facet: -1 = unselected, else the component id
    std::vector<std::vector<PaintSplitLoop>> loops; // per component, after the hole fill; [0] is the outer one
    std::vector<double>   area;          // per component, selected area after the hole fill
    std::vector<int>      holes_filled;  // per component
    std::vector<PaintSplitError> comp_error; // per component: None or NoBoundary (bands and several edges are cut, one cut per edge)
    std::vector<int>      comp_state;    // per component: the mask state it was selected with (by_colour: the filament, 1-based)
    int                   specks_dropped{ 0 };      // by_colour: patches left with the rest for their size
    int                   body_state{ 0 };          // by_colour, every surface painted: the state of the patch kept as the body
    // The part was open: the region was taken on paint_split_repair()'s output, and the split repairs too.
    bool                  repaired{ false };
    PaintSplitRepairStats repair;

    size_t num_components() const { return area.size(); }
    bool   component_ok(int comp) const
    {
        return error == PaintSplitError::None && comp >= 0 && size_t(comp) < comp_error.size() &&
               comp_error[size_t(comp)] == PaintSplitError::None;
    }
};

// `mesh` is the part's own mesh; `mask` its one-state selection (any painted state counts as selected).
// An open mesh is repaired first (paint_split_repair) and the mask carried onto it; only a failed repair is
// refused (RepairFailed).
PaintSplitRegion paint_split_region(const indexed_triangle_set& mesh, const TriangleSelector::TriangleSplittingData& mask,
                                    const PaintSplitRegionParams& params = {});
// Carries a region into another frame (the cut frame): surface vertices and loop samples.
void paint_split_transform(PaintSplitRegion& region, const Transform3d& trafo);

// ---------------------------------------------------------------------------------------------------------
// Plane style (design 3.3b / 4.3b)
// ---------------------------------------------------------------------------------------------------------

struct PaintSplitPlaneParams
{
    double offset{ 0. };      // mm along the normal (towards the piece)
    double tilt_u_deg{ 0. };  // about the plane's first in-plane axis
    double tilt_v_deg{ 0. };  // about the second
    bool   snap_to_bed{ false }; // force the normal to +-Z
};

struct PaintSplitPlane
{
    bool   valid{ false };
    Vec3d  normal{ Vec3d::UnitZ() };  // points to the piece's side (where most of the selected area lies)
    Vec3d  point{ Vec3d::Zero() };    // on the plane, after Offset
    Vec3d  u{ Vec3d::UnitX() }, v{ Vec3d::UnitY() }; // in-plane basis, u x v = normal
    double max_loop_distance{ 0. };   // of the outer loop's samples from the fitted plane (before Offset/Tilt)
    bool   far_from_boundary{ false };
};

// Fits the plane of component `comp`'s outer loop (PCA of the length-weighted samples), points it at the
// selection and applies Offset / Tilt / Snap.
PaintSplitPlane paint_split_fit_plane(const PaintSplitRegion& region, int comp, const PaintSplitPlaneParams& params = {});
// The same for any one of the component's loops. With one loop the normal points at the side holding most of
// the selected area (as above); with several it points across that loop, from the unselected skin to the
// selected skin next to it (PaintSplitLoop::inward), so each cut of a band or around a hole faces the right way.
PaintSplitPlane paint_split_fit_loop_plane(const PaintSplitRegion& region, int comp, int loop, const PaintSplitPlaneParams& params = {});
// The cut face a plane makes for one loop (the preview of the cut surface): the cross-section of the closed
// `mesh` (same frame as the region) by the plane, keeping only the islands the loop runs round. Triangles
// facing along the plane's normal; empty when the plane misses the part.
indexed_triangle_set paint_split_cap(const indexed_triangle_set& mesh, const PaintSplitPlane& plane, const PaintSplitLoop& loop);
// The closed half-space box on the normal's side of the plane, big enough to contain `bbox` (inflated 1 mm).
indexed_triangle_set paint_split_half_space(const PaintSplitPlane& plane, const BoundingBoxf3& bbox);
// The closed slab |distance| <= kerf / 2 around the plane, over the same extent.
indexed_triangle_set paint_split_slab(const PaintSplitPlane& plane, const BoundingBoxf3& bbox, double kerf);

// ---------------------------------------------------------------------------------------------------------
// Nearest skin (the owner's choice, 2026-11-26): the piece is the material nearer to the region's selected skin
// than to any other skin of the part, optionally no deeper than Depth. On the skin the cut meets the paint line
// itself (to about a voxel); inside it runs where the two skins are equally near, so it stays local, and bands,
// holes and fused contacts (legs against a sack) need nothing special. The field is sampled on a voxel grid over
// the region's neighbourhood and its zero level set (the "claim") is cut out of the exact mesh.
// ---------------------------------------------------------------------------------------------------------

// R7 (design 3.3c, 4.3c and 9): how the piece's inner wall is made.
//   NearestSkin  the claim above: the wall meets the skin on the paint line and runs where the two skins are equally near.
//   Shell        (R7c, the owner's R7b hand test, 2026-12-03) a skin of constant depth that follows the surface, its floor
//                the paint offset inward by Depth. R7e (the owner's psr7b hand test, 2026-12-04): its walls are built
//                from the paint line itself, a ruled surface along the selection's inward normal (averaged near the line
//                and smoothed along it), leaning by Taper into the piece or out of it (taper_out), Depth long, cut
//                with booleans, so the cut face is the line's own sweep. Where the floor wraps the material behind it
//                (a leg painted all round) that core joins the piece, closed across the opening by a cap from the
//                walls' feet, so a thin feature comes off solid, not as a stripped skin (shell_enclose).
//   (1 was R7's Projected prism, removed in R7d after the owner's hand tests: its value is not reused.)
enum class PaintSplitStyle : int { NearestSkin = 0, Shell = 2 };

// R1 (design 8.2 E1, 8.3 S1/S2, D22, D23 a; PaintSplitField.cpp): the same field, sampled coarse to fine only
// near its zero set, meshed by marching tetrahedra with exact roots, refined near the skin and smoothed with the
// seam pinned. `dense` keeps the P2 evaluation (a dense grid meshed by OpenVDB) for comparison.
struct PaintSplitSkinParams
{
    double depth{ 0. };               // mm under the selected skin; 0 = unlimited (to where another skin is nearer)
    double voxel{ 0. };               // mm; 0 = automatic (dense: from max_samples over the claim's box; sparse: 0.6 mm)
    size_t max_samples{ 6000000 };    // dense: the voxel budget of the automatic size
    bool   dense{ false };            // the P2 engine (no smoothing, no near-skin refinement)
    double smoothing{ 0.5 };          // "Smooth cut face", 0..1: Taubin passes = 20 x this (D22)
    size_t max_cells{ 1000000 };      // sparse: the fine-cell budget; past it the voxel doubles (the owner's figure: 0.27-0.63M)
    int    skin_refine{ 3 };          // sparse: near-skin refinements, each halving the voxel next to the skin (not below 0.05 mm)
    int    root_iterations{ 4 };      // sparse: regula falsi steps per edge root (0 = linear roots)
    bool   allow_complement{ true };  // sparse: mesh the complement when the selected skin is the larger side
    double simplify{ 0.02 };          // sparse: mm; Manifold collapses the claim's edges that move it less (0 = off)
    // R2 (owner's R1 hand test, 2026-11-27: "still a bit rough around the skin selection"), sparse only, 0..1 (Advanced,
    // "Smooth along the skin"). 0 is R1: everything within 1.5 voxels of the skin is pinned and the smoothing reaches
    // full weight at 3 voxels, so the wall next to the skin keeps every wiggle of the paint line. Above 0 only a thin seam
    // band (2 near-skin voxels, at least 0.1 mm) is pinned, the smoothing reaches full weight much closer to the skin
    // (0.5 mm at 1), and extra passes (40 at 1) smooth the finer mesh there. The seam itself stays where it was.
    double skin_smoothing{ 0.75 };
    // Tuning of the above (tests and the hidden harness; -1 = from skin_smoothing): the seam band pinned (mm), where
    // the smoothing reaches full weight (mm from the skin), and the extra passes next to the skin.
    double skin_pin{ -1. };
    double skin_ramp{ -1. };
    int    skin_extra_passes{ -1 };
    // R2 (E7): these components' selected skin counts as neither side: the claim reaches into their territory, which an
    // earlier cut of the same pass took already. Their shared wall is then that earlier cut alone (one surface, not two
    // near-coincident ones). paint_split_assign_nearest_multi() sets it; it is part of a cached claim's key.
    std::vector<int> exclude_components;
    // R2 (E5): set from another thread to stop the evaluation; the claim then comes back empty with stats.canceled.
    const std::atomic<bool>* cancel{ nullptr };
    // R3 (design 8.4 G4, owner 2026-11-28), sparse only: the normal-cone gate, Advanced "Fused-neighbour cone". A point p
    // is claimed only when it lies within this half angle (degrees) of the inward normal under its nearest selected
    // skin point c: (p - c).(-n_c) >= cos(angle) |p - c|, taken into the field with max(). 180 = off: R2's claim bit for
    // bit. When on, a point exactly as near to the selected skin as to the rest of it (the wedge under a paint line that
    // runs along a crease, which R2 left to rounding) goes to the rest where it lies under the rest's skin there, else to
    // the selection.
    double cone_deg{ 75. };
    // The normal n_c: 0 = the selected facet's own (the gate then only ever acts where c lies on the paint line); above
    // 0 the selected skin's normals averaged over this radius in mm, interpolated at c.
    double cone_normal_mm{ 0. };
    // The gate rejects nothing within this depth (mm) under the skin, so a sharp bump keeps its skin side (-1 = 2 voxels).
    double cone_ramp{ -1. };
    // R7c: the walls lean by Taper (percent, 0..100). R7h (the owner's psr7e hand test, 2026-12-06: 10-20 % barely
    // showed): the angle off the normal is paint_split_taper_angle(), 60 x (1 - (1 - t)^2) degrees for t = taper / 100
    // (10 % = 11.4, 20 % = 21.6, 35 % = 34.7, 50 % = 45, 100 % = 60 degrees; R7c-R7g used atan(t), 100 % = 45). 0 = Auto's
    // straight walls (the field then is R3's bit for bit). The Shell style sets it.
    double taper_pct{ 0. };
    // R7d: the walls lean out of the piece instead (the piece is wider at its floor than at the paint line, an undercut):
    // the claim is taper_c ds - du rather than ds - taper_c du. Ignored at taper 0.
    bool   taper_out{ false };
    // R7c Shell: the material deeper than Depth under the selection (the core, out to where another skin is nearer) joins
    // the piece where the floor wraps it: a core component with at least this share of its surface on the floor (a leg or
    // an arm painted all round) goes whole to the piece; one that the rest of the part bounds (under a band, behind a
    // badge, a plate painted on one side) stays with the rest. 0 = never (always a skin); above 1 = never.
    double shell_enclose{ 0.55 };
    // R7h Shell "Key depth" (mm): where the paint goes all the way round (a leg, an arm: a capped loop), the cut is a
    // slanted band from the paint line, Key depth deep along the painted surface's inward normal and leaning by Taper,
    // closed by a flat top at that depth: a frustum, so In and Out key the pieces together visibly. On a limb thinner
    // than that, each ruling stops 40 % of the way across the part (the top shrinks towards a point: about R7f's cone).
    // Below Depth the band is Depth deep. 0 = no band: the R7f cap, a cone leaning by Taper from the Depth walls' feet.
    // Badges and bands that do not go round are unaffected (their walls are Depth deep).
    double key_depth{ 0. };

    // Membrane cap, option C (tests/design_paint_split_cutter_solid.md section 15; off by default, Developer mode's
    // "Membrane cap" in the gizmo): Shell keeps R7h's walls and short barrier, and a capped loop's cap (stage 0, the real
    // walls) is the membrane instead of R7h's fan or projected cap: a height field over the walls' feet (soap film plus
    // the rest of the Key depth band, leaning by Taper), thickened towards the rest into a prism, its skirt running back
    // along the walls. The walls stay Depth deep. The feet's small zigzag loops are dropped first (R7h's untangle, up to
    // untangle_max), and only then smoothed. A loop the membrane cannot cap (its feet project simply onto no plane, or the
    // selection lies on both sides of it) keeps R7h's cap at Depth.
    struct MembraneCap
    {
        bool        on{ false };
        double      skirt{ 1.0 };         // mm outside the feet, along the walls (at most 0.7 x the walls' median reach)
        double      thick{ 0.8 };         // the prism, towards the rest (mm)
        double      grid{ 0.5 }, grid_fine{ 0.25 }, fine_band{ 1.0 };
        double      smin{ 0.3 };          // the band-to-top crease rounding (mm)
        double      eps{ 0.05 };          // the skirt's top this far on the rest's side of the walls' continuation (mm)
        double      past{ 0.1 };          // the walls' blades past their feet under a membrane cap (R7h: 0.3, 0.6 with Key)
        int         taubin{ 60 };         // feet that project simply onto no plane: Taubin passes on the cap's rim (6, 20, 60
                                          // up to this; 0 = never), the rim held within 0.8 x the skirt of the feet
        bool        untangle{ true };     // R7h's untangle (small zigzag loops dropped from the rim) before smoothing
        double      untangle_max{ 6.0 };  // a plane whose untangle drops a point further than this (mm) from the kept rim
                                          // is refused: that is a fold of the feet, not their zigzag
        double      one_side_max{ 0.02 }; // a cap with more of the nearby selection on the rest's side than this takes R7h's
        std::string dump;                 // tests only: a path prefix for the feet, caps and blades as OBJ (never set by the app)
    };
    MembraneCap membrane;

    // R7: the style.
    PaintSplitStyle style{ PaintSplitStyle::NearestSkin };
};

// R7d: the Paint Split gizmo's saved cut style (its undo snapshots, archive `version`: 0 Auto, 1 Nearest skin, 2 R7's
// Projected, 3 Shell) as it loads now. Projected, removed in R7d, loads as Shell (3) and sets `was_projected`; versions
// before 8 held retired styles and load as Auto (0); anything out of range loads as Auto.
int paint_split_saved_style(int version, int saved, bool* was_projected = nullptr);

// R7h: the Shell walls' lean off the normal (radians) for a Taper in percent: 60 x (1 - (1 - t)^2) degrees, t = pct / 100
// clamped to 0..1 (steeper at the low end than R7c's atan(t), so 10-20 % shows).
double paint_split_taper_angle(double taper_pct);

// Option C's untangle (R7h's, on a membrane cap's rim): a closed loop of points seen along `normal`; the short runs between
// two crossing edges (at most min(40, n / 4) points each) are dropped until none is left or 12 points remain. Returns the
// kept points' indices in order; `dev` gets the dropped points' furthest distance from the chord that replaced them (mm).
// MembraneCap::untangle_max bounds that distance: a larger one is a fold of the walls' feet, not their zigzag.
std::vector<size_t> paint_split_untangle_loop(const std::vector<Vec3d>& loop, const Vec3d& normal, double* dev = nullptr);

inline bool paint_split_cone_on(const PaintSplitSkinParams& p) { return !p.dense && p.cone_deg < 180. - 1e-9; }

// What evaluating one claim cost and gave (the stage timers, design 8.1 step 0).
struct PaintSplitClaimStats
{
    double voxel{ 0. }, near_skin_voxel{ 0. };
    bool   complement{ false };
    bool   canceled{ false };
    size_t cells{ 0 }, samples{ 0 }, queries{ 0 }, triangles{ 0 };
    size_t simplified{ 0 };           // triangles of the cutter after Manifold's simplify (paint_split_assign_nearest)
    double setup_s{ 0. }, field_s{ 0. }, mesh_s{ 0. }, smooth_s{ 0. };
    size_t closure{ 0 };              // cells the closure pass added (R3: the gate breaks the field's Lipschitz bound)
    // R7c Shell: the cores found under the floor, how many of them joined the piece, and each core's share of surface on
    // the floor (the shell_enclose test).
    size_t              shell_cores{ 0 };
    size_t              shell_cores_filled{ 0 };
    std::vector<double> shell_core_floor;
    // R7e Shell: the walls' samples along the paint line, the loops closed by a cap across the core, and the seconds the
    // walls' solids and booleans took.
    size_t              shell_wall_samples{ 0 };
    size_t              shell_caps{ 0 };
    double              shell_wall_s{ 0. };
    // R7h: the loops given a Key depth band, the cores joined by the real walls (their own closed side) or by the short
    // barrier's fill, and whether a Key depth cut was redone without the band (Key depth 0) because a core needed the fill.
    size_t              shell_key_loops{ 0 };
    size_t              shell_real_joins{ 0 };
    size_t              shell_fill_joins{ 0 };
    bool                shell_key_fallback{ false };
    // Membrane cap spike (PaintSplitSkinParams::membrane): capped loops given the membrane, capped loops that kept R7h's
    // cap, the seconds the membranes took, and one line per capped loop (plane, smoothing, one-side test, rim in material).
    size_t              membrane_caps{ 0 };
    size_t              membrane_refused{ 0 };
    double              membrane_s{ 0. };
    std::string         membrane_log;
};

struct PaintSplitClaim
{
    indexed_triangle_set mesh;                // closed, outward
    bool                 complement{ false }; // the mesh is the claim's complement near the part: piece = part - mesh
    PaintSplitClaimStats stats;
    uint64_t             key{ 0 };            // paint_split_claim_key() of what it was computed from (0 = unknown)
    // Why the mesh is empty when it is (None: unknown, reported as VoxelFailed).
    PaintSplitError      error{ PaintSplitError::None };
    // R7e Shell: per facet of `mesh`, 1 where it is a wall (the sweep of the paint line, or a cap across a core), 0 on
    // the floor. Show cut draws the walls only (the floor follows the paint Depth under it). Empty: no such split.
    std::vector<uint8_t> wall;
};

// R2 (E4/E7): a part prepared once for any number of claims and one cut: repaired (when open), hashed, and its
// "surely outside" flood grid built once per voxel size and shared.
class PaintSplitOutside; // PaintSplitField.cpp
struct PaintSplitPart
{
    bool                  ok{ false };   // closed (paint_split_repair succeeded)
    indexed_triangle_set  mesh;          // the closed part: the input, or its repair
    PaintSplitRepairStats repair;
    uint64_t              hash{ 0 };     // of `mesh`
    struct Cache;
    std::shared_ptr<Cache> cache;        // the flood grids, built on first use (thread-safe)
};
PaintSplitPart paint_split_prepare_part(const indexed_triangle_set& mesh);
// What a claim depends on: the part, the region (its skin and components), the component and every parameter
// that changes the claim. A cached claim whose key differs is computed again.
uint64_t paint_split_claim_key(const PaintSplitPart& part, const PaintSplitRegion& region, int comp, const PaintSplitSkinParams& params);

// The cutter of component `comp` (same frame as the region), empty on failure.
PaintSplitClaim paint_split_nearest_cutter(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                           const PaintSplitSkinParams& params);
// The same on a prepared part (no repair, the flood grid shared); the claim's key is set.
PaintSplitClaim paint_split_nearest_cutter(const PaintSplitPart& part, const PaintSplitRegion& region, int comp,
                                           const PaintSplitSkinParams& params);
// The claim of component `comp` as a closed mesh (never the complement), empty on failure. `voxel_used`
// receives the voxel size.
indexed_triangle_set paint_split_nearest_claim(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                               const PaintSplitSkinParams& params, double* voxel_used = nullptr);
// The part of the claim's surface that lies inside the part: the cut surface, for the preview.
indexed_triangle_set paint_split_claim_cut_surface(const indexed_triangle_set& mesh, const indexed_triangle_set& claim);
// One pass's claims (each computed with the earlier ones excluded): claim k's surface inside the part and outside
// every earlier claim, so a shared wall is drawn once, where the cut will be.
// `exact`: the
// walls are taken from the booleans themselves, piece k = rest AND claim k, rest minus it, so they are clipped at the
// skin exactly as Apply cuts them (without the keep-connected rule). About one boolean per claim.
std::vector<indexed_triangle_set> paint_split_claim_cut_surfaces(const indexed_triangle_set& mesh,
                                                                 const std::vector<const PaintSplitClaim*>& claims,
                                                                 const std::atomic<bool>* cancel = nullptr, bool exact = false);

// ---------------------------------------------------------------------------------------------------------
// The keep-connected rule (design 4.2)
// ---------------------------------------------------------------------------------------------------------

enum class PaintSplitLooseMode {
    AttachToPiece, // D18 default: body-side material hanging only from the piece goes with the piece
    Loose          // ... or it becomes loose parts of its own
};

struct PaintSplitAssignParams
{
    PaintSplitLooseMode loose_mode{ PaintSplitLooseMode::AttachToPiece };
    // A cut component carries the selection when the selected area on its surface is at least this share
    // of the region component's selected area (design 4.2 A2).
    double carry_frac{ 0.01 };
    // Kerf: a closed solid (paint_split_slab) removed from both sides, but only within the dilated hull of
    // the carrying piece, so a returned component never gets a slot through it (design 4.2 C). May be null.
    const indexed_triangle_set* kerf_solid{ nullptr };
    double                      kerf{ 0. };
    // Several loops: the rest of the part falls into pieces. The one that becomes the body (the part the next
    // region is cut from) is the one holding most of these points (the other regions' selected skin), then the
    // biggest. Points on the source surface, same frame.
    std::vector<Vec3d>          body_hints;
};

// The re-union measurement (design 4.2 A3, the P1 open question). The cut faces are the faces whose
// provenance is the cutter. When the re-union welds the returned components back seam-free, the body keeps
// exactly the cut faces the piece has (they mate); any excess is a membrane left inside the body.
struct PaintSplitRejoin
{
    int    returned{ 0 };              // piece-side components given back to the body
    int    body_components_before{ 0 }; // body-side components right after the Split
    int    body_components_after{ 0 };  // after the re-union
    double piece_cut_area{ 0. };       // area of cutter faces on the carrying piece
    double body_cut_area_reunion{ 0. }; // ... on the body after the re-union
    double membrane_area{ 0. };        // body_cut_area_reunion - piece_cut_area
    double reunion_volume_delta{ 0. }; // vol(body after union) - vol(body before) - sum vol(returned)
    int    reunion_genus{ 0 };         // genus of the re-unioned body (Manifold::Genus)
    bool   clean{ true };              // membrane_area within tolerance
    bool   fallback_used{ false };     // body = source - piece instead
};

// Seconds per stage of one region's split (design 8.1 step 0). The engine fills repair .. cut; the Cut wrapper
// adds paint (exact carry plus finalize()) and wrapper (the rest of perform_with_cutter_solid), and total.
struct PaintSplitTimes
{
    double repair{ 0. }, field{ 0. }, mesh{ 0. }, smooth{ 0. }, cut{ 0. }, wrapper{ 0. }, paint{ 0. }, total{ 0. };
    double engine() const { return repair + field + mesh + smooth + cut; }
};

struct PaintSplitPieces
{
    PaintSplitError                   error{ PaintSplitError::None };
    indexed_triangle_set              piece;
    indexed_triangle_set              body;
    std::vector<indexed_triangle_set> loose;
    int                               returned_components{ 0 };
    int                               attached_components{ 0 };
    double                            piece_volume{ 0. }, body_volume{ 0. }, loose_volume{ 0. }, source_volume{ 0. };
    PaintSplitRejoin                  rejoin;
    std::vector<PaintSplitWarning>    warnings;
    int                               bad_loop{ -1 }; // EmptyPiece: the loop (0-based) whose cut failed
    // paint_split_assign_nearest: per facet of piece / body / each loose part, 1 when it comes from the source mesh
    // (an untouched or seam-crossed skin facet), 0 on the cut face. Exact paint carry (E10) reads it.
    std::vector<uint8_t>              piece_from_source, body_from_source;
    std::vector<std::vector<uint8_t>> loose_from_source;
    PaintSplitTimes                   times;
    PaintSplitClaimStats              claim;

    bool ok() const { return error == PaintSplitError::None; }
};

// Splits `mesh` (closed; same frame as `region` and `cutter`) by the closed `cutter`. The piece is
// mesh AND cutter (piece_inside) or mesh \ cutter, reduced to the components that carry component `comp` of
// `region`; everything else is the body (plus the loose parts, in Loose mode).
PaintSplitPieces paint_split_assign(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                    const indexed_triangle_set& cutter, bool piece_inside,
                                    const PaintSplitAssignParams& params = {});

// The nearest-skin split: piece = the part AND the claim (paint_split_nearest_claim), reduced to the components that
// carry the selection; the rest of the part falls into connected pieces as above.
PaintSplitPieces paint_split_assign_nearest(const indexed_triangle_set& mesh, const PaintSplitRegion& region, int comp,
                                            const PaintSplitSkinParams& skin, const PaintSplitAssignParams& params = {});

// R2 (E7): every component in `comps` in one pass. The part is repaired and imported once; claim k is computed (in
// parallel) with comps[0..k) excluded, so it reaches into the earlier pieces' territory and its wall against them is
// the earlier cut alone; piece k is then the rest AND claim k, the rest loses it, and what is left in the end falls
// into connected pieces: the biggest is the body, the others come back in `loose`. `cached` (optional, one per comps
// entry, null = compute) are reused when their key matches.
struct PaintSplitMultiPieces
{
    PaintSplitError                   error{ PaintSplitError::None };
    int                               bad_index{ -1 }; // the comps entry that failed
    std::vector<indexed_triangle_set> pieces;          // per comps entry
    std::vector<std::vector<uint8_t>> pieces_from_source;
    std::vector<double>               piece_volume;
    indexed_triangle_set              body;
    std::vector<uint8_t>              body_from_source;
    std::vector<indexed_triangle_set> loose;
    std::vector<std::vector<uint8_t>> loose_from_source;
    double                            body_volume{ 0. }, loose_volume{ 0. }, source_volume{ 0. };
    int                               returned_components{ 0 };
    int                               claims_reused{ 0 };
    size_t                            rest_specks{ 0 }; // rest pieces dropped as specks (volume at most max(0.01 mm3, 1e-7 x the part))
    std::vector<PaintSplitWarning>    warnings;
    std::vector<PaintSplitTimes>      times;  // per comps entry: field, mesh, smooth (its claim) and cut (its booleans)
    std::vector<PaintSplitClaimStats> claims; // per comps entry
    PaintSplitTimes                   total;  // repair, field..smooth summed, cut = every boolean incl. the rest

    bool ok() const { return error == PaintSplitError::None; }
};
PaintSplitMultiPieces paint_split_assign_nearest_multi(const indexed_triangle_set& mesh, const PaintSplitRegion& region,
                                                       const std::vector<int>& comps, const PaintSplitSkinParams& skin,
                                                       const std::vector<std::shared_ptr<const PaintSplitClaim>>& cached = {});
// The parameters claim k of such a pass is computed with (comps[0..k) excluded).
PaintSplitSkinParams paint_split_pass_params(const PaintSplitSkinParams& skin, const std::vector<int>& comps, size_t k);

// What Cut::perform_with_cutter_solid() needs besides the cutter (design 4.4).
struct PaintSplitKeep
{
    int                     mask_volume_idx{ -1 };    // the model part of the source object the mask is on
    const PaintSplitRegion* region{ nullptr };        // the mask's region, ALREADY in the cut frame
    int                     component{ 0 };           // which region component becomes the piece
    std::vector<PaintSplitPlane> planes;              // the Plane style: ONE plane, cut frame (Cut::perform_with_paint_split_planes)
    bool                    nearest_skin{ false };    // the nearest-skin split (wins over the plane)
    PaintSplitSkinParams    skin;
    PaintSplitAssignParams  assign;                   // kerf_solid, if any, also in the cut frame
    bool                    cut_only_painted_part{ false }; // D19 (c): other parts stay whole on the body
    // E10 / D30 (nearest skin only): paint the pieces by facet provenance (an untouched facet's painting copied bit
    // for bit, a seam-crossed one resampled, the cut face unpainted) and copy uncut parts' painting verbatim,
    // instead of the spatial remap in Cut::finalize(). Mirrored or airbrushed parts keep the remap.
    bool                    exact_paint{ true };
    // R2 (E7): with nearest_skin, every one of these components in ONE cut (paint_split_assign_nearest_multi): the
    // results are one piece per entry ("_A1".."_AN" as parts; objects 0..N-1 otherwise), the body ("_B" / the last
    // object) and the rest pieces ("_looseN"). `component` is then unused. `claims` (optional, per entry) are reused.
    std::vector<int>                                    components;
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims;
    // Rust worker P1 (tests/design_paint_split_rust_worker.md): who computes the one pass (null = the built-in engine,
    // paint_split_assign_nearest_multi) and, while it runs, the caller's cancel and progress (the worker honours them).
    std::shared_ptr<PaintSplitEngine>                       engine;
    std::function<bool()>                                   engine_canceled;
    std::function<void(const std::string&, double)>         engine_progress;
};

// What the cut did, for the panel's Output Log.
struct PaintSplitReport
{
    PaintSplitError                error{ PaintSplitError::None };
    int                            returned_components{ 0 };
    int                            attached_components{ 0 };
    int                            loose_parts{ 0 };
    int                            other_parts_to_piece{ 0 };
    int                            other_parts_to_body{ 0 };
    int                            bad_loop{ -1 };     // see PaintSplitPieces::bad_loop
    PaintSplitRejoin               rejoin;
    std::vector<PaintSplitWarning> warnings;
    // Stage timers and what the paint carry did (design 8.1 step 0).
    PaintSplitTimes                times;
    PaintSplitClaimStats           claim;
    double                         piece_volume{ 0. }, body_volume{ 0. }, loose_volume{ 0. };
    bool                           exact_paint{ false };   // the mask part was painted by provenance
    size_t                         paint_copied{ 0 }, paint_resampled{ 0 }, paint_unpainted{ 0 }; // facets
    // R2 one pass (PaintSplitKeep::components): per entry, and the entry that failed.
    std::vector<PaintSplitTimes>   region_times;
    std::vector<double>            region_piece_volume;
    int                            bad_index{ -1 };
    int                            claims_reused{ 0 };
};

// D19 (a): the share of `mesh`'s volume inside the closed `cutter` (0..1; -1 when the boolean fails). A part
// the mask is not on is not cut; it goes whole to the side holding most of its volume.
double paint_split_inside_fraction(const indexed_triangle_set& mesh, const indexed_triangle_set& cutter);
// ... inside all of `cutters` at once (a band's piece is the part between its cuts).
double paint_split_inside_fraction(const indexed_triangle_set& mesh, const std::vector<indexed_triangle_set>& cutters);

// ---------------------------------------------------------------------------------------------------------
// Helpers for the gizmo's selection tools
// ---------------------------------------------------------------------------------------------------------

// Pick colour: every facet (and sub-facet) of `state` in `paint` becomes selected in the returned mask.
// Pick segment: with `seed_facet` >= 0 only the region of that state connected (across edges) to the seed.
// The mask is a one-state TriangleSplittingData against the same mesh. `hit` (mesh coordinates, on the seed
// facet) picks the sub-facet the user clicked; without it the first sub-facet of `state` on the seed is used.
TriangleSelector::TriangleSplittingData paint_split_mask_from_paint(const TriangleMesh& mesh,
                                                                    const TriangleSelector::TriangleSplittingData& paint,
                                                                    EnforcerBlockerType state, int seed_facet = -1,
                                                                    const Vec3f* hit = nullptr);
// The painted state under `hit` (mesh coordinates) on `facet`: NONE where the facet is unpainted there.
EnforcerBlockerType paint_split_state_at(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& paint,
                                         int facet, const Vec3f& hit);
// Two one-state masks on the same mesh combined (Ctrl+click in the pick modes): Union adds `b` to `a`,
// Subtract takes `b` out of `a`. The result is resampled from both, so a brushed mask and a picked patch mix.
enum class PaintSplitMaskOp { Union, Subtract };
TriangleSelector::TriangleSplittingData paint_split_mask_combine(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& a,
                                                                 const TriangleSelector::TriangleSplittingData& b, PaintSplitMaskOp op);

// One click of Pick colour / Pick segment (owner 2026-11-25): the connected patch of the painted state under
// `hit` on `facet`. Without `add` it replaces `mask`; with `add` (Ctrl) it is added to `mask`, or taken out of
// it when the click lands on surface `mask` already selects. `picked` gets the state under the click.
TriangleSelector::TriangleSplittingData paint_split_pick(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& paint,
                                                         const TriangleSelector::TriangleSplittingData& mask, int facet,
                                                         const Vec3f& hit, bool add, EnforcerBlockerType* picked = nullptr);

// R4 "Select every colour": the painting `paint` less the state `base_state` (the part's own filament, which a patch
// painted with it shares with the body; NONE keeps every painted state). With `one_state` every remaining state
// becomes ENFORCER (the gizmo's mask); without it the states are kept, for paint_split_region() with by_colour.
TriangleSelector::TriangleSplittingData paint_split_every_colour_mask(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& paint,
                                                                      EnforcerBlockerType base_state, bool one_state);

// The selected area of a one-state mask on `mesh` (mesh units squared).
double paint_split_mask_area(const TriangleMesh& mesh, const TriangleSelector::TriangleSplittingData& mask);

} // namespace Slic3r
