# Type 2 prime tower: material-category blocks (design, 2026-11-30)

Design only. No code, builds or commits came with this note. Line numbers are for main at f795f8c8d7.

## Summary

- **Upstream has no blocks.** WipeTower2 (the Orca "Type 2" tower) knows nothing about adhesiveness categories, on main or on `orcaupstream/main`. A grep for `categor|adhesiv` in both copies of WipeTower2.cpp/.hpp finds nothing, so this would be an Edge-only feature.
- **Where the purges land today.** Type 2 stacks each tool change's box (the outgoing filament's ram, then the incoming filament's wipe) front to back in tool-change order, starting at local y = 0 on every layer:
  - stacking: WipeTower2.cpp:1995-1997, 2022, 2067
  - 180° turn every layer: :3819
  - re-centring of a shallower layer with `m_y_shift`: :3821-3822

  A PETG purge therefore lands on whatever lay at that Y on the layer below, often PLA. This is the bonding failure the owner wants removed.
- **Recommendation.** Add an opt-in process key, `wipe_tower_material_blocks` (default **off**, Type 2 only). When it is on and the tower's tool changes touch more than one adhesiveness category, the tower is divided into fixed **bands across its depth**, one per category, in the same bed position on every printed layer.
  - Each filament purges into its own category's band.
  - The outgoing filament's ram goes into the outgoing filament's band.
  - Each band's leftover on a layer is filled by a filament of the same category while one is loaded.
  - Type 1's blocks are bands across the depth too (start_depth along Y, full width: WipeTower.hpp:580-608, WipeTower.cpp:4503-4515). The layout is the same idea, not columns against bands.
- **Identity.** With the key off, with one category, or on a Local-Z / mixed-colour-sublayer layer plan (v1 falls back there), the generator runs today's code path untouched. G-code is byte-identical except for the new key in the config block (CONFIG-ONLY).
- **Code reuse.** Reuse `WipeTower::adhesiveness_category()` (WipeTower.cpp:1553-1599) and `WipeTower::estimate_tower_blocks_depth()` (:1601-1679). Do not reuse Type 1's block generator. It is entangled with nozzle-change ramming, contact layer types and the PR-C merged-slab ladder (:4339-4499, 4845-6076), and changing it would put every Bambu tower at risk.
- **Cost.** The purge area grows:
  - two filaments of two categories: about **2x** (each band must hold a whole purge, where today one purge per layer is shared);
  - four filaments, 2+2: about +33%;
  - more than that on SEMM with large rams.

  On a rib tower (the U1 default), which is square, that is about 1.4x per side. The estimate and the footprint have to follow.
- **Phases:**
  - PR 1, core with the rib wall and wall gaps (the U1 defaults): about 6 engineer-days, Opus.
  - PR 2, sparse modes, per-object copies and the final purge: about 1.5 days, Opus.
  - PR 3, GUI and tooltip polish: about 0.5 day, Sonnet.

  Fable reviews PR 1 and PR 2. Owner test prints on the U1 (PLA+PETG, PLA+TPU).

## 1. What exists today

### 1.1 The Type 2 planner and generator (WipeTower2.cpp)

**Planning a tool change** (`plan_toolchange`, :3259-3301):
- Depth reserved = `ramming_depth` (the old tool's ram rows) + `wiping_depth` (the new tool's purge rows).
- The first wipe line rides on the last, partly used ram row (`first_wipe_line`, :3289-3293). It is 0 when there is no ram.
- Ram volume:
  - SEMM: `0.25 * sum(ramming_speed)`.
  - Multi-tool: `filament_multitool_ramming_volume` (:3281-3283).
  - A ram happens when `(m_semm && enable_filament_ramming) || multitool_ramming` (WipeTower2.hpp:391, WipeTower2.cpp:2269).

**Purge volume** (Print.cpp:9153-9180):
- Every tool change purges `prime_volume`.
- SEMM with `purge_in_prime_tower`: the flush matrix value × `flush_multiplier`, less what purge-into-infill/objects absorbs (:9159-9174).
- The matrix is folded per nozzle: `fold_flush_volumes_matrix`, WipeTower2.cpp:3184.

**Layer depth** (`plan_tower`, :3396-3416):
- A layer's depth is `max(own planned depth, depth of the layer above)`.
- Lower layers take the upper depth when within 2 × perimeter width.
- `m_wipe_tower_depth` is the maximum.

