// The "known phone reconnects without the prompt" half of HubPairing.hpp: base64url, the P-256
// key agreement the proof rests on, the single-use challenges and the known-device list.
#include "HubPairing.hpp"

#include <algorithm>
#include <cstring>

#include <nlohmann/json.hpp>

#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/ecdh.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/obj_mac.h>

namespace Slic3r {
namespace HubPairing {

std::string b64url_encode(const std::string& bytes)
{
    static const char* a = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string        out;
    size_t             i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = ((unsigned) (unsigned char) bytes[i] << 16) | ((unsigned) (unsigned char) bytes[i + 1] << 8) |
                           (unsigned char) bytes[i + 2];
        out += a[(v >> 18) & 63]; out += a[(v >> 12) & 63]; out += a[(v >> 6) & 63]; out += a[v & 63];
    }
    if (bytes.size() - i == 1) {
        const unsigned v = (unsigned) (unsigned char) bytes[i] << 16;
        out += a[(v >> 18) & 63]; out += a[(v >> 12) & 63];
    } else if (bytes.size() - i == 2) {
        const unsigned v = ((unsigned) (unsigned char) bytes[i] << 16) | ((unsigned) (unsigned char) bytes[i + 1] << 8);
        out += a[(v >> 18) & 63]; out += a[(v >> 12) & 63]; out += a[(v >> 6) & 63];
    }
    return out;
}

bool b64url_decode(const std::string& text, std::string& bytes)
{
    bytes.clear();
    std::string t = text;
    while (!t.empty() && t.back() == '=') t.pop_back(); // tolerate padding
    if (t.size() % 4 == 1) return false;
    unsigned acc  = 0;
    int      bits = 0;
    for (char c : t) {
        int v;
        if (c >= 'A' && c <= 'Z') v = c - 'A';
        else if (c >= 'a' && c <= 'z') v = c - 'a' + 26;
        else if (c >= '0' && c <= '9') v = c - '0' + 52;
        else if (c == '-') v = 62;
        else if (c == '_') v = 63;
        else return false;
        acc = ((acc << 6) | (unsigned) v) & 0xFFFFFF;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes += (char) ((acc >> bits) & 0xFF);
        }
    }
    return true;
}

std::string reconnect_message(const std::string& nonce_b64u, const std::string& secret, const std::string& device_key_b64u,
                              const std::string& hub_key_b64u, const std::string& hubid)
{
    std::string m = RECONNECT_CONTEXT;
    for (const std::string* part : { &nonce_b64u, &secret, &device_key_b64u, &hub_key_b64u, &hubid }) {
        m += '\0';
        m += *part;
    }
    return m;
}

namespace {

struct EcKey
{
    EC_KEY* k { nullptr };
    EcKey() = default;
    EcKey(const EcKey&) = delete;
    EcKey& operator=(const EcKey&) = delete;
    ~EcKey() { if (k) EC_KEY_free(k); }
};

bool ec_from_private(const std::string& scalar, EcKey& out)
{
    if (scalar.size() != 32) return false;
    out.k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!out.k) return false;
    BIGNUM* d = BN_bin2bn((const unsigned char*) scalar.data(), 32, nullptr);
    if (!d) return false;
    bool ok = EC_KEY_set_private_key(out.k, d) == 1;
    if (ok) {
        const EC_GROUP* g   = EC_KEY_get0_group(out.k);
        EC_POINT*       pub = EC_POINT_new(g);
        BN_CTX*         ctx = BN_CTX_new();
        ok = pub && ctx && EC_POINT_mul(g, pub, d, nullptr, nullptr, ctx) == 1 && EC_KEY_set_public_key(out.k, pub) == 1;
        if (pub) EC_POINT_free(pub);
        if (ctx) BN_CTX_free(ctx);
    }
    BN_clear_free(d);
    return ok;
}

