# Plugin API changelog

Advertised as `orca.api_version` / `k_orca_api_version`. Plugins declare
`requires-orca-api` in PEP 723 metadata; a requirement newer than this build is refused.

## Edge extensions (not part of the advertised version)

Feature-test these with `hasattr`, not `orca.api_version`:

- `orca.host.plugin.downloads_dir()`: `<storage>/downloads`, created on call.
- `orca.host.Plater.import_files(paths, title=None, source=None)`: adds files from the
  plugin's storage folder or a folder the user granted it (without the sandbox: any folder)
  to the plate after EdgeSlicer's checks and question. Returns
  `{"imported": [names], "skipped": [{"name", "reason"}], "cancelled": bool}`; raises
  `PermissionError` where imports are refused, `ValueError` on a bad call. Test with
  `hasattr(orca.host.Plater, "import_files")`. See docs/HLSD/plugin-permissions.md.
- OrcaSlicer's own hand-off works in hosted plugins: a `WM_COPYDATA` command line sent to
  the window with the `Instance_Hash_*` properties (Windows), and a start of the program
  `shutil.which("orca-slicer")` finds with model files. Both are `import_files` with its
  question; no program is started. See "Hand-off as to OrcaSlicer" there.
- Hosted plugins: writes outside the storage folder (and user grants) raise
  `PermissionError` naming `orca.host.plugin.storage()`; save downloads there.

## 1.1.0

- Hosted G-code post-process (`psGCodePostProcess`) pins `ctx.gcode_path` to a working
  copy under the plugin's `plugin_data` folder. The helper never grants the original
  export directory. A write outside `plugin_data` raises `PermissionError` naming
  `ctx.gcode_path`. In-process fallback still points `ctx.gcode_path` at the export file.

## 1.0.0

- Initial advertised API: script capabilities and the Phase 3/6 host bindings.
