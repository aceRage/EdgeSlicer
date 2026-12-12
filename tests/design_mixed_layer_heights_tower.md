# Design: different layer heights per object with a prime tower (one nozzle size)

Date 2026-12-11. Plan only: no code, no build. Read against main d6d39a8ebc.
Line numbers are from that commit and will drift.

## Summary

- The check that refuses the plate is `Print::validate_wipe_tower_layering()` (Print.cpp 3243). It is a rule inherited from Bambu Studio / Orca, not a limit of our towers.
- Most of what the tower needs already exists and is already on main: `ToolOrdering` builds one merged Z list from every object, sizes each tower layer by the gap to the tower layer below, and joins a layer that is too thin onto the tower layer below (Orca #17204, built for Precise Z). Both towers and the G-code export already consume that.
- The mixed-nozzle path (AdaptiveLayerMerge, slab tower) is not reusable for this: it assumes one shared fine grid, with coarse nozzles stacking whole multiples of it. 0.12 and 0.20 are two grids.
- Proposed: on a plate whose objects have different layer heights, the tower follows the finest object's grid; a layer of another object that falls between two tower layers prints its tool changes on the tower layer below (the existing join). Single-height plates never enter the new code.
- Main cost: more tool changes (no sharing between objects off the common Zs) and a deeper tower (up to one purge per distinct layer height in a tower layer).

## 1. How it works today

### 1.1 The check

`Print::validate_wipe_tower_layering()` (Print.cpp 3243-3318), called from `validate()` (4037) when the tower is certain before slicing, and from `_make_wipe_tower()` (9352) when only supports could change filament. It needs two or more objects. Against the first object, each other object must have:

| Rule | Code | Error |
| --- | --- | --- |
| same `first_print_layer_height` and `layer_height` | 3264 | "The prime tower requires that all objects have the same layer heights." (jumps to `initial_layer_print_height`) |
| same number of raft layers | 3267 | "...printed over the same number of raft layers." |
| `equal_layering()` (Slicing.hpp 118): raft layer heights, `layer_height`, first layer heights, bridging first layer | 3279 | "...sliced with the same layer heights." |
| if any object has a variable layer height profile: identical profiles | 3290-3315 | "...the same variable layer height." |

Notes:
- `initial_layer_print_height` is a plate-wide key (PrintConfig.hpp 3095, read as `print_config.` in Slicing.cpp 76). Objects can only differ in first layer height when it is 0 or less (then each object uses its own layer height), or through rafts. So the first-layer half of rule 1 is nearly always met, and the error really means "layer_height differs".
- The `adaptive_layer_height` refusal (4021) and the "support has the same layer height" refusal (4189) are inside `#if 0`. Support layers off the object grid (independent support layer height, tree supports) already reach the tower today.
- Per-object prime towers skip the check (9351: `plate_tower &&`). Today that is the only way to print mixed heights with a tower.
- I found no second gate in the GUI (ConfigManipulation, Tab, Plater, GLCanvas3D only toggle `enable_prime_tower`).
- Bambu Studio has the same rule (its Print.cpp 1586-1652). There is no upstream implementation to port.

### 1.2 What the tower needs in sync

| Item | Where it comes from | State for mixed heights |
| --- | --- | --- |
| Layer Z list | `ToolOrdering::ToolOrdering(const Print&)` (ToolOrdering.cpp 590-607): every object and support layer Z, merged within EPSILON by `initialize_layers()` (832) | Already a merged list of all objects. |
| Tool changes per Z | `collect_extruders()` per object, then `reorder_extruders()`; `LayerTools::extruders` | Already per merged Z. An object with no layer at a Z adds nothing there. |
| Which Zs get a tower layer | `fill_wipe_tower_partitions()` (1348): partitions propagate downwards; `has_wipe_tower` for every object layer below the tower top (1371) | Every merged Z below the tower top becomes a tower layer. |
| Tower layer height | 1452-1487: `wipe_tower_layer_height = print_z - last tower Z`; a printing layer closer than the printer's `min_layer_height` to the tower layer below joins it (`wipe_tower_print_z != print_z`, `wipe_tower_layer_ends`) | Gap-based already. The join threshold is tuned for Precise Z slivers, not for two grids. |
| Tower plan | `_make_wipe_tower()` passes `wipe_tower_print_z` / `wipe_tower_layer_height` to `plan_toolchange()` (Print.cpp 9628, 9902). Both towers add a change to the open plan layer when Z repeats (WipeTower.cpp 4246, 4270) and size the purge rows from that layer's height | Variable heights and several layers' changes in one tower layer work today (variable layer height, raft gap, Precise Z). |
| Extrusion width | fixed per tool (structure width, per-tool width on mixed nozzles); only the flow follows the height | No change needed. |
| Export | `GCode.cpp` 6575: `join_layer()` or `next_layer()`; a joined layer descends to `joined_tower_z()` (1314, 2678); the tower layer's wall and fill ride on the last change (10778) | Type 1 and Type 2 both handle joins. |
| Sparse layers | a layer with no change still gets wall and fill; `wipe_tower_sparse_layers_combination` (Orca #15841) folds runs of them; `wipe_tower_no_sparse_layers` compacts the tower Z | Combination works on the plan, so it should carry over. Compaction has its own Z bookkeeping (see 4). |
| First layer | first `LayerTools` is the tower's first layer | Unchanged while first layer heights stay equal. |
| Wiping into objects/infill/support | ToolOrdering.cpp 2900, 2956, 3055: `get_layer_at_printz()`, null is skipped | Safe: an object with no layer at that Z just takes no wipe. |

Existing tests of the join: `tests/fff_print/test_wipe_tower.cpp` 1473-1636 (both towers, smooth timelapse included) and `test_mixed_sublayer_slice.cpp` 857.

## 2. What the mixed-nozzle path does, and what is reusable

- Objects: `PrintObject::compute_adaptive_merge_groups()` (PrintObject.cpp ~7378) cuts every object on the plate's one base layer height and merges N consecutive base layers into a slab for the coarser nozzle (`build_adaptive_layer_ladder`, integer `band_size`).
- Tower: `wipe_tower.set_multi_diameter_print(base, ladders)` (Print.cpp 9490) and `WipeTower::plan_tower_ladder()` (WipeTower.cpp 5001) regroup the plan's base layers into slabs per nozzle. Type 1 only, and only on a rack printer or a plate with a bed slab.
- Both rest on one base grid: AdaptiveLayerMerge.hpp 215 says the tower "only requires one base layer grid", and the layering check still runs on mixed-nozzle plates.

So the owner's observation is half right. The tower does print layers of different heights, but they are whole multiples of one grid. 0.12 and 0.20 only meet every 0.60 mm. `plan_tower_ladder()` cannot be reused as it is.

Reusable as they are:
- the merged Z list and per-Z tool order (`ToolOrdering`);
- gap-based tower layer heights and the join (`fill_wipe_tower_partitions`, Orca #17204);
- both towers' plan and export for joined layers and for layers of varying height;
- `WipeTower::filament_can_print_height()` / `adaptive_layer_height_range_for_nozzle()` for the nozzle's printable window (cap and floor);
- the test helpers in `test_wipe_tower.cpp` (`slice_precise_z_objects`, `tower_extrusion_z`, `count_joined_layers`).

## 3. Proposed approach

### 3.1 Rule

On a plate tower whose objects do not share one layer height ("mixed layering"):

1. Objects print only at their own Zs. Tool changes happen only at a Z where some object has a layer. This is what `ToolOrdering` does now.
2. **The tower follows the finest grid.** A merged layer starts a new tower layer when its gap to the last tower layer is at least T, where T is the finest object layer height on the plate (less a small epsilon). Otherwise it joins the tower layer below: its tool changes are purged beside the others on that layer, at that layer's Z and height.
3. **Floor.** A gap below the printer's `min_layer_height` always joins (today's rule, kept).
4. **Cap.** A layer does not join when the next tower layer would then be thicker than the nozzle's maximum layer height. The floor wins over the cap, so the worst overshoot is under `min_layer_height`. In the simulations below the cap never fires for fixed heights; it matters for variable profiles.
5. Tower layer height is still the gap to the last tower layer. No change to widths.

A joined change is safe: the nozzle goes down by less than one fine layer to a tower layer that is already under the current Z, which is what Precise Z plates do today. A tower layer can never be above the current Z, so "wait and print one thick tower layer later" is not possible for a layer that changes tools.

### 3.2 Simulation

Replay of the 1452-1487 loop (script in the session scratchpad, 6 mm tall objects, first layer 0.2, one purge per object layer, first layer left out). "Worst load" is purges per mm of tower layer height in the worst layer; tower depth is proportional to it.

| Plate | Rule | Merged Zs | Tower layers | Joined | Tower layer height min / max | Worst load |
| --- | --- | --- | --- | --- | --- | --- |
| 0.12 + 0.20 | today (T = 0.08) | 69 | 49 | 20 | 0.08 / 0.16 | 25.0 |
| 0.12 + 0.20 | T = finest | 69 | 49 | 20 | 0.12 / 0.12 | 16.7 |
| 0.20 + 0.28 | today | 46 | 38 | 8 | 0.08 / 0.24 | 12.5 |
| 0.20 + 0.28 | T = finest | 46 | 30 | 16 | 0.20 / 0.20 | 10.0 |
| 0.12 + 0.15 + 0.28 | today | 92 | 49 | 43 | 0.08 / 0.16 | 37.5 |
| 0.12 + 0.15 + 0.28 | T = finest | 92 | 49 | 43 | 0.12 / 0.12 | 25.0 |
| 0.16 + 0.20 | today | 59 | 44 | 15 | 0.08 / 0.20 | 16.7 |
| 0.16 + 0.20 | T = finest | 59 | 37 | 22 | 0.16 / 0.16 | 12.5 |
| 0.12 (2 mm tall) + 0.20 | T = finest | 42 | 36 | 6 | 0.12 / 0.20 | 16.7 |
| 0.08 + 0.28 | either | 83 | 73 | 10 | 0.08 / 0.08 | 25.0 |
| 0.10 + 0.20 (whole multiple) | either | 59 | 59 | 0 | 0.10 / 0.10 | 20.0 |
| 0.20 + 0.20 (control) | either | 30 | 30 | 0 | 0.20 / 0.20 | 10.0 |

Reading it:
- Simply deleting the check (rule "today") already slices, with no tower layer under 0.08, but it makes 0.08 mm tower layers that hold two purges. That is the deepest tower.
- T = finest gives a regular tower on the fine grid in every case, and the lowest load. Above a short fine object, the tower goes back to the coarse object's grid by itself.
- A whole-multiple pair (0.10 + 0.20) needs no join at all: every coarse layer lands on a fine layer and shares its tool changes there. This is the case closest to the mixed-nozzle tower, and it works with the check removed and nothing else.
- A tower layer holds at most one object layer per distinct layer height. Reference points: both objects at 0.12 score 16.7 in this count (but they would share one purge per layer, so really 8.3); both at 0.20 score 10.0 (really 5.0). So expect a tower about 2 times as deep as the same plate at the fine height, and about 3.3 times the coarse-height plate, for two heights.

### 3.3 The cases asked about

- **Heights that meet (0.12 / 0.20, every 0.60 mm).** Tower on the 0.12 grid. With a 0.20 first layer the fine object's layers are at 0.32, 0.44, 0.56, 0.68, 0.80 and the coarse one's at 0.40, 0.60, 0.80. The coarse layers at 0.40 and 0.60 join the tower layers at 0.32 and 0.56; at 0.80 both share a layer.
- **Unrelated heights (0.12 / 0.15 / 0.28).** Same rule, nothing special: the tower is on the 0.12 grid, the others join.
- **Thin gaps (0.04 between the 0.12 and 0.16 grid points).** Always joined. No tower layer is thinner than the finest object layer, and never below `min_layer_height`.
- **Variable / adaptive layer height.** The rule works on any sorted Z list. T becomes local: the thinnest object layer that spans the Z in question (an object that has ended does not count), floored at `min_layer_height`. The cap rule is needed here. Phase 3, after the fixed-height case has been printed.
- **First layer.** Keep requiring equal `first_print_layer_height` (true unless `initial_layer_print_height` is 0). All objects then share the first tower layer, and first-layer speed, flow and brim are untouched. The mixed-nozzle bed slab is a separate path and stays as it is.
- **Tower top / final purge.** `tower_object` is `m_objects.front()` (Print.cpp 9237) and its `layer_height` sets the Type 2 final purge layer (10021) and the lift above a full top layer (9782). On a mixed plate use the last tower layer's height instead.

### 3.4 Where the code goes

1. `Print::validate_wipe_tower_layering()`: split into "layer heights differ" and the rest. Heights may differ when the plate qualifies (3.5); every other rule stays.
2. `Print`: one predicate, `wipe_tower_mixed_layering()`, true only when the old check would have failed on `layer_height` alone. All new behaviour hangs on it.
3. `ToolOrdering::fill_wipe_tower_partitions()`: when the predicate is true, use T and the cap in the join loop instead of `min_layer_height`. About 20 lines. Nothing else in ToolOrdering changes. The function is also called by the per-object constructor (ToolOrdering.cpp 546), which serves per-object towers and by-object blocks; mixed-height plates already slice there today. Only the plate-wide constructor (573) passes the flag, so those plates keep their G-code.
4. `Print::wipe_tower_data()` / `estimate_wipe_tower_footprint()`: they size the tower from the smallest object layer height (9170-9179), which matches the fine grid, but count one set of changes per layer. On a mixed plate count one set per distinct layer height, or the pre-slice box (arrange, clamp, collision check) is too small.
5. Final purge layer height (3.3).
6. Not touched: WipeTower.cpp, WipeTower2.cpp, the export. If a tower bug shows up there it is a bug in the existing join and is fixed where it lives.

### 3.5 Plates that keep the old error in v1

Each is an owner decision below. Proposed to keep refusing, with a message that names the reason:
- mixed nozzle diameters (AdaptiveLayerMerge needs one base grid);
- rafts on any object (first object layers start at different heights; untested);
- `wipe_tower_no_sparse_layers` (compacted tower Z is tracked separately from joins: GCode.cpp 2649-2679);
- Local-Z / mixed colour sublayer plans on the plate;
- different first layer heights;
- variable layer height profiles that differ (until phase 3);
- "By object" print sequence with a plate tower (not read, see 4).

## 4. Risks

| Risk | Assessment |
| --- | --- |
| G-code identity on single-height plates | By construction: all new behaviour is behind the predicate, which is false whenever today's check passes, and only the plate-wide `ToolOrdering` reads it. A plate that passed the check before can never take the new path. Plates that never ran the check (per-object towers, which already allow mixed heights) use the per-object constructor and are left alone; a gate case holds that. |
| Tower depth and footprint | The main cost. Up to one purge per distinct layer height in each tower layer: about 2 times the depth for two heights, 3 times for three. The estimate must follow or the real tower outgrows the box it was placed and checked with. Warn when the tower exceeds 20% of the bed (the tower-only-flush warning). |
| Purge volume and time | Tool changes are no longer shared between objects except on common Zs. 0.12 + 0.20, two colours each: 7 changes per 0.6 mm instead of 5 (all 0.12) or 3 (all 0.20). Not avoidable; say so in the tooltip or a slicing note. Time and filament estimates come from the real G-code, so they stay right; the pre-slice flush estimate uses real `LayerTools`, so it follows too. |
| Tower stability | Tower layers are regular (fine grid), not slivers. A fine-grid tower is no weaker than the same tower on an all-fine plate. Rib wall and brim are unchanged. |
| Thick tower layer after a join | Bounded by the cap. Fixed heights never reach it (table). |
| Type 1 (Bambu) vs Type 2 | Both already print joined changes (tests 1473-1636). Type 1 prints a joined layer's changes at `joined_tower_z()` (GCode.cpp 2678-2679); Type 2 always prints at the planned tower Z (2658). Type 2 material blocks and rib squaring size from the plan, so they see the deeper layers. Needs a print on each. |
| Flush into the tower (tower-only flush, purge modes) | Volumes are per change; more changes in a layer means more depth, already covered by the plan. The silent under-purge guard in `tool_change_new` is unchanged. Gate case needed. |
| "By object" | Per-object towers skip the check and use the per-object ordering: no change. A plate tower with "By object" is different: the old by-object refusal (Print.cpp 4014) is inside `#if 0`, and the layering check has no print-sequence condition, so today this check is what stops mixed heights there. I did not read how the export uses the plate tower in that mode. Keep it refused in v1 (D13). |
| Joins become common | Joins go from rare (Precise Z slivers) to 30-45% of the merged layers. Two export branches key on a join: `next_layer()` vs `join_layer()` (GCode.cpp 6575, 6712) and `set_is_first_print(true)` being skipped for a joined layer (10272), which is the smooth-timelapse first tower visit. Both are tested for single joins (1473-1636), not for long runs with several filaments. PR 1 tests 4 and 5 cover it. |
| Supports and rafts | Supports already put off-grid Zs through the same code. Rafts: kept refused in v1. An object whose support filament differs adds its own changes on its own grid, same rule. |
| Bambu firmware | Plates with mixed heights and no tower already print on Bambu printers (same merged layer list, layer count, M73 L). The only new thing is purging less than one layer below the current Z, which Precise Z plates already do. Low. Not printed yet on an H2D/H2C (nozzle-change run-in at a joined Z) or with the tower-only flush on an X1C. |
| Timelapse | Traditional: one photo per merged layer, as without a tower. Smooth: needs a tower visit on every layer; the join has a test for it (1622), but a joined layer with no tool change has nothing to print on the tower. Keep smooth timelapse refused on mixed plates until checked. |
| Preview legend | Tower layer heights 0.12 beside 0.20 objects is normal variable-height display. No change. |
| Stale 3MF expectations | None: no new keys unless D2 adds an opt-out. |

## 5. PR plan

All G-code PRs use the gcode-gate skill; tower builds per the tower rule (`--builder auto`).

| PR | Content | Size | Gate |
| --- | --- | --- | --- |
| 1 | Predicate + relaxed check (fixed heights only, v1 exclusions kept) + T/cap rule in `fill_wipe_tower_partitions` + final purge height. ToolOrdering unit tests. | ~1.5 days, Opus | Standard set identical, plus `mlh_objtowers` identical. The `mlh_*` plate-tower cases fail validation on the baseline, which gate.sh reports as FAILED: slice them with the candidate only in PR 1, report their layer tables as new output, and put them in the identity gate after the baseline refresh that follows the merge. |
| 2 | Estimate: `wipe_tower_data()` / `estimate_wipe_tower_footprint()` count one change set per distinct layer height; large-tower warning; slicing note about extra tool changes. | ~1 day | Standard set identical (estimate only moves on mixed plates). |
| 3 | Variable layer height: local T, cap rule live, drop the "same variable layer height" refusal for a plate tower. | ~1.5 days | Standard set identical + a variable-profile project case. |
| 4 | Lift exclusions the owner wants, one per PR: rafts, no-sparse-layers, smooth timelapse, Local-Z. | 0.5-1 day each | Each with its own case. |

Fable review before the hand test of PR 1 (G-code heavy). Owner print after PR 2: 0.12 + 0.20 two-colour pair on the X1C (Type 1) and on the U1 (Type 2).

### Tests (Catch2 v2, `tests/fff_print`)

New file `test_mixed_layer_height_tower.cpp`, reusing the helpers of `test_wipe_tower.cpp` 1400-1470 with a per-object `layer_height` (set on `ModelObject::config`), each for `type1` and `type2`:

1. 0.12 + 0.20 validates and slices; before the change the same plate returns the old error (kept as a test of the v1 exclusions).
2. Tower layer Zs are exactly the 0.12 grid while the fine object lasts: every non-joined `has_wipe_tower` layer has `wipe_tower_layer_height` 0.12.
3. Every joined layer has `print_z - wipe_tower_print_z` under the finest height, and tower extrusion Zs in the G-code are all tower layer Zs (`tower_extrusion_z`).
4. Tool changes in the G-code equal the tool changes planned (no "unexpected toolchange", no overrun) for 2, 3 and 4 filaments.
5. 0.12 + 0.15 + 0.28: no tower layer under 0.12 or over the nozzle maximum.
6. Fine object 2 mm tall, coarse 6 mm: above 2 mm the tower layers are 0.20.
7. Control: 0.20 + 0.20 gives the same `LayerTools` tower fields as before (compare `wipe_tower_print_z`, `wipe_tower_layer_height`, `wipe_tower_layer_ends` for a plate with and without the predicate forced).
8. Each v1 exclusion still returns an error (mixed nozzle sizes, raft, no sparse layers, smooth timelapse, Local-Z).
9. Estimate (PR 2): the pre-slice footprint is not smaller than the generated tower's depth for the mixed cases.
10. PR 3: two objects with different variable profiles; no tower layer under `min_layer_height` or over the cap.

Tag the 3 and 4 filament G-code cases `[slow]` if they take 5 s or more. Per `tests/CLAUDE.md`: compare heights with `REQUIRE_THAT(..., WithinAbs(...))` (no `Approx`), one condition per assertion, `DYNAMIC_SECTION` or `GENERATE` for the tower type loop.

### Gate cases to add

The standard set must stay IDENTICAL. Mixed cases need per-object layer heights, which the CLI gate takes as a project: `name|@project|path.3mf|plate|--args` in a `GATE_EXTRA` file. To check in PR 1: whether small fixture projects can be saved by the test copy through the MCP tools, or whether the CLI needs a per-object layer height option (house rule: add the missing CLI option rather than skip the case).

| Case | Plate |
| --- | --- |
| `mlh_x1c_012_020` | X1C, two cubes, 2 colours each, 0.12 + 0.20 (Type 1) |
| `mlh_u1_012_020` | U1, same (Type 2, material blocks on) |
| `mlh_h2d_012_020` | H2D, two nozzles of one size, 0.12 + 0.20 |
| `mlh_voron_3h` | Voron, 0.12 + 0.15 + 0.28 |
| `mlh_x1c_support` | X1C, 0.12 + 0.20, one object with supports on another filament |
| `mlh_x1c_towerflush` | X1C, 0.12 + 0.20 with flush into the prime tower |
| `mlh_x1c_same` | the same project with both objects at 0.20: must equal main |
| `mlh_objtowers` | X1C, 0.12 + 0.20, by object with per-object prime towers: slices on main today, must stay IDENTICAL |

## 6. Decisions for the owner

| # | Decision | Recommendation |
| --- | --- | --- |
| D1 | Tower layering rule on a mixed plate | Tower follows the finest object's grid; other objects' in-between layers purge on the tower layer below (T = finest height, floor = printer minimum, cap = nozzle maximum). |
| D2 | Opt-in setting or always on | Always on, no new key: it replaces an error, and plates that sliced before are untouched. |
| D3 | Tell the user about the cost | Yes: a slicing note on mixed plates ("objects with different layer heights do not share tool changes: more purging, larger tower"), and the existing over-20%-of-bed tower warning. |
| D4 | Mixed nozzle sizes together with mixed object heights | Keep refusing in this line. AdaptiveLayerMerge needs one base grid; combining them is a separate design. |
| D5 | Different first layer heights (only possible with `initial_layer_print_height` 0) | Keep refusing. Nearly never met in practice. |
| D6 | Rafts on a mixed plate | Refuse in v1, lift in PR 4 if wanted. |
| D7 | "No sparse layers" on a mixed plate | Refuse in v1 (separate Z bookkeeping); lift in PR 4 after its own test. |
| D8 | Smooth timelapse on a mixed plate | Refuse in v1; traditional timelapse allowed. Lift in PR 4 after a check of joined layers without a tool change. |
| D9 | Local-Z / mixed colour sublayer on a mixed plate | Refuse in v1; lift in PR 4. |
| D10 | Variable / adaptive layer height that differs between objects | Yes, as PR 3, after the owner has printed the fixed-height case. |
| D11 | Hand tests | One print after PR 2 on the X1C (Type 1) and one on the U1 (Type 2): 0.12 + 0.20, two colours each. H2D/H2C print optional. |
| D12 | A smarter tower ladder later (choose tower layers to minimise depth from the real purge volumes) | Not now. The fine-grid rule is within one purge per extra height of the best possible; revisit only if towers come out too large. |
| D13 | "By object" with a plate tower and mixed heights | Keep refusing in v1; per-object towers are the supported way there. Revisit after the export path is read. |

## Not verified

- No build, no slice. The table is a replay of the join loop in a script, not slicer output.
- That deleting the layer-height check alone slices cleanly on both towers is inferred from the code and from the Precise Z tests, not run.
- How gate fixture projects with per-object layer heights get made (MCP save or a new CLI option).
- "By object" with a plate tower: the export path was not read.
- Type 2 material blocks, rib squaring, the H2D/H2C nozzle-change run-in and the tower-only flush were not read line by line for joined layers that hold several objects' changes.

## Appendix: the simulation script

Python, no dependencies. `T` is the join threshold, `cap` the nozzle maximum.

```python
EPS = 1e-4

def grid(first, h, top):
    zs, z = [], first
    while z <= top + 1e-9:
        zs.append(round(z, 6)); z += h
    return zs

def union(objs):
    ev = {}
    for i, zs in enumerate(objs):
        for z in zs:
            ev.setdefault(round(z, 4), []).append(i)
    return sorted(ev.items())

def replay(ev, T, cap=None):
    # ToolOrdering.cpp 1452-1487: join when the gap from the last tower Z is under T.
    layers, last = [], 0.0          # [top_z, height, purges]
    for idx, (z, who) in enumerate(ev):
        gap = z - last
        join = bool(layers) and gap + EPS < T
        if join and cap is not None and idx + 1 < len(ev) and ev[idx + 1][0] - last > cap + EPS:
            join = False
        if join:
            layers[-1][2] += len(who)
        else:
            layers.append([z, gap, len(who)]); last = z
    return layers

objs = [grid(0.2, 0.12, 6), grid(0.2, 0.20, 6)]
finest = 0.12
for T, cap in ((0.08, None), (finest - 2 * EPS, 0.28)):
    L = replay(union(objs), T, cap)[1:]
    print(T, len(L), min(l[1] for l in L), max(l[1] for l in L), max(l[2] / l[1] for l in L))
```