bool ec_from_public(const std::string& point, EcKey& out)
{
    if (point.size() != 65 || (unsigned char) point[0] != 0x04) return false;
    out.k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!out.k) return false;
    const EC_GROUP* g   = EC_KEY_get0_group(out.k);
    EC_POINT*       p   = EC_POINT_new(g);
    BN_CTX*         ctx = BN_CTX_new();
    // oct2point refuses a point that is not on the curve; check_key catches the rest.
    bool ok = p && ctx && EC_POINT_oct2point(g, p, (const unsigned char*) point.data(), point.size(), ctx) == 1 &&
              EC_KEY_set_public_key(out.k, p) == 1 && EC_KEY_check_key(out.k) == 1;
    if (p) EC_POINT_free(p);
    if (ctx) BN_CTX_free(ctx);
    return ok;
}

std::string hmac_sha256(const std::string& key, const std::string& data)
{
    unsigned char out[32];
    unsigned int  len = 0;
    HMAC(EVP_sha256(), key.empty() ? (const void*) "" : (const void*) key.data(), (int) key.size(),
         data.empty() ? (const unsigned char*) "" : (const unsigned char*) data.data(), data.size(), out, &len);
    return std::string((const char*) out, len);
}

// RFC 5869 HKDF-SHA256 with L = 32: one expand block.
std::string hkdf32(const std::string& salt, const std::string& ikm, const std::string& info)
{
    const std::string prk = hmac_sha256(salt, ikm);
    return hmac_sha256(prk, info + std::string(1, '\x01'));
}

void zero(std::string& s) { std::fill(s.begin(), s.end(), '\0'); }

} // namespace

bool p256_generate(std::string& private32, std::string& public65)
{
    EcKey key;
    key.k = EC_KEY_new_by_curve_name(NID_X9_62_prime256v1);
    if (!key.k || EC_KEY_generate_key(key.k) != 1) return false;
    const BIGNUM* d = EC_KEY_get0_private_key(key.k);
    unsigned char priv[32];
    if (!d || BN_bn2binpad(d, priv, 32) != 32) return false;
    const EC_GROUP* g   = EC_KEY_get0_group(key.k);
    const EC_POINT* p   = EC_KEY_get0_public_key(key.k);
    unsigned char   pub[65];
    BN_CTX*         ctx = BN_CTX_new();
    const size_t    n   = (g && p) ? EC_POINT_point2oct(g, p, POINT_CONVERSION_UNCOMPRESSED, pub, sizeof(pub), ctx) : 0;
    if (ctx) BN_CTX_free(ctx);
    if (n != 65) { std::memset(priv, 0, sizeof(priv)); return false; }
    private32.assign((const char*) priv, 32);
    public65.assign((const char*) pub, 65);
    std::memset(priv, 0, sizeof(priv));
    return true;
}

bool p256_ecdh(const std::string& private32, const std::string& peer_public65, std::string& shared32)
{
    EcKey ours, theirs;
    if (!ec_from_private(private32, ours) || !ec_from_public(peer_public65, theirs)) return false;
    unsigned char z[32];
    const int     n = ECDH_compute_key(z, sizeof(z), EC_KEY_get0_public_key(theirs.k), ours.k, nullptr);
    if (n != 32) return false;
    shared32.assign((const char*) z, 32);
    std::memset(z, 0, sizeof(z));
    return true;
}

std::string reconnect_proof(const std::string& device_private32, const std::string& hub_key_b64u, const std::string& nonce_b64u,
                            const std::string& secret, const std::string& device_key_b64u, const std::string& hubid)
{
    std::string hub_pub, nonce, z;
    if (!b64url_decode(hub_key_b64u, hub_pub) || !b64url_decode(nonce_b64u, nonce) || nonce.size() != 32) return std::string();
    if (!p256_ecdh(device_private32, hub_pub, z)) return std::string();
    std::string       k     = hkdf32(nonce, z, RECONNECT_CONTEXT);
    const std::string proof = b64url_encode(hmac_sha256(k, reconnect_message(nonce_b64u, secret, device_key_b64u, hub_key_b64u, hubid)));
    zero(z);
    zero(k);
    return proof;
}

