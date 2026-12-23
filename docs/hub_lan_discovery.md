# Hub LAN discovery, pairing requests and known-phone reconnect (protocol 1)

The EdgeSlicer hub (the `--hub` tray process, `src/slic3r/GUI/RemoteHub.cpp`) can be found by the
companion app on the same network when the app's saved address stops working, and a phone can ask
to be paired without a QR code; the owner approves it on the PC. A phone the hub already knows can
reconnect by itself after proving it holds its registered key.

Code: `src/slic3r/Utils/HubPairing.{hpp,cpp}` (pure rules: TXT record, origin rule, request state
machine), `src/slic3r/Utils/HubPairingReconnect.cpp` (key agreement proof, challenges, known
devices), `src/slic3r/Utils/HubAnnounce.{hpp,cpp}` (OS mDNS registration), routes and prompt in
`RemoteHub.cpp`. Tests: `tests/slic3rutils/hub_pairing_tests.cpp` (`[HubPairing]`).

All binary values are **base64url without padding** (RFC 4648 section 5). All times are seconds
unless the name says `_ms`.

## 1. Announcement (mDNS / DNS-SD)

While phone access is on (the LAN listener is bound), the hub registers:

| Field | Value |
|---|---|
| Service type | `_edgeslicer-hub._tcp` (domain `local.`) |
| Instance name | the hub's display name, e.g. `EdgeSlicer on DESKTOP-1` (control characters removed, at most 63 bytes) |
| Port | the hub's LAN port (13640 normally; it can be 13641-13659 when 13640 is taken) |
| TXT `id` | `hubid`: 16 hex, the hub's durable identity (SHA-256 of its Ed25519 public key; the same value as `/pair`'s `hubid`) |
| TXT `inst` | `hub_instance`: the uuid `/pair` and `/summary` already carry (what the app stores today) |
| TXT `name` | the display name again (UTF-8) |
| TXT `ver` | EdgeSlicer version, e.g. `2.4.9.11` |
| TXT `proto` | `1` (this document) |
| TXT `pair` | `1` when LAN pairing requests are accepted, `0` when the owner turned them off |

Nothing in the announcement grants access. The TXT builder takes no token at all.

The registration is withdrawn when phone access goes off and when the hub quits, and is checked
every 30 s (and at once when phone access or the pairing setting changes) so a new address or port
is re-registered.

Platforms:

- **Windows 10 1809+**: `DnsServiceRegister` from `dnsapi.dll`, resolved at run time. On an older
  Windows the hub logs once ("not announcing the hub on the LAN ...") and simply does not announce.
- **macOS**: `DNSServiceRegister` (mDNSResponder).
- **Linux**: not announced yet (TODO in `HubAnnounce.cpp`: Avahi is not a dependency of the Linux
  build). The routes below still work; an app can find the hub by its saved address, a QR scan, or
  by probing `GET /discover/v1/id` on the subnet's hosts at port 13640.

## 2. Same-hub heal: `GET /discover/v1/id`

Unauthenticated, answered on the main listener to anybody who reaches it (the same facts as the
TXT record):

```json
{ "service": "edgeslicer-hub", "proto": 1, "hubid": "0123456789abcdef",
  "hub_instance": "6a1f0c3e-...", "name": "EdgeSlicer on DESKTOP-1", "version": "2.4.9.11",
  "pairing": true, "reconnect": true }
```

`pairing` = phone access on and LAN pairing requests allowed; `reconnect` = additionally
"Reconnect known phones automatically" on.

**App heal procedure** (app holds a working token and a saved address that no longer answers):

1. Browse `_edgeslicer-hub._tcp`; for every result read the TXT `id` / `inst`.
2. Keep only a result whose `id` equals the `hubid` the app saved from `/pair`, or (an app that has
   not stored `hubid` yet) whose `inst` equals the saved `hub_instance`. Optionally confirm with
   `GET http://<addr>:<port>/discover/v1/id`.
3. Only then send the token: `GET http://<addr>:<port>/r/<token>/pair` (or `/summary`). On 200,
   replace the saved address. On 404 the link was replaced: go to section 3.

Never send the token to a host whose `id` / `inst` did not match: anybody on the LAN can announce
the service type.

## 3. Pairing request with approval on the PC

All three routes are `POST`, `Content-Type: application/json`, body at most 4 KiB, and answer
JSON with `Cache-Control: no-store` and no CORS headers. They answer **only a LAN peer**:

- the TCP peer is an RFC 1918 / link-local address that is **not loopback** (every way in from
  outside the LAN - Tailscale Serve, the hosted relay, a tunnel - arrives as a loopback peer on the
  main listener, so loopback is refused whatever headers it carries), not a relayed stream, without
  Tailscale Serve's marks;
