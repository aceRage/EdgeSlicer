# Paint Split Rust worker, P0 results (go/no-go)

Date: 2026-11-29. Branch `feat/paint-split-rust-p0`. Measured on origin/main 8acdd35b34. #1236 (R4) merged during the
run and the branch has merged it since. R4 does not touch `PaintSplitField.cpp` or `paint_split_assign_nearest_multi`,
so the numbers stand. The post-merge check backs this: on the merged executable (job 2361) the fixtures dump
byte-identical, the fused_leg C++ pieces come out bit-identical to the pre-merge run, and cyl3 matches within C++'s
run-to-run noise (all of O1-O8 pass).
Design: `tests/design_paint_split_rust_worker.md` (P0, section 5; oracle, section 2.5). Crate: `tools/paint_split_worker/`.

**Verdict: the speed and build gates are met. The parity gate as written is not met.**
- O1-O3 and O8 hold on all six fixtures.
- O4-O7 as written hold on only 2 of 6: figure_head and sphere_band. Of the four fixture types the design names, 2 of 4.
- Rescoring O6 against C++'s own run-to-run noise gives 4 of 6, and 3 of 4 types. The Grinch fails either way.

**Recommendation: GO.** Every O4-O7 miss is the size of the C++ engine's own tie and order noise, not a port error.
Section 3 gives the evidence:
- the same Rust engine with only its BVH tie-break changed misses by more than Rust misses C++;
- C++'s own claims, shuffled, miss O7;
- C++ fails O6 against itself.

As written, the oracle cannot be passed by C++ against itself. It needs the P1 changes in section 6 before it can gate
anything. The owner decides D1.

| Gate (design 5, P0) | Result |
|---|---|
| O1-O3 and O8 on all fixtures | **pass**, 6 of 6 |
| O4-O7 on at least 3 of 4 fixtures | **not met as written**: 2 of 6 (figure_head, sphere_band). O6 fails on cyl3, resplit and the Grinch, where C++ fails it against itself too (section 3.4); the Grinch also misses O4 max (0.82 mm, BVH ties, section 3.2); fused_leg misses O7 (1.4 deg, Manifold triangle order, section 3.3). With O6 scored against C++'s run-to-run noise: 4 of 6. |
| Rust time at most 1.2x C++ | **pass**: 0.81x to 0.96x (Grinch 55.7 s against 61.1 s, medians of 3) |
| Incremental worker build under 2 min | **pass**: 2.1-2.8 s (release), 10.8 s (shipping profile: thin LTO, one codegen unit) |

The biggest finding is not about Rust. **About 39 s of the Grinch's 56-61 s Apply goes to one `Manifold::Decompose`**,
which costs O(components x mesh): the final rest has 922 specks. Splitting the rest from its own export gives the same
pieces in **19 s**, and with `MANIFOLD_PAR=ON` in **9.8 s** (section 4). That change works in C++ too.

---

## 1. What was built

- **`tools/paint_split_worker`** (Rust 1.100.1, MSVC, AGPL-3.0-or-later). It is a line-by-line port of
  `PaintSplitField.cpp` (engine version 3) and `paint_split_assign_nearest_multi`:
  - the flood grid;
  - the R3 cone gate (the facet-normal branch) and the tie rule;
  - the coarse-to-fine sparse field and its closure pass;
  - marching tetrahedra with Illinois roots;
  - the near-skin refinement;
  - pinned Taubin smoothing, in f32 as in C++;
  - the one-pass booleans: import with tolerance 1e-5 + `Merge` + `AsOriginal`, `Simplify(0.02)`, `^`, `-`,
    `Decompose`, `BatchBoolean`, the carry test, specks and the body rule.

  Further pieces:
  - `paint_split_worker run <fixture>` is the CLI.
  - `psm-compare` is the oracle (O1-O8, plus `same` for O9).
  - 3 cargo tests, plus 1 ignored timing test.
  - `deny.toml`, and a README with the protocol sketch.
- **Not ported** (outside P0's scope): `paint_split_repair` (the worker requires a part that is closed by index, which
  the C++ dump provides), the dense OpenVDB path, regional cone normals, the claim cache, cancel and `serve`.
