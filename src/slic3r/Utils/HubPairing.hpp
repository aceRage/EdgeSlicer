#pragma once

// LAN discovery and pairing for the companion app (docs/hub_lan_discovery.md).
//
// Two halves, both pure so slic3rutils_tests can drive them with no socket, no clock and no GUI:
//
//   * what the hub announces over mDNS / DNS-SD (the service type, the instance name and the TXT
//     record). Nothing in it grants access: the builders do not even take the phone token.
//   * the pairing request state machine behind POST /discover/v1/pair*: an app on the LAN asks,
//     the owner approves on the PC (matching a short code shown on both screens), and only then
//     does the app's poll - authenticated by the secret it chose - receive the phone link.
//
// RemoteHub.cpp owns the HTTP side and the prompt; HubAnnounce.cpp owns the OS registration.

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {
namespace HubPairing {

// ---- the protocol's fixed names ----
constexpr int         PROTOCOL_VERSION = 1;
constexpr const char* SERVICE_TYPE     = "_edgeslicer-hub._tcp"; // DNS-SD service type (RFC 6763: <= 15 chars after '_')
constexpr const char* ROUTE_PREFIX     = "/discover/v1/";        // every unauthenticated LAN route lives under this

// ---- mDNS / DNS-SD announcement ----

// The facts the announcement is built from. There is deliberately no token field: whatever is put
// here is readable by anybody on the network.
struct AnnounceInfo
{
    std::string hubid;        // RemoteHub's durable relay identity (16 hex, from the Ed25519 public key)
    std::string hub_instance; // the uuid /pair and /summary already carry (what the app stores today)
    std::string name;         // the hub's display name ("EdgeSlicer on DESKTOP-1")
    std::string version;      // SLIC3R_VERSION
    bool        pairing { true }; // LAN pairing requests accepted (the hub setting)
};

// The TXT record as ordered key/value pairs: id, inst, name, ver, proto, pair. Values are clipped
// so each "key=value" string stays within 255 bytes (RFC 6763 6.1); a name is clipped on a UTF-8
// boundary.
std::vector<std::pair<std::string, std::string>> txt_entries(const AnnounceInfo& info);
// The same as DNS wire format (each "key=value" prefixed by its length byte), what dns_sd wants.
std::string txt_record_wire(const std::vector<std::pair<std::string, std::string>>& entries);
// The DNS-SD instance label: the display name, control characters dropped, clipped to 63 bytes on
// a UTF-8 boundary. Never empty ("EdgeSlicer hub").
std::string instance_label(const std::string& name);
// Whether the hub's announcement tick (re)starts the OS registration: it wants one (`wanted`: phone
// access and LAN pairing on, a port and an address) and either it changed since the last start or
// the last start failed. The retry matters on macOS: the registration is refused (NoAuth) until the
// person allows Local Network access, and nothing else changes when they do.
bool announce_due(bool wanted, bool changed, bool active);

// ---- who may use the pairing routes ----

enum class OriginVerdict {
    Ok,         // a LAN peer, phone access on, pairing allowed
    NotLan,     // loopback (Tailscale Serve, the relay, a tunnel), a relayed stream, or not a private address
    PhoneOff,   // phone access is off: the LAN listener is not even meant to be reachable
    PairingOff  // the owner turned LAN pairing requests off
};
// `peer_loopback`: the TCP peer is 127.0.0.0/8. Every way the hub is reached from outside the LAN
// (Tailscale Serve, phase 1's relay, a tunnel somebody runs) arrives as a loopback peer on the main
// listener, so a loopback peer is never "the LAN" here, whatever headers it carries.
// `peer_private`: the peer is RFC 1918 or link-local (the main listener drops everything else).
// `via_relay`: Request::via_relay. `through_serve`: Serve's marks were seen (forwarded / funnel /
// a login), only possible from loopback.
OriginVerdict check_origin(bool peer_loopback, bool peer_private, bool via_relay, bool through_serve, bool phone_on,
                           bool pairing_enabled);
const char*   origin_error(OriginVerdict v); // "not_lan", "phone_off", "pairing_off" ("" for Ok)

// ---- request fields ----

// The device name as a person will read it on the PC: invalid UTF-8 dropped, control characters,
// bidi overrides / isolates, zero-width and line / paragraph separators removed, runs of white space
// collapsed, trimmed, at most 40 code points. "" becomes "Unknown device".
std::string sanitize_device_name(const std::string& raw);
// The app's request secret: 32..128 characters of base64url (A-Z a-z 0-9 - _), i.e. at least
// 192 bits when the app follows the doc (32 random bytes, base64url).
bool valid_secret(const std::string& s);
// The request id the hub hands out: 32 lower-case hex characters.
bool valid_request_id(const std::string& s);
// Constant-time compare (no early exit); empty never matches.
bool ct_equal(const std::string& a, const std::string& b);
// "482913" -> "482 913" (what the PC prompt shows); anything else is returned unchanged.
std::string spaced_code(const std::string& code);

// ---- the request state machine ----

struct Limits
{
    long long prompt_timeout_ms { 120 * 1000 }; // a pending request is denied after this
    long long result_keep_ms { 60 * 1000 };     // a decided request waits this long for its poll
    int       per_ip_max { 5 };                 // requests per address per window
    long long per_ip_window_ms { 10 * 60 * 1000 };
    int       global_max { 20 };                // requests from everybody per window
    long long global_window_ms { 10 * 60 * 1000 };
    size_t    max_tracked_ips { 256 };          // the per-address table never grows past this
};

enum class State { Pending, Approved, Denied, Expired, Cancelled };
const char* state_name(State s); // "pending", "approved", "denied", "expired", "cancelled"

enum class CreateOutcome {
    Created,
    Invalid,     // bad secret (the device name is sanitised, never refused)
    Busy,        // another request is waiting for the owner (one prompt at a time)
    RateLimited  // too many requests from this address, or from everybody
};

struct CreateResult
{
    CreateOutcome outcome { CreateOutcome::Invalid };
    std::string   id;                  // Created only
    std::string   code;                // Created only: 6 digits, shown on both screens
    std::string   device;              // Created only: the sanitised name the prompt shows
    long long     expires_in_ms { 0 }; // Created only
    long long     retry_after_ms { 0 }; // Busy / RateLimited
};

// What the PC prompt shows for the one pending request.
struct PendingView
{
    std::string id, device, ip, code;
    long long   expires_at_ms { 0 };
};

enum class PollOutcome { Unknown, Pending, Approved, Denied, Expired, Cancelled };
struct PollResult
{
    PollOutcome outcome { PollOutcome::Unknown };
    long long   expires_in_ms { 0 }; // Pending only
};

// Thread-unsafe on purpose: RemoteHub keeps one behind its own mutex.
class Requests
{
public:
    // `random_bytes(n)` must return n bytes from a CSPRNG (tests pass a fixed sequence).
    using RandomBytes = std::function<std::string(size_t)>;
    explicit Requests(RandomBytes random_bytes, Limits limits = {});

    // A new request from `ip`. Order: secret checked, then the rate limits (every well-formed
    // attempt counts, so hammering while busy is limited too), then one-pending.
    // `auto_approved`: a known device proved itself (verify_reconnect returned Approved). The
    // request is born Approved, needs no prompt and so is not refused as Busy; the secret check and
    // the rate limits apply exactly as for any other request.
    CreateResult create(const std::string& ip, const std::string& device_raw, const std::string& secret, long long now_ms,
                        bool auto_approved = false);

    // The app's poll. Unknown for an unknown id AND for a wrong secret (the same answer, so neither
    // can be told apart). A decided request is answered once and then forgotten: Approved, Denied,
    // Expired and Cancelled are each delivered to the first correct poll, after which the id is
    // Unknown. Nothing about a request is ever written to disk.
    PollResult poll(const std::string& id, const std::string& secret, long long now_ms);

    // The owner's answer from the PC prompt. False when the request is no longer pending (timed out,
    // cancelled, already decided) - the prompt then simply closes.
    bool decide(const std::string& id, bool allow, long long now_ms);

    // The app gave up (its own Cancel). Same authentication as poll(); false if unknown / wrong.
    bool cancel(const std::string& id, const std::string& secret, long long now_ms);

    // Housekeeping, also run at the start of every call above: a pending request past its timeout
    // becomes Expired (returned here so its prompt can be closed), decided ones nobody polled are
    // dropped after result_keep_ms, and old rate-limit stamps go.
    std::vector<std::string> expire(long long now_ms);

    // The one pending request, if any (id empty otherwise).
    PendingView pending() const;
    size_t      size() const { return m_records.size(); } // for the tests: nothing lingers

private:
    struct Record
    {
        std::string id, secret, device, ip, code;
        State       state { State::Pending };
        long long   created_ms { 0 }, expires_ms { 0 }, decided_ms { 0 };
    };
    std::string random_hex(size_t bytes);
    std::string random_code();
    void        wipe(Record& r);
    Record*     find(const std::string& id, const std::string& secret);

    RandomBytes                                m_random;
    Limits                                     m_limits;
    std::vector<Record>                        m_records;
    std::map<std::string, std::vector<long long>> m_per_ip;
    std::vector<long long>                     m_global;
};

// ---- reconnecting a known phone without the prompt ----
//
// A phone that registered for notifications (POST /r/<token>/push/device) gave the hub the public
// half of its P-256 key pair (`p256dh`). That key is an ECDH key - on Android 12+ it lives in the
// Keystore with PURPOSE_AGREE_KEY only and cannot sign - so possession is proved with a key
// agreement instead of a signature:
//
//   1. the hub issues a challenge: a 32-byte nonce and a fresh ephemeral P-256 key (single use,
//      RECONNECT_NONCE_TTL_MS);
//   2. the app computes Z = ECDH(device private key, hub ephemeral public key),
//      K = HKDF-SHA256(salt = nonce bytes, ikm = Z, info = RECONNECT_CONTEXT, 32 bytes) and
//      proof = HMAC-SHA256(K, reconnect_message(...)), base64url without padding;
//   3. the hub computes the same Z from its ephemeral private key and the registered public key.
// Only the holder of the registered private key can produce the proof, and only for this nonce,
// this request secret and this hub.

constexpr const char* RECONNECT_CONTEXT       = "edgeslicer-hub-reconnect-v1";
constexpr long long   RECONNECT_NONCE_TTL_MS  = 60 * 1000;
constexpr size_t      RECONNECT_MAX_CHALLENGES = 16; // outstanding; the oldest goes first
constexpr size_t      MAX_KNOWN_DEVICES        = 64;

// base64url without padding (RFC 4648 section 5), what every binary field of this protocol uses.
std::string b64url_encode(const std::string& bytes);
bool        b64url_decode(const std::string& text, std::string& bytes); // false on any non-alphabet char

// The exact bytes the proof's HMAC covers:
//   RECONNECT_CONTEXT 0x00 nonce_b64u 0x00 secret 0x00 device_key_b64u 0x00 hub_key_b64u 0x00 hubid
std::string reconnect_message(const std::string& nonce_b64u, const std::string& secret, const std::string& device_key_b64u,
                              const std::string& hub_key_b64u, const std::string& hubid);

// P-256 helpers (OpenSSL). Private keys are 32-byte scalars, public keys 65-byte uncompressed points.
bool p256_generate(std::string& private32, std::string& public65);
bool p256_ecdh(const std::string& private32, const std::string& peer_public65, std::string& shared32);

// The app's side of step 2, as a reference implementation (the tests use it; so can a test client).
// "" if a key is malformed.
std::string reconnect_proof(const std::string& device_private32, const std::string& hub_key_b64u, const std::string& nonce_b64u,
                            const std::string& secret, const std::string& device_key_b64u, const std::string& hubid);

// Outstanding challenges. Thread-unsafe like Requests.
class Challenges
{
public:
    struct Issued
    {
        std::string nonce;   // base64url of 32 bytes
        std::string hub_key; // base64url of the 65-byte ephemeral public point
        long long   expires_in_ms { 0 };
    };
    explicit Challenges(Requests::RandomBytes random_bytes) : m_random(std::move(random_bytes)) {}
    // Empty nonce if key generation failed.
    Issued issue(long long now_ms);
    // Takes the challenge out (single use, whatever happens next). False when unknown, already used
    // or expired. `private32` / `hub_key_b64u` receive the ephemeral key it was issued with.
    bool   consume(const std::string& nonce, long long now_ms, std::string& private32, std::string& hub_key_b64u);
    size_t size() const { return m_items.size(); }

private:
    struct Item
    {
        std::string nonce, private32, hub_key;
        long long   expires_ms { 0 };
    };
    Requests::RandomBytes m_random;
    std::vector<Item>     m_items;
};

// The phones this hub has seen register (their p256dh and label). Kept across a "new link" on
// purpose - that is when a phone needs to reconnect - and dropped when the device is removed
// (DELETE /push/device, the hub page's remove) or forgotten on the PC.
class KnownDevices
{
public:
    struct Entry
    {
        std::string key;   // p256dh, base64url
        std::string label; // what the app called itself when it registered
        long long   added_ms { 0 }, seen_ms { 0 };
    };
    // A well-formed key only (base64url of a 65-byte point starting 0x04). At MAX_KNOWN_DEVICES the
    // least recently seen entry goes.
    bool        remember(const std::string& key, const std::string& label, long long now_ms);
    bool        forget(const std::string& key);
    void        forget_all() { m_entries.clear(); }
    const Entry* find(const std::string& key) const;
    void        touch(const std::string& key, long long now_ms);
    const std::vector<Entry>& entries() const { return m_entries; }

private:
    std::vector<Entry> m_entries;
};
bool valid_device_key(const std::string& key_b64u);

enum class ReconnectVerdict {
    Approved,      // a known device, proof verified: no prompt
    NotRequested,  // no `known` object in the request: the prompt as usual
    SettingOff,    // "Reconnect known phones automatically" is off
    BadChallenge,  // nonce unknown, already used (replay) or expired
    UnknownDevice, // the key is not one this hub knows (never registered, removed or forgotten)
    BadProof       // the proof does not verify
};
const char* reconnect_verdict_name(ReconnectVerdict v);

// Decides one request's `known` object. The nonce is consumed before anything else is looked at,
// so a failed attempt can never be retried with the same challenge. Every outcome but Approved
// falls back to the owner's prompt.
ReconnectVerdict verify_reconnect(Challenges& challenges, const KnownDevices& known, bool setting_on, bool requested,
                                  const std::string& device_key_b64u, const std::string& nonce_b64u, const std::string& proof_b64u,
                                  const std::string& secret, const std::string& hubid, long long now_ms);

// ---- POST / DELETE /r/<token>/known-device (docs/hub_lan_discovery.md 4.5) ----
// The app records its reconnect key directly, so a phone that never registers for push (no APNs
// or FCM token, such as a build without Firebase) can still reconnect without the prompt. The
// caller has already passed the token gate and holds the lock that guards `known`.
//   POST   {"key": p256dh, "label": "Pixel 8", "app_version": "1.4.0"} -> remember or refresh
//   DELETE {"key": p256dh}                                            -> forget (same answer either way)
struct KnownDeviceReply
{
    int         status { 400 };
    std::string body;               // the JSON answer
    bool        changed { false };  // the list changed: save the settings
    bool        existed { false };  // POST: refreshed an entry that was there; DELETE: removed one
    std::string label;              // POST: the label stored (cleaned)
    std::string app_version;        // cleaned, for the log only (never stored)
};
KnownDeviceReply known_device_route(KnownDevices& known, bool remove, const std::string& body, long long now_ms);

// The /r/<token>/... gate: the token is pulled out of the path and compared in constant time.
// Ok fills `rest` (the path after the token, possibly empty). The LAN needs phone access on; a
// loopback peer (the PC itself, Tailscale Serve, the relay) always passes. ReplacedLink: one of
// the links this hub replaced, which gets a page saying so. Anything else is a plain 404.
enum class PhoneGate { Ok, ReplacedLink, NotFound };
PhoneGate phone_route_gate(const std::string& path, const std::string& token, const std::vector<std::string>& old_tokens,
                           bool phone_on, bool peer_loopback, std::string& rest);

} // namespace HubPairing
} // namespace Slic3r
