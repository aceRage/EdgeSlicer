# Design: consistent layer time (sheen consistency on silk / shiny filaments)

Date: 2026-12-16. Design only: no code, no build, no slicing, no printer contact. Code line numbers are from the main checkout at e7cad9f629 and are approximate ("~").

**Requirement (owner, 2026-12-16):** outer-wall speed, flow and temperature stay constant. This is not a decision. Every fallback that could break it is opt-in, off by default, and named as such in this document. There are exactly two: the outer-wall slowdown fallback (6.6, speed) and the nozzle temperature dip during long waits (6.4, temperature: with a rate-timed reheat the first wall after a wait can start below print temperature if the heater is slower than the rate says).

## 1. Summary

- **Goal.** Every layer within a few seconds of a target time T, on organic parts in silk / shiny filament, without changing how the outer wall is printed.
- **Why today's controls miss it.**
  - The filament cooling slowdown (`slow_down_layer_time`) is a floor, not a target, and it slows outer walls unless "Don't slow down outer walls" is on (per filament, default off).
  - Layer-time speed smoothing (`layer_time_speed_smoothing`) limits the change between neighbouring layers (default 25 %); it has no target. Two of its modes touch outer walls.
  - Minimum layer time pause (`min_layer_time_pause`, #846) parks and waits with a plain retract: no ooze control, no temperature control, and the head returns straight to the part.
  - The part fan is interpolated from the layer time, so a layer-time step is also a fan step.
- **Recommendation.** One new process mode, "Consistent layer time", with a per-layer solver that runs at the G-code stage where the exact layer time already exists. It spends or saves time in this order:
  1. speed of inner features (inner walls, sparse and internal solid infill, support body), both directions;
  2. a single-filament prime tower visit at the end of each layer: paced loops (extruding, speed chosen per layer), then
  3. a retracted wait over that tower for what is left, with an optional nozzle temperature dip for long waits;
  4. later, and only after a print test: structural controls (infill line multiplier / density range, inner wall range) chosen at slice time to waste less time on the tower.
- **Owner paths.** Path 3 (tower) is the workhorse and comes first. Paths 1 and 2 (infill and wall ranges) are kept, but as later phases: they change the part, need a slice-time predictor, and carry their own banding risk (4.2, 4.3).
- **Nothing about sheen is measured by us yet.** Section 3 separates facts from assumptions, and 9.1 proposes a test print that needs no code.

## 2. What exists today (read in the tree)

### 2.1 Cooling slowdown: `src/libslic3r/GCode/CoolingBuffer.cpp`

| Fact | Where |
|---|---|
| Per filament: `slow_down_layer_time` (default 5 s in the key; presets set their own), `slow_down_min_speed` (10 mm/s), `dont_slow_down_outer_wall` (default false) | `PrintConfig.cpp` ~9109, ~7818, ~3645; read at `CoolingBuffer.cpp` ~614-617 |
| A line is adjustable unless it is an outer wall and `dont_slow_down_outer_wall` is set | `CoolingBuffer.cpp` ~149-152, ~717-746 |
| Layer time is measured with acceleration by a private `GCodeProcessor` (`m_layer_timer`), per layer (owner decision 2026-11-22, Orca #17540) | `estimate_layer_time()` ~1022-1065 |
| The slowdown is searched with up to 8 estimates per layer and accepts 0.998-1.01 x target. A comment records a measured miss before the fix: a layer 2.5 % short came out 7 % long (10 mm cube, 300 mm/s2) | `slow_down_layer()` ~1067-1146 |
| The time used is the planning time: it leaves out Bambu firmware flush time (`;VG1` moves, `SYNC T` waits) on purpose | ~1062-1064 |
| Fan speed is interpolated between `fan_cooling_layer_time` and `slow_down_layer_time` from the layer time | `apply_layer_cooldown()` ~1253-1263 |
| It reports whether it slowed a layer (`last_layer_slowed_down`) to the next stage | ~522-530; `GCode.cpp` ~6728 |

### 2.2 Layer-time speed smoothing: `LayerTimeSpeedSmoothing.*`, `GCode/LayerTimeSpeedSmoothingFilter.*`

- Edge feature (inspired by BambuStudio PR #12224, which is still open upstream and only slows down). Keys `layer_time_speed_smoothing` (off / speed up excluding outer walls / speed up all / slow down), `_max_variation` 25 %, `_max_speedup` 100 %, `_max_slowdown` 200 %, `_max_time_increase` 20 %, `_slowdown_scope` (default: exclude outer walls). `PrintConfig.cpp` ~7650-7740; Speed page, group "Layer time control" (`Tab.cpp` ~3914).
- Pipeline stage after CoolingBuffer and before FanMover (`GCode.cpp` ~6768-6780).
- **It buffers the whole print** (about two copies of the G-code text in memory) because its neighbour band chains across layers. It rewrites F words only; fan lines are untouched.
- Reusable machinery: per-line eligibility by role, `scaled_feedrate()` (caps at the filament's maximum volumetric speed, floors at `slow_down_min_speed`), `solve_line_factor_for_target()` (bisects a per-line factor so the eligible lines alone bring a layer to a target time), and an "unreachable by design" report in a `LAYER_TIME_SPEED_SMOOTH` comment.
- Never retimed: overhang/bridge, ironing, top surface, support (speed-up modes), the prime tower (any mode).
- **Why it does not meet the goal:** a neighbour band, not a target; at 25 % a 10x spread still exists 9 layers later; "speed up (all)" and scope "all" change outer-wall speed; the fan still follows CoolingBuffer's per-layer time.

### 2.3 Minimum layer time pause: `GCode/MinLayerTimePause.*`, `GCode.cpp` ~11589-11670, `GCodeWriter::park_and_return()` ~1425

- Process key `min_layer_time_pause` (0-600 s, default 0), park position away / next to the prime tower / custom X/Y.
- The generator ends each eligible layer with a tagged park-and-return block; CoolingBuffer fills in `G4 P<ms>` for the shortfall or removes the block (shortfalls under 0.5 s are dropped). Not on layer 1 or in vase mode. G4 is counted in estimates since #852.
- The block: normal retract (`retraction_length`), lift, travel to the park point, dwell, travel back, unretract **at the point it left**, which is on the part.
- **What it lacks (the owner's complaint):** no extra retract, no wipe, no temperature change, the ooze formed during the wait is carried back onto the part, and the parked nozzle is not over anything that can take the ooze ("next to the prime tower" parks beside it, 10 mm clear).

### 2.4 Tower and cool-down code that can be reused

| Piece | State | Use here |
|---|---|---|
| Single-filament tower | `Print::has_wipe_tower()` (~9423) already returns true for one filament when `timelapse_type` is smooth. The Type 1 (Bambu) generator prints the tower on every layer then: `only_generate_out_wall()` (`WipeTower.cpp` ~7158), full depth, idle rib tower = a square of the minimum stable depth (~6340) | The hook for a "time tower". Type 2 (`WipeTower2`) with one filament: **not verified**, to be checked in the PR |
| Tower role protection | `erWipeTower` lines are never retimed by the smoothing filter | Pacing loops need their own tag so only they are retimed |
| U1 tower cool phases 1-3 (#1491, #1492, #1500, #1501, merged today) | `enable_pre_heating`, `hotend_cooling_rate` (default 2 C/s, shown for non-Bambu tool changers), `tower_precool_max_time` (15 s), a no-extrusion shuttle over the tower row timed from `(T - P) / rate`, in `WipeTower2::toolchange_Unload`; gated by `tower_precool_printer()` | The rate key, the shuttle generator, the "time from a rate, never a firmware wait" rule, the GUI gating pattern (`precool_field_use()`), the test file pattern |
| Bambu idle travel cooling | Travel over purge rows at `row length / cool-down time` (`WipeTower.cpp` ~2760-2844) | Model for a moving wait on the Type 1 tower |
| H2D ooze design | Finding: a run-in line on the tower before returning ("thinner string hits less"), `wipe_tower_interface_run_in` | Same idea for the return from a wait |
| Estimates | `M109` adds no time to the estimate; travel and G4 do | No firmware waits in this feature |
| Preview | "Layer Time" and "Layer Time (log)" colour views exist (`GCodeViewer.cpp` ~140-167, ~4453) | Add the target band |
| Measured hardware number | U1 hotend cools about 2 C/s with the tool mounted (owner, 2026-12-16) | Only measured rate we have |

## 3. Physics: what drives sheen, and what we actually know

| # | Driver | Mechanism | Status |
|---|---|---|---|
| 1 | Outer-wall speed and flow rate | Slower extrusion means more time in the hotend and less shear: glossier. Faster: more matte. | Vendor-documented (Bambu wiki "different gloss", read through a search summary, page itself not fetched). Common community knowledge. Not measured by us. |
| 2 | Nozzle temperature at the outer wall | Hotter is glossier; forum users report 5 C is visible on silk. | Community reports. Not measured by us. |
| 3 | Time since the layer below was printed at the same spot (the "revisit time") | Sets the surface temperature the new bead lands on, so its cooling rate, how far it flattens, and shrinkage. Bambu forum threads report bands that match the Layer Time preview exactly, one with a visible effect under about 15 s. | Community reports. Not measured by us. |
| 4 | Part fan | Cooling rate of the fresh bead. In our slicer the fan follows layer time (2.1), so a layer-time step is also a fan step. | Code fact; the size of the effect on sheen is assumed. |
| 5 | Nozzle history just before the outer wall | A long idle or a very slow feature leaves hotter, longer-soaked melt in the nozzle; a fast, high-flow feature leaves cooler melt. The first centimetres of outer wall differ. | Assumed. This is why the design conditions the nozzle before returning (6.4). |
| 6 | Local geometry | A thin tip holds less heat than a thick base at the same layer time; overhang angle changes fan and speed. | Assumed. Constant layer time is necessary, not sufficient. Out of scope. |
| 7 | Layer structure changes | A step in wall count or infill changes shrinkage and can draw a line (the "Benchy hull line" class of defect). | Known defect class; relevance to paths 1 and 2 is assumed, not tested. |

Consequences for the design:

- **Equalising time by changing outer-wall speed trades driver 3 for driver 1.** That is what the cooling slowdown does today and what Bambu's "smoothing wall speed along Z" does (a forum user reports it still changes the finish, only more gradually). Hence the requirement: add or remove time elsewhere.
- **It does not matter where in the layer the time is spent**, as long as each spot is revisited after the same interval. A wait on a tower is as good as extra infill for driver 3.
- **Revisit time is per spot, not per layer.** On a plate with several objects, or one object with several islands, the visiting order can change from layer to layer, which shifts an island's revisit time by up to the time of the others even when the layer total is constant. Ending every layer at the same place (the tower) makes the start of the next layer repeatable, which helps but does not guarantee the order. v1 states this limit; a fixed island order is a possible later step (D15).
- **The fan must be constant** across the layers the mode controls (6.5).
- **Constant time does not fix overhang, small-perimeter or curled-perimeter slowdowns** (`slowdown_for_curled_perimeters`, overhang speeds, small perimeter speed). Those change outer-wall speed by geometry and stay as they are. The tooltip says so; the mode does not switch them off.

## 4. Options evaluated

Time range is for one layer. "Sheen risk" is the risk that the control itself makes a visible change. All sheen ratings are assumptions until 9.1 is printed.

| # | Option | Time range | Sheen risk | Strength / weight / filament | Ooze risk | Complexity | Printers |
|---|---|---|---|---|---|---|---|
| A | **Inner-feature speed** (inner walls, sparse + internal solid infill, support body), outer wall untouched | About 0.5x to 3x of the inner features' share of the layer. Small on thin tips (little inner time), large on thick layers | Low. Driver 5 only (flow before the outer wall) | None | None | Low: the smoothing filter already does this against a band | All |
| B | **Owner path 3: single-filament tower**, paced loops (extruding at a chosen speed) | `L / v_max` to `L / v_min`. With 3 loops of a 35 mm square (about 410 mm): 4.6 s at 90 mm/s to 41 s at 10 mm/s | Low: nozzle keeps extruding; last loop at the outer wall's flow rate conditions the nozzle | Part unchanged. Filament: about 34 mm3 per layer for 410 mm at 0.42 x 0.2 mm, about 21 g of PLA over 500 layers. Bed space for the tower | None while extruding | Medium: tower hook exists for Type 1 (timelapse); pacing tag, speed solve, Type 2 check | All with a prime tower. Not vase mode, not by-object in v1 |
| C | **Owner path 3: wait over the tower** with retract, optional temperature dip, timed reheat, then re-prime on the tower | Unbounded | Medium: nozzle history changes (driver 5); mitigated by the paced loop after the wait | None | Low: ooze falls on the tower, the loop re-primes. Without a tower: as today | Medium: reuses the pause block and the U1 shuttle / rate code | Wait: all. Dip: non-Bambu and single-nozzle Bambu after a hand test; not H2D/H2C/H3C in v1 (8.4) |
| D | Off-part park (today's `min_layer_time_pause`), improved with extra retract and a return via a purge line | Unbounded | Medium-high: returns to the part with whatever formed at the nozzle | None | Medium | Low | All; the only choice without a tower |
| E | **Owner path 1: adaptive infill amount** (density range) | Up to the infill share x (max/min density). Zero on layers that are all walls or all solid | Low-medium: driver 7; infill shows through thin walls | Changes strength and weight per layer; max density costs filament | None | **High**: decided at slice time, before the exact time exists (5.2). Density changes break line stacking for grid, gyroid, honeycomb, cubic, lightning, adaptive cubic; only patterns whose layers cross the one below (rectilinear, aligned-crossing types) tolerate it | All |
| E2 | Infill **line multiplier** range (`fill_multiline`, exists at `PrintConfig.cpp` ~4529) | Steps of 1x, 2x, 3x of infill time | As E | Lines stay on the same centres, so stacking holds for every pattern; stronger infill | None | Medium-high: same predictor need, coarse steps (fine trim by A/B/C) | All |
| F | **Owner path 2: adaptive wall count** (inner wall range) | About one inner loop's time per step | **Medium-high**: changes the thermal mass right behind the outer wall and the shrink force on it (driver 7) | Changes strength; shifts infill area; interacts with top/bottom shell detection and "ensure vertical shell thickness" | None | **High**: decided at `posPerimeters`, before infill exists; everything downstream re-runs | All |
| G | Sacrificial copy / user-placed "cooling tower" object | Whatever the user models | Low | Wastes a whole object | Travel strings between objects | None (community practice today) | All |
| H | Ooze shield / draft shield as the time sink | Perimeter of the shield x speed range | Low for time; the shield also changes airflow around the part (driver 4) | Filament for a full-height shell | None | Medium | All |
| I | Infill pattern switching per layer | Unclear | As E | Unsupported lines between patterns | None | High, poor payoff | Rejected |
| J | Wall order (inner-outer vs outer-inner, infill first) | None | Order sets what precedes the outer wall (driver 5) | None | None | None: existing `wall_sequence`, `is_infill_first` | Recommend inner-outer or inner-outer-inner with the mode; tooltip only |
| K | Fan modulation instead of time (more fan on short layers) | None; compensates, does not equalise | **High**: fan is itself a sheen driver, and it is today's behaviour | None | None | Low | Rejected as the means; the mode holds the fan constant |
| L | Outer-wall speed (cooling slowdown, "speed up (all)", Bambu Z wall-speed smoothing) | Large | **Violates the requirement** | None | None | Exists | Opt-in emergency fallback only (6.6) |
| M | Slowly varying target (ramp) instead of one constant | Makes unreachable layers reachable at lower cost | Low if the ramp is slow (a gradient, not a band) | None | None | Low: the existing neighbour solver with a small variation | Fallback when a constant T costs too much (6.3) |
| N | Variable layer height to equalise | Small | High: layer height changes the surface | - | - | - | Rejected |

Prior art, facts only:

| Slicer | What it has | Source / status |
|---|---|---|
| Cura | Minimum layer time, minimum speed, "Lift Head": when the minimum speed is hit, the head lifts away and waits for the rest. Users report oozing/strings from it, and suggest adding a tower object instead | Ultimaker community threads (search summary). Setting key names not verified |
| PrusaSlicer / Slic3r | "Slow down if layer print time is below", "Enable fan if layer print time is below", minimum print speed. No wait, no target | Slic3r manual, Prusa knowledge base (search summary) |
| SuperSlicer | Same family; further keys not verified | Not verified |
| OrcaSlicer | The above plus "Don't slow down outer walls" (in our tree) | Our tree; Orca wiki |
| Bambu Studio | Same floor; "smoothing wall speed along Z" (changes outer-wall speed gradually). PR #12224 "layer time smoothing" (slow-down only, neighbour variation limit, keys `layer_time_smoothing*`) is open, not merged | PR page fetched 2026-12-16; forum thread for the Z smoothing |
| Kiri:Moto, ideaMaker, Simplify3D | Not checked | Not verified |
| Post-processing scripts | No constant-layer-time script found. A Bambu forum thread ("Park hotend for minimum layer time") asks for a park-and-wait; another notes layer time is not available to layer-change G-code | Search only |

Nobody found has a layer-time *target* that leaves the outer wall alone. Nothing here needs upstream code.

Links (search results and one fetched page, 2026-12-16):
- BambuStudio PR #12224, layer time smoothing (fetched): https://github.com/bambulab/BambuStudio/pull/12224
- Bambu wiki, different gloss (not fetched, HTTP 402): https://wiki.bambulab.com/en/filament-acc/filament/print-quality/different-gloss
- Bambu forum, banding caused by differences in layer time: https://forum.bambulab.com/t/banding-caused-by-differences-in-layer-time/22480
- Bambu forum, park hotend for minimum layer time: https://forum.bambulab.com/t/park-hotend-for-minimum-layer-time/70222
- Bambu forum, force constant outer wall speed: https://forum.bambulab.com/t/force-constant-outer-wall-speed-best-practice/98987
- Bambu forum, don't slow down outer walls with OrcaSlicer: https://forum.bambulab.com/t/dont-slow-down-outer-walls-w-orcaslicer-example/95201
- Ultimaker community, minimum layer time / minimum speed / lift head: https://community.ultimaker.com/topic/42881-min-layer-time-fan-speed-thresholdmin-speed-issue/
- Slic3r manual, cooling: https://manual.slic3r.org/expert-mode/cooling
- Prusa knowledge base, cooling: https://help.prusa3d.com/article/cooling_127569
- Orca wiki, material cooling: https://www.orcaslicer.com/wiki/material_settings/cooling/material_cooling

## 5. Architecture: two stages, because the exact time exists late

### 5.1 The stage mismatch

- Exact layer time (with acceleration, travel, retracts) exists only at G-code export, inside CoolingBuffer's timer.
- Wall count is fixed at `posPerimeters` and infill at `posInfill`, long before.
- Running the export twice (a pilot pass) to learn the times first looks unsafe: the generator carries writer, seam and tower state from layer to layer. This was judged from the pipeline's shape, not verified by trying it.

So:

| Stage | When | Controls | Accuracy |
|---|---|---|---|
| **G stage (exact trim)** | G-code pipeline, after CoolingBuffer | A inner-feature speed, B tower pacing, C/D wait | Closed loop on the layer timer: the same estimator the cooling slowdown uses. Target tolerance is met in the *estimate*; how well the estimate matches the printer is a separate question (11) |
| **S stage (coarse structure, later phases)** | Slice time, new step before `posInfill` (multiplier/density) or before `posPerimeters` (walls) | E2/E infill amount, F wall count | Open loop on a cheap predictor (path length / feed rate per role from the layer's slices). Error unknown until measured (PR 8). The G stage absorbs the residual |

The first PRs are G stage only. The mode is complete and useful without the S stage; the S stage only moves time from the tower into the part.

### 5.2 Where the G-stage solver lives

- A new mode of the existing filter stage (same pipeline slot, same line parser, same caps): "constant target" next to the neighbour-band modes. The two are mutually exclusive: with Consistent layer time on, `layer_time_speed_smoothing` is greyed and ignored.
- **Manual T: streaming.** Each layer is solved on its own as it arrives; no whole-print buffer. This is the low-RAM-safe path. Consequence: the total added time is known only at the last layer, so **the time budget and the ramp fallback (6.3) do not apply to a manual T**; the owner chose the number, and the summary and a notice report the added time afterwards.
- **Auto T: buffered** like the smoothing modes (two copies of the G-code text), because the feasible T, the budget and the ramp all depend on every layer. Proposed rule: in Low RAM mode auto T is refused with a notice asking for a manual T (how Low RAM mode treats the smoothing filter today was not checked).
- CoolingBuffer changes when the mode is on (6.5): outer walls non-adjustable, no slowdown below T's own controls, fan from T, and the pause block passed through for the solver to fill.

### 5.3 Cost

- Each bisection step is one timer run over one layer's G-code, as the cooling slowdown already does (up to 8 per slowed layer). Expect up to about 8 for the speed factor and about 4 for the pacing speed (pacing is nearly linear: the loop's length is fixed). Layers already inside the band cost one estimate.
- The cooling slowdown skips the estimate for layers longer than 1.1 x its threshold; the target mode cannot skip, so **every layer is estimated at least once**. Export time grows; by how much is not measured (PR 2 reports it).

## 6. Recommended design

### 6.1 Target

- `consistent_layer_time_target` in seconds; 0 = auto.
- Tolerance `consistent_layer_time_tolerance`, default 2 s (D2). A layer is "in band" when `|t - T| <= tolerance`.
- Per layer, with the structure fixed:
  - `t_fixed`: outer walls, overhang/bridge, ironing, top surface, support interface, purge tower, travel, retracts. Never retimed.
  - `t_min`: fixed + inner features at their fastest + tower loops at their fastest.
  - `t_max`: unbounded when a wait is allowed; else fixed + inner features at their slowest + loops at their slowest.
- **Auto T = the 90th percentile of `t_min` over the controlled layers** (`consistent_layer_time_auto_percentile`, D4). The largest `t_min` would be the smallest target every layer can reach, but on the parts this feature is for it is set by the base and costs too much (example below). Layers above the percentile are left long and shown as such.
- **Worked example (illustrative numbers, not a slice).** A 300-layer figure: 30 base layers at 120 s (80 s with inner features at their fastest), 170 body layers at 40 s (30 s fastest), 100 tip layers at 8 s. Unmodified total: 3600 + 6800 + 800 = 11 200 s (3 h 07 min).

  | Target rule | T | Layers in band | Total | Added |
  |---|---|---|---|---|
  | Largest `t_min` | 80 s | 300 of 300 | 24 000 s | +114 % (over a 100 % budget, so it would ramp) |
  | 90th percentile of `t_min` | 30 s | 270 of 300 (base stays 80-120 s, marked long) | 3600 + 270 x 30 = 11 700 s | +4 % |
  | Manual T = 40 s (the body's natural time) | 40 s | 270 of 300 | 3600 + 270 x 40 = 14 400 s | +29 % |

  So on a wide-base part a single constant T over the whole height is the expensive case, and the sheen step at the base-to-body transition remains either way (the base cannot be made faster without the outer wall). The useful result is a constant time over the body and tip, which is where organic parts show bands.
- **Z range.** `consistent_layer_time_start_layer` defaults to 2 but should normally be set above the solid bottom layers and any wide base; a later option is a height-range modifier that carries its own target (D4).
- T is clamped up to the largest `slow_down_layer_time` of the filaments in use, with a notice: the mode never undercuts the filament's cooling floor.
- Controlled layers: from `consistent_layer_time_start_layer` (default 2; the first layer has its own speeds) to the top. Not in vase mode. Not with by-object printing in v1 (notice).

### 6.2 Per-layer solver (G stage)

Input: the layer's cooled G-code, T, tolerance. Controls in priority order:

**Layer too long (`t > T + tol`):**
1. Tower loops at their fastest (they already are).
2. Speed up inner features: bisect a factor up to `1 + consistent_layer_time_max_speedup` (default 50 %, D5), each line capped by the filament's maximum volumetric speed.
3. Still too long: **unreachable**. Left as is, counted and shown (6.3). The outer wall is not touched.

**Layer too short (`t < T - tol`):**
1. Slow inner features: bisect a factor down to `1 / (1 + consistent_layer_time_max_slowdown)` (default 100 %, D5), floored at `slow_down_min_speed`. Modest on purpose (driver 5).
2. Tower pacing: choose the loop speed between the tower's normal speed and `consistent_layer_time_tower_min_speed` (default 10 mm/s). The last loop always runs at the outer wall's volumetric flow rate (conditioning) and counts as fixed time.
3. Wait for the remainder (6.4), if `consistent_layer_time_wait` allows it. Remainders under 0.5 s are dropped, as today.
4. Nothing left: **unreachable**, counted and shown.

Rules:
- Order 1 then 2 then 3 on the way up because 1 is free, 2 costs no extra filament (same loops, slower), and 3 is the only one with a thermal side effect.
- The solve is against the planning time, as the cooling slowdown is: Bambu firmware flush time never moves a line (owner rule, 2026-11-23).
- Each rewritten layer carries a comment: `;CONSISTENT_LAYER_TIME t_raw=.. t_out=.. target=.. speed=.. pace=.. wait=.. status=ok|long|short`.
- The print ends with a summary comment (also in the G-code header block): target, tolerance, layers in band (count and %), unreachable long / short, time added, tower filament. This is what the gate and the tests read.

### 6.3 When a layer cannot reach T

- **Never silent, never by touching the outer wall.** Same policy as the smoothing filter's "unreachable by design".
- Unreachable long layers (a wide base under a thin figure) keep their time. A slicing notice names the count and the Z ranges; the preview marks them (9.2).
- **Time budget (auto T only; needs the buffer).** `consistent_layer_time_max_time_increase` (default 100 %, D6). When holding T would add more than the budget, the mode switches from "constant" to "ramp": the target follows the layers with a small maximum change per layer (default 2 %, the existing neighbour solver with a tight band), so sheen changes as a slow gradient instead of a band, and the notice says so. The owner can raise the budget to force a constant T.
- The Slice summary shows the added time and the tower filament before printing.

### 6.4 Path 3 in detail: the time tower and the wait

**Tower**
- With the mode on and `consistent_layer_time_tower` on, `has_wipe_tower()` returns true for a single filament too, as it does for smooth timelapse. `enable_prime_tower` must be on; the mode's tooltip and a notice say so (D8: or switch it on automatically).
- **When printed:** on every controlled layer, as the last thing in the layer, so the exact shortfall is known and the next layer starts from the same place. On a multi-filament print the visit is added to the layer's normal tower work (the purge itself is never retimed).
- **Geometry:** constant on every layer so every loop is always supported: the tower's outer wall plus `consistent_layer_time_tower_loops` inner loops (default 2, so 3 loops; D9). Type 1: the smooth-timelapse path (`only_generate_out_wall`, full depth, minimum stable depth by height) extended with the inner loops. Type 2: the same through `finish_layer`; single-filament behaviour to be verified first.
- **Size:** the existing tower width and the stability minimum. Example, 35 mm square, 3 loops, 0.42 x 0.2 mm lines: about 410 mm, 4.6 s at 90 mm/s, 41 s at 10 mm/s, about 34 mm3 per layer (about 21 g of PLA over 500 layers). More loops or a wider tower buy more extruding range; the wait covers the rest for free.
- **Tags:** pacing loops carry their own marker so the solver retimes only them; purge lines keep `erWipeTower` protection. The conditioning loop is marked fixed.
- Smooth timelapse and the time tower share the tower; the timelapse wall counts as one of the loops.

**Wait (for what pacing cannot cover)**
- Sequence at the end of the layer: wipe and retract on the part as for any travel; travel to the tower; **extra retract** (`consistent_layer_time_wait_retract`, default 0 = the filament's normal retraction only, D11); wait **over the tower footprint**; unretract over the tower; paced loops (re-prime, wipe, conditioning loop last); travel to the next layer's first feature.
- **The head never returns from a wait straight to the part.** With a tower the loops come between. Without a tower (option D) the return is today's, and the tooltip says the tower is the recommended way.
- **Moving or standing:** default is a slow no-extrusion shuttle along the tower's wall (the U1 tower-cool shuttle; Bambu's idle travel cooling is the Type 1 model), so ooze is drawn into a thin string on the tower instead of a blob; estimate-exact because it is real moves. Standing `G4` is the fallback where the shuttle is not available (D10).
- **Temperature dip (opt-in, off by default, D12):** only for waits of at least `consistent_layer_time_dip_min_wait` (default 30 s). `M104 S<print - dip>` at the start of the wait; `M104 S<print>` placed `dip / hotend_heating_rate` seconds before the wait ends; **no `M109`, no firmware wait**: a firmware wait is invisible to the estimate and would break "within a few seconds". If the heater is slower than the rate says, the paced loops still run before the part is touched; that is the safety margin, not a guarantee.
  - Break-even: a dip of D degrees needs `D / cooling rate + D / heating rate` seconds to go down and back. At the U1's measured 2 C/s down and an assumed 3 C/s up, 20 C costs about 17 s. Below that a dip only disturbs the nozzle.
  - Rates: `hotend_cooling_rate` (exists, default 2), `hotend_heating_rate` (exists, hidden, no measured values). The dip stays greyed until the printer has both.
  - A dip is itself a nozzle-history change (driver 5). The conditioning loop is the mitigation; whether it is enough is a print test.
- **Reuse from the U1 tower-cool work:** the rate keys and `PreCooling::extruder_variant_value`, the shuttle generator, the `M400` + `M104` (never a wait) pattern, the cap idea (`tower_precool_max_time`), the GUI gating helper, `tests/fff_print/test_u1_tower_precool.cpp` as the test model. Not reused: the tool-change trigger and the standby logic (there is no tool change here).

### 6.5 Interaction with existing settings

| Setting | With the mode on |
|---|---|
| Cooling slowdown (`slow_down_layer_time`, `slow_down_min_speed`) | CoolingBuffer does not slow controlled layers; the mode brings them to T, and T is never below the filament's `slow_down_layer_time`. `slow_down_min_speed` stays the floor for inner features |
| `dont_slow_down_outer_wall` | Treated as on for controlled layers, whatever the filament says (the requirement). Shown as such in the filament page tooltip |
| Part fan | One value for all controlled layers: the filament's fan curve evaluated at T instead of at each layer's own time. Overhang/bridge fan rules unchanged. Needs CoolingBuffer to take the time from the mode; with auto T the value is written through a placeholder the solver fills |
| `min_layer_time_pause` | The mode's wait replaces it on controlled layers (same park code). A pause value above T is a config notice; it still applies on layers the mode does not control |
| `layer_time_speed_smoothing` | Greyed and ignored; its solver is reused for the ramp fallback |
| `slowdown_for_curled_perimeters`, overhang speeds, small perimeters | Unchanged; they vary outer-wall speed by geometry. Tooltip note |
| Pressure equalizer / extrusion rate smoothing | Runs before CoolingBuffer; unchanged. The solver rewrites F on inner features only, after it, as the smoothing filter does today |
| Smooth timelapse | Shares the tower |
| Spiral vase | Mode off |
| By-object sequence | Mode off in v1, notice |
| Multi-filament prints | Works; tool-change time is part of the layer and is fixed time. Layers with different numbers of tool changes raise T (auto) or go unreachable long |
| Mixed layer heights / per-nozzle process | Not in v1; notice (the tower layering there is already special) |

### 6.6 The one outer-wall fallback (opt-in, off)

`consistent_layer_time_allow_outer_wall_slowdown`, Developer mode, default off. Only when a layer is still below the filament's `slow_down_layer_time` after every other control, and no wait is allowed, outer walls on that layer may be slowed. CoolingBuffer runs before the solver and has already been told to leave the layer alone, so this slowdown has to be done by the solver itself (the same per-line factor, with outer walls made eligible for that one layer, floored at `slow_down_min_speed`). The layer is flagged `status=outer_slowed` in the comment, counted in the summary and marked in the preview. With a tower or a wait enabled this can never trigger.

**Recommendation (D7): do not add this setting.** It duplicates what switching the mode off gives, and a wait is always available. Without it, a layer with no tower and no wait can end under the filament's cooling time; that gets a notice.

The second opt-in that can break the requirement is the temperature dip (6.4): it is off by default, greyed without measured rates, and its tooltip must say that the wall after a long wait may start cooler than the print temperature.

### 6.7 Later phases: structure (owner paths 1 and 2)

Only after the print test (9.1) shows the tower approach works and the owner wants less tower time.

- **Predictor.** Per layer, from the slices: outer and inner wall length, fill area, role speeds, plus a calibration factor. PR 8 measures it against the processor's layer times on the gate models before anything depends on it.
- **Path 1, recommended form: infill line multiplier range** (`fill_multiline` min..max per layer): keeps every pattern's lines on the same centres, so stacking holds. A true density range is offered only for patterns whose layers cross the one below, and with a per-layer rate limit (default 5 points per layer) so there is never a step (driver 7).
- **Path 2: inner wall range** (`wall_loops` min..max): add-only above the configured count by default, at most one loop change per N layers, never fewer than 2 walls. Needs a hook where `PerimeterGenerator` reads `wall_loops`, and it changes everything downstream of perimeters. Highest risk of a visible line; last.
- Both feed the same T. The G stage trims what the predictor missed.

## 7. Settings

All process settings, Speed page, group "Layer time control". All Advanced unless noted. Off by default: with the mode off the G-code is identical to today.

| Key | Label | Default | Range | Notes |
|---|---|---|---|---|
| `consistent_layer_time` | Consistent layer time | off | bool | Greys `layer_time_speed_smoothing*`. Tooltip: for glossy / silk filaments; outer walls are never retimed; names the geometry slowdowns it does not cover |
| `consistent_layer_time_target` | Target layer time | 0 (auto) | 0-600 s | Auto is refused in Low RAM mode |
| `consistent_layer_time_tolerance` | Tolerance | 2 s | 0.5-30 s | |
| `consistent_layer_time_start_layer` | Start at layer | 2 | 2-1000 | |
| `consistent_layer_time_max_speedup` | Max inner speed-up | 50 % | 0-300 % | Inner features only |
| `consistent_layer_time_max_slowdown` | Max inner slowdown | 100 % | 0-500 % | Inner features only |
| `consistent_layer_time_tower` | Use the prime tower | on | bool | Needs `enable_prime_tower`; works with one filament |
| `consistent_layer_time_tower_loops` | Extra tower loops | 2 | 0-10 | |
| `consistent_layer_time_tower_min_speed` | Slowest tower speed | 10 mm/s | 2-100 | |
| `consistent_layer_time_wait` | Wait for the rest | over the tower | off / over the tower / away from the print | "Away" uses the pause's park settings |
| `consistent_layer_time_wait_retract` | Extra retraction while waiting | 0 mm | 0-10 | |
| `consistent_layer_time_max_time_increase` | Max print time increase | 100 % | 0-1000 % | Over it: ramp instead of constant |
| `consistent_layer_time_dip` | Cool the nozzle during long waits | 0 C (off) | 0-80 C | Greyed without both hotend rates; not on multi-nozzle Bambu. **Can affect outer-wall temperature after a wait** (6.6) |
| `consistent_layer_time_dip_min_wait` | Shortest wait to cool for | 30 s | 10-600 | |
| `consistent_layer_time_auto_percentile` | Auto target covers this share of layers | 90 % | 50-100 | Auto T only |
| `consistent_layer_time_allow_outer_wall_slowdown` | Allow outer wall slowdown as a last resort | off | bool | **Developer. Recommended: not added (D7).** The only setting that can touch outer-wall speed (6.6) |
| (later) `consistent_layer_time_infill_lines_max` | Up to this many infill lines | 1 (off) | 1-5 | Path 1 |
| (later) `consistent_layer_time_infill_density_max` | Up to this infill density | 0 (off) | 0-100 % | Path 1, crossing patterns only |
| (later) `consistent_layer_time_wall_loops_max` | Up to this many walls | 0 (off) | 0-10 | Path 2 |

Printer keys reused, no new ones: `hotend_cooling_rate`, `hotend_heating_rate` (needs a label and a place on Printer > Extruder for single-nozzle printers; today it is hidden).

The keys go into project files; older builds ignore unknown keys. Bambu-compatible export of the keys was not checked.

## 8. Printers

### 8.1 All printers
Inner-feature speed, tower pacing (any printer that can print a prime tower), wait with retract.

### 8.2 Type 1 tower (all Bambu Lab printers)
The smooth-timelapse precedent shows a single-filament tower on every layer is accepted there. Loops and pacing are plain `G1` moves.

### 8.3 Type 2 tower (U1 and other non-Bambu)
Single-filament `WipeTower2` is not verified. The U1 shuttle code is here.

### 8.4 Bambu firmware limits (what is and is not known)
- `G4` waits: used by `min_layer_time_pause`, which the owner test-printed (#846); on which printer is not recorded.
- Long idle while hot: whether any Bambu detection (clog, tangle, air-print, first-layer or spaghetti AI) reacts to a 30-60 s stationary or shuttling head mid-print is **unknown**. A moving, slowly extruding head (pacing) is the safest form; that is one more reason pacing comes before waiting.
- Temperature dip: on Bambu `M104 T<n>` addresses differently than on other firmware (noted at `GCodeProcessor.cpp` ~994) and multi-nozzle machines have their own pre-cooling pass (`PreCoolingInjector`). v1: dip only on non-Bambu printers and, after an owner hand test, on single-nozzle Bambu (`M104 S` with no `T`). Never on H2D / H2C / H3C in v1.
- Time accuracy: the estimate leaves out firmware flush time; on single-filament prints there is none.

## 9. Measuring, preview, tests

### 9.1 P0: a print test before any code (owner, about two prints)
A silk PLA part with a strong layer-time spread (a cone or a figure with a thin neck), three arms using only what exists:
- A: profile as is.
- B: "Don't slow down outer walls" on, `min_layer_time_pause` = the long layers' time, park "next to the prime tower".
- C: as B without the pause, plus a hand-placed sacrificial cylinder sized so the short layers take about as long as the long ones (emulates the time tower).
What it answers: does constant time with constant outer-wall speed remove the sheen bands at all (A vs C); how bad is the park ooze (B vs C). If C still bands, drivers 5/6 dominate and the feature would not deliver; stop there.

### 9.2 Preview
- Layer Time view: legend shows the target and the band; layers out of band get a marker colour at the ends of the scale.
- Summary line under the legend: target, % of layers in band, unreachable long / short, time added, tower filament.
- A layer-time strip beside the vertical slider: one tick per layer, the band as two lines, unreachable layers highlighted (D14; the strip is its own PR).
- With the mode off, the same summary shows the spread only (min / median / max, and the % within 2 s of the median): this makes "how inconsistent is this print" visible before anything is changed.

### 9.3 Catch2 (new `tests/fff_print/test_consistent_layer_time.cpp`, plus solver cases in `tests/libslic3r`)
- Mode off: G-code byte-identical to a run without the keys.
- Pure solver (no slicing): given fixed / flexible / pacing times, returns the factors and the wait in priority order; reports long and short unreachable; the ramp fallback respects the budget.
- **Outer-wall invariant:** with the mode on, every outer-wall move's feed rate and per-move extrusion (E delta per mm, not the E word: tower extrusion shifts absolute E) equal those of a reference slice with the mode off **and the cooling slowdown disabled** (`slow_down_layer_time` 0), for a pyramid and a cone, using a filament whose `dont_slow_down_outer_wall` is off. (A plain mode-off slice is the wrong reference: there CoolingBuffer slows the outer walls of exactly the short layers.) Also: no `M104`/`M109` between the start and end G-code unless the dip is on. This is the requirement as a test.
- Fan: one base fan value across controlled layers.
- Layer times: every controlled layer of a 20 mm cube + pyramid plate within tolerance by the processor (`WithinAbs`), tower on.
- Pacing: loop feed rates between the tower speed and the minimum; conditioning loop at the outer wall's volumetric rate; only tagged loops retimed; purge lines untouched on a two-filament case.
- Wait: sits between the last part extrusion and the loops; XY inside the tower footprint; no `M109` anywhere; dip lines only when the wait is long enough; reheat line `dip / rate` before the wait ends.
- No tower, wait "away": pause block as today, summary says so.
- Unreachable long layer: untouched, `status=long`, notice raised.
- Fallback off: no outer wall slowed even when a layer stays under `slow_down_layer_time`; fallback on: slowed and flagged.
- Vase, by-object, Low RAM + auto: mode off with the notice.
- Cases of 5 s or more carry `[slow]`.

### 9.4 G-code gate (`gcode-gate` skill, `GATE_EXTRA` cases)
- Standard set: IDENTICAL (CONFIG-ONLY where new keys are dumped).
- `clt_x1c_benchy_manual` (T manual, tower on), `clt_u1_benchy_manual`, `clt_voron_cone_auto`, `clt_x1c_2col` (two filaments), `clt_notower_wait`: each checked by the summary comment (in-band % at or above a stated number) and by the outer-wall invariant (outer-wall feed rates and per-move extrusion equal to a twin slice with the mode off and the cooling slowdown disabled; `gcode_cmp.py` would need a role-filtered compare for this, or the check lives in Catch2 only).
- `clt_off_*` twins: IDENTICAL to baseline.

## 10. PR plan

Small, one at a time; the first two make everything after them measurable.

| PR | Content | G-code effect | Measurable result |
|---|---|---|---|
| P0 | Owner print test (9.1). No code | - | Go / no-go |
| 1 | Layer-time spread summary: G-code comment + preview legend line, mode-independent | Comment only | Spread number for any file |
| 2 | Keys + G-stage solver with inner-feature speed only, manual T, streaming; CoolingBuffer guards (outer wall fixed, constant fan); per-layer comment; outer-wall invariant test | Only with the mode on | In-band % rises; export time delta reported |
| 3 | Wait for the remainder (reuses the pause block), "away" and "over the tower" where a tower already exists; extra retract | Mode on | In-band % near 100 on short-layer parts |
| 4 | Single-filament time tower on Type 1: loops, pacing tag, pace solve, conditioning loop, return rule | Mode on | Wait time drops; tower filament reported |
| 5 | Same on Type 2 (after verifying single-filament `WipeTower2`); shuttle instead of standing wait | Mode on | U1 gate case |
| 6 | Preview: band in the Layer Time legend, markers, slider strip | None | - |
| 7 | Auto T (buffered), time budget, ramp fallback, Low RAM rule | Mode on, auto | Auto equals the best manual T on gate cases |
| 8 | Temperature dip (opt-in), `hotend_heating_rate` shown; non-Bambu first | Opt-in | Hand test: ooze on the tower |
| 9 | Predictor measurement: predicted vs processor layer time, comment only | Comment only | Predictor error per gate model |
| 10 | Path 1: infill line multiplier range (then density range for crossing patterns) | Opt-in | Tower time drops |
| 11 | Path 2: inner wall range | Opt-in | - |

PRs 1-4 are the usable feature for the owner's case. 8-11 each wait for a print result.

## 11. Risks and what is not verified

- **The premise is untested by us.** No print shows that constant time with constant outer-wall speed removes the sheen bands on the owner's filaments. P0 first.
- **Estimate vs printer.** "Within a few seconds" holds in the slicer's estimate. Real layer time depends on firmware acceleration, input shaping and, on Bambu, anything the firmware does on its own. Not measured; a printer log comparison would be a hand test.
- **Nozzle history (driver 5).** Slow loops, waits and dips all change the melt before the outer wall. The conditioning loop and inner-outer wall order are the mitigations; their adequacy is assumed.
- **Print time.** A constant T near the longest layer can multiply the time of a part with a wide base and a thin top. The budget and ramp limit it, at the cost of a gradient.
- **Tower knocks and bed space.** A thin single-filament tower on a tall print is a failure point; the stability minimum depth applies, but tall organic prints are the worst case.
- **Bambu firmware reaction to long waits** is unknown (8.4).
- **Unreachable long layers** stay visible as a band; only speed-up of inner features (and later lower structure) can help, and never the outer wall.
- **Multi-object / multi-island plates:** constant layer time is not constant revisit time (3).
- **Export time and memory:** every layer estimated at least once; auto T buffers the print.
- **Paths 1 and 2** may themselves draw lines (driver 7) and break infill stacking; recommended forms avoid the stacking problem but not the shrinkage one.
- **Type 2 single-filament tower** and **`hotend_heating_rate` values** are unverified.
- **Prior art gaps:** Cura / SuperSlicer key names, Kiri:Moto, ideaMaker, Simplify3D, and the Bambu wiki page text were not verified first-hand.
- Nothing was sliced or built for this design. Line numbers are approximate.

## 12. Owner decisions

| # | Decision | Recommendation |
|---|---|---|
| D1 | Overall approach | G-stage solver first: inner-feature speed, then time tower pacing, then wait over the tower. Paths 1 and 2 as later, opt-in phases after a print test. |
| D2 | Tolerance default | 2 s. |
| D3 | Run P0 (three-arm print with existing settings) before PR 2 | Yes. PR 1 (measurement only) can start at once. |
| D4 | Auto T rule and Z range | 90th percentile of `t_min` (setting, 50-100; 100 = every layer reachable), start layer set above the base by the user. Layers above it stay long and are marked. A per-height-range target is a later option. See the worked example in 6.1. |
| D5 | Inner-feature limits | Speed-up 50 %, slowdown 100 %. Keep slowdown modest; the tower takes the rest. |
| D6 | Time budget default and what happens over it | Auto T only: 100 % added time; over it, ramp (2 % per layer) with a notice, instead of refusing or silently missing. A manual T has no budget, only an after-the-fact notice. |
| D7 | Outer-wall fallback setting (6.6) | Leave it out. A towerless, waitless layer can then end under the filament's cooling time, with a notice. Alternative: add it, Developer mode, off, implemented in the solver. |
| D8 | `enable_prime_tower` when the mode's tower option is on | Do not flip it silently: a notice with a one-click "Enable prime tower". |
| D9 | Tower loops default | 2 extra (3 loops). Fewer saves filament, more reduces waiting. |
| D10 | Wait style | Slow shuttle over the tower where the generator has it, standing `G4` otherwise. |
| D11 | Extra retraction while waiting | Setting, default 0; raise after the first hand test if the tower shows blobs. |
| D12 | Temperature dip | Opt-in, off; non-Bambu first; single-nozzle Bambu after a hand test; no multi-nozzle Bambu in v1. No firmware waits ever. |
| D13 | Relation to `layer_time_speed_smoothing` and `min_layer_time_pause` | Mutually exclusive with smoothing (greyed); the mode's wait replaces the pause on controlled layers. Both stay for users who do not use the mode. |
| D14 | Preview scope | Legend band + summary in PR 6; slider strip in the same PR only if small, else its own PR. |
| D15 | Fixed island / object order for constant revisit time | Not in v1; revisit after the first multi-object prints. |
| D16 | Path 1 form | Infill line multiplier range first (all patterns); true density range only for crossing patterns with a rate limit. |
| D17 | Path 2 | Add-only inner walls, rate-limited, last PR; skip if path 1 plus the tower is enough. |
| D18 | By-object, vase, mixed layer heights | Mode off with a notice in v1. |
| D19 | Fan while the mode is on | One value, the filament's curve at T. Alternative: a dedicated fan % setting for the mode. |
| D20 | Per-filament or process setting | Process (one preference for all filaments, as the pause is); a filament-side "recommend consistent layer time" flag for silk presets could come later. |
