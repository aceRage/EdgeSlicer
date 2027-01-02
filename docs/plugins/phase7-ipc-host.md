# Phase 7 — Out-of-process plugin host

Revision: Edge `feature/plugins-p7-ipc-host`.
Plan: plugins plan section 6 (sandbox workloads, Out-of-process host and IPC) and Phase 7 in
section 10. Catalog publishing is Phase 11. Printer-agent hooks stay unwired. OS sandbox
profiles are Phase 8 (`docs/plugins/phase8-os-sandbox.md`).

All of this is compiled only when `EDGE_PYTHON_PLUGINS` is ON (default OFF). `libslic3r` is
not given that define. With it OFF, or ON with no pipeline plugin enabled, G-code is
byte-identical to today and the empty plugin config keys are still skipped in the G-code dump
(the Phase 6 B1 fix). Startup never spawns `edge-plugin-host` in golden or CI runs: the helper
is launched on the first script or `psGCodePostProcess` execute only. Phase 8
(`docs/plugins/phase8-os-sandbox.md`) wraps this child in an OS sandbox; this document keeps
the Phase 7 IPC contract.

## What was built

`edge-plugin-host` is a bundled helper next to EdgeSlicer. It embeds the same CPython runtime
and the same `orca` module. Edge talks to it over a local socket (POSIX `socketpair`) or a
Windows named pipe.

| Workload | Where it runs |
|---|---|
| Import / `load_plugin` (capabilities, metadata) | **Out of process** since D3 (2026-11-20): the helper imports the plugin and returns its capability list; Edge keeps proxies. Exception: a plugin signed by a shipped publisher key, with the early slicing steps allowed, is imported in-process (`src/slic3r/plugin/HostedPluginImport.hpp`), with its Python packages from a folder of its own (`phase8-os-sandbox.md`, "Python packages"). |
| Script execute | **Out of process** via the helper |
| `psGCodePostProcess` execute | **Out of process** via the helper |
| Early slicing steps (`posSlice` … `psSkirtBrim`) | **In-process**, unsandboxed, live `Print` / `PrintObject`, only for the signed in-process plugins above (D2). A hosted plugin runs on `posSlice` **out of process** through a checked copy of the layers (`docs/plugins/phase6-pipeline.md`, proxied layer geometry) and is not run on the later early steps. |

## Protocol

Versioned, length-prefixed JSON:

- 4-byte little-endian payload length, then UTF-8 JSON object with a `type` field
- protocol version **3** (2 = D3 import in the helper, 3 = UI bridge)
- max payload 16 MiB
- handshake `hello` / `hello_ok`
- `load` / `load_ok`, `execute` / `result` / `error`, `lifecycle_event` / `lifecycle_event_ok`,
  `ui_event` / `ui_event_ok`,
  `shutdown` / `shutdown_ok`
- nested `host_call` / `host_result` and `audit_check` / `audit_result` during execute

