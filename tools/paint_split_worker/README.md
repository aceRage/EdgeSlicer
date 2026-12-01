# edgeslicer-paint-split (the Paint Split worker)

The Paint Split cut engine (sparse nearest-skin field, Manifold booleans) ported to Rust and run out of process.
Design: `tests/design_paint_split_rust_worker.md`. P0 results: `tests/paint_split_rust_p0_results.md`.

**P1 (Windows):** `serve` (below), the C++ client `src/libslic3r/PaintSplitWorkerClient.*` behind the
`PaintSplitEngine` interface, and the CMake build (`cmake/EdgePaintSplitWorker.cmake`, option
`EDGESLICER_PAINT_SPLIT_WORKER`, ON when cargo is found). The exe installs next to `EdgeSlicer.exe`. EdgeSlicer uses it
only with Developer mode and Preferences > Develop mode > "Paint Split: external engine" on; it falls back to the
built-in engine when the worker is missing, crashes, hangs, answers another protocol, cannot do a request or returns a
mesh that is not closed (D3). The last failing request is kept in `%TEMP%\edgeslicer-paintsplit-failed` (a fixture:
`edgeslicer-paint-split run <dir>` replays it).

## serve (P1)

`edgeslicer-paint-split serve --dir <session_dir>`: JSON Lines on stdin/stdout, stderr = log (a panic hook writes the
panic and a backtrace there). The messages are listed at the top of `src/serve.rs`; file names are relative to the
session directory. The worker repairs the part on `load_part` (`src/repair.rs`, a port of `paint_split_repair`), keeps
it for the session, and honours `cancel` at its stage boundaries (the client kills it 3 s after a cancel with no
answer). `PSW_FAULT` (protocol, crash, hang, panic, badout, slow=<s>) injects the failures the tests check.

## What is ported

A line-by-line port of `src/libslic3r/PaintSplitField.cpp` (engine version 3, R3) and of
`paint_split_assign_nearest_multi` (`PaintSplit.cpp`):

| C++ | Rust |
|---|---|
| `PaintSplitOutside` flood grid | `field::Outside` |
| `AABBMesh` closest point | `bvh::Bvh` (own BVH, f64, median split, nearer child first) |
| `PsCone` (facet-normal branch) and the R3 tie rule | `field::Cone`, `Field::claim_f` |
| `PsField::eval` / `root` (Illinois regula falsi) | `Field::eval` / `root` |
| the coarse-to-fine sparse field and the closure pass | `field::nearest_cutter` |
| marching tetrahedra (Kuhn), exact roots | `field::nearest_cutter` |
| `ps_refine_near_skin`, `ps_taubin` | `refine_near_skin`, `taubin` (f32 arithmetic as in C++) |
| one-pass booleans (`^`, `-`, Decompose, BatchBoolean, Simplify) | `split::assign_nearest_multi` via `mf` (Manifold C API) |

**Not ported:** `paint_split_repair` (the part must be closed by index; the C++ dump gives the prepared part), the
dense OpenVDB path, regional cone normals (`cone_normal_mm > 0`), the claim cache, cancel, the `serve` protocol.

Every rayon collect keeps input order, so a run is deterministic (the C++ thread-local concatenation is not).

## Usage

```
edgeslicer-paint-split serve --dir <session_dir>
edgeslicer-paint-split run <fixture_dir> [--out <name>] [--threads <n>] [--no-claims] [--face-id]
edgeslicer-paint-split version
psm-compare oracle <fixture_dir> <run_a> <run_b>     # O1-O8 of design 2.5
psm-compare same <dir_a> <dir_b>                     # O9: bit identity
```

