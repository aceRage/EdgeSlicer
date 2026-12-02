# Design: flush into the prime tower instead of the chute (Bambu single-nozzle + AMS)

Date: 2026-12-01. Status: design only, nothing built or sliced. Owner idea: "just an idea I want to test".
Sources read: main at 132fce4228; Bambu Studio v02.09.02.62 (read only). No printer was contacted.

## 0. Short answer

- **Feasible on X1/X1C/X1E/P1P/P1S and A1/A1 mini with a small code change and no template edit.** On those models the whole chute flush is plain slicer G-code (`G1 E` lines guarded by `{if flush_length_N > 1}`), and the Type 1 tower already takes a per-change volume. Moving the flush is: add the flush volume to the tower's wipe volume and hand the template a purge volume of 0.
- **Unknown on H2S/P2S/H2D/H2C/X2D.** There the flush is done by firmware from `M620.10 ... L[flush_length]`. We already send `L0` in some cases, but whether the firmware then purges nothing after an AMS load is not known. It needs an owner test.
- **Cannot be moved:** the cut, the unload/load (`T`), whatever the firmware extrudes during the load, the long-retraction refill, the small "spillage" extrusion (`G1 E2` X1/P1, `G1 E5`/`E6` A1), flow calibration (`M9833`/`M983.3`), and the nozzle wipe at the chute. So the chute still gets a small blob per change; it is not a zero-waste mode.
- **Cost depends on the flush multiplier.** For a 4-colour print the tower footprint goes from about 33 x 33 mm to about 52 x 52 mm at multiplier 0.3 (the config default here) and about 95 x 95 mm at 1.0 (Bambu Studio's usual value). Purged mass is about the same as the chute waste. Time is about neutral to better. All of these are estimates from the planner's formulas (section 4); nothing was sliced.
- **Recommended first model: X1C** (all evidence is in the template; P1S is the same G-code).

## 1. How the chute purge happens today

### 1.1 What the slicer computes

- `Print::_make_wipe_tower` (Print.cpp:8976-9052) takes `flush_volumes_matrix[old][new] * flush_multiplier`, lets flush-into-objects/infill/support absorb part of it (`mark_wiping_extrusions`, 9008), subtracts `grab_length` on printers that have it, and calls
  `wipe_tower.plan_toolchange(z, h, old, new, prime_volume, volume_to_purge, nozzle_change)`.
- In `WipeTower::plan_toolchange` (WipeTower.cpp:4156) the 5th argument is `wipe_volume` (what the tower prints) and the 6th is `purge_volume` (carried through to `ToolChangeResult::purge_volume`, WipeTower.cpp:2319, 2428). So **today the tower prints only the prime volume** (`filament_prime_volume`, 45 mm3 default; 15 mm3 in Saving mode) and the flush is passed on to the template.
- `WipeTowerIntegration::append_tcr` (GCode.cpp:1523-1623) turns `tcr.purge_volume` into `flush_length` and `flush_length_1..4` (chunks of about 135 mm3, at most 4). A purge above 0 is raised to at least 100 mm3 (`g_min_purge_volume`); **a purge of exactly 0 stays 0** and all four `flush_length_N` become 0.
- A purge of 0 is already a normal case: flush-into-infill/objects that absorbs the whole flush, and H2D/H2C changes onto a nozzle that already holds the filament.
- The flush matrix is project data, not profile data. It is computed from the filament colours plus the printer's `nozzle_volume` (107 mm3 X1/P1, 92 A1, 145-148 H2S), reduced by long retraction when cut (Plater.cpp:1680-1745). The config default is 280 for every pair and `flush_multiplier` 0.3 (PrintConfig.cpp:10603); the 1.0 in PresetBundle.cpp:2907 and Plater.cpp:3015 is only a fallback for a missing option. Saved test projects in `tests/` (airbrush_p1_test.3mf, airbrush_p3_gradient_camo.3mf, airbrush_p0_card.3mf) all carry 280 and 0.3. Which multiplier the owner's real projects use was not checked; it changes every number in section 4 by up to 3 times.

### 1.2 Per model: slicer-emitted or firmware

Counts are from the `change_filament_gcode` of each 0.4 nozzle preset in `resources/profiles/BBL/machine`. The X1C, A1, H2S and H2D templates were read in full; the others (X1, X1E, P1P, P1S, A1 mini, P2S, H2C, X2D) were only counted by pattern.

| Model | Chute flush | How | Left at the chute when flush = 0 |
|---|---|---|---|
| X1, X1C, X1E, P1P, P1S (X1E has no long-retraction lines) | Slicer | 4 blocks `{if flush_length_N > 1}` with pulsed `G1 E` (F50 pauses), block 1 first heats to `nozzle_temperature_range_high` (PETG 260, PVA 210) | Firmware load (`T`, with `M620.1 E F.. T..` giving it a feedrate and temperature), long-retraction refill `G1 E{retraction_distances_when_cut}` (18 mm, about 43 mm3), `M109 S[new_filament_temp]` + `G1 E2`, retract, fan `M106 P1 S255` + 3 s, wiper moves and "shake" |
| A1, A1 mini | Slicer | Same 4 blocks, plus wiper passes between blocks, fan `M106 P1 S60`; `M620.10 A1 ... L[flush_length]` is also sent; what the firmware does with it is not known (the extrusion itself is the slicer's `G1 E`) | Firmware load, long-retraction refill, `G1 E6` (A1) / `G1 E5` (mini), `M9833` flow calibration (when the firmware flags it), wiper passes |
| H2S, P2S | **Firmware** | `M620.10 A0/A1 F.. L[flush_length] H.. T.. P.. S1`; the `;VG1` lines and `SYNC T` are for our time estimate only | Unknown: whatever the firmware does for `L0`, plus `M983.3` calibration, `M620.13` interface purge (H2S, tower interface feature only; P2S has none) |
| H2D, H2C, X2D | **Firmware** | Same `M620.10 ... L[flush_length]`, per nozzle; rack change on H2C uses `M620.14` wait position | Same as H2S |

Needed around every change whatever we do: cut and retract (`M620.11`), unload/load (`T` inside `M620`/`M621`), reaching the new print temperature, an anti-ooze retract, and a wipe before the head travels back over the print.

Evidence limits: the firmware macros are closed. "The firmware extrudes during the load" on X1/P1 is inferred from `M620.1 E F.. T..`, not proven. "L0 means no purge" on the H2 family is unproven.

## 2. How the tower is planned today

- **Type 1 is forced on Bambu printers** (`Print::wipe_tower_type`, Print.cpp:7977-7983).
- It prints, per change, the new filament's prime volume as purge rows (`toolchange_wipe_new`, WipeTower.cpp:3008), spaced by `prime_tower_infill_gap` (150 %). Depth per change = rows x gap (`replan_toolchange`, 4185). No cap on the volume was seen in `plan_toolchange`/`replan_toolchange`; the rest of `generate()` was not read for one, so PR 1 must check it.
- Row speed ramps 33 % / 37.5 % / 45.8 % / 87.5 % / 100 % of `calc_tower_feedrate` = min(filament max volumetric speed, `wipe_tower_max_purge_speed` 90 mm/s); first layer uses the initial layer speed. On H2 printers the tower reheats after `M620.15` cooling.
- **There is no tower-purge path to reuse.**
  - `purge_in_prime_tower` (printer option, default on) only acts with the Type 2 tower (Print.cpp:8696, 9239). BBL machines have `single_extruder_multi_material = 1`, so reusing that key would switch the behaviour on for everyone. `WipeTower::m_purge_in_prime_tower` (WipeTower.hpp:640) is never read.
  - Bambu Studio 2.9.2 has no such option: `plan_toolchange(..., wipe_volume_ec, wipe_volume_nc, prime_volume)` always gets `filament_prime_volume` for the tower and the flush for the chute (Print.cpp:4303-4321). `prime_volume_mode` (Default/Saving/Fast) only changes the prime size and the multiplier.
- **Estimate** (`WipeTowerEstimate.cpp:164-200`): Type 1 sizes from each filament's prime volume in blocks per adhesiveness category. The flush matrix is only used to decide that a tower exists. The Type 2 material-blocks branch (224-240) already computes "largest flush into each filament x multiplier" and can be shared.

## 3. Proposed design

### 3.1 Setting

- Key `flush_into_prime_tower`, process setting, bool, **default off**, Advanced mode. Page: Multimaterial > Prime tower, next to the flush-into options.
- Label "Flush into prime tower". Tooltip: flushes the old filament into the prime tower instead of the purge chute; the tower becomes much larger; a small amount still goes to the chute.
- Shown only for Bambu printers on the supported list (PR 1: X1C family). Greyed out without a prime tower.
- With the setting off the G-code must be byte-identical to main (gcode-gate).

### 3.2 Planner change (Print.cpp, one place)

At Print.cpp:9050, when the setting is on and the model is supported:

- tower wipe volume = max(prime volume, volume_to_purge) (see D2)
- purge volume passed on = 0

Everything upstream stays: matrix x multiplier, flush into objects/infill/support taken off first, `grab_length`, nozzle-change ramming.

**Rule: never drop flush silently.** Today a tower that prints less than planned only loses prime; in this mode it would be colour bleed in the part. The chute purge handed to the template must be the flush minus what the tower really planned for that change, not a fixed 0. Cases to cover: a change the tower has no plan for (`planned == nullptr`, WipeTower.cpp:2312-2319, gives wipe 0), a tower too narrow to plan (4171 returns early), layers above the tower's height, and the first-layer re-plan (6257-6270), which recomputes the wipe length from whole lines. A unit test should assert tower volume + chute volume >= flush for every change.

### 3.3 G-code removed and kept

- **X1/P1/A1 (no template edit):** the four flush blocks and the high-temperature `M109` drop out because `flush_length_N` = 0. Kept: cut, load, long-retraction refill, `G1 E2`/`E5`/`E6`, retract, fan + wait, wiper moves. The tower then purges at print temperature.
- **H2 family (later phase):** `L[flush_length]` becomes `L0` and `SYNC T0`. Nothing else changes. Only enabled after the owner test in section 5.
- Do not edit templates in PR 1. If the owner later wants the leftover `G1 E2`/refill removed too, that is a template variant and a separate decision (D6).

### 3.4 Speed, flow, cooling

- Purge rows already respect the filament's max volumetric speed and `wipe_tower_max_purge_speed`. At 0.2 mm layers 90 mm/s is only about 8 mm3/s, well under PLA's 21. Raising the cap for this mode would shorten the purge (D4).
- The chute flush is pulsed and at the highest temperature; the tower purge is steady and at print temperature. It may clean less per mm3. Keep the multiplier as the user's control and offer a separate factor only if the test shows bleed (D3).
- Part fan state is whatever the tower uses today. No extra anti-ooze step: the chute wipe still runs, and the tower purge follows directly.

### 3.5 Interactions

- **Flush into infill/objects/support:** unchanged and applied first; only the remainder goes to the tower. Using them shrinks the tower.
- **Per-object towers:** same planner call, so each copy's tower takes its own flush. Copies' towers get no object flushing (existing rule), so they grow the most. Off for per-object towers in PR 1 (D7).
- **Material blocks:** Type 1 blocks by adhesiveness category keep working; each block grows. Type 2 material blocks do not apply (Bambu is forced to Type 1).
- **H2D/H2C:** only same-nozzle changes carry a flush; cross-nozzle and rack changes already purge prime only and are untouched.
- **Tower interface features (H2):** `M620.13` stays a firmware purge.
- **Local-Z / mixed-colour sublayer changes** (GCode.cpp:2428): keep the chute in PR 1.
- **Prime volume mode Fast** (`flush_multiplier_fast`): ignored by this mode in PR 1.
- **First layer / initial load:** no tool change is planned for the first filament; the start G-code purge is untouched. First-layer tower rows run at initial layer speed, so a 4-colour first layer is slow.
- **Estimate and arrange:** `WipeTowerEstimate.cpp` must size Type 1 from the flush when the setting is on, or the tower will overlap objects and the "tower outside plate" check will be late.
- **Statistics:** "flushed" drops to about 0 and the amount shows as prime tower filament. Time for the removed blocks leaves the estimate automatically.

## 4. Risks and numbers

### 4.1 Firmware purges we cannot suppress

| Model | State | Evidence |
|---|---|---|
| X1/P1 | Small blob per change remains | Template: `M620.1 E`, refill, `G1 E2`; firmware load closed |
| A1 / A1 mini | Small blob remains, plus calibration extrusion | Template: `G1 E6`/`E5`, `M9833` |
| H2S/P2S/H2D/H2C/X2D | Unknown; may still purge a fixed amount or reject `L0` after an AMS load | Flush is `M620.10 L`; `L0` is sent today only when no load happens or objects absorbed everything |

A further risk on the H2 family: flow calibration and air-printing detection (`M983.3`, `M1015.4`) may expect a purged nozzle.

### 4.2 Tower size, mass, time (4 colours, X1C, 0.4 nozzle, 0.2 mm layers)

Flush values computed with the slicer's own formula (FlushVolCalc.cpp, minimum 107 mm3) for black, white, red, blue; not taken from a saved project. They assume no long retraction when cut; the X1C preset has `enable_long_retraction_when_cut` = 2, and with it active each value is about 43 mm3 lower:

| from \ to | K | W | R | B |
|---|---|---|---|---|
| K | 0 | 666 | 469 | 345 |
| W | 187 | 0 | 285 | 265 |
| R | 182 | 611 | 0 | 255 |
| B | 167 | 666 | 468 | 0 |

With all four colours on a layer there are 3 changes; the cheapest orders give about 1040-1210 mm3 per layer at multiplier 1.0, call it 1100.

| | Today (prime only) | Default matrix 280, x0.3 | Computed matrix, x0.3 | Computed, x0.6 | Computed, x1.0 |
|---|---|---|---|---|---|
| Tower volume per layer | 135 mm3 | 252 mm3 | 330 mm3 | 660 mm3 | 1100 mm3 |
| Purge line per layer (0.5 mm wide) | 1.5 m | 2.8 m | 3.6 m | 7.2 m | 12.0 m |
| Footprint (150 % gap), before walls | 1100 mm2, about 33 x 33 | 2100 mm2, about 45 x 45 | 2700 mm2, about 52 x 52 | 5400 mm2, about 74 x 74 | 9000 mm2, about 95 x 95 |

- At the default 35 mm width the multiplier-1.0 tower would be about 258 mm deep: it does not fit an X1C. It only works as a near-square and takes about 14 % of the 256 x 256 bed. The estimator squares a rib-wall tower (`estimate_rib_tower_bbox_side`); whether the planner does the same for a tower this large was not checked.
- **Mass:** at x1.0 about 1.36 g per layer either way (PLA), 250 layers = about 340 g; at x0.3 about 0.41 g per layer, about 100 g. It lands in the tower instead of the chute. Today's separate 135 mm3 prime goes away. A print with colour changes on only some layers wastes **more** than today: the footprint is set by the worst layer and every other layer must fill it sparsely.
- **Time per full layer (estimate, x1.0):** tower about 140-150 s at the 90 mm/s cap. Chute about 100 s of extrusion (about 10 % of the length is at F50) plus three heat-up/cool-down swings and fan waits, about 140-170 s, plus about 18 s of priming. So about neutral; faster if the cap is raised. At x0.3 the tower needs about 45 s against about 85 s at the chute plus priming, because the heat swings and fan waits do not shrink with the volume.
- **Stability:** a 95 mm square tower is more stable than today's. The risks are bed space, a long slow first layer, and warping of a large solid block with ABS/ASA.
- Multi-tool printers only prime, so their towers stay small. This mode does not make a single nozzle behave like one; it moves the waste.

## 5. Phased plan

- **PR 1 (X1C family, behind the setting):** key + UI + planner change at Print.cpp:9050 + estimate. Tests: unit test that purge volume is 0 and tower wipe volume is the flush; gcode-gate identical with the setting off.
- **PR 2:** A1/A1 mini (same mechanism; check the wiper passes still make sense with no flush).
- **PR 3 (only after the owner test):** H2S/P2S, then same-nozzle changes on H2D/H2C/X2D. Built 2026-12-01 as H2S-only, experimental, with the `L0` test as its hand test (section 6).
- **PR 4 (optional):** per-object towers, Local-Z changes, raised purge speed, template variant without the leftover extrusions.

### Decisions for the owner

- **D1** First model: X1C (recommended) or the printer you will actually test on?
- **D2** Tower volume: max(prime, flush) (recommended) or prime + flush?
- **D3** Separate tower flush factor, or reuse the flush multiplier only (recommended)?
- **D4** Raise the purge speed cap in this mode up to the filament's volumetric limit? (Recommended: not in PR 1.)
- **D5** Name and place: "Flush into prime tower", process, Multimaterial > Prime tower, Advanced?
- **D6** Leave the leftover chute extrusions alone (recommended), or add a template variant later?
- **D7** Per-object towers: off in PR 1 (recommended)?
- **D8** Warn when the estimated tower exceeds a share of the bed (for example 20 %)?
- **D9** H2 family: are you willing to run the `L0` test print on the H2S/H2C?
- **D10** Keep long retraction when cut on (recommended: it lowers the flush and so the tower)?

### Test plan

- **G-code inspection (agent):** X1C cube set, 2 and 4 colours. Setting off: identical to baseline. Setting on: no `; FLUSH_START` block with `flush_length` extrusion, no `M109 S[range high]`, cut/load/`G1 E2`/wipe still present, tower `CP TOOLCHANGE WIPE` length matches matrix x multiplier, tower inside the plate, estimate footprint matches the sliced tower.
- **Owner test print (X1C):** two-colour black/white 20 mm cube, about 20 layers, multiplier 1.0. Check: what still lands in the chute, colour bleed on the white part's first rows after each change, stringing between chute and tower, tower first-layer adhesion, real time against the same print with the setting off.
- **H2 `L0` test (PR 3 gate):** same model on the H2S; watch whether the firmware still purges, and whether it reports an error.


## 6. PR 3: H2S (experimental, built 2026-12-01)

Owner go 2026-12-01: H2S only, experimental, before the `L0` test print (the test print is the PR's hand test).

- **Code:** `flush_into_prime_tower_supported()` adds `Bambu Lab H2S`; `flush_into_prime_tower_experimental()` is true for it only. PR 1's planner path is reused unchanged: the tower purges prime + flush, and `ToolChangeResult::purge_volume` (the chute remainder) becomes `flush_length` in `GCode::append_tcr`. The tooltip adds "Experimental on the H2S: the printer firmware may still purge during load."
- **No template edit.** `Bambu Lab H2S 0.4 nozzle template change_filament_gcode` (date 2026/01/28; the 0.2/0.6/0.8 presets inherit it) uses `flush_length` in these lines only. Rendered from the gate's 2-colour cube (CLI default matrix 280 x 0.3 = 84 mm3, raised to the 100 mm3 minimum = 41.5752 mm):

| Template line | Setting off | Setting on (tower took the flush) |
|---|---|---|
| `M620.10 A0 F.. L[flush_length] H.. T.. P[old_filament_temp] S1` | `M620.10 A0 F498.898 L41.5752 H0.4 T240 P220 S1` | `M620.10 A0 F498.898 L0 H0.4 T240 P220 S1` |
| `M620.10 A1 F.. L[flush_length] H.. T.. P[new_filament_temp] S1` | `M620.10 A1 F498.898 L41.5752 H0.4 T240 P220 S1` | `M620.10 A1 F498.898 L0 H0.4 T240 P220 S1` |
| `;VG1 E..` (time-estimate comment, `{if flush_length>41.5}` picks the two-line form) | `;VG1 E41.5 F623` + `;VG1 E0.0751686 F623` | `;VG1 E0 F623` |
| `SYNC T{ceil(flush_length / 125) * 5}` | `SYNC T5` | `SYNC T0` |

  Nothing else in the macro reads `flush_length`: `M620.11` (cut / long retraction), `M620.15` (cooling before the tower), `T`, `M620.10 R`, `M628`/`M629`, `M620.13` (interface purge), `M983.3`, `M1015.4`, wipe moves all render the same (counts equal on/off in the gate and in the tests). A change the tower does not fully lay keeps the remainder in `L` (PR 1's rule); the first filament's load at the start already renders `L0` and is untouched. Checked by diffing every `M620 S..A` to `M621 S..A` block off vs on (H2S 2- and 4-colour, `L`/`;VG1`/`SYNC T` masked): the only other differences are `M73` progress lines and, in 2 of 52 / 3 of 257 blocks, the part-fan `M106 S` value the slicer carries into the block (layer-time cooling: tower layers take longer). No macro argument besides `L` changes.
- **Other H2-family templates (not enabled):** P2S, H2D, H2D Pro, H2C and X2D flush the same way (`M620.10 A0/A1 ... L[flush_length]`), but their text is not identical: they index by `current_filament_id` / `nozzle_diameter_at_nozzle_id[...]` and carry extra `F74.8347` variants (and per-nozzle branches on the dual-nozzle models). The setting stays greyed out and does nothing on them (gate: CONFIG-ONLY with the setting on).
- **Unproven, for the owner test:** whether the firmware still purges a fixed amount after an AMS load with `L0`, and whether `M983.3` flow calibration / `M1015.4` air-printing detection need a purged nozzle. Two tower details not exercised before: the purge now starts on a nozzle `M620.15` cooled by `filament_cooling_before_tower` and reheats during the much longer wipe; on tower-interface changes `M620.13` stays a firmware purge.
- **D8 (large-tower warning):** not in this PR (left for PR 2).