Every `orca.host.*` call in the child is an RPC back into Edge. Edge applies Phase 4
permission grants and Phase 5 trust on the Edge side before performing it. The child never
receives raw `Print*` / `PrintObject*` pointers, UltraNet `{data_dir}/plugins` paths, or
secrets. Write-shaped filesystem events in the child are decided on the Edge side so the
Phase 6 write root (the exported G-code's folder only) cannot be skipped by a modified
child. Reads stay local so CPython can still import the bundled stdlib.

## Crash isolation

A child abort, segfault, hang, or kill does not take Edge down. Edge reports a clear failure
for that run, plugin state stays recoverable, and the next run respawns the helper. Execute
timeouts kill a hung child.

The child dies with Edge:

- Linux: `prctl(PR_SET_PDEATHSIG, SIGKILL)` **and** a parent-pipe EOF watchdog. PDEATHSIG
  tracks the spawning *thread*, so spawn always happens on a process-lifetime worker thread.
- Windows: Job object with `KILL_ON_JOB_CLOSE` and `ACTIVE_PROCESS=1`, no breakaway; create
  suspended, assign, resume. The named-pipe client pid must match the child.
- macOS / POSIX: extra parent-pipe EOF watchdog (plus the inherited IPC fd closing)

Phase 8 adds AppContainer (Windows), a signed App Sandbox helper (macOS), and Landlock+seccomp
(Linux) on top of this spawn path. See `docs/plugins/phase8-os-sandbox.md`.

## Permission prompts

Phase 4's worker-thread deny-first behaviour is unchanged. Host RPC and audit RPC run on the
execute worker, so they cannot pop a permission dialog off the UI thread.

## Known limitations

- Plugin **import** (`load_plugin`, `register_capabilities`, `on_load`) runs in the helper
  (D3). Discovery (reading PEP 723 / wheel metadata, no plugin code) stays in Edge. The
  helper's `load_ok` lists the capabilities (name, type, config HTML, default config); Edge
  checks it strictly (`parse_hosted_capabilities`) and builds proxies. A load-time
  `orca.request_permissions` is relayed to Edge as the `plugin.request_permissions` host call,
  accepted only while Edge waits for that import. A helper belongs to one plugin and one helper
  runs at a time: the Windows AppContainer setup keeps a single grant session per EdgeSlicer
  process, so a second live helper would take the first one's folder grants away. A job for
  another plugin replaces the helper (and closes the windows of the plugin it ran), except
  lifecycle events: they are dropped rather than close another plugin's open window. Unloading
  a plugin stops its helper. Module state between runs is not guaranteed.
- **Lifecycle events** reach hosted plugins as `lifecycle_event` batches (acknowledged by
  `lifecycle_event_ok`). `load_ok` flags each capability whose Python class overrides
  `on_lifecycle_event`. `fire_lifecycle_event` only queues a plain-data snapshot per plugin
  (strings cut to 4 KiB, credential-looking values redacted, no callables) and returns. Each
  queue holds 64 events and drops the oldest when full (one log line per overflow). The
  execute worker sends a plugin's queue in order, after checking that the plugin is still
  loaded with an enabled listener and dropping events that name a path its grants do not
  cover (secret stores never pass). A batch that is not acknowledged within 10 s, or any bad
  reply, resets the helper; the batch is lost. Event batches never show the "Run anyway"
  prompt. EdgeSlicer fires Orca's 33 events at Orca's sites (#1145, `src/libslic3r/LifecycleFire.hpp`)
  and from its own send paths, which have no Orca site:

  | Send path | Events | `source` |
  |---|---|---|
  | Desktop print host upload (Moonraker/Klipper, Elegoo Link, FlashForge, OctoPrint, Snapmaker LAN, ...) through `PrintHostJobQueue` | `UploadStarted` / `UploadFinished` (Orca's site), now with `device_id` (`host` or `ph:<id>`) | `print_host:<host type>` |
  | Phone hub send (`RemoteSend::run`), Bambu print / upload | `PrintJobStarted`/`Finished` / `SendJobStarted`/`Finished` | `phone_hub:bambu` |
  | Phone hub send, print host / Snapmaker on the LAN | `UploadStarted` / `UploadFinished` | `phone_hub:print_host:<host type>`, `phone_hub:snapmaker_lan` (`:reprint` for an archive reprint) |
  | Snapmaker connected on the Device tab, print start (SSWCP) | `PrintJobStarted` / `PrintJobFinished` | `snapmaker_connect` |
  | Send to Bambu Connect (hand-off; the printer is chosen there) | `SendJobStarted` / `SendJobFinished`, `index` = plate | `bambu_connect` |

  UltraNet sends travel through the Bambu network agent and fire at the PrintJob / SendJob /
  DeviceManager sites (desktop) and at `RemoteSend::run` (phone); no UltraNet code fires events.
  A phone dry run fires nothing. Names are file or job names only (never a path); error texts
  pass through `lifecycle_mask_url_secrets`. Device status of non-Bambu printers (online,
  print state) fires no event yet: those printers are only polled while a page shows them.
- Phase 8 applies an OS sandbox to execute. A malicious child that skips its own Python audit
  hook is then still constrained by Landlock/AppContainer/App Sandbox. Edge-side host RPC and
  FS `audit_check` cover the `orca.host` surface and audited `open()` events. Without Phase 8
  the child has the process's ambient filesystem.
- Early slicing-pipeline steps remain in-process and unsandboxed, for publisher-signed plugins
  imported in-process only.
- **UI bridge** (protocol 3, 2026-11-29). In the helper, `orca.host.ui.*` and the `host.plater()`
  state calls become host calls that EdgeSlicer checks and performs
  (`PluginHostUi::handle_bridge_call`); no plugin code runs in EdgeSlicer:

  | Call | In EdgeSlicer |
  |---|---|
  | `ui.message` | native message box; the helper waits up to 30 min for the answer, and the time spent waiting is not counted against the run |
  | `ui.create_window` (modeless or `WINDOW_MODAL`), `UiWindow.post/close/is_open` | an HTML window owned by EdgeSlicer; `on_message`, `on_submit`, `on_close` stay in the helper and get the page's events as `ui_event` batches |
  | `ui.create_dock_panel`, `UiDockPanel.post/show/hide/close/is_open` | a tool window kept above the main window at that edge (EdgeSlicer has no plugin dock area); in-process plugins get the same panel |
  | `ui.ProgressDialog` / `create_progress_dialog`, its methods | native progress dialog |
  | `ui.push_notification` | plater notification; a click runs `on_click` in the helper and always closes the notification |
  | `host.plater()`: `is_project_dirty`, `is_presets_dirty`, `inside_snapshot_capture`, `project_path`, `model` | answered from the live plater; `project_path` is empty unless the plugin's grants cover the project's folder |

  Checks in EdgeSlicer: every argument is typed and bounded (HTML 1 MiB, messages and posts
  1 MiB, titles 256 bytes, known buttons/icons/dock edges/progress flags), a window id must
  belong to the calling plugin, and nothing opens while the plugin is being imported. A hosted
  page is locked down: a Content-Security-Policy allows only the page's own inline script and
  style and `data:` images and fonts (no network, files or frames), navigation away from the page
  and new windows are refused. The page talks to the plugin only through Orca's `window.orca`
  bridge (`postMessage`, `submit`, `close`, `onMessage`). Window events are fire-and-forget like
  lifecycle events (256 per plugin, the oldest page message dropped first) and go only to the
  helper process that opened the window; when that helper is gone its windows are closed.
- Not bridged: `host.preset_bundle` (and the `orca.host.preset.*` write API, which is not in
  this Edge build at all), `gl_info`, `selected_printer`. They raise in
  the helper as before. `Plater.export_3mf_copy` goes through the file broker (`host.files.project_copy`),
  see "Copies of the open project" in docs/HLSD/plugin-permissions.md. `host.model` is a snapshot: names, sizes, parts and copies, no meshes or
  per-object settings.
- Printer-agent hooks stay unwired. No catalog and no pages.

## Missing helper

Landing change (review H4, 2026-11-18): there is no in-process fallback. If
`edge-plugin-host` is missing, or (Windows) not signed although EdgeSlicer is, or cannot
start, the run fails with a message that plugins do not run and to reinstall. The Home >
Plugins card shows the same reason (`PluginHostClient::host_unavailable_reason()`). The env
overrides `EDGE_PLUGIN_HOST` and `EDGE_PLUGIN_HOST_IN_PROCESS` are ignored in production;
tests may enable them through `PluginHostClient::set_allow_env_overrides_for_testing`.

## Smoke tests owed at merge

Linux IPC sequential (same host pid) + concurrent (script + post-process). Mac GUI (script
runs via the host, kill the host mid-run). Windows Job object with a non-ASCII install path.
Linux pkg, Flatpak, macOS sign/notarize with the helper. U1 prints are still required for
pipeline plugins.
