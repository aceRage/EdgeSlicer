# Work List tab (a Bambuddy-style print queue): design (2026-12-16)

Status: **design only**. Nothing is built, no printer was contacted, no PR exists. Owner request
2026-12-16: "a bambuddy style queue 'Work List' tab". Items marked **VERIFY** were not read in the
code and must be checked by the PR that depends on them.

## 0. Summary

- The Work List is a new main tab: a list of print jobs (frozen sliced files) with a target printer
  (one printer, or "any <model>"), an order, a state and a start rule.
- **The hub owns the queue** (store + API under `<datadir>/hub/worklist/`), so the list survives
  closing the slicer and the companion app can read and edit it. **A slicer instance executes each
  send**, because every sender (UltraNet plug-in, print hosts, U1 LAN, Elegoo, presets) lives in the
  slicer process today and the hub has none of them.
- Nothing starts unattended by default. A job starts by itself only when (a) the owner switched
  auto-start on for that printer at the PC, (b) a person confirmed "plate is clear" for that printer
  since its last print, (c) the printer's idle state is a fresh, watched fact, and (d) the
  filament/nozzle check passed.
- Bambu Connect hand-off and cloud-bound Bambu printers without a LAN route can never be automated;
  they stay a manual row action.
- History is not a new store: finished jobs point at the existing G-code archive (Home > Print
  History) and plate print history.

## 1. Bambuddy (features only)

Source: the public repo `maziggy/bambuddy` README, read 2026-12-16. **License: AGPL-3.0.** No code
or text is copied here; the list below is facts in our own words. Its wiki site did not resolve, so
only README-level facts are used.

What its queue does:

| Feature | Bambuddy | Take? |
|---|---|---|
| One queue page with Queue / History / Timeline (Gantt) tabs | yes | Queue + History in v1; timeline later |
| Drag-and-drop reorder, multi-select, grouping into batches | yes | reorder in v1; batches later |
| Target one printer, or a printer model ("any X1C"), first free one takes it | yes | yes ("Any <model>") |
| Queue-only mode (stage jobs, nothing starts) | yes | yes, and it is our default |
| Clear-plate confirmation between queued prints (can be disabled for farms) | yes | yes, never disabled in v1 |
| Filament validation: only assign to a printer with the needed filaments; AMS mapping auto or fixed | yes | yes |
| Scheduled start (date/time) | yes | "not before" time, with the auto PR |
| Copies (first now, rest queued), batch orders | yes | copies later |
| Staggered start, Shortest Job First | yes | later |
| Archive of every print, reprint with AMS mapping | yes | we already have it (G-code archive + reprint) |
| Notifications for queue waiting / skipped / failed | yes | yes, through the existing hub push |
| Needs LAN Only + Developer Mode for control | yes | same limit applies to our LAN route on H2 |
| Smart plugs, user permissions, maintenance mode | yes | no (smart plugs belong to the smart-home bridge plan) |
| Virtual printer (appears as a Bambu printer, proxy mode) | yes | **no**: we never pretend to be a Bambu device |
| G-code injection for automatic plate ejection kits | yes | no in v1 |

Architecture difference: Bambuddy is a server that speaks MQTT/FTPS to the printers itself. We
reuse EdgeSlicer's own send paths, so every printer type the slicer can send to can be a target.

## 2. What exists today (read in the main tree)