- phone access is on, and the hub setting "Allow pairing requests from phones on this network" is on;
- `Sec-Fetch-Site: cross-site` is refused (a web page elsewhere cannot drive these).

Refusals: `403 {"error":"not_lan"}`, `403 {"error":"phone_off"}`, `403 {"error":"pairing_off"}`,
`403 {"error":"cross_site"}`, `415 {"error":"content_type"}`, `413`, `400 {"error":"bad_json"}`.
From outside the LAN the answer is always `not_lan`, so the settings are not readable from there.

### 3.1 `POST /discover/v1/pair`

```json
{ "device": "Pixel 8", "secret": "<base64url of 32 random bytes>",
  "known": { "key": "...", "nonce": "...", "proof": "..." } }
```

- `device`: shown on the PC. The hub strips control characters, bidi overrides / isolates,
  zero-width characters and line separators, collapses white space and keeps at most 40 characters.
- `secret`: the app's request secret, 32-128 characters of `[A-Za-z0-9_-]`; generate 32 random
  bytes from the platform CSPRNG and base64url them (43 characters). It authenticates the polls;
  send it only in request bodies, never in a URL.
- `known`: optional, section 4. Without it (or if it does not verify) the request is prompted.

Answers:

| Status | Body | Meaning |
|---|---|---|
| 202 | `{"id":"<32 hex>","code":"482913","expires_in":120,"poll_after":2,"auto":false}` | Prompt shown on the PC. Show `code` on the phone ("Check that the PC shows 482 913"). |
| 202 | same with `"auto":true` | Known phone verified (section 4): already approved, poll once. |
| 400 | `{"error":"bad_secret"}` | Secret malformed. |
| 409 | `{"error":"busy","retry_after":N}` + `Retry-After` | Another request is waiting for the owner (one prompt at a time). |
| 429 | `{"error":"rate_limited","retry_after":N}` + `Retry-After` | More than 5 requests from this address, or 20 from everybody, in 10 minutes. Every well-formed attempt counts, busy ones included. |
| 503 | `{"error":"no_prompt"}` | The hub has no desktop to ask on (headless). |

