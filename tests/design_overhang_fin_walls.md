# Overhang fin walls: the next support fins phase (design, 2026-11-28)

This is a plan only. No code, builds, pushes or PR comments came out of it. It follows
`tests/design_support_fins.md`, whose "Later" row lists "Overhang fin walls (contoured, Auto/Full, cutouts)"
as unsized and XL, and its D8, which deferred them.

**Base.** This doc builds on draft **#1237** (`feat/support-fins-fixes`, head `ea7dac9fe5`), which fixes the
Fable review `tests/pr_review_2026-11-28_fins.md` on top of the merged #1218 (fins planner), #1225 (bake)
and #1232 (stabilizer ribs). Line and function references are to that head. **Phase 1 cannot start until
#1237 is merged**, because it reuses #1237's `support_coverage` obstacle path, its warning ids and
`bake_layer_height_profile`.

**Credit and licences.** The technique is Slant3D's "designed-in supports". The spec is Support Fins
(gittrahan/support-fins, printfins.com, MIT). Its `docs/FIN-SPEC.md` and `docs/ROADMAP.md` were read
through `gh api` as reference data. Nothing from it was built or run, and no code was taken from it. Orca
PRs #15839 and #17234 (AGPL) are ideas only. Statements below that a feature was "printed" or "not printed
yet" are **the upstream repo's claims**, not our measurements.

## 0. Short answer

- **What it is.** Breakaway walls under overhangs, standing on the bed. Each wall's top follows the
  overhang's underside, a gap below it, and the walls lie in rows and along the overhang's free edge. On a
  sloped underside a wall also faces the part sideways, and there it gets **tines**: one-layer beads across
  the gap, fused into the part on the part's own layers. Under a level ceiling it stays a plain wall.
  Optional **cutouts** (diamond windows with roofs of 45 degrees or steeper) save filament and help
  removal.
- **How it fits.** It is the same machinery as the edge fins: planned on layer outlines, sliced layer by
  layer, printed as support extrusions on the object's own layers, and baked through `FinMesh`. Only the
  placement is new. An overhang wall is a fin whose centre line lies **under** the part, not beside it.
- **The one real architecture change.** Fins today run **after** the support generators and cut their
  support back (`displace_supports_for_fins`). Walls that hold an overhang should stop normal or tree
  support from also being generated under it. That means the wall plan has to exist **before**
  `_generate_support_material`, and the overhang it holds has to reach the four generators as blockers
  (D3).
- **Settings.** Three new keys, all default off or none: `support_fin_walls` (Off / Auto / Full),
  `support_fin_wall_spacing` and `support_fin_wall_cutouts`. Everything else reuses the fin keys and
  `support_threshold_angle`.
- **Size.** Five PRs, about 21-29 engineer-days, plus an owner validation print (PR 0). XL overall, as the
  main design guessed.

## 1. What overhang fin walls are

Upstream changed its main primitive on 2026-07-26: "a vertical breakaway wall from the plate, contoured to
the overhang above it and stopping `gap` below". The pieces below are upstream's ideas, restated for our
layer model.