| Piece | Where | Relevance |
|---|---|---|
| Headless send | `src/slic3r/GUI/RemoteSend.{hpp,cpp}`: `Request`, `prepare()`, `prepare_from_record()`, `preview_record()`, `preview_plate()`, `run()` | The dispatch primitive. `prepare_from_record` sends an archived file with **no project open** (Bambu, U1 LAN, print hosts), with AMS / toolhead / CANVAS / QIDI Box mapping and guards. |
| G-code archive | `GUI/GcodeArchive.{hpp,cpp}`; `<datadir>/gcode_archive` (preference `ultra_gcode_archive`, trimmed to `ultra_gcode_archive_max`) | File + JSON sidecar + thumbnail per send. Home "Print History" and the app's Reprints use it. Written only **after** a send, and trimmed, so it cannot hold queued files. |
| Per-plate history | `libslic3r/PlatePrintHistory.hpp`, `GUI/PlatePrintHistoryRecorder.hpp` | Every send path reports here; `input_hash` = plate fingerprint ("modified since last send"). |
| Hub | `GUI/RemoteHub.{hpp,cpp}`: one process per PC, tray icon, loopback control plane `/hub/*` (X-Hub-Secret), token routes `/r/<token>/...`, state in `<datadir>/hub/` | Lives while the slicer is closed. **It has no printer clients**: `poll_printers()` asks live slicer instances (`/api/printers`); sends and deletes "still go through a slicer window" (`needs_slicer`). It can spawn a hidden instance (`/api/instances/open`). |
| Printer rows | `RemoteAccess::api_printers` -> hub `printers.json` -> `/summary` | One row per printer (id, kind, model, status, printing, `report_age_s`, `can_print`, ...). Ids: Bambu `dev_id`, `sm:<id>`, `ph:<id>`, `host`, `connect`. |
| Printer events | `GUI/RemoteEvents.hpp`: `PrinterState{watched, online, state idle/preparing/printing/paused/finished/failed/cancelled}` | Edge-triggered events to the hub. **`watched` is false when "idle" is only an absence of information** (in LAN mode only the connected Bambu printer reports). |
| Printers tab | `GUI/PrintersPanel`, `Utils/PrintersMonitor.hpp`, `resources/web/orca/monitor.html`, `printer_cards.js` | The pattern to copy: a web page fed over the `wx` script channel, shared card renderer, in-place theme switch. |
| Send dialogs | `GUI/SelectMachine.cpp` (Bambu print), `SendToPrinter.cpp` (Bambu upload), `PrintHostDialogs.cpp` (`PrintHostSendDialog` and its FlashForge / Elegoo / Creality variants), the U1 pre-print web page (`SSWCP.cpp`) | Where "Add to Work List" goes. |
| Senders | `Utils/MoonRaker`, `OctoPrint` (+PrusaLink), `ElegooLink`, `ElegooCc2`, `Flashforge`, `CrealityPrint`, `Duet`, `Repetier`, `ESP3D`, `MKS`, `SimplyPrint`, `Obico`; `GUI/SnapmakerLan`; UltraNet via `NetworkAgent` | `get_post_upload_actions()` says which can start a print. |
| Status probes | `Utils/PrintHostDeviceStatus.hpp` | Moonraker (incl. Snapmaker, QIDI Box, Happy Hare, AFC), Elegoo SDCP, PrusaLink, Creality (`/info` + `boxsInfo`) are probed. Duet, Repetier, OctoPrint and the rest are **not**. |
| Bambu Connect hand-off | `Utils/BambuConnect.{hpp,cpp}` | Opens the person's Bambu Connect by URL scheme. We get no result back. |
| Bambu send limits | `GUI/BambuSendDiagnosis.hpp` | UltraNet prints over the LAN only; the cloud start always fails. LAN route needs IP + access code, storage on P1/A1; H2 needs LAN-only + Developer Mode. |
| Existing "queues" | `PrintHostJobQueue` + "Print host upload queue" dialog (a transfer queue), `TaskManager` (old cloud multi-device, empty with UltraNet), `tests/design_simplyprint_api_queue.md` (SimplyPrint's own cloud queue) | None is a print queue. The Work List replaces none of them. |
| Hidden instances | `docs/superpowers/specs/2026-09-02-hidden-service-mode.md` | A hidden slicer auto-answers dialogs: **Yes in Request mode**, Cancel + attention in Background mode. |
| Test copies | `edgeslicer_no_hub` marker (`RemoteHub::no_hub()`) | Client only; must never own the queue or dispatch. |

## 3. The tab (item 1)

### 3.1 Job

A job is a **frozen file** plus what is needed to send it later with no project open:

```
id, created, title, plate_number, plate_name, project_title
payload: files/<id>/<name>.gcode | .gcode.3mf, size, sha256, thumbnail
sliced_for: printer_model key, nozzle diameter(s) per extruder, bed type
filaments: [{index, type, colour, grams}], estimated_time_s
target: {printer: <id>} | {model: <model key>}        (never "host" / "connect": see 4.3)
options: Bambu bed levelling / flow cali / timelapse / use_ams; U1 unload_at_end; file name
mapping: "auto" | fixed (AMS slots / toolheads / CANVAS trays, captured in the send dialog)
start: "manual" (default) | "auto";  not_before (optional time);  hold (bool)
state, block_reason, attempt {id, printer, started_at, archive_id, history_uid}
source: desktop | phone;  input_hash (plate fingerprint at add time);  note
```

The file is exported at add time by the same code a send uses, so the queued bytes are exactly
what a send would have uploaded. A later edit of the project does not change the job; when the
project is open and the plate's fingerprint differs from `input_hash`, the row says "Plate changed
since queued" and offers "Replace with current slice".

Only sliced plates and already-sliced files can be queued (D18).

### 3.2 States

| State | Meaning |
|---|---|
| Queued | Waiting its turn. `hold` shows it as "On hold". |
| Blocked (reason) | Its turn, but it cannot start: `printer_busy`, `printer_offline`, `status_unknown`, `plate_not_cleared`, `filament_mismatch`, `nozzle_mismatch`, `not_before`, `no_printer_of_model`, `needs_slicer`, `manual_only`, `lane_paused`, `needs_attention`. |
| Ready | Everything checks out; a manual job waits for the person's Start. An auto job passes through this state straight to Sending. |
| Sending | Upload / start command in flight. Written to disk **before** anything is sent. |
| Printing | The printer reported the job. Progress comes from the printer row. |
| Done / Failed / Cancelled | Terminal; moves to History. |
| Handed off | Given to Bambu Connect or exported; we cannot follow it. Terminal. |
| Unknown | A send was interrupted (crash, power, lost answer) and we cannot tell whether the printer started. Never re-sent automatically; the person resolves it ("It printed" / "Queue again"). |

### 3.3 Order, lanes, start rules

- One ordered list per hub. Each job belongs to a **lane**: a printer's lane, or the pool lane of
  its model ("Any Bambu Lab H2D 0.4"). The page shows the same data either as lanes (one column per
  printer plus pool columns) or as one table (D4).
- A pool job is taken by the first printer of that model that becomes eligible, after that
  printer's own lane jobs that are ahead of it in the global order.
- Within a printer, the first job in order is the candidate. A job blocked by `filament_mismatch`,
  `nozzle_mismatch` or `not_before` may be passed by the next one (D10); `plate_not_cleared`,
  `printer_busy`, `lane_paused` block the whole lane.
- Start rules: **manual** (default) = the person presses Start, which asks the plate-clear question
  and shows the mapping sheet. **auto** = the scheduler starts it when section 4.2's conditions all
  hold. A global "Work List paused / running" switch stops all automatic starts at once.

## 4. Dispatch (item 2)

### 4.1 Who can do what

"Auto" = may be started by the scheduler under an owner-enabled rule. "Send" = started only by a
person's click on the row.

| Printer type | Path | Start a print | "Free" detection | Auto |
|---|---|---|---|---|
| Bambu, LAN route available (LAN mode, or cloud-bound with IP + access code + storage; H2: LAN-only + Developer Mode) | UltraNet FTP + MQTT via `RemoteSend` | yes | `MachineObject` status with a fresh push (`report_age_s`), only while connected (`watched`) | **yes, last in the rollout** (4.4) |
| Bambu, no LAN route (cloud-only firmware, no storage, no access code) | none: UltraNet has no cloud start | no | n/a | **never**; row offers Export / Hand off |
| Bambu Connect hand-off | `bambu-connect://` URL, human click | the person starts it in Bambu Connect | none: no result comes back | **never; cannot be automated**. State "Handed off". |
| Snapmaker U1 on the LAN (`sm:`) | Moonraker HTTP upload + start (`SnapmakerLan`) | yes | `print_stats.state` | **yes, first** |
| Moonraker / Klipper print-host device (`ph:`), incl. QIDI | upload + start | yes | `print_stats.state`; QIDI Box guard must have a complete mapping | **yes, first** |
| Elegoo Centauri Carbon 1 (Elegoo Link / SDCP) | upload + Cmd start, `canvas_guard` refuses a busy printer | yes | SDCP status over the hub-requested connection | yes, second |
| PrusaLink | upload + start | yes | `/api/v1/status` | after **VERIFY** |
| Creality K-series (CrealityPrint host) | upload (+ start **VERIFY**) | VERIFY | `/info` + ws 9999 | after **VERIFY**; Send until then |
| FlashForge (legacy TCP / Creator 5 HTTP) | upload + start | yes | **VERIFY** which status call is reliable | after **VERIFY**; Send until then |
| Elegoo Centauri Carbon 2 (`ElegooCc2*`) | **VERIFY** | VERIFY | `ElegooCc2Monitor` **VERIFY** | after **VERIFY**; Send until then |
| OctoPrint, Duet, Repetier, ESP3D, MKS, AstroBox | upload + start | yes | **not probed in this fork** | **no**: Send only (idle is unknown) |
| Snapmaker "connect" (the Device tab's cloud/MQTT session), the preset's own "host" | depends on a visible window's current selection | yes | window-bound | no: not a Work List target (4.3) |
| SimplyPrint, Obico, FlashAir, multi-ACE upload-only | cloud panels / upload only | no | n/a | not a target |

### 4.2 The start decision

One pure function (unit tested, no wx): `decide(job, printer_row, rule, plate_token, now)` ->
`Start` or `Block(reason)`. It returns Start for an automatic start only when **all** hold:

1. The Work List is not paused (the pause stops automatic starts only; a manual Start still
   works), the job is not on hold, `not_before` has passed, quiet hours (if set) are not in force.
2. The printer has `auto_start = on` (per printer, set at the PC, default off) and its type is in
   the Auto column.
3. The printer row is **watched and fresh**: `watched == true`, online, and the status is at most
   30 s old (Bambu `report_age_s`; probe time for hosts). A row with hard-coded `online: true` and
   no probe is `status_unknown`. Today `watched` exists only in the `RemoteEvents` event JSON and
   only Bambu rows carry `report_age_s`; PR 2 adds `watched` and a probe time to every
   `api_printers` row. The hub's background poll asks with `watching=0`, which opens no
   connection (Elegoo) and reads only what is known, so a printer with an armed auto job counts as
   a watcher for the poll; otherwise its status would never be fresh.
4. The state is idle or finished (not preparing, printing, paused, failed with an open error).
5. A valid **plate-clear token** exists for that printer (4.5).
6. The compatibility check passed (section 5).
7. No other dispatch is running on this hub, the stagger gap since the last start has passed, and
   the lane is not paused by an earlier failure.

A manual Start uses the same function with rule and token supplied by the click (the confirm dialog
has the "The plate is clear" tick), so a person cannot start onto a busy or mismatched printer
either, except through the existing send dialogs.

### 4.3 Who executes

- The **hub runs the scheduler** (it owns the store and outlives windows) and picks an executor: a
  live slicer instance. It calls a new instance route with a one-time dispatch ticket (job id +
  attempt id, loopback + hub secret). The instance re-checks 4.2 itself against the printer's live
  state immediately before the start command, then runs `RemoteSend` with a payload-based
  `prepare` (the generalised `prepare_from_record`).
- A **warning a person may overrule** (today: another nozzle size than the file was sliced for, found
  by the live check on a Bambu printer) is not `force`. The confirm sheet lists it in
  `confirm_warnings` [{id, text}] with its own "Start anyway" tick, and the Start carries the ids
  ticked there (`accept_warnings`). The id is made of the facts (extruder, sliced and reported
  size). The send's own check passes a warning only if its id is among them; another or a new one
  sends the job back to Waiting with the reason, and the next Start's sheet shows it. Automatic
  starts and phone Starts never carry ids. Refusals (model, rack, hardness, storage, an empty
  toolhead, section 5's `nozzle_mismatch`) cannot be accepted.
- `force` is always false. The dispatch runs **outside** the Request-mode auto-confirm scope: any
  dialog that would open is cancelled and turns the job into `needs_attention`, never an
  auto-Yes. The stored per-printer rule plus the plate token are what stand in for the phone
  route's `confirm=1`; the ticket carries which rule and which token authorised it, and both are
  logged with the attempt.
- Bambu: `preselect()` selects and connects the target machine, which changes what the visible
  window's Device tab shows. So a Bambu dispatch prefers a **hidden** instance; a visible window is
  used only when the target is already its selected machine (D2).
- With no instance alive the job is `needs_slicer`. Whether the hub may spawn a hidden instance
  for a due auto job is D2.
- Targets must have a stable id: a Bambu `dev_id`, `sm:<id>` or `ph:<id>`. A job added from the
  preset's own "host" is offered "save this printer as a device" first (`print_host_devices.json`;
  **VERIFY** every host type can be saved as a device). "connect" is not a target.
- A copy with the `edgeslicer_no_hub` marker never dispatches and never writes the store; its tab
  shows the running hub's list read-only (or "Work List belongs to the main install").

### 4.4 Rollout order for auto-start

Moonraker / U1 LAN first (the loopback fakes are closest; they still need a settable print state), then Elegoo CC1, then Bambu LAN. Each
step ships behind the per-printer switch and needs the owner's hardware hand test before the next.
For Bambu, **VERIFY** whether UltraNet can keep a second LAN session open without disturbing the
selected one; if not, only a hidden instance may dispatch Bambu jobs.

### 4.5 Plate clear

Nothing in the product senses an empty plate, so it is a human statement, per printer:

- "Plate is clear" (tab lane header, app, the "waiting for plate clear" notification's action)
  writes a token: time, who (desktop / phone), and a snapshot of the printer's last job identity
  and state.
- A token authorises **one** start. It is voided when any print is observed on that printer
  (started here or anywhere), when the printer's last-job identity or state no longer matches the
  snapshot at dispatch time, when the printer was unwatched for more than 10 minutes and the
  snapshot cannot be re-confirmed, or after 24 h (D7).
- The button is offered only while the printer is idle / finished, never while it prints.
- After a failed or cancelled print the lane is paused: the person must acknowledge the failure
  and confirm the plate again (D14).

## 5. Filament / nozzle compatibility (item 3)

Checked when a job becomes the candidate, and again by the executor right before the start.

| Check | Source | On mismatch |
|---|---|---|
| Printer model | job `sliced_for.printer_model` vs the row's model (the archive's `model_key` logic; sub-series such as O1C2-V2 resolve to the parent) | never sent: `force` is not available to the Work List. A printer-targeted job of another model is refused at add time. |
| Nozzle diameter (and Bambu nozzle type / H2D left-right / H2C rack) | Bambu: `preview_record` already refuses another nozzle. Others: needs `nozzle_diameter` in the job sidecar (new field; `GcodeArchive::Meta` has none) vs what the printer reports (`PrintHostDevices::Slot::nozzle`, U1 toolheads **VERIFY**) | `nozzle_mismatch` block. Where the printer cannot report its nozzle the row says "Nozzle not checked" and the start is allowed (D9). |
| Filament type per used filament | Bambu AMS / external spool (the reprint sheet's automatic mapping), U1 toolheads, Elegoo CANVAS (`plan_unattended_send`), QIDI Box policy, Creality CFS (`boxsInfo`, read-only **VERIFY**) | `filament_mismatch`: the row lists needed vs loaded. Auto never starts. |
| Filament colour | same sources | per job: exact / closest / ignore. Auto default: exact (D9). Manual Start always shows the mapping sheet for the person to edit. |
| Fixed mapping still valid | the stored mapping vs the slots now | `filament_mismatch` ("slot 3 now holds PETG"). |
| Enough filament left | Bambu AMS remain %, Spoolman when configured (**VERIFY** what is trustworthy) | warning only in v1, never a block. |
| Printers with no slot information (plain Moonraker single extruder, PrusaLink) | none | "Filament not checked" badge; manual allowed; auto allowed only for single-filament jobs when the owner ticked "this printer has no filament sensor data, start anyway" on its rule. |

A blocked job stays in place, raises one notification ("Blocked: needs PETG Black in H2D"), and is
re-checked whenever the printer row changes. For a pool job a mismatch on one printer just means
that printer is not a candidate; the job blocks only when no printer of the model qualifies.

## 6. Where the queue lives (item 4)

### 6.1 Options

| | A: slicer process only | **B: hub store + slicer executes (recommended)** | C: hub does everything |
|---|---|---|---|
| Survives closing the slicer | no | list, edits, plate-clear, app access: yes. Starts: need an instance (open, hidden, or hub-spawned: D2) | yes |
| App can read/edit | only through an open window | yes | yes |
| Several windows / projects | one queue per window, conflicts | one queue, single writer | one queue |
| Work | small | medium | very large: every sender and status client moved into the hub, incl. the plug-in |
| Risk | two windows double-starting | executor hand-off, ticket protocol | a second copy of every send path |

B matches how the archive, printers.json, aliases and cameras already work.

### 6.2 Store

```
<datadir>/hub/worklist/
  worklist.json        {version, rev, paused, jobs[], rules{printer_id: {auto_start, ...}},
                        plate_tokens{printer_id: {...}}, settings{stagger_s, quiet_hours, ...}}
  files/<job id>/      payload + thumbnail.png
  history.json         finished rows (pointers, 6.3)
```

- Single writer: the hub process. Windows and the app go through its API. Atomic writes (temp file
  + rename), tolerant reads (garbage never throws; a broken file is renamed aside and the list
  starts empty with a notice).
- Every change bumps `rev`. Edits carry the `rev` they were made against; a stale one gets 409
  `stale` with the current list (the same rule `post_state` uses), so two editors (tab + phone)
  never silently overwrite each other. Reorder is "move job X before job Y", not "replace the
  whole order".
- `Sending` and the attempt id are persisted before the executor is called. On hub start any job
  found in Sending becomes Unknown.
- Caps (D16): 200 open jobs, 10 GB of payloads; an add beyond that is refused with the reason.
  The payload is deleted when the job is Done, Handed off or removed; Failed, Cancelled and
  Unknown jobs keep it (the archive is written only after a successful send) until re-queued or
  removed.
- Never in a project 3MF, never in AppConfig, never synced to any cloud.

### 6.3 History / archive

No third history. When a job is sent, the existing hooks run: `GcodeArchive::archive()` stores the
file and sidecar (source `worklist`), and `PlateHistoryRecorder` adds the plate entry only when the
executing window has that project open and the plate's fingerprint equals the job's `input_hash`
(the recorder writes by plate index, so anything else would stamp the wrong plate). The Work List's History view lists finished rows from `history.json` (title, printer,
result, times, `archive_id`), kept 30 days / 500 rows; "Queue again" re-creates a job from the
archive record, "Show in Print History" opens Home. If the archive preference is off, History
still lists the rows but cannot re-queue; the tab says so once.

### 6.4 Several PCs (multi-hub)

The owner's printers may be set up on several PCs, and hubs stay separate by decision
(`design_app_multi_hub.md`). So: **one independent queue per hub, no sync** (D17).

- Two hubs must not both auto-start the same printer. This cannot be enforced without a shared
  lock; the enable dialog says so, and the plate-token snapshot rule (4.5) makes the second hub's
  token void as soon as it sees a print it did not start.
- Residual race: both hubs see "idle + valid token" within the same few seconds. The executor's
  last re-check and the printers' own refusal of a start while busy (Elegoo guard, Moonraker
  error; Bambu **VERIFY**) shrink it but do not remove it.
- The app shows each hub's Work List under that hub, as it does for everything else.

## 7. UI (item 5)

### 7.1 Tab

- A new main tab **"Work List"** right after Printers (D3), built like the Printers tab:
  `WorkListPanel` (wx) hosting `resources/web/orca/worklist.html`, fed over the `wx` script
  channel, message rules in a wx-free `Utils/WorkList*.hpp` (parse + validate, unit tested). It
  reuses `printer_cards.js` for the lane headers. `MainTabs::Position` gets a new value; every
  position-keyed map in `MainTabs.hpp` needs the same care the Showcase insert took. The tab can be
  hidden with the tab-hide gear.
- Top bar: "Add files...", the Paused / Running switch (large, coloured, always visible), view
  toggle Lanes | List, filter (printer, state), "History".
- **Lanes view** (default on wide windows): one column per printer with at least one job or with
  auto-start on, plus one column per model pool. Header = the shared printer card (state, progress,
  current job), "Plate is clear" button with the token's age, the auto-start switch (greyed with
  the reason when the type cannot auto-start), and the lane's pause notice after a failure.
