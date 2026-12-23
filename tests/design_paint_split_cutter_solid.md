# Design: a cutter-solid path for Paint Split's Shell style

Date: 2026-12-06. Design only: no code was changed, nothing was built, nothing was run, no GUI was launched.
Paths are relative to `C:/Dev/SnapmakerOrca`. Code was read in the worktree `C:/Dev/wt_psr7`
(branch `feat/paint-split-r7`, HEAD bdb5a61b41, draft PR #1301); line numbers are that commit's.
It continues `tests/design_paint_split.md` (sections 8 and 9) and uses its vocabulary.

How to read the labels:
- **measured** = a figure recorded in the #1301 PR body, in `design_paint_split.md` section 9, or in the
  paint-split memory notes. Nothing was measured for this document.
- **inferred** = reasoned from the code or from geometry. Every new number here is inferred until P0 runs.
- **fetched** = read from a public page today. **unverified** = general knowledge or a search snippet only.

Split3r, split3mf, Blender and Meshmixer are behaviour references only. No code of theirs was seen or used.

---

## 0. Summary

- **Recommendation: a "membrane cutter".** For every paint loop that goes round the part (a leg, an arm, a
  fused contact), build ONE designed surface that spans the whole loop: a **height field over the loop's
  plane**, `h = base + sign x tan(Taper) x min(distance in from the loop, Key depth)`. That is the band and
  the flat top as one surface, so there is no wall-to-cap join that can fail to close. Thicken it by 0.8 mm
  towards the body into a closed prism (the blade), subtract the blades from the part in Manifold, keep the
  components that carry the painted skin, and take the rest as `part - pieces`.
- **Why it fixes what R7h cannot.** R7h's wall is a sweep of rulings along per-sample skin normals, its cap
  is triangulated separately on the rulings' feet, and which material joins is decided behind a second
  "short barrier" (`PaintSplitField.cpp:1799-1811, 2099-2160, 2416-2475`). On a thick irregular limb the
  feet zigzag, the walls leak, and the claim is redone as a cone (`:2548-2562`). A height field cannot fold
  or leave a gap: it is a graph, the same argument `ps_cap_roof` (`:1608-1618`) and the curved cut sheet
  already rely on.
- **The owner's direction, adjusted in one place.** "One closed cutter per region, then intersect" needs a
  lid outside the painted skin, and that lid is an outward offset of an organic patch: the self-intersection
  problem the old colour split's shell fought (`ColorSplitShell.cpp:24-28`). The membrane cutter gets the
  same result without a lid: the part's own skin is the lid. The cutter is still closed, watertight solids
  and the cut is still plain booleans.
- **Badges and bands on one side keep today's path at first** (R7e ruled ribbon plus the Depth floor). The
  owner called that "a big win" on 12-04/05; the open complaints are all on capped loops. A closed slab
  cutter for badges is PR 5, after the corpus shows whether it is needed.
- **Settings keep their 12-06 meanings.** Depth = skin thickness and wall depth on a patch edge. Key depth =
  width of the leaning band on a loop that goes round, flat top inside it. Taper = the current curve
  (`paint_split_taper_angle`, 20 % = 21.6 degrees). In / Out = the band rises into the piece or dips into
  the body. Key depth could default to 6 mm again once the band closes on real limbs (D3).
- **Targets (inferred):** Grinch legs Apply 12 s to 4 s or less; lean within 2 degrees of the design angle
  at 1 and 3 mm (today 17 against 21.6 at 20 % In); crumbs under 1 % of the cut face on capped loops (today
  8-13 % at steep leans); wall deviation in the draw cut's class (p95 under 0.05 mm, today 0.2-0.5 mm).
- **Go / no-go is P0**, a hidden harness with no engine change: how many of the Grinch's loops project
  simply onto a plane, and whether each blade parts the limb. About 1.5 agent-days.

---

## 1. What fails today (R7h), and where

Shell today (`ps_shell_cutter`, `PaintSplitField.cpp:1750-2570`):

1. **Walls.** Each paint loop is resampled (`ps_wall_line`, `:1549`). Each sample gets a ruling along the
   locally gathered inward normal, leaned by Taper, smoothed along the loop. Neighbouring rulings are joined
   by convex hulls (the blades, `:2107-2114`).
2. **Caps.** A loop whose rulings converge (`:2122-2135`) is "capped": a fan to an apex when the feet are
   star-shaped, else the feet's polygon triangulated and lifted, with a roof for the lean (`ps_cap_roof`).
   With Key depth, the rulings run to Key depth (at most 40 % across the part, `:1901-1917`) and the apex
   sits on the feet's plane (`:2156-2157`).
3. **Floor.** The nearest-skin field limited to Depth (`:2069-2093`), a voxel mesh.
4. **Cores.** `part - blades - caps`, decomposed. A core joins the piece when 55 % of its surface is on the
   floor (`shell_enclose`, `:2443-2460`). Since R7g that is decided behind a second, 0.2 mm "short barrier"
   set of walls (`:1799-1811`); since R7h the real walls' own pieces are preferred when they close.
5. **Fallback.** If a Key depth loop's core needed the short barrier's fill, the whole claim is recomputed
   with Key depth 0 (`:2548-2562`).

Measured on the Grinch legs, Depth 2 (PR #1301 body, memory 12-06):

| Symptom | Figure | Cause |
|---|---|---|
| Key depth does nothing | fallback at every Taper, including 0 % | the Key depth walls and flat top do not close round the core |
| Apply doubles | 12 s to 24 s | the claim is computed twice |
| In falls short | 17 degrees against 21.6 at 20 % (Out 21) | the cone's cap is clamped (`hmax`, `:2153`) and R7g's short-barrier wedge |
| Crumbs | 8 % (35 %, Key 6, 45 degree crease), 13 % (40 %), 6 % (100 % Out on a plate) | a leaning ruled wall grazes the neighbour's skin; wall, cap and floor are three surfaces that meet in slivers |
| Faceted caps | 1.9 mm sampling on tilted caps | the roof grid |

The pattern over R7e-R7h: each round repaired one join (blade to blade, wall to cap, cap to core, real walls
to short barrier). The joins exist because the cut surface is assembled from parts that are each built from
local skin normals. The proposal removes the joins for capped loops.

---

## 2. Survey

### 2.1 What EdgeSlicer already has

| Asset | Where | What it gives | Limits seen |
|---|---|---|---|
| **Draw cut** (band + flat core) | `DrawCut.hpp:20-83`, `draw_cut_cutter_solid` `:694`, `draw_cut_core_plane` `:472`, fold checks `:819-886` | The model for this design: a loop on the skin, a band that leaves it at an angle, a flat core on the loop's best-fit plane, skirt outside the skin. Walls measured at 1.7-2.7 degrees dihedral and 0.005-0.043 mm p95 where the loop is clean (section 9.0). | Failed on 4 of 9 Grinch loops and 1 bunny loop ("the line crosses itself" after resampling). Not local: its cutter is a half-space or a long plug, so the band or core "runs through other material" (section 9.3; draw-cut follow-ups 1 and 3 on the bunny). The core is forced flat, so on a wavy loop the band's angle varies along it. |
| **`cut_with_solid`** | `CurvedCut.hpp:379-409` | Manifold first, mcut fallback, winding flip, complement recovery, two-solid kerf. | Two-sided: it has no keep-connected rule. Paint Split has its own one-pass cut for that. |
| **Paint Split one-pass cut** | `PaintSplit.cpp:1002-1150` (Manifold import once, `Decompose`, carried-skin test, re-union of returned parts, kerf), claims cache, exact paint carry | Everything downstream of a claim. A claim is "a closed mesh; piece = part AND claim" (`PaintSplit.hpp:314-325`). | None for this design: the new path returns a `PaintSplitClaim` like Shell does. |
| **Cut connectors** (Plug, Dowel, Snap) | `cut_connector_unit_mesh` `CutUtils.hpp:173-178`, `bake_cut_connectors` `:180-188`, `apply_tolerance` `CutUtils.cpp:459-490` | A tapered keyed solid (a frustum, `its_make_frustum`) placed on the cut face, booleaned as a negative volume into one half and added to the other, with a radius and height tolerance. | It needs a cut face to stand on, ideally flat. The membrane's flat top is one (PR 6). It is a local key, not the cut itself. |
| **Manifold 3.5.2**, TBB backend | `deps/Manifold/Manifold.cmake`; `MeshBoolean.hpp:112-145` | `Split` (intersection and difference in one go), `BatchBoolean`, `Decompose`, `Hull`, `LevelSet`, `MinkowskiSum`, `SmoothOut`/`RefineToLength`, face provenance (`runOriginalID`). | See 2.4. |
| **mcut, CGAL** | `MeshBoolean.hpp:27-110` | mcut is the fallback in `cut_with_solid`. CGAL gives `does_self_intersect` (`:66`) and isotropic remeshing (`:82`). | Paint Split uses Manifold only today. |
| **Old colour split shell** | `ColorSplitShell.cpp` | An explicit inward offset of a painted patch along normals, with side walls. | The prior art for "offset the patch": pinch nudges of 1 micron so CGAL does not call the walls self-intersecting (`:24-28`), smooth-edge grouping at 30 degrees (`:55-59`), and "a painted feature ... is too small to split" refusals (`:30-45`). It is why an explicit offset of an organic patch is not the recommendation. |
| **Voxel offsets** | `OpenVDBUtils.hpp:29-44` (`mesh_to_grid`, `redistance_grid`), `SLA/Hollowing.hpp:73-81` | An offset by level set. | OpenVDB is optional (`libslic3r/CMakeLists.txt:14-21`, stub build), so it cannot be the only path. Section 8.2 E3 already rejected it for the field. |
| **Clipper offsets, Triangulation** | `ClipperUtils`, `Triangulation` (used by `ps_cap_roof`) | 2D insets with round joins, constrained triangulation with inner points. | None. These are the membrane's building blocks. |

### 2.2 Other tools (behaviour only)

| Tool | What it does | Source | What we take |
|---|---|---|---|
| **split3mf** | Five cap methods over a boundary loop: Soap film, CDT boundary, Winding fill, Projected normal, Centroid cap; an Interlocking mode (projected plane, depth, clearance); a paid Smooth boundary tool. | `design_paint_split.md` section 2 (fetched 2026-11-24) | Their seam is the loop and their wall is a designed surface over it. Soap film = our base surface (3.3). They build pieces from skin plus cap with no boolean, which fails when a cap crosses other material; we keep the boolean. |
| **Split3r** | Smart Selection and Extract on coloured 3MFs; cut faces closed; joints described as "hollow pyramids" plus alignment tenons, with several mortise/tenon types. | Section 2 (fetched article); joint wording from a search snippet today (unverified). No page found on its taper or freeform-cut settings. | A flat mating face with a keyed, tapered transition. That is the band and flat top. The owner's reference cuts (section 9) are the real specification. |
| **Blender Solidify + Boolean** | Solidify offsets a surface along normals and fills the rim; it has a simple and a "complex" mode and an even-thickness option; on tight concave areas the offset surfaces cross. The Boolean modifier has an exact solver and a self-intersection option. | **Unverified**: the manual pages returned 403 today; this is general knowledge. | It is the explicit-offset route (section 4, option E). Its known weakness on concave, high-curvature skins is the same one `ColorSplitShell.cpp` met. |
| **Meshmixer** | Select a face group, then Edit > Extract / Offset / Extrude; Separate Shells after a cut. The Offset help says soft transitions need "sufficient triangles", and forum advice is to remesh the group first because slivers at the perimeter "mess up an offset". | Search snippets of Autodesk help and forum pages (unverified beyond the snippets) | Same route as Blender, with a remesh before the offset. That confirms an explicit offset needs a clean, even mesh first, which a 455k-facet painted figure is not. |

### 2.3 Earlier attempts in this project, and why the membrane differs

| Tried | Result | Why the membrane cutter avoids it |
|---|---|---|
| Follow paint (draw-cut loft per loop), section 9.5 d | Parted 1 of 6 Grinch regions; 4 of 9 loops self-crossed | The draw cut resamples and smooths the 3D loop, then builds rings along per-point directions; rings can cross. The membrane takes the loop's 2D projection as a polygon and uses Clipper insets, which cannot cross. A loop whose projection is not simple is detected up front (3.2) and takes the fallback. **Open: the count on the Grinch is P0's first number.** |
| Draw cut not local (bunny follow-ups 1 and 3) | Ears sliced, the cutter ran "into infinity" | The blade ends 1 mm outside the loop and is 0.8 mm thick. Whatever it nicks outside the limb is returned, because the rest is `part - pieces`. |
| R7 Projected (prism along one direction), removed in R7d | Refused 7 of 9 Grinch patches (the region faces every way) | Projected needed the whole **region** to face one way. The membrane needs only each **loop** to project simply onto its own plane. The waist and ankle loops are near-planar rings (renders `psr7f_renders/waist_*`, `ankle_*`), though the legs region faces every way. |
| R7c/R7d taper inside the field (`taper_c ds - du`) | Ragged at 0-15 %, a 6 % minimum lean was forced | It is a bisector-type field. The membrane's lean is explicit geometry. |
| R7f psr7d: Depth offset decides the piece | The legs became a hollow Depth-thick skin | Solid or skin is decided per region by an area rule before anything is built (3.1), not by which voxel core joins. |
| Voxel 0.3 mm (section 9.2) | Rougher on all 14 patches | The membrane is not sampled from the skins at all (section 4, option C). |

### 2.4 Manifold facts that matter (fetched today from manifoldcad.org's class page)

- A mesh is accepted when it is "an oriented 2-manifold". The page says nothing about checking
  self-intersection, and says of `Warp` and `Extrude` that overlaps are "not checked here". So **a closed but
  self-intersecting cutter would be accepted and give an undefined result.** The design therefore makes
  every blade valid by construction, and the tests check it with CGAL (section 8), not only closedness.
- Boolean: "epsilon-invalid input may fail triangulation". The part itself may be such an input (sculpts
  with interpenetrating shells). Today's engine already cuts the Grinch with Manifold in every round
  (R1-R7h), so this risk is not new; the corpus widens the evidence.
- `Split`: "The first result is the intersection, second is the difference", cheaper than two booleans.
- `MinkowskiSum`: for non-convex inputs "performance scales with the product of face counts". That rules it
  out for offsetting a painted patch of 10,000+ facets.
- `LevelSet`: marching tetrahedra on a body-centred cubic grid; the function need not be a true distance.

---

## 3. The recommended cutter, step by step

Inputs are today's: the prepared part (`PaintSplitPart`), the region with its components and loops
(`PaintSplitRegion`, `PaintSplitLoop` with `inward` and `across`, `PaintSplit.hpp:87-98`), and
`PaintSplitSkinParams` (Depth, Key depth, Taper, In/Out, `shell_enclose`).

### 3.1 Classify the loops and the region (no geometry built yet)

1. **Capped or open, per loop.** Keep R7's test: a loop is *capped* when its square (unleaned) inward
   rulings converge (`:2122-2135`, the smallest eigenvalue of the summed projectors at least 0.25 n). A
   limb, a fused contact outline and a deep cap pass; a badge edge and a band on one side do not.
2. **Solid or skin, per region.** `share = A_selected / (A_selected + sum of the capped loops' membrane areas)`.
   The membrane area is the loop's projected polygon area, known from 3.2 step 2. The region is **solid**
   when it has at least one capped loop, `share >= shell_enclose` (0.55, unchanged), and its open loops are
   only islands (see the next item). A rod painted all round is
   solid; a narrow band round a thick torso (two big caps, little paint) stays a skin; a shallow cap on a
   ball stays a skin. Those are the outcomes R7c's tests pin today (`test_paint_split_r7.cpp:438`).
3. **Open loops inside a solid region (islands).** The legs have 5 loops, and one may be an unpainted
   island or a speck in the paint, not a ring round the limb. Such a loop does not make the region a skin:
   - an island smaller than the gizmo's existing fill-holes limit is treated as painted (no cut);
   - a larger island is a badge of the *rest* sitting on the piece. It gets a Depth-deep pocket built by
     today's ribbon-and-floor code for that island alone, and the pocket is subtracted from the piece.

   An open loop that is not an island (the paint simply stops on one side of the part) makes the region a
   skin. **P0 reports capped / island / open per region, and "Grinch patch 7 takes the membrane path" is a
   go criterion.**
4. **Paths.**
   - Solid region: the membrane cutter below. No floor (except island pockets), no cores, no short barrier.
   - Skin region: today's Shell path unchanged (PR 5 revisits).

   After the cut, the solid decision is checked: the piece must carry at least 99 % of the selected area and
   under 1 % unselected skin by area. If not, the region is recomputed on today's path and the Output Log
   says so.

### 3.2 One membrane per capped loop

1. **Plane.** Take the loop's best-fit plane (centroid c, normal n by PCA; `draw_cut_core_plane` does this
   for a stroke). Orient n into the piece with the loop's `inward`/`across` data. Axes u, w span the plane.
2. **Seam curve.** The paint line is a staircase along painted sub-triangle edges. On a limb the skin runs
   along n, so the stairs' risers run along n too: projected onto the plane they collapse to a point that
   carries two heights. **A height field cannot pass through such a line exactly.** So the membrane's rim is
   a *seam curve*: the loop resampled at 0.5 mm along its length and low-pass filtered (Taubin, window about
   1 mm), then held inside the staircase's own band, so it never leaves the paint line by more than the
   local stair height (0.1-0.5 mm on the Grinch, inferred from section 9.2's 0.1 mm seam segments; P0
   measures it). Its 2D projection is polygon G, its heights along n are `z_L`. See 3.7 for what this means
   for the colours, and D9 for the exact-line alternative.
3. **Simple-projection check.** G (from the seam curve, not from the raw stairs) must be a simple polygon,
   and the seam curve's tangent must make more than about 15 degrees with n everywhere (so no stretch of it
   is edge-on). If it fails, try the two other principal planes and the plane square to the mean of the
   loop's square rulings. If none passes, go to 3.6.