**Generating a layer** (`generate`, :3710-3865):
- Optionally combines sparse layers (Orca #15841, :3720-3745).
- A rib wall squares the width and **re-plans every tool change** at the new width, then `plan_tower()` runs again (:3749-3772).
- The cone and rib lengths are set, then the rib offset, interfaces and wall-gap points.
- Per layer:
  - the turn flips by 180° (:3819);
  - `m_y_shift` centres a shallower layer (:3821);
  - Local-Z tool changes are emitted first (:3827-3828);
  - then the nominal ones, with `finish_layer()` merged after the first tool change to a non-soluble, non-support filament (:3824-3852, rule at :3473-3488).

**Placing a box** (`emit_planned_tool_change`, :1974-2102):
- The cleaning box runs from `m_depth_traversed` to `+required_depth`. The ram starts at `m_depth_traversed + y_step/2` (:2259).
- The sequence is: unload / ram → `toolchange_Change` (Tn, waits for temperature, the wait-for-temp park beside the tower at :2492) → `toolchange_Load` (SEMM load moves along the current row, :2628-2652) → step one line → `toolchange_Wipe` (:2655-2879).
- `m_depth_traversed += required_depth` (:2067).

**Filling the rest** (`finish_layer`, :2881-3090):
- One contiguous region: from `toolchanges_depth()` to `layer.depth` (:2901-2905).
- It is sparse, or solid on the first layer or below a soluble change on the next layer (:2934-2935).
- Then the outer wall (rectangle / rib :2982-2985, cone :2974-2980), the brim and its chamfer (:2988-3070).
- All of it is printed by the one "shell" filament.

**Wall gaps and stagger** (`get_all_wall_skip_points`, :3551-3605):
- Positions come from cumulative `process_depth` over the layer's tool changes (:3577-3587).
- A gap is carried to the layers below through the 180° turn and `y_shift` (:3561-3600).

**Other pieces:**
- **Local-Z:** Local-Z tool changes stack in front of the nominal ones (`cumulative_toolchange_depth_before`, :3501-3519). Reserve slots go after `toolchanges_depth()` (:3908).
- **Copies:** the copy constructor and assignment (`copy_assign_from`, :1654) feed the drop/stay tower copies for the final purge (Print.cpp:9278-9279).
- **Dead code:** `save_on_last_wipe()` (:3426) has no callers. Leave it alone.

### 1.2 The Type 1 block planner (WipeTower.cpp, ported in #1052)

**Building the blocks** (`generate_wipe_tower_blocks`, :4339-4499):
- Each layer adds its tool changes' depth to the new filament's block.
- With a nozzle-change ram, the ram depth goes to the **old** filament's block (:4347-4353).
- Blocks are created in the order their categories first appear (deterministic, :4364-4387).
- A block is as deep on a layer as on any layer above it (:4389-4397).
- Layer types (:4410-4483):
  - Contact: the category starts or stops on the tower;
  - Contact_UP: the layer above a contact;
  - Solid: below a change within 4 layers.

**Stacking** (`update_all_layer_depth`, :4503-4530): blocks stack from one perimeter width with fixed `start_depth`. Only a single-block tower is re-centred (`layer_y_shifts`, :4249-4261).

**Other parts:**
- **Fill** (`finish_block` / `finish_block_solid`, :3814, :3953): each block's rest is filled by a filament of its own category when one is loaded (`get_block_fill_filament`, :4773).
- **Categories** (`adhesiveness_category`, :1553-1599): the configured `filament_adhesiveness_category`, or else Bambu's value by `filament_type`:
  - PLA 100, ABS/ASA 200, PETG/PCTG 300, PA/PPA 400, PC 500, TPU/TPE 600, PVA 704, BVOH 797, HIPS 798, PET-CF 800, PPS 801, PE 901, PP 902;
  - supports 701-706;
  - **0 for unknown types**.
- **Estimate** (`estimate_tower_blocks_depth`, :1601-1679): a per-category sum. It knows that a category holding every filament never sees its smallest purge on its worst layer.

### 1.3 Config, GUI, estimate

**Config keys:**
- `filament_adhesiveness_category` (PrintConfig.cpp:3967-3975): coInts, default 0, **comDevelop**. Its tooltip says only the Bambu tower uses it. Changing it already invalidates the tower (Print.cpp:1203).
- `wipe_tower_type` (PrintConfig.cpp:8780-8794): default **Type2**. Bambu Lab printers are always Type 1 (`Print::wipe_tower_type`, Print.cpp:7903-7910).
- `enable_filament_ramming` (:8801): default true.

**GUI** (ConfigManipulation.cpp):
- `supports_wipe_tower_2` (:1258-1259) gates the Type-2-only rows (:1296-1297, cone / extra spacing / bridging / extra flow).
- The Type-1-only rows are at :1299-1301.

**Tab.cpp:**
- the Prime tower group: :4060-4135;
- `filament_adhesiveness_category` on the filament Basic information page: :6489.

**Estimate** (WipeTowerEstimate.cpp): Type 2 is volume-only.
- `prime_volume × (N-1)`, or the SEMM flush estimate (:157-169).
- Rectangle: `volume / (h × width) × spacing`, clamped to the stability minimum (:270-275).
- Rib: square of the volume (:257-261).
- Per-category purges are built only for Type 1 (:175-210).

**Consumers of the estimate:**
- PartPlate (arrange / preview / collision): PartPlate.cpp:1878-1929;
- GLCanvas3D: :4890;
- Print::validate: Print.cpp:8258, 8542.

### 1.4 Who runs Type 2 (profiles, text only)

**Every non-Bambu printer** runs Type 2 (the key's default). Only Prusa's MMU3 machines name it explicitly (`Prusa/machine/fdm_machine_common_mk4_mmu3.json`, `Prusa CORE One MMU3 0.4 nozzle.json`).

**By printer class:**
- **Toolchangers / independent heads (non-SEMM):**
  - Snapmaker U1: `fdm_U1.json` has `single_extruder_multi_material: 0`, `enable_filament_ramming: 0`; the U1 processes use `wipe_tower_wall_type: rib`.
  - Prusa XL and CORE One INDX.
  - FELIX, Ratrig IDEX, Z-Bolt, QIDI and Flashforge dual machines; `Custom/fdm_toolchanger_common`.
- **SEMM (one nozzle, MMU / ERCF / AFC / CFS-style):** SEMM is the default (`single_extruder_multi_material` defaults true). This covers Prusa MK4 / CORE One MMU3, Voron (SEMM 1 inherited), and Creality, Elegoo, Anycubic, Artillery and others with multi-filament units.

**U1 is not a no-ram printer.** Most U1 filament presets set `filament_multitool_ramming: 1`:
- Generic PLA / PETG @U1 0.4: `filament_multitool_ramming_volume` 0.5 mm³;
- Generic TPU @U1 0.4: 0.1 mm³.

How that becomes a ram:
- `m_filpar.multitool_ramming` is true (WipeTower2.cpp:1838-1840).
- The non-SEMM `ramming_speed` holds the one flow value (:1848-1850).
- The ram loop runs for it (:2325-2330).

So the U1 lays a small ram row (about one line) of the **old** filament on every tool change. The ram is small but it is a different material.

The final purge is different. Print.cpp:9241-9247 asks for the printer flag `enable_filament_ramming`, which is 0 on the U1, so a U1 has no final purge. SEMM printers do have one.

### 1.5 Tool order

- `LayerTools::nominal_extruder_order` (ToolOrdering.cpp:303-312) rotates the layer's extruders to start with the loaded one. A two-filament plate alternates A→B on one layer and B→A on the next.
- `order_layers_by_nozzle` (:2266) runs only on two-nozzle printers that are either Type 1 or SEMM with `purge_in_prime_tower` (:2440-2450). Most Type 2 towers never reach it. Where it does run it fixes the order, and blocks take that order as given.
- Blocks need no ordering change. Grouping a layer's tool changes by category is a possible later saving (section 7, D9).

## 2. Behaviour

### 2.1 When blocks apply (identity rule)

Blocks are active for a tower only if all of these hold:
- `wipe_tower_material_blocks` is on;
- the tower is Type 2;
- at least two distinct categories appear among the `old_tool` / `new_tool` of the tower's planned tool changes (`m_plan`, after the sparse-layer combination), not merely among the configured filaments;
- the plan has no Local-Z tool changes and no reserve slots (v1 fallback, D6).

Category 0 (unknown type) counts as a category of its own, as in Type 1 (D4).

When any condition fails, `generate()` takes today's code path with no arithmetic changed. The branch is a single `if (m_blocks_active)` at the top of the planning step. The shared paths never get a "blocks with one band" mode, because one band would still move `m_y_shift` and the fill, and so the G-code.

### 2.2 Band layout

- **Bands and order.** One band per category, in tower-local Y, full width (the purge row length is unchanged). Bands are ordered by the category's first appearance in the plan, the same deterministic rule as Type 1 (WipeTower.cpp:4364-4367).
- **Band depth.** For each layer and band, add up:
  - the purge depths into that band (`wiping_depth` of each change whose new tool is in the category);
  - the ram depths of changes whose **old** tool is in the category.

  A band's depth is the maximum over all layers. The tower depth is the sum of the band depths + one perimeter width (Type 1's start offset).
- **Ram and wipe split.** A change whose old and new filaments are in the same category keeps today's box: ram then wipe, sharing `first_wipe_line`. A cross-category change is **split**:
  - ram rows in the old band;
  - then `first_wipe_line = 0` and the wipe on fresh rows in the new band.
- **Order within a change.** Ram in the old band → `toolchange_Change` (the Tn, the wait-for-temp park) → travel to the new band's cursor → `toolchange_Load` (the SEMM load moves happen on the new band's row, so loading ooze lands in the right material) → wipe.
- **The prism (D3).** In v1 every band keeps its full depth on every layer up to the last layer with a tool change. Today's tower narrows going up; the blocked tower does not. This costs some sparse fill on high layers where only one category is left, and it gets in return:
  - fixed band positions under the 180° turn (§2.3);
  - an unchanged `z_and_depth_pairs` / fake-tower mesh model;
  - an unchanged stability-cone footprint.

  A later step can shrink the bands from the back by ordering them by last use (D3).