- **List view** (default under about 900 DIP wide, and the only view in the app): one table: order
  handle, thumbnail, title / plate, target chip, filament chips, time, state chip with the block
  reason in words, ETA.
- Row actions: Start (manual; opens the confirm sheet), Hold / Release, Edit (target, start rule,
  not-before, mapping policy, options, note), Replace with current slice, Hand off / Export (Bambu
  rows without a LAN route), Remove. Printing rows show progress and link to the Printers tab card;
  pause / stop stay on the printer card, not duplicated here.
- Reorder: drag within and between lanes (dropping on another printer's lane changes the target
  and re-runs the model check; an incompatible drop is refused with the reason). Keyboard:
  Alt+Up / Alt+Down, and "Move to top".
- Every block reason is a sentence the owner can act on ("Waiting: confirm the plate is clear on
  U1 #2", "H2D left nozzle is 0.8, the file needs 0.4").

### 7.2 Adding jobs

1. **Send dialogs**: a secondary "Add to Work List" button next to Send / Print in
   `SelectMachineDialog`, `SendToPrinterDialog`, `PrintHostSendDialog` (and its variants), later
   the U1 pre-print page. It captures the chosen printer, options and mapping exactly as set in the
   dialog, exports the file, posts it to the hub, and shows a toast with "Open Work List".
2. **Plate**: plate menu / plate toolbar "Add to Work List" and "Add all sliced plates". Target
   defaults to "Any <sliced model>"; mapping "auto".
3. **Files**: drag `.gcode` / `.gcode.3mf` onto the tab, or "Add files...". Model, nozzle,
   filaments and time are read from the file (Bambu `slice_info`, G-code header comments; **VERIFY**
   which existing reader to reuse). A file whose model cannot be read can only target one named
   printer and never auto-starts.
4. **Print History** (Home) and the Printers tab card: "Queue again".
5. Later: copies (N jobs in a group), the app (section 8).

### 7.3 Light/dark, DPI, accessibility

The page uses the same theme variables and in-place `sys_color_changed` switch as `monitor.html`
(no reload, so drag state and scroll survive). All sizes in CSS px inside the web view, so DPI
scaling is the web view's; the wx side has no fixed pixel sizes (FromDIP only). State is never
colour-only (chip text + icon). Every control has an accessible name; drag has the keyboard
equivalent above.

## 8. Companion app (item 6, outline only)

`aceRage/EdgeSlicerApp`, Android first, iOS by the Mac session, after the desktop tab is hand
tested. `/pair` advertises feature `work_list`.

| Route (`/r/<token>/...`) | Use |
|---|---|
| `GET worklist` | jobs, rules (read-only), tokens, paused, `rev` |
| `POST worklist/jobs/<id>` | edit: hold, target, start rule, not-before, move before/after (`rev`) |
| `POST worklist/jobs/<id>/start` | manual start: `confirm=1`, `plate_clear=1`; answers a hub job id to follow |
| `POST worklist/jobs/<id>/cancel`, `/remove`, `/requeue` | as named |
| `POST worklist/printers/<id>/plate_clear` | the plate token (the natural phone action: the person is at the printer) |
| `POST worklist/pause` | the global switch (pausing always allowed; resuming too) |
| `GET worklist/history` | finished rows |
| later `POST worklist/jobs` | add from an archive record ("Queue again") or an uploaded sliced file |

App UI: a "Work List" entry per hub: the List view, a "Plate is clear" action on the printer
detail page and on the push notification, block reasons in words. **Switching a printer's
auto-start on is PC-only in v1** (D13). Demo mode needs canned rows. TV apps: read-only later.

## 9. Safety (item 7)

- **Defaults**: new jobs are manual; every printer's auto-start is off; the Work List starts
  paused until the owner first presses Run. Enabling auto-start for a printer shows a one-time
  dialog: it heats and moves with nobody present, a plate confirmation is required before each
  print, and no other PC may auto-start the same printer.
- **Truth of "free"**: only a watched, fresh status counts (4.2 rule 3). Unknown is never idle.
- **One print per plate confirmation**, voided by any observed print (4.5).
- **Rate limits**: one dispatch at a time per hub; at least 30 s between starts on different
  printers (stagger); at least 60 s after a printer turns finished before it may start again; one
  attempt per job: a failed automatic send is not retried, the job goes Failed (nothing left the
  PC) or Unknown (something may have), and the lane pauses.
- **No double start**: Sending is persisted first; tickets are single-use; the executor refuses a
  ticket whose attempt id is not the job's current one; a job in Unknown is never re-sent without
  a person.
- **Failure handling**: upload error -> Failed with the sender's own message
  (`BambuSendDiagnosis` wording for Bambu); printer reports failed / cancelled -> job Failed /
  Cancelled, lane paused; hub or slicer crash -> Unknown; printer offline at its turn -> Blocked,
  not failed.
- **Notifications** through the existing hub push / tray: waiting for plate clear, blocked (once
  per reason), started, finished, failed, Unknown.
- **Privacy**: payload paths never leave the instance / hub API; rows carry display fields only
  (as Print History cards do); nothing goes to any cloud; no Bambu cloud task API, no Bambu keys,
  no Bambu Connect automation.
- **Development**: agents never contact a printer. Tests use the repo fakes on 127.0.0.1
  (`tests/slic3rutils/fake_moonraker.py`, `fake_moonraker_ws.py`, `tests/phone/mock_elegoo_sdcp.py`)
  and documentation addresses (192.0.2.x) for "offline" rows; gates force `SNORCA_SEND_DRYRUN=1`
  wherever a real plug-in could be loaded; the Bambu path is covered by pure decision tests and
  dry runs only. Test copies (`edgeslicer_no_hub`) never dispatch; a `--hub-test` copy uses its own
  scratch `--datadir`. An env switch (`EDGE_WORKLIST_NO_DISPATCH=1`) makes any hub read-only for
  dispatch. No test, gate or GUI self-check ever clicks "Hand off" or opens a `bambu-connect://`
  URL; only the pure URL builder is unit tested (as today).

## 10. PR plan (item 8)

Small, each mergeable alone; the tab is behind a Developer Mode flag until PR 5 is hand tested.

| PR | Content | Build / test |
|---|---|---|
| 1 | `Utils/WorkList.{hpp,cpp}`: job model, states and transitions, ordering and lane rules, `decide()`, plate-token rules, JSON (tolerant), `rev` conflicts. No GUI, no network. | `slic3rutils` unit tests only |
| 2 | Hub store + loopback API `/hub/worklist*` (add with file, edit, move, remove, pause, plate token, history file), caps, crash recovery (Sending -> Unknown), no dispatch. `watched` + probe time on the printer rows. | hub gate (scratch datadir) |
| 3 | Tab: `WorkListPanel` + `worklist.html` + bridge; lanes / list, reorder, edit, remove, add files by drag; no start. MainTabs position. | `gui-self-check` + hand test |
| 4 | Adding from the slicer: instance route "plate -> store", "Add to Work List" in `SelectMachineDialog` and `PrintHostSendDialog`, plate menu entries; sidecar gains nozzle diameter(s). | unit + self-check + hand test |
| 5 | Manual Start: payload-based `RemoteSend::prepare`, dispatch ticket, confirm sheet with mapping preview and plate tick, job follows the printer to Done / Failed, archive + plate history hooks, Hand off / Export rows. Extends the fakes: settable print state in `fake_moonraker.py`; upload + Cmd 128 start in `mock_elegoo_sdcp.py`. | fakes E2E (Moonraker, Elegoo), dry-run Bambu; owner hardware test |
| 6 | Compatibility: model / nozzle / filament checks, block reasons, "Any <model>" pools. | unit + fakes |
| 7 | Auto-start for Moonraker / U1 LAN: per-printer rule (PC only), plate tokens in the UI, hub scheduler, stagger, lane pause, not-before, quiet hours, notifications. | unit + fakes E2E; owner hardware test |
| 8 | Auto-start for Elegoo CC1, then (separate PR 8b) Bambu LAN. | fakes / dry run; owner hardware test each |
| 9 | Token routes + `/pair` feature; app PRs (Android, then iOS on the Mac). | hub gate; app unit tests |
| 10 | Starts while the slicer is closed: hub keeps running while armed jobs exist and spawns a hidden dispatcher instance (if D2 says yes). | hub gate; hand test |
| later | Remaining send dialogs (U1 pre-print page, Bambu upload dialog), copies / batches, timeline, Shortest Job First, VERIFY-gated printer types, TV read-only. | |

## 11. Test plan

- **Unit (PR 1)**: every state transition; `decide()` truth table (each rule alone flips Start to
  the right Block); unwatched / stale / hard-coded-online rows are never idle; token voiding
  (observed print, snapshot change, watch gap, age, single use); pool assignment order; passing
  rules; `rev` conflicts; garbage JSON; caps.
- **Hub gate (PR 2, 9)**: add / edit / move / remove through the API with a scratch datadir;
  stale `rev` -> 409; kill the hub mid-Sending -> Unknown on restart; `edgeslicer_no_hub` copy
  cannot write; token routes refuse rule changes.
- **Fakes E2E (PR 5-8, after the fake extensions in PR 5)**: `fake_moonraker.py` idle -> manual Start uploads and starts once; fake
  printing -> Blocked `printer_busy`; fake goes `down` -> `printer_offline`; auto rule on + token
  -> exactly one start, second job waits for a new token; a print started "elsewhere" on the fake
  voids the token; upload failure -> Failed, lane paused, no retry; `mock_elegoo_sdcp.py` busy
  refusal and CANVAS mismatch -> `filament_mismatch`. Gates run through `edgebuild gate-run`.
- **Bambu**: dry run only (`SNORCA_SEND_DRYRUN=1`): the composed parameters equal what a reprint
  of the same file composes; LAN-skip reasons map to `manual_only`.
- **GUI self-check (PR 3-5)**: the tab shows, rows render in light and dark, reorder by keyboard,
  the "Add to Work List" button exists in both dialogs, the confirm sheet opens. Not checked by
  MCP: drag and drop, real printers (log gaps in `C:/Dev/mcp_gaps.md`).
- **Owner hand tests**: one per PR 3, 4, 5, 7, 8, 8b, on real printers, with the Work List's own
  log lines checked in the test copy's log before merge.

## 12. Decisions for the owner

| # | Decision | Recommendation |
|---|---|---|
| D1 | Where the queue lives | **B**: hub owns the store and API; a slicer instance executes each send. |
| D2 | Starts while the slicer is closed | Not in v1: jobs wait as "needs slicer" (list, edits and plate-clear still work from the tray hub and app). PR 10 adds a hub-spawned hidden dispatcher, off by default. Bambu dispatch always prefers a hidden instance so the Device tab is not switched. |
| D3 | Tab or a view inside Printers | Its own "Work List" tab right after Printers, hideable with the tab gear. |
| D4 | Default layout | Lanes per printer plus "Any <model>" pools on wide windows; one list when narrow and in the app. |
| D5 | Default start rule of a new job | Manual. Auto only where the owner switched the printer's auto-start on. |
| D6 | Plate-clear confirmation | Required before every automatic start, per printer, one print per confirmation; no "farm mode" off switch in v1. |
| D7 | When a confirmation expires | Any observed print, a changed last-job snapshot, an unwatched gap over 10 min that cannot be re-confirmed, or 24 h. |
| D8 | What "any compatible" means | Same printer model and nozzle diameter only; never a forced cross-model send. |
| D9 | Filament / nozzle strictness | Type must match; colour exact for auto (per job: exact / closest / ignore); manual Start always shows the mapping sheet. Printers that cannot report a nozzle: start allowed with a "not checked" badge. |
| D10 | May later jobs pass a blocked job | Yes for filament / nozzle / not-before blocks (with a notification); never past a plate-clear wait or a paused lane. |
| D11 | Bambu without a LAN route, Bambu Connect | Manual only, forever: row actions Export and "Hand off to Bambu Connect" (a person's click), state "Handed off". |
| D12 | Auto-start rollout order | Moonraker / U1 LAN, then Elegoo CC1, then Bambu LAN; PrusaLink, Creality, FlashForge, Elegoo CC2 after their status paths are verified; OctoPrint, Duet and the rest stay Send-only. |
| D13 | What the app may do | Read, reorder, hold, manual Start (with confirm), plate-clear, pause / resume. Switching auto-start on stays PC-only in v1. |
| D14 | After a failed or cancelled print | That printer's lane pauses until a person acknowledges and confirms the plate. |
| D15 | History | Reuse the G-code archive and plate history; the tab keeps finished rows as pointers for 30 days / 500 rows. |
| D16 | Storage caps | 200 open jobs, 10 GB of queued files; payload deleted when the job is Done or removed. |
| D17 | Several PCs | One independent queue per hub, no sync; a warning when enabling auto-start; a shared lock only if it proves needed. |
| D18 | Unsliced plates | Not queueable in v1 (the menu offers "Slice, then add"). No background slicing in the queue. |
| D19 | Scheduling extras | "Not before" time and quiet hours ship with PR 7; timeline, Shortest Job First, copies / batches, smart plugs later. |
| D20 | Old queues | Leave the print-host upload queue dialog, the old multi-device send and the SimplyPrint queue design as they are. |
| D21 | Preset "host" / Device-tab "connect" targets | Not Work List targets; offer "save as a device" when adding from such a send. |
| D22 | First run | The Work List starts paused, the tab sits behind Developer Mode until PR 5 passes the hand test. |

## 13. Risks

1. **False "idle"**: a row that looks idle only because nobody is watching it. Mitigation: rule 3
   of 4.2, tested per printer type; types without a probe never auto-start.
2. **Double start** after an interrupted send, or from two hubs. Mitigation: Sending persisted
   first, Unknown state, single-use tickets, token snapshot; the two-hub race is reduced, not
   removed.
3. **Plate confirmation is a human statement.** A wrong click starts a print onto a full plate.
   One print per confirmation and voiding on any observed print limit the damage to one print.
4. **Bambu dispatch disturbs the Device tab** (`preselect`) and depends on UltraNet's LAN route
   (Developer Mode on H2, storage on P1/A1). Hidden-instance dispatch needs a hidden slicer, which
   is heavy; the open memory-growth investigation applies to a long-lived dispatcher.
5. **Hidden-instance dialogs** answering Yes during a dispatch. Mitigation: the dispatch runs
   outside the auto-confirm scope; any dialog cancels and raises attention.
6. **Scope**: seven-plus send paths. Mitigation: one payload-based `prepare`, auto-start enabled
   per type only after its fake E2E and a hardware hand test.
7. **Many VERIFY rows** (Creality, FlashForge, CC2, PrusaLink status; U1 nozzle report; G-code
   header reader; saving any host as a device). Each is owned by the PR that needs it and
   downgrades that type to Send-only if it fails.
8. **Queued file goes stale** against the project. Mitigation: fingerprint notice and "Replace
   with current slice"; the job never silently changes.
