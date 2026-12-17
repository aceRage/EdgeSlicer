# Design: Preview post-processed G-code (pop-out viewer)

Date: 2026-12-01. Design only: no code, builds or PRs yet.
Owner request (2026-12-01): users can't see what post-processing does. Classic scripts (`post_process`) and the Python plugin post-process step run at export, so the Preview tab shows the G-code from before they ran. Owner chose a pop-out viewer: a "Preview post-processed G-code" action runs post-processing on a temp copy and opens the result in a separate G-code viewer window, so the project stays as it is and before and after can be compared side by side.

Sources read: local checkout at 132fce4228 for the slicer and GUI code, and `origin/main` at f99d759986 for the plugin code (the local checkout is behind it; the staged-file path of 7c06cc962c and the hosted posSlice step are only on origin/main). Line numbers are from those two revisions.

## Summary

- The request is right for non-Bambu printers only. For Bambu printers EdgeSlicer already post-processes the G-code in place right after slicing and re-reads the moves, so the normal preview already shows the result (and there is no "before" left to compare with).
- The old stand-alone G-code viewer app mode is dead code. What works today is `EdgeSlicer.exe <file.gcode>`, which starts a normal EdgeSlicer in "preview only" mode. The pop-out is therefore a second EdgeSlicer process with three existing or new switches, not a new window class.
- A preview run that tells scripts "this is a preview, skip your side effects" can't be the run Export reuses. This document recommends a flagged dry run that Export never reuses silently, plus an explicit "Export this previewed G-code" action (D4).
- PR 1: classic scripts, the pop-out and the preview environment variable. PR 2: plugins get `ctx.is_preview` (API 1.2.0). PR 3: explicit export of the previewed file, the hint notification and the lightweight viewer start.

## 1. Today's flow

### 1.1 Where post-processing runs

Everything goes through `run_post_process_scripts()` in `src/libslic3r/GCode/PostProcessor.cpp:417`. It runs the classic scripts first (every non-empty line of every `post_process` value), then the plugin dispatcher if `slicing_pipeline_plugin` is non-empty and a dispatcher is registered. There are four call sites:

| # | Call site | Printers | When | File the scripts edit | `host` | Output name |
|---|---|---|---|---|---|---|
| 1 | `BackgroundSlicingProcess.cpp:260` | Bambu only (`is_BBL_printer()`) | right after `export_gcode`, at slice time | the plate's temp G-code, in place (`make_copy = false`) | `File` | the temp path itself |
| 2 | `BackgroundSlicingProcess::finalize_gcode()` `:875` | non-Bambu, "Export G-code file" | at export | a copy, `<temp>.pp` (`make_copy = true`) | `File` | the final export path |
| 3 | `BackgroundSlicingProcess::prepare_upload()` `:1021` | non-Bambu, print host upload of a plain G-code | at upload | a `.upload.xxxx` copy in the system temp folder | the print host's name (`OctoPrint`, ...) | the upload name |
| 4 | `Plater::export_3mf` `Plater.cpp:27260` via `post_process_packed_gcodes()` | non-Bambu, G-code packed in a `.gcode.3mf` | when the 3MF is written | a `.pp` copy per plate | `File` | the 3MF path; a script rename is ignored |

Notes:

- Site 1 calls `Print::reload_gcode_moves()` afterwards (`Print.cpp:9558`), so for Bambu printers the Preview tab already shows the post-processed moves. If the script fails, `invalidate_gcode_export_from_worker()` forces a fresh export next time.
- Sites 2 to 4 leave the viewer's file alone on purpose: the preview memory-maps the unprocessed temp G-code and `m_gcode_result` holds line offsets into it (comment at `:871`).
- `prepare_upload` skips scripts when the upload is a 3MF (already done at site 4) and for Bambu printers (already done at site 1).
- A failure is rethrown as `ExportError` (Orca #17095), which does not invalidate the plate, so the user can retry.
- The CLI call at `Snapmaker_Orca.cpp:7016` is commented out: the CLI never runs scripts.

### 1.2 What a classic script gets

- One argument: the path of the G-code file to edit in place.
- The whole print config as `SLIC3R_*` environment variables (`config.setenv_()`), plus `SLIC3R_PP_HOST` and `SLIC3R_PP_OUTPUT_NAME`. These are set on the EdgeSlicer process itself (`boost::nowide::setenv`), so they are process-wide and stay set after the run.
- A rename channel: the script may write one line to `<gcode path>.output_name`. For `File` a bare file name is joined to the export folder; an absolute path must have an existing parent folder.
- Windows (`run_script`, `:128`): `CreateProcessW`, wait without a time limit, exit code only. Stderr is not captured and there is no cancel. `.pl` goes through a bundled perl, `.bat` through `cmd.exe /C`.
- macOS and Linux: `$SHELL -c "<script> '<path>'"`, stderr captured and added to the error text.
- The `canceled` callback is only checked before the plugin step, never while a classic script runs.

### 1.3 What a plugin gets (origin/main)

- `run_post_process_plugins()` in `src/slic3r/plugin/PluginHooks.cpp` builds a `SlicingPipelineContext` with `step = psGCodePostProcess`, `gcode_path`, `host`, `output_name` and `full_config`; `ctx.print` and `ctx.object` are null.
- A hosted plugin (the normal case) runs in `edge-plugin-host` through `PluginHostClient::execute_post_process()`. Since 7c06cc962c the G-code goes by file with no size cap: EdgeSlicer stream-copies it into the plugin's storage folder as `post_process-<id>-<random>.gcode`, only that name crosses the channel, the helper runs the plugin on it in place and answers `gcode_file = true`, EdgeSlicer copies it back and removes the staged copy on every exit. The old inline path failed above 16 MiB.
- The config goes over as a snapshot with credentials removed. The timeout comes from `execute_timeout_ms(true, gcode_path)`.
- A plugin failure, an exception or a deleted G-code file becomes `RuntimeError`, then `ExportError`.
- Which plugins this matters for (from `tests/research_orca_plugin_compat.md`): OrcaBricks and Layer Time Smoother are `psGCodePostProcess` plugins, so their effect is invisible in today's preview on non-Bambu printers. Twistify, Inset and Fuzzy Slices are listed there and in `docs/plugins/phase6-pipeline.md` as `posSlice` plugins; that step is inside slicing, so the normal preview should already show them. This differs from the owner's example (Twistify), and commit 7c06cc962c names all three as hitting the old post-process size cap, probably because every selected pipeline plugin is also called at `psGCodePostProcess`. To verify per plugin in PR 2 which step does the visible work.

### 1.4 Side effects today

- Scripts: rename through `.output_name`; anything else a program can do (upload to a printer, write a log or a sidecar file next to the output, open a window, delete or move the G-code, which is reported as an error at `:349`).
- Plugins: `orca.host.ui.push_notification`, report windows (`create_window`, `create_dock_panel`), files in the plugin's storage folder (Layer Time Smoother stores a layer-time preview there, OrcaBricks opens an HTML report from its notification), and lifecycle events.
- EdgeSlicer itself: `PlateHistoryRecorder::record_export`, the `GCodeExportFinished` lifecycle event, "G-code file exported to ..." status. None of these belong in a preview run.

## 2. The viewer

### 2.1 What is left of the G-code viewer app mode

- Dead: `GUI_App::m_app_mode` is always `Editor` (`GUI_App.cpp:1845`; the constructor argument is commented out). The `--gcodeviewer` CLI option is commented out (`PrintConfig.cpp:14629`), `start_as_gcodeviewer` is commented out (`Snapmaker_Orca.cpp:1738`, `:2343`, `GUI_Init.cpp:50`), and `init_menubar_as_gcodeviewer()` is `#if 0`. `is_gcode_viewer()` checks remain but never fire.
- `start_new_gcodeviewer()` in `src/slic3r/Utils/Process.cpp:202` still exists but starts `bambu-gcodeviewer.exe`, which is not built or shipped (the install folder holds only `EdgeSlicer.exe` and `crashpad_handler.exe`). It must not be used as it is.
- Alive: preview-only mode. `EdgeSlicer.exe file.gcode` with only G-code arguments sets `params.input_gcode` (`Snapmaker_Orca.cpp:2084`); `GUI_App::post_init` then calls `Plater::load_gcode()` (`Plater.cpp:24135`). Drag and drop and File > Import do the same in a running instance.

### 2.2 What `load_gcode` does

- It closes the current project (`close_with_confirm`, `new_project`) and sets `m_only_gcode`. This is why the pop-out can't be the same window: opening the result in the running instance would replace the user's project.
- It loads the settings from the G-code's config block into the presets, under a `SelectionExportBlocker` so the selection is not remembered.
- It runs `GCodeProcessor::process_file()` on the file and shows the result in the normal Preview tab: libvgcode toolpaths, layer and move sliders, all colour schemes, the legend with time estimates from GCodeProcessor (normal and stealth), filament length, weight and cost computed from the file, bed type from the file. The sidebar is disabled, Prepare is blocked with the "Preview only mode" notice, and F5 reloads from disk (`reload_gcode_from_disk`).
- Limits: the time estimate comes from EdgeSlicer's own processor reading the edited file. If a script breaks the comments the processor relies on (layer change, feature type, the config block), colours by feature and estimates degrade. This is honest (it is what the printer gets), but the viewer should say so (see 3.6).

### 2.3 Opening a second window

- A second process is the only option that needs no new viewer code: `EdgeSlicer.exe --no-single-instance --no-hub [--datadir <same>] <file.gcode>`.
  - `--no-single-instance` is required. With the "single instance" preference on, a plain launch hands the file to the running window (`InstanceCheck.cpp:428`), which would load it there and close the project. `InstanceRouting::split_command_line` already understands the switch.
  - `--no-hub` is required so the viewer never starts or takes over the phone hub (`RemoteHub::init_hub_mode`).
  - `--datadir` must be passed on when the parent runs on a non-default data folder (test copies), as `relaunch_slicer()` does.
  - `SNORCA_HIDDEN=0` must be set for the child, as `relaunch_slicer()` does: the child inherits the parent's environment, and `resolve_hidden_start` puts that variable and the "start hidden" preference ahead of the command line. Without it a preview started from a hub-started or start-hidden slicer would open with no window.
  - `--no-hub` only stops the copy from starting or taking over the hub; it still joins a running hub as a client. To verify in PR 1: under `--pp-preview` the instance does not register with RemoteAccess (so the phone app does not list it) and neither restores nor overwrites the project strip's `session.json`.
- `start_new_slicer_or_gcodeviewer()` already takes `extra_args` and `own_exe`; a new `start_gcode_preview_instance(path, title)` can call it with `NewSlicerInstanceType::Slicer` and `own_exe = true`. macOS goes through `open -n -a <bundle> <file> --args ...`, Linux through the AppImage path when `APPIMAGE` is set.
- Multiple Platers already exist in one process (project strip, #920), but a project slot can't be shown beside another one, so it does not give a side-by-side view. Not chosen; kept as a fallback (D2).
- DPI and theme: the second process is the full application reading the same `EdgeSlicer.conf`, so it has the same theme, language and per-monitor DPI handling. No new widgets are needed apart from a title and a banner.
- Costs of a full second instance (to verify in PR 1, reduce in PR 3): several seconds of start-up, it loads the plugin runtime and network agent, checks for updates, may show start-up dialogs, and writes `EdgeSlicer.conf` on exit (window position, possibly the recent-files list). Two instances on one data folder already happen today with "New Window", so this is not a new class of problem.

## 3. Proposed design

### 3.1 What the user sees

1. Slice a plate on a non-Bambu printer whose process has scripts or post-process plugins.
2. Choose "Preview post-processed G-code".
3. A progress notification "Running post-processing for the preview..." with Cancel.
4. A second EdgeSlicer window opens in preview-only mode on the result, titled "Post-processed preview - <project> - plate N". The main window is untouched and still shows the G-code from before post-processing.
5. On failure nothing opens; an error notification shows which script or plugin failed and its output.

### 3.2 Entry points

- **File > Export > "Preview post-processed G-code"** (PR 1). Enabled when the current plate is sliced, the printer is FFF and non-Bambu, and `post_process` has a non-empty line or (plugins build) `slicing_pipeline_plugin` names a capability. The greyed tooltip says why ("No post-processing is set up", "Slice the plate first", or for Bambu "The preview already shows post-processed G-code for this printer").
- **A hint notification on the Preview tab** (PR 3): after a slice with post-processing set up on a non-Bambu printer, once per project session: "This preview does not include post-processing. Preview post-processed G-code". This is the discoverable entry; the menu item alone will not be found.
- **The same item in the Slice/Export button drop-down** (`MainFrame::m_print_select`): not recommended. That list is the action the big button performs and is mirrored by `PrintSelectKeys`; adding a non-export action there costs more than it gives (D7).
- **Automatic** ("open the post-processed preview after every slice"): not recommended. It would run user scripts on every slice and open a second process each time (D8).

### 3.3 The preview run

A new `GUI::PostProcessPreview` helper (in `src/slic3r/GUI`), run as a worker job so the UI stays live:

1. Take the current plate's `Print` (must have `psGCodeExport` done), its `full_print_config()` and its temp G-code path (`PartPlate::get_tmp_gcode_path()`).
2. Make the preview folder: `<system temp>/edgeslicer_pp_preview/<main pid>/<plate>-<counter>/`.
3. Stream-copy the temp G-code to `<preview folder>/<final file name>.gcode`, where the final file name is what Export would propose (`finalize_output_path` on the default output name). The copy is the working file; the viewer's mapped file is never touched.
4. Call `run_post_process_scripts()` on that copy with `make_copy = false`, `host = "File"`, `output_name = <preview folder>/<final file name>.gcode` and the new preview option set.
5. On success, record the cache entry (3.5) and start the viewer process on the file.

Why the output name points into the preview folder: scripts that parse the name still see the real file name, and scripts that write a sidecar next to `SLIC3R_PP_OUTPUT_NAME` write into the temp folder instead of the user's export folder. A `.output_name` rename is read, shown in the result notification ("the script would rename the file to X") and otherwise ignored.

API change in libslic3r: add a small options struct instead of another positional argument, for example

```cpp
struct PostProcessOptions { bool preview = false; };
bool run_post_process_scripts(std::string &src_path, bool make_copy, const std::string &host, std::string &output_name,
                              const DynamicPrintConfig &config, std::function<bool()> canceled = {}, const PostProcessOptions &opts = {});
```

and add `bool preview` to `GCodePostProcessPluginFn` (PR 2).

### 3.4 The preview flag

**Scripts (PR 1).** A new environment variable `EDGESLICER_PP_PREVIEW`, set to `1` for a preview run and to `0` for every real run. It must be written on every run: the variables are process-wide and sticky, so a variable that is only set for previews would leak into the next real export. OrcaSlicer and PrusaSlicer scripts don't know it and behave as at export; that is the compatibility position, and it is why the run happens on a copy with a temp output name. The `SLIC3R_PP_` prefix is avoided so a later upstream variable of the same name can't mean something else (D5).

**Plugins (PR 2).** `SlicingPipelineContext` gets `bool is_preview` (false everywhere except a preview run), bound as `ctx.is_preview`, sent as one more field of the post-process IPC message, and `k_orca_api_version` goes to 1.2.0 with a line in `docs/plugins/api-changelog.md`. Guidance for plugin authors: skip notifications, report windows and history writes when `getattr(ctx, "is_preview", False)` is true. The `getattr` form keeps one plugin file working on OrcaSlicer, which has no such field. Hosted plugins already work on a staged copy inside their own storage folder, so they can't touch the export folder in either mode.

**EdgeSlicer's own side effects.** A preview run records no plate history, fires no `GCodeExportFinished` event and adds nothing to the recent files of the main window.

**Serialising runs.** `config.setenv_()` and the three `SLIC3R_PP_*`/`EDGESLICER_PP_*` writes are process-wide, and a hidden project can be exporting while the shown one previews (project strip P4). Add one process-wide mutex around the body of `run_post_process_scripts_impl` (environment writes plus script and plugin run). This also closes an existing race between two projects exporting at once. The wait for the mutex must itself honour `canceled()`, and the progress text must say what it waits for: a preview script with no time limit would otherwise hold up another project's export or a Bambu slice-time post-process without explanation.

### 3.5 Caching and reuse at export

The task brief asked for the preview result to be cached and reused by Export so post-processing never runs twice. Those two wishes conflict with the preview flag:

- A flagged run told scripts and plugins to skip their side effects, with a temp output name and host `File`. If Export silently reused that file, the upload, the report, the rename and the real output name would never happen.
- An unflagged run that Export reuses fires the side effects at preview time (a script that uploads to the printer would upload on "Preview").
- Scripts are opaque: nothing guarantees the same input gives the same output (Fuzzy-style randomness, timestamps), so "it would have produced the same file" can't be assumed either way.

Recommended (D4, option A):

- **Cache for re-opening only.** Key: the plate's G-code export timestamp (`step_state_with_timestamp(psGCodeExport)`) plus size and modification time of the temp G-code, the `post_process` lines, `slicing_pipeline_plugin`, `plugins`, the three plugin override keys, and the tree hash or version of each named plugin. A second "Preview post-processed G-code" with the same key and the file still present opens the viewer at once with no run. Any re-slice or change of those settings drops the entry and its folder.
- **Export always runs for real**, exactly as today. The viewer banner says so: "Export runs post-processing again. Scripts that are random or time-based can give a different file."
- **Explicit reuse (PR 3): "Export this previewed G-code..."** in the result notification of the main window. It copies the cached file to a path the user picks, with the removable-media check of `copy_file`. It is offered for plain `.gcode` only, and the dialog states that export-time actions of the scripts (rename, upload, reports) do not run. This gives "what I checked is what I print" without a hidden change of meaning.

Option B, for the owner to weigh: no flag at all; the preview is a real `File` run against a temp name, and Export to file reuses it when the key matches. It gives silent no-double-run, but side effects fire on Preview, the output name the script saw is wrong, and it can't cover print host uploads (other `host`) or packed 3MFs.

### 3.6 The viewer process

- Command line: `EdgeSlicer.exe --no-single-instance --no-hub --pp-preview "<title>" [--datadir <dir>] <file.gcode>`.
- `--pp-preview` (new, PR 1) marks the instance as a post-process preview:
  - window title and a persistent banner: "Post-processed preview of <project>, plate N. This is a temporary copy.";
  - Export, Send and Print actions are disabled (the file is a dry-run copy; exporting it from here would bypass the wording of 3.5);
  - the file is not added to recent files and the instance does not save the session or preset selection;
  - if the processor finds no layers or no feature comments, the banner adds: "The script changed comments the preview relies on; colours and estimates may be incomplete."
- PR 3 makes the flag also skip what a viewer doesn't need (plugin runtime, network agent and device discovery, update check, start-up tips), to cut the start-up time. PR 1 measures the start-up time first; if it is under about 3 s this part of PR 3 can be dropped.
- Security: the G-code's config block contains `post_process` and plugin names. Preview-only mode never slices or exports, so nothing runs from it. This must stay true; the test plan checks it.

### 3.7 Errors, cancel, large files

- **Errors.** `run_post_process_scripts` already throws `ExportError` with the script line, exit code and (macOS/Linux) stderr, or the plugin's message. The preview job shows it as an error notification with "Copy details"; the main project is not invalidated and nothing opens. PR 1 adds stderr capture on Windows (pipe on `CreateProcessW`), because without it a Windows user sees only "Error code: 1".
- **Cancel.** Today a classic script can't be cancelled (Windows waits without limit). PR 1 changes `execute_process_winapi` to wait in 200 ms steps and end the child process when `canceled()` turns true, and does the same in the POSIX loop. The script is started in its own job object (Windows) or process group (POSIX) so its children end with it. This applies to export too, which is an improvement there. Plugins: `canceled` is tested before each plugin, but `execute_post_process()` is not given the callback and blocks on the helper's answer; `PluginHostClient` has a cancel path for its jobs (the hosted posSlice step passes one). To verify whether a Stop reaches a running post-process job; if not, PR 2 passes the callback through.
- **Large files.** The copy uses libslic3r's `copy_file` (the streamed `stream_copy_regular_file` is plugin IPC code and is not in a flag-off build). Plugins have no size cap since 7c06cc962c. The viewer process holds its own GCodeProcessor result, so a 500 MB G-code costs roughly the same memory again as the main preview; Low RAM mode users get a one-line warning in the progress notification above a size threshold (suggest 300 MB). Disk: one extra copy per cached plate; refuse to start below 2x the G-code size free in the temp folder.
- **Timeouts.** None for classic scripts (same as export); the Cancel button is the way out.

### 3.8 Bambu `.gcode.3mf`, plain `.gcode`, plates

- **Bambu printers**: no pop-out. The main preview already shows post-processed G-code (site 1). The action is greyed with that explanation. A "before" view for Bambu would need the slicer to keep the pre-script copy; left as an option (D3), not planned.
- **Non-Bambu, plain G-code**: the pop-out mirrors site 2 (`File`).
- **Non-Bambu, `.gcode.3mf`** (site 4): the same scripts run with host `File` per plate, so the pop-out of a plate shows what would be packed. The viewer opens the plain `.gcode`, not a 3MF.
- **Non-Bambu, print host upload** (site 3): the real run uses the host's name as `SLIC3R_PP_HOST`. The preview uses `File`; scripts that branch on the host can differ. The banner does not try to explain this; the documentation line does. An option for later: let the preview use the configured print host's name (D9).
- **Plates**: the current plate only, one viewer per plate, cache per plate. "All plates" would start one process per plate and is not offered.
- **SLA**: not applicable.

### 3.9 Temp files

- Owner: the main process. Layout `<system temp>/edgeslicer_pp_preview/<main pid>/<plate>-<counter>/`.
- Deleted when the cache entry is dropped (re-slice, settings change, project close) and at exit. Deletion is one folder at a time, only after checking that the path is inside the preview root, and failure is tolerated: on Windows the viewer may still have the file mapped (to verify whether the mapping blocks deletion).
- Sweep at start-up: remove `<root>/<pid>` folders whose process is gone and that are older than a day. The viewer never deletes anything.
- Closing the main window does not close open viewers; their files go at the next sweep.

## 4. Plan

### PR 1: classic scripts and the pop-out

- `PostProcessOptions` and `EDGESLICER_PP_PREVIEW` (0/1 on every run); process-wide mutex around the run.
- Windows stderr capture; cancel for classic scripts on all platforms.
- `PostProcessPreview` job: copy, run, cache for re-open, temp folder ownership and sweep.
- `start_gcode_preview_instance()` in `Process.cpp`; `--pp-preview` switch (title, banner, actions disabled, no recent file, no session save).
- File > Export > "Preview post-processed G-code" with the enable rules and tooltips of 3.2.
- With plugins compiled in and a post-process plugin selected, PR 1 runs it too (it is part of `run_post_process_scripts`), unflagged; the menu tooltip says plugins may show their reports. PR 2 adds the flag.
- No G-code change: a gcode-gate identity run is expected to be clean.

### PR 2: plugins

- `ctx.is_preview`, the IPC field, `GCodePostProcessPluginFn` argument, API 1.2.0, changelog and plugin author note.
- EdgeSlicer suppresses `push_notification` and window creation from a hosted plugin during a preview run unless the plugin declares it handles previews (D6), so plugins that ignore the flag don't pop reports on every preview.
- Plugin identity in the cache key.
- Update the gcode_stamp sample test to assert the flag.

### PR 3: polish

- Hint notification on the Preview tab.
- "Export this previewed G-code..." (explicit reuse).
- Lightweight viewer start under `--pp-preview`, if PR 1's measurement says it is needed.

## 5. Decisions for the owner

| # | Question | Recommendation |
|---|---|---|
| D1 | Bambu printers: the preview already shows post-processed G-code. Grey the action with an explanation? | Yes. |
| D2 | Pop-out as a second EdgeSlicer process (`--no-single-instance --no-hub --pp-preview`) rather than a project-strip slot or reviving `bambu-gcodeviewer.exe`? | Second process. |
| D3 | A "before post-processing" view for Bambu printers (keep the pre-script copy)? | Not now. |
| D4 | Reuse at export: A = flagged dry run, Export always re-runs, explicit "Export this previewed G-code"; B = unflagged real run silently reused by Export to file. | A. |
| D5 | Script flag name `EDGESLICER_PP_PREVIEW` (0/1 always set) rather than `SLIC3R_PP_PREVIEW`? | `EDGESLICER_PP_PREVIEW`. |
| D6 | During a preview, suppress notifications and windows of plugins that don't declare preview support? | Yes. |
| D7 | Also add the action to the Slice/Export button drop-down? | No. |
| D8 | Preference "open the post-processed preview after every slice"? | No. |
| D9 | Preview with the configured print host's name as `SLIC3R_PP_HOST` instead of `File`? | No; `File` in PR 1. |
| D10 | Disable Export/Send/Print in the preview window? | Yes. |
| D11 | Ship PR 1 running post-process plugins unflagged (plugins builds only), or hide the action for plugin-only setups until PR 2? | Run them; plugins builds are flag-off in releases. |
| D12 | Fix Windows stderr capture and script cancel in PR 1 although they also change export behaviour? | Yes. |

## 6. Risks

- **Scripts with real side effects** (upload to a printer, start a print, send a message). Old scripts ignore the flag and will do it on Preview. Mitigation: the first use shows a one-time confirmation ("Preview runs your post-processing scripts now, on a temporary copy. Scripts that upload or start prints will do that too."), the temp output name, and the documented variable. This risk can't be removed for opaque scripts.
- **Scripts that rename, move or delete the G-code.** Already an error at export (`:349`); the same check applies and nothing opens. Writes next to the output name land in the preview folder.
- **Scripts that find the project or output folder another way** (hard-coded paths) still write there.
- **Plugins not honouring the flag**: reports and notifications on each preview, and storage writes (Layer Time Smoother's stored layer-time data would be overwritten by a preview run; harmless but visible). D6 covers the UI part.
- **Preview differs from the real export**: other host name (uploads), other output name, random scripts, and Export re-running. Stated in the banner; D4's explicit export is the way to print exactly what was checked.
- **Second instance on the same data folder**: config written by two processes, start-up dialogs, plugin helper started twice, crash reporting sessions. `--pp-preview` narrows this; PR 1 must list what the viewer instance still writes.
- **Single-instance hand-off regressions**: if `--no-single-instance` is ever dropped from the spawn, the G-code loads into the main window and closes the project. Covered by a unit test on the argument list.
- **The run mutex**: a long or hung preview script blocks every other post-processing run in the process (another project's export, a Bambu printer's slice-time step) until it ends or is cancelled.
- **Environment leak**: a missed `EDGESLICER_PP_PREVIEW=0` on a real run would make flag-aware scripts skip their work at export. Covered by a test that runs preview then export and checks the variable.
- **Killing a script on cancel** can leave a half-written copy; it is a temp file and is discarded.
- **Temp files left behind** by a crash or an open viewer; covered by the sweep.
- **macOS**: `open -n` argument passing and the sandbox/quarantine behaviour of a second instance need a Mac hand test (Mac session).

## 7. Test plan

Unit (`libslic3r_tests`, `slic3rutils` tests):

- `run_post_process_scripts` with `preview = true`: a test script records its environment; assert `EDGESLICER_PP_PREVIEW=1`, `SLIC3R_PP_HOST=File`, output name inside the preview folder. Then a real run: assert `0`.
- `.output_name` written during a preview: returned for display, not applied.
- Failing script: `ExportError` carries exit code and stderr on Windows and POSIX.
- Cancel: a script that sleeps 60 s ends within 1 s of `canceled()` turning true; child process gone.
- Script deletes the file: the existing error, no viewer start.
- Two concurrent runs (preview and export) are serialised and each sees its own variables.
- Cache key: changes with re-slice timestamp, a `post_process` edit, a plugin list edit; unchanged otherwise.
- Spawn arguments: contain `--no-single-instance`, `--no-hub`, `--pp-preview`, `--datadir` when set, and the file last; the child environment has `SNORCA_HIDDEN=0`.
- Temp sweep: removes dead-pid folders older than a day, keeps live ones, never leaves the preview root.
- PR 2: hosted gcode_stamp sample sees `ctx.is_preview` true in a preview and false at export (20 MiB staged round trip as in `tests/slic3rutils/test_plugin_ipc.cpp`); API version 1.2.0 advertised; a plugin without the attribute still runs.

G-code gate: `gcode-gate` identity against the shared baseline for PR 1 and PR 2 (no slicing change expected).

Owner hand test (test copy, non-Bambu profile such as U1 or a Voron):

1. Process with a script that appends `; hello` and inserts an `M117` per layer; slice; File > Export > Preview post-processed G-code. A second window opens with the edited G-code; the main window is unchanged and still editable.
2. Run it again without re-slicing: opens at once, the script does not run again (script writes a counter file).
3. Change the script line; run again: the script runs again.
4. A script that exits 1 with a message on stderr: the error notification shows the message; no window opens.
5. A script that sleeps: Cancel ends it.
6. "Single instance" preference on: the preview still opens in its own window and the project stays open.
7. Bambu printer: the action is greyed with the explanation.
8. Export after a preview: the script runs again with the real output name and `EDGESLICER_PP_PREVIEW=0`.
9. Dark and light theme, 150% and 200% scaling: title and banner fit.
10. Plugins build (PR 2): OrcaBricks on a two-colour plate with a prime tower. The preview shows the brick tower; no report notification during the preview; Export still shows it.
11. Close the main window with a preview window open, restart: the old preview folder is gone after a day or at the next sweep.

Mac hand test (Mac session): steps 1, 4, 6 and 9.

## Addendum 2026-12-01: post-processing after slicing (implemented first)

Owner decision 2026-12-01: before the pop-out, add the preference "Run post-processing after slicing (the preview shows the result)", on by default for every printer; a user turns it off for a script that misbehaves. Branch `feat/postprocess-after-slicing`. The pop-out (PR 1-3 above) stays a later option; with the preference on it is only needed for a side-by-side "before" view.

### Behaviour

- Preference `post_process_after_slicing` (Preferences > Slicing & Presets > Slicing, default true; AppConfig default written on first start). Not a config key: it never reaches presets, projects or G-code.
- On: every FFF printer post-processes like Bambu printers did (site 1 in 1.1): right after `export_gcode`, scripts then plugins run in place on the plate's temp G-code, `reload_gcode_moves` re-reads the preview's moves and line offsets from the edited file, and the run is recorded on the Print (`Print::post_process_gcode_after_slicing`, shared with the CLI and the tests).
- Off: non-Bambu printers go back to the old split (sites 2-4 run at export, upload and packing). Bambu printers keep post-processing after slicing either way (their send path relies on it); the tooltip says so.
- The preference is latched on each plate's Print on the UI thread in `BackgroundSlicingProcess::apply()` (`Print::set_post_process_after_slicing`), like the filament-prices preference. A change invalidates only `psGCodeExport`, and only for a non-Bambu printer with something to run, so a re-slice just re-exports. Preferences calls `post_slice_state_change_update()`. `PartPlate` sets it before `set_gcode_file_ready()` so loaded G-code is not thrown away.

### No double run

- `Print::record_gcode_post_processed` stores the `psGCodeExport` timestamp of the export that was post-processed. `Print::gcode_post_processed()` is true only while the step is still done with that timestamp. Any change of the step (re-export, a `post_process`/plugin change, which already invalidates the export, a failed run, G-code loaded from a 3MF through `set_gcode_file_ready`) makes it false. The record follows the slice, not the preference's current value: slicing with it on and exporting after turning it off does not run again; slicing with it off and exporting after turning it on runs at export (the toggle also re-exports).
- `finalize_gcode` (export to file): marked, so it copies the temp G-code as it is (removable-media checks as before) and applies a slice-time rename; otherwise it runs scripts on a `.pp` copy as before.
- `prepare_upload` (print host, plain G-code): marked, so it uploads the file as it is and applies a rename to the file name on the host; otherwise it runs scripts with the host's name as before. Bambu: unchanged.
- `.gcode.3mf` packing (`Plater::export_3mf`): `PackedGcodePlate::post_processed` per plate from that plate's Print; marked plates are packed as they are.
- Senders that read the temp G-code directly and never ran scripts (phone send `RemoteSend.cpp` for Snapmaker/print hosts, `Plater.cpp` print-host dialog source path) now send the post-processed G-code when the preference is on. This is the point of the change, but it is new for them.

### What scripts see at slice time

- `SLIC3R_PP_HOST=File` always (the print host is not known; scripts that branch on OctoPrint/PrusaLink must turn the preference off).
- `SLIC3R_PP_OUTPUT_NAME`: Bambu printers keep the temp G-code path (unchanged). Others: the final export path when an export was scheduled with the slice (Export before slicing); otherwise the default export file name (`filename_format` with the project's name, the name the Export dialog proposes) in the temp G-code's folder. The folder is a temp folder on purpose: the real folder is chosen later, and a script that writes a side file next to its output then writes into the temp folder, not the user's folders.
- Rename (`<gcode>.output_name`, Prusa GH #6042): read at slice time (a bare name joins the folder above, an absolute path must have an existing folder, as before), stored with the record, and applied at export by `apply_slice_time_rename`: a new name in the folder the script saw keeps the export folder the user chose and takes the script's file name; a path in another folder is used as it is; an upload keeps the host folder and takes the file name. `.gcode.3mf` ignores renames as before. Bambu printers: not applied (unchanged).

### Plugins (EDGE_PYTHON_PLUGINS)

The plugin post-process step is called from `run_post_process_scripts` (`GCodePostProcessPluginFn`), so it follows the same rule with no plugin change: after slicing with host `File` and the slice-time output name, and never again at export when marked. `has_post_processing` counts a selected `slicing_pipeline_plugin` only while the dispatcher is registered (plugin builds).

### Errors and cancel

A failing script or plugin at slice time throws `ExportError` after invalidating the export (the file may be half edited), as on Bambu printers before: the error is shown, the slicing steps stay, and the next slice re-exports. For non-Bambu printers the message adds where to turn the preference off. Cancel (D12, owner approved 2026-12-01): a classic script is polled every 50 ms with the cancel callback and, on cancel, ended with every process it started (Windows: a job object with KILL_ON_JOB_CLOSE, the process created suspended and assigned before it runs; macOS/Linux: its own process group, killed). A canceled run removes its copy and rename file; an in-place run invalidates the export. An edit during a script (stop_internal() cancels the print and waits for the worker) now ends it within about 0.1 s instead of freezing the UI. A script that finishes normally keeps any program it started on purpose (the job limit is dropped before closing; the process group is detached). Output: stdout and stderr are captured (Windows: one pipe read while waiting, PeekNamedPipe, no window; POSIX: a temp file), the last 64 KB kept, logged, and the last 4000 characters shown in the error with the exit code (bytes that are not UTF-8, such as OEM code page text, shown as '?'). Plugins: unchanged (the callback is checked before the plugin step). A process-wide lock now serialises post-processing runs (the environment variables are process-wide); a run waiting for it gives up on cancel.

### CLI

The CLI still never runs scripts by default. `--post-process-after-slicing` runs the scripts given with `--post-process` on that command line (never ones from a project, preset or settings file, never plugins) through the same `Print::post_process_gcode_after_slicing`; `--post-process-at-export` runs them the old export way (copy, then replace) so a gate can show the two give the same file.

### Edge cases

- Multiple plates: each plate has its own Print, record and temp G-code; packing checks each plate.
- Sequential (by object) printing: one G-code file per plate as before; nothing special.
- Low RAM release keeps `psGCodeExport`, so a released plate stays marked; viewing it re-reads the processed file.
- A reopened `.gcode.3mf` (G-code loaded from the 3MF) is not marked, so exporting it runs the scripts at export, as before this change.
- The preview of un-post-processed G-code is never shown as processed: the mark is set only after a successful run on that export.

### Risks

- Scripts and plugins now run on every slice, including auto-slice and slices started from the phone, for every non-Bambu printer with scripts. Slow or side-effecting scripts (uploads, notifications) fire more often; the preference is the way out.
- Upload-time scripts used to see the print host's name and the upload name; with the preference on they see `File` and the default name.
- The run lock: a hung script blocks other projects' post-processing until it ends or its own slice is canceled; a waiter gives up on cancel. Packing a .gcode.3mf (UI thread, no cancel callback) can wait on a background plate's script.
- Scripts now run with no console window and stdin from NUL: a script that waits for keyboard input hangs until canceled.