A fixture directory (written by the hidden C++ case `[PaintSplitWorkerDump]`) holds `manifest.json`, `part.psm`
(the closed part in the cut frame) and `surface.psm` (the region's surface, attribute = `facet_comp`). `run` writes
`<fixture>/<out>/{piece_K, body, loose_I, claim_K}.psm` and `result.json` (times per stage, peak RSS, the output
contract check). `[PaintSplitWorkerRef]` writes the same layout from the C++ engine.

`--face-id` takes provenance from Manifold's `faceID` (the import passes the triangle index and skips `AsOriginal`).
That changes which coplanar edges Manifold may collapse, so the default is the C++-identical import plus a centroid
lookup on the part.

Diagnostics (environment):
- `PSW_FAST_REST=1` splits the final rest from its own export instead of `Manifold::Decompose`, which costs
  O(components x mesh). The output is the same.
- `PSW_BVH_TIES=1|2` breaks equal-distance BVH ties by the lowest or the highest face index.
- `PSW_SHUFFLE_CLAIMS=<seed>` reorders the triangles of `--claims-from` claims.

## Protocol sketch (design 1.2-1.5; as built, see src/serve.rs)

- Transport: JSON Lines on stdin/stdout (one object per line), stderr = log; bulk meshes as `.psm` files in a
  per-session temp directory.
- `.psm`: `PSM1`, u32 version 1, u32 nv, u32 nf, u32 flags (bit 0 = per-facet i32 attribute), nv x 3 f32, nf x 3 u32,
  [nf x i32], crc32 of everything before it. Little-endian.
- C++ -> worker: `hello {protocol, client_version, max_threads, memory_mode}`, `load_part {part_id, mesh, surface,
  components}`, `claims {generation, part_id, comps, stage, skin}`, `split {generation, part_id, comps, skin, assign,
  claim_keys}`, `cancel {generation}`, `bye`.
- Worker -> C++: `hello {protocol, engine_version, build, features, threads}`, `progress {generation, stage, index,
  fraction}` at least every 2 s, `claims_result`, `split_result {pieces, body, loose, volumes, warnings, times,
  peak_rss_mb}`, `error {generation, code, bad_index, detail}`.
- Output contract: every returned mesh is closed by index after f32 rounding (each edge used exactly twice, no
  degenerate faces); attribute = source facet index, -1 on the cut face.

## Building

Toolchain: Rust 1.100.1 stable MSVC (`rust-toolchain.toml`), VS 2022, CMake 3.31.

Manifold **3.5.2** (the version `deps/Manifold/Manifold.cmake` pins) is built from the deps' own extracted source with
the C bindings on. The 3.5.2 C API needs `MANIFOLD_CROSS_SECTION=ON`; the `boolean2` backend avoids Clipper2. The
3D booleans are the same code as the deps build.

```
cp -r <deps>/build/dep_Manifold-prefix/src/dep_Manifold target/mf/src-3.5.2
cmake -S target/mf/src-3.5.2 -B target/mf/build-par0 -G "Visual Studio 17 2022" -A x64 \
  -DMANIFOLD_TEST=OFF -DMANIFOLD_PAR=OFF -DMANIFOLD_CROSS_SECTION=ON -DMANIFOLD_CROSS_SECTION_BACKEND=boolean2 \
  -DMANIFOLD_CBIND=ON -DMANIFOLD_DOWNLOADS=OFF -DBUILD_SHARED_LIBS=OFF -DMANIFOLD_DEBUG=OFF
cmake --build target/mf/build-par0 --config Release --parallel 12
cargo build --release
```

`PSW_MANIFOLD_DIR` / `PSW_MANIFOLD_SRC` override the build and source paths. For a `MANIFOLD_PAR=ON` build add
`-DMANIFOLD_PAR=ON -DTBB_DIR=<deps>/usr/local/lib/cmake/TBB` and set `PSW_TBB_LIB_DIR=<deps>/usr/local/lib`.

In the EdgeSlicer build, CMake builds Manifold 3.5.2 from the deps' cached tarball into
`<build>/paint_split_worker/manifold` and runs `cargo build --profile dist --locked` with `PSW_MANIFOLD_PREFIX` set to it.

`cargo deny check licenses bans sources` enforces the AGPL-compatible licence allowlist in `deny.toml`.