- **Final purge.** `tool_change(-1)` unloads at `m_depth_traversed` in a full-depth box (WipeTower2.cpp:1996-1997, Print.cpp:9257-9279). With blocks it uses the last filament's band cursor: the band's leftover on the extra layer, or the band on the last tower layer when that layer still has room. This matters only for SEMM and for multi-tool printers with `enable_filament_ramming` on. Test: the final ram rows lie in the last filament's band.

### 2.3 Keeping bands still across layers

There are three movers today, the stacking cursor, the 180° turn and `m_y_shift`. Each is handled:

- **Cursor:** a per-band cursor (`cur_depth` from `start_depth`) replaces the one `m_depth_traversed` for box placement while blocks are active. The cursor is reset per layer.
- **Turn:** kept, because it alternates the ram and wipe sides and the wall-gap sides, which the wall gaps and the ram end prediction (:2208-2239) rely on. Bands are laid out in absolute tower Y [s_i, e_i]. On a turned layer a band's local span is [D − e_i, D − s_i], where D = `m_wipe_tower_depth`: the writer turns about (W/2, D/2). Its rows are still written front to back in local Y, so the purge direction alternates as today.
- **Shift:** `m_y_shift = 0` while blocks are active. With the prism every layer is D deep, so there is nothing to centre.

The planner should store each layer's band spans once, as the stagger and gap code read them. Tests assert the absolute spans are equal on every printed layer (`WithinAbs`).

### 2.4 Filling a band's leftover

On each layer, each band has `band_depth − used_depth` left over. Rules, in order:

1. **Same category loaded.** If a filament of the band's category is loaded at some point on the layer, it fills the band's leftover right after its last purge into that band, before the next tool change. If the band is not purged on this layer at all, it fills it while it is loaded (for example at the start of the layer, before the first change).
   - On a two-filament PLA/PETG plate this makes every band vertically pure. Layer n: A(PLA) fills the PLA band sparse, rams in the PLA band, then B(PETG) purges the PETG band. Layer n+1 is the mirror image.
   - Only the outer wall and brim are mixed, a single perimeter.
2. **No same-category filament on the layer** (three or more categories, or no-sparse-layers off on a layer without changes). The shell filament fills the band, as today: sparse, or **solid** when the band is purged by its own category on the next printed layer. This generalises today's soluble rule (:2934) per band, the Type 2 counterpart of the S3 solid-fill fix in #1052. The first purge row on such a band runs at the first-layer purge speed, like Type 1's contact speed (D5).
3. **First tower layer:** every band's leftover is solid, as today (`solid_infill |= first_layer && m_adhesion`, :2935).

**Implementation.** `finish_layer()` splits into a `finish_band(band, tool, solid)` step (the fill only) and the existing wall/brim step. The wall/brim stays merged after the first change to a non-soluble filament (`first_toolchange_to_nonsoluble`, unchanged, :3473). The band fills are merged into whichever tool change result their tool belongs to, the same way the existing finish is merged (`merge_tcr`, :3533-3547). A fill that comes before the first change goes in front of `layer_result[0]` with `force_travel` (as :3847-3849).

### 2.5 Sparse layers

- **Default** (every layer printed): a layer with no tool change has one loaded filament. It fills its own band (rule 1) and the shell-filament rule 2 covers the rest. On two-filament plates the second category's band gets the other material's sparse grid on such layers: low contact, and the next purge in that band sits on it. Rule 2's solid-below-next-purge applies, so the purge lands on a full surface.
- **`wipe_tower_no_sparse_layers`:** only layers with a change are laid, and each lands on the last laid layer (G-code compacts Z: GCode.cpp:2560-2569). The bands keep their positions across laid layers, which is all that matters. Nothing extra: `m_first_layer_idx` and the "first layer is slow while ≤ 1 change" rule (:2682, :2899) are unchanged.
- **`wipe_tower_sparse_layers_combination`:** the combination runs before planning (:3720-3745), so a folded layer has no bands. A merged slab is printed by the loaded filament and is a sparse layer for rule 1/2.

### 2.6 First layer and brim

- The first layer is solid in every band (rule 3).
- The wall and brim filament is chosen as today. The chamfer rule (:2995-3025) checks `depth_changed` against the first layer's depth. With the prism the depth does not change, so the chamfer behaves as on a constant-depth tower today.
- **D7:** take the wall filament from the dominant category, like Type 1's `get_wall_filament_for_all_layer` (WipeTower.cpp:6489). Not recommended for v1, because it changes the wall on two-category plates and does not help bonding: the wall is one perimeter around every band.

