# U1 Device tab stops updating (LAN): investigation 2026-12-01

Read-only. No code edits, no builds, no printer contact. The owner's logs were read in place; serials, IPs and names are masked, and log lines are described, not quoted.

## 1. How the Device page gets live data

**Page (Snapmaker Flutter bundle, `resources/web/flutter_web/main.18a21b35cff8a197.js`, web panel 2.3.40; upstream's feature branch `feature_textured_mixed_filament_buildtest` carries a different bundle file, `main.b347974c…js`, with the same version string, and the gate logic below is present in both):**
- After connecting, the page runs three setup tasks over SSWCP: `printer.objects.subscribe` (`sw_SubscribeMachineState` plus the JSON-RPC subscribe), `printer.objects.setSubscribeFilter` (`sw_SetSubscribeFilter`) and `printer.objects.query` (`sw_GetMachineState`). It records each one in a `DeviceConnectionTaskCompletion` map.
- A heartbeat timer sends `machine.heartbeat` (`sw_MachineHeartbeat`) with a 3 s timeout, or 10 s when the connection is weak. After 5 failures in a row the page marks the device disconnected and reconnects.
- **Re-subscription rule:** when a heartbeat succeeds, the page calls subscribe + filter + query again *only if the `setSubscribeFilter` task is not marked complete*. Once it is complete, successful heartbeats never re-subscribe or re-query. The page has no check for status that has stopped arriving. The heartbeat travels over the request/response topics, so it keeps succeeding when only the `/status` stream has stopped.
- **Lifecycle gate (`WcpConnection.sendCommand`, offset about 4.04 MB):** any command whose text contains `machine.heartbeat`, `machine_state_manager` or `sw_Query` is thrown away with `CommandSkippedException("heartbeat", -3)` unless the page's lifecycle has isForeground && isVisible. The U1 subscribe/filter/query object lists include `machine_state_manager`, so all three setup calls are skipped while the page thinks it is hidden. That skip is the `[-3] heartbeat` error.
  - isVisible comes from `sw_SubscribePageStateChange` events ("active"/"inactive") and from `document.visibilitychange`.
  - isForeground comes from `sw_SubscribeForegroundChange`. EdgeSlicer does not implement that command, so the page gets -1 and isForeground stays at its default, true. Upstream implements it (`GUI_App::notify_foreground_change` on iconize, activate and screen-off), which makes upstream skip *more* often, not less.
- `snapLog error: Exception: -1: failure` comes from `sw_SnapLog` (telemetry), which EdgeSlicer does not implement. It is harmless noise.
- **Control refresh button:** calls `refreshDeviceInfo` → `_recoverDeviceState`, which re-sends objects.list, subscribe + filter, and query.
  - It refuses with "application is not activated" when the lifecycle is not visible and foreground.
  - If the connection is not online, it reconnects instead.
- **Flutter resume after the page was hidden:**
  - After 60 s or more hidden, the page forces a reconnect.
  - After less than 60 s, it sends a probe and then calls refreshDeviceInfo.

**C++ side:**
- `src/slic3r/GUI/SSWCP.cpp:2164` `sw_SubscribeMachineState` → `Moonraker_Mqtt::async_subscribe_machine_info` (`src/slic3r/Utils/MoonRaker.cpp:1522`) subscribes the MQTT topics `<sn>/status` and `<sn>/notification` and registers a page callback. `MoonRaker.cpp:3103` `on_status_arrived` forwards each status message to the page (`SSWCP.cpp:1167`).
- `MoonRaker.cpp:1838` `async_set_machine_subscribe_filter` sends `printer.objects.subscribe`, and `MoonRaker.cpp:2628` `async_machine_heartbeat` sends `machine.heartbeat`. Both are request/response with a timeout callback. A timeout reaches the page as -2 "time out" (`SSWCP.cpp:1473`).
- MQTT transport (`src/slic3r/Utils/MQTT.cpp`):
  - The session is persistent (`clean_session=false`, keep-alive 30 s).
  - After the first connect, Paho's automatic reconnect is on (`MQTT.cpp:950`, `connected()`).
  - The lost-session watcher (`MQTT.cpp:591`) gives up after a while and calls the failure callback. SSWCP then shows the "Connection has been disconnected" dialog (`SSWCP.cpp:~7010`).
  - On reconnect, `resubscribe_topics()` (`MQTT.cpp:954`) restores the **MQTT topic** subscriptions only.
- **Gaps on the C++ side:**
  - `connected()` (`MQTT.cpp:940`) tells no one about a reconnect.
  - Nothing in C++ re-issues the Moonraker-level `printer.objects.subscribe`.
  - Nothing in C++ notices that `/status` has gone quiet.

## 2. Owner's logs (%APPDATA%\EdgeSlicer\log, 28 session logs, 2026-11-30 .. 12-01)

- Only one session, 2026-12-01 11:01, has the reported errors. It has:
  - 1 subscribePrinterObjects error, 1 setSubscribePrinterObjectsFilter error and 1 queryPrinterStatus error, all `[-3] heartbeat`;
  - 996 skipped commands (998 lifecycle traces with isVisible=false, 4 with isVisible=true);
  - 4 snapLog -1 errors.
  - The connection was **WAN (cloud MQTT)**, not LAN.
- **Sequence in that session:**
  1. 11:02:21 Device tab "active".
  2. 11:02:23 the page starts connecting the U1.
  3. 11:02:24.28 the user leaves the tab ("inactive").
  4. 11:02:24.86 the connection completes. Subscribe, filter and query are all skipped with [-3], and every heartbeat after that is skipped while the tab stays hidden.
  5. 12:58:22 the tab is "active" again. 3 s later (12:58:25) the first heartbeat succeeds, and subscribe + query go out because the tasks were never marked complete.
  6. `notify_status_update` messages flow again from 12:58:27, every 0.3–3 s.
- **So in the owner's logs, the [-3] errors are only a symptom of the page being hidden, and the page recovered about 3 s after it was shown again.**
- Every log: 0 "MQTT connection lost", 0 give-ups, 0 heartbeat-threshold disconnects, 0 request timeouts.
- The 17:35 session (two U1-family printers) had 20,274 status updates. From 19:14 to 20:33, while the page stayed active and the U1 was served over the LAN route, the status stream had repeated gaps of 20–157 s. I have not shown whether that is idle silence or a partial stall. There were no fallback or reconnect lines in that window.
- **None of the owner's logs shows the user's symptom (frozen while visible on LAN).** The user's own log is needed to confirm (see section 4).

## 2b. What "LAN mode" means for a cloud-bound U1 (EdgeSlicer-only code)

A U1 bound to the account is "local-first" (`src/slic3r/GUI/U1WsRoute.hpp/.cpp`, `U1LanRoute.cpp`, `src/slic3r/Utils/U1LocalFirst.*`):
- The page keeps its cloud MQTT session.
- A `U1WsRoute` rides on that session's MqttClient. It sends the page's `<sn>/request` JSON-RPC to the printer's own Moonraker WebSocket (port 80), and turns the answers into `<sn>/response`, `<sn>/notification` and `<sn>/status`.
- While the LAN serves, it drops the cloud's own status.

The owner's logs show the route active ("served over the LAN") in 3 sessions: 11:01, 14:17 and 17:35 (route #1/#4/#6). There were 0 fallbacks and 0 `notify_klippy_*` messages.

**What the code proves:**
- The route replays the page's last `printer.objects.subscribe` only when the route switches:
  - when the LAN opens (`U1WsRoute.cpp:392-404`);
  - on fallback to the cloud (`U1WsRoute.cpp:289-302`).
- It does not replay `printer.objects.setSubscribeFilter`.
- It never re-subscribes while the WebSocket stays up. It has no `notify_klippy_ready` handling and no check for status that has stopped arriving. Its liveness test is WebSocket keep-alive pings plus read timeouts, and both stay healthy when only the status stream has stopped.
- The page logs `notify_klippy_ready`, `notify_klippy_shutdown` and `notify_klippy_disconnected` and then returns: it does nothing else with them. Under Snapmaker's cloud bridge the printer side owns the subscription. On a direct WebSocket, the subscription belongs to that connection.

## 3. Likely root cause

**Proven by code:**
- the lifecycle gate;
- the page re-subscribes on heartbeat success only while the filter task is incomplete;
- no watchdog for status that stops arriving, in the page, the route or `Moonraker_Mqtt`;
- the route re-subscribes only on a switch;
- nobody acts on `notify_klippy_ready`.

**Hypothesis (needs the user's log):** on the LAN route, Moonraker drops the WebSocket's subscription. The likely trigger is a Klippy restart or reconnect around print start / "Bed detecting". Moonraker clears subscriptions when Klippy disconnects, and clients are expected to re-subscribe on `notify_klippy_ready`. Fluidd does that and stays live; the route and the page do not.

The page has no stale-status detection, and neither does EdgeSlicer. After the `setSubscribeFilter` task is complete, the only thing that refreshes data is the `/status` stream. Suppose that stream stops while request/response keeps working, for example:
- the printer drops its Moonraker subscriptions (a Klippy reconnect or restart around print start / "Bed detecting");
- or an MQTT session drop is papered over by Paho's auto-reconnect.

Then heartbeats stay green, nothing re-subscribes, and the page freezes on the last snapshot: the reported "Bed detecting, 0%, 0/43". Fluidd stays live because it uses its own websocket and re-subscribes on `notify_klippy_ready`.

A second, weaker path is the lifecycle gate: a page that thinks it is hidden while it is shown skips subscribe, query and heartbeat. The owner's logs show this only while the tab really was hidden, and it recovered. Upstream Snapmaker Orca has the same page logic and the same C++ subscribe path. Its only difference is that it implements the foreground events, so upstream would behave the same or worse.

**Recovery, from code:**
- **Control refresh button:** should recover. It re-sends subscribe, filter and query, as long as the page considers itself visible.
- **Switching printers away and back:** recovers. Disconnect resets the tasks, then a full connect runs.
- **Leaving the Device tab and returning:** likely recovers through Flutter's resume path (probe + refreshDeviceInfo, or a forced reconnect after 60 s or more). This is not verified in a log.

## 4. Proposed fix (not implemented)

0. **Route first (most likely fix):** in `U1WsRoute`:
   - on `notify_klippy_ready` from the WebSocket, replay `last_subscribe`, and also the last `setSubscribeFilter` (cache it the way `last_subscribe` is cached);
   - when no `notify_status_update` has arrived for N s while active, send the same replay;
   - turn the replay's `result.status` into a `<sn>/status` message, so the page gets a full snapshot at once.
1. **C++ status watchdog + resubscribe** in `Moonraker_Mqtt` (for cloud and plain-LAN-broker printers):
   - Cache the last filter objects from `async_set_machine_subscribe_filter`.
   - Record the time of the last `/status` message.
   - While status subscribers exist and no status has arrived for N s (about 30 s; idle silence is fine because resubscribing is idempotent), re-send `printer.objects.subscribe` with the cached filter.
   - Feed the response's `result.status` to the status callbacks. `on_status_arrived` already accepts that shape, so the page gets a full snapshot.
2. **Paho reconnect hook:** add a reconnected callback in `MqttClient::connected()` when `ever_connected_` was already true. `Moonraker_Mqtt` uses it to run the same resubscribe + push.
3. **Page activation:** when MainFrame sends "active" to the printer webview (`MainFrame.cpp:1731`), also run the resubscribe + push. This covers a connect that finished while the tab was hidden, without waiting for a heartbeat.
4. **Noise cleanup (optional):**
   - Acknowledge `sw_SubscribeForegroundChange` and push `{state:true}`.
   - Acknowledge `sw_SnapLog` as a no-op.
   - These remove the -1 errors without changing behaviour. Keep foreground pinned to true: adding upstream's iconize/screen-off events would make the page skip more.
5. **Do not patch the minified Flutter bundle.** It is replaced on each Snapmaker web-panel sync.

**To confirm on the user's machine:** in their log, look for
- `[U1WsRoute]` lines (served over the LAN / falls back), a `notify_klippy_ready` or `notify_klippy_disconnected` near the freeze,
- `MQTT connection lost` / `auto-reconnect enabled` lines appearing twice (a reconnect),
- [HB-TRACE] lines with isVisible=true together with [-3],
- and the time of the last `notify_status_update` against heartbeat ✓ lines continuing after it.


## 5. The user's log (2026-12-01 18:24 session, analysed 2026-12-01 late)

The user's log was read from a scratch copy and is not committed. Its level is **warning only**, so no info lines appear: no `notify_status_update`, no `[StatusTransition]`, no `MQTT_INFO`. What it shows (counts and shapes only):

**Connection**
- The U1 was added by IP/PIN (`linkMode: lan`, 19 times; `wan`, 0). The page used the printer's own LAN broker (mqtts on port 8883, plus the 1884 pairing client) with `Moonraker_Mqtt` as the engine.
- So the U1WsRoute local-first route was **not** involved: `[U1WsRoute]` lines 0, fallbacks 0.

**What was not there**
- `notify_klippy_*` 0; `MQTT connection lost` 0; request timeouts 0.
- `subscribePrinterObjects` / `queryPrinterStatus` errors 0.
- The page subscribed (subscribe, filter, query) at 19:05:11 and 19:05:13, and all three succeeded.

**What was there**
- `[-3] heartbeat` skips: 14, all between 19:05:21 and 19:06:09, while the send dialog had the Device tab inactive. The page was visible (isVisible true) from 19:06:26 to 21:28.
- `snapLog -1`: 9.
- 119 `response callback not found` (ids 1..119, in pairs about every 2 min). These are answers to another client's requests on the shared response topic: noise.
- The print started at 19:06:22 from the send dialog. That dialog runs its own page in the same process and connected "multi-process" to the same session.

**Heartbeat cadence is the evidence**
- The page restarts its heartbeat timer (7 s, `B.aaU`) on every incoming message other than a few `notify_*` kinds (`aVj()` in the message handler). So a page that receives a live status stream sends almost no heartbeats. In the owner's 17:35 session (20k status updates), the active Device page sent 0 heartbeats for 2.5 h.
- In the user's session, during the print, heartbeats went out at 19:07:32, then about every 64 s until 19:14:00 (7 of them, all answered in 50–214 ms). So the page repeatedly went 7 s or more with no message at all, mid-print. **Its status stream had stopped**, while request/response worked.
- From 19:14:25 the camera monitor (`camera.start_monitor`, re-sent every 5 min, 33 times) made the printer send `notify_filelist_changed` for `monitor.jpg` about 9 times per second. That is 79,488 notifications until 20:57. Each one counts as liveness, so the page sent no heartbeat at all for the rest of the session, and a dead status stream became completely invisible to it. Notifications kept arriving until the print finished at 20:57 (`notify_history_changed` finished), proving the transport was alive.
- Nothing in the log shows why the stream stopped. The broker-side status topic or the printer's subscription was lost around the print start and the send dialog's connection. Only info-level logging would show which.
- The user did not press the Control refresh button (0 presses), so recovery by refresh is untested.

**Revised cause:**
- The Device page has no way to notice a stalled status stream. Its heartbeat is suppressed by any traffic, and it subscribes once.
- EdgeSlicer's `Moonraker_Mqtt` has no keep-alive either.
- The trigger is not visible at warning level. The fix therefore does not depend on it.

## 6. Fix (branch fix/u1-device-resubscribe, draft PR)

- **`Utils/StatusResubscribe` (new, plain logic behind a Transport):** remembers the page's last `printer.objects.subscribe` / `setSubscribeFilter` and sends them again:
  - on `notify_klippy_ready`;
  - after 30 s with no status while subscribed;
  - on request (Device tab shown, MQTT session reconnected; burst-limited to one per 3 s).

  The subscribe answer goes back to the page as one `notify_status_update`, a full snapshot.
- **`Moonraker_Mqtt`:** caches subscribe/filter requests in `send_to_request`, notes status and notifications, forgets on disconnect, and runs `status_watch_tick()`. The tick re-subscribes the `<sn>/status` topic and replays.
  - This sits above the transport, so it also covers cloud and U1WsRoute sessions: the route carries these requests and delivers status and Klippy notifications to the same handlers.
  - It logs one warning line per replay, so future warning-level logs show it.
- **`MqttClient`:**
  - `SetReconnectedCallback()`, fired from `connected()` when a session that was up comes back;
  - `IsConnected()`, which does not write an error line.
- **`MainFrame`:**
  - a 5 s timer runs the tick off the UI thread, one at a time;
  - entering the Device tab asks for a refresh.
- **SSWCP:**
  - `sw_SnapLog` is accepted and written to the log at debug level;
  - `sw_SubscribeForegroundChange` is acknowledged with one `{state: true}` event.

  Neither returns -1 any more.