The PC shows a dialog: "**<device> wants to connect to this hub**", the requesting address, the
code (`482 913`), and **Deny** (default button; Escape and the window's X are also Deny) /
**Allow**. Unanswered after 120 s it closes and the request is refused.

### 3.2 `POST /discover/v1/pair/status` - poll

Body `{"id": "...", "secret": "..."}`. Poll every `poll_after` seconds.

| Body | Meaning |
|---|---|
| `{"state":"pending","expires_in":N,"poll_after":2}` | Still waiting for the owner. |
| `{"state":"approved","token":"<token>","url":"http://<ip>:<port>/r/<token>/","pair":{...}}` | Allowed. `pair` is exactly `GET /r/<token>/pair` (names, `urls{lan,remote,relay}`, `hubid`, `public_key`, `ips`, `hub_instance`, `token_version`, `features`...). Treat it like a QR scan of `url`. |
| `{"state":"denied"}` | The owner chose Deny. |
| `{"state":"expired"}` | Nobody answered in 120 s. |
| 404 `{"error":"unknown"}` | Unknown id **or** wrong secret (the same answer), or the result was already delivered. |

A decided request is delivered **once** and then forgotten; an undelivered result is dropped 60 s
after the decision. The token is read at delivery time, so a "new link" made in between hands over
the new one. Nothing about a request (denied or not) is written to disk; secrets are compared in
constant time and wiped from memory when the record goes.

### 3.3 `POST /discover/v1/pair/cancel`

Body `{"id","secret"}`: the app gave up; the PC prompt closes. `200 {"state":"cancelled"}` or
`404 {"error":"unknown"}`.

## 4. Known phones reconnect without the prompt

A phone that registered for notifications (`POST /r/<token>/push/device`), or recorded its key on
its own (`POST /r/<token>/known-device`, 4.5), gave the hub its
`p256dh`: the public half of a P-256 key pair it generated (Android: Keystore `PURPOSE_AGREE_KEY`
on API 31+, software key in EncryptedSharedPreferences below; iOS: `P256.KeyAgreement` in the
Keychain). That key is an **ECDH key** - on Android 12+ it cannot sign - so possession is proved by
key agreement against a fresh hub key instead of a signature.

The hub keeps every registered `p256dh` (with the app's `label`) in its own list,
`settings.json` -> `known_devices`. The list **survives a "new link"** (that is when a phone needs
it) and is pruned when:

- the app unpairs (`DELETE /r/<token>/push/device`) or removes the key (`DELETE /r/<token>/known-device`),
- the device is removed on the hub page (`DELETE /hub/apppush?id=`),
- the owner forgets it: tray "Phone pairing on this network > Forget phones that reconnect by
  themselves", `POST /hub/discover/forget {"key"}` / `{"all":true}`, or answers **No** to the new
  tray question after "New phone link" ("Should the phones that were already paired be able to
  reconnect ...? Choose No if a phone was lost, stolen or given away"), or `POST /hub/newlink?forget_known=1`.

On first start with this feature the list is seeded from the devices already registered.

Forgetting alone does not lock a phone out: a phone that still holds a working link re-registers
(`/push/device` or `/known-device`) on its next cold launch and becomes known again. To lock a phone out, forget the
known phones **and** make a new link (the tray asks about known phones *before* replacing the link,
and `?forget_known=1` forgets before rotating, so no known phone can reconnect in between). The hub
page's own "New link" button does not ask this question (it keeps known phones); use the tray or
the route. When a re-registration replaces a row's `p256dh`, the old key is forgotten.

Turning "Allow pairing requests" off also turns reconnect off (both use the pairing routes).
A hub from an older build rewrites `settings.json` without these keys: both switches come back on
and the list is re-seeded from the registered devices.

### 4.1 `POST /discover/v1/pair/challenge`

Body `{}`. Answer `200 {"nonce":"<32 bytes>","hub_key":"<65-byte uncompressed P-256 point>","expires_in":60}`
or `403 {"error":"reconnect_off"}`. Each challenge has its own ephemeral hub key, is **single use**
and lives 60 s; at most 16 are outstanding (the oldest is dropped).

### 4.2 The proof

```
Z     = ECDH(device private key, hub_key)                 32-byte x coordinate
K     = HKDF-SHA256(salt = nonce bytes (32), ikm = Z,
                    info = "edgeslicer-hub-reconnect-v1", L = 32)
M     = "edgeslicer-hub-reconnect-v1" 0x00 nonce 0x00 secret 0x00 key 0x00 hub_key 0x00 hubid
        (nonce, key, hub_key as the base64url strings exchanged; secret as sent; hubid 16 hex)
proof = base64url(HMAC-SHA256(K, M))
```

iOS: `privateKey.sharedSecretFromKeyAgreement(with: hubKey).hkdfDerivedSymmetricKey(using:
SHA256.self, salt: nonce, sharedInfo: Data("edgeslicer-hub-reconnect-v1".utf8),
outputByteCount: 32)`, then `HMAC<SHA256>`. Android: `KeyAgreement.getInstance("ECDH")` with the
Keystore key, then HKDF / HMAC in software. Reference implementation:
`HubPairing::reconnect_proof()`.

Then send `POST /discover/v1/pair` with `"known": {"key": "<p256dh>", "nonce": "...", "proof": "..."}`
and the same `secret` the proof covers. `hubid` is the hub's (from TXT `id` or `/discover/v1/id`).

### 4.3 What the hub does

1. The nonce is consumed first, whatever happens next (no retry, no replay).
2. Setting "Reconnect known phones automatically" off, nonce unknown / used / expired, key not in
   `known_devices`, or proof not matching (constant-time compare) -> the request is handled exactly
   like 3.1: **the owner's prompt**. The 202 says `"auto": false`.
3. Verified -> the request is created already approved (`"auto": true`), not blocked by another
   pending prompt, and the PC shows a tray notice "**<label> reconnected** to this hub over the
   local network" (the label the phone registered with, never the name in this request). The log
   says the same without any secret. The LAN-only rule and the rate limits apply as for every request.

### 4.4 Known-answer vector

Shared with the app (aceRage/EdgeSlicerApp#83) and checked by the Catch2 case "hub reconnect:
known-answer vector shared with the app" in `tests/slic3rutils/hub_pairing_tests.cpp`. Every value
is made up for the test; none of them is a real key, nonce or secret.

| Field | Value |
|---|---|
| device private scalar (hex) | `0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20` |
| hub ephemeral private scalar (hex) | `2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40` |
| `key` (device p256dh) | `BFFcPW6545a5BNP-yn9U_c0MwemXvzddylFa0KbDtANfRTa-OlDzGPv5pUdZAqIhUCvvDVfgjFOyzApW8X2fk1Q` |
| `hub_key` | `BB8UAUa_sbJR-E9N2-DUzc_Xev2YSpUg41eUAh-DErue7JlaCLH6dwTfPcwLUKlmUmP7dxH5X5-KRJxQluR8iSs` |
| `nonce` (bytes 0x41..0x60) | `QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVpbXF1eX2A` |
| `secret` (bytes 0xa0..0xbf) | `oKGio6SlpqeoqaqrrK2ur7CxsrO0tba3uLm6u7y9vr8` |
| `hubid` | `0123456789abcdef` |
| Z (hex) | `4fe243908f378aa1c2a69538822e6ed908c3225d8692575507c649901245150a` |
| `proof` | `LmbKixwEBl164as0ZnMH_6RvU2y3M6K1g05nxAdrAaw` |

Z is the same from both sides: ECDH(device private, `hub_key`) and ECDH(hub private, `key`).

### 4.5 `POST` / `DELETE /r/<token>/known-device` - the key without a push registration

`/push/device` needs an APNs or FCM token, so a phone without one (a build without Firebase, a
phone where push registration failed) never gave the hub its key and always got the prompt
(`reconnect check: unknown_device` in hub.log). This route records the same key on its own. The
app should call it after every pairing (QR, LAN approval or reconnect) and on cold launch, whether
or not push works. It is behind the normal `/r/<token>/` gate (wrong or old token: the same 404 or
replaced-link page as every phone route; LAN callers need phone access on) and the pair features
list carries `"known_device"`. `Content-Type: application/json`, body at most 4 KB. Push rows are
not touched, and `/push/device` keeps recording the key as before.

Record or refresh:

```
POST /r/<token>/known-device
{"key": "<p256dh, base64url, 65-byte uncompressed P-256 point>", "label": "Pixel 9", "app_version": "1.4.0 (812)"}

200 {"ok": true, "known": true, "label": "Pixel 9"}
```

- `key` is required and must be a point on P-256 (`0x04 || X || Y`, base64url; padding tolerated
  but send it unpadded and byte-for-byte the same as `known.key` in 4.2, because the hub compares
  the strings).
- `label` is optional. It is cleaned like a prompt's device name (controls and invisible
  characters dropped, spaces collapsed, at most 40 characters); the answer gives the stored form.
  Sent again with the same key, it replaces the label; left out, the stored label stays (a first
  record without one is "Unknown device").
- `app_version` is optional, filtered to `A-Z a-z 0-9 . _ + - ( )` and space (32 characters), and
  only logged, never stored.
- Idempotent: the same key updates the label and the last-seen time and never adds a second row.
  At 64 known phones the least recently seen one is dropped (it gets the prompt next time).

Remove:

```
DELETE /r/<token>/known-device
{"key": "<p256dh>"}

200 {"ok": true}
```

The answer is the same whether the key was there or not. Only that key is removed; a push row with
the same key stays (and its next `/push/device` re-registration records the key again).

Errors (both methods): `400 {"error": "bad_json"}` (not a JSON object), `400 {"error": "bad_key"}`
(missing, not base64url, not 65 bytes starting `0x04`, or not on the curve), `413` (body too large),
`415` (not JSON). The log names the label and app version, never the key.

## 5. Settings and the control plane (loopback, `X-Hub-Secret`)

`settings.json`: `lan_pairing` (default true), `reconnect_known` (default true), `known_devices`
(`[{key,label,added,seen}]`, public keys only). Tray menu: "Phone pairing on this network" with the
two switches and the forget item. `/hub/info` carries `lan_pairing`, `reconnect_known`,
`known_devices` (count) and `lan_announced`.

| Route | Body | |
|---|---|---|
| `GET /hub/discover` | | `{lan_pairing, reconnect_known, announcing, service_type, pending:{id,device,ip,code,expires_in}|null, known_devices:[...]}` |
| `POST /hub/discover` | `{"lan_pairing":bool,"reconnect_known":bool}` | either or both |
| `POST /hub/discover/decide` | `{"id","allow":bool}` | same as the prompt's buttons |
| `POST /hub/discover/forget` | `{"key"}` or `{"all":true}` | stop phones reconnecting by themselves |
| `POST /hub/newlink?forget_known=1` | | new link and forget every known phone |

`/pair`'s `features` includes `lan_discovery`.

## 6. Security notes

- Nothing unauthenticated returns the token except `pair/status` after the owner's Allow (or a
  verified known-phone proof), and only to the holder of that request's secret, once.
- A LAN attacker who can read traffic already sees the token: every `/r/<token>/` URL travels in
  clear HTTP on the LAN. This protocol does not weaken that; the confirmation code stops the owner
  approving somebody else's request by mistake, and the one-prompt rule plus rate limits keep a
  LAN neighbour from spamming the PC.
- A host on the LAN can relay a known phone's reconnect to the real hub (it learns the request
  secret from the phone) and so obtain the current token - but only while that phone is actively
  reconnecting to it, and only what the phone itself would receive. Apps should match `id`/`inst`
  before reconnecting, and the owner should answer **No** to "reconnect by themselves" when a
  new link is made because a phone was lost.
- Known-device keys are public keys; nothing secret is stored for them.