4. **Distance polygon.** rho in step 6 is measured to G itself. G is already smooth, so the band has no
   ridge fanning in from each paint stair.
5. **Base surface b.** Triangulate G together with inner points on a 0.5 mm grid, finer (0.25 mm) within
   1 mm of the rim (the `ps_cap_roof` recipe: constrained triangulation, rim edges as constraints). Solve
   the Laplace equation on that triangulation with `b = z_L` on the rim (a cotangent or uniform Laplacian;
   Eigen's sparse Cholesky; a few thousand unknowns, milliseconds). b is the **soap film** over the seam
   curve; whatever ripple the curve still has dies out within about one wavelength of the rim. For a planar
   loop b is the plane.
6. **Key profile.** `rho(q)` = 2D distance from q to G, positive inside.
   `h(q) = b(q) + s x tan(theta) x min(rho(q), K)` with theta = `paint_split_taper_angle(taper)`, K = Key
   depth, s = +1 for In (the band rises into the piece) and -1 for Out. The crease at `rho = K` (band to
   flat top) and the ridge on the medial axis are rounded with a 0.3 mm smooth minimum (D6).
   - Taper 0: `h = b`, a flat (soap-film) cut on the seam, no key.
   - **Key depth 0 means "Full"** (K unlimited): the band runs to the loop's medial ridge. That is today's
     Key depth 0 cone, built cleanly, so the owner's current setting keeps leaning In and Out (D2).
   - A limb thinner than 2 K: rho never reaches K, so the top shrinks to a ridge or a point: the same cone,
     with no 40 % rule and no special case.
7. **Skirt.** Extend the triangulation E = 1.0 mm outside G (a Clipper outset with round joins).
   - In: `h = b_rim(nearest rim point) + tan(theta) x rho` (rho is negative outside), so the slope continues
     across the seam towards the body, as the draw cut's skirt does (`DrawCut.hpp:55-59`), clamped to 45
     degrees.
   - Out: the continued slope would rise on the piece's side and nick a piece that flares past the loop (a
     thigh below a waist). Only the body is restored, so the piece would keep the notch. For Out the skirt
     is flat: `h = b_rim`. P0 checks both on the waist.
8. **Blade.** Top = the triangulation lifted to h. Bottom = the same triangulation at `h - t`, t = 0.8 mm,
   on the body's side. Side = vertical quads round the outset polygon. This prism between two parallel
   graphs is closed, outward-wound and **cannot self-intersect**, for any h. It has about
   `area / 0.25 mm2 x 2` triangles (the Grinch waist, about 40 x 60 mm: about 20,000).

