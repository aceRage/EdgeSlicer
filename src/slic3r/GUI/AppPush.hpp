#pragma once

#include <nlohmann/json_fwd.hpp>

#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
namespace GUI {

// Native app push (EdgeSlicer app phase 1). The third sink on the hub's event seam, beside
// RemoteNotify::deliver (the relays) and WebPush::deliver (the browser).
//
// What it is for. Web Push only works where the page has a secure context, which on the plain
// http://<lan-ip>:13640/ link it never does, and on iOS only inside a Home Screen web app. A
// native companion app has neither limit: APNs and FCM deliver to the *app*, wherever the phone
// is - on the LAN, on the tailnet, or on cellular data with this PC switched off.
//
// What the push services see. Nothing readable. The event is encrypted with WebPush::encrypt -
// the same RFC 8291 aes128gcm code path, to a P-256 key pair the app generated on the device and
// whose private half never leaves its Keychain or Keystore - and only the base64url of that blob
// is put in the APNs or FCM payload. Apple and Google see a device token, a size, a collapse id
// and ciphertext. The visible strings in the APNs payload are a deliberate placeholder ("Printer
// update" / "Tap to open"): Apple requires an alert dictionary for a Notification Service
// Extension to run at all, and that placeholder is exactly what the person sees if the extension
// ever fails to decrypt.
//
// The credentials. An APNs .p8 signing key (with its key id and team id) and an FCM service
// account are the *user's own*, created under their own developer accounts and referenced by
// path. They are read by the hub, masked on every /hub/* response, and appear nowhere on the
// phone plane at all. Whoever holds a team's .p8 can push to every app that team signed, which is
// why no such key is ever in this repository or in a release artifact.
//
// Threading. Same shape as WebPush: deliver() runs on RemoteNotify's worker thread, never on a
// request thread. test() is the one exception and runs on the caller's, because somebody is
// watching the hub page for the answer.
namespace AppPush {

// Load the "apppush" object out of settings.json (or a null value on a data dir that has none)
// and configure the providers from it. Called once from HubServer::start().
void start(const nlohmann::json& saved);

// Nothing to join - the sender borrows RemoteNotify's worker - but sets the flag that lets a push
// waiting out a retry backoff give up, and drops the cached credentials.
void stop();

// What write_hub_json() puts back under settings.json's "apppush" key: the provider settings and
// every device row, in the clear. The only place a stored credential leaves this module.
nlohmann::json settings_json();

// What GET /hub/apppush answers: the same thing with every credential masked to "****"+last-4,
// every device token masked, and each provider's availability spelled out in a sentence.
nlohmann::json masked_json();

// POST /r/<token>/push/device - the app registering its platform push token and the public half
// of the key pair it made. Idempotent on (platform, token): the app re-registers on every cold
// launch, because push tokens rotate and no platform reliably tells us when.
//
// Three optional per-device fields (notification levels, app phase 1). Absent means the default,
// so an app version that does not send them - or re-registers without them - gets exactly the
// behaviour it had before:
//   "priority_kinds": ["finished", ...]  kinds this device wants at APNs priority 10 / FCM high
//                                        even when their severity is info (a raise, never a lower)
//   "all_events": true                   this device receives every kind at every severity, past
//                                        the hub's own min_severity / kinds filter, because the
//                                        phone decides how each one is shown (decision D2)
//   "level_hint": true                   APNs: put a cleartext aps.interruption-level on the
//                                        priority kinds (the fallback if the app's extension
//                                        cannot set the level itself)
// Nothing about printers, schedules or time windows is ever sent: the rules stay on the phone.
// The answer names what this hub supports under "features", so the app can say when it is older.
std::pair<int, std::string> register_device(const std::string& body);

// POST /r/<token>/push/test {"platform","token","kind","delay_s"} - one test notification of that
// kind, to the device that names its own push token, built exactly as a real event of that kind
// would be for that device (priority, TTL, level hint). `delay_s` (0-30) waits first, so the
// person can lock the phone. It ignores the hub's filters (it is a test) and carries event id 0,
// which no app stores in its history. One at a time, at most one every 3 s.
std::pair<int, std::string> test_device(const std::string& body);

// What a device asked for (see register_device), and the rules applied to it. Pure functions,
// exposed for the unit tests.
namespace policy {

struct DevicePrefs
{
    std::vector<std::string> priority_kinds;
    bool                     all_events { false };
    bool                     level_hint { false };
};

// Reads the three fields out of a registration body; anything malformed is ignored rather than
// refused, so a newer app with a kind this hub does not know still registers.
DevicePrefs read_prefs(const nlohmann::json& in);

// Whether an event of this severity and kind goes to this device, given the hub's own filter.
bool wants(const DevicePrefs& d, const std::string& severity, const std::string& kind,
           const std::string& min_severity, const std::vector<std::string>& kinds);

// APNs priority (10 or 5; FCM high or normal): 10 for warning and error, and for a kind the device
// listed in priority_kinds.
int priority(const DevicePrefs& d, const std::string& severity, const std::string& kind);

// Seconds the push service keeps trying: 4 h for failed / error / runout (a phone that was off at
// 03:10 should still hear at 04:00 that the print failed), 5 min for started / resumed, else 30 min.
int ttl(const std::string& kind);

// "time-sensitive" when the device asked for the hint and listed this kind; "" otherwise.
std::string interruption_level(const DevicePrefs& d, const std::string& kind);

// Whether an APNs push of this kind also asks iOS to wake the app in the background
// (`content-available`), so the app can re-read the hub and update its Live Activity. True for
// every print-state kind (started, paused, resumed, finished, failed, cancelled, runout, error):
// each changes what the activity should say, and a print makes only a handful of them, inside
// Apple's guidance of a few background wakes an hour. False for anything else.
bool wakes_app(const std::string& kind);

} // namespace policy

// DELETE /r/<token>/push/device - the app unpairing. Answers {"ok":true} whether or not the row
// existed, so it cannot be used to find out whether some token is registered here.
std::pair<int, std::string> forget_device(const std::string& body);

// DELETE /hub/apppush?id=<id> - the hub page removing a device by its short id.
std::pair<int, std::string> remove(const std::string& id);

// A new phone link (HubServer::new_link): every registered device was paired under the old token,
// which no longer lets anybody in, so all of them are forgotten together with anything still queued
// for the hosted service. A phone that is re-paired with the new link registers again on its next
// launch. The hosted service keeps no per-device rows, so there is nothing to tell it. Answers how
// many devices were forgotten.
int forget_all_devices();

// LAN reconnect (docs/hub_lan_discovery.md): the hub remembers each registered device's public
// key (p256dh) separately from these rows, so a known phone can prove itself after a new link.
// These look the key up for the two removal paths, so a removed device stops qualifying.
// "" when there is no such row.
std::string device_key_for_token(const std::string& platform, const std::string& token); // DELETE /push/device body fields
std::string device_key_for_id(const std::string& id);                                    // the hub page's remove
// Every current row's {p256dh, label}: seeds the known-device list of a hub that has none yet.
std::vector<std::pair<std::string, std::string>> device_keys();

// POST /hub/apppush/options - enabled, min_severity, the per-kind filter (as "kinds":[...] or
// "events":{kind:bool}; see RemoteEvents.hpp) and the two providers' settings. Credential
// fields follow take_secret's rule: a value beginning "****" means keep the stored one, so a
// credential only ever travels inward.
std::pair<int, std::string> set_options(const std::string& body);

// POST /hub/apppush/test - one synchronous push to every device, with per-device results naming
// the provider, the host it reached and the status.
std::pair<int, std::string> test();

// ---- the hosted push service (HostedPush.hpp) ----
// "mode" in set_options picks "hosted" (the EdgeSlicer push service), "own" (this hub's own APNs
// .p8 / FCM service account) or "auto" (own when own keys are set up, hosted otherwise - the
// default); "hosted":{"url":...} points it at another service (https only).

// This hub's Ed25519 identity, which signs every request to the push service. Called by the hub
// before start(); the private half stays in memory and is never logged or returned.
void set_identity(const std::string& hubid, const std::string& public_hex, const std::string& private_hex);

// POST /hub/apppush/hosted/check {"register":bool,"quota":bool} - GET /healthz and, when asked,
// POST /v1/register and /v1/quota; answers masked_json() with the fresh status under "hosted".
std::pair<int, std::string> hosted_check(const std::string& body);

// POST /hub/apppush/hosted/unregister - the push service forgets this hub (and its counters).
std::pair<int, std::string> hosted_unregister();

// Called from RemoteNotify's worker for every event that passes the hub's own filter.
void deliver(const nlohmann::json& event);

// True when at least one device is registered and push is on - lets the event path skip the work.
bool has_devices();

// True once, if anything changed that settings.json does not yet know about: a device
// registered, or a dead one was pruned on the sender thread.
bool consume_dirty();

// The capability object an app wants before it decides which transport to offer:
// {"apns":<bool>,"fcm":<bool>,"reason":...}. Safe for the phone plane - it names no credential.
nlohmann::json providers_json();

// POST /hub/apppush/debug (SNORCA_DEBUG_ROUTES=1 only): lets the gate look at the exact envelope
// this module would send, without a mock having to receive one first.
std::pair<int, std::string> debug_op(const std::string& body);

// ---- hub-driven Live Activity updates (LiveActivityPush.hpp), opt-in per phone ----
//
// A phone turns them on with "live_activity": {"enabled": true, "start_token": "<hex, iOS 17.2+>",
// "frequent": <bool>} on POST /push/device (absent or false: off, and every activity token it gave
// is forgotten). The hub page can turn them off for every phone (set_options "live_activity").

// POST /r/<token>/push/activity {"platform":"apns","token":<this phone's APNs device token>,
//   "printer":<printer id, or its push_id>,"job":<the app's job key>,"activity_token":<hex>,
//   "started_at":<unix s>} - the push token of a Live Activity the app started (or iOS started
//   from a push-to-start). 404 for an unknown phone, 409 when hub updates are off for it.
std::pair<int, std::string> register_activity(const std::string& body);

// DELETE /r/<token>/push/activity {"platform","token","printer","dismissed":<bool>} - the app ended
// that activity (dismissed: the person removed it, so no push-to-start for that print). Always
// {"ok":true}.
std::pair<int, std::string> forget_activity(const std::string& body);

// After every poll of the printers (HubServer::printers_json rows): decide, per opted-in phone and
// printer, what its activity (or Android's progress notification) should be told, and queue it.
// Sends happen on a worker thread of their own; this returns at once.
void live_activity_tick(const nlohmann::json& rows);

// True when at least one phone has hub updates on and the hub allows them.
bool live_activity_wanted();

// The opaque id a Live Activity push may carry for a printer: PushIds::thread_id under this hub's
// key, the value already visible next to alerts as their thread-id. /summary hands it to the app
// as "push_id" so the phone can put a name to a push-started activity.
std::string push_id(const std::string& printer_id);

} // namespace AppPush
} // namespace GUI
} // namespace Slic3r
