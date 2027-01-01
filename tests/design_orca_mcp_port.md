# Porting OrcaSlicer's MCP server into EdgeSlicer (port plan, 2026-12-08)

Plan only. No code was changed, nothing was built, no branch was switched, no PR was opened or commented on, and
nothing under %APPDATA% was touched. Code facts come from **our `origin/main` c8bcf5d9c1** (2026-12-08, #1376) and
**upstream `orcaupstream/main` 8f7fe7b54b** (2026-12-08, shallow clone), read with `git show` / `git grep` /
`git ls-tree`. Upstream PR facts come from read-only `gh -R OrcaSlicer/OrcaSlicer` and `gh api` calls.

How facts are marked:

- **(code)**: read in the code at the commits above. File paths and function names are given.
- **(doc)**: taken from upstream's design docs `docs/HLSD/mcp-server.md` and `docs/HLSD/mcp-tools.md`, not
  checked line by line in code.
- **Unverified**: an inference or an open question; phase 0 must check it.

Line counts are `wc -l` of the file at upstream main. Sizes: S < 1.5k lines, M 1.5-5k, L 5-15k, XL above.

---

## 0. Summary

**Recommendation: port a minimal slice of the real upstream MCP server (option b), but only after a short
phase 0 that settles where a test copy's window lives, and only behind an "agent test mode" that refuses to run
on the default data folder and blocks printers, cloud, network, Python and anything that acts outside the app
window.** The slice is the wx-free automation core, the HTTP endpoint, `app_state` / `app_wait` / `app_log`, the
UI inspector, the modal-dialog tracker with `dialog_answer`, in-app input (`widget_click`, `widget_set_value`,
`keyboard_press`, `mouse_gesture`), `window_screenshot` and a handful of project, object, plate and view commands.
Do not port the Speed Dial, the Operations layer, replays and the journal export, recording, Action Replay, the
Run Script panel, Python `script_run`, plugin tools, the Design-tab tools or the stdio bridge now.

**What it buys.** Agents could open a test copy, load a file, open a dialog or gizmo, read every widget and its
value as text, take a screenshot of the window, a dialog or the 3D view, press a dialog's button and read the
app log, all through the app's own event queue. That is the self-check of GUI changes that today waits for the
owner's hand test.

**Size.**

| Option | Lines (ported + adapted + new) | Agent-days |
|---|---|---|
| (b) Minimal slice, phases 1-5 | about 25-30k. About 5k is the wx-free core plus about 4k of its tests; about 14.5k is the GUI-side runtime, inspector, dialogs and capture; 3-5k is tools; 2-3k is hooks into Plater, GLCanvas3D, GUI_App, ImGui and our own code. | 15-22 |
| (a) Full port tracking upstream | well over 100k. #17819 alone is +186k/-15k over 565 files, and Speed Dial (#14697, #15562) comes on top. | months |
| (c) A few inspection and screenshot routes on our existing instance API | 3-8k, depending on how much of UiInspector is lifted | 5-10 |

**Biggest risks.**

1. **On Windows the upstream design needs a window that is shown on a desktop.**
   - `capture_window()` refuses a minimized or hidden window, and `GLCanvas3D::render_and_capture()` refuses a
     canvas that is not shown (code).
   - Upstream's own launcher runs headless only on Linux and says "elsewhere the app opens on the desktop"
     (`tools/mcp/orca_mcp.py`, code).
   - A test copy's window and dialogs would therefore appear on the owner's screen, and could take focus at
     start. Upstream's input never moves the real mouse or keyboard, but that alone does not satisfy the owner's
     no-desktop-control rule.
   - Our own `--hidden` start does not help: upstream's inspector lists the main window only when it is shown
     (`UiInspector.cpp` about line 498), and every capture needs it shown on screen.
   - Phase 0 must prove one of three ways out: a private Win32 desktop, the build VM's interactive session, or an
     owner-accepted non-activating window. The private-desktop idea is **unverified**.
2. **Gating by command name is not enough.**
   - In-app input (`widget_click`, `keyboard_press`, `dialog_answer`) can press any button a person can, Send
     and Print included.
   - The safety has to be a process mode that cuts the printer, cloud and network chokepoints. A tool block list
     alone would not hold.
3. **The port is a snapshot, not a PR series.**
   - Upstream shipped MCP as one 565-file PR (#17819, merged 2026-11-26), with three small follow-ups found by
     a title search.
   - The clone is shallow, so per-PR commits cannot be cherry-picked.
   - About 12k lines of #17819 are edits to existing GUI files (Plater, Preferences, ObjectList, GLCanvas3D,
     MainFrame, GUI_App). Ours have drifted from upstream, so that is where most conflicts will be.
4. **It duplicates two mechanisms we already have**, which phase 2 must reconcile:
   - a `wxModalDialogHook`: our `DialogPolicyHook` in `RemoteAccess.cpp` and upstream's `ModalTracker`;
   - a UI-thread hand-off: our `RemoteAccess::call_on_main` with its `MainThreadGate`, and upstream's
     `UiInvoker`.
5. **Port clash.** Upstream's default MCP port 13619 is our `PAGE_HTTP_PORT` (`HttpServer.hpp`).

If phase 0 finds no acceptable place for the window, the plan falls back to option (c): add routes to our
existing instance API. Those can render the 3D view and G-code preview off-screen today (our FBO paths), but they
cannot picture wx dialogs without a shown window either.

---

## 1. Inventory of the upstream components

### 1.1 Where the code is

- `src/slic3r/GUI/Mcp/` (102 files) and `src/slic3r/GUI/Operations/` (24 files): 2,979,227 bytes, 58,292 lines
  (code). Core `Mcp/*` is 26,011 lines, `Mcp/Tools/*` 23,710 and `Operations/*` 8,571.
- The wx-free core builds as the static library `libslic3r_automation`.
  - Its CMakeLists is `src/libslic3r_automation/CMakeLists.txt` (69 lines), which compiles sources that stay
    under `src/slic3r/GUI`.
  - It is added before wxWidgets is found, so a wx include in a core unit fails to compile (code).
- Tests:
  - `tests/automation/` (wx-free, about 5,210 lines, about 4,040 without the two replay test files;
    `automation_tests` links only `libslic3r_automation` and `libslic3r`);
  - `tests/slic3rutils/test_mcp_*.cpp`, `test_command_catalog.cpp`, `test_operations.cpp` and others (about
    22,800 lines, of which `test_mcp_cad.cpp` is 6,253);
  - `tools/mcp/` (79 files: the Python client `orca_mcp.py`, the end-to-end sweep `run_sweep.py` and its tests);
  - `.github/workflows/mcp_sweep.yml`, which runs the sweep on Linux under Xvfb + Openbox (code).
- Other new GUI files from #17819:
  - `SyntheticInput.cpp/.hpp` (155 lines);
  - `CommandCatalog.cpp/.hpp` (482), `CommandTypes.hpp` (139), `ActionIds.hpp` (30);
  - `NativeCommandMenuItems.hpp` (121);
  - `RunScriptPanel` (1,208), `ActionReplayDialog` (1,097), `AgentActivityPanel` (611), `RecordingDialog`
    (594), `RecordingIndicator` (165);
  - `resources/web/mcp/page_agent.js` (2,124) and the web dialogs for Run Script, Action Replay and Agent
    Activity (about 5,500).

### 1.2 Components

"Core lib" means the file is in `libslic3r_automation` (no wx). Dependencies are the non-MCP headers each file
includes (code).

| Component | Files (lines) | Job | Depends on |
|---|---|---|---|
| **McpEndpoint** | `McpEndpoint.cpp/.hpp` (341) | Owns the server: starts and stops the HTTP server, loads the token, writes and removes the discovery file, reports the setup | GUI_App, CommandTypes, NativeCommands; core: McpHttpServer, McpProtocol, McpToken, McpPaths, McpOptions; ActivityLog, AutomationRuntime |
| **McpHttpServer** (core lib) | `McpHttpServer.cpp/.hpp` (490) | Boost.Beast HTTP/1.1 on 127.0.0.1, one I/O thread, a thread per request, connection cap with eviction, request validation (`validate_request()`) | Boost.Beast only |
| **McpProtocol** (core lib) | `McpProtocol.cpp/.hpp` (522) | JSON-RPC 2.0, MCP protocol versions 2025-06-18, 2025-11-25 and 2026-07-28 (doc), `initialize`, `tools/list`, `tools/call` | nlohmann::json |
| **McpToken** (core lib) | `McpToken.cpp/.hpp` (239) | 32 random bytes in `<datadir>/mcp/token`, owner-only; discovery file `<datadir>/mcp/server.json` | McpPaths |
| **McpPaths** (core lib) | `McpPaths.cpp/.hpp` (274) | UTF-8 path handling; absolute-path rules for input and output files; default output folder `<datadir>/automation/out` | Boost.Filesystem |
| **McpCore** (core lib) | `McpCore.cpp/.hpp` (901) | Dispatches a call: argument check, guard, admission, inline or as a job, journal | JobRegistry, McpArguments, McpJournal, CommandCatalog |
| **McpArguments** (core lib) | `McpArguments.cpp/.hpp` (500) | JSON-schema checking and `normalize_arguments()` (accepts common agent mistakes) | nlohmann::json |
| **Guards** (Inspect / Recover / Mutate) | in `CommandTypes.hpp`, `McpCore.cpp`, `UiInvoker.cpp` | Inspect runs behind modals; Recover answers dialogs and cancels; Mutate is refused behind a modal or inside another call's nested loop (doc, code) | ModalTracker snapshot via `GuardState` |
| **JobRegistry** (core lib) | `JobRegistry.cpp/.hpp` (529) | A call that outlives its 45 s reply budget becomes a job; `app_wait {for: job}` | none |
| **McpJournal / replay** (core lib) | `McpJournal` (365), `McpReplay` (737), `McpReplaySummary` (560) | Records changing calls in schema form; replay JSON format `orca_replay_version` | McpCore |
| **FollowedThreads** (core lib) | 140 | Follows a person-started run | none |
| **UiInvoker** (core lib) | `UiInvoker.cpp/.hpp` (345) | Posts closures to the UI thread through a pluggable `UiDispatcher`, re-checks guards there, abandons a closure not started within 10 s (code) | CommandTypes |
| **CommandCatalog** (core lib) | `CommandCatalog.cpp/.hpp` (482), `CommandTypes.hpp` (139) | The sealed table of every command: key, schema, guard, maker | none |
| **NativeCommands** | `NativeCommands.cpp/.hpp` (1,749), `NativeCommandMenuItems.hpp` (121) | `register_all_commands()` builds the catalog from `Mcp/Tools/*`, plus Speed Dial actions | ActionRegistry, all Tools files |
| **AutomationRuntime** | `AutomationRuntime.cpp/.hpp` (1,063) | Runs commands for every front end; owns core, jobs, journal, UiInvoker, ModalTracker, recorder | GLCanvas3D, GUI_App, ImGuiWrapper, Jobs/Worker, MainFrame, NativeCommands, Plater, SyntheticInput, PluginManager; ActivityLog, McpRecorder, ModalTracker, UiInspector, WebPages, WindowControl |
| **ActivityLog** | 1,190 | The Agent Activity pane's feed; masks secrets | CommandCatalog |
| **UiInspector** | `UiInspector.cpp/.hpp` (4,738) | The text tree of every shown window, list rows, menus, 3D toolbar, gizmos and ImGui items; clicks and keys as wx events | About 40 GUI headers, among them Widgets/*, GLToolbar, Gizmos, ObjectList, ImGuiWrapper, SyntheticInput, KeyChord, CustomHitTargets; CAD headers behind `#ifdef SLIC3R_CAD` |
| **UiRefs** | 421 | Refs (never reused) and locators (stable across runs) | CommandTypes |
| **CanvasTarget** | 262 | Points on the 3D model for `mouse_gesture` | MeshUtils |
| **ModalTracker** | `ModalTracker.cpp/.hpp` (1,452) | A `wxModalDialogHook` that keeps the modal stack, publishes a snapshot for other threads, reads a dialog's text, presses its buttons, runs auto-answer rules | Widgets (Button, ComboBox, RadioBox, TextInput), UiInspector, WebPages |
| **SyntheticInput** | `GUI/SyntheticInput.cpp/.hpp` (155) | Keys and buttons automation holds during a gesture, for code that asks for hardware state; `popup_menu()` capture | wx only; 17 call sites outside MCP use `popup_menu()` and 22 use `get_key_state()` (code) |
| **ScreenCapture** | `ScreenCapture.cpp/.hpp` (892), `_win.cpp` (675), `_mac.mm` (491) | Window capture (WGC on Windows, ScreenCaptureKit on macOS 14.4+, XGetImage on X11) with 3D views composited from exact frames | GLCanvas3D (`render_and_capture`), LinuxDisplayBackend, SyntheticInput; links d3d11, dwmapi, runtimeobject on Windows and weak ScreenCaptureKit on macOS (`src/slic3r/CMakeLists.txt` 1085, 1151) |
| **McpRecorder** and recording | `McpRecorder` (1,237), `RecordingSink` (493), `MkvWriter` (262), `VideoOverlay` (990), `VideoEncode` (543), `RecordingSettings` (253) | Video recording to Matroska, then the system ffmpeg to MP4 | GLCanvas3D, MainFrame, Label |
| **WebPages / page agent** | `WebPages.cpp/.hpp` (974), `resources/web/mcp/page_agent.js` (2,124) | Injects a JS agent into any web view to list and drive its DOM | Widgets/WebView, KeyChord |
| **WindowControl** | 489 | `window_list`, `window_set` (size, move, maximize, minimize, raise) | LinuxDisplayBackend |
| **McpStdioBridge** (core lib) | 585 | `--mcp-stdio`: forwards stdio clients to the running instance, starts the app on demand | McpToken, discovery file |
| **Person context / run, LaunchRun** | `McpPersonContext` (187), `McpPersonRun` (205), `LaunchRun` (245) | A person's Speed Dial pick runs in place; `--run FILE` | CommandCatalog, NativeCommands, PythonScriptRunner |
| **McpPluginCaller** | 195 | Plugins call commands through `orca.host.tools` | PluginAuditManager, PluginManager, PluginHostTools |
| **Python runner** | `plugin/PythonScriptRunner.cpp/.hpp` (2,015 in #17819), `PythonRunScope` (390), `PythonSession` (212), `host/PluginHostTools` (306), `PluginOperations` (207) | `script_run`, `--run file.py`, Run Script panel; Python runs **in the app process** | pybind11 embed, plugin audit |
| **Tool files** | `Mcp/Tools/*.cpp` (23,710) | One file per place. ObjectTools 3,397; PresetTools 2,686; PlateTools 2,099; GuiTools 1,868; ViewTools 1,356; RecordingTools 1,315; DesignTools 1,314; AppTools 784; ProjectTools 708; FilamentTools 541; PrinterTools 445; PluginTools 395; ToolsCommon 398; CatalogTools 963; the other Design* files 5,437 | See 1.3 |
| **Operations layer** | `GUI/Operations/*` (8,571) | Free functions `Outcome<Result> op(const Args&)` shared by commands, dialogs and plugins; `RunStatus` slice identity | Plater, Sidebar, Tab, GCodeViewer, and `Prompts` added to owner methods |

### 1.3 What each tool file needs (code: its includes)

| Tool file | Needs beyond the MCP core |
|---|---|
| GuiTools (`widget_*`, `keyboard_press`, `mouse_gesture`, `dialog_*`, `page_buttons`) | CommandCatalog only (plus UiInspector, ModalTracker, WebPages) |
| AppTools (`app_state`, `app_wait`, `app_log`, `preferences_*`, `undo`/`redo`, `job_cancel`) | ActionRegistry, NativeCommands, Operations/PreferenceOps, plugin/PythonInterpreter; CAD behind `#ifdef` |
| ViewTools (`view_set`, `window_*`) | ActionRegistry, NativeCommands, Operations/PlateOps; CAD behind `#ifdef` |
| RecordingTools (`window_screenshot`, `recording_*`, `script_*`, `replay_*`) | PythonScriptRunner, PythonSession, PluginHostTools, PluginAuditManager |
| ProjectTools | ActionRegistry, NativeCommands, ExportOps, ObjectOps, ProjectOps, RunStatus |
| ObjectTools | ActionRegistry, NativeCommands, GizmoOps, ObjectOps, PlateOps, ProjectOps |
| PlateTools | ActionRegistry, NativeCommands, FilamentMapPanel, PlateOps, RunStatus |
| PresetTools | ActionRegistry, NativeCommands, FilamentMapPanel, PresetOps, SettingsIndex |
| FilamentTools / PrinterTools / PluginTools | InstallOps, PresetOps, PrinterOps, PluginOps, PluginManager |
| CatalogTools (`tool_list`, `tool_describe`, `tool_call`, `action_*`) | ActionRegistry, NativeCommands, PluginManager, PluginOperations |
| Design*Tools | `GUI/CAD/*` (DesignPanel, DesignCanvas, DesignSketchTool, DesignOffer) |

The command reference `tests/data/command_catalog.json` lists **227 commands: 189 mutate, 29 inspect, 9
recover** (code). About 139 are outside the Design tab.

---

## 2. Dependency map: what EdgeSlicer has and lacks

### 2.1 Prerequisites, checked in our `origin/main`

| Prerequisite | In ours? | Evidence | Upstream size | Introduced upstream by |
|---|---|---|---|---|
| `GUI/Mcp/*`, `GUI/Operations/*`, `libslic3r_automation` | **No** | `git ls-tree origin/main src/slic3r/GUI/` has neither dir | 58.3k + 5.2k tests | #17819 (2026-11-26) |
| `CommandCatalog`, `CommandTypes`, `ActionIds` | **No** | files absent | 651 | #17819 (commit 1ef24b7d34, 2026-11-13) |
| `NativeCommands`, `NativeCommandMenuItems` | **No** | files absent | 1,870 | Speed Dial #15562 (2026-09-18, +74k), grown by #17819 |
| `ActionRegistry` / Speed Dial (`SpeedDialDialog`) | **No** | files absent; wave-4 plan dropped Speed Dial PRs as "features we do not have" | ActionRegistry 1,618; SpeedDialDialog 557 | #14697 (2026-07-17), #15562 (2026-09-18), many follow-ups (#15867, #16315, #16369, #16371, #17242, #17245, #17291, #17301) |
| `UiInvoker` | **No** (we have our own `MainThreadGate` + `RemoteAccess::call_on_main`) | `RemoteAccess.cpp` 473-497 | 345 | #17819 |
| `ModalTracker` | **No** (we have `DialogPolicyHook : wxModalDialogHook`, which answers modals itself in hidden or request mode) | `RemoteAccess.cpp` 292-320, installed in `GUI_Init.cpp:53` | 1,452 | #17819 |
| `SyntheticInput`, `popup_menu()`, `get_key_state()` | **No** | 0 hits in ours, 39 call sites upstream outside MCP | 155 + call-site edits | #17819 (commit 47a90ff25e, 2026-10-28) |
| ImGui test-engine hooks (`IMGUI_ENABLE_TEST_ENGINE`, `ImGuiTestEngineHook_*`) | **No** | 0 hits in ours | 50 lines in `deps_src/imgui` + 212 in `ImGuiWrapper.cpp` | #17819 |
| `GLCanvas3D::render_and_capture()` / `m_frame_capture` | **No**, but we have FBO renders that work with no shown window: `render_gcode_preview_image()` (GLCanvas3D.cpp 9272), `render_thumbnail_framebuffer()` and `ensure_gl_ready()` | `GLCanvas3D.cpp` ours | about 50 | #17819 |
| Plater slice identity (`slice_request`, `project_revision`) and `Prompts` on owner methods | **No** | 0 hits | about 1,100 lines in Plater.cpp, plus Tab, ObjectList, Gizmos | #17819 |
| `kHiddenFromAutomation`, `enable_gui_instruments` | **No** | 0 hits | small | #17819 |
| `KeyChord.hpp` (needed by the slice: UiInspector, WebPages) | **No** | header absent | 74 | #15706 "assignable keyboard shortcuts" (2026-09-21) |
| `CustomHitTargets.hpp` (needed by UiInspector, or stubbed) | **No** | header absent | 33 | #17027 "Publish 3MF dialog" (merged 2026-12-07) |
| `Widgets/LabeledCheckBox.hpp` (needed by UiInspector, or stubbed) | **No** | header absent | 74 | #15761 "LabeledCheckBox class" (2026-11-16) |
| `SettingsIndex.hpp` (PresetTools only, not in the slice) | **No** | header absent | 130 | #15562 Speed Dial Enhancements (2026-09-18) |
| `LinuxDisplayBackend.hpp` (Linux only, not in the Windows slice) | **No** | header absent | 26 | #13197 native Wayland support (2026-04-13) |
| `DeviceCore/*` (`DevManager.h` first from #10780 H2D/H2S support, 2025-10-24), `Utils/IPrinterAgent.hpp` (#12086, 2026-02-03), `FilamentMapPanel.hpp`, `SyncAmsInfoDialog.hpp` (not looked up) | **No** (our device code differs) | headers absent | about 2,000 | Printer and filament tools only, not in the slice |
| Python runner (`PythonScriptRunner`, `PythonSession`, `PythonRunScope`, `PluginOperations`, `host/PluginHostTools`) | **No** | files absent | about 3,100 | #17819 (commit 99018203de, 2026-11-02) |
| Plugin system | **Different.** Ours has 102 files (1.94 MB). Python runs in a sandboxed helper process (`plugin/ipc/PluginHostProcess`, `PluginSandboxWin.cpp`, AppContainer). Upstream runs Python inside the app process. | `git ls-tree origin/main src/slic3r/plugin` | | Python Plugins #14530 (2026-07-17) |
| Design tab (`GUI/CAD/*`, 14 files) | **Not on main.** It sits on the `design-tab` branch behind `SLIC3R_CAD` OFF, held by the owner. | `git ls-tree origin/main src/slic3r/GUI/CAD` is empty | | #15238 and follow-ups |
| CLI `--mcp`, `--mcp-port`, `--mcp-stdio`, `--run` | **No** (we have `--datadir`, `--outputdir`, `--hidden`, `--no-hub`, `--take-hub`) | `PrintConfig.cpp` 15598-15890 ours; upstream 13487-13521 | 35 | #17819 |
| wxWidgets pin change | Not needed on Windows or macOS: it only makes the GTK file dialog answerable (Orca-deps-wxWidgets #10, `src/gtk/filedlg.cpp`) | `gh api .../compare` | | #17819 |

Upstream follow-ups to #17819 found by a title search for "MCP", all small: #17913 (hang when MCP clicks an open
printer selector, +304), #17956 (sweep on GNOME Shell, +189), #17952 (test timing, +14). The "first commit" and PR
rows above come from the GitHub commits API for each file's path, first page of 100 commits only, mapped to PRs
with `commits/<sha>/pulls`.

### 2.2 Where #17819's additions went (`gh api .../pulls/17819/files`; GitHub reports 0 additions for some large files, so the tree line counts in section 1 are the better guide)

| Area | Lines added | Files |
|---|---|---|
| GUI/Mcp | 20,064 (reported) / 49,721 (tree) | 102 |
| tests/data (command reference and fixtures) | 19,960 | 1 |
| tools/mcp | 15,810 | 78 |
| Existing GUI files and new panels outside Mcp / Operations / CAD | 12,280 | 147 |
| tests/slic3rutils | 11,769 | 32 |
| GUI/Operations | 8,561 | 24 |
| resources/web | 7,645 | 32 |
| tests/automation | 5,138 | 12 |
| plugin | 5,130 | 37 |
| GUI/CAD + scripts/CAD | 7,892 | 32 |

The biggest edits to existing files are `NativeCommands.cpp` (+1,334/-554), `Plater.cpp` (+1,108/-561),
`Preferences.cpp` (+721/-912), `GUI_ObjectList.cpp` (+347/-226), `MainFrame.cpp` (+260/-56), `ImGuiWrapper.cpp`
(+212), `GUI_App.cpp` (+211/-75), `GLCanvas3D.cpp` (+179/-55), `Tab.cpp` (+124/-68) and `GCodeViewer.cpp`
(+100/-78).

### 2.3 An earlier, smaller snapshot exists, but should not be the base

At commit 47a90ff25e (2026-10-28, inside #17819), `GUI/Mcp` was about 344 KB in 46 files.
- At that commit there was no `CommandCatalog` and no `Operations` directory. `NativeCommands.cpp` and
  `ActionRegistry.cpp` existed in the tree (from the Speed Dial PRs); whether that snapshot's Mcp files used
  them was not checked.
- Its `ModalTracker.cpp` was 8 KB (now 52 KB), and `ScreenCapture_win.cpp` was 2.4 KB (now 28.6 KB, the WGC
  path).

Porting from that snapshot would avoid the Operations layer. But it would take code from before a month of review
fixes, and it would diverge from everything upstream builds on now. Recommendation: port from upstream main and
trim, not from the snapshot.

---

## 3. Does it take over the mouse, keyboard or focus? (question 3)

**Short answer.**
- Upstream's input stays inside the app: every click and key is a wx event sent to the app's own windows. It
  never calls `SendInput`, `SetCursorPos`, `keybd_event`, `wxUIActionSimulator`, `CGEventPost` or XTest (a
  `git grep` over `GUI/Mcp` and `SyntheticInput.cpp` finds none).
- A few places do reach outside the app's own event queue; the table in 3.2 lists them with what each does.
- Capture needs a window that is shown, not minimized or hidden, which on Windows means a window on a real
  desktop (3.3).

### 3.1 The in-app path (code)

- `SyntheticInput.hpp`: "Input state that automation holds down while it synthesizes a gesture ... Empty unless
  a synthesized gesture is in progress, so real input is unaffected. UI thread only." `press_key()` and
  `set_mouse()` only fill vectors that `get_key_state()` and `get_mouse_state()` consult before
  `wxGetKeyState()` and `wxGetMouseState()`.
- `UiInspector.cpp` `click_window()` builds a `wxMouseEvent` down/up (and the double-click and context-menu
  events) and sends it to the window with `send(w, evt)`. `CanvasMouse::event()` sends `wxMouseEvent`s to the
  `wxGLCanvas` and calls `m_canvas.render()` after each.
- Controls are activated through their own dispatch (`wxEVT_MENU`, toolbar actions, `wxCommandEvent`). The doc
  says only custom-drawn widgets and the 3D views get synthesized mouse events.
- Native popup menus go to a capture instead of a real menu loop while automation acts (`set_menu_capture()`,
  `popup_menu()`).
- `ModalTracker.cpp` `press_message_box()` presses a native message box by posting `WM_COMMAND/BN_CLICKED` or
  `TDM_CLICK_BUTTON` to that box's own HWND (`PostMessageW`). That message goes to our own window, not through
  the input system.
- Design principle 10 (doc): "Input goes in as wx events, never through the OS or the window manager, so no
  command needs OrcaSlicer in front and the app never takes the keyboard from the person's other app."

### 3.2 The exceptions

| Where | What it does | Effect on the owner's desktop | In the EdgeSlicer slice |
|---|---|---|---|
| `UiInspector.cpp` `focus_for_press()`: `glc->SetFocus()` | Gives the 3D canvas keyboard focus inside the app before a press. The comment says a real press activates the window first, and without this Windows moves focus away and back. | Win32 focus within our own thread's windows. It should not activate the app or take the foreground from another app (**unverified on the owner's machine**). | Keep; check in phase 0 that the foreground app does not change |
| `WindowControl.cpp` `raise_window()` and `restore_window()`: `window.Raise()`, `Iconize()`, `Maximize()` | `window_set` raise, minimize, maximize, restore. The doc says Windows may only flash the taskbar button while another app has focus. | Changes z-order and state on the desktop; may flash the taskbar | **Exclude** raise and state. Size and move only, and only in agent test mode (D8) |
| `ScreenCapture_win.cpp` `read_screen()`: `BitBlt` from `GetDC(nullptr)` | Copies screen pixels for our own popups and layered windows, after checking that nothing covers them (`Screen::covered`) | Reads, never writes. If the check is wrong it could copy another app's pixels. | Keep, but only for our popups |
| `ScreenCapture_win.cpp` `print_window()` fallback, when WGC is unavailable | `PrintWindow(PW_CLIENTONLY or PW_RENDERFULLCONTENT)`; the comment says the repaint "the screen can show as a flash of the half-drawn window" | Visible flash of our own window | Keep as fallback |
| WGC session (`IsBorderRequired(false)` where supported) | Windows 10 draws a yellow border around a captured window; later versions let the app turn it off | A border may show briefly around our window (**unverified** on the owner's Windows 11 build) | Check in phase 0 |
| Tools that leave the app: `app_open_web_page`, `app_show_config_folder` | Open the default browser or Explorer | Opens other apps on the desktop | **Exclude** |
| Our own `RemoteAccess::show_window()` (not upstream) | Called by `raise_attention()` when a hidden instance needs a person: `Iconize(false)`, `Show(true)`, `Raise()` | Brings a hidden test copy to the front | **Must be suppressed** in agent test mode (phase 2) |

### 3.3 Hidden, minimized, covered, or on another desktop (code, Windows path)

- **Covered by other windows: works.** WGC reads what DWM composed, whether or not the window is covered. The
  doc says "a capture reads a covered window whole".
- **Minimized or hidden: refused.** `capture_window()`:
  `if (window.IsIconized() || !window.IsShownOnScreen()) { err = "The window is minimized or hidden"; ... }`.
  `GLCanvas3D::render_and_capture()`:
  `if (m_canvas == nullptr || !_is_shown_on_screen()) { err = "The 3D view is not shown; switch to its tab first"; ... }`.
- **On another virtual desktop: unknown.**
  - The code checks DWM cloaking (`cloaked()`, `DWMWA_CLOAKED`) only for popups and owner windows
    (`shown_top_level()`, `capture_native_popup()`).
  - `capture_native_window()` goes straight to WGC `CreateForWindow`.
  - Whether WGC gives frames for a cloaked window is **unverified**.
- **The UI tree does not need pixels, but it does need shown windows.** `widget_list` walks wx objects, yet the
  window enumeration lists the main frame only `if (wxGetApp().mainframe != nullptr && wxGetApp().mainframe->IsShown())`
  and skips top-level windows that are not shown (`UiInspector.cpp` about lines 498-510 and 2725-2737), and many
  element paths check `IsShownOnScreen()`. So our `--hidden` start would give an almost empty tree. Making a
  hidden frame inspectable would mean changing those checks throughout UiInspector, which is not worth it.
- **Upstream's harness is headless only on Linux.** `tools/mcp/orca_mcp.py`: "--headless and --xvfb run only on
  Linux; elsewhere the app opens on the desktop."

**What this means for the owner's rule.**
- The owner's memory note allows "capturing only their own window", and forbids moving the mouse, sending
  keystrokes, bringing windows to the front and stealing focus.
- The upstream input path fits that.
- What does not fit is where the window is:
  - a test copy must be shown somewhere for window and dialog screenshots;
  - a new process's first window can take the foreground on Windows;
  - a modal dialog with a hidden parent still shows on screen.

Three ways out, to test in phase 0 (D1):

1. **A private Win32 desktop.** The test copy is started with `STARTUPINFO.lpDesktop` set to a desktop the
   harness creates with `CreateDesktop` and never switches to.
   - Its windows never appear and cannot take focus.
   - **Unverified:** OpenGL context creation there; whether WGC or `PrintWindow` give frames for a window on a
     non-input desktop. A canvas FBO render should not depend on that.
   - If wx dialogs cannot be captured there, the agent still gets the text tree and FBO images of the 3D views.
2. **The build VM `devwin11` with an auto-logged-on interactive session.**
   - The memory note says SSH and SYSTEM tasks run without a desktop, so this needs a logged-on user session and a
     task started in it.
   - Nothing appears on the owner's screen.
   - Costs: VM GPU (software OpenGL is **unverified** there), and the broker would need a "GUI check" job type.
3. **Owner accepts a test-copy window on the local desktop.** It is started without activation (a small change
   so `MainFrame` shows with `SW_SHOWNOACTIVATE`), on a spare monitor or virtual desktop. With the 3D view
   captured by our FBO path, only dialogs need the shown window.

---

## 4. Security (question 4)

### 4.1 Upstream's endpoint (code unless marked)

- **Bind:** `McpHttpServer::start()` binds `address_v4::loopback()` only.
  - POSIX sets `reuse_address` (TIME_WAIT only).
  - On Windows it sets neither `SO_REUSEADDR` nor `SO_EXCLUSIVEADDRUSE`. The comment says "Windows' SO_REUSEADDR
    would not [refuse a second listener], so it stays off".
  - Our `HttpServer.cpp` (about line 529) learned the hard way that without `SO_EXCLUSIVEADDRUSE` another local
    process can still bind the same port on Windows. **Port adaptation: set `SO_EXCLUSIVEADDRUSE` on Windows**,
    as our page server does.
  - The doc's "the bind is exclusive" holds by the OS default, not by an option.
- **Checks before any JSON is parsed:** `validate_request()` (`McpHttpServer.cpp` 123-145) checks, as seen in
  code:
  - `Host` must name this loopback endpoint (403 otherwise; DNS-rebinding defence);
  - `Origin`, when sent, must be a loopback origin;
  - `Authorization: Bearer <token>`, compared with `constant_time_equal()` (401 otherwise);
  - a body-size cap.
  - The doc adds path, method and content type, and says no CORS headers are sent (doc).
- **Token:**
  - 32 random bytes in `<datadir>/mcp/token`, owner-only, created 0600 on POSIX (`write_private_file`).
    - On Windows upstream writes it with a plain stream and relies on the access list of %APPDATA%. A test copy's
      data folder is never there, so EdgeSlicer gives `<datadir>/mcp` its own access list: the user the process
      runs as and nobody else, inherited by `token`, `server.json`, `in` and `out` (`mcp_dir()`,
      `restrict_to_owner()`). On a drive without access lists this fails; the endpoint logs it and starts.
  - `ORCA_MCP_TOKEN` overrides it for one run (`McpEndpoint.cpp:125`).
  - It is kept out of AppConfig.
- **Discovery file:** `<datadir>/mcp/server.json` with URL, port, pid and token. It is removed on stop only by
  the process it names (doc; `McpToken.cpp:161`, `McpEndpoint.cpp:195-222`).
  - **Both paths use `data_dir()`, so they respect `--datadir`** (code). A test copy with a scratch datadir keeps
    its token and discovery file there, never under %APPDATA%.
- **Off by default:**
  - preference `mcp_enabled` false, `mcp_port` 13619 (doc);
  - started only by `--mcp`, `--mcp-port` or the preference;
  - with the server off there is no thread, socket or hook (doc, "It costs nothing until used").
- **What a Mutate command can do** (code: `tests/data/command_catalog.json`, doc tables):
  - **Write files** anywhere the user can: `project_save`, `project_export` (absolute paths, `overwrite`),
    `preset_export`, `window_screenshot save_path`, `replay_export`.
  - **Change presets and preferences:** `preset_save`, `preset_delete` ("its file and its cloud copy"),
    `preferences_set`.
  - **Printers:**
    - `print_start` and `printer_send` open the Print/Send dialog, which `dialog_answer` can then confirm;
    - `print_pause`, `print_resume` and `print_stop` act at once ("without the tab's question");
    - `printer_test_host` and `printer_status` talk to the printer;
    - `filament_sync_ams` reads from it.
  - **Cloud and network:** `preset_sync`, `app_check_for_updates`, `plugin_refresh` (fetches the plugin hub),
    `plugin_reload` (reinstalls a cloud plugin), `printer_install` and `filament_install`.
  - **Plugins:** `plugin_install_local`, `plugin_enable`, `plugin_uninstall`.
  - **Code:**
    - `script_run` runs Python in the app process under the plugin audit hook. The doc: "a Python audit hook, not
      a sandbox"; with `python_scripts_unrestricted` off, a script is held to Orca's folders and denied programs,
      threads and network.
    - `webview_run_javascript` runs JS in any web view, including sign-in pages.
    - `recording_encode` runs the system `ffmpeg`.
  - **Anything a person can do:** `widget_click`, `widget_set_value`, `keyboard_press`, `mouse_gesture`,
    `dialog_answer` and `dialog_auto_answer` reach every button, Send and Print included.
- **Secrets:** captions, the activity log, dialog text and URLs mask secrets (doc).

### 4.2 What EdgeSlicer must add

1. **Agent test mode (a process mode, not a tool list).** The server starts only with `--mcp`.
   - Refuse to start when `data_dir()` is the default data folder, so it never runs against
     `%APPDATA%\EdgeSlicer`. Optionally also require the `edgeslicer_no_hub` marker next to the exe that
     edgebuild writes for test copies.
   - In this mode, cut these chokepoints (phase 0 lists them in code):
     - do not load the network plug-in (the `installed_networking` path in `GUI_App.cpp` about 4544);
     - no LAN discovery (Bambu SSDP, mDNS);
     - `PrintHost` uploads, `RemoteSend` and the Bambu send/print jobs refuse;
     - no cloud login or update check;
     - no plugin downloads;
     - the hub stays off (already true with the marker).
   - That way `widget_click` on a Send button fails safely, whatever the tool.
   - A scratch datadir has no printers, access codes or cloud tokens. But LAN discovery could still find the
     owner's printers, which is why discovery must be off too.
2. **Tool exclusions** in the catalog we register: every printer, print, cloud, plugin, Python, recording-encode,
   web-page-opening and folder-opening command, `webview_run_javascript`, `window_set` raise and state, the stdio
   bridge and `--run file.py`.
3. **No stdio bridge.** It starts the app on demand. Without `--datadir` that is the owner's real profile, which
   the bridge cannot know to avoid.
4. **Port:**
   - 13619 is our `PAGE_HTTP_PORT` (`HttpServer.hpp:25`), and 13618 our `LOCALHOST_PORT`.
   - The hub uses 13640-13659 plus a random loopback control port; the Bambu login callback uses 13650.
   - **Use an ephemeral port (0) by default** and publish it in `<datadir>/mcp/server.json`, so several test
     copies can run side by side and never clash with a running main install.
5. **Our hub and instance API are separate and stay so** (code):
   - **The hub** (`RemoteHub.cpp`):
     - one helper process per PC;
     - LAN or loopback listener on 13640 (tries 13640-13659);
     - `/r/<token>/` paths for the phone, compared with `ct_equal`;
     - a loopback-only control plane on a random port that needs `X-Hub-Secret`, a loopback `Host` and
       `Sec-Fetch-Site` not cross-site (lines 7598-7663);
     - state under `<datadir>/hub`.
   - **The per-instance API** (`RemoteAccess::serve()`, `RemoteAccess.cpp` 4780+):
     - `127.0.0.1` on a random port, published in `<datadir>/hub/instances/<pid>.json`;
     - one detached thread per connection;
     - it accepts only loopback peers but checks **no token and no Host header** (code), and has 73 routes,
       among them `/api/plates/{i}/send`, `/api/printers/{id}/control` and `/api/quit`.
   - MCP needs neither:
     - it would have its own token and port;
     - agents would not use the hub;
     - the instance API's lack of a Host check is an existing gap worth a small separate fix (D13), whichever
       option is chosen.
6. **The dialog hook.** Ours answers every modal in Background mode (hidden window) or Request mode (an API
   request running).
   - In agent test mode, `RemoteAccess::dialog_mode()` should return a new `Automation` mode in which dialogs
     show normally, so ModalTracker can see them and the agent answers them.
   - Order: as far as I recall, wx calls hooks most-recently-registered first, and the first hook that returns
     anything other than `wxID_NONE` pre-empts the dialog (**unverified**; read `wxModalDialogHook::CallEnter`
     in our wx before relying on it).
   - Register ModalTracker after `DialogPolicyHook` and keep both returning `wxID_NONE` in Automation mode.
7. **The UI thread hand-off.** `UiInvoker` takes a pluggable `UiDispatcher` (code: `UiInvoker.hpp`, "The app
   implementation uses wxApp::CallAfter").
   - Implement it on our `MainThreadGate`, through `RemoteAccess::post_to_main`, so MCP closures stop at the same
     shutdown and language-rebuild gate as phone requests.
   - Feed `GuardState.closing` and `suspended` from `RemoteAccess::gui_closing()`.
8. **Ship policy:** see D3. The upstream Preferences toggle should not be ported at first.

---

## 5. The minimum useful first slice (question 5)

**Goal:** an agent starts a test copy with `--mcp --datadir <scratch>` (window placement per D1), reads
`<scratch>/mcp/server.json`, and with a small Python client can:

- wait for ready and idle;
- read the app state and the log;
- load a model or project;
- select an object;
- switch tab and set the camera;
- open a dialog or gizmo by clicking its control;
- list every widget, field value, dialog text and ImGui item;
- answer a dialog;
- take screenshots of the window, the topmost dialog and the 3D view;
- slice a plate.

### 5.1 Files (upstream names, lines)

| Group | Files | Lines | How |
|---|---|---|---|
| Automation core library | McpCore, JobRegistry, McpArguments, McpHttpServer, McpProtocol, McpToken, McpPaths, McpJournal, FollowedThreads, McpOptions, McpServerInfo, McpSetup, UiInvoker, WindowNames, CommandCatalog, CommandTypes, ActionIds, plus `src/libslic3r_automation/CMakeLists.txt` | about 5,100 | Mechanical. McpReplay, McpReplaySummary and McpStdioBridge are left out; the journal stays because McpCore uses it, with `replay_export` not registered. |
| Core tests | `tests/automation/*` except the two replay test files | about 4,040 | Mechanical; a new `automation_tests` exe |
| GUI runtime | AutomationRuntime, AutomationRuntimePtr, McpEndpoint, ActivityLog, McpTools.hpp, McpPersonContext, McpPersonRun, McpTargets, ToolsCommon | about 5,200 | Adapted: no NativeCommands or ActionRegistry; McpRecorder stubbed; a person context kept only as types |
| GUI automation | UiInspector, UiRefs, CanvasTarget, ModalTracker, WebPages + `page_agent.js`, WindowControl (list, size and move only), SyntheticInput | about 10,200 | Mostly mechanical. Widget classes must be checked against ours; CAD branches stay behind `#ifdef SLIC3R_CAD`. |
| Capture | ScreenCapture, ScreenCapture_win (and _mac later) | about 1,570 (+491) | The canvas path is adapted to our FBO renderer, so the 3D view captures even with the window hidden |
| Tools | GuiTools (whole); from AppTools: `app_state`, `app_wait`, `app_log`, `undo`, `redo`, `job_cancel`; from ViewTools: `view_set`, `window_list`; from RecordingTools: `window_screenshot` only; from CatalogTools: `tool_list`, `tool_describe`, `tool_call` | about 4,500 of 7,000 | Adapted: the Speed Dial, Python and preference parts cut |
| A few project and object commands | `project_open`, `project_import`, `project_save` (to an absolute path), `project_new`, `object_list`, `object_select`, `plate_list`, `plate_select`, `plate_slice`, `preset_list`, `preset_select`, `settings_get`, `settings_set` | about 2,500 new or adapted | Upstream's versions sit on Operations (ProjectOps, ObjectOps, PlateOps, PresetOps, RunStatus). Instead, call our existing in-process handlers that the instance API already runs on the GUI thread (`api_project_open`, slicing with `note_slice_progress`/`note_slice_done`, preset select), or port only the Ops functions these need. |
| Hooks in existing code | `GUI_App` (own the endpoint and runtime, `--mcp`), `MainFrame` (shutdown and rebuild), `GLCanvas3D` (capture), `ImGuiWrapper` + `deps_src/imgui` (test-engine hooks), `popup_menu()` / `get_key_state()` call sites where the slice needs them, `PrintConfig.cpp` (CLI), `RemoteAccess` (Automation dialog mode, no `show_window` raise) | about 1,500-2,500 | Adapted, Opus |
| Our additions | Agent test mode and chokepoints, ephemeral port, `SO_EXCLUSIVEADDRUSE`, a Windows launcher for the D1 placement, `tools/mcp/edge_mcp.py` client (from `orca_mcp.py`) | about 1,000-1,500 | New |

**Stubbed:** McpRecorder (no recordings), the person-pick path (no Speed Dial), the replay engine, plugin
callers, the Python runner, and the Design tools (`SLIC3R_CAD` off on main).

**Must be stubbed or ported because the slice's files include them (code):**
- `McpTargets.hpp` and `Tools/ToolsCommon.cpp` include `Operations/ObjectOps`, `Operations/PlateOps` and
  `Operations/Outcome`. Port `Outcome` (159 lines) and the few target-resolving functions, or stub them.
- `AutomationRuntime.cpp` includes `plugin/PluginManager.hpp`. Ours exists but differs, so check what it calls.
- `ToolsCommon.cpp` also includes `ActionRegistry` and `NativeCommands`; cut those references.
- `UiInspector.cpp` includes `KeyChord.hpp`, `CustomHitTargets.hpp` and `Widgets/LabeledCheckBox.hpp`, none of
  which we have (2.1).

**What the slice cannot do:**
- record videos, export or run replays, run Python;
- drive the Design tab;
- install printers or filaments;
- send or print;
- open the Speed Dial;
- reach any of the 100-odd commands left out, except by clicking through the GUI as a person would, which the
  agent test mode keeps from reaching printers or the network.
- Without D1 solved, it cannot capture wx dialogs or whole-window pixels of a window that is not shown.

---

## 6. Phased plan (question 6)

Every phase: one branch and PR, house rules, edgebuild only, no desktop control, never contact printers, test
copies under `C:/Dev/EdgeSlicerTest/<name>` with a scratch `--datadir`, and commits ending in `Deft`. "Agent
check" is what the agent runs itself against its own test copy, without the owner.

### Phase 0: decisions and spikes (S, 1-2 days, Opus)

- **Scope:**
  - The owner answers D1-D14.
  - Spike S0.1, window placement, decides D1. A throwaway Python or C++ launcher starts a current test copy:
    - on a private desktop created with `CreateDesktop` (never `SwitchDesktop`), and records whether the app
      starts, OpenGL initializes, `render_gcode_preview_image` returns pixels, and `PrintWindow` / WGC return
      frames for the main window and a dialog;
    - for the VM option, the same in an auto-logon session on devwin11. The owner must set up the auto-logon
      user first; an agent does not change the VM's logon settings.
    - for the local option, with the window shown with `SW_SHOWNOACTIVATE`, and whether the foreground window
      changes, logged with `GetForegroundWindow` before and after. **This variant puts a window on the owner's
      screen, which the rule forbids an agent to do on its own: the owner runs it, or gives an explicit go for
      that one run.**
  - Spike S0.2 lists the printer, cloud and network chokepoints for agent test mode, with file and function, as a
    table in this doc.
  - Spike S0.3 confirms wx's hook order in our wx build.
- **Testable result:** a filled-in section 3.3 table and chokepoint list, and the owner's decisions.
- **Risk:** low for the private-desktop variant, which launches a process but never shows anything on the
  owner's desktop (say so in the brief). The VM variant needs the owner's setup, and the local variant needs the
  owner (see above).

### Phase 1: automation core library (M, about 5.1k + 4k tests, Sonnet)

- **Scope:**
  - add `src/libslic3r_automation` with the core files in 5.1;
  - add `tests/automation`;
  - wire `src/CMakeLists.txt` (before wx is found) and `tests/CMakeLists.txt`.
  - Upstream rebrand: `ORCA_MCP_TOKEN` becomes `EDGE_MCP_TOKEN` (keep the old name as an alias?), server name
    and paths.
  - `MCP` options default to an ephemeral port.
- **Upstream source:** #17819 files as at upstream main.
- **Adaptations:**
  - name strings;
  - ephemeral port default;
  - `SO_EXCLUSIVEADDRUSE` on Windows;
  - drop McpStdioBridge, McpReplay, McpReplaySummary, or keep them compiled but unused (cheaper to track
    upstream).
- **Tests:** upstream `test_mcp_core.cpp` (2,236 lines), `test_mcp_http.cpp`, `test_mcp_protocol.cpp`,
  `test_mcp_token.cpp`, `test_mcp_paths.cpp`, `test_mcp_setup.cpp`, `test_command_catalog.cpp` (automation
  version). The house rules say edgebuild adds test exes to the targets by themselves, so `--tests
  automation_tests` may just work; confirm before the first job (D12).
- **Agent check:** `automation_tests` green on Windows and the Mac slot.
- **Risk:** low. No wx and no GUI change; nothing runs unless something links it.

### Phase 2: endpoint, runtime skeleton and agent test mode (M, about 4-5k, Opus)

- **Scope:**
  - `McpEndpoint`, `AutomationRuntime` (McpRecorder and the person path stubbed), `ActivityLog`;
  - CatalogTools trimmed to `tool_list`, `tool_describe` and `tool_call`;
  - AppTools trimmed to `app_state`, `app_wait`, `app_log`, `undo`, `redo` and `job_cancel`;
  - `--mcp` and `--mcp-port` in `PrintConfig.cpp`;
  - `GUI_App` owning endpoint and runtime;
  - the UiInvoker dispatcher on `MainThreadGate`;
  - **agent test mode** (refuse the default datadir, the chokepoints from S0.2);
  - `RemoteAccess::Mode::Automation`;
  - `show_window()` suppressed in agent test mode;
  - the Python client `tools/mcp/edge_mcp.py` (from `orca_mcp.py`: attach by datadir, call, screenshot to file,
    launch as D1 decides).
- **Adaptations:** these are the risky ones. Dialog policy, gates, chokepoints and the catalog built without
  NativeCommands: a small `register_edge_commands()` in place of `register_all_commands()`.
- **Tests:**
  - slic3rutils cases from `test_mcp_core.cpp` (GUI side), `test_mcp_config.cpp` (port and token parts) and
    `test_mcp_protocol.cpp`;
  - new cases: agent test mode refuses the default datadir; excluded tools are absent; a Send attempt is refused
    at the chokepoint.
- **Agent check:**
  - install a copy;
  - pre-seed the scratch datadir the way the existing gates do (`tests/phone/*.py`), so the first-run setup
    wizard does not open before the dialog tools exist;
  - start it with `--mcp --datadir C:/Dev/EdgeSlicerTest/<name>/dd` per D1;
  - `edge_mcp.py call app_state`, `app_wait {for: ready}` and `app_log`;
  - confirm `server.json` is under the scratch datadir and nothing was written to %APPDATA%;
  - stop the process by PID.
- **Risk:** medium-high. These are the shared-state changes, and the dialog policy affects phone requests.

### Phase 3: GUI inspection, dialogs and in-app input (L, about 10k, Opus)

- **Scope:**
  - UiInspector, UiRefs, CanvasTarget, ModalTracker, WebPages + `page_agent.js`, SyntheticInput and the
    `popup_menu()` / `get_key_state()` call sites the inspector needs;
  - the ImGui test-engine hooks (`deps_src/imgui` 3 files, `ImGuiWrapper`);
  - GuiTools (`widget_list`, `widget_click`, `widget_set_value`, `keyboard_press`, `mouse_gesture`,
    `dialog_answer`, `dialog_auto_answer`, `page_buttons`);
  - `window_list`;
  - `view_set`.
- **Adaptations:**
  - our widgets differ from upstream's (check every `dynamic_cast` in UiInspector against our `Widgets/*`);
  - our extra panels (Printers tab, Showcase, DeviceTab variants, hub pages) need readable labels;
  - `kHiddenFromAutomation` has no windows yet;
  - CAD code stays behind `#ifdef`;
  - `deps_src/imgui` is vendored source in our tree too (`git ls-tree origin/main deps_src/imgui`), so no deps
    rebuild (**unverified**: check that our imgui copy matches the upstream lines patched).
- **Tests:** `test_mcp_ui.cpp` (739), `test_mcp_web.cpp` (532), and the parts of `test_mcp_tools.cpp` (1,693) and
  `test_mcp_results.cpp` (2,736) that cover these tools.
- **Agent check:**
  - in a test copy, `widget_list` of the main window;
  - open Preferences through `widget_click` on its menu item;
  - read it with `widget_list`, close it with `dialog_answer`;
  - open a gizmo and read its ImGui items;
  - confirm the foreground window never changed (log `GetForegroundWindow` before and after) and the cursor
    position is unchanged.
- **Risk:** high. This is the largest adapted code, touching many GUI files, and the riskiest for conflicts with
  future upstream ports.

### Phase 4: screenshots (M, about 2.5k, Opus)

- **Scope:**
  - `window_screenshot` with targets main, canvas, topmost dialog and window: ScreenCapture,
    ScreenCapture_win, and RecordingTools' screenshot part;
  - `GLCanvas3D::render_and_capture()`.
- **Adaptations:**
  - the canvas target uses our FBO path (`ensure_gl_ready()`, as `render_gcode_preview_image` does), so it works
    with the window hidden or on a private desktop, not only "shown on screen";
  - link d3d11, dwmapi and runtimeobject;
  - macOS ScreenCaptureKit later, through the Mac session.
- **Tests:** `test_mcp_scene.cpp` (1,932) capture parts; `test_mcp_results.cpp` image results.
- **Agent check:**
  - capture the canvas after loading a cube and compare with a reference PNG by a tolerance;
  - capture Preferences;
  - read the PNGs (the agent can view images).
- **Risk:** medium. GL readback differs by driver; WGC may draw a border on some Windows builds.

### Phase 5: a few project, object, plate and preset commands (M-L, about 2.5-4k, Sonnet for the thin ones, Opus where Operations are ported)

- **Scope:** the commands listed in 5.1.
- **Choice (D11):** port the matching Operations functions (ProjectOps 368, PlateOps 487 and parts of
  ObjectOps / PresetOps / RunStatus), or call our instance API's existing GUI-thread handlers.
  - Recommendation: the Ops functions for `plate_slice` (RunStatus gives the "superseded" rules), and our handlers
    elsewhere.
- **Tests:** the matching `test_operations.cpp` (2,609) cases, and `test_mcp_tools.cpp` cases.
- **Agent check:**
  - `project_import` a Benchy from `resources/handy_models`;
  - `plate_slice`;
  - `view_set {tab: preview}`;
  - `window_screenshot {target: canvas}`;
  - `settings_set` a value, re-read it with `settings_get`.
  - This is the "can the agent see my GUI change" loop end to end.
- **Risk:** medium. Slicing is reached through the same Plater calls, and G-code is unchanged with the server off
  (run the gcode gate once).

### Phase 6 and later (optional, XL, owner decides after phase 5)

- Speed Dial (#14697, #15562 and follow-ups) as a user feature.
- The full CommandCatalog and NativeCommands.
- The Operations layer.
- The journal with replays and `--run file.json`.
- Recording, the Action Replay dialog and the Agent Activity pane.
- Plugin tools and plugin-offered operations, reworked for our out-of-process sandboxed host.
- `script_run` only with a redesign that runs inside our sandboxed helper.
- The Design-tab tools once the Design tab is on main.
- The Linux sweep (no hosted CI minutes today).

### 6.1 Totals

| Phase | Size | Lines | Model | Days |
|---|---|---|---|---|
| 0 | S | spikes | Opus | 1-2 |
| 1 | M | 5.1k + 4k tests | Sonnet | 2-3 |
| 2 | M | 4-5k | Opus | 3-4 |
| 3 | L | 10k | Opus | 5-7 |
| 4 | M | 2.5k | Opus | 2-3 |
| 5 | M-L | 2.5-4k | Sonnet + Opus | 3-5 |
| **1-5** | | **about 25-30k** | | **15-22** |

Builds: phase 1 is test-only (Mac slot eligible). Phases 2-5 each need one full app build with `--install`, a
scratch datadir, and one gcode gate at phase 2 and phase 5 (server off must be G-code identical).

---

## 7. Alternatives (question 7)

| Option | Pros | Cons |
|---|---|---|
| **(a) Full port tracking upstream** | Everything upstream has: about 139 non-Design commands, replays, recording, Speed Dial, Run Script. Future upstream GUI PRs that assume `popup_menu()`, `Prompts`, CommandCatalog or Operations port cleanly. Upstream's sweep tests apply. | More than 100k lines plus Speed Dial. It needs the Operations refactor of Plater, Preferences and ObjectList that conflicts with our heavy changes there. In-process Python contradicts our sandboxed plugin host. Most of it is a user feature the owner has not asked for. Months of agent and build time. |
| **(b) Minimal slice (recommended)** | Gives agents exactly the GUI self-check. Keeps upstream's protocol, file layout, guards, job model and tests, so later growth toward (a) is additive. The wx-free core is mechanical and well tested upstream. | 25-30k lines and 15-22 agent-days. The window-placement problem still needs phase 0. Our trimmed files diverge from upstream, so future upstream MCP fixes need hand merging. |
| **(c) Extend our instance API (`RemoteAccess`) with `/api/ui/tree`, `/api/ui/screenshot`, `/api/ui/dialogs`, `/api/ui/press`** | Smallest (3-8k). Reuses the existing loopback listener, `call_on_main`, `MainThreadGate` and our `DialogPolicyHook`, which already tracks and answers modals. Agents already drive test copies through this API in `tests/phone/*.py`. Our FBO renders (`preview.png`, thumbnails) already work with a hidden window. No new port, token file or deps. | It reinvents UiInspector, ModalTracker and capture unless lifted from upstream (most of the size). No guards or job model. The instance API has no token or Host check today, and adding screen capture to it makes that matter more. No standard MCP client support. It does not move us toward upstream. Like (b), it cannot picture wx dialogs without a shown window. |
| **(d) Do nothing** | No cost, no new attack surface. | GUI changes keep waiting for the owner's hand test. Upstream GUI PRs increasingly carry MCP hooks (`popup_menu`, `get_key_state`, `Prompts`, `kHiddenFromAutomation`, about 150 call sites today) that each future port must strip or stub. |

**Recommendation: (b), gated on phase 0.**
- If the owner wants the cheapest possible start, (c) with the upstream UiInspector and ScreenCapture lifted into
  the instance API is a valid first step. Those two files are most of the value and are needed by (b) anyway.
- Even under (c) or (d), porting `SyntheticInput.cpp` and the `popup_menu()` / `get_key_state()` call sites
  (about 300 lines) is worth doing, because it makes future upstream GUI ports apply cleanly.

---

## 8. Open decisions for the owner

| # | Decision | Recommended answer |
|---|---|---|
| D1 | Where does an agent's test copy show its windows: a private Win32 desktop (unverified, spike S0.1), the build VM in an auto-logon session, or a non-activating window on the local desktop (spare monitor or virtual desktop)? Our `--hidden` start is not an option (3.3). | Try the private desktop first. Fall back to the VM session. Use a local non-activating window only if the owner is fine with seeing it. |
| D2 | Which option: (a) full, (b) minimal slice, (c) instance-API routes, (d) nothing? | (b), after phase 0 |
| D3 | Ship it to users or keep it for agents? | Compile it in, but serve only with `--mcp` and a non-default `--datadir` (agent test mode). No Preferences toggle and no release-note mention for now. Revisit for users later. |
| D4 | Agent test mode cuts printers, cloud, LAN discovery, plugin downloads, update checks and the hub at their chokepoints, not by tool names? | Yes |
| D5 | MCP port | Ephemeral by default, published in `<datadir>/mcp/server.json`. `--mcp-port N` for a fixed one. Never 13619. |
| D6 | Python `script_run`, `--run file.py`, the Run Script panel | Exclude. Our plugins run Python in a sandboxed helper process and upstream's runner runs in-process. Reconsider only as a redesign inside the helper. |
| D7 | In-app input tools (`widget_click`, `widget_set_value`, `keyboard_press`, `mouse_gesture`, `dialog_answer`, `dialog_auto_answer`) | Allow, in agent test mode only. Exclude `webview_run_javascript`. |
| D8 | `window_set` | Size and move only. No raise, minimize, maximize or restore. |
| D9 | Dialog policy while MCP drives a test copy | A new `Automation` dialog mode: dialogs show and are not auto-answered, so the agent can inspect and answer them. `show_window()` never raises in this mode. |
| D10 | stdio bridge (`--mcp-stdio`) | No. Agents use HTTP with the discovery file. |
| D11 | For phase 5 commands, port upstream Operations or call our instance API's handlers? | Ops for `plate_slice` (RunStatus); our handlers elsewhere. Revisit if (a) becomes the goal. |
| D12 | New `automation_tests` test exe in edgebuild runs | Yes. The house rules say edgebuild adds test exes by itself; the lead confirms on the first phase 1 job. |
| D13 | Harden the existing instance API (loopback `Host` check, optional token), as its own small PR | Yes, independent of MCP |
| D14 | Use upstream's `orcaslicer-mcp-skills` agent plugin? | No. Write an Edge skill (`gui-check`) that wraps launch, attach, screenshot and teardown with the house rules. |

---

## 9. Licence and attribution

- OrcaSlicer and EdgeSlicer are both AGPL-3.0 (`LICENSE.txt` in both trees), so ported code keeps its licence.
  Credit #17819 (SoftFever) in commit messages and the PR body, as other ports do.
- No third-party licence headers were found in `GUI/Mcp/`, `GUI/Operations/`, `src/libslic3r_automation/` or
  `resources/web/mcp/page_agent.js` (`git grep -i` for licence, copyright, Apache, MIT, Playwright: none).
  - The doc says the page agent lists a page "after Playwright's accessibility snapshot". That reads as a design
    model, not copied code (**unverified** beyond the grep).
- `deps_src/imgui` changes are edits to vendored Dear ImGui (MIT), which we already ship.
- The Windows capture uses the Windows SDK (WinRT Graphics Capture, d3d11, dwmapi, runtimeobject): system
  libraries, no new redistributable.
- `MkvWriter` is upstream's own code.
- Recording uses the user's system `ffmpeg` as a separate program. It is not in the slice. Our bundled LGPL ffmpeg
  is a different matter.
- Upstream's `orcaslicer-mcp-skills` repository is separate and its licence was not checked (D14 says do not use
  it).

---

## 10. What was not verified

- Whether OpenGL, FBO renders, `PrintWindow` or WGC work for a process on a private Win32 desktop or a cloaked
  window (S0.1).
- Whether `glc->SetFocus()` in a background test copy can change the system foreground on the owner's Windows 11.
- Whether `IsBorderRequired(false)` removes the WGC capture border on the owner's Windows build.
- wx's hook call order for two `wxModalDialogHook`s in our wx build (S0.3).
- That our `deps_src/imgui` copy matches the upstream lines the hook patch edits.
- Our wxWidgets baseline against upstream's. We build from `SoftFever/Orca-deps-wxWidgets` (branch head, shallow)
  and upstream pins `OrcaSlicer/Orca-deps-wxWidgets`. Only upstream's pin change in #17819 was compared (GTK file
  dialog only).
- Exact chokepoint functions for agent test mode (S0.2).
- PR numbers for `FilamentMapPanel.hpp` and `SyncAmsInfoDialog.hpp`: not looked up (they are not in the slice).
- What `AutomationRuntime.cpp` calls in upstream's `PluginManager`, against ours.
- GitHub reports 0 additions for some large files in #17819, so the per-area table in 2.2 undercounts. Section 1
  uses tree line counts.

---

## 11. Phase 0 results (2026-12-08)

The owner chose "slice first, then full" and a private hidden Windows desktop for test copies (D1, D2). Sections 0
to 10 above are the plan as written before the spikes; this section records what the spikes found. Code facts are
from our `origin/main` c8bcf5d9c1 and the wx source our deps build from
(`deps/build/dep_wxWidgets-prefix/src/dep_wxWidgets`). Line numbers are of that commit.

### 11.1 S0.1: a test copy on a private Win32 desktop (verified by running it)

**Result: it works, with one limit.** A test copy runs normally on a desktop it never shows, gets past the Setup
Wizard with a seeded data folder, and gives pictures of the 3D scene through an in-app FBO render. `PrintWindow`
pictures every wx control but leaves the 3D canvas area blank.

How it was run (launcher `DeskSpike2.cs`, a scratch file, not in the repo):

- `CreateDesktop` (never `SwitchDesktop`), then `CreateProcess` with `STARTUPINFO.lpDesktop`, created suspended and
  put into a job object with `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` before it runs, so the WebView2 helpers end with
  it and nothing else does.
- Copy: `C:/Dev/EdgeSlicerTest/mcp_spike`, a file copy of the shared baseline (main at e2dd28a4a5), with an
  `edgeslicer_no_hub` marker, started with
  `--datadir C:/Dev/EdgeSlicerTest/mcp_spike_dd --no-hub <install>/resources/handy_models/OrcaToleranceTest.stl`.
- Seeded data folder: an `EdgeSlicer.conf` with one printer model (Snapmaker U1), `firstguide/finish = true`,
  and `installed_networking`, `check_for_updates_on_startup`, the three preset-sync switches and
  `snapmaker_auto_login` off. It carries no printers, access codes or accounts.

What was seen:

| Check | Result |
|---|---|
| Start past the wizard | The log says `config_wizard_startup: config existed=true, firstguide/finish=true ... -> wizard: none`; the main window (1200x800, "Untitled - EdgeSlicer") was up after 6 s with the model loaded. |
| OpenGL | Context 4.6 core granted; "first Prepare (3D) frame rendered without GL errors". |
| In-app FBO render | `GET /api/plates/0/thumbnail.png` on the copy's own loopback instance API answered 200 with a 512x512 PNG in 22 ms, showing the loaded model shaded and in colour. The pixels come from `RemoteAccess::api_plate_thumbnail` (RemoteAccess.cpp 885), which calls `GLCanvas3D::ensure_gl_ready()` and `GLCanvas3D::render_thumbnail` (the framebuffer path). |
| `PrintWindow` (`PW_RENDERFULLCONTENT`) from a thread attached to that desktop | The whole wx side came out right: title bar, tab bar, plate strip, Printer, Filaments and Process panels. The 3D canvas area came out white. |
| The owner's desktop | Foreground window handle and process were the same before and after; nothing was shown or raised there. |
| Real profile | `%APPDATA%/EdgeSlicer/EdgeSlicer.conf` had the same modification time before and after (read only). |
| Network plug-in, hub | No plug-in loaded (none in the copy or the data folder), no hub started (`<datadir>/hub` held only `instances/`). |
| Teardown | The copy did not exit within 20 s of `WM_CLOSE` (most likely the unsaved-project question, not checked), so the launcher ended its own job object. |

What this does and does not prove:

- **Proved:** an FBO render of the Prepare scene works on the private desktop, so phase 4's canvas target can use
  our framebuffer path there, as section 6 planned.
- **Not the same thing as a canvas screenshot:** the picture is the plate thumbnail renderer (model on a
  transparent background, fixed camera), not the Prepare canvas with bed, gizmos, toolbars and ImGui panels.
  `GLCanvas3D::render_and_capture()` (phase 4) must be written to render the real canvas frame into a framebuffer
  and is **still unverified** on the private desktop. Nothing found here suggests it would fail: the context, the
  first on-screen frame and a framebuffer render all work.
- **Not tested:** Windows Graphics Capture on that desktop (upstream's first choice; `PrintWindow` is its
  fallback), a modal dialog's `PrintWindow` picture, and the G-code preview render.
- **Still open from section 10:** whether the startup update and profile checks made an HTTP request with the
  switches above off (the copy logs at warning level, which does not show it). Agent test mode must cut them
  whatever the settings say (11.2).

Launcher notes for phase 2's `tools/mcp` launcher:

- the first spike's launcher read `ExitCode` from a process object it had not started; wait on the process handle
  and call `GetExitCodeProcess` instead;
- bounded waits only, no polling scripts;
- a seed conf copied from another data folder carries its absolute paths (`ultra_gcode_archive_dir` pointed at the
  first spike's folder here); write the seed from a fixed template.

### 11.2 S0.2: the chokepoints agent test mode must cut (read in code, nothing run)

**There is a mode to copy.** `GUI_App::s_showcase_render_mode` (set in `GUI_Run`, GUI_Init.cpp about 57, before
`new GUI_App()`) already cuts the network plug-in, the hub and the window raise for `--showcase-render` jobs. Its
early return in `post_init` is too blunt for an interactive copy, so agent test mode needs its own flag set at the
same place, with the gates below.

**Where the flag goes:** `--hidden`, `--no-hub` and `--take-hub` are defined in `PrintConfig.cpp` 15877-15890
(`CLIMiscConfigDef`), read into `GUI_InitParams` in `Snapmaker_Orca.cpp` 2080-2082, and applied in `GUI_Run`
(`RemoteHub::init_hub_mode`). `--datadir` is read in `common::set_datadir_from_command_line` (common_func.cpp 173)
and again at `Snapmaker_Orca.cpp` 8275. There is no `is_test_copy()` today; the `edgeslicer_no_hub` marker is the
nearest thing.

Startup with a fresh data folder reaches the network before any click, in this order (`GUI_App.cpp`): the network
plug-in load in `on_init_network` (4529; 4105 forces `installed_networking` on whenever the plug-in file is in
`<datadir>/plugins`), `init_flashnetwork`, `start_remote_access` (which spawns the hub), then in `post_init`
`preset_updater->sync`, `sync_web_async`, `check_new_version_sf` and `maybe_start_bambu_sync` with its 30 s timer
(1740-1754), `m_agent->start_discovery` (1775, Bambu SSDP) and the Snapmaker silent sign-in timer.

| What | File and function | Cut |
|---|---|---|
| **Never create** | | |
| Network plug-in, `NetworkAgent`, Bambu cloud session, SSDP, Bambu print and send jobs, `MachineObject` commands | `GUI_App::on_init_network(bool)` (GUI_App.cpp 4529) | Early return as the showcase branch does (managers without an agent, no `init_flashnetwork`). `restart_networking` calls it again, so the cut sits inside. With no agent, `PrintJob`, `SendJob`, `MachineObject::publish_json` (DeviceManager.cpp 3378) and `start_discovery` have nothing to call. |
| FlashForge closed library | `GUI_App::init_flashnetwork` (GUI_App.cpp 4678; also called from `FFDeviceTab.cpp` 144) | Refuse inside it |
| Hub, go2rtc, tailscale | `RemoteHub::ensure_running` (RemoteHub.cpp 8787), the only spawn site | `RemoteHub::disable_spawn()` in `GUI_Run`; do not seed `<datadir>/hub` |
| Startup sync and update batch | the `CallAfter` lambda in `GUI_App::post_init` (1740-1754) | Skip `preset_updater->sync`, `sync_web_async`, `check_new_version_sf`, `maybe_start_bambu_sync` and the timer |
| Snapmaker silent sign-in | `GUI_App::sm_start_silent_login` (6228) | Skip |
| Python plug-in runtime | pref gate at GUI_App.cpp 4269 | Keep off |
| **Refuse with a clear message** | | |
| Print-host uploads, every host | `PrintHostJobQueue::priv::perform_job` (Utils/PrintHost.cpp 504) | At the top: `SnapmakerLan::run_script` (671) runs before `upload()` (694) |
| Phone and hub sends | `RemoteSend::run` (RemoteSend.cpp 2544), and `RemoteAccess::api_send` (2831) because `prepare` can already connect a Bambu printer | Refuse |
| Printer control | `RemoteControl::run` (RemoteControl.cpp 1563); route `RemoteAccess::api_printer_control` (2935) | Refuse |
| Bambu Connect hand-off | `Plater::send_to_bambu_connect` (Plater.cpp 26742) | Refuse: it opens `bambu-connect://` in another app and bypasses every other cut. **Owner decision 2026-12-18 (review of #1553, D1): kept as a stub under the test copy's rules.** In agent test mode the export goes to `<datadir>/mcp/out/bambu-connect` (`BambuConnect::prepare_agent_stub_dir`; the system temp folder `%TEMP%\EdgeSlicer\bambu-connect` is neither written nor pruned), `BambuConnect::may_open_bambu_connect()` refuses the launch and counts it (`AgentTestMode::refuse`), no URL, protocol handler, program or network is touched, no plug-in lifecycle event fires, and the plate history entry has connection `bambu_connect_stub` ("Bambu Connect (test stub, nothing sent)"). A normal start is unchanged. No MCP tool calls it; an agent reaches it only through the menu item (`widget_click`), and the launcher's `no_export_or_send_tool` check still fails on any real send/upload/print tool. **Planned:** a security tier for actions that hand work to something outside the copy, designed separately (not in this PR); until then the stub is the only form this path takes in agent test mode. |
| **Transport (covers what the above miss)** | | |
| HTTP | `Http::priv::http_perform` (Utils/Http.cpp 699), under every `perform()` and `perform_sync()` | Refuse every host that is not loopback through the error callback (a bare return leaves callers waiting). Private LAN addresses are printers, so they are refused too. |
| MQTT | `MqttClient::Connect` (Utils/MQTT.cpp 237); `ElegooCc2` `PahoTransport::connect` (ElegooCc2Net.cpp 54) | Refuse |
| Websockets and raw TCP | `WebSocketClient::connect`, `MoonrakerWs::connect` (MoonrakerWs.cpp 56), `CrealityWsClient::open` (CrealityPrint.cpp 320), `SdcpMonitor::Link::connect` (ElegooSdcpMonitor.cpp 372), `BeastSdcpTransport::open`, `TCPConsole::run_queue` (TCPConsole.cpp 163), `U1MoonrakerProbe` `run` (237) | Refuse |
| Direct curl | `FFUtils::getHttpHeaders` (FFUtils.cpp 531), `relay_perform` (plugin/ipc/PluginLocalhostRelay.cpp 1148) | Refuse |
| LAN discovery | `Bonjour::priv::lookup_perform` / `resolve_perform` (Utils/Bonjour.cpp 884, 982), `Flashforge::discover_printers` (Flashforge.cpp 390), `CrealityHostDiscovery::scan` (148) | Refuse |
| **Outside the app** | | |
| Web views | `WebView::CreateWebView` (Widgets/WebView.cpp 681) | A navigation veto for non-local URLs. WebView2's own background traffic cannot be stopped from here. |
| Browser and program launches | about 100 `wxLaunchDefaultBrowser` / `ShellExecute` sites, no single wrapper | Needs a wrapper, or the owner accepts that a clicked link opens the owner's browser. **Open decision for phase 2** (D15 below). |

This table came from a read-only survey; three entries were re-read by hand (`on_init_network`, the forced
`installed_networking`, the `post_init` batch) and the rest were not. Closed libraries (UltraNet, BambuSource,
FlashNetwork, cxnet, crashpad) make their own connections and can only be cut by not loading them.

The per-instance loopback API (`RemoteAccess::start`, RemoteAccess.cpp 564) and the page server start whether or
not the hub runs. Both are loopback only and can stay; S0.1 used the first. The instance API has no token and no
Host-header check today, which is a separate matter from the MCP endpoint's token.

Not verified by this pass (read lightly or not at all): `AppUpdateCheck.cpp`, `TimeSyncManager`, the HomePlugins
fetch, FlashForge `LoginDialog`, `OAuthJob` / `AccountProviders`, the camera relays (`BambuCamRelay`,
`ElegooCamRelay`, `RemoteTimelapse`), panel and status timers (PrintersPanel, `PrintHostDeviceStatus`,
`RemoteEvents::heartbeat`), whether every `MqttClient::Publish` fails cleanly when not connected, and whether the
Home and wizard web views load remote URLs. Phase 2 must add a test that a started copy in agent test mode opens
no non-loopback socket, which would catch what this list misses.

### 11.3 S0.3: two modal hooks and two UI-thread hand-offs (read in code)

**wx's hook order (verified in `src/common/modalhook.cpp` and `include/wx/modalhook.h`):**

- `wxModalDialogHook::Register()` does `ms_hooks.insert(ms_hooks.begin(), this)`: the hook registered last is
  called first.
- `CallEnter()` calls each hook's `Enter()` in that order and returns the first value that is not `wxID_NONE`,
  skipping the rest.
- `WX_HOOK_MODAL_DIALOG()` returns that value from `ShowModal()` **before** it creates the exit guard, so when a
  hook pre-empts a dialog, **no hook's `Exit()` is called**, including hooks whose `Enter()` already ran.

**What that means for us:**

- Our `DialogPolicyHook` is registered in `GUI_Run` before the app exists (`RemoteAccess::install_dialog_policy`).
  Upstream's `ModalTracker` registers in its constructor, when the automation runtime starts, so it is called
  first.
- `ModalTracker::Enter` returns an answer only for a native dialog an auto-answer rule matches. Otherwise it pushes
  the dialog on its stack and returns `wxID_NONE`, and relies on `Exit()` to pop it.
- If our hook then answers the dialog (Background mode for a hidden instance, or Request mode while an instance-API
  request holds an `AutoConfirmScope`), the dialog never opens and `ModalTracker::Exit` never runs. The tracker
  keeps a dialog that does not exist: `app_state.dialogs` lists it and every Mutate call is refused as "behind a
  modal".
- **So in agent test mode `RemoteAccess::dialog_mode()` must return the new `Automation` mode unconditionally**
  (plan 4.2 item 6), before the `s_auto_confirm_depth` and `hidden()` checks, and `DialogPolicyHook::Enter` must
  return `wxID_NONE` for it. Whether our hook's own modal counting and the heartbeat's "a dialog on the PC is
  waiting" path (which can end in `RemoteAccess::show_window`) need the same gate was not traced; `show_window`
  already has the showcase gate (RemoteAccess.cpp 374) and should get the agent-test-mode one.
- The reverse order (our hook first) would be safer still, but wx offers no way to register at the back; the
  unconditional `Automation` mode makes the order irrelevant.
- A phase 2 test should open a dialog while an instance-API request is in flight in agent test mode and check that
  the tracker's stack is empty after it closes.

**`UiInvoker` on `RemoteAccess`:**

- `UiInvoker` takes a `UiDispatcher` with one method, `post(std::function<void()>)`, and a callback that returns
  `GuardState` (closing, suspended, modal and the dialog list) on the UI thread.
- The dispatcher maps onto `RemoteAccess::post_to_main(fn)`, which goes through the `MainThreadGate`: a closed gate
  drops the closure without running it. `UiInvoker` already copes with a closure that never runs: it gives up
  after its queue timeout (10 s) with `UiCallNotRun`.
- `GuardState.closing` and `suspended` read `RemoteAccess::gui_closing()` (the gate is closed for quit and for the
  language-change rebuild), so the refusal is immediate instead of after 10 s. The modal fields come from
  `ModalTracker`.
- `RemoteAccess::call_on_main` is not needed: `UiInvoker` does its own waiting.

### 11.4 Phase 1 as ported (branch `feat/mcp-core`)

- Ported unchanged from upstream 8f7fe7b54b, then adapted in separate commits: `CommandCatalog`, `CommandTypes`,
  `ActionIds`, `Mcp/McpArguments`, `WindowNames`, `McpProtocol`, `McpServerInfo`, `McpOptions`, `McpPaths`,
  `McpToken`, `UiInvoker`, `JobRegistry`, `FollowedThreads`, `McpJournal`, `McpReplay`, `McpCore`, `McpHttpServer`;
  the library `src/libslic3r_automation`; the suite `tests/automation` as the new test exe `automation_tests`.
- `McpReplay` came along because `McpJournal.cpp` includes it; its test came with it.
- `McpHttpServer` is in as a library class with its tests (they bind loopback on an ephemeral port inside the test
  exe). Nothing in the app creates one.
- Not ported: `McpStdioBridge` (D10), `McpSetup` (the text the Preferences picker copies; D3 says no toggle, and
  half of it is stdio), `McpReplaySummary` (Action Replay's dialog), with their tests.
- Edge changes: default port 0 instead of 13619, `SO_EXCLUSIVEADDRUSE` on Windows, the EdgeSlicer name in what a
  client reads, the version from `libslic3r/libslic3r.h`. File-format and protocol keys keep upstream's spelling
  (`orca_replay_version`, `orcaslicer/exact_numbers`, the `orca_command` action prefix).
- Nothing in the app links the library: no listener, no thread, no CLI flag, no hook.
- `McpServerInfo`'s instructions text still describes upstream's full command set; phase 2 trims it to the
  commands we register before anything serves it.
- The merge checks do not run `automation_tests` until the lead adds it to their test list.

### 11.4.1 Phase 2 as built (branch `feat/mcp-endpoint`, stacked on `feat/mcp-core`)

**Served:** `EdgeSlicer.exe --mcp --datadir <scratch> [--mcp-port N]` starts agent test mode and, at the end of
`post_init` (see the 2026-12-09 fix below), the MCP endpoint on `127.0.0.1` (bearer token from `EDGE_MCP_TOKEN` or `<datadir>/mcp/token`; port
picked by the system unless `--mcp-port` names one; port, pid and token published in `<datadir>/mcp/server.json`,
removed when the endpoint closes). Three tools: `app_state`, `app_wait`, `app_log`.

**Fail closed.** `--mcp` (or `--mcp-port` alone) is refused with exit code 2 before `initSentry()`, the first
reader of a data folder, in both entry points, unless `--datadir` is absolute and outside the per-user application
data folder as a whole (`%APPDATA%`, `~/Library/Application Support`, the XDG config folder) and outside the
portable `data_dir`; ports 13618, 13619 and 13640-13659 are refused too (`src/common_func/McpLaunchGuard.hpp`,
header-only, unit-tested in `tests/automation`).

**Agent test mode** (`libslic3r/AgentTestMode`) is set in `GUI_Run` before the app object exists. Beside the 11.2
chokepoints it cuts: the startup wizard (a fresh scratch folder would open it every time), HTTP redirects (one from
a loopback page could name another host), every web view navigation to another host
(`WebView::CreateWebView`), and the program launches of D15.

**D15 as built.** `slic3r/GUI/AgentLaunch.hpp` holds `launch_default_browser()` and `launch_default_application()`;
all 91 `wxLaunchDefaultBrowser` / `wxLaunchDefaultApplication` calls in 46 files go through them, and a test in
`tests/automation` fails if a raw call comes back. The launches that do not use wx's two functions refuse at their
own function: the file manager (`desktop_open_*`, two `open_folder`), the external editor, Bambu Studio, Blender, a
second EdgeSlicer (`start_new_slicer_or_gcodeviewer`), the hub's `spawn_process` / `run_capture`, the camera stream
tools, ping, the elevated firewall fix, the WebView2 runtime download and post-processing scripts (which throw, so
an export with scripts fails loudly). Not cut, on purpose: the bundled helpers EdgeSlicer runs for itself (paint
split worker, ffmpeg for Showcase, the plug-in host, which is behind its own off-by-default flag), drive eject,
and FlashForge's log export, which only reads local system information.

**Differences from the phase 2 scope above:**

- No `RemoteAccess::Mode::Automation`. Seventeen call sites test `dialog_mode() != Mode::Interactive` to
  auto-answer; a fourth value would have to be taught to each. In agent test mode `dialog_mode()` returns
  `Interactive` first thing, so nothing answers a dialog, the modal tracker sees every Enter and Exit, and a
  phone-style request that opens a dialog waits until the dialog is closed.
- `ModalTracker` is the stack only (upstream's class and method names); auto-answer rules, native dialogs and
  button presses come with phase 3.
- `AutomationRuntime` is the skeleton: dispatcher on `RemoteAccess::post_to_main` (the `MainThreadGate`),
  `UiInvoker`, `JobRegistry`, `McpCore`, ready and suspend/resume. No recorder, activity log, journal, inspector,
  plug-in or run scopes.
- `McpEndpoint` has no takeover of a port another window holds: every copy has its own data folder and an
  ephemeral port.
- Deferred to the phase that brings what they act on: `tool_list` / `tool_describe` / `tool_call` (nothing is
  unlisted yet), `undo` / `redo` (no command changes the project yet), `job_cancel` (no cancellable job yet),
  `ActivityLog`.
- `tools/mcp/edge_mcp.py` is new, not a port of `orca_mcp.py`: a ctypes launcher (private desktop, job object,
  PrintWindow, WM_CLOSE to its own windows only, D17) plus a small HTTP client and the two checks below. No
  Windows-only C++ was added, so there is nothing to guard for macOS and Linux beyond the existing `#ifdef`s.
- The scratch folder is not pre-seeded: with the wizard cut it starts empty, which also avoids copying absolute
  paths from another folder (11.1).

**Found by the private-desktop runs (2026-12-08):**

- On Windows the application library is a module of its own with its own copy of `common_func`, so the
  executable's `--mcp` never reached it and agent test mode stayed off. The library now reads the flag itself
  (`common::read_mcp_from_command_line`) and refuses a real profile a second time.
- "No outbound connection beyond loopback" holds for the main process only. In each run one WebView2 helper
  (`msedgewebview2.exe`, in the copy's job) opened one connection to a Microsoft address on port 443. The app's
  own cuts do not reach that process; the launcher reports it and does not fail on it. Open for phase 3.
- The dialog check posts a broken file to the instance API's `/api/project/open`, which only opens files under
  `<datadir>/hub/uploads/<folder>/`; the file has to be put there first. Both dialogs were listed by `app_state`
  while the request was in flight, and nothing answered them.
- Of the three new test cases the phase 2 scope names, two exist (default data folder refused; a refused action is
  counted and logged). "A Send attempt is refused at the chokepoint" is covered by code only: no test drives a
  real send path, and "excluded tools are absent" has nothing to check until a tool is unlisted.

**Found by the Mac build (2026-12-09), fixed:** the endpoint was started at the end of the `GUI_App` constructor
instead of `post_init()`. `--mcp-port` was ignored (`init_params` is set after the constructor), and a start-up
that failed destroyed the application while the endpoint still served (use-after-free in a request). It now starts
at the end of `post_init()`; `McpEndpoint::shut_down()` shuts the request gate first and is final; `~GUI_App` stops
the endpoint for the paths where `OnExit` never runs. The gate is `McpRequestGate.hpp`, tested in
`tests/automation`. No graceful quit tool yet (phase 3): the Mac has to end a copy with SIGTERM.

### 11.4.2 Phase 3, first slice as built (branch `feat/mcp-inspector`, stacked on `feat/mcp-endpoint`)

Phase 3 is split into three PRs, each small enough to review: **3a** the read-only inspector and a quit command
(this one), **3b** dialog tracking and answering, **3c** in-app input. The canvas' own items (toolbars, gizmos,
ImGui panels) and the elements of web pages are further slices; in 3a a canvas and a web view are one node each.

**Commands added (three):**

| Command | What it does | Changes the app? |
|---|---|---|
| `widget_list` | The wx window tree as text: windows, fields with their setting keys, list rows, notebook tabs, the main menus. `target`: all, main, dialog, popup. | No. One side effect a person causes too: the main menus' update handlers run so each item is listed enabled or disabled as it would show. `menus: false` skips it. |
| `window_list` | The shown top-level windows; a dialog the system draws is `native: true`. | No |
| `app_quit` | Ends the copy as closing the main window does: endpoint closed, `mcp/server.json` removed, exit code 0. | Ends it |

**What 3a leaves out of upstream's inspector, absent and not stubbed:** `resolve()` and every action (click, set
value, key, mouse gesture, reveal, scroll into view, popup-menu capture), a window's ref as `target`, collapsed tree
rows, `DropDown` rows, canvas and ImGui items, web pages. Refs are issued and kept (the later slices resolve them)
but no command takes one yet.

**Rules this slice sets:**

- **Secrets:** a text field shows no value (its node says `value withheld`) when it has the password style, is
  named `kSecretField`, or is called a secret: its row label, tooltip or setting key holds password, passcode,
  access code, API key, token, secret or serial number. Only two fields in the tree use the password style, so the
  name rule carries most of it; it is a word list, not a guarantee. A web view's address is listed without its query and fragment.
- **`app_quit` never opens a dialog.** It refuses, with a `code`, when a modal dialog is open (`dialog_open`), a
  gizmo is mid-edit (`gizmo_editing`), a project switch is running (`project_switching`), or the window has unsaved
  changes or more than one open project (`unsaved_changes`) unless the caller passes `discard: true`. Only then it
  closes the main window with a close that cannot be vetoed, which by MainFrame's close handler shows no prompt;
  it saves nothing and writes no project file. The reply is sent first; the close runs a quarter second later.
- **No OS-level input, ever.** A source-scan test (tests/automation, "Phase 3: no call site drives the system
  pointer or keyboard") fails the build's tests on `SendInput`, `mouse_event`, `keybd_event`, `SetCursorPos`,
  `CGEvent*`, `XTest*`, pointer warps (`WarpPointer` in any form, GDK's) and `wxUIActionSimulator` anywhere under `src/`. One use predates the port and
  is allowed by file name: `GUI_ObjectList.cpp` ends a cell edit with a simulated Return on GTK and macOS (not on
  Windows). `ImGui::SetCursorPos` is ImGui's layout cursor and is not matched.

**Still open after 3a, for 3b and 3c:**

- The test that drives a real send path through a command that presses a button and shows the block holds lands
  with 3b: `dialog_answer` is the first such command.
- The rule for file dialogs and for anything that could write outside the scratch data folder or the paths the
  caller named lands with 3b (dialog answering). In 3a nothing answers a dialog.
- Dialogs the system draws (file, message, colour boxes) cannot be read: wx has no windows inside them.
- The WebView2 helper's one outbound connection on Windows is unchanged and undecided. A cut exists and is not
  applied: the environment variable `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS` (for example
  `--disable-background-networking --disable-component-update --no-pings`), set by the launcher for the copy only.
  It is not verified to remove the connection.
- The branch is built and run on Windows only. Not compiled on macOS or Linux: `class_name()`'s demangling branch
  and `main_menus()`'s menu-bar branch are unbuilt there.

### 11.4.3 Phase 3, second slice as built (branch `feat/mcp-dialogs`, stacked on `feat/mcp-inspector`)

**Command added:** `dialog_answer {button, dialog?}` presses one button of the innermost open modal dialog. The
press is the button's own click event handed to its handler inside the app; no pointer moves and no key is sent. It
is queued and runs right after the reply, because a button may open another dialog. `app_state.dialogs` now lists
each dialog's `buttons` (`id`, `label`, `enabled`) and whether it is `native`.

**The rule for file dialogs and writes (the frame's point 4), default-deny:**

- A file or folder picker **never opens** in a test copy. `ModalTracker::Enter()` answers it with cancel as it
  opens, by the dialog's class, whatever opened it; the refusal is counted and logged with the other agent test
  mode cuts.
- **No command hands a path to a dialog.** There is no auto-answer rule with a path, and nothing types into a
  dialog in this slice.
- So a button press can only make the app write where it already points: the scratch data folder, or a file the
  caller opened (for example Save on a project that has a path). A save that needs a new path asks a picker and
  gets cancel.
- `dialog_answer` refuses a disabled button, a button the dialog does not show, and a dialog the system draws.
  cancel and close end a dialog that has no such button, as its close box does; nothing else stands in for a button.

**Not ported from upstream:** auto-answer rules (`dialog_auto_answer`), presses of a system-drawn message box, a
picker answered with a path, the reading of a dialog's controls into one `message` (widget_list with target dialog
reads them instead).

**Still open for 3c:** the test that drives a real send path through the UI. It needs a command that clicks: no
instance-API route opens a send dialog (the send routes are refused before any dialog), and `dialog_answer` only
acts on a dialog that is already open. A system-drawn message box (`wxMessageBox`) cannot be answered; the launcher
can still close one by WM_CLOSE to the copy's own window.

### 11.4.4 Phase 3, third slice as built (branch `feat/mcp-input`, stacked on `feat/mcp-dialogs`)

**Command added:** `widget_click {ref}` clicks one element by its ref from widget_list: a menu item, a button
(wxButton, Button, SideButton), a checkbox, switch or toggle, or a notebook tab. The element's own click event is
handed to its handler inside the app, queued to run right after the reply. Refused: a stale ref, an element that is
not shown, disabled or hidden from automation, every other kind, and, behind a modal dialog, any element outside
that dialog.

**Left out on purpose:** typing (`widget_set_value`, `keyboard_press`), pointer gestures and clicks at a point,
list rows, the 3D canvas, ImGui and web pages. No command enters text, so the 3b rule "nothing types into a dialog"
still holds. Upstream's helper that builds pointer events is not ported.

**The send-path test (the frame's point 3):** `edge_mcp.py run --seed-send-preset --check sendpath` seeds a test
printer preset into the scratch data folder (a Snapmaker J1 whose host is 192.0.2.1, an address reserved for
documentation that cannot route), then drives the real path by clicks: Slice plate, Print, the "Send G-code to
printer host" dialog, Upload. It passes when the upload is refused by agent test mode, the main process made no
outbound connection, no process of the copy tried the printer's address, and every dialog could be answered.
A U1 preset takes another path (the web pre-print page), which no command here can click.

**A hole this test found, and its cut:** the Device tab loads the printer preset's host into a web view. Phase 2
vetoes that navigation, yet a WebView2 helper still opened a connection to the test address. What opens it was not
established (an early connection by the engine, or a page's own script).
In agent test mode `WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS` now ends with `--proxy-server=http://127.0.0.1:9`, a
proxy address where nothing listens. Chromium never sends loopback requests to a proxy, so the bundled pages keep
working. Seen: no connection to the test address in three runs after the cut. Windows only; macOS (WKWebView) and Linux (WebKitGTK) have no
such cut yet and must get one before a test copy there is given a printer preset with a host.
One helper connection to a Microsoft address still shows after the cut (seen once per start, port 443): it does not
go through the proxy setting. It is the connection the owner has not decided on.

### 11.4.5 Phase 4 as built (branch `feat/mcp-screenshot`, stacked on `feat/mcp-input`)

**Command added:** `window_screenshot {target, max_dim}` returns a PNG of what the app shows, as an MCP image
block in the reply. `target`: `main` (default), `canvas`, `dialog` (the innermost open modal dialog) or a window's
ref from `window_list`. It only reads (inspect guard), so it works while a dialog is open.

**Not upstream's capture.** `ScreenCapture.cpp`, `ScreenCapture_win.cpp` and `ScreenCapture_mac.mm` are not ported.
Upstream reads windows through Windows Graphics Capture, ScreenCaptureKit and XGetImage and reads popups from the
screen's DC. Here a picture is made from the app's own windows only:

- **canvas:** `GLCanvas3D::render_and_capture()` draws the frame `render()` draws (scene, bed, gizmos, toolbars,
  ImGui panels, the current camera) into a framebuffer object of the canvas's size and reads it back. Nothing is
  presented. Upstream reads the window's back buffer instead; a framebuffer object does not depend on the window
  being composed on a screen. Left out of the frame: the picking pass, so hover highlights stay as the last frame
  had them. Refused: a canvas that is not shown, one that is mid-frame, and the Showcase view (its own renderer).
- **a window:** `Mcp/WindowCapture.cpp` asks the window to print itself into a memory bitmap (`PrintWindow` with
  `PW_RENDERFULLCONTENT`, then plain `WM_PRINT` if that comes back one colour), on the handle of a wx window of
  this process, checked against the process id. The 3D canvas, which `PrintWindow` leaves blank, is filled in from
  its framebuffer capture at the place it sits. The picture is the window's visible frame, title bar included.
- **Windows Graphics Capture is left out.** It can draw a border and is built to capture what a screen shows;
  `PrintWindow` gave every picture the check asks for.
- **macOS (`Mcp/WindowCapture_mac.mm`, source `cache_display`):** the window's frame view draws itself into a
  bitmap of the process (`-[NSView cacheDisplayInRect:toBitmapImageRep:]`), at the bitmap's own pixel size (twice
  the points on a Retina display), and the 3D canvas is pasted in from its framebuffer capture as on Windows. No
  ScreenCaptureKit, no screen-recording permission, nothing read from the screen; it works with the test copy's
  windows see-through.
- **Linux:** the window targets answer `unsupported`. `canvas` uses no platform code and is expected to work
  there; it is not built or run there.

**Not in a window's picture:** open menus, drop-down lists and tooltips, and other windows of the app lying over
it (a main-window picture taken behind Preferences shows the main window alone). A dialog the system draws
(message, colour, file box) is refused as `native_dialog`.

**The reply and its limits (`Mcp/McpImage.cpp`, in the automation core, no wx):** the capture is scaled down to
`max_dim` on its long edge (default 1280, 256 to 2000, by averaging), encoded as an 8-bit RGB PNG, and halved again
while the PNG is over 6 MiB. A capture over 16384 pixels on an edge is refused. The text block gives `width`,
`height`, `image_width`, `image_height`, `image_bytes`, `source` (framebuffer or print_window) and `approximate`
with a `note` when a part may differ.

**No file is written by the app.** Upstream's `save_path`, `overwrite`, `include_image` and its always-written
file in the session folder are cut; an argument named `save_path` is refused by the schema. The launcher saves the
picture on the caller's side: `edge_mcp.py screenshot --datadir <dd> --file shot.png [--target canvas]`, and
`McpClient.screenshot()`.

**A rule difference to know:** `widget_list` shows no value for a field that holds a secret; a picture shows the
window as it is. With a scratch data folder there is nothing real to show, but the two commands differ.

**Source scan (tests/automation/test_agent_test_mode.cpp):** no source file may use a screen, monitor or
window-system capture API (Windows Graphics Capture, desktop duplication, CGWindowList, CGDisplay, ScreenCaptureKit,
XGetImage, GDK root window reads); a screen DC or the desktop window may appear only in the six files that hold
one today (text measuring, font metrics, DPI, dark mode), none of which may copy pixels from it; `PrintWindow` may
appear only in the AMS preview tool and `WindowCapture.cpp`.

**Tests:** `tests/automation/test_mcp_image.cpp` (the limits, the downscale, base64, the PNG's header and pixels,
the byte cap, the image block in a reply). The capture itself can only be checked live.

**Live check (`edge_mcp.py run --check screenshot`), private desktop, scratch data folder, OrcaCube:**

| What | Seen |
|---|---|
| canvas | 672x725, the canvas's own size (not the 512x512 thumbnail): bed with grid and plate name, the cube and its base selected with their outline, the top toolbar, the plate's side buttons, the view cube, the camera buttons and the ImGui "selected objects" notice. Taken twice: identical. |
| canvas after View > Top (a click inside the app) | The bed seen from above, the view cube showing Top; 38% of sampled pixels differ from the first picture. |
| main | 1188x794: title bar, tab bar, project strip, the Printer, Filaments and Process panels, and the 3D view in its place, aligned with the toolbar around it. |
| dialog (Preferences, opened by `widget_click` on its menu item) | 1214x753: title, search box, the six page buttons, the rows with their combo boxes and checkboxes. The same picture by the dialog's ref from `window_list`. |
| main with the Home tab | The Home page, which is a WebView2 page, shows: side list, "Recent", the project card. |
| limits and refusals | `max_dim` 256 gives 256x171; a stale ref, no dialog, `max_dim` 10 and 100000, and `save_path` are refused; `canvas` on the Home tab is refused as `not_shown`. |
| files and desktop | `<datadir>/mcp` holds `server.json` and `token` only; the visible desktop's foreground window is unchanged and is not the copy's. |

**Not done, not checked:**
- anti-aliasing uses at most 4 samples, which may differ slightly from the window's own frame;
- a picture of the Preview tab after slicing, the Assemble view and the Showcase view (refused) were not taken;
- a maximized window, a second monitor and a scale other than 100% were not tried;
- no reference-image compare is committed: the two same-view pictures were identical in this run, but one run on
  one GPU is not enough to commit a pixel reference;
- nothing was built or run on macOS or Linux.

### 11.4.6 Phase 5 as built (branch `feat/mcp-commands`, stacked on `feat/mcp-screenshot`)

Owner go 2026-12-09, with the lead's frame (reading, writing, settings, dialogs). Thirteen commands and one
extension, all in agent test mode only, on our GUI-thread handlers; of upstream's Operations layer only
`RunStatus` is ported (D11 as recommended).

| Command | Does | Refuses (code) |
| --- | --- | --- |
| `project_new {discard}` | empties the project | `unsaved_changes`, `slicing` |
| `project_open {path, discard}` | copies a local .3mf to `<datadir>/mcp/in/<stamp>/` and opens the copy | `network_path`, `url`, `relative_path`, `unsupported_type`, `no_such_file`, `unsaved_changes` |
| `project_import {path}` | adds a model (.stl .3mf .amf .step .stp), one undo step | same path codes, `import_failed` |
| `project_save {name, overwrite}` | writes `<datadir>/mcp/out/<name>.3mf`, name only | `invalid_name`, `exists`, `empty_project` |
| `object_list`, `object_select {objects}` | objects with plate, size, selected; selects as the object list does | `no_such_object` |
| `plate_list`, `plate_select {plate}` | plates, slice state, time and filament, `gcode_file` | `no_such_plate` |
| `plate_slice {plates, timeout_s}` | slices and waits; `done` or `superseded`, per plate `ok`, `error`, `skipped` | `plate_empty`, `slicing`, `timeout` |
| `view_set {tab}` | Prepare or Preview | `not_sliced` (the Preview tab would slice by itself) |
| `view_set {settings_view, custom_view}` | the settings view (basic, advanced, bambu, custom) and what the Custom view hides: `base`, `reset`, `show` and `hide` with pages, sections and settings | `no_such_page`, `no_such_section`, `no_such_setting`, `last_page` |
| `preset_list {type, query, limit}` | the presets the selectors offer, and the selection | |
| `preset_select {type, name, slot, unsaved}` | selects without asking; `unsaved` is refuse, discard or keep | `unsaved_changes`, `no_such_preset`, `incompatible`, `slicing` |
| `settings_get {scope, keys}` | values of the edited printer, process or filament preset | secrets are not read |
| `settings_set {scope, values}` | edits that preset as its tab does; nothing is saved as a preset | `refused_key`, `unknown_key`, `invalid_value` |

**Reading (frame 1).** `McpFileRules` checks the text of the path before anything is opened: an address, a path on
another machine (UNC with either slash, device paths), a relative path, and any type but the listed ones are
refused. On Windows a mapped network drive is refused too (`GetDriveTypeW`), and the path is checked again after
links are resolved. `.obj` is not accepted (its `mtllib` line names a second file, which is opened unchecked),
nor `.gcode`, `.gcode.3mf`, `.zip`. A project is opened from a copy, so nothing the app does later (its own
File > Save, auto-save, backup) can write the caller's file.

What a project file itself asks for: the loader's own guard (`UntrustedInput`) drops print hosts, scripts,
plugins and a bed model or texture on a share. Its share test missed the mixed-slash form Windows also takes
(`\/host/share`); fixed here in `is_remote_file_reference`, with a test in `libslic3r_tests`. Still open: on
Mac and Linux the Project tab may fetch a picture a project's description names (Windows has the dead proxy);
not checked on those systems.

**Writing (frame 2).** `project_save` takes a name, never a path: letters, digits, space, `-`, `_`, `.`; no
device names; the file lands in `<datadir>/mcp/out/`. No command exports G-code, sends, prints or uploads.
`plate_list` names the app's own working G-code file in its temporary folder (`gcode_file`), to read.

**Settings (frame 3).** `settings_set` reaches only the edited copy of the selected preset (`Tab::load_config`),
never the app's configuration: a Preferences key is `unknown_key`. Refused key classes (`McpSettingRules`):
*connection* (`host_type`, `print_host`, `print_host_webui`, `bbl_use_printhost`, `flashforge_serial_number`,
`hub_token`, every `printhost_*`), *program* (every `post_process*` key, every key with `plugin` in its name),
*file* (`bed_custom_model`, `bed_custom_texture`). `settings_get` does not read `printhost_apikey`,
`printhost_user`, `printhost_password`, `hub_token`. A test in `slic3rutils_tests` walks the real settings table
and fails when a key that looks like a connection, a secret or a script is not on the list. Agent test mode,
the data folder and the endpoint come from the command line and have no command.

**Dialogs (frame 4).** `project_new`, `project_open` and `preset_select` take the answer as an argument and never
ask. Where the app asks by itself (a setting that conflicts with another, a pre-slice question), the reply is
`blocked_by_dialog` with the dialog's title and buttons; `dialog_answer` ends it and `app_wait {job}` gives the
result. Found and fixed here: the refusal and the held reply listed no dialogs, because the runtime did not hand
the list to the guards.

**Slice bookkeeping.** `Plater` got upstream's counters (request, run, cancel, project revision) and
`request_slice`; `plate_slice` classifies with `Ops::slice_status` / `classify_plates`. Known gap: Edge's own
early returns before a slice (filament grouping, the dual-nozzle question, the pre-slice guards) record no run,
so such a plate reports `skipped` without a reason.

**Tests.** Ported: upstream's `RunStatus` cases (16). Not ported: its `test_mcp_tools` cases for these commands,
which drive the Operations layer through fakes we do not have; ours are the path rules, the name rules, the
setting rules, the served and absent command names, and the live loop.

**Checks (build 0967f8a445, job 3056).** automation_tests 218 cases, slic3rutils_tests 1905, libslic3r_tests 3923
(4 expected failures, as on main), fff_print_tests 1616: all pass. Gate: 10 of 10 identical to main's baseline (on this build the first run had two cases fail to slice and a rerun right after was 10 of 10; cause not found).
`edge_mcp.py run --check commands --seed-send-preset` on a fresh scratch data folder, private desktop: 38
asserts and 28 refusals hold, outbound check clean (main process 0 connections), 6 refusals logged.

- Loop: select a system printer, import the Benchy from `resources/handy_models`, select it (outline and
  bracket in the canvas picture), `settings_set layer_height` and read it back, slice (`done`, `ok`), Preview
  (picture: plate thumbnail, layer slider, G-code window and the line-type legend, which covers most of the
  sliced model at this window size), save, new, open the saved file: the setting is still there.
- Outside file: a project outside the data folder is opened, edited and saved with the app's own File > Save:
  the source's hash and time are unchanged, its folder holds nothing new, the copy was written.
- Fake printer: the seeded printer preset whose host is a reserved test address is selected and a plate sliced:
  no outbound connection from the main process; two "HTTP request to another host" refusals are logged at that
  moment. In every run that shows the Home tab, one helper process (the system web view) makes a connection of
  its own at start, as in earlier phases; the main process makes none.
- GUI against CLI: the saved project sliced by the same build's CLI. 89250 `G1` lines on both sides and no
  differing G-code line; the files differ in the time stamp, the thumbnail block (the CLI ran without
  thumbnails) and five comment lines the CLI adds (`filament cost`, `filament_cost`, `inherits_group`,
  `time_cost`, `total filament cost`). Why the CLI writes those five and the app does not was not looked into.

**Not kept, or open.**

- One PR, not two: 2.8k lines, under the 3k mark.
- `.obj` import (see above). No `job_cancel`: a running slice is waited for.
- Selecting a printer carries the process settings over to the new printer's process (the app's own behaviour),
  so the process shows as modified afterwards even with `unsaved: discard`; `discard` drops the edits of presets
  that get replaced, not of a filament that still fits.
- The dialog-list fix is in `AutomationRuntime.cpp`, a file of the phase 2 PR.
- After a slice the app may show the Preview by itself; `view_set` is still the way to be sure.
- Every `project_open` leaves a copy under `<datadir>/mcp/in/`; nothing removes them (a scratch folder).
- Not driven live: a path on a mapped network drive, the pre-slice dialogs, `unsaved: keep`, filament slots
  above 0, several plates (`plates: "all"`), `superseded`.
- Seen in the code and left alone, not reachable by these commands: the web view's navigation veto lets
  `file://host/share` through; "Reload from disk" reads `source.input_file`.
- Not ported: upstream's Operations layer but `RunStatus`, preset save / rename / delete, filament slot
  commands, Preferences commands, object and plate settings, export, send.
- Mac and Linux: not built here (the Mac session builds the stack).

### 11.4.7 The Mac launcher (branch `feat/mcp-mac-launcher`)

macOS has no private desktop, so a test copy there shares the owner's desktop and keeps out of it by itself. All of
it is behind `--mcp` (agent test mode); a normal start runs only the `if` that tests for it.

- **Never the active app, no Dock tile:** the activation policy "prohibited", set at
  NSApplicationWillFinishLaunching (`Mcp/MacAgentApp.mm`, called from `GUI_Run`). The copy no longer brings itself
  forward at start (`GUI_App.cpp`). For about 0.1 s before it finishes launching it is still a regular app with no
  window, as every app is before it reaches that point.
- **No window to see:** every window is fully transparent, click-through and without shadow: a wx window as it is
  shown (a wxEVT_SHOW filter, installed before the splash), any window, a system message box included, as it is
  ordered on screen (`orderWindow:relativeTo:`), with its appearance animation off (an NSAlert's fade-in sets its
  alpha back otherwise). Alpha, not ordering out: a modal session orders its windows back on screen.
- **Pictures:** `window_screenshot` draws the window in-process (11.4.5); no Screen Recording.
- **Menus:** the application menu (About, Preferences, Themes) is listed and clickable; its system items (Services,
  Hide, Hide Others, Show All) and Quit are not.
- **System message boxes:** an open NSAlert runs none of wx's events, so while one is open the UI dispatcher also
  runs wx's queued events from the main queue, which the alert's modal loop serves (the counterpart of the message
  hook on Windows), and `dialog_answer` clicks the alert's own button in-process (`performClick:`). No event is sent.
- **Launcher (`tools/mcp/edge_mcp.py`, `MacCopy` behind `make_copy`):** the app's executable started directly as
  the leader of a process group of its own; ended by `app_quit`, then SIGTERM, then SIGKILL to that group only
  (also on SIGTERM/SIGHUP to the holder and at exit); read-only checks with `lsappinfo` and the window server's
  window list that the copy was never in front, showed no window and had no Dock tile (`check hidden`).
  `--seed-printer` selects the Snapmaker J1 system printer with no host; `--seed-send-preset` is refused on macOS
  (no proxy cut for WKWebView, see the send-path test above), so `--check sendpath` is Windows only.

### 11.4.8 Web pages (branch `mcp/gaps-09-web-pages`)

Upstream's web page commands are not ported (D7 leaves out `webview_run_javascript`). This is a smaller set of our own,
Windows only so far: elsewhere the commands answer `unsupported`.

| Command | What it does |
|---|---|
| `web_list` | the open web views: `view` (p3), window, shown, readable, page; for one that is not readable a code and a reason, never its address |
| `web_read {view?, under?, query?, max_nodes?}` | what the page shows as text, one element per line with a ref (p3.7.12: view, document, element), role, name, id, value, tooltip and states |
| `web_click {ref}` | scrolls the element into view and runs the page's click handlers; queued, as `widget_click` |
| `web_set {ref, value, enter?}` | a text field, a select's row, a checkbox, switch or radio button |
| `web_scroll {ref}` | brings an element into view, so a list that fills as it is scrolled goes on |
| `web_wait {view?, for?, text?, since?, timeout_s?}` | waits for a change since a `revision`, for a text, or for the page to be loaded |

**Limits, each asked again on every call:**

- Agent test mode only: outside it each command refuses first (`not_test_mode`), and `WebView::RunScriptForResult` too.
- The app's own pages only (`page_verdict`): the page server's `/web/...` and files of `resources/web`. The address is
  checked as the script is sent, and the script compares it with the page it finds itself in. Refused: any other site,
  a printer's own page and the hub's (`foreign_page`), sign-in pages (`login_page`), the Flutter pages, which are drawn
  on a canvas (`canvas_page`), and `about:blank`, which is what a plug-in's own page has (`empty_page`). Frames are named,
  never entered.
- One fixed script (`WebPageScript.cpp`); a caller's words reach it as an ASCII JSON literal.
- Secrets: the value of a password, access code, token or key field is not read and nothing is typed there
  (`secret_field`); every string that comes back is masked in the app (`mask_page_text`) before `query` or `web_wait`
  look at it, so neither can be used to guess at one.
- A page's confirm(), alert() and prompt() are answered at once as cancelled, and reported as `script_boxes`. A path
  behind a confirm() therefore cannot be followed to its end.
- While a modal dialog is open, only the page inside it (the setup wizard) takes input.

**What a page can start** ends in these refusals. Tests: W = mcp_web_tools_tests.cpp runs it, S = test_agent_test_mode.cpp
only checks in the source that the refusal comes before the act.

| From a page | Refused at | Test |
|---|---|---|
| Printers: pause, resume, stop, skip objects | `RemoteAccess::api_printer_control` | W |
| Vendors, vaults, FlashForge details, downloads | `Http` | W, agent_test_mode_http_tests.cpp |
| Stream: camera tiles | `BambuCamRelay`, `ElegooCamRelay` (new) | W |
| Stream: starting the hub and its helpers | `spawn_process` in RemoteHub.cpp | S |
| the hub's stream relay, a printer's timelapse video | `relay_h264`, `moon_video` (new) | S |
| links, "Show in folder" | `launch_default_browser`, `desktop_open_*` | W |
| the setup wizard's network plug-in | `GUI_App::download_plugin` | S |
| file and folder pickers | cancelled as they open (ModalTracker) | mcp_ui_refs_tests.cpp (what counts as a picker); tried live |
| the network test window | the TCP step (new); ping | S for the TCP step; none for ping |
| a page's own fetch, image or socket | the web views' dead proxy (WebView2Args.hpp) | webview2_args_tests.cpp |

A second scan in test_agent_test_mode.cpp fails when a connect call is added with no refusal in the 75 lines above it.

### 11.5 Decisions added by phase 0

| # | Decision | Recommended answer |
|---|---|---|
| D15 | In agent test mode, what happens to the about 100 places that open the default browser or another program (`wxLaunchDefaultBrowser`, `ShellExecute`, `bambu-connect://`)? They act on the owner's real desktop. | Add one wrapper that refuses in agent test mode and move the call sites to it in phase 2 (mechanical, but it touches many files); until then exclude the tools that reach them and accept the gap for clicked links. |
| D16 | Agent test mode at the HTTP chokepoint: loopback only, or also the public internet (for example profile downloads) with only private LAN addresses refused? | Loopback only. A test copy needs nothing from the network. |
| D17 | Should the phase 2 launcher end a copy that does not close within a time limit by ending its job object? | Yes; the data folder is scratch. |

**Decided by the owner on 2026-12-08 ("go with the recommendations, start phase 2"):**

- **D15:** one wrapper refuses browser and program launches in agent test mode.
- **D16:** loopback only at the HTTP chokepoint.
- **D17:** the launcher may end a test copy that does not close in time by ending its job object. This holds for a
  scratch data folder only, and only for the process tree the launcher started.
- **D3 to D14** stay at the plan's recommendations.
