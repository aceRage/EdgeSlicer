# Plugin API changelog

Advertised as `orca.api_version` / `k_orca_api_version`. Plugins declare
`requires-orca-api` in PEP 723 metadata; a requirement newer than this build is refused.

## Calls that differ from OrcaSlicer

- `orca.host.plater().export_3mf_copy(path)` (Windows): same signature, `None` on success, `ValueError`
  for a path that does not end in `.3mf`, `RuntimeError` when the copy cannot be written. In EdgeSlicer
  the user is asked first (`PermissionError` on a no and in a slicing step; while the plugin loads
  `orca.host.plater()` itself raises `RuntimeError`), and the copy has no printer logins, addresses, serial numbers, account ids, local folders, print history or
  attached files. Save it in `orca.host.plugin.storage()` or the temp folder; there it is removed
  when the helper stops. Read it before the plugin ends, or rename it to keep it. On macOS and Linux the
  call raises `PermissionError`. See "Copies of the open project" in docs/HLSD/plugin-permissions.md.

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
  `PermissionError`; save downloads in `orca.host.plugin.storage()`. Exception (Windows): a write to
  Downloads, Documents, Desktop, Pictures, Music, Videos or a folder below them asks the user
  first and then works with Python's usual file functions. A no, a program or script name, and a
  write while the plugin loads raise `PermissionError`. Reading and listing there still need
  `fs_read`. See "Saving into the user's folders" in docs/HLSD/plugin-permissions.md.
- Hosted plugins (Windows): `tempfile` works; the temp folder is below the plugin's storage and
  is removed when the helper stops. `USERPROFILE` is set.
- `%TEMP%/orcaslicer_model` (Windows): has the sliced files of the open project, read only and as
  copies, under the plugin's own process number. Ask with
  `orca.request_permissions(fs_read=[os.path.join(tempfile.gettempdir(), "orcaslicer_model", "*")])`.

## 1.1.0

- Hosted G-code post-process (`psGCodePostProcess`) pins `ctx.gcode_path` to a working
  copy under the plugin's `plugin_data` folder. The helper never grants the original
  export directory. A write outside `plugin_data` raises `PermissionError` naming
  `ctx.gcode_path`. In-process fallback still points `ctx.gcode_path` at the export file.

## 1.0.0

- Initial advertised API: script capabilities and the Phase 3/6 host bindings.