### 3.3 Why the blade parts the limb

- The membrane contains the seam curve (rim vertices and rim edges are in the mesh). It crosses the limb's
  whole section, because the section lies inside G, and it leaves the skin along the seam into the skirt.
- The piece's face of the blade is the designed surface h. The blade's thickness lies on the body's side, so
  the piece is cut exactly on h and loses nothing.
- The body is `part - pieces`, so it gets the blade's 0.8 mm back and its face is the same surface h. The cut
  has zero kerf unless the Kerf setting asks for one (the existing `kerf_solid` path, `PaintSplit.cpp:1133-1150`).
- Anything the blade nicks that is not the limb (a hand resting beside the hip inside the 1 mm skirt, the
  sack beyond a crease) is body material on both sides of the nick and comes back whole.

### 3.4 The cut

1. `X = M - (blade_1 + ... + blade_k)`: one `BatchBoolean` for the blades, one subtraction from the part's
   cached Manifold (`PaintSplitPart::Cache`).
2. `X.Decompose()`. For each component, selected and unselected skin area. Faces that keep a whole source
   facet are classed by provenance (`runOriginalID` and face id). Faces the blade cut, and source facets the
   paint line crosses, are classed by centroid against the two skins, as today (`:2449-2456`). How much of
   the AABB work provenance saves is **inferred**.