- **The C++ side changes tests only.** `test_paint_split.cpp` gains two hidden cases:
  - `[.][PaintSplitWorkerDump]` writes the fixtures: `part.psm`, `surface.psm` with `facet_comp`, and `manifest.json`
    with the skin parameters, components and loops.
  - `[.][PaintSplitWorkerRef]` runs `paint_split_assign_nearest_multi` once per process on a fixture and writes its
    pieces, body, loose parts, claims, times and peak working set.
  - No shipped code changes. The edgebuild runs (jobs 2328, 2337, 2352) passed: libslic3r_tests `[PaintSplit]~[slow]`,
    3584 assertions in 26 test cases.
- **Manifold.** The Rust side links **Manifold 3.5.2** (the `deps/Manifold` pin), built from the deps' own extracted
  source:
  - with the C bindings on: `MANIFOLD_CBIND` needs `CROSS_SECTION=ON`, and the `boolean2` backend avoids Clipper2;
  - with `MANIFOLD_PAR=OFF`, as in deps;
  - with `/fp:precise`, as in the deps build. Only that flag was compared, against the deps' Debug configuration.
- **Proof that the Manifold layer matches.** Rust's booleans fed C++'s own claim (`--claims-from cpp1`) reproduce the
  C++ fused_leg pieces exactly: O4 Hausdorff 0, roughness equal.

## 2. Fixtures (shipped defaults: voxel 0.6, smoothing 0.5, skin smoothing 0.75, cone 75, Depth Unlimited)

| Fixture | Facets | Cut | What |
|---|---|---|---|
| cyl3 | 3,936 | 3 | two bands round a cylinder and its top cap, in one pass (exclusions) |
| fused_leg | 12,672 | 1 | a leg fused into a sack, with the paint line in the crease (the R3 gate) |
| figure_head | 2,838 | 1 | the union figure with a ponytail, the head painted |
| resplit | 13,226 | 1 | **cyl3's C++ body, split again** (design fixture 5; `paint_split_region` accepted it) |
| sphere_band | 159,200 | 2 | an r 30 sphere with a 5 mm equator band and a cap |
| grinch | 474,812 | 3 | the owner's `paintsplit_grinch.3mf` (a read-only copy); see below |

**The owner's Grinch cannot be Paint Split by the current engine's region step.**
- `paint_split_region` refuses all 478 picked patches with `NonManifold` ("The part is not a clean solid"). Yet the
  part itself is closed by index (`paint_split_repair`: no repair needed), and Manifold imports it without complaint
  in both engines. That points at the weld inside `extract_color_patches`, as design 0.2 infers.
- The existing hidden harness `[PaintSplitGrinchApply]` finds **0 regions** on this file (474,812 facets; #1228 used a
  455k-facet version).
- This is P-1's re-split refusal, seen on a real file. It was seen through the test harness, not the GUI, and it
  persists after R4 (re-checked on the merged executable).
- `paintsplit_grinch.3mf` is the only Paint Split model in `C:/Dev/EdgeSlicerTest/test_files` by name, so the other
  fixtures are synthetic.
- The fixture therefore labels the part's own facets by the colour covering most of each facet, and cuts the three
  biggest same-colour patches after the biggest one: 16,353 / 6,993 / 4,635 mm2, in one pass.
- The engine input is just as real; only the seam follows facet edges rather than the sub-facet paint.

## 3. Parity (oracle O1-O9, C++ run 1 against Rust run 1; "self" = C++ run 1 against C++ run 2)

| Fixture | O1 | O2 max rel. vol. | O3 | O4 cut-surface Hausdorff max (self) | O5 seam max, C++ / Rust (mm) | O6 facet overlap (self) | O7 roughness delta, deg (self) | O8 | O9 |
|---|---|---|---|---|---|---|---|---|---|
| cyl3 | ok | 1.2e-6 | ok | 0.019 (0.022) | 0.312 / 0.312 | 0.9922 (0.9982) | 0.04 (0.06) | ok | ok |
| fused_leg | ok | 7.3e-6 | ok | 0.014 (0.000) | 0.108 / 0.108 | 1.0000 (1.0000) | **1.36** (0.00) | ok | ok |
| figure_head | ok | 2.4e-8 | ok | 0.018 (0.018) | 0.056 / 0.056 | 0.9996 (0.9996) | 0.04 (0.02) | ok | ok |
| resplit | ok | 7.3e-5 | ok | 0.018 (0.022) | 0.022 / 0.022 | 0.9868 (0.9914) | 0.12 (0.06) | ok | ok |
| sphere_band | ok | 0 | ok | 0.000 (0.018) | 0.034 / 0.034 | 1.0000 (0.9992) | 0.00 (0.01) | ok | ok |
| grinch | ok | 1.5e-4 | ok | **0.823** (0.243), mean 0.0013 | 0.204 / 0.204 | 0.9807 (0.9652) | 0.12 (0.04) | ok | ok |