// ------------------------------------------------------------ challenges ----

Challenges::Issued Challenges::issue(long long now_ms)
{
    m_items.erase(std::remove_if(m_items.begin(), m_items.end(), [now_ms](const Item& i) { return now_ms >= i.expires_ms; }),
                  m_items.end());
    while (m_items.size() >= RECONNECT_MAX_CHALLENGES) {
        zero(m_items.front().private32);
        m_items.erase(m_items.begin());
    }
    Issued      out;
    Item        it;
    std::string pub;
    if (!p256_generate(it.private32, pub)) return out;
    std::string nonce = m_random(32);
    if (nonce.size() != 32) return out;
    it.nonce      = b64url_encode(nonce);
    it.hub_key    = b64url_encode(pub);
    it.expires_ms = now_ms + RECONNECT_NONCE_TTL_MS;
    m_items.push_back(it);
    zero(it.private32);
    out.nonce         = it.nonce;
    out.hub_key       = it.hub_key;
    out.expires_in_ms = RECONNECT_NONCE_TTL_MS;
    return out;
}

bool Challenges::consume(const std::string& nonce, long long now_ms, std::string& private32, std::string& hub_key_b64u)
{
    private32.clear();
    hub_key_b64u.clear();
    if (nonce.empty()) return false;
    for (auto it = m_items.begin(); it != m_items.end(); ++it)
        if (ct_equal(it->nonce, nonce)) {
            const bool fresh = now_ms < it->expires_ms;
            if (fresh) {
                private32    = it->private32;
                hub_key_b64u = it->hub_key;
            }
            zero(it->private32);
            m_items.erase(it); // single use: gone whatever happens next
            return fresh;
        }
    return false;
}

// --------------------------------------------------------- known devices ----

bool valid_device_key(const std::string& key_b64u)
{
    std::string raw;
    if (!(key_b64u.size() <= 100 && b64url_decode(key_b64u, raw) && raw.size() == 65 && (unsigned char) raw[0] == 0x04)) return false;
    EcKey k; // and a point on P-256, not just 65 bytes that look like one
    return ec_from_public(raw, k);
}

bool KnownDevices::remember(const std::string& key, const std::string& label, long long now_ms)
{
    if (!valid_device_key(key)) return false;
    for (Entry& e : m_entries)
        if (e.key == key) {
            e.label   = label;
            e.seen_ms = now_ms;
            return true;
        }
    if (m_entries.size() >= MAX_KNOWN_DEVICES) {
        auto oldest = std::min_element(m_entries.begin(), m_entries.end(),
                                       [](const Entry& a, const Entry& b) { return a.seen_ms < b.seen_ms; });
        m_entries.erase(oldest);
    }
    Entry e;
    e.key      = key;
    e.label    = label;
    e.added_ms = now_ms;
    e.seen_ms  = now_ms;
    m_entries.push_back(e);
    return true;
}

bool KnownDevices::forget(const std::string& key)
{
    for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
        if (it->key == key) {
            m_entries.erase(it);
            return true;
        }
    return false;
}

const KnownDevices::Entry* KnownDevices::find(const std::string& key) const
{
    for (const Entry& e : m_entries)
        if (e.key == key) return &e;
    return nullptr;
}

void KnownDevices::touch(const std::string& key, long long now_ms)
{
    for (Entry& e : m_entries)
        if (e.key == key) e.seen_ms = now_ms;
}

const char* reconnect_verdict_name(ReconnectVerdict v)
{
    switch (v) {
    case ReconnectVerdict::Approved: return "approved";
    case ReconnectVerdict::NotRequested: return "not_requested";
    case ReconnectVerdict::SettingOff: return "setting_off";
    case ReconnectVerdict::BadChallenge: return "bad_challenge";
    case ReconnectVerdict::UnknownDevice: return "unknown_device";
    case ReconnectVerdict::BadProof: return "bad_proof";
    }
    return "unknown";
}