### 2.7 Stabilisation cone and rib wall

- **Cone** (:4108, :2974-2980): drawn around the whole box (0..D) every layer. Blocks only change D. The cone base is sized from `m_wipe_tower_depth` (:4112), and `cone_base_polygon` and the estimate scale with depth. Only the call site and signature were read, not the body, so PR 1 must check the cone's skip points against the band gaps.
- **Rib** (the U1 default):
  - `generate()` squares the width from `m_wipe_tower_depth`, then re-plans every tool change at the new width (:3749-3764).
  - The band plan must run **after** that re-plan, and the square must be computed from the **band** depth sum. Run the band plan once to get the depth, square, re-plan, then run the band plan again. This is the same two-pass order as Type 1's `plan_tower_new` (WipeTower.cpp:6162-6177).
  - `set_rib_offset()` and the rib length use the final D.

### 2.8 Several nozzles (U1 and other toolchangers)

Each tool has its own nozzle, so there is no flush matrix: the purge is `prime_volume` (Print.cpp:9158). The category still matters, for two reasons:
- the purge of tool B lands on the tower surface tool A laid;
- tool A's small ram row lands in front of B's purge.

Both are covered by §2.2 (ram split) and §2.4 (fill).

- **Mixed nozzle diameters** (`tool_line_width`, WipeTower2.hpp:411-425): band depths already use each tool's own width through `plan_toolchange`. The structure width stays the perimeter width. No special case.
- **`wait_for_temp_on_wipe_tower` park** (:2492-2562, Orca #15144; only its first lines were read: the X bounds follow the rib / cone wall): it parks beside the tower at the writer's Y. With the split, that is the old band's last ram row, which is harmless. The travel to the new band follows the wait.

### 2.9 Tower interface (Edge #119) and wait-for-temp

- `plan_interfaces` (:3607-3630) triggers on the old/new filament kinds. It is left unchanged in v1. The interface's temperature boost, run-in and extra prime still apply on the changes it picks.
- With blocks the purge no longer lands on the other material, so the interface mostly becomes redundant on blocked towers.
- A follow-up could evaluate the trigger against the band's **substrate** (what lies under the band on the layer below) instead of the old filament (D8).
- Run-in gaps (`m_interface_gap_points`) use the gap positions, so they follow the band positions automatically once §2.3's spans feed `get_all_wall_skip_points`.

### 2.10 Copies, per-object towers

- **Copies:** the band plan (start, depth, per-layer spans and cursors) lives in WipeTower2 members. `copy_assign_from` (:1654) and the iterator reseat must copy it, because Print.cpp:9278-9279 copies the tower for the drop/stay final purge.
- **Per-object towers** (plate_tower false, Print.cpp:9063-9093): each copy's tower decides on its own whether blocks are active, from its own plan.

## 3. Setting

| | |
|---|---|
| Key | `wipe_tower_material_blocks` (coBool, process). Named in the WipeTower2 `wipe_tower_*` family. |
| Label | "Separate materials" |
| Default | **false** (D1). The U1 profile default can be flipped after the owner's prints (D2). |
| Mode | comAdvanced |
| Shown | Process > Multimaterial > Prime tower, next to `wipe_tower_extra_spacing` (Tab.cpp:4089), only when `have_prime_tower && supports_wipe_tower_2` (add it to the list at ConfigManipulation.cpp:1296). Bambu printers already separate materials (Type 1). |
| Tooltip | "Purges filaments of different material categories (PLA, PETG, TPU, support, ...) into separate bands of the prime tower, so materials that do not bond are not purged onto each other. The category comes from the filament type, or from the filament's Adhesiveness category when one is set. Makes the tower deeper when the plate mixes categories; plates with one category are not changed." |
| Invalidation | Add the key to the wipe tower step list in `Print::invalidate_state_by_config_options` (next to Print.cpp:1203/1245). |
| Filament side | Update the `filament_adhesiveness_category` tooltip (PrintConfig.cpp:3970-3972) to cover both towers. D10 asks whether to lift it from comDevelop to comExpert so users can merge or split categories (for example PLA and PLA-CF). |

**Code sharing:**
- `adhesiveness_category()` (static) gets a new `category` field in `WipeTower2::FilamentParameters`, set in `set_extruder` (:1753) from `filament_type` / `filament_is_support`, as Type 1 does (WipeTower.cpp:2071).
- The band planner is a small **new** pure function (header-only template in a new `WipeTowerBands.hpp`, or a static in WipeTower2). It takes the layer list with per-change (old category, new category, ram depth, wipe depth) and returns band starts, depths and per-layer cursors. This keeps it unit-testable without G-code.
- Type 1 keeps its own generator (no refactor; Bambu identity).

## 4. Footprint, estimate, arrange, preview

- **Estimate** (WipeTowerEstimate.cpp): with the key on, a Type 2 printer and the plate's filaments spanning at least two categories, build `PurgeEstimate`s for Type 2 too:
  - `prime_volume` per filament, or the SEMM flush column maximum per filament from the folded flush matrix (`fold_flush_volumes_matrix`);
  - the category from `adhesiveness_category`;
  - then call `estimate_tower_blocks_depth` with `extra_spacing = wipe_tower_extra_spacing`, the Type 2 perimeter width (nozzle × 1.25) and `max_height`.
  - Add one ram allowance per category whose filaments ram: `ceil(ram_len / width)` rows, the SEMM ramming volume or `filament_multitool_ramming_volume`. The Type 1 nozzle-change fields stay 0.
  - Rib: `estimate_rib_tower_bbox_side` (WipeTower.cpp:1699-1707) squares from the block depth. It calls `rib_footprint_side` without `type2`, which defaults to false (WipeTower.hpp:92, 95), so it would use Type 1's stability minimum. Add a `type2` parameter and pass it through (the Type 1 callers keep the default), or square Type 2 inline and call `rib_footprint_side(..., true)` as the existing Type 2 branch does (WipeTowerEstimate.cpp:261).
  - Clamp to the stability minimum as today (:275).
- **Risk:** the estimate sees the plate's configured filaments, not per-layer use. It overstates when a category's filaments never change on the same layer. That is safe for collisions but may push the tower further from the objects than the real slice needs. After slicing, the real `data.depth` (Print.cpp:9200-9202) replaces it as today.
- **Arrange and collision:** no new code. PartPlate (PartPlate.cpp:1878-1929), GLCanvas3D (:4890) and Print::validate (Print.cpp:8258, 8542) all read the estimate, so a deeper estimate moves arrange and the off-bed and object-clearance checks with it. Add an estimate test that the real depth ≤ the estimate on the test plates (`WithinRel` allowance).
- **Preview:** the sliced tower comes from the G-code, so the bands show up as purge paths. The fake tower mesh (`construct_mesh`, Print.cpp:9210) and `z_and_depth_pairs` stay right because the prism keeps the depth constant up to the last changing layer (§2.2). Optional later: colour the bands in the tower mesh preview. Not in scope.

## 5. G-code gate

Use the `gcode-gate` skill against the shared baseline.

**Must stay identical** (IDENTICAL, or CONFIG-ONLY for the new key in the config block):
- the whole standard set: `x1c_cube x1c_benchy u1_cube u1_benchy u1_2col u1_t4 h2d_benchy_2n h2c_benchy_2n voron_cube voron_benchy`
  - Bambu cases: Type 1, unaffected.
  - `u1_2col` / `u1_t4`: PLA only, so one category, and the key is off by default anyway.
- the optional set (`all`), including `u1_benchy_2f` and the support / tree cases.

**New cases** (GATE_EXTRA). They need the key on the CLI, `--wipe-tower-material-blocks=1`. If the CLI does not accept process keys that way, add the option, following the owner's 2026-11-28 rule (add missing CLI options instead of skipping cases).

| Case | Printer / process | Filaments | Key | Expect |
|---|---|---|---|---|
| `u1_2col_blk1` | Snapmaker U1 (0.4 nozzle) / 0.20mm Standard @Snapmaker U1 (0.4 nozzle) | Generic PLA @U1 0.4 nozzle ×2 | on | same G-code as `u1_2col` apart from the config line (one category → off path) |
| `u1_pla_petg` | U1 | Generic PLA @U1 + Generic PETG @U1 0.4 nozzle | off | IDENTICAL (baseline can run it) |
| `u1_pla_petg_blk` | U1 | same | on | DIFF: bands; review |
| `u1_pla_tpu` / `_blk` | U1 | Generic PLA @U1 + Generic TPU @U1 0.4 nozzle | off / on | IDENTICAL / DIFF |
| `u1_t4_2cat_blk` | U1, `t4_tool.3mf` | PLA, PLA, PETG, PETG | on | DIFF (two bands, two purges each) |
| `u1_pla_petg_blk_nosparse` | U1 + `--wipe-tower-no-sparse-layers=1` | PLA + PETG | on | DIFF; laid layers only |
| `u1_pla_petg_blk_rect` | U1 + `--wipe-tower-wall-type=rectangle` | PLA + PETG | on | DIFF (rectangle path) |
| `mk4mmu3_pla_petg` / `_blk` | Prusa MK4 MMU3 0.4 nozzle / 0.20mm SPEED @MK4 MMU3 0.4 | Generic PLA @Prusa MK4 MMU3 + Generic PETG @Prusa MK4 MMU3 | off / on | IDENTICAL / DIFF (SEMM ram split, flush matrix) |
| `voron_pla_petg` / `_blk` | Voron 2.4 300 0.4 nozzle / 0.20mm Standard @Voron | Generic PLA + Generic PETG (Orca library `@System`) | off / on | IDENTICAL / DIFF (SEMM default, ramming on) |

Notes:
- Before writing GATE_EXTRA, check that the preset names resolve with the CLI. Names here were checked against `resources/profiles` file names only.
- The `_blk` cases have no baseline counterpart, because main's CLI rejects the key. The gate only proves they slice (no FAILED). Their correctness comes from the unit tests (§6) and the owner's prints.

## 6. Phased PRs

**PR 1: core with rib wall and wall gaps (Opus; about 6 engineer-days; Fable review).** Branch `feat/type2-tower-blocks`.
- **Code:**
  - The key (PrintConfig, Preset lists, invalidation).
  - `FilamentParameters::category`.
  - The pure band planner.
  - Activation rule §2.1.
  - Ram/wipe split.
  - Per-band cursor and the turn mirror (§2.3).
  - `finish_band` fill rules 1-3.
  - Prism depth.
  - Rectangle, cone and rib walls (rib two-pass planning, §2.7).
  - `get_all_wall_skip_points`, stagger and interface run-in gaps from the band spans (§2.9). Wall gaps default on (`wipe_tower_wall_gap`, PrintConfig.cpp:10894).
  - The estimate (§4).
  - The GUI row (ConfigManipulation + Tab).
- **v1 fallback:** Local-Z or reserve layers make blocks inactive for that tower (log line).
- **Tests (Catch2 v2):** in a new `tests/fff_print/test_wipe_tower2_blocks.cpp`, tags `[WipeTower2][Blocks]`, `WithinAbs` / `WithinRel` only:
  - **Identity:** key off vs on with PLA+PLA. `generate()` G-code strings equal. Same for the Local-Z fallback.
  - **Planner (pure):** two categories, alternating layers → two bands, depths equal to the max purge. A ram goes to the old band and `first_wipe_line` is 0 on a split.
  - **Placement:** parse the tower G-code of a U1 PLA+PETG tower. Every extrusion of the PETG tool's purge lies inside the PETG band's absolute Y span on every layer, and likewise for PLA and for the ram rows.
  - **Stability:** band spans equal on every printed layer (`WithinAbs` 1e-3).
  - **Fill:** on a layer with only PLA loaded, the PETG band's fill comes from the shell filament and is solid when PETG purges there on the next layer.
  - **Estimate:** `REQUIRE(real_depth <= estimated_depth)` (and the rib side likewise) for U1 PLA+PETG and four-tool 2+2.
  - **Rib:** square width from band depth.
  - **Wall gaps:** gap Y matches the wipe start in its band, on turned and unturned layers.
  - **Copy:** a copy of a blocked tower reproduces the same final purge as the original.
- **Gate:** §5 standard + all + new off cases IDENTICAL; `_blk` cases slice.

**PR 2: sparse modes, copies, final purge (Opus; about 1.5 days; Fable review).**
- Final purge in the last filament's band (§2.2).
- `wipe_tower_no_sparse_layers` and sparse combination checks.
- Per-object towers.
- The wait-for-temp park after a split.
- **Tests:**
  - the final ram lies in the last filament's band (MK4 MMU3 SEMM tower);
  - no-sparse tower keeps band spans across laid layers;
  - per-object tower decides blocks on its own plan.
- **Gate:** the `_blk_nosparse` case and the MMU3 / Voron `_blk` cases.
- Until PR 2 merges, PR 1 forces blocks off with no-sparse-layers, sparse combination, per-object towers or a final purge that rams (log line). The U1 needs none of these: it has no final purge and both sparse options are off by default. PR 1 alone is therefore usable on the U1 (D11).

**PR 3: polish (Sonnet; about 0.5 day).**
- The adhesiveness tooltip and mode (D10).
- The help anchor.
- An optional U1 profile default (D2; profile-change skill, vendor version bump).
- A release-note line.

**Later (not planned):**
- shrinking bands (D3);
- Local-Z support (D6);
- the substrate-based interface trigger (D8);
- category-grouped tool order (D9).

**Owner test prints** (U1; the test copy from PR 1; print 4 from PR 2):
1. PLA + PETG two-colour cube, key on, rib (U1 default). Check that the bands are visibly separate, there is no knock-off, and the PETG band holds.
2. PLA + TPU (Generic TPU @U1) Benchy, key on. Check the TPU band and the ram row placement.
3. Four tools PLA, PLA, PETG, PETG. Check the depth against the preview and the arrange clearance.
4. Optional: the same as 1 with "No sparse layers" on.

Each print should be checked against the preview's tower depth.

## 7. Risks

1. **Tower depth and filament use grow** (2x for two filaments). Users may read this as a regression; the tooltip says it and the key is opt-in.
2. **Rotation mirror bugs.** A wrong D − e mapping puts a purge in the wrong band on every other layer. Mitigation: the placement test in absolute coordinates on both parities.
3. **Ram split on SEMM.** The `first_wipe_line` saving is lost, and the load moves now run on a fresh row, so the extrusion bookkeeping (`m_left_to_right`, :2688-2691, :2866-2875) must be re-derived after the travel. A wrong direction leaves a blob or a diagonal. Owner MMU3 / Voron prints are not available, so a Fable review plus the G-code checks have to carry it.
4. **Wall gap and stagger positions** come from cumulative depth today (WipeTower2.cpp:3577-3587), and wall gaps are on by default (PrintConfig.cpp:10894). They are therefore in PR 1. A wrong mapping cuts gaps away from the purge entry; the gap test covers both layer parities.
5. **Estimate vs real depth.** An overstated estimate pushes arrange; an understated one fails validate after slicing. The test pins real ≤ estimate.
6. **Category 0.** Filaments with odd `filament_type` strings (for example "PLA+", which starts with PLA and is fine, against "WOOD" or "Silk"-only types) land in 0. They get their own band, which may surprise users. This is one reason D10 exposes the category.
7. **Hidden interplay with Local-Z / mixed colour sublayers.** v1 turns blocks off there. Users of colour mixing get no separation, and the tooltip should say so.
8. **Large SEMM flushes.** A deep band per category with flush-matrix volumes can exceed the bed depth on small printers. The existing off-bed validate check catches it.

## 8. Owner decisions

| # | Question | Recommendation |
|---|---|---|
| D1 | Key default | **Off** (opt-in) for every printer in v1. |
| D2 | Turn it on in U1 profiles after test prints? | Yes, after prints 1-3 pass. Profile-only PR with vendor version bump. |
| D3 | Prism (full depth to last change) vs shrinking bands | **Prism** for v1; shrinking bands since the 2026-11-30 follow-up (§10), the cone wall keeps the prism. |
| D4 | Category 0 (unknown type) | Its own band, as Type 1. |
| D5 | Slow first row on a band whose substrate is another material | Yes, first-layer purge speed for that one row, the Type 1 contact analogue. |
| D6 | Local-Z / mixed colour sublayer layers | v1 fell back to today's tower; banded since the 2026-11-30 follow-up (§9), except reserve slots and no sparse layers. |
| D7 | Wall/brim filament from the dominant category | v1 kept `first_toolchange_to_nonsoluble`; one wall filament since the 2026-12-01 follow-up (§11). |
| D8 | Tower interface trigger against band substrate | Not in v1; follow-up if prints show weak band starts. |
| D9 | Group a layer's tool changes by category to save rams/travel | No (changes tool order and object G-code). |
| D10 | Expose `filament_adhesiveness_category` above Develop mode | Yes, comExpert, with the shared tooltip. |
| D11 | May PR 1 ship in a release before PR 2? | Yes, for the U1 and other toolchangers. Blocks stay forced off for SEMM final purges and the sparse modes until PR 2. |
| D12 | Key name / label | `wipe_tower_material_blocks`, "Separate materials". |

## 9. Addendum (2026-11-30): D6, Local-Z / mixed colour sublayer plans

Owner go 2026-11-30 to lift the v1 fallback. Branch `feat/type2-blocks-localz`. This section supersedes the D6 rows in the summary, §2.1, §6 and risk 7.

**What a Local-Z change is on the tower.** `Print::_make_wipe_tower()` replays a layer's Ratio / Subdivide passes (`collect_local_z_wipe_tower_toolchanges()`) and plans each pass change with `plan_local_z_toolchange(wipe_tower_print_z, wipe_tower_layer_height, ...)`. So it is:
- a **full tower-layer purge**, at the tower layer's own z and height. The sublayer Z heights never reach the tower, and there are no partial-height purges;
- planned and laid **in front of** the layer's nominal changes: G-code export prints the Local-Z phase-b passes (and their tower results, `local_z_tool_changes`) before the nominal extruder loop;
- planned with the same arithmetic as a nominal change (ram rows + wipe, `first_wipe_line`), and re-planned with it for a rib tower.

**Mapping onto bands.**
- **Order.** The band planner sees a layer's changes as Local-Z first, then nominal (`banded_changes()`). Categories, band depths, the prism, the split ram/wipe and the per-band cursors are all unchanged rules over that list. A Local-Z change gets its own cursor in its band like any other change.
- **Band depth.** A band holds, per layer, every purge into it, Local-Z ones included. A Ratio row on two heads changes filament once per layer, so each band still takes one purge per layer, the same as a plain two-colour plate. A plan that loads a filament twice on one layer (A -> B -> A by Local-Z, then A -> B nominal) puts two purges in that band on that layer, and the band is that much deeper. No extra rule: the plain tower grows the same way.
- **Results.** Local-Z results still go to `local_z_tool_changes` (WipeTowerIntegration matches them by start and new filament). Nominal results and the shell go to `tool_changes`, as on the unbanded tower.
- **Fills (rule 1).** A band's own-category fill rides after the band's last purge on the layer, Local-Z or nominal. The start filament's fill, when nothing purges into its band on the layer, goes in front of the first Local-Z change (that filament is loaded only then).
- **Shell (wall, brim, rule 2 fills).** After the first nominal change to a non-soluble filament, as today. With no such change, it goes in front of the first nominal change, or alone, by the filament the Local-Z changes leave loaded. This is where the unbanded tower merges `finish_layer()` too.
- **Wall gaps, stagger, interface.** Unchanged: Local-Z changes have no wall gap and no stagger (`tc_idx_in_normal == size_t(-1)`), and they are never an interface, on the plain tower as on the banded one.
- **D8 substrate.** The substrate walk takes the Local-Z changes in order with the nominal ones. Each reads the cells under its first row and leaves its ram, wipe and fill on top. A Local-Z purge onto another material's fill starts slowly (D5), like a nominal one. `material_blocks_substrates()` lists the Local-Z changes first.
- **Final purge.** The last filament is the layer's last change, Local-Z or nominal.
- **Ramming rule.** On a banded tower the Local-Z changes are re-planned with `set_toolchange()`, the nominal rule (ram only when `toolchange_Unload()` will), before the band plan. `plan_local_z_toolchange()` also reserves ram rows when the printer's ramming is on and the filament does not ram, which would leave unlaid rows in a split's old band. The rib re-plan already did this for every tower. The plain (key off) tower keeps `plan_local_z_toolchange()`'s plan, so its G-code does not change.

**Still today's tower (logged).**
- **Reserve slots** (`plan_local_z_reserve()`): Print plans none today (no caller), so there is nothing to band.
- **Local-Z with "No sparse layers".** Export skips a layer whose nominal results hold only the shell, but still lays its Local-Z purges. The band fills and the substrate walk would be wrong on such layers. Not needed for the U1 (off by default).

**Estimate.** Not changed. Like the unbanded Type 2 estimate, it does not count Local-Z changes, so a plan that purges one filament twice per layer can make the sliced tower deeper than the pre-slice estimate. The sliced depth replaces it after slicing. On the Ratio slice test (PLA + PETG row, 10 mm cube, 4 mm) the plain tower is 26 mm deep and the banded one 28 mm, against a 20 mm estimate: the estimate already understated Local-Z towers before this change. Counting Local-Z changes in the estimate is an open owner question (arrange clearance), not part of this PR.

**Tooltip.** Mixed colour sublayer changes are banded, except with "No sparse layers (beta)".

**Tests.** In `tests/fff_print/test_wipe_tower2_blocks.cpp`, tag `[LocalZ]`:
- planned Ratio plans (rectangle and rib; Local-Z only, and Local-Z then nominal): purges in their bands, bands stable, fills pure, no slow rows;
- a Local-Z purge onto another material's fill starts slowly;
- one category, the key off, and no sparse layers with Local-Z each give today's tower;
- a real mixed colour sublayer slice (PLA + PETG on two heads): PLA and PETG purges never share Y, and banding costs at most a quarter more depth than the plain tower. PLA + PLA: only the config line changes.

## 10. Addendum (2026-11-30): D3 follow-up, shrinking bands

Owner go 2026-11-30. Branch `feat/type2-blocks-shrink`. This section replaces the prism of §2.2 (D3) for rectangle and rib walls; a cone wall keeps the prism.

**Rule.** A band is laid from the bottom of the tower up to its category's **last use**: the last layer where the category is the old or the new filament of a change (nominal or Local-Z). Counting the old filament keeps the band of the filament loaded at a layer's start live, so fill rule 1 (§2.4) always has its band. The end-of-print unload's planner layer only sizes the last filament's band; it is no use of its own.

**Order.** Bands are ordered by last use, the longest-used first; ties keep first appearance (§2.2). The live bands of a layer are then a prefix of the order, so the tower drops bands **from the back** and each layer's footprint lies inside the one below. When every category is used on the last layer, the order, the depths and every coordinate are the prism's: the tower is byte-identical to before this change. Two-filament plates are always in that case: the last change involves both filaments, and the tower ends with it (there is nothing to shrink with two filaments). When the material that ends early also appeared first, its band moves from the front to the back against the first-appearance order, so that tower's layout changes from its first layer.

**Placement.** Live bands never move; dead bands are simply not laid. A layer of live depth T is laid as a prism of depth T turned about its own middle, and placed with `m_y_shift` = 0 (unturned) or `total − T` (turned). The writer turns about the whole tower's middle, so every live band keeps its absolute span on both layer parities. `m_plan[li].depth = T`, so the wall goes around the laid footprint.

**Wall: what the plain tower does, from one side.** The plain Type 2 tower narrows a shallower upper layer **centred** (`m_y_shift = (D − depth − pw)/2`), with the wall around that layer's box; the rib diagonals stay keyed to the whole footprint (`generate_rib_polygon` uses W × D and undoes the shift) and the cone is drawn around the layer's box. The shrinking bands match that, except that they narrow from the back, because a band cannot move off its own material:
- **Rectangle:** the wall goes around [0, T + pw], as the plain tower's goes around its narrowed box.
- **Rib (U1 default): narrows down to a floor (owner decision F1, #1288 review).** The box narrows and the diagonals keep the full footprint, as on the plain tower.
  - **Why a floor:** an off-centre box that ends below the point where the two lower legs' inner edges meet, `y_c = D/2 − (rib_w/2)·√(W² + D²)/W`, would close a hole in the rib union between the box and the legs, and leave the back edge between the legs without a wall.
  - **The floor:** the laid depth never goes below `y_c`, so the box's back wall is at least one perimeter width past that point (`rib_w` is clamped as `generate()` clamps it).
  - **Bands at the floor:** bands that start below the floor stay laid to the top after their last use, filled by the shell filament as the prism's unused bands are. Bands above it still drop out.
  - **Layers above the last change:** on a rib tower these are centred as on the rectangle tower, but raised when needed so their box's back wall stays at least one perimeter width past the floor, and never past the narrowed top's back wall.
  - **Outer-contour code removed:** the hole case can no longer happen, so the code that picked the union's outer contour is gone.
  - **When it engages:** only when the surviving bands are shallower than about half the tower less `(rib_w/2)·√2` (about 5.7 mm with the 8 mm rib on a square tower), for example two PLA purging little next to deep PETG and TPU bands. No gate case reaches it.
- **Cone: keeps the prism.** The cone is centred on the layer's box and bulges in Y; an off-centre box would move the front arc outward by half the dropped depth at each drop, an overhanging cone wall. Option for later: draw the cone about the full footprint's centre while the box narrows.
- **Brim chamfer:** stops at the first narrowed layer (`depth_changed`), as on the plain tower.

**Other pieces.**
- **D8 substrate:** a live band only ever lies over its own band (bands do not move, and a dropped band is never laid again), so the walk only skips dead bands; a band's cells keep their band-relative frame.
- **Wall gaps, stagger, interface run-in:** in the layer's local frame, as before; the run-in gap carry-over to lower layers uses each layer's banded shift.
- **Final purge:** in the last layer's frame (its live depth and shift); the last filament's band is live there.
- **Layers above the last tool change** (a smooth timelapse keeps laying the tower): centred on the last banded layer's footprint, the plain tower's centring about the narrowed top. On a rib wall they are raised when needed to keep clear of the rib floor (F1).
- **Fake tower / `z_and_depth_pairs`:** keeps the full depth up to the last change (a centred model cannot show a one-sided narrowing; the full footprint is the conservative conflict box).
- **Footprint estimate, arrange, rib square:** unchanged (the widest layer is the bottom one, full depth).
- **No sparse layers, sparse layer combination, per-object towers, Local-Z:** no new rules; the last use is taken over the plan (folded and unlaid layers have no changes).

**Tests** (`[Shrink]` in `test_wipe_tower2_blocks.cpp`): planner order, ties, sizing-only layer and the bit-identical prism; PLA, PLA, PETG with PETG ending early (rectangle, rib): purges in bands, bands stable, PETG's band gone above its last use, every layer inside the one below; the same tower with shrinking off is G-code-identical up to the drop and uses more filament; a cone keeps the prism; the SEMM unload on a shrunk tower (both parities) and its copy; layers above the last change; no sparse, combination, Local-Z, four tools; a three-cube slice. Review follow-ups: the early-ending material first (bands flip, same body), three categories with two drops, the rib floor (a band kept laid past its last use, PLA fill only), the SEMM unload with layers above the last change, a per-object tower that shrinks.

## 11. Addendum (2026-12-01): D7 follow-up, one wall filament

Owner go 2026-12-01. Branch `feat/type2-blocks-wall`. The owner's U1 slice (PLA, PLA, PETG, TPU) had a TPU wall low on the tower and a PLA wall above it: the per-layer rule takes the first non-soluble filament each layer changes to, so the wall material follows whatever ends first. A PLA wall on TPU bonds poorly.

**Rule** (`WipeTower2::plan_block_wall()`, banded towers only):
- **The wall filament W:** non-soluble, non-support and not flexible (TPU, TPE, FLEX by `filament_type`, or a filament in the TPU adhesiveness category 600). Preferred: loaded on the last laid tower layer (it reaches the top; above the last change that is the last filament loaded), then loaded on the most laid banded layers, then the lowest index.
- **"Loaded"** means where the shell can go without a new tool change: the filament loaded when the layer's nominal changes start (after its Local-Z changes) and each nominal change's new filament. A filament loaded only during the Local-Z passes does not count: the shell lives in the nominal results.
- **Placement on each banded layer**, first that applies:
  1. W: right after the first nominal change to it, else in front of the nominal changes when W is loaded then.
  2. A filament of W's category (it bonds to the wall below), placed the same way.
  3. Any other rigid wall filament, in the per-layer rule's order (so never TPU while a rigid one is loaded).
  4. The per-layer rule (`first_toolchange_to_nonsoluble`), e.g. a TPU-only layer.
- **No tool change is added or removed.** Only the shell's place in the layer's own sequence moves, so the tool change count, the results per layer and the band plan are unchanged. Wall continuity on a layer where no rigid filament is loaded would need an extra change; not done (owner question if prints ever need it).
- **What moves with the shell:** the outer wall, the first-layer brim (finish_layer() lays both, so the brim follows W where W is on the first layer) and the rule 2 band fills (§2.4). The D8 substrate walk reads the same shell position.

**Kept on the per-layer rule:** the key off and one category (no bands, unchanged G-code); a forced `wipe_tower_filament` (the user chose it); **no sparse layers**, where `finish_layer()` decides the first laid layer's brim and speed from the running tool change count (`m_num_tool_changes <= 1`), which a moved shell would change.

**Above the last tool change** (a smooth timelapse keeps laying the tower) every layer is printed by the filament that is loaded, wall included, as on the plain tower; no tool change can fix that, so if the print ends on TPU the top of the tower is TPU. The ranking prefers the filament that reaches the top, so W is that filament whenever it qualifies.

**Join (review F1).** A shell laid in front of the changes ends on the outer wall or the brim; the way in to the first change retracts, travels and unretracts (the filament's retraction length and speed, as the wall and brim loops retract between pieces) instead of the plain travel `merge_tcr()` adds.

**Standby temperatures.** The wall's print time moves to W's stint, so the time-based standby cooldown and preheat lines (`M104 ... ;cooldown`, `preheat`) shift between tools; the M109 waits are unchanged.

**Interplay.** Shrinking bands and the rib floor: the wall still goes around the laid footprint; a band kept laid under the rib floor is filled by W where W is loaded. Local-Z: W placed in front of the nominal changes is the filament the Local-Z changes leave loaded, as the shell-first path already did. SEMM: the same positions. Per-object towers: each tower picks W from its own plan.

**Tests** (`[Wall]` in `test_wipe_tower2_blocks.cpp`): the owner's PLA, PLA, PETG, TPU tower with TPU and PETG ending early (rectangle, rib): one PLA wall and brim from bottom to top where the per-layer rule gave TPU, PETG, then PLA; equal tool changes, results and bands. A layer-by-layer case of every tier (W, its category, rigid instead of TPU, a TPU-only layer). PLA + PETG on a toolchanger and SEMM: one wall instead of alternating ones. Local-Z then nominal. TPU + PVA (nothing qualifies), a forced tower filament and no sparse layers give today's G-code. Every case checks that the wall in the G-code is the planned shell filament.