| Piece | Upstream (claims) | EdgeSlicer version |
|---|---|---|
| **Wall body** | thin wall, 0.2 mm under the part (`gap`), 0.35 mm beside it (`sideClearance`) | `support_fin_thickness` wide (default 1.2 mm, at least 2 lines), standing on the bed, never growing layer to layer |
| **Contoured top** | the wall's top follows the underside, stations every 1 mm | follows automatically from the per-layer clip: a wall section at layer *i* is cut by the part on layers *i* up to *i* + gap (the `clip[i]` rule in `slice_fins`, Fins.cpp:399-407), and a section never grows, so each station stops one gap under the ceiling above it |
| **Tip** | tapered, rounded top so it snaps off | the top 1 mm under the ceiling narrows to one line (D11) |
| **Tines** | horizontal one-layer bridges; a tine across a **vertical** gap is "the worst way" (FIN-SPEC "Why the tines must be horizontal"), so tines go only where the wall faces the part sideways | **end tines only**, on tine layers, where the wall's end meets the part's section across at most gap + `TINE_MAX_EXTRA_SPAN` (1 mm) on that same object layer. That is `make_tine` (Fins.cpp:357) applied at a wall segment's end. Under a level ceiling nothing faces the wall sideways, so it gets no tines (D7) |
| **Rows** | "coverage, not one wall per region": rows of parallel walls at `maxUnsupportedSpan` (12 mm), up from 13% to 61% coverage on their matrix | rows across each overhang region at `support_fin_wall_spacing` (default 10 mm, D5), downhill on a slope (so the ends face the part and take tines) and along the region's long axis on a level ceiling |
| **Rim walls** | along a level overhang's free edge, in pieces of at most 40 mm and 90 degrees of turn, 1.5 mm apart, never a closed ring ("not printed yet") | the "contoured" wall in plan: each region's free edge, inset by half a wall, cut into pieces with the same limits so nothing is a ring you cannot pull out |
| **Auto / Full** | Auto: a tined wall under each grippable overhang and plain walls under shallow ones. Full: also walls under everything Auto left bare (long rows, fill walls, ribs, walls standing on the part) | same meaning (D4). Phase 1 limits both to walls standing on the bed (D4b). |
| **Small holes** | a bore ceiling around 6 mm or smaller is left unsupported, because a wall inside it cannot be removed | the same rule: no wall inside a hole whose opening is under 6 mm (PR 3) |
| **Cutouts** | none / diamond / triangle / arch / lattice / honeycomb; solid rails of 1.2 mm at foot and tip, 2 mm end posts, 1.6 mm webs, roofs at 55 degrees or steeper; walls too short for a 3 mm hole stay solid; tined fins are never cut | none / diamond in v1 (D10), with the same rails and roof rule, and never through a tine row |
| **Standing on the part** | `bottomGap` 0.2 mm, `plateOnly` option | Full only, PR 3: a wall may start on the part's top surface one gap above it |

**What a wall is not.**
- It is not a support type. Normal or tree support keeps working on the rest of the part.
- It has no interface layers and no interlock in v1.
- It is not an edge fin. Edge fins (`support_fins`) hold a tipped part from the side. Walls hold overhangs
  from below. Both can be on, and they keep out of each other.

## 2. How walls fit what exists

### 2.1 Planner and slicer (new `Support/FinWalls.{hpp,cpp}`)

The planner works on `FinLayer`s (print_z, height, lslices), like `plan_fins`, so the live path, the bake
and the tests all run it the same way.

1. **Overhang per object layer.** `O_i = lslices[i] - offset(lslices[i-1], d_i)`, with
   `d_i = height_i / tan(threshold)` and threshold from `support_threshold_angle` (through
   `normal_support_threshold_angle`, SupportMaterial.cpp:1503, so 0 means the same as it does for
   support). Specks under 1 mm2 are dropped.
   - This is our own detection, not the generator's top contacts, so it works with supports off and in the
     bake.
   - It differs from the generator at the edges: no `bridge_no_support`, no critical-regions-only. The
     tests pin it with fixtures, and the D3 hand-off covers any leftover (support takes what walls do not
     hold).
2. **Regions.** The `O_i` are joined across consecutive layers where they touch in XY. That gives 2.5D
   overhang regions, each with its XY shadow and its ceiling height range.
   - **Level:** z range under 2 layers, or most of the area within 10 degrees of flat.
   - **Sloped:** everything else. The downhill direction is the mean step direction of the `O_i` bands.