ReconnectVerdict verify_reconnect(Challenges& challenges, const KnownDevices& known, bool setting_on, bool requested,
                                  const std::string& device_key_b64u, const std::string& nonce_b64u, const std::string& proof_b64u,
                                  const std::string& secret, const std::string& hubid, long long now_ms)
{
    if (!requested) return ReconnectVerdict::NotRequested;
    // The challenge is spent first, whatever the rest says: a failed attempt cannot be retried
    // with the same nonce.
    std::string eph_private, hub_key;
    const bool  challenge_ok = challenges.consume(nonce_b64u, now_ms, eph_private, hub_key);
    if (!setting_on) { zero(eph_private); return ReconnectVerdict::SettingOff; }
    if (!challenge_ok) return ReconnectVerdict::BadChallenge;
    if (!valid_device_key(device_key_b64u) || !known.find(device_key_b64u)) { zero(eph_private); return ReconnectVerdict::UnknownDevice; }
    std::string device_pub, nonce, z;
    const bool  ok = b64url_decode(device_key_b64u, device_pub) && b64url_decode(nonce_b64u, nonce) && nonce.size() == 32 &&
                    p256_ecdh(eph_private, device_pub, z);
    zero(eph_private);
    if (!ok) return ReconnectVerdict::BadProof;
    std::string       k        = hkdf32(nonce, z, RECONNECT_CONTEXT);
    const std::string expected = b64url_encode(hmac_sha256(k, reconnect_message(nonce_b64u, secret, device_key_b64u, hub_key, hubid)));
    zero(z);
    zero(k);
    return ct_equal(expected, proof_b64u) ? ReconnectVerdict::Approved : ReconnectVerdict::BadProof;
}

// ------------------------------------------------- /r/<token>/known-device ----

namespace {

// "1.4.0 (812)" and the like: letters, digits and . _ + - ( ) and spaces, at most 32 characters.
std::string clean_app_version(const std::string& raw)
{
    std::string out;
    for (char c : raw.substr(0, std::min<size_t>(raw.size(), 64))) {
        if (out.size() >= 32) break;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || std::strchr("._+-() ", c)) out += c;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string error_body(const char* code)
{
    nlohmann::json j;
    j["error"] = code;
    return j.dump();
}

} // namespace

KnownDeviceReply known_device_route(KnownDevices& known, bool remove, const std::string& body, long long now_ms)
{
    KnownDeviceReply r;
    nlohmann::json   in;
    try {
        in = nlohmann::json::parse(body);
    } catch (...) {}
    if (!in.is_object()) { r.body = error_body("bad_json"); return r; }
    const auto str = [&in](const char* k) { return (in.contains(k) && in[k].is_string()) ? in[k].get<std::string>() : std::string(); };
    const std::string key = str("key");
    if (!valid_device_key(key)) { r.body = error_body("bad_key"); return r; }

    nlohmann::json ok;
    ok["ok"] = true;
    if (remove) {
        // The same answer whether the key was there or not.
        r.existed = known.forget(key);
        r.changed = r.existed;
    } else {
        const KnownDevices::Entry* before = known.find(key);
        r.existed           = before != nullptr;
        // No label sent keeps the one the hub has; a first registration without one is "Unknown device".
        const std::string raw_label = str("label");
        r.label       = (raw_label.empty() && before) ? before->label : sanitize_device_name(raw_label);
        r.app_version = clean_app_version(str("app_version"));
        known.remember(key, r.label, now_ms);
        r.changed = true;
        ok["known"] = true;
        ok["label"] = r.label;
    }
    r.status = 200;
    r.body   = ok.dump();
    return r;
}

} // namespace HubPairing
} // namespace Slic3r