Tolerances: O2 max(0.5 %, 5 mm3); O3 1e-6 relative, as the design says (the oracle tool checks 1e-5, the engine's own
one-pass rule). The measured worst is 8.1e-7, on resplit, in both engines; the Grinch is 3e-10 even with its 922 specks
dropped. O4 0.3 mm max and 0.06 mm mean; O5 C++ + 0.02 mm; O6 99.9 %
overlap and skin area within 1 %; O7 ±1 deg. The full reports are `oracle_*.json` in each fixture's scratch directory.

### 3.1 The field port is faithful

- **Claims before the booleans, Rust against C++:**
  - Hausdorff 1e-12 to 6e-9 mm on cyl3, fused_leg, figure_head and sphere_band;
  - identical triangle counts (178,694 / 177,192 / 86,932 on cyl3; 77,126; 119,582; 215,918 / 538,796);
  - 2e-3 mm on cyl3 claim 0 and 6e-3 mm on resplit.
- **O9:** the Rust worker is bit-identical run to run on all six fixtures. C++ is not: its claims and pieces differ
  between runs, because the thread-local triangle order varies.

### 3.2 Grinch O4: the R3 tie rule depends on which BVH face wins a tie

- The Grinch claims differ by up to 0.82 mm, at 2,289 / 360 / 1,469 samples out of about 1.1M triangles.
- At every one of the worst points ds == du exactly (3.303 / 3.303 mm, 1.546 / 1.546 mm, and so on). That is the R3
  tie rule (`PsField::claim_f`). It decides by the normal of the U facet the AABB returns.
- When the nearest point is a vertex shared by several U facets, the facet that wins is just the first one the tree
  finds. AABBTreeIndirect's order and our BVH's order differ.
- **Proof** (`PSW_BVH_TIES`): the same Rust engine with only the tie-break changed (lowest against highest face index)
  differs from itself by up to **1.24 / 1.03 / 1.16 mm**, which is more than Rust differs from C++. Rust's default
  order gives the smallest difference from C++.
- So the Grinch O4 max is not a port error. The rule is ill-conditioned in both engines.

### 3.3 fused_leg O7: Manifold's output depends on triangle order

- The claims are the same geometry (Hausdorff 1e-11) in a different triangle order.
- With C++'s own claim triangles merely shuffled (`PSW_SHUFFLE_CLAIMS`, three seeds), Rust's booleans give a cut-face
  roughness of 20.04 / 19.60 / 19.51 deg, against C++'s 20.60. That spread is the same size as Rust's 21.97.
- Two of the three shuffles fail ±1 deg against C++ by themselves.

### 3.4 O6 as written fails C++ against itself

- The "set of source facets" overlap is below 99.9 % for C++ run 1 against C++ run 2 on cyl3 (0.9982), resplit
  (0.9914) and the Grinch (0.9652). Manifold retriangulates coplanar source facets differently from run to run.
- Rust is within that noise: 0.9922 / 0.9868 / 0.9807.
- Skin area per piece, the paint-count proxy, matches within 0.6 % everywhere (1 % allowed).
- By default Rust takes provenance (the source facet index) from a centroid lookup on the part. The oracle checks it
  with the same lookup, so that 100 % agreement is circular. The independent check is the cargo test
  `sphere_cap_and_band_one_pass`, which checks both modes geometrically on a sphere.
- `--face-id` takes provenance from Manifold `faceID` instead. It works (a cargo test checks it), but it needs a
  faceID-carrying import without `AsOriginal`, which changes how Manifold collapses edges between coplanar faces. It
  is not the default.

## 4. Time and memory

These runs are on this PC (32 threads). The engine time is `paint_split_assign_nearest_multi` against `assign_nearest_multi`,
median of 3, the engines interleaved. The local edgebuild slot was compiling during most runs, which loads both
engines alike.