3. Piece = the union of components whose skin is at least 98 % selected, not counting skin within the
   stair band of the seam (the keep-connected rule). The
   claim returned is that piece (as Shell's claim is today a mesh made by booleans on the part).
4. The existing one-pass cut then does `piece = M AND claim`, `rest = M - pieces`, returned parts, kerf,
   paint carry and volume bookkeeping (`PaintSplit.cpp:1002-1150`) with no change.

"One closed cutter per region, piece = model AND cutter, rest = model - cutter" holds: the region's closed
cutter is the claim of step 3, obtained from closed blade solids. What is not built is an outer lid.

### 3.5 Self-intersection, thin limbs, junctions

**Self-intersection.**
- Blade: impossible by construction (3.2 step 8). Tests still assert it with `cgal::does_self_intersect`.
- Loop projection: checked (3.2 step 3). The draw cut found out late, as "the line crosses itself".
- Membrane leaving the part inside the loop: a strong In lean where the piece narrows fast beyond the loop
  (`tan(theta) x tan(cone half-angle) >= 1`, a pointed tail), or a deeply concave section. The cut then
  meets the skin inside the paint and a ring of painted skin stays on the body. Caught by the 99 % coverage
  check (3.1); the lean on that loop is halved until it passes (R7 Projected's draft rule) and the Output
  Log names it.

**Thin limbs.** Covered by `min(rho, K)`: the key is as deep as the limb allows. Below 2 nozzle widths of
section the existing thin-neck warning applies. A limb thinner than the blade (0.8 mm) is cut through by the
blade alone, which is still a correct separation.

**Steep leans at a crease (today's crumbs).** With Out, the band dips into the body under the neighbour's
skin. If that skin leaves the paint line at less than theta from the membrane's base, the band exits through
it: today that shreds into crumbs. The membrane version leaves one thin lip, not crumbs, but a feather edge
does not print. Proposed guard (D5): per rim sample, limit the lean so the band stays at least 12 degrees
inside the neighbour's skin (the skin's slope is read from `across`), smoothed along the loop over 3 mm. The
panel shows "lean limited at a crease" when it bites.

**Three-region junction and shared seams.**
- Claims are computed from the original part in a fixed order, each with the earlier ones excluded
  (`exclude_components`, `PaintSplit.hpp:233-235`; `paint_split_assign_nearest_multi`). Keep that: piece k
  is `claim_k - earlier pieces`, the rest is `M - all pieces`. The order is the gizmo's region order, so the
  result is deterministic.
- **Shared seam between two selected regions** (leg and foot both selected): both would lean In, leaving a
  wedge of body between them. Rule (D7): on rim samples that an earlier selected region shares, the sign s
  is mirrored, so the later piece takes the shape the earlier one left (one plugs, the other sockets). s
  varies along such a rim, so it is extended into the membrane by the same Laplace solve as b, and the top
  tilts smoothly instead of jumping.
- **Junction point** (three colours meet): the membranes cross near the point. Subtraction in order
  resolves overlaps. What can remain is a sliver of body touching no unselected skin. Rule: a body component
  with under 2 % unselected skin and under 5 mm3 is given to the piece it shares the most cut face with.
  Larger ones stay "loose" and are reported, as today.
- Volume is conserved by construction and checked: pieces + rest + loose = source within 1e-5 (the existing
  assertion in every R7 test).

### 3.6 Loops that project simply onto no plane (fallback)

Expected for loops that wind in 3D: a seam spiralling round a bent limb, a contact outline that wraps over
a shoulder, a tennis-ball seam.

1. **Parametric soap film (PR 3).** Map the loop to a circle by arc length, triangulate the disc, solve the
   same Laplace equation for all three coordinates with the loop as boundary. This spans any loop with a
   smooth disc. The key profile is applied along the disc's own smoothed normal with rho = distance from the
   rim measured in the disc. The blade is that surface thickened along its normal. This one **can** fold
   (where the curvature radius is under the offset), so it is validated with `cgal::does_self_intersect`;
   on failure, halve the lean, then give up.
2. **Give up = today's R7h path** for that region (cone, Key depth ignored), with the Output Log line that
   exists today. Nothing gets worse than psr7f.

P0 counts how many Grinch and corpus loops need step 1 or 2. If more than about a quarter of the capped
loops do, the parametric film becomes the main path and the graph only its fast case; that changes PR 1's
scope, not the design.

### 3.7 The seam and the colours

Because of 3.2 step 2 the cut meets the skin on the seam curve, not on every stair of the paint line. Along
the seam, teeth of skin up to one stair high end up on the other side of the cut.
- **Default (D9 a): the colours follow the cut.** In the exact paint carry, skin on the piece within the
  stair band takes the piece's colour, and skin on the rest within the band takes the neighbour's colour
  across the line. Nothing visible is mis-coloured. The colour boundary moves by at most a stair height and
  becomes smooth, which is what a draw cut looks like.
- **Alternative (D9 b): the exact paint line.** A ruled collar about 0.4 mm wide carries the cut from every
  stair of the paint line in to a ring where the height field starts. The collar is R7e's blade code
  (rulings, hulls) on a short length. It keeps the colours bit-exact and brings back a little of what this
  design removes: hull unions, and a collar as rough as the stairs. Built only if the owner wants it (PR 3).
- The coverage and leak checks (3.1, section 9) are measured outside the stair band, plus one new number:
  the largest distance from the seam to the paint line.

---

## 4. Alternatives compared

| # | Approach | Closed and valid | Lean / key exact | Smooth | Local | Cost | Verdict |
|---|---|---|---|---|---|---|---|
| **A** | **Membrane blade per loop (graph over the loop's plane), part's skin as the lid** | By construction | Yes: explicit profile | Soap film + designed profile; rough only at the paint line itself | Yes: 1 mm skirt, body restored | 0.05-0.2 s per loop + 2 booleans | **Recommended** |
| B | One bag per region: an outward offset of the painted skin as lid, membranes as bottom, `M AND bag` | **No guarantee**: the lid is an offset of an organic patch (creases, fur, armpits); it self-intersects, and Manifold does not check (2.4) | Same as A | Same as A | Lid collides with neighbours at fused creases | Lid: 100k+ triangles per region | **No.** A gives the same pieces without the lid. Kept only as P0's comparison if A's keep-connected step misbehaves. |
| C | Implicit cutter: one distance field, `{dist to paint <= Depth}` trimmed by an implicit wall, meshed near the cut (`Manifold::LevelSet` or our sparse marching tetrahedra) | Yes | No: R7c/R7d did the lean in the field and it was ragged | See below | Yes | 2-8 s per region | **For the Depth floor only** (as today), not for walls or keys |
| D | Parametric soap film per loop | Needs a check | Yes | Yes | Yes | 0.1-0.5 s per loop | **Fallback** (3.6) |
| E | Explicit offset shell (Solidify-style): offset the patch inward along normals, tapered rim, cap | No: folds where Depth exceeds the concave curvature radius; needs a remesh first (2.2) | Rim taper yes | As rough as the skin | Yes | Fast | **No**, same reason as `ColorSplitShell.cpp`. |
| F | Minkowski offset in Manifold | Yes | No | Yes | Yes | Product of face counts (2.4): infeasible | **No** |
| H | Flat (soap-film) cut on the seam, then a Plug-style frustum connector sized to the section, through the existing connector code | Yes | A key, but not the cut's own lean: the seam stays square, and the frustum must be fitted inside an irregular section by a rule | The flat face is smooth | Yes | Fast | **Not as the main answer.** A round or polygonal frustum fits an irregular section badly. The membrane's band is the same frustum grown from the section's own outline, with the flat top for free. Connectors on the flat top stay available (PR 6). |
| G | Keep patching R7h's ruled walls | Each join is a new case | 17 of 21.6 degrees today | Faceted caps | Yes | 12-24 s | **No more rounds**: eight so far |

**On the distance-field alternative (C) and the "voxel 0.3 was rougher" result.** Section 9.2 showed the
roughness was not resolution: (1) the seam is pinned to the staircase paint line, and (2) the wall was the
bisector of two faceted skins, which creases wherever the nearest facet changes. A finer voxel resolves
those creases better, so it measured rougher. An implicit cutter avoids that only if its function is not a
bisector:
- A **single** distance to the selected skin, taken at Depth, is an ordinary offset surface. It is as smooth
  as the skin itself and has no bisector creases. That is today's floor and it is fine there: 0.6 mm cells
  with exact roots is enough, and nobody mates against the floor.
- For a **wall or a key**, an implicit function must encode a designed surface (the membrane's h as
  `z - h(u, w)`). Meshing that through a grid only blurs the paint line and the band-to-top edge, which the
  explicit mesh keeps exact. It would need about 0.1 mm cells at the rim to match. No gain.
So: implicit for the floor, explicit for everything the two pieces mate on. OpenVDB stays unused (optional
dependency).

---

## 5. How the settings map

| Setting | Today (R7h) | Membrane cutter |
|---|---|---|
| **Depth** (0.2-10 mm, default 2) | Skin thickness under the paint; wall depth on a patch edge; also the ruling length on capped loops | Unchanged on skin regions. **On a solid region it has no effect** (the piece is solid, the cut is the membrane). The panel greys it for solid regions and says "solid piece" (D4). |
| **Key depth** K (0-20 mm, default 0 since bdb5a61b41) | Band depth along the leaned normal on capped loops, flat top; falls back to a cone when it does not close | Width of the leaning band measured in from the paint line, in the loop's plane; flat top inside. Equal to today's meaning on a limb (the skin's inward normal lies in the loop's plane). **0 = Full**: the band runs to the middle, today's cone (D2). |
| **Taper** (0-100 %) | `60 x (1 - (1 - t)^2)` degrees off the skin's inward normal | Same curve, measured off the membrane's base surface. Identical on a limb; differs where the skin meets the loop's plane obliquely (a deep cap), see D1. |
| **In / Out** | Leans the walls and cap into the piece or out of it | s = +1: the band rises into the piece, the body keeps a frustum plug, the piece gets the socket. s = -1: the piece carries the plug. Symmetric by construction. |
| Kerf | Existing | Unchanged (applies after the cut). |

Expected volumes on a round limb of radius r with K < r (the R7h cylinder test's own formula,
`test_paint_split_r7.cpp:1671-1676`): the wedge moved is `pi x tan(theta) x (r^2 K - r K^2 + K^3 / 3)`. In
loses it and Out gains it, equally. With Key depth 0 (Full) put K = r: the wedge is the cone's,
`pi x tan(theta) x r^3 / 3`. A flat cut is Taper 0.

---

## 6. Boolean back end and robustness

- **Back end: Manifold only**, as Paint Split uses today (`ColorSplitDetail::to_manifold64`, tolerance merge
  at 1e-5). No mcut fallback: mcut does not report whether it did the boolean (`MeshBoolean.hpp:138-139`)
  and Paint Split's keep-connected step needs Manifold's provenance.
- **The part.** Must be a closed 2-manifold after `paint_split_repair`; otherwise the existing NonManifold
  refusal. Self-intersecting sculpts are accepted by Manifold and are the main unknown; R1-R7h already run
  on the Grinch (455k facets), and the corpus adds five more models.
- **The cutter.** Prisms between parallel graphs: valid by construction, about 20,000 triangles for the
  largest loop, no slivers (0.25-0.5 mm triangles, constrained Delaunay). Rim vertices lie exactly on the
  part's skin edges. That is a degenerate position by design; R7e's blades have had the same property since
  12-04 and Manifold's symbolic perturbation handles it. P0 confirms on every loop.
- **Fewer operations than today.** Today: floor field, blade hull union, `part - blades - caps` twice (real
  and short barrier), two `Decompose` passes with AABB tests per core, then the one-pass cut. New: one blade
  union, one subtraction, one `Decompose`, then the one-pass cut.
- **Failure handling.** Any Manifold error, an empty piece, or a failed coverage check sends the region to
  today's path. A cancel flag is checked between loops and in Manifold's `ExecutionContext`, as now.

---

## 7. Performance

Baseline, **measured** (PR #1301, memory): Grinch legs (patch 7, 5 loops), Depth 2: Apply about 12 s with
Key depth 0, 24 s with Key depth 6 (the fallback recomputes). Claims 4-9 s at Depth 0.2; 7 to 15 s at Depth 2
after R7g. The stage split is logged per claim ("floor x s, walls y s", `:2563-2567`) but was not read for
this document: P0 records it.

Targets, **inferred** (Release, 16 threads, Grinch):

| Stage | Today | Target |
|---|---|---|
| Membranes, all loops of a solid region | (walls: seconds) | 0.5 s or less |
| Claim of a solid region (blades, subtraction, decompose, classify) | 4-15 s | 2 s or less |
| Apply, legs, Key depth 0 or 6 | 12 / 24 s | 4 s or less, the same for both |
| Show cut, first picture | coarse then fine, seconds | the membrane mesh itself, drawn inside the part, under 0.3 s (no boolean); exact after the claim |
| Skin regions (badges, cuffs) | unchanged | unchanged until PR 5 |

The saving is the Depth floor (not computed for a solid region) and the second barrier. The Rust worker is
not involved: it computes the nearest skin only.

---

## 8. Coexistence with R7h

- **Same style, same panel.** Shell stays the style name. The membrane cutter is Shell's engine for solid
  regions; skin regions use R7e-R7h code as it is. No new radio button (D8).
- **Rollout switch.** `PaintSplitSkinParams::shell_membrane` (default on from PR 2), hashed into the claim
  key only when on, so cached R7h claims stay valid. A Developer-mode checkbox "Ruled walls (R7h)" keeps the
  old path reachable for one release for comparison.
- **Removed once the corpus passes (PR 5):** the short barrier and its second wall pass (`:1799-1811`,
  `core_walls`), the real-walls join (`:2416-2475`), the Key depth fallback (`:2548-2562`), `ps_cap_roof`
  and the fan and projected caps for capped loops, the 40 % rule. Kept: `ps_wall_line`, the ruled ribbon and
  blades for open loops, the Depth floor, `shell_enclose`.
- **Saved state.** Gizmo undo archive v12 adds nothing if D2 keeps Key depth's meaning; 3MF stores no cut
  settings (PR #1301). Existing `[PaintSplitR7]` tests for badges, bands and Depth 0.2 must pass unchanged;
  the capped-loop tests (R7d funnel, R7e leg on a foot, R7f wavy limb, R7h cylinder) are kept with tighter
  limits (section 9).

---

## 9. Test plan

All numeric, in `tests/libslic3r/test_paint_split_r7.cpp` (or a new `test_paint_split_membrane.cpp`),
tagged `[PaintSplit][PaintSplitMembrane]`. Cases of 5 s or more get `[slow]`. Owner-model cases stay hidden
harnesses driven by environment variables, like `[PaintSplitSmoothness]` and `[PaintSplitR7eProbe]`, so
results compare with today's figures directly.

### 9.1 Unit fixtures (synthetic, fast)

| Check | Fixture | Pass limit | Today |
|---|---|---|---|
| Blade is closed, positive volume, no self-intersection (`cgal::does_self_intersect`) | every fixture, every Taper 0-100 % In and Out | always | not checked |
| Pieces and rest closed; volume conserved | all | 1e-5 relative | same |
| Lean at 1 mm and 3 mm in from the seam | cylinder r 8 (R7h test), Taper 10/20/35/60/100 % | within 2 degrees of the design angle, In and Out | 0.7-1.3 x at 3 mm; In 17 of 21.6 on the Grinch |
| Flat top | same | height `K x tan(theta)` within 0.1 mm; top planar within 0.05 mm | within 0.4 mm |
| Volume In / Out | same | `V0 -/+ wedge` within 10 %; In and Out symmetric within 3 % of the wedge | 0.7-1.3 x |
| Thin limb | cylinder r 2, K 6 | a cone, apex at `r x tan(theta)` within 0.1 mm; one piece | - |
| Non-round, wavy loop | R7f's wavy limb | solid at Depth 2; lean within 3 degrees of design measured off the base surface | solid, lean unchecked |
| Crease | R7d funnel (45 degrees), R7e leg on a foot (square), Taper to 100 % | crumbs under 1 % of the cut face; with the D5 guard, no lip thinner than 0.4 mm | 8-13 % |
| Crumb metric | all | cut-face area on components other than the main piece and rest, over total cut-face area (the R7d probe's measure) | - |
| Skin coverage and leak | all | outside the stair band: piece carries at least 99.5 % of the selected area; unselected skin on the piece under 0.05 mm2 | 99.7 % / 0.01-0.04 mm2 |
| Seam against the paint line | staircase-painted fixtures, Grinch | largest distance at most the local stair height + 0.05 mm; seam turning (main design 9.1) under a third of the paint line's | pinned to the stairs |
| Island in a solid region | rod with an unpainted island | the piece is solid with a Depth pocket; a small island is filled | - |
| Out skirt | cylinder that flares past the loop | no notch in the piece: piece volume within 0.1 % of the analytic value | - |
| Solid or skin | rod, band on a thick part, shallow cap, hemisphere | as R7c's tests | same |
| Shared seam | two-colour rod (two selected regions) | no body sliver; the two pieces mate: gap and overlap volume under 0.01 mm3 | - |
| Three-colour junction | a Y of three rods, three colours meeting at one point | pieces disjoint; loose under 1 mm3; conservation | - |
| Non-simple projection | a tennis-ball seam on a sphere | takes the fallback and still parts; or refuses cleanly | - |
| Wall smoothness (section 9.1 metrics of the main design) | cylinder, wavy limb | dihedral mean under 3 degrees away from designed creases, 0 % of edge length over 30 degrees, deviation p95 under 0.05 mm | 12-19 degrees, 0.2-0.5 mm on the Grinch (nearest skin) |
| Claim key | - | membrane on/off and its parameters change the key; R7h keys unchanged | - |
| Time | cylinder 100k facets | claim under 0.5 s | - |

### 9.2 Owner models (hidden harness; P0 writes the first table)

Per capped loop of the Grinch and of each corpus model: capped / island / open, stair height, projection
simple (which plane), blade parts the limb (yes/no), fallback used, lean at 1 and 3 mm In/Out at 10/20/35 %, crumb %, coverage, piece volume In/0/Out,
wall dihedral and deviation p95, seconds per stage. Baselines to beat on the Grinch legs at 20 %, Depth 2:
In 71,526 / straight 80,901 / Out 92,915 mm3, lean 17 / 21, Apply 12 s (24 with Key depth 6).

### 9.3 Against reference cuts

For each corpus model with a reference cut (section 10): load the reference pieces; compare (a) piece volume,
(b) the cut face's dihedral and deviation with the same harness, (c) the seam's distance from our paint line.
The reference is a target for smoothness and keying, not for identical geometry.

### 9.4 Owner glance list (test copy, after PR 2)

1. Grinch legs, Shell, Key depth 6, Taper 20 %, In then Out: a visible socket or plug at the waist and both
   ankles, flat in the middle, no crumbs in Show cut.
2. Same at 35 % and 60 %.
3. Key depth 0 (Full): a clean cone or ridge leaning In and Out. Taper 0: a clean flat cut at each seam.
4. Cuffs and a badge at Depth 0.2 and 2: as psr7f (unchanged path).
5. Apply time by feel: a few seconds.

No G-code impact: nothing in slicing changes, so no G-code gate.

---

## 10. Test corpus the owner should supply

Six painted 3MFs (EdgeSlicer projects with the Paint Split mask or colour painting saved), put in
`C:/Dev/EdgeSlicerTest/test_files/paintsplit_corpus/`. Organic models preferred; 100k-500k facets.

| # | Case | What to paint | What it stresses |
|---|---|---|---|
| 1 | **Thin limb** | a finger, tail or antenna 2-5 mm thick, painted all round | `min(rho, K)`: the key shrinks to a cone; thin-neck warning |
| 2 | **Thick torso** | the lower half of a body, one big wavy seam round the waist (40 mm+ across) | the Grinch-legs failure: closing a big irregular loop, flat top, lean accuracy |
| 3 | **Three-colour junction** | three regions meeting at one point (arm, torso and strap; or three petals) | order rule, shared seams, slivers |
| 4 | **Concave armpit** | an arm fused along the torso, painted to the crease | non-planar contact outline, crease guard, the parametric fallback |
| 5 | **Near-flat panel** | a badge, face plate or shield on a gently curved surface | the skin path (unchanged) and the solid-or-skin rule near its threshold |
| 6 | **Long seam cut** | the front half of a figure or shell, the paint line running the whole silhouette | a very long loop, the largest membrane, time |

For each: the settings the owner would use (Depth, Key depth, Taper, In/Out) in the file name or a text note.

**Reference cuts**, for as many of the six as practical (2, 3 and 4 matter most):
- the same split made in **Split3r** (exported pieces as 3MF or STL, in the model's own coordinates), or
- an EdgeSlicer **draw cut** round the same seam (saved project after Apply),
- plus one screenshot of the mating faces.

`paintsplit_grinch.3mf` (plates 2 and 3) stays the seventh model and the regression baseline.

---

## 11. Phased PR plan

Estimates in agent-days. One build near the end of each, through edgebuild; `libslic3r_tests` only until a
test copy is needed.

| Step | Content | Days | Ships |
|---|---|---|---|
| **P0 spike** | A hidden harness on `feat/paint-split-r7` (no engine change): build the membrane and blade for every capped loop of the Grinch; report 9.2's table and dump OBJs and renders. Read the per-stage timers of today's path. **Go** if at least three quarters of the capped loops project simply, every such blade parts its limb, and Grinch patch 7 (the legs) takes the membrane path. **Ran 2026-12-06 on `feat/paint-split-membrane-p0`: NO-GO, all three criteria fail (section 14).** | 1.5 | A measured table in this document; nothing user-visible |
| **PR 1** | Membrane engine: classification (3.1), graph membrane and blade (3.2), the cut (3.4), coverage check and fallback to R7h; behind `shell_membrane`, default off. Unit fixtures of 9.1 except junctions. | 3 | Engine and tests |
| **PR 2** | Default on for solid regions; Show cut draws the membrane at once; Depth greyed on solid regions; lean halving when coverage fails; crease guard (D5); Developer checkbox for R7h. Test copy and the glance list. | 2.5 | The owner-visible change |
| **PR 3** | Parametric soap-film fallback (3.6) with the self-intersection check, only as large as P0 says it must be. The exact-line collar (3.7) if D9 says b (+1.5 days). | 2-3.5 | Loops that do not project simply |
| **PR 4** | Junctions: shared-seam mirroring, sliver rule, the three-colour and two-colour fixtures; corpus harness against the reference cuts. | 2.5 | Multi-region pieces that mate |
| **PR 5** | Clean-up: delete the short barrier, real-walls join, Key depth fallback and capped-loop caps; decide the badge path from the corpus (keep the ruled ribbon and floor, or build the closed slab: floor by one distance field, ribbon as its wall, one solid). | 2-4 | Less code; badge crumbs if the corpus shows any |
| **PR 6 (optional)** | Connectors (Plug, Dowel) on the flat top through `bake_cut_connectors`; clearance between plug and socket. | 2.5 | Split3r-style extras |

Total 14-19.5 agent-days, of which P0 + PR 1 + PR 2 (7 days) deliver the owner's ask on limbs.

---

## 12. Risks

| Risk | Likelihood | Handling |
|---|---|---|
| Many loops do not project simply (fused contact outlines) | Medium | P0 counts them before any engine work; the parametric film becomes the main path if so |
| A soap film over a strongly bent loop cuts where the owner does not expect (through air, or shallow under the skin) | Medium | Show cut draws the membrane instantly; coverage check; corpus cases 4 and 6 |
| The solid-or-skin rule flips for a region near 55 % | Low-medium | Same threshold and outcomes as today; the Output Log states the choice; D4 offers an override |
| Manifold on a self-intersecting sculpt | Low (already in use) | Fallback to today's path per region; corpus |
| The owner misses the cone at Key depth 0 | Medium | D2 |
| Lean limited at creases reads as "In/Out ignored" again | Medium | Panel note and log line when the guard bites; D5 can turn it off |
| The seam leaves the paint line by up to a stair height | Certain, by design (3.2 step 2) | Colours follow the cut (3.7); D9 b restores the exact line at a cost |
| A region with a stray open loop falls to today's path | Medium | Island rule (3.1); P0 counts loop kinds per region |
| Two engines in Shell for a while | Certain | PR 5 deletes the capped-loop half of R7h |

---

## 13. Decisions for the owner

| # | Decision | Options | Recommendation |
|---|---|---|---|
| **D1** | What Taper is measured from | (a) the membrane's base surface (the loop's own soap film); (b) the skin's inward normal at each point, as today | **(a).** Identical on limbs. It is what makes the band a true frustum and keeps the cutter fold-free. (b) only differs on deep caps, where today's result is the cone. |
| **D2** | Key depth 0 | (a) "Full": the band runs to the middle, which is today's cone done cleanly; any value above 0 gives the flat top; (b) a flat cut: In/Out do nothing until Key depth is raised | **(a)**, as the body of this document assumes. The slider shows 0 as "Full". The owner's 12-06 settings keep working; a flat cut is Taper 0. |
| **D3** | Key depth default | 0 (Full, as bdb5a61b41) / 6 mm | **6 mm again once PR 2's hand test passes**; until then 0. The frustum with a flat top is what the owner chose on 12-06. |
| **D4** | Depth on a solid region | (a) greyed, no effect; (b) hidden; (c) an override "Take as skin" checkbox beside it | **(a) plus (c)**: the override answers a region the 55 % rule gets wrong without exposing the number. |
| **D5** | Steep lean at a crease | (a) limit the lean locally so no lip is thinner than about 0.4 mm, with a note; (b) honour the lean and accept feather edges | **(a)**, default on, switch in Advanced. |
| **D6** | The band-to-top edge | sharp / rounded 0.3 mm | **Rounded 0.3 mm**: prints better and mates the same. |
| **D7** | Seam shared by two selected regions | (a) the later piece mirrors the earlier one's lean (plug and socket); (b) both lean In, the sliver goes to the body; (c) straight on shared seams | **(a).** |
| **D8** | Panel | (a) no new style: Shell uses the membrane where it applies; (b) a new style "Keyed" | **(a).** One fewer choice; the Developer checkbox covers comparison. |
| **D9** | The seam on the skin | (a) a smooth seam inside the paint stairs' band, colours follow the cut (they move by at most a stair height, 0.1-0.5 mm); (b) the exact paint line through a 0.4 mm ruled collar, colours bit-exact | **(a).** It is the draw-cut look the owner asked for and it keeps the cutter a pure height field. This brings the main design's D33 forward: on this path the smooth seam is the default, not an option. |
| **D10** | Badges and one-sided bands | (a) leave on today's path until the corpus shows a problem; (b) build the closed slab cutter now | **(a).** The owner rated that path a big win; PR 5 decides with data. |
| **D11** | Loops that fit no plane | (a) parametric film, then today's path; (b) refuse with a message | **(a).** |
| **D12** | Clearance between plug and socket | none (exact mate, as every cut today) / a clearance setting (0-0.3 mm) | **None now**; add with connectors in PR 6. Kerf already exists. |
| **D13** | Corpus | the six models of section 10 with reference cuts for 2, 3 and 4 | **Needed before PR 4**; P0 and PR 1-2 run on the Grinch and synthetic fixtures. |
| **D14** | Start | P0 now on `feat/paint-split-r7` (harness only), or after #1301 merges | **P0 now.** It changes no engine code and its table decides PR 1's scope. Whether #1301 merges as R7h first is the lead's call; the membrane work can stack on it either way. |

---

## 14. P0 spike results (2026-12-06): NO-GO

Branch `feat/paint-split-membrane-p0` (off `feat/paint-split-r7` bdb5a61b41). Harness commits 68b45bfd7b (harness) and
5ae4ffb617 (MSVC fix), file `tests/libslic3r/test_paint_split_membrane.cpp`, hidden tags `[PaintSplitMembraneP0]` (Grinch)
and `[PaintSplitMembraneCyl]` (cylinder). No engine change. Build job 2955 (Release, local), `[PaintSplit]` 49 cases pass.
Logs, dumps, scripts and renders are in `C:/Dev/EdgeSlicerTest/psmembrane_p0_renders/` (`grinch.log`, `cyl.log`, `edge0/`,
`skirt3/`, `skirt6/`).

**How the harness cuts.** It builds the section 3.2 membrane for every capped loop:
- best-fit plane, falling back to the rulings' plane and the other two principal planes;
- seam resampled at 0.5 mm, 6 Taubin passes, held within 0.5 mm of the paint line;
- simple-projection check: no crossings, and the tangent more than 15 degrees off n;
- constrained Delaunay triangulation inside G (0.25 / 0.5 mm) and in a skirt ring;
- soap film by a cotangent Laplacian (Eigen LDLT);
- `h = b + s tan(theta) smin(rho, K)` (0.3 mm), with the In skirt continuing the slope and the Out skirt flat;
- a 0.8 mm prism on the body's side.

The blades of a component go to the existing one-pass cut as a **complement claim** (`piece = part - blades`, decomposed,
components carrying the selection kept, `rest = part - pieces`), so the cut and all downstream bookkeeping are the
engine's own. "Parts its limb" means that, with all of the region's blades cut, at least 95 % of the selected skin
1-2.5 mm inside a loop lands on the piece and at most 5 % of the rest's skin 1-2.5 mm outside it does.

**Anchors.**
- R7h, patch 7, Depth 2 reproduces PR #1301 exactly:
  - volumes 80,901.2 (0 %), 71,526.1 (20 % In), 92,915.5 (20 % Out) mm3;
  - KEY FALLBACK at Key depth 6;
  - Apply 16.1 / 15.3 / 14.2 s at Key depth 0, and 26.3 / 26.7 s at Key depth 6.
- Patch numbering and scale are right.

### 14.1 Gate (all 11 Grinch patches, doc rules)

| Criterion | Measured | Pass? |
|---|---|---|
| >= 3/4 of capped loops project simply | **13 of 19 (68 %)**. The 6 that fail are the big seams (p2 L0 847 samples, p3 L0 852, p7 L0 = waist 522, p8 L0 394, p10 L0 595, p11 L0 156): about 65 % of all capped-loop length. 4 fail by self-crossing projections (1-7 crossings), 2 only by the edge-on rule (tangent 5.4 deg on the waist, 5.9 on p11). With the edge-on rule off: 15 of 19 (79 %). | **No** |
| every such blade parts its limb | **0 of 4** blades on regions the membrane path would take (patches 4, 5, 6). With the edge-on rule off: **0 of 7** parted, patch 7 included. 9 more blades sit in skin regions (open loops), so they are not cut. | **No** |
| Grinch patch 7 (legs) takes the membrane path | **No.** Its 2 loops (not 5: waist 261 mm and an ankle contact 50 mm) are both capped, but the waist fails the edge-on rule. Forced through (rule off), the waist blade spans the whole waist section, yet the legs still do not part. | **No** |

Patch kinds (capped / island / open):
- 1: 2/3/1, skin
- 2: 4/1/1, skin
- 3: 1/0/0, skin (not simple)
- 4: 1/0/0, solid
- 5: 1/0/0, solid
- 6: 2/1/0, solid
- 7: 2/0/0, solid only with the rule off
- 8: 1/0/0, skin (not simple)
- 9: 2/2/1, skin
- 10: 2/2/1, skin
- 11: 1/0/0, skin (not simple)

No blade self-intersects under the doc rules. With the edge-on rule off, CGAL flags the waist blade, but its top and bottom
project to equal areas (3,692 mm2) with no 2D overlap, so it is a valid graph prism. That the flag comes from a few
degenerate side triangles is a guess, not checked.

**R7h cross-check.** The harness's capped-loop counts match R7h's key loops on every patch checked (17 of 17 loops,
patches 1-9 and 11; patch 10 not checked). R7h parts patches 1-5, 8 and 9 (including the shallow patches 4 and 5),
and mostly parts 6 and 11 (patch 6 loop 0 leaves 0.091 of the rest's skin on the piece, patch 11 leaves 0.065). So the
same seams that R7h parts do not part with the membrane.

### 14.2 Why the blades do not part (diagnosed, renders below)

**1. Creases.** Measured: the waist blade's rim lies in material on 22 / 19 / 18 % of its length (skirt 1 / 3 / 6 mm),
the legs do not part at any of those skirts, and R7h parts the same seams. Inferred (not traced): the bypass path
described below. The design assumes the skirt "leaves the skin along the seam" (3.3). At the waist the seam is the crease
where the legs meet the body's underside, and beyond the seam that underside lies close to the loop's plane, partly on
the piece's side of it.
- A thin layer of body material under the in-plane skirt then touches the leg material across the seam and runs out past
  the blade's rim. Legs and body stay one piece round the blade.
- The waist blade's outer side wall lies inside the part on 22 % of its length with the 1 mm skirt, 19 % at 3 mm and
  18 % at 6 mm. The ankle blade's wall lies 0 % inside.
- A wider in-plane skirt does not help: the legs do not part at 1, 3 or 6 mm.
- This is the owner's fused-crease case, the one R7e-R7h also fought.

**2. Shallow patches classified as capped.** Patches 4 and 5 (240 and 220 mm2) pass R7h's capped test (ratio 0.43-0.47),
but their paint straddles the loop's plane (heights -3.0 to +1.7 mm, mean normal against n, n·normal -0.43). The
membrane runs through the painted skin, and a height field over the loop cannot cap them. Caveats: measured on patch 4
only; heights are against the best-fit plane, not the film; and n's orientation (taken from the loop's inward side) is
not verified, so In and Out could be swapped on these patches.

**3. Big seams are not simple.** The loops that do not project simply are the big seams. Section 3.6 (parametric film)
would then be the main path, not a fallback, and it still meets cause 1.

### 14.3 Measured targets vs R7h

| Target (Depth 2, Taper 20 %) | Membrane | R7h |
|---|---|---|
| **Cylinder r 8** (R7h test), lean at 1 / 3 mm, In and Out, Key 0 and 6 (design 21.6 deg) | 21.6 / 21.6 deg in all four | In 21.3 / 23.6, Out 21.4 / 19.6 (Key 0); 21.6 / 21.6 and 21.4 / 21.5 (Key 6) |
| Cylinder: top on the axis vs design (K 6: 22.376 / 17.624) | 22.376 / 17.624 | 22.496 / 17.744 |
| Cylinder: wedge vs section 5's formula, against the measured straight piece | within 0.2-0.5 % | Key 0: about -0.3 % In, -0.5 % Out (against its own straight piece, 4,009.5), the same as the membrane. Key 6: about -4.5 % In, +3.7 % Out |
| Cylinder: Apply | 0.10-0.16 s | 0.40-0.42 s |
| Cylinder: crumbs, watertight, seam from the paint line | 0 %, closed, 0.05 mm | 0 %, closed, 0.05 mm |
| **Grinch legs**: Apply | 1.5-1.9 s. Membranes 0.03-0.3 s; one-pass cut 1.5-1.6 s, part import included. **The legs do not part**, so this is not a finished Apply. | 15.3 s (Key 0), 26.3 s (Key 6, KEY FALLBACK) |
| Legs: lean at 1 / 3 mm vs 21.6 deg | not measurable (no piece) | Method-dependent: `psm_lean.py` (offset from the 0 % cut) In 0 / 8, Out 19 / 6 deg; `lean_profile.py` In +83 (0-1 mm), -1.7 (1-2), -8.1 (2-4), Out 18.7 / 18.2 / 5.6; `wall_tilt.py` In +21.2 (0.5-2 mm), +1.6 (2-3), Out about -21 (0.5-2 mm), -3.6 (2-3). PR #1301's "17 / 21" is not reproduced by any of them |
| Legs: crumbs (`r7_cut_stats` small area / cut face) | not measurable | 0.009 % (In), 0.005 % (Out): 15-66 specks, under 0.7 mm2 |
| Legs: watertight | pieces closed (but one piece) | closed |
| Legs: piece volumes In / 0 / Out | not measurable | 71,526 / 80,901 / 92,915 mm3 |
| Legs: seam (cut-face boundary) from the paint line | not measurable on a parted piece; the membrane's seam curve is within 0.145 mm (max, p2 L0) of the paint line on every loop, p95 up to 0.065 mm | max 1.9 / p95 1.5 mm (In), 0.64 / 0.22 mm (Out) |

### 14.4 Verdict and options

**NO-GO** against the section 11 gate. The membrane itself works as designed. On a clean limb (the cylinder) it gives
the exact lean, an exact flat top, the exact wedge, 0 crumbs, and 3-4x faster Apply than R7h. Every Grinch blade is a
valid closed prism, and the cut faces sit where R7h's sit.

It fails on the Grinch for one reason: where the neighbour's skin runs on past the seam close to the loop's plane (a
fused crease), an in-plane skirt never leaves the material, so nothing parts. Most of the big seams are also not simple.

Options for the owner and lead (no PR 1 until one is chosen):
- **A. A skirt that follows the neighbour's skin.**
  - Past the seam, the skirt bends towards the piece side until it leaves the part, for example by marching down the
    neighbour skin's normal, or by R7e's ruled collar (D9 b) used outward.
  - Fixes cause 1 on simple loops. It is a second surface joined to the membrane: the join the design set out to
    remove, but only along the rim.
  - About 1 day to re-run P0 with it. Causes 2 and 3 remain.
- **B. Parametric soap film as the main path (3.6), with option A's skirt.**
  - Covers the big non-simple seams.
  - A film over a bent loop can fold, so it needs the CGAL check and halving. It is the largest change.
  - PR 1 + PR 3 merge into about 5-6 days, and P0 must re-run first.
- **C. Keep R7h's walls and use the membrane only as the cap.**
  - R7h's ruled walls already leave the skin correctly at the crease (it parts patch 7). Its failure is the cap and
    the Key depth band not closing.
  - Replace only the capped-loop cap (`ps_cap_roof`, fan, the 40 % rule and the Key depth fallback) with this membrane,
    built on the walls' feet instead of on the paint line.
  - The cylinder numbers suggest the band and top would then be exact. This keeps today's parting behaviour.
  - Smallest step: about 2 days, re-using this harness.
  - Untested: R7h's wall feet zigzag on the waist, so a membrane on them may need the feet smoothed first.
- **D. Stop and keep R7h** (with Key depth 0, as shipped in bdb5a61b41).

Recommendation: **C** (an untested lead), then A if the corpus (section 10) shows rim leaks at creases. P0's harness and dumps carry over
to any of them. Also needed under every option: a capped test that checks the paint lies on one side of the loop's
surface (cause 2).

---

## 15. Option C spike (2026-12-07): R7h walls with the membrane as the cap. NO-GO as spiked

Branch `feat/paint-split-membrane-p0`. Commits 049dcf715b (engine flag and harness) and f1bbafd77b (MPL2 fix). Build job
2957 (Release, local; job 2956 failed on `Eigen/SparseCholesky`, which libslic3r's MPL2-only Eigen refuses). All
`libslic3r_tests` pass (3952 cases), so with the flag off nothing changes: R7h's patch-7 volumes are again 80,901.2 /
71,526.1 / 92,915.5 mm3. Logs, dumps, scripts and renders are in `C:/Dev/EdgeSlicerTest/psmembrane_c_renders/`
(`grinch.log`, `cyl.log`, `var_*.log`, `lean_*.txt`, `dump/`, `cyl/`). The renders use the same views as
`psmembrane_p0_renders` (along the waist normal 0.015, 0.081, -0.997; the P0 R7h render was re-made from its dump and matches).

### 15.1 What was built

`PaintSplitSkinParams::membrane` is off by default and hashed into the claim key only when on. A test copy turns it on
with `EDGESLICER_PS_MEMBRANE_CAP=1`. It changes only the stage-0 cap of a capped loop in `ps_shell_cutter`. R7h's walls,
floor, short barrier, cores and fill path stay as they are.
- **Walls.** R7h's walls, Depth deep. With Key depth above 0 the walls are not lengthened (no 40 % rule); the membrane
  carries the rest of the band. Variant `w` keeps R7h's Key-deep walls and a flat membrane.
- **Cap.** The P0 membrane built on the walls' feet, not on the paint line:
  - the feet resampled at 0.5 mm; the first plane they project simply onto (best fit, the loop's axis, the other two
    principal planes);
  - a soap film over them (conjugate gradients);
  - `h = b + s tan(theta) (smin(rho + reach, K) - reach)`, where reach is the walls' own inset. Key 0 means Full. Each
    point goes at most half way to the far skin (R7h's roof rule);
  - a skirt of up to 1 mm continuing the walls' slope back over the walls, 0.05 mm on the rest's side;
  - a 0.8 mm prism towards the rest (R7h's `up`). The blades run 0.1 mm past the feet, not 0.3 or 0.6.
- **Feet smoothing.** Taubin on the cap's rim (6, 20, 60 passes, held within 0.8 x the skirt), only when no plane
  projects simply. The walls themselves are not touched. Variant `l` also min-holds and smooths the walls' lengths
  (key_len's recipe).
- **Fallback.** A loop the membrane cannot cap keeps R7h's cap. The Key-depth fallback (redo at Key 0) is off for
  membrane loops; variant `f` turns it back on.
- **The capped test (one side).** It is new and checks each cap before it is used. Over the cap's footprint, the
  selected skin within max(5 mm, half the cap's size) of the surface, and outside the walls' band, must lie on the piece's
  side. Above 2 % on the rest's side, the loop keeps R7h's cap.
- **Stats per loop.** Plane, raw feet crossings, Taubin passes, one-side share, and the cap's outer rim (mid-thickness)
  in material and not inside a blade.

### 15.2 Gate: Grinch, all 11 patches, Depth 2, Taper 20 %

| | C, Key 6 | R7h, Key 6 | C, Key 0 | R7h, Key 0 |
|---|---|---|---|---|
| Loops parted (P0's measure) | 30 / 32 | 30 / 32 | 30 / 32 | 30 / 32 |
| Patches with every loop parted | 9 / 11 | 9 / 11 | 9 / 11 | 9 / 11 |
| Capped loops given the membrane | **8 / 19** | - | 8 / 19 | - |
| Real walls close on their own (real joins / fill joins) | **0 / 5** | 0 / 5 | 0 / 5 | 0 / 5 |
| Key-depth fallbacks | 0 (disabled) | 5 | - | - |
| Apply, all 11 patches | 76.2 s | 108.2 s | 75.5 s | 75.4 s |

- **Parting.** The parting results are the same as R7h's, loop for loop. Patch 6 L1 and patch 11 L0 do not part on
  either path. P0's 0 / 4 does not apply here: the parting still comes from R7h's walls and short barrier.
- **Why 11 loops keep R7h's cap.** Every one fails the same way: the feet project simply onto no plane, and they still
  cross after 60 Taubin passes. Crossings on the best fit, Key 6 In:

  | Patch / loop | 2 L0 | 2 L2 | 3 L0 | 4 L0 | 5 L0 | 6 L0 | **7 L0 (waist)** | 8 L0 | 9 L0 | 10 L0 | 11 L0 |
  |---|---|---|---|---|---|---|---|---|---|---|---|
  | Crossings | 25 | 1 | 23 | 14 | 14 | 1 | **7** | 46 | 3 | 35 | 5 |

  - With Out, the waist takes the membrane on the loop's axis plane with no smoothing (2 crossings on the best fit only).
  - Smoothing the walls' lengths (`l`) cuts the In waist's crossings from 7 to 3. It is still not simple.
  - A wider rim clamp (skirt 2 mm) changes nothing.
  - **The membrane has no untangle; R7h's projected cap has one.** R7h drops the short run between two crossing feet
    edges (at most min(40, m/4) feet) before it builds its cap. Taubin, held within 0.8 mm, cannot remove such loops.
    Offline check on the dumped In waist feet (`psm_c_untangle.py`, 940 raw feet, no resampling):

    | Waist feet, plane | Raw crossings | After R7h's untangle | Loops removed (feet) | Largest / total removed |
    |---|---|---|---|---|
    | In Key 6, best fit | 52 | **0** | 20 (80) | 4.9 / 11.8 mm |
    | In Key 6, 2nd / 3rd principal | 77 / 161 | 7 / 18 | - | - |
    | Out Key 6, best fit | 18 | **0** | 8 (30) | 1.9 / 3.2 mm |

  - So the In waist's crossings **are** small zigzag loops (under 5 mm of feet each), and the waist projects simply
    on its best-fit plane once they are dropped. The other 10 refused loops were not dumped, so they are not checked.
    Those with 1-5 crossings (patch 2 L2, 6 L0, 9 L0, 11 L0) look like the same case.
- **One side.** The test found 0 % on the rest's side on every cap it ran on. But it tested only 0-1,590 mm2, and it never
  ran on patches 4 and 5: they were refused first, for crossing feet. Cause 2 is therefore caught by the feet check, not
  by this test. The test is unproven.
- **Closing.** Real joins stay 0 and the cores join through the short barrier's fill, as in R7h. R7h is also 0 / 5 at
  Key 0, so this says nothing about the cap. Through the fill path the membrane is still the piece's face: Out at Key 6
  gives 88,936 mm3 against 90,946 at Key 0. C keeps the short barrier and the fill path; it only skips the Key fallback.

### 15.3 Patch 7 (the legs) in full, Depth 2, Taper 20 %

| | C | R7h |
|---|---|---|
| Volumes 0 % / In / Out (Key 0) | 80,872 / 71,492 / 90,946 | 80,901 / 71,526 / 92,915 |
| Volumes In / Out at Key 6 | 71,492 / **88,936** | 71,526 / 92,915 (both KEY FALLBACK) |
| Key depth reaches the waist | **Out only.** At In the waist keeps R7h's cone, so In at Key 6 is the Key 0 piece. | No (fallback) |
| Lean, offset from the 0 % cut (`psm_lean.py`) at 0.5-1.5 / 2.5-3.5 / 5-7 mm, In | 0.0 / 7.5 / 14.1 deg | 0.0 / 8.1 / 14.1 deg |
| Same, Out | 18.9 / 5.9 / 16.5 deg | 18.7 / 5.5 / 17.1 deg |
| Crumbs (pieces, mm2, % of the cut face), In / Out | 61, 0.64, 0.009 % / 18, 0.28, 0.006 % | 66, 0.65, 0.009 % / 15, 0.25, 0.005 % |
| Rest's skin on the piece outside the 0.6 mm band, In / Out | 16.8 / 0.014 mm2 | 16.8 / 0.014 mm2 |
| Seam (cut-face boundary) from the paint line, In / Out | max 1.91 p95 1.53 / 0.64, 0.22 mm | the same |
| Watertight | piece and body closed, 1 shell | the same |
| Apply at Key 0 / Key 6 | 15.5 / 15.7 s (membranes 0.03-0.23 s) | 15.4 / 27.7 s |
| Cap rim in material / outside every blade (P0's "rim in material") | 93-100 % / 44-100 % across the Grinch caps; waist Out 99.6 / 55.9 % | - (P0 membrane: waist 22 % in material) |

- **Who owns the lean.** At Depth 2 the first 3 mm are R7h's wall, so the 1 and 3 mm lean are R7h's on both paths. The
  membrane only shows at 5-7 mm.
- **Rim "outside every blade".** The cap's rim lies on the blade surface (median 0.05 mm, max 0.13-0.49 mm,
  `psm_c_join.py`), so the cap meets the walls' ends. Its 1 mm skirt then follows the design slope rather than the wall,
  and leaves the blade.
  - That does not make the legs leak: they part, and with Out the Key band shows in the piece (88,936 against 90,946 mm3).
  - It may be why the real walls and caps never close on their own. That is not traced.
  - A skirt that follows each ruling's own line would test it.

**Renders** (`psmembrane_c_renders/`):
- `legs_c_c2_{0,20,20o,20k6,20ok6}_cutfaces.png` compare with P0's `legs_r7h_s2_*` and `legs_membrane_*`.
- `legs_c_c2_20ok6_caps.png`: Out, Key 6. Both caps are membranes: the waist cap is smooth, with a faint crease on its
  medial ridge.
- `legs_c_c2_20k6_caps.png`: In, Key 6. Only the ankle cap is a membrane.

### 15.4 Cylinder (R7h test's, r 8, Depth 2, Taper 20 %; design 21.6 deg)

| | C | R7h |
|---|---|---|
| Lean at 1 / 3 mm, Key 0, In / Out | 21.8 / 21.6, 21.0 / 21.3 | 21.3 / 23.6, 21.4 / 19.6 |
| Lean at 1 / 3 mm, Key 6, In / Out | 21.8 / 21.6, 21.0 / 21.3 | 21.6 / 21.6, 21.4 / 21.5 |
| Top on the axis at Key 6 (design 22.376 / 17.624) | **22.376 / 17.624** | 22.496 / 17.744 |
| Apex at Key 0 (design 23.167 / 16.833) | 23.159 / 16.841 | 23.282 / 16.958 |
| Wedge vs the analytic straight cut, In / Out, Key 0 | +0.1 % / -1.6 % | -5.3 % / -6.0 % |
| Crumbs, watertight, membrane caps | 0, closed, 1 / 1 | 0, closed |
| Apply | 0.44-0.45 s | 0.36-0.43 s |

On a clean limb C does what the design says: an exact flat top and apex, and the wedge within 2 %.

### 15.5 Verdict and PR 1

**NO-GO for C as spiked. The In waist is untested, because the spike's membrane lacks R7h's untangle.**
- As built, the In waist is refused, so Key depth In, the owner's main case, still does nothing at the waist. In C it now
  does nothing silently (the In piece is the Key 0 piece), where R7h falls back and says so.
- The refusal is the spike's gap, not a limit of the height field: after R7h's untangle the waist's feet project simply
  on the best-fit plane (15.2). Whether the membrane then cuts In well (lean, crumbs, one side) needs a third build, which
  is over this spike's budget of two. Left to the lead.
- At Out, C does deliver Key depth at the waist, with no doubled Apply (15.7 s against 27.7 s).
- Lean, crumbs and seam are R7h's, because R7h's walls carry the first 3 mm.

**Decisions made in this spike, on the owner's behalf:**
- Default walls are Depth deep, with the membrane carrying the rest of the Key band. `w` (Key-deep walls) behaves the
  same on patch 7: waist refused, 10 crossings.
- The Key fallback is off for membrane loops.
- The feet are smoothed only on the cap's rim, and only when needed. On the Grinch, smoothing was needed for 2 caps
  (patch 6 L2, 60 passes, 0.48 mm; patch 9 L2, 20 passes, 0.31 mm). It never rescued the waist; the untangle would.

**Next step before any PR (lead's call, one build):** feed R7h's untangled feet to the membrane (the untangle is
already in `ps_shell_cutter`'s projected cap), then re-run the gate. Go if the In waist takes the membrane and its In
Key 6 volume, lean and crumbs are sound, and the one-side test then runs on patches 4 and 5.

**If that passes, PR 1 would be:**
- the engine flag above, behind Developer mode, with the untangle before the plane search;
- the one-side test proven on a cap that should fail (patch 4 or 5, or a fixture);
- a skirt that follows each wall ruling (optional; it does not block parting).

Estimate: 0.5 day for the untangle re-run, 2 days for PR 1.

**If it fails** (the untangled waist still cuts badly), In waists need a cap that is not a graph: option B's parametric
film (3.6), 5-6 days. Until then, option D (keep R7h with Key depth 0, as shipped in bdb5a61b41).

### 15.6 Untangle re-run (2026-12-07, owner go): C with R7h's untangle. GO for PR 1

Commit 75d536318c, build job 2959 (local, 3952 tests pass; job 2958 was refused for disk space and did not build).
Logs, dumps, scripts and renders are in `C:/Dev/EdgeSlicerTest/psmembrane_c2_renders/` (`grinch.log`, `cyl.log`,
`lean_c2.txt`, `dump/`, `cyl/`), with the same views as before.

**Change.** `ps_membrane_cap` now runs R7h's untangle (`ps_mem_untangle`: drop the short run between two crossing rim
edges, at most min(40, m / 4) points, the same rule as the projected cap) on each candidate plane, when no plane
projects the raw feet simply. It also runs inside the Taubin passes. The dropped feet still bound the skirt: their
furthest distance from the kept rim goes into `rim_dev`, so the skirt widens to reach back over them (up to 1 mm).
`MembraneCap::untangle` is on by default and is hashed into the claim key with the other membrane fields.

**Gate, Grinch, all 11 patches, Depth 2, Taper 20 % In:**

| | C + untangle | C (15.2) | R7h |
|---|---|---|---|
| Loops parted | 30 / 32 | 30 / 32 | 30 / 32 |
| Capped loops given the membrane | **16 / 19** | 8 / 19 | - |
| Loops kept on R7h's cap | 2 L0, 3 L0 (25, 23 crossings, still crossing after the untangle); 10 L0 (one-side test, 10.3 % of 417 mm2) | 11 | - |
| Key fallbacks / real joins / fill joins | 0 / 0 / 5 | 0 / 0 / 5 | 5 / 0 / 5 |
| Apply, all patches, Key 6 / Key 0 | 77.5 / 77.6 s | 76.2 / 75.5 s | 108.2 / 75.4 s |

- **The waist at In takes the membrane** on its best-fit plane, after dropping 26 rim points (furthest 2.5 mm from the
  kept rim). The same holds at Taper 0 (23 points). At Out, nothing changes: it was simple before.
- **One-side test.** It now refuses a cap: patch 10 L0, 10.3 % of 417 mm2 on the rest's side, which keeps R7h's cap.
  It runs on patches 4 and 5 (both now membranes), but it finds no selected skin to test there: 0 mm2, because their
  small selection all lies inside the walls' band (`excl`). On those two patches it is still unproven.
- **Patch 4 is slightly worse.** The untangle dropped 165 of 212 rim points (furthest 16.5 mm). Rest's skin outside
  the band on the piece went from 0.08 to 0.60 mm2, and crumbs from 0.25 % to 0.77 % of a 294 mm2 cut face. Patch 5
  is unchanged or a little better (crumbs 0.14 to 0.13 %). Every other patch is within 0.1 mm2 of 15.2.

**Patch 7 (the legs):**

| | C + untangle | C (15.3) | R7h |
|---|---|---|---|
| Volumes 0 % / In / Out (Key 0) | 80,795 / 71,359 / 90,946 | 80,872 / 71,492 / 90,946 | 80,901 / 71,526 / 92,915 |
| Volumes In / Out at Key 6 | **71,430** / 88,936 | 71,492 (R7h's cone) / 88,936 | 71,526 / 92,915 (fallback) |
| Lean In at 0.5-1.5 / 2.5-3.5 / 5-7 mm (Key 6) | 0.1 / 7.3 / 13.5 deg | 0.0 / 7.5 / 14.1 deg | 0.0 / 8.1 / 14.1 deg |
| Crumbs In, Key 6 | 60, 0.63 mm2, 0.010 % | 61, 0.64 mm2, 0.009 % | 66, 0.65 mm2, 0.009 % |
| Rest's skin outside the band, In | 16.7 mm2 | 16.8 mm2 | 16.8 mm2 |
| Apply In, Key 6 | 16.5 s | 15.7 s | 27.7 s |

- At In, Key 6 now reaches the waist through the membrane, with no fallback. But on this limb it changes the piece
  by only +70 mm3 over Key 0 (0.1 %). Half-way-to-the-far-skin (R7h's roof rule) bounds the In cone on a limb this
  thin, so Key 6's flat top and Full's apex are close. That matches the cylinder: 22.376 against 23.159 at the axis.
- Render `legs_c2_c2_20k6_caps.png`: the waist cap is a membrane (teal) at In, with small notches in the rim where
  loops were dropped. The walls' grey band covers them in the cut-face renders (`legs_c2_c2_*_cutfaces.png`).

**Cylinder:** unchanged from 15.4. The feet are simple, so nothing is untangled. Top 22.376 / 17.624 exact; wedge +0.1 /
-1.6 %; 0 crumbs; Apply 0.45 s.

**Verdict: GO for PR 1** (C with the untangle) against the gate set in 15.5:
- the In waist takes the membrane, and its In Key 6 volume, lean and crumbs are sound;
- the one-side test runs on patches 4 and 5. It has nothing to test there, but it does fire on patch 10.

**PR 1 would be:**
- the engine flag, off by default, behind Developer mode (Paint Split's Key depth with "membrane cap"), with the untangle;
- a limit on how much the untangle may drop. Patch 4's 16.5 mm should fall back to R7h's cap; 6 mm would keep every
  other loop on the Grinch (the next largest is patch 5, 5.0 mm);
- a one-side test that can see small patches (an `excl` scaled to the patch, or the test run on the cap's rim band);
- the PS fixtures of 9.1 for the cap.

Estimate: 2 days. B stays parked: no Grinch loop needed it.

### 15.7 PR 1 (2026-12-07): `feat/paint-split-membrane-1`, gate on the final build

Production form of 15.6, on `feat/paint-split-r7`.
- **Opt-in.** Developer mode's "Membrane cap (experimental)" checkbox in the Shell panel, saved in app settings as
  `paint_split_membrane_cap`. There is no environment variable.
- **Spike knobs removed.** `key_walls`, `smooth_len` and `key_fallback` are gone.
- **Untangle bound.** A plane whose untangle drops a point more than 6 mm (`untangle_max`) from the kept rim is
  refused.
- **One-side test.** It keeps 15.6's full band exclusion; scaling it to the cap refused five clean Grinch caps in a
  first build. A cap with no skin seen then tests the skin inside its rim, at least 0.3 mm from the paint line. A cap
  is refused only on 0.5 mm2 or more of skin.

| Grinch, Depth 2, Taper 20 % In | PR 1 | C2 (15.6) | R7h |
|---|---|---|---|
| Membrane caps | 14 / 19 | 16 / 19 | - |
| Loops parted | 30 / 32 | 30 / 32 | 30 / 32 |
| Apply, all patches, Key 6 | 74.6 s | 77.5 s | 108.2 s |
| Patch 7 In, Key 6: piece / crumbs / rest's skin outside the band | 71,430 / 0.010 % / 16.7 mm2 | the same | 71,526 / 0.009 % / 16.8 mm2 |
| Patch 4: crumbs / rest's skin outside the band | 0.252 % / 0.08 mm2 (R7h's cap: untangle 16.6 mm) | 0.769 % / 0.60 mm2 | 0.252 % / 0.08 mm2 |

- **R7h's cap kept on 5 loops:**
  - patches 2 L0, 3 L0 and 4 L0: the untangle would drop 9.2, 15.0 and 16.6 mm, over the bound;
  - patch 10 L0: the one-side test, 10.3 % of 417 mm2;
  - patch 1 L3: the inside-the-rim test, 100 % of 10.4 mm2. C2 capped that loop cleanly, so this refusal is probably
    over-cautious; it costs nothing against R7h.
- **Patch 5's cap is now tested:** 0 % of 7.0 mm2 inside the rim, and used. Patch 4 never reaches the test, because
  the untangle bound refuses it first. Patches 6 L2 and 9 L2 still see under 0.05 mm2.
- **Every other patch** is within 0.5 mm3 of C2.
- **Cylinder:** unchanged from 15.6. Top 22.376 / 17.624 and apex 23.159 / 16.841 against the design's 23.167 /
  16.833; wedge +0.1 / -1.6 %.