3. **Placement (Auto, phase 1).**
   - Level region: one **rim** wall along the free edge, then **rows** at `support_fin_wall_spacing` along
     the shadow's long axis wherever a point of the shadow is more than half the spacing from the rim.
   - Sloped region: **rows downhill**, at the same spacing. Each row ends near the part, so its uphill
     end takes tines.
   - Curved sloped region (added after PR 4, owner 2026-11-30: an inverted cone got parallel walls): when the
     local step direction (the outward normal of the part's edge under each band) spreads over more than 25
     degrees and opens out from the region (a cone, a round ledge, an arc, a part tipped on its edge), rows
     follow the local downhill direction instead: seeds along the uphill rim at the spacing, each row straight
     downhill from its seed, stopped where the direction turns 60 degrees, and cut back half the spacing from
     rows kept before it where rows converge (halving order, so the long rows spread evenly round the rim).
     Ridges and domes (directions closing in, e.g. a bore's ceiling) and straight slopes keep the placement
     above, unchanged.
   - Rows shorter than 3 mm are dropped. A wall's foot gets the fin foot (`FOOT_HEIGHT`,
     `FOOT_GROWTH`), clipped by the part.
4. **Painted.** A fin spot painted on a downward face (paint state `SUPPORT_FIN`) asks for a wall under
   it (D8).
   - Today `plan_fins` reports such a spot as unreachable (Fins.cpp:318, "a flat top or bottom has no
     side"). That stays true when walls are off.
   - With walls on, the spot is handed to the wall planner, and the edge-fin report no longer counts it.
5. **Slicing.** Each wall segment is a `Fin`-like band (`origin`, `dir`, `t0..t1`, half thickness). The
   section rules are `slice_fins`' own: minus `clip[i]` (part on layers *i* up to *i* + gap, grown by the
   gap); never growing (intersect with the layer below); stand on the bed only (phase 1); keep out of
   `obstacles[i]` (support coverage on overlapping Z ranges plus blocker volumes, grown by half a line);
   a painted blocker that touches a wall removes the wall; slivers under half a line are dropped.
   - **Refactor.** Factor `slice_fins`' per-fin loop into one band slicer that both callers use. Edge fins
     keep their single straight band, so their output does not change (identity level 2, section 4).
6. **Top gap = whole object layers.** The clip rule makes a wall stop at the last object layer whose
   top is at least `support_fin_gap` under the ceiling, plus always one layer (Fins.cpp:402). So the real
   gap is the setting rounded up to whole layers: 0.2 mm at 0.2 mm layers, but 0.28 mm at 0.28 mm layers.
   The tooltip says so (D6).
7. **Held area.** A wall holds the ceiling within half the spacing of its top line, on the layers where
   its top is within one gap of the ceiling. The union per object layer is `held[i]`. It is the input to
   D3 and to the "left bare" warning.

### 2.2 Order in the support step (the change)

Today (PrintObject.cpp:1091-1165 at `ea7dac9fe5`) the support step runs the support generators, then
`displace_supports_for_fins`, then stabilizers, then `generate_fin_supports`.

With walls the step becomes:

1. **Plan the walls** (new, only when `support_fin_walls` is on). This needs the slices only, not support.
2. **Support generators.** `held[i]` is appended to their blockers through one helper,
   `PrintObject::append_fin_wall_blockers(std::vector<Polygons>&)`, which does nothing when walls are off.
   It is called at the four places that gather blockers:
   - `SupportMaterial.cpp:1424-1430` (normal);
   - `TreeSupport.cpp:998-1002` (Orca tree);
   - `TreeSupport3D.cpp:231-234` (organic);
   - `TreeModelVolumes.cpp:96` (anti-overhang);

   plus `PrintObject::slice_support_annotations` (PrintObject.cpp:2241), so the surface classifier agrees.
3. **Displace**: `displace_supports_for_fins` cuts support back from the footprint of the fins **and** the
   walls. `fin_footprints` gains the walls when they are on.
4. Stabilizers, unchanged.
5. **Emit** fins and walls (one `generate_fin_supports` pass) through `support_layer_at` on object
   layers, keeping out of `support_coverage` (#1237 item 2), with `relink_support_layers` after any
   insertions.

Each wall layer is printed as concentric loops (`erSupportMaterial`) with the object layer's support flow.
Tines are open one-bead paths, exactly as the fins' are (Fins.cpp:636-662).

**Gates:**
- `has_support_addons()` (Print.hpp:648) gains `has_fin_walls()`. That flag already drives the support
  filament in ToolOrdering.cpp:2779, Print.cpp:1412/3921/3977, PrintApply.cpp:1713 and CurvedTops.cpp:1904.
- `PrintObject::invalidate_state_by_config_options` lists the three new keys next to `support_fins`
  (PrintObject.cpp:1867).
- With walls off, steps 1 and 2 add nothing and steps 3 and 5 take today's fins-only path.

### 2.3 Interactions

| With | Behaviour | Phase |
|---|---|---|
| **Supports off** | Walls print on their own and insert support layers at object heights, as fins and stabilizers do. A warning names the overhang area no wall holds (`SlicingFinWallsBare`, mm2 and the lowest Z), so the user can switch to Full or turn supports on. | 1 |
| **Normal support** | Held overhangs are blocked (D3). Support still covers everything walls do not hold. Its footprint is displaced from the walls by the gap plus a line. Interface layers only appear on the support that remains. | 1 |
| **Tree / organic** | Same blockers. A branch heading for remaining overhang can cross a wall row. Phase 1 cuts it and counts it (the fins rule, owner 2026-11-27), with a warning when cuts leave a branch section floating. Phase 2 tries to feed the wall footprint into `TreeModelVolumes` collision so branches route around walls, and keeps the cut-and-warn if that is not clean (D13). | 1, 2 |
| **Independent support layer height** | Walls are on object layers. They keep out of every support layer whose Z range overlaps (`support_coverage`), as the #1237 ribs do. A test case at 0.2 object and 0.3 support layers checks one extrusion per XY per Z range. | 1 (test), 2 (hardening) |
| **Variable / adaptive layers, height ranges** | Tines sit on object `print_z` only (`tine_layers`). The top gap rounds to the local layer. Fixtures cover a height range and a variable profile, as #1237 does for the bake. | 1 |
| **Edge fins on the same object** | One plan. Walls keep out of fin bands (fin bands are obstacles to walls). A painted fin spot on a side stays an edge fin. | 2 |
| **Side stabilizers / ribs** | Unchanged order: stabilizers before emission. Walls keep out of stabilizers on overlapping Z ranges, and lost walls or tines are counted (the `fins_lost` / `tines_lost` pattern, Fins.cpp:605-612). | 1 |
| **Support blockers** (volumes and paint) | Blocker volumes are obstacles. A painted blocker that touches a wall removes that wall (the `blockers` rule in `slice_fins`). | 1 |
| **Support enforcers** | No change: enforcers drive the support generators as today. They do not ask for walls (D8). | - |
| **Raft** | Refused with a warning, like fins (`fr.refused_raft`), because walls would stand on the raft and the held areas would not match. Raft-only output is unchanged. | 1 |
| **By object** | Walls lie mostly inside the object's shadow. The foot and rim inset can poke out by about a millimetre. They reuse `beyond_footprint` and `SlicingFinsByObjectFootprint` wording ("fins and walls"). | 1 |
| **Bambu / Orca 3MF export** | `objects_with_live_fins` (Fins.cpp:546) checks only `support_fins`. It must also check `support_fin_walls`, so the export warning (Plater.cpp:26086) covers walls and points at the bake. | 1 |
| **Multi-material** | Walls use the support filament (0 = object's). Tines bond only in a filament that bonds to the part. The existing fins warning about a different support filament covers walls. | 1 |
| **Surface classification** | With supports off, the part's first layer over a wall is `stBottomBridge` (it hangs over a gap), as over support without interface. No change is needed. The hand test checks the ceiling quality between rows at 10 mm. | 1 |

### 2.4 Bake

`FinBake` already slices the plan to per-layer sections and builds them through `fin_mesh_layers` and
`fin_mesh` (FinMesh.hpp). Walls only add sections. PR 5 does four things:

- puts the wall sections into `FinBakeResult::slices` alongside the fins;
- keeps PartOfObject the default (tines fuse, gap of at least `FIN_BAKE_PART_MIN_GAP` 0.15 mm);
- gives a separate object its `layer_profile` (#1237 item 8);
- switches `support_fin_walls` off on the source along with `support_fins`.

**Caveat for the dialog.** The baked walls are model geometry with a gap under the ceiling. Another slicer
still sees the ceiling as an overhang and generates its own support there, unless the user turns support
off for that object. The dialog says so.

## 3. Settings

Three new keys, in the existing "Support fins" optgroup (Tab.cpp:4054), Advanced mode, defaults off or
none.

| Key | Type / default | Meaning |
|---|---|---|
| `support_fin_walls` | enum off / auto / full, **off** | Off: no walls. Auto: walls standing on the bed under the overhangs they can reach, with tines where a wall meets a sloped underside; whatever they do not hold is left to support (or reported bare). Full: also walls standing on the part, short walls near the bed and fill walls, so the part should not need support (PR 3). Phase 1 ships off / auto. Adding `full` later is a backward-compatible enum extension. |
| `support_fin_wall_spacing` | float mm, **10**, min 3, max 30 | Largest distance between neighbouring walls under an overhang. The ceiling bridges between them. |
| `support_fin_wall_cutouts` | enum none / diamond, **none** (PR 4) | Diamond windows through walls tall enough for them, roofs at 55 degrees or steeper, solid rails at foot and tip. |

**Reused, with no new meaning:**
- `support_fin_thickness`: wall thickness.
- `support_fin_gap`: beside and under, rounded up to whole object layers on top.
- `support_fin_tine_spacing`, `support_fin_tine_depth`, `support_fin_tine_base_rows`: the same tine
  rhythm as edge fins.
- `support_threshold_angle`: what counts as an overhang.
- The support filament, speed and flow.

The `support_fin_*` names follow the main doc's D2. #15839 has no wall keys, so no upstream meaning can
clash. Recheck #15839 and #17234 for new keys before PR 1 lands.

**Not added:**
- a separate walls-only gap;
- a tines-on-walls switch (D7);
- a plate-only switch (Auto is plate-only by definition);
- coverage or density sliders (spacing is the one dial, as upstream's M7b made `maxUnsupportedSpan` the
  user-facing dial).

Per-object overrides work through the object list, as for the other fin keys.

## 4. G-code identity rule

| Case | Required result |
|---|---|
| **Level 1: everything off** (`support_fins` off, `support_fin_walls` off) | Byte-identical to main on the standard gate set and `all`. From PR 1 on, the gate reports `CONFIG-ONLY` for the new keys in the config block; nothing else may differ. |
| **Level 2: fins on, walls off** | Identical to #1237's output on its fins, stabilizer and rib cases. The refactors (shared band slicer, `fin_footprints` with walls, the blocker helper, the emission pass) must be no-ops with walls off. Reuse #1237's cases: `u1_plate_fins`, `u1_pin_rib`, `x1c_pin_rib`, `u1_pin_rib_nt`, `u1_pin_stab`, `x1c_pin_stab_v2`, `u1_pinledge_rib_sup`, `u1_pinledge_rib_ind`, `u1_twopins_rib`, `u1_pin_rib_raft`. |
| **Feature on** | Expected diffs only, each explained in the PR body with support E before and after, as #1237's table does. |

The unit-level identity check is the same: support layers byte-identical with walls off
(`test_support_fins.cpp` pattern).

## 5. Phased PRs

All in `tests/fff_print`, tags `[SupportMaterial][Fins][FinWalls]`. Cases of 5 s or more are `[slow]`, and
the PR's edgebuild job uses `--full-tests`. Every float check uses `WithinAbs` or `WithinRel`, never
`Approx`.

| PR | Content | Size | Model / review |
|---|---|---|---|
| **0** (no code) | Owner validation print. Export upstream's ledge coupon or a 20 mm ledge from printfins.com in the owner's own browser (agents never run it). Slice it in EdgeSlicer with supports off, print it in PLA, and note removal, ceiling quality between walls and the tine bond on the sloped part. This sets the targets (spacing, gap). | owner 0.5 d | - |
| **1** | **Auto walls, plate-only.** `Support/FinWalls.{hpp,cpp}` with overhang detection, regions, rim and row placement, the shared band slicer (edge fins moved onto it unchanged), top gap and tip, end tines, held areas. Pre-support planning plus `append_fin_wall_blockers` at the five blocker sites, `displace` and `fin_footprints` extended, one emission pass. Raft refused, bare-area warning (new appended `PrintStateBase` ids `SlicingFinWallsBare`, `SlicingFinWallsLost`), by-object wording, export warning (`objects_with_live_fins`), `has_support_addons`, invalidation, Tab rows, keys `support_fin_walls` (off/auto) and `support_fin_wall_spacing`. | L, 7-9 d | Opus + Fable review (G-code heavy, touches 4 generators) |
| **2** | **Interplay hardening.** Tree and organic branches versus walls (collision feed into `TreeModelVolumes` if clean, else cut, count and warn). Independent support layer height and interface-next-to-wall cases. Edge fins and walls on one object. Painted downward fin spots become walls (gated on walls on). Performance (see risks): one `clip[]` per object shared by fins, ribs and walls, and one plan per slice instead of three (review nit PR1 (c) / PR3 (j)). | M, 4-5 d | Opus |
| **3** | **Full coverage.** The `full` enum value. Walls standing on the part (start one `support_fin_gap` above a top surface, whole layers). Short walls near the bed. Fill rows under everything Auto left bare. Small-hole exclusion (opening under 6 mm). The bare-area warning becomes "N mm2 could not be reached". | L, 5-7 d | Opus + Fable review |
| **4** | **Cutouts.** `support_fin_wall_cutouts` none/diamond in each wall's own (s, z) plane. Rails: 1.2 mm foot, 1.2 mm tip, 2 mm end posts, 1.6 mm webs, roofs at 55 degrees or steeper. Only walls with room for a 3 mm hole. Never on a tine layer's tine. | M, 2-3 d | Sonnet or Opus |
| **5** | **Bake.** Walls in `FinBakeResult` and `fin_mesh_layers`. Dialog row and the other-slicer support caveat. Source `support_fin_walls` switched off. Parity oracle and 3MF round trip. | M, 3-4 d | Sonnet or Opus |

**Total: 5 code PRs, about 21-28 engineer-days.**
- PR 1 is the critical path. PRs 4 and 5 can follow PR 1 in parallel with PR 2 and PR 3, on separate
  branches.
- The UI-thread bake preview nit (review PR2 (b)) becomes worse with walls. PR 5 moves `plan_fin_bake` into
  the job if the preview is slow on the hand-test part.

### 5.1 Unit tests (per PR)

**PR 1**
1. A level ledge (20 x 10 mm slab on a 10 mm post), Auto, supports off.
   - A rim plus rows, spacing at most `support_fin_wall_spacing`.
   - No wall section within the gap of the part on any layer.
   - Top gap: whole layers, checked with `WithinAbs` against layer height times n.
   - No tines on the level ceiling.
2. A 45 degree chamfered underside.
   - Rows run downhill.
   - Each row's uphill end takes tines on tine layers only: exactly one object layer each, reaching
     `tine_depth` into the section.
   - Tines never cross a vertical gap.
3. Variable layer height and a height range: tines on object `print_z` only; the gap follows the local
   layer.
4. Normal support on.
   - Held areas get no generated support.
   - Unheld overhang still gets support.
   - No support extrusion within gap + line of a wall.
   - One support layer per Z.
5. Tree and organic on: the same, plus the cut-branch count is reported.
6. Independent support layer height (0.2 object, 0.3 support): walls and support never print in the same
   XY on overlapping Z ranges (`[slow]`).
7. Blocker volume and painted blocker: walls removed or cut. Raft: refused and warned, support layers equal
   to raft-only.
8. Walls off with fins on: fin sections and support layers byte-identical to #1237 (the refactor guard).
9. Supports off: the bare-area warning when a part of the overhang is out of reach.

**PR 2**

10. Edge fins and walls on a tipped part: no overlap, both counted.
11. A painted downward fin spot.
    - With walls on, it becomes a wall.
    - With walls off, it is still reported unreachable, exactly as today.
12. Plan counted once per slice (a call counter in a test hook).

**PR 3**

13. A stepped part: a wall stands on the lower step one gap above it.
14. A 5 mm hole ceiling: no wall inside it.
15. Full leaves less bare area than Auto on the same part.

**PR 4**

16. Every layer's wall section is contained in the layer below's, grown by at most
    layer height / tan(55 degrees) (no bridging).
17. The rails are solid.
18. No cutout in walls under 3 mm of hole room.
19. No cutout where a tine attaches.

**PR 5**

20. Parity: the baked mesh re-sliced versus the live sections, within 2% of area per layer, with the tine
    layers preserved.
21. A 3MF round trip.
22. One undo snapshot.
23. Live walls are off after the bake.

### 5.2 G-code gate cases

Use the `gcode-gate` skill: the standard set and `all`, plus #1237's fins, rib and stabilizer cases (level
2). The new feature-on cases go in a `GATE_EXTRA` file, as #1237's did, and each is listed with support E
before and after:

| Case | What it checks |
|---|---|
| `u1_ledge_walls` | Auto, supports off: walls appear, and the rest of the G-code is unchanged in kind |
| `x1c_ledge_walls_sup` | Auto with normal support: support E drops under the held area |
| `u1_ledge_walls_tree` | Auto with organic tree support |
| `u1_ledge_walls_ind` | Auto with an independent support layer height |
| `u1_chamfer_walls` | tined walls under a 45 degree underside |
| `u1_tipped_fins_walls` | edge fins and walls together (PR 2) |
| `u1_ledge_walls_raft` | refused; must equal the raft-only output |
| `x1c_ledge_walls_byobj` | two objects printed by object |
| `u1_ledge_walls_full` | PR 3 |
| `u1_ledge_walls_cut` | PR 4 |

## 6. Risks

- **Removal.**
  - Walls inside concave pockets, or a rim that closes on itself, cannot be pulled out. Mitigations: rim
    pieces of at most 40 mm and 90 degrees with 1.5 mm breaks, the small-hole rule, no wall within 1 mm of
    a hole contour.
  - Fused tines on a visible face leave marks. Tines go only on sloped undersides, and their depth is the
    fin key.
  - Removal of walls under wide flat ceilings is unproven by us. Upstream marks most Full passes "not
    printed yet". PR 0 and the PR 1 hand test decide.
- **Tine bond.**
  - A tine bonds only when it is in the part's own layer and filament. The `tine_layers` rule guarantees
    the layer.
  - A support filament that differs from the part's (PETG on PLA) holds nothing. The existing fins warning
    covers it.
  - Tines into a 45 degree slope meet a thin edge of each part layer. The tine depth of 0.3 mm may be the
    whole bead. The hand test checks the hold.
- **Interaction with support.**
  - Planning before support changes the support step order. A mistake there breaks every support print, so
    the level 1 and level 2 identity gates are hard requirements.
  - The blocker expansion (`expand(..., SCALED_EPSILON)` in `slice_support_annotations`) must stay the same
    for held areas.
  - Tree branches cut by walls can leave floating pieces. Phase 1 warns; phase 2 routes around.
  - Our overhang detection is not the generator's, so a sliver between held area and support can end up
    with neither. The bare-area warning reports it, and the tests pin it.
- **Ceiling quality.** Between rows the part's first layer bridges up to the spacing. 10 mm is
  conservative for PLA and PETG; the default is a D-item. The coarse top gap on thick layers (0.28-0.32 mm)
  is documented, not fixed.
- **Performance.** `slice_fins` builds a `clip[]` for every layer, and the plan is sliced three times per
  object (review nits PR1 (c) and PR3 (j), skipped then: "measure first"). Walls multiply the bands by
  10-50 on a big part. PR 1 measures a 150 mm bracket, and PR 2 shares `clip[]` and one plan per slice.
  The target: walls add under 20% to the support step.
- **Preview and estimates.** These are free because walls are normal support extrusions. Arrange does not
  see the walls, but they lie inside the object's shadow apart from about 1 mm.

## 7. Owner decisions

- **D1. Scope.** Walls are a second switch in the Support fins group, sharing the fins' planner, slicer,
  emission and bake (not a separate feature or a support type). **Recommended: yes.**
- **D2. Setting shape.** `support_fin_walls` Off / Auto / Full, independent of `support_fins`, with three
  new keys in total (walls, spacing, cutouts) and the rest reused. **Recommended: yes.**
- **D3. Walls versus normal and tree support.**
  - (a) Walls win the overhangs they hold: they are planned before support, held areas become blockers for
    the generators, and support is displaced from the wall footprint.
  - (b) Walls only with supports off.
  - (c) Walls after support, cutting it back like fins, so support still forms under walls.

  **Recommended: (a).** (b) loses the "walls where they reach, support for the rest" use. (c) wastes the
  support and leaves pieces of it between walls.
- **D4. Auto and Full.** Keep upstream's meaning.
  - Auto: walls under the overhangs they can reach, tined on slopes, plain on level ceilings; the rest goes
    to support or is reported.
  - Full: also walls on the part, short walls and fill rows, so no support is needed.
  - **D4b (phase limit):** in phase 1 Auto stands only on the bed, and standing on the part comes with
    Full in PR 3.

  **Recommended: yes to both.**
- **D5. Wall spacing default.** 10 mm (upstream's unsupported span is 12 mm). **Recommended: 10 mm**,
  revisited after PR 0.
- **D6. Gap.** Reuse `support_fin_gap` beside and under, rounded up to whole object layers on top. The
  alternative is `support_top_z_distance`, which users tune for support, not fins. **Recommended: reuse the
  fin gap**, and the tooltip names the rounding.
- **D7. Tines on walls.** End tines only, where a wall meets the part sideways on its own layer. None on
  level ceilings. No on/off key; `support_fin_tine_depth` 0 makes them kiss. **Recommended: yes.** Flank
  tines along a wall are later.
- **D8. Painting.** A fin spot painted on a downward face asks for a wall (no new paint state), gated on
  walls on so edge-fin behaviour is unchanged. Support enforcers keep driving support only.
  **Recommended: yes.**
- **D9. Raft.** Refuse with a warning, as fins and ribs do. **Recommended: yes.**
- **D10. Cutouts.** None and diamond in v1, default none; lattice and honeycomb later. **Recommended: yes.**
- **D11. Wall top.** The top 1 mm narrows to one line, with no interface layers or interlock on walls in
  v1. **Recommended: yes.**
- **D12. Bake.** Walls bake with the fins, as part of the object by default. The dialog warns that other
  slicers add their own support under baked walls unless it is turned off. **Recommended: yes.**
- **D13. Tree branches crossing walls.** Phase 1 cuts them, counts them and warns (the fins rule). Phase 2
  tries collision-aware routing and keeps cut-and-warn if the `TreeModelVolumes` change is not clean.
  **Recommended: yes.**
- **D14. Order of work.** PR 0 owner print first. PR 1 starts only after #1237 merges. **Recommended:
  yes.**
- **D15. Models.** Opus for PR 1-3 with a Fable review on PR 1 and PR 3; Sonnet or Opus for PR 4-5.
  **Recommended: yes.**
- **D16. Credit.** A code comment and the release notes credit Slant3D and Support Fins (MIT). No comment
  goes on their repo or the upstream PRs. **Recommended: yes.**
