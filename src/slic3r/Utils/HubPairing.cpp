#include "HubPairing.hpp"

#include <algorithm>

namespace Slic3r {
namespace HubPairing {

// ------------------------------------------------------------ UTF-8 ----

namespace {

// Decode one code point at s[i]; advances i. Returns -1 for an invalid sequence (i moves past the
// offending byte), so callers can drop it.
long next_code_point(const std::string& s, size_t& i)
{
    const unsigned char c = (unsigned char) s[i];
    if (c < 0x80) { ++i; return c; }
    int  len;
    long cp;
    if ((c & 0xE0) == 0xC0) { len = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { len = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { len = 4; cp = c & 0x07; }
    else { ++i; return -1; }
    if (i + len > s.size()) { ++i; return -1; }
    for (int k = 1; k < len; ++k) {
        const unsigned char cc = (unsigned char) s[i + k];
        if ((cc & 0xC0) != 0x80) { ++i; return -1; }
        cp = (cp << 6) | (cc & 0x3F);
    }
    // Overlong forms, surrogates and out-of-range values are invalid too.
    if ((len == 2 && cp < 0x80) || (len == 3 && cp < 0x800) || (len == 4 && cp < 0x10000) || cp > 0x10FFFF ||
        (cp >= 0xD800 && cp <= 0xDFFF)) {
        ++i;
        return -1;
    }
    i += len;
    return cp;
}

void append_utf8(std::string& out, long cp)
{
    if (cp < 0x80) out += (char) cp;
    else if (cp < 0x800) { out += (char) (0xC0 | (cp >> 6)); out += (char) (0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out += (char) (0xE0 | (cp >> 12));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    } else {
        out += (char) (0xF0 | (cp >> 18));
        out += (char) (0x80 | ((cp >> 12) & 0x3F));
        out += (char) (0x80 | ((cp >> 6) & 0x3F));
        out += (char) (0x80 | (cp & 0x3F));
    }
}

bool invisible_or_control(long cp)
{
    if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) return true;  // C0, DEL, C1
    if (cp >= 0x200B && cp <= 0x200F) return true;                          // zero-width, LRM / RLM
    if (cp >= 0x2028 && cp <= 0x202E) return true;                          // line / paragraph separators, bidi embeddings / overrides
    if (cp >= 0x2060 && cp <= 0x206F) return true;                          // word joiner, bidi isolates, deprecated format chars
    if (cp == 0xFEFF || cp == 0x061C || cp == 0x180E) return true;          // BOM, Arabic letter mark, Mongolian vowel separator
    if (cp >= 0xFFF9 && cp <= 0xFFFB) return true;                          // interlinear annotation
    return false;
}

bool is_space(long cp) { return cp == ' ' || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) || cp == 0x202F || cp == 0x205F || cp == 0x3000; }

// Clip to at most `max_bytes` without cutting a UTF-8 sequence.
std::string clip_utf8(const std::string& s, size_t max_bytes)
{
    if (s.size() <= max_bytes) return s;
    size_t end = max_bytes;
    while (end > 0 && (((unsigned char) s[end]) & 0xC0) == 0x80) --end;
    return s.substr(0, end);
}

} // namespace

// ------------------------------------------------------ announcement ----

bool announce_due(bool wanted, bool changed, bool active)
{
    return wanted && (changed || !active);
}

std::string instance_label(const std::string& name)
{
    std::string clean;
    for (size_t i = 0; i < name.size();) {
        const long cp = next_code_point(name, i);
        if (cp < 0 || invisible_or_control(cp)) continue;
        append_utf8(clean, cp);
    }
    // Trim.
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    size_t start = 0;
    while (start < clean.size() && clean[start] == ' ') ++start;
    clean = clip_utf8(clean.substr(start), 63);
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    return clean.empty() ? std::string("EdgeSlicer hub") : clean;
}

std::vector<std::pair<std::string, std::string>> txt_entries(const AnnounceInfo& info)
{
    // key=value must fit 255 bytes; every key here is short, so 240 bytes of value is always safe.
    auto v = [](const std::string& s) { return clip_utf8(s, 240); };
    return {
        { "id", v(info.hubid) },
        { "inst", v(info.hub_instance) },
        { "name", v(instance_label(info.name)) },
        { "ver", v(info.version) },
        { "proto", std::to_string(PROTOCOL_VERSION) },
        { "pair", info.pairing ? "1" : "0" },
    };
}

std::string txt_record_wire(const std::vector<std::pair<std::string, std::string>>& entries)
{
    std::string out;
    for (const auto& kv : entries) {
        std::string one = kv.first + "=" + kv.second;
        if (one.size() > 255) one = clip_utf8(one, 255);
        out += (char) (unsigned char) one.size();
        out += one;
    }
    return out;
}

// ------------------------------------------------------------ origin ----

OriginVerdict check_origin(bool peer_loopback, bool peer_private, bool via_relay, bool through_serve, bool phone_on,
                           bool pairing_enabled)
{
    // Where the request came from is judged first: a request from outside the LAN is refused with
    // the same answer whatever the settings are, so the settings are not readable from there.
    if (peer_loopback || via_relay || through_serve || !peer_private) return OriginVerdict::NotLan;
    if (!phone_on) return OriginVerdict::PhoneOff;
    if (!pairing_enabled) return OriginVerdict::PairingOff;
    return OriginVerdict::Ok;
}

const char* origin_error(OriginVerdict v)
{
    switch (v) {
    case OriginVerdict::NotLan: return "not_lan";
    case OriginVerdict::PhoneOff: return "phone_off";
    case OriginVerdict::PairingOff: return "pairing_off";
    default: return "";
    }
}

// ------------------------------------------------------------ fields ----

std::string sanitize_device_name(const std::string& raw)
{
    std::string out;
    size_t      count = 0;
    bool        pending_space = false;
    // Never look at more than a few hundred bytes of whatever was sent.
    const std::string s = raw.substr(0, std::min<size_t>(raw.size(), 512));
    for (size_t i = 0; i < s.size() && count < 40;) {
        const long cp = next_code_point(s, i);
        if (cp < 0) continue;
        if (cp == '\t' || cp == '\n' || cp == '\r' || is_space(cp)) { pending_space = !out.empty(); continue; }
        if (invisible_or_control(cp)) continue;
        if (pending_space) {
            out += ' ';
            ++count;
            pending_space = false;
            if (count >= 40) break;
        }
        append_utf8(out, cp);
        ++count;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out.empty() ? std::string("Unknown device") : out;
}

bool valid_secret(const std::string& s)
{
    if (s.size() < 32 || s.size() > 128) return false;
    for (char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}

bool valid_request_id(const std::string& s)
{
    if (s.size() != 32) return false;
    for (char c : s)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

bool ct_equal(const std::string& a, const std::string& b)
{
    if (a.empty() || b.empty() || a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= (unsigned char) (a[i] ^ b[i]);
    return diff == 0;
}

std::string spaced_code(const std::string& code)
{
    if (code.size() != 6) return code;
    return code.substr(0, 3) + " " + code.substr(3);
}

const char* state_name(State s)
{
    switch (s) {
    case State::Pending: return "pending";
    case State::Approved: return "approved";
    case State::Denied: return "denied";
    case State::Expired: return "expired";
    case State::Cancelled: return "cancelled";
    }
    return "unknown";
}

// ------------------------------------------------------- state machine ----

Requests::Requests(RandomBytes random_bytes, Limits limits) : m_random(std::move(random_bytes)), m_limits(limits) {}

std::string Requests::random_hex(size_t bytes)
{
    static const char* hex = "0123456789abcdef";
    const std::string  raw = m_random(bytes);
    std::string        out;
    for (size_t i = 0; i < bytes; ++i) {
        const unsigned char c = i < raw.size() ? (unsigned char) raw[i] : 0;
        out += hex[c >> 4];
        out += hex[c & 15];
    }
    return out;
}

std::string Requests::random_code()
{
    // 6 decimal digits from 4 random bytes, rejection-sampled so every code is equally likely.
    const uint32_t limit = 4000000000u; // largest multiple of 1e6 below 2^32
    for (int tries = 0; tries < 64; ++tries) {
        const std::string b = m_random(4);
        uint32_t          v = 0;
        for (size_t i = 0; i < 4; ++i) v = (v << 8) | (i < b.size() ? (unsigned char) b[i] : 0);
        if (v >= limit) continue;
        std::string d = std::to_string(v % 1000000u);
        return std::string(6 - d.size(), '0') + d;
    }
    return "000000"; // a broken generator; the code is a visual check, not a secret
}

void Requests::wipe(Record& r)
{
    std::fill(r.secret.begin(), r.secret.end(), '\0');
    r.secret.clear();
}

std::vector<std::string> Requests::expire(long long now_ms)
{
    std::vector<std::string> timed_out;
    for (Record& r : m_records)
        if (r.state == State::Pending && now_ms >= r.expires_ms) {
            r.state      = State::Expired;
            r.decided_ms = now_ms;
            timed_out.push_back(r.id);
        }
    for (auto it = m_records.begin(); it != m_records.end();) {
        if (it->state != State::Pending && now_ms - it->decided_ms >= m_limits.result_keep_ms) {
            wipe(*it);
            it = m_records.erase(it);
        } else
            ++it;
    }
    auto prune = [now_ms](std::vector<long long>& stamps, long long window) {
        stamps.erase(std::remove_if(stamps.begin(), stamps.end(), [&](long long t) { return now_ms - t >= window; }), stamps.end());
    };
    prune(m_global, m_limits.global_window_ms);
    for (auto it = m_per_ip.begin(); it != m_per_ip.end();) {
        prune(it->second, m_limits.per_ip_window_ms);
        if (it->second.empty()) it = m_per_ip.erase(it);
        else ++it;
    }
    return timed_out;
}

CreateResult Requests::create(const std::string& ip, const std::string& device_raw, const std::string& secret, long long now_ms,
                              bool auto_approved)
{
    expire(now_ms);
    CreateResult res;
    if (!valid_secret(secret)) { res.outcome = CreateOutcome::Invalid; return res; }

    // Rate limits: the address first, then everybody.
    std::vector<long long>* mine = nullptr;
    auto                    it   = m_per_ip.find(ip);
    if (it != m_per_ip.end()) mine = &it->second;
    if (mine && (int) mine->size() >= m_limits.per_ip_max) {
        res.outcome        = CreateOutcome::RateLimited;
        res.retry_after_ms = std::max<long long>(1000, m_limits.per_ip_window_ms - (now_ms - mine->front()));
        return res;
    }
    if ((int) m_global.size() >= m_limits.global_max) {
        res.outcome        = CreateOutcome::RateLimited;
        res.retry_after_ms = std::max<long long>(1000, m_limits.global_window_ms - (now_ms - m_global.front()));
        return res;
    }
    if (!mine) {
        if (m_per_ip.size() >= m_limits.max_tracked_ips) {
            // A table full of addresses is itself a flood: count it against everybody only.
            m_global.push_back(now_ms);
            res.outcome        = CreateOutcome::RateLimited;
            res.retry_after_ms = m_limits.per_ip_window_ms;
            return res;
        }
        mine = &m_per_ip[ip];
    }
    mine->push_back(now_ms);
    m_global.push_back(now_ms);

    for (const Record& r : m_records)
        if (!auto_approved && r.state == State::Pending) {
            res.outcome        = CreateOutcome::Busy;
            res.retry_after_ms = std::max<long long>(1000, r.expires_ms - now_ms);
            return res;
        }

    Record r;
    r.id         = random_hex(16);
    r.secret     = secret;
    r.device     = sanitize_device_name(device_raw);
    r.ip         = ip;
    r.code       = random_code();
    r.created_ms = now_ms;
    r.expires_ms = now_ms + m_limits.prompt_timeout_ms;
    if (auto_approved) {
        r.state      = State::Approved;
        r.decided_ms = now_ms;
    }
    m_records.push_back(r);

    res.outcome       = CreateOutcome::Created;
    res.id            = r.id;
    res.code          = r.code;
    res.device        = r.device;
    res.expires_in_ms = m_limits.prompt_timeout_ms;
    return res;
}

Requests::Record* Requests::find(const std::string& id, const std::string& secret)
{
    if (!valid_request_id(id) || !valid_secret(secret)) return nullptr;
    Record* hit = nullptr;
    // Both compared in constant time, and every record looked at, so neither the position of the
    // record nor how much of the id matched shows in the timing.
    for (Record& r : m_records) {
        const bool id_ok     = ct_equal(r.id, id);
        const bool secret_ok = ct_equal(r.secret, secret);
        if (id_ok && secret_ok) hit = &r;
    }
    return hit;
}

PollResult Requests::poll(const std::string& id, const std::string& secret, long long now_ms)
{
    expire(now_ms);
    PollResult res;
    Record*    r = find(id, secret);
    if (!r) return res; // Unknown
    switch (r->state) {
    case State::Pending:
        res.outcome       = PollOutcome::Pending;
        res.expires_in_ms = std::max<long long>(0, r->expires_ms - now_ms);
        return res;
    case State::Approved: res.outcome = PollOutcome::Approved; break;
    case State::Denied: res.outcome = PollOutcome::Denied; break;
    case State::Expired: res.outcome = PollOutcome::Expired; break;
    case State::Cancelled: res.outcome = PollOutcome::Cancelled; break;
    }
    // Delivered once, then gone.
    const std::string gone = r->id;
    for (auto it = m_records.begin(); it != m_records.end(); ++it)
        if (it->id == gone) {
            wipe(*it);
            m_records.erase(it);
            break;
        }
    return res;
}

bool Requests::decide(const std::string& id, bool allow, long long now_ms)
{
    expire(now_ms);
    for (Record& r : m_records)
        if (r.id == id && r.state == State::Pending) {
            r.state      = allow ? State::Approved : State::Denied;
            r.decided_ms = now_ms;
            return true;
        }
    return false;
}

bool Requests::cancel(const std::string& id, const std::string& secret, long long now_ms)
{
    expire(now_ms);
    Record* r = find(id, secret);
    if (!r) return false;
    if (r->state == State::Pending) {
        r->state      = State::Cancelled;
        r->decided_ms = now_ms;
    }
    // The app said it is done with this id: nothing more to deliver.
    const std::string gone = r->id;
    for (auto it = m_records.begin(); it != m_records.end(); ++it)
        if (it->id == gone) {
            wipe(*it);
            m_records.erase(it);
            break;
        }
    return true;
}

PendingView Requests::pending() const
{
    PendingView v;
    for (const Record& r : m_records)
        if (r.state == State::Pending) {
            v.id            = r.id;
            v.device        = r.device;
            v.ip            = r.ip;
            v.code          = r.code;
            v.expires_at_ms = r.expires_ms;
            break;
        }
    return v;
}

PhoneGate phone_route_gate(const std::string& path, const std::string& token, const std::vector<std::string>& old_tokens,
                           bool phone_on, bool peer_loopback, std::string& rest)
{
    rest.clear();
    std::string given, after;
    bool        token_ok = false;
    if (path.compare(0, 3, "/r/") == 0) {
        const size_t slash = path.find('/', 3);
        given    = path.substr(3, slash == std::string::npos ? std::string::npos : slash - 3);
        token_ok = ct_equal(given, token);
        if (slash != std::string::npos) after = path.substr(slash);
    }
    const bool reachable = phone_on || peer_loopback;
    if (token_ok && reachable) {
        rest = after;
        return PhoneGate::Ok;
    }
    if (!token_ok && reachable)
        for (const std::string& old : old_tokens)
            if (ct_equal(given, old)) return PhoneGate::ReplacedLink;
    return PhoneGate::NotFound;
}

} // namespace HubPairing
} // namespace Slic3r