| Fixture | C++ s (runs) | Rust s (runs) | Rust / C++ | Rust PAR=ON s | Peak RSS C++ / Rust MB |
|---|---|---|---|---|---|
| cyl3 | 0.79 (0.95, 0.79, 0.74) | 0.76 (0.93, 0.76, 0.70) | 0.96 | 0.52 | 211 / 199 |
| fused_leg | 0.28 | 0.26 | 0.95 | 0.18 | 76 / 54 |
| figure_head | 0.37 | 0.35 | 0.96 | 0.22 | 97 / 75 |
| resplit | 0.45 | 0.43 | 0.96 | 0.31 | 125 / 106 |
| sphere_band | 4.57 (3.96, 4.57, 5.12) | 3.71 (3.62, 3.71, 4.27) | 0.81 | 2.17 | 345 / 355 |
| **grinch** | **61.13** (56.72, 63.12, 61.13) | **55.74** (56.19, 55.74, 51.56) | **0.91** | **46.45** | **1,663-1,670 / 1,754-1,760** |

**Grinch stages, s.** Field, mesh and smooth are summed over the three claims, which run in parallel.

| Stage | C++ | Rust |
|---|---|---|
| field (setup + sparse field) | 19.2 | 6.4 |
| mesh (MT + refinement) | 5.1 | 2.0 |
| smooth | 1.1 | 0.5 |
| booleans, imports and exports (wall) | 47.3 | 52.5 |

The Rust boolean wall breaks down as follows. Manifold is lazy, so each stage is forced where it is timed.

| Rust boolean stage | PAR=OFF | PAR=ON |
|---|---|---|
| part import | 0.97 | 0.36 |
| claim import + Simplify | 3.7 | 1.7 |
| `rest ^ claim` + Decompose (3x) | 3.2 | 2.0 |
| carry test | 0.26 | 0.26 |
| union + `rest - piece` (3x) | 6.5 | 1.0 |
| **final `rest.Decompose()`** (922 specks + body + 2 loose) | **38.9** | **39.5** |

- Rust's own BVH makes the field about 3x faster than AABBMesh. The booleans are the same library and cost the same.
- **`Manifold::Decompose` is O(components x mesh)** (`constructors.cpp:455`: one full pass over the vertices and faces
  per component).
  - The rest is only exported, never cut again. Splitting it from its own export (`PSW_FAST_REST`, union-find on the
    exported triangles, then the same speck rule) gives identical pieces, body and loose parts: O1-O8 all pass against
    the normal Rust run, with volumes equal to 1e-14.
  - Grinch: **57.9 s down to 19.2 s**, and **9.8 s** with PAR=ON.
  - The same change fits C++ `paint_split_assign_nearest_multi` directly (**estimate**: a similar 3x on this file).
- **MANIFOLD_PAR=ON (TBB)** is measured on the Rust side, with the same 3.5.2 library linked against deps' static TBB:
  - Grinch booleans 52.4 to 42.5 s; synthetic fixtures 0.6-0.7x their engine time;
  - with the fast rest split, booleans 14.6 to 5.3 s.
  - C++ would see the same library speed-up (**estimate**, not measured: it needs a deps rebuild with TBB on every
    platform).
- **Memory.** This is the first measurement for Paint Split.
  - Peak working set on the Grinch is 1.66-1.67 GB for C++ and 1.75-1.76 GB for Rust (+5 %; 1.83 GB with PAR=ON).
  - The C++ figure includes the test executable's own baseline. That was not measured; the small fixtures suggest
    about 20 MB (**estimate**). Rust's extra is probably its f64 triangle copies in the BVHs (**inferred**).
  - In a worker, the 1.7 GB peak would leave EdgeSlicer's process.
- **Process overhead.** On the Grinch the worker's file I/O is 0.01 s to load and 0.29 s to write, including 3.2M
  claim triangles. The whole process takes 56.5 s against 55.7 s of engine time.

## 5. Build, crates, licences

**Build times on this PC**

| Build | Time |
|---|---|
| Manifold 3.5.2 C library, once (`target/mf`, cmake + MSBuild, 12 jobs) | 18 s |
| Clean worker (deps cached) | 8.5 s |
| Incremental after an edit to `field.rs`, release profile | **2.1-2.8 s** |
| Shipping profile (thin LTO, one codegen unit), clean / incremental | 15.4 s / 10.8 s |

All builds ran with `nice -n 10 cargo ... -j 12`, outside every C++ build directory.

**Crates.** `cargo deny check licenses bans sources` passes with the owner's allowlist: MIT, Apache-2.0, BSD-2/3,
Zlib, ISC, Unicode-3.0 and MPL-2.0. The worker crate itself is private and ignored. The graph:

| Crate | Licence |
|---|---|
| rayon 1.12, rayon-core, crossbeam-* | MIT OR Apache-2.0 |
| serde 1.0.229, serde_json 1.0.154, serde_core/derive, itoa | MIT OR Apache-2.0 |
| zmij | MIT |
| memchr | Unlicense OR MIT |
| anyhow | MIT OR Apache-2.0 |
| crc32fast | MIT OR Apache-2.0 |
| build: cc 1.12, find-msvc-tools, shlex | MIT OR Apache-2.0 |
| proc-macro2, quote, syn | MIT OR Apache-2.0 |
| unicode-ident | (MIT OR Apache-2.0) AND Unicode-3.0 |

**D6: manifold-csg / manifold3d (Apache-2.0 OR MIT) were evaluated and not used.**
- `manifold-csg-sys` 3.5.106 pins Manifold **v3.5.5** (not 3.5.2), with carry patches.
- It `git clone`s Manifold at build time and turns TBB on by default.
- Its static external-library path requires a Clipper2 library.
- Its hand-written FFI declares 3.5.5-only symbols.
- The 3.5.2 C API cannot set `MeshGL64::tolerance` before `Merge`. That is the import EdgeSlicer does, so a 30-line
  C++ shim (`shim/psw_manifold.cpp`, built with the `cc` crate) makes that one call. Everything else goes through
  hand-declared 3.5.2 C API functions (`src/mf.rs`).

**Toolchain.** No toolchain gaps: VS 2022 and `C:/Dev/tools/cmake-3.31.8` covered the C++ parts, and nothing was
installed.

## 6. What P1 should change in the plan

1. **Take the rest-split speed-up in C++ now.** Replace `rest.Decompose()` in `paint_split_assign_nearest_multi` with
   one export and our own components.
   - It is language-independent: about 3x on the Grinch, with identical output.
   - It weakens the speed case for the worker. The worker's case rests on isolation, real cancel and iteration time,
     as the design says.
   - The piece-side `Decompose` (3.2 s, 123 returned components) has the same shape.
2. **Make the R3 tie rule order-independent in both engines.** At a U vertex or edge, use every adjacent facet, as the
   cone's vertex branch already does. Until then no BVH can match AABBTreeIndirect within O4's 0.3 mm on real models.
3. **Sort claim triangles canonically before the Manifold import, in both engines.** This makes C++ deterministic (O9)
   and removes Manifold's order sensitivity from O7.
4. **Redefine O6.** Use per-piece skin and cut-face area plus paint counts, or overlap computed on coplanar groups. Score
   O4, O6 and O7 against the C++ run-to-run spread, measured each time.
5. **Manifold for the worker:**
   - build 3.5.2 with `MANIFOLD_CBIND=ON`, `CROSS_SECTION=ON` and `CROSS_SECTION_BACKEND=boolean2`, either as a deps
     variant or from the worker's CMake target;
   - keep the shim;
   - do not depend on manifold-csg-sys.
   - P4 needs this recipe on Mac and Linux too.
6. **MANIFOLD_PAR=ON is an owner call, and it is worth it.** It saved 20 % of the Grinch engine time on top of today's
   pipeline, and halved it after item 1. For C++ it means a deps rebuild with TBB; the worker can turn it on alone.
7. **Provenance:** keep the centroid lookup on the part. faceID needs an import without `AsOriginal` and changes
   coplanar collapses.
8. **Repair:** port `paint_split_repair` (the closed-by-index shortcut first) before `serve`. The worker refuses open
   parts today.
9. **Memory:** P1's client must not hold the part twice. Both engines peak at about 1.7 GB on the Grinch.
10. **Fixtures:** the owner's current Grinch needs P-1 before the C++ region step accepts it. Until then, keep the
    per-facet fallback (`PSW_GRINCH_FACETS`) in the dump.

## 7. Reproduce

```
# fixtures (edgebuild-built libslic3r_tests)
PSW_DUMP_DIR=<dir> PAINT_SPLIT_GRINCH=<copy of paintsplit_grinch.3mf> [PSW_GRINCH_FACETS=1] libslic3r_tests "[PaintSplitWorkerDump]"
# C++ reference, one process per run
PSW_FIXTURE=<dir>/<fixture> PSW_OUT=cpp1 libslic3r_tests "[PaintSplitWorkerRef]"
# Rust
paint_split_worker run <dir>/<fixture> --out rust1        # PSW_FAST_REST=1, PSW_BVH_TIES=1|2, --claims-from cpp1
psm-compare oracle <dir>/<fixture> cpp1 rust1
psm-compare same <dir>/<fixture>/rust1 <dir>/<fixture>/rust2
```
