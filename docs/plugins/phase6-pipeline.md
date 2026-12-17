# Phase 6 — Slicing pipeline plugins

Revision: Edge `feature/plugins-p6-pipeline`.
Plan: plugins plan section 8 (slicing pipeline). Catalog publishing is Phase 11. Infill
plugins (upstream #16941) and printer-agent hooks stay unwired.

All of this is compiled only when `EDGE_PYTHON_PLUGINS` is ON (default OFF). With it OFF, or
ON with no pipeline plugin selected, the G-code **config block omits** the five plugin keys
(`plugins`, `slicing_pipeline_plugin`, `print_plugin_config_overrides`,
`printer_plugin_config_overrides`, `filament_plugin_config_overrides`) when they are empty, so
the dump matches main. Empty is not nil, which is why `append_full_config` skips them
explicitly. Option definitions stay in `PrintConfig.cpp` so OFF still round-trips ON 3MFs and
presets. Startup never loads a pipeline plugin in golden or CI runs: a missing
`.install_state.json` sidecar means `enabled=false`.

## What was built

`SlicingPipelinePluginCapability` is hooked into Edge's print graph (`Print::process`) and
`PostProcessor.cpp` the way upstream OrcaSlicer does.

| Step | Where it runs | Sandbox |
|---|---|---|
| `posSlice` … `psSkirtBrim` | Slicing worker, live `Print` / `PrintObject` | **Unsandboxed in-process**, only for a plugin signed by a shipped publisher key with "Allow plugins on the early slicing steps" on (D2). No per-run prompt. The Home card says so. |
| `posSlice` for every other (hosted) plugin | **edge-plugin-host**, through a copy of the layers (proxied layer geometry, below) | OS sandbox. The edits are checked in EdgeSlicer before they touch the live layers. |
| `posPerimeters` … `psSkirtBrim` for a hosted plugin | not run | — |
| `psGCodePostProcess` | After G-code export | Audited. Write root is the exported G-code's folder only. UltraNet `{data_dir}/plugins` is denied. |

## Proxied layer geometry (2026-11-29)

A hosted slicing-pipeline plugin runs on `Step.posSlice` without the live `Print` leaving
EdgeSlicer (`src/slic3r/plugin/host/PluginHostLayers.hpp`). The slicing hook is now installed in
every ON build; without the early-steps preference it runs hosted plugins only.

1. **Snapshot** (slicing thread): per layer `print_z`, `slice_z`, `height`; per region its typed
   slices and resolved config; the object's id, name, bounding box, transformation and config;
   the print's full config (credentials removed, as for post-process). Slices travel as base64
   int32 rings. An object over 14 MiB of geometry, 100,000 layers, 256 regions per layer or
   with coordinates outside int32 fails the slice with a clear message (nothing partial).
2. **Helper**: `ctx.object` is an `orca.host.HostedPrintObject` with the same methods the
   posSlice samples use (`layers()`, `bounding_box()`, `trafo()`, `model_object().name`,
   `config_value()`; `Layer.regions()`, `print_z`, `make_slices()`, `lslices()`;
   `LayerRegion.slices` as a real `SurfaceCollection`, so `ExPolygon.offset/rotate/scale/translate`
   and `SurfaceCollection.set/append` work unchanged). `ctx.print` is `None`;
   `ctx.config_value()` reads the snapshot config; `ctx.cancelled()` is always false (a Stop
   kills the helper instead).
3. **Back in EdgeSlicer**: only the regions that changed and the layers whose `make_slices()` ran
   come back. Each is checked (known layer and region indices, each once; known surface types;
   at least 3 points per ring; at most 8x the points sent, or 2 million more; every point within
   the object's box grown by its own size plus 100 mm) and only when all of it passes are the
   slices replaced and `make_slices()` (with the island boxes) redone on the live layers.
   Contours are made counter-clockwise and holes clockwise; a ring with no area is dropped.
4. A plugin error, a hostile or malformed reply, a timeout (120 s) or a crash fails the slice
   with the reason; Stop while it runs cancels it.

Not proxied: `Layer.lslices()` edits (only `make_slices()` is replayed), perimeters, fills,
support layers, meshes and `ctx.print`. Orca's `fuzzy_slices`, `inset` and `twistify` samples
need none of these.

## Trust

A pipeline plugin must pass the Phase 5 check (signed by a trusted publisher, or pinned locally)
and the tree hash is re-checked before load **and** before `execute_capabilities_from_refs`
runs it.

Chosen semantics (documented because the plan allowed either):

| Situation | Slice / export |
|---|---|
| Plugin missing, inactive, or disabled | **Skip with a warning** (`BOOST_LOG_TRIVIAL(warning)` plus **stderr** on CLI), matching upstream `execute_capabilities_from_refs`. Headless `--slice` does **not** fail: that is the same skip-with-warning as the GUI. The GUI also warns on preset save / 3MF open (upstream #16929). |
| Plugin present but **untrusted** | **Fail** with a clear `SlicingError` / `ExportError`. Edge does not silently skip an untrusted package. |

Pipeline plugins cannot pop permission dialogs off the UI thread. Phase 4's worker-thread
deny-first behaviour is unchanged: an audited event on the slicing worker is denied and the
grant, if any, is posted asynchronously.

## Presets and 3MF

`slicing_pipeline_plugin` (capability names) and `plugins` (`name;uuid;capability` manifest)
are print options. They survive a project 3MF round-trip. Empty plugin keys are omitted from
project JSON so OFF profile bytes match main; a project load restores them to their defaults
so `has()` holds. `ConfigBase::collect_plugin_manifest` / `update_plugin_manifest` /
`unresolved_plugin_capabilities` rewrite the manifest when a resolver is installed (GUI).
Headless / CLI leave the stored `plugins` values as-is.

## Retry (upstream #17095)

Already on Edge: a post-process or plugin failure is an `ExportError`.
`SlicingProcessCompletedEvent::invalidate_plater()` is false, so Slice and Print can retry
without wiping the plate.

## Known limitations

- Early slicing steps run **in-process and unsandboxed** for signed plugins with the
  preference on. A trusted plugin can still corrupt the slice graph. Hosted plugins get
  `posSlice` only, through the checked copy above.
- A trusted plugin at `psGCodePostProcess` can rewrite the G-code inside the export folder.
- Phase 5 **evaluate-then-run TOCTOU** residual: the tree hash is re-checked in
  `execute_capabilities_from_refs` immediately before dispatch, but the files can still change
  between that `evaluate()` and the Python import / `execute()`.
- U1 test prints are required before any pipeline plugin is claimed to work.
- Smoke tests owed at merge: Mac GUI, Windows, Linux pkg, Flatpak. The Mac re-gate result is owed from Russ.

## Ported upstream PRs

- Pipeline capability + print-graph / post-process hooks (Orca slicing-pipeline work).
- #16929 — warn on preset save or 3MF open when a referenced plugin is missing.
- #17095 — Slice and Print can retry after a post-process or plugin failure (Edge already had
  the `ExportError` / `invalidate_plater` path; this phase adds the plugin call site).

Left out: #16941 infill plugins, printer-agent hooks, catalog.
