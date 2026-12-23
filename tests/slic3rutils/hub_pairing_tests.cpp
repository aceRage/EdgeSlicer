#include <catch2/catch.hpp>

#include "slic3r/Utils/HubPairing.hpp"

#include <fstream>
#include <memory>
#include <sstream>
#include <set>
#include <vector>
#include <string>

using namespace Slic3r::HubPairing;

// docs/hub_lan_discovery.md: what the hub announces on the LAN, who may ask to pair, the request
// state machine behind POST /discover/v1/pair*, and a known phone reconnecting without the prompt.

namespace {

// A deterministic stand-in for the CSPRNG (xorshift32: a long period, so no id, code or nonce
// repeats within a test - a byte counter wrapped after 256 bytes and made the 9th nonce the 1st).
struct FakeRandom
{
    uint32_t x { 0x9E3779B9u };
    std::string operator()(size_t bytes)
    {
        std::string s;
        for (size_t i = 0; i < bytes; ++i) {
            x ^= x << 13;
            x ^= x >> 17;
            x ^= x << 5;
            s += (char) (x & 0xffu);
        }
        return s;
    }
};

Requests::RandomBytes fake_random()
{
    auto r = std::make_shared<FakeRandom>();
    return [r](size_t n) { return (*r)(n); };
}

const std::string SECRET_A = "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"; // 43 chars, base64url
const std::string SECRET_B = "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB";
const std::string SECRET_C = "Cc-_0123456789Cc-_0123456789Cc-_0123456789x";
const std::string HUBID    = "0123456789abcdef";

} // namespace

// ---------------------------------------------------------------- TXT ----

TEST_CASE("hub discovery: the TXT record carries identity only, never the token", "[HubPairing][txt]")
{
    const std::string token = "k3jx9mpq2vwh7a"; // what a phone link looks like
    AnnounceInfo      info;
    info.hubid        = HUBID;
    info.hub_instance = "6a1f0c3e-uuid";
    info.name         = "EdgeSlicer on DESKTOP-1";
    info.version      = "2.4.9.11";
    info.pairing      = true;
    const auto txt = txt_entries(info);

    std::set<std::string> keys;
    for (const auto& kv : txt) {
        keys.insert(kv.first);
        CHECK(kv.second.find(token) == std::string::npos);
        CHECK(kv.first.size() + 1 + kv.second.size() <= 255);
    }
    CHECK(keys == std::set<std::string>{ "id", "inst", "name", "ver", "proto", "pair" });
    CHECK(txt[0].second == HUBID);
    CHECK(txt[1].second == "6a1f0c3e-uuid");
    CHECK(txt[4].second == "1");
    CHECK(txt[5].second == "1");
    info.pairing = false;
    CHECK(txt_entries(info)[5].second == "0");

    // Wire format: each entry is <len>key=value.
    const std::string wire = txt_record_wire({ { "id", "ab" }, { "pair", "1" } });
    CHECK(wire == std::string("\x05id=ab\x06pair=1", 13));
    CHECK(std::string(SERVICE_TYPE) == "_edgeslicer-hub._tcp");
}

TEST_CASE("hub discovery: the instance label is clean, short and never empty", "[HubPairing][txt]")
{
    CHECK(instance_label("EdgeSlicer on PC") == "EdgeSlicer on PC");
    CHECK(instance_label("") == "EdgeSlicer hub");
    CHECK(instance_label("A\x01" "B\x7f" "C") == "ABC");
    const std::string long_name(100, 'x');
    CHECK(instance_label(long_name).size() == 63);
    // 30 three-byte characters (90 bytes): clipped on a character boundary, never mid-sequence.
    std::string cjk;
    for (int i = 0; i < 30; ++i) cjk += "\xe6\x97\xa5";
    const std::string clipped = instance_label(cjk);
    CHECK(clipped.size() == 63);
    CHECK(clipped.size() % 3 == 0);
}

// ------------------------------------------------------------- origin ----

TEST_CASE("hub discovery: pairing answers the LAN only", "[HubPairing][origin]")
{
    // A LAN peer with phone access and pairing on.
    CHECK(check_origin(false, true, false, false, true, true) == OriginVerdict::Ok);
    // Loopback is Tailscale Serve, the relay or a tunnel: refused even with no proxy marks.
    CHECK(check_origin(true, true, false, false, true, true) == OriginVerdict::NotLan);
    CHECK(check_origin(true, true, false, true, true, true) == OriginVerdict::NotLan);
    // A relayed stream, Serve's marks, a public address.
    CHECK(check_origin(false, true, true, false, true, true) == OriginVerdict::NotLan);
    CHECK(check_origin(false, true, false, true, true, true) == OriginVerdict::NotLan);
    CHECK(check_origin(false, false, false, false, true, true) == OriginVerdict::NotLan);
    // The settings, and only for a LAN peer (from outside, the answer does not reveal them).
    CHECK(check_origin(false, true, false, false, false, true) == OriginVerdict::PhoneOff);
    CHECK(check_origin(false, true, false, false, true, false) == OriginVerdict::PairingOff);
    CHECK(check_origin(true, true, false, false, false, false) == OriginVerdict::NotLan);
    CHECK(std::string(origin_error(OriginVerdict::NotLan)) == "not_lan");
    CHECK(std::string(origin_error(OriginVerdict::PairingOff)) == "pairing_off");
}

// -------------------------------------------------------------- fields ----

TEST_CASE("hub discovery: device names are made safe to show", "[HubPairing][fields]")
{
    CHECK(sanitize_device_name("Pixel 8") == "Pixel 8");
    CHECK(sanitize_device_name("") == "Unknown device");
    CHECK(sanitize_device_name("   \t\n ") == "Unknown device");
    CHECK(sanitize_device_name("  My   phone \r\n") == "My phone");
    // A right-to-left override would make "Pixel<RLO>enohp" read as something else.
    CHECK(sanitize_device_name("Pixel\xe2\x80\xae" "enohp") == "Pixelenohp");
    CHECK(sanitize_device_name("a\xe2\x81\xa6" "b\xe2\x80\x8b" "c\xef\xbb\xbf") == "abc"); // isolate, zero-width, BOM
    CHECK(sanitize_device_name("bad\xff\xfe" "utf8") == "badutf8");
    CHECK(sanitize_device_name("line\xe2\x80\xa8" "break") == "linebreak");
    const std::string forty = sanitize_device_name(std::string(100, 'z'));
    CHECK(forty == std::string(40, 'z'));
    CHECK(sanitize_device_name("Ma\xc3\xaft\xc3\xa9's phone") == "Ma\xc3\xaft\xc3\xa9's phone");
}

TEST_CASE("hub discovery: request secrets and ids", "[HubPairing][fields]")
{
    CHECK(valid_secret(SECRET_A));
    CHECK(valid_secret(SECRET_C));
    CHECK_FALSE(valid_secret(std::string(31, 'a')));
    CHECK(valid_secret(std::string(32, 'a')));
    CHECK_FALSE(valid_secret(std::string(129, 'a')));
    CHECK_FALSE(valid_secret(std::string(40, 'a') + "+"));
    CHECK_FALSE(valid_secret(std::string(40, 'a') + "="));
    CHECK(valid_request_id(std::string(32, 'f')));
    CHECK_FALSE(valid_request_id(std::string(32, 'F')));
    CHECK_FALSE(valid_request_id(std::string(31, 'a')));
    CHECK(ct_equal("abc", "abc"));
    CHECK_FALSE(ct_equal("abc", "abd"));
    CHECK_FALSE(ct_equal("", ""));
    CHECK(spaced_code("482913") == "482 913");
}

// ------------------------------------------------------- state machine ----

TEST_CASE("hub pairing: approve on the PC hands the link over once", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto c = q.create("192.168.1.20", "Pixel 8", SECRET_A, 1000);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(valid_request_id(c.id));
    CHECK(c.code.size() == 6);
    CHECK(c.code.find_first_not_of("0123456789") == std::string::npos);
    CHECK(c.device == "Pixel 8");
    CHECK(c.expires_in_ms == 120000);

    const PendingView p = q.pending();
    CHECK(p.id == c.id);
    CHECK(p.code == c.code);
    CHECK(p.ip == "192.168.1.20");

    CHECK(q.poll(c.id, SECRET_A, 2000).outcome == PollOutcome::Pending);
    CHECK(q.decide(c.id, true, 3000));
    CHECK(q.pending().id.empty());
    CHECK(q.poll(c.id, SECRET_A, 4000).outcome == PollOutcome::Approved);
    // Delivered once, then gone.
    CHECK(q.poll(c.id, SECRET_A, 4100).outcome == PollOutcome::Unknown);
    CHECK(q.size() == 0);
}

TEST_CASE("hub pairing: deny refuses and keeps nothing", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto c = q.create("192.168.1.20", "Pixel 8", SECRET_A, 1000);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(q.decide(c.id, false, 2000));
    CHECK_FALSE(q.decide(c.id, true, 2100)); // an answer cannot be changed
    CHECK(q.poll(c.id, SECRET_A, 2200).outcome == PollOutcome::Denied);
    CHECK(q.poll(c.id, SECRET_A, 2300).outcome == PollOutcome::Unknown);
    CHECK(q.size() == 0);

    // A denied request nobody polls is dropped after result_keep_ms as well.
    const auto d = q.create("192.168.1.21", "Tablet", SECRET_B, 10000);
    REQUIRE(d.outcome == CreateOutcome::Created);
    CHECK(q.decide(d.id, false, 11000));
    q.expire(11000 + 60000);
    CHECK(q.size() == 0);
}

TEST_CASE("hub pairing: no answer within two minutes is a refusal", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto c = q.create("10.0.0.5", "Phone", SECRET_A, 0);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(q.expire(119999).empty());
    const auto gone = q.expire(120000);
    REQUIRE(gone.size() == 1);
    CHECK(gone[0] == c.id);
    CHECK_FALSE(q.decide(c.id, true, 120001)); // the prompt's late Allow changes nothing
    CHECK(q.poll(c.id, SECRET_A, 120002).outcome == PollOutcome::Expired);
    CHECK(q.poll(c.id, SECRET_A, 120003).outcome == PollOutcome::Unknown);
}

TEST_CASE("hub pairing: a wrong secret and an unknown id get the same answer", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto c = q.create("192.168.1.20", "Pixel 8", SECRET_A, 0);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(q.poll(c.id, SECRET_B, 10).outcome == PollOutcome::Unknown);
    CHECK(q.poll(std::string(32, 'a'), SECRET_A, 10).outcome == PollOutcome::Unknown);
    CHECK(q.poll(c.id, "", 10).outcome == PollOutcome::Unknown);
    CHECK(q.poll(c.id, SECRET_A.substr(0, 42) + "B", 10).outcome == PollOutcome::Unknown);
    CHECK_FALSE(q.cancel(c.id, SECRET_B, 10));
    // ... and the real request is untouched by any of it.
    CHECK(q.decide(c.id, true, 20));
    CHECK(q.poll(c.id, SECRET_B, 30).outcome == PollOutcome::Unknown); // not even once approved
    CHECK(q.poll(c.id, SECRET_A, 40).outcome == PollOutcome::Approved);

    // A malformed secret never creates a request.
    CHECK(q.create("192.168.1.20", "x", "short", 50).outcome == CreateOutcome::Invalid);
    CHECK(q.create("192.168.1.20", "x", std::string(40, '!'), 50).outcome == CreateOutcome::Invalid);
}

TEST_CASE("hub pairing: one prompt at a time", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto first = q.create("192.168.1.20", "Pixel 8", SECRET_A, 0);
    REQUIRE(first.outcome == CreateOutcome::Created);
    const auto second = q.create("192.168.1.30", "Other", SECRET_B, 30000);
    CHECK(second.outcome == CreateOutcome::Busy);
    CHECK(second.retry_after_ms == 90000);
    CHECK(second.id.empty());
    CHECK(q.pending().id == first.id);
    // Once the first is answered the next one is taken.
    CHECK(q.decide(first.id, false, 31000));
    CHECK(q.create("192.168.1.30", "Other", SECRET_B, 32000).outcome == CreateOutcome::Created);
}

TEST_CASE("hub pairing: the phone can withdraw its request", "[HubPairing][requests]")
{
    Requests   q(fake_random());
    const auto c = q.create("192.168.1.20", "Pixel 8", SECRET_A, 0);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(q.cancel(c.id, SECRET_A, 10));
    CHECK(q.pending().id.empty());
    CHECK_FALSE(q.decide(c.id, true, 20));
    CHECK(q.poll(c.id, SECRET_A, 30).outcome == PollOutcome::Unknown);
    CHECK(q.size() == 0);
}

TEST_CASE("hub pairing: rate limits per address and for everybody", "[HubPairing][requests]")
{
    SECTION("per address")
    {
        Requests q(fake_random());
        // Five attempts from one address in ten minutes (the first takes the prompt, the rest are
        // busy - and still count), then the address is refused.
        CHECK(q.create("192.168.1.20", "p", SECRET_A, 0).outcome == CreateOutcome::Created);
        for (int i = 1; i < 5; ++i) CHECK(q.create("192.168.1.20", "p", SECRET_B, i * 1000).outcome == CreateOutcome::Busy);
        const auto limited = q.create("192.168.1.20", "p", SECRET_B, 5000);
        CHECK(limited.outcome == CreateOutcome::RateLimited);
        CHECK(limited.retry_after_ms == 600000 - 5000);
        // Another address is not affected by it.
        CHECK(q.create("192.168.1.21", "p", SECRET_C, 6000).outcome == CreateOutcome::Busy);
        // Ten minutes after the first attempt the address may try again.
        q.expire(200000); // the first request timed out at 120 s
        CHECK(q.create("192.168.1.20", "p", SECRET_B, 600001).outcome == CreateOutcome::Created);
    }
    SECTION("everybody")
    {
        Requests q(fake_random());
        for (int i = 0; i < 20; ++i) {
            const auto out = q.create("10.0.1." + std::to_string(i), "p", SECRET_A, i);
            CHECK((out.outcome == CreateOutcome::Created || out.outcome == CreateOutcome::Busy));
        }
        CHECK(q.create("10.0.2.1", "p", SECRET_A, 100).outcome == CreateOutcome::RateLimited);
    }
}

// ------------------------------------------------------------ reconnect ----

namespace {

struct Phone
{
    std::string priv, pub, key; // key = base64url(pub), what /push/device registered as p256dh
    Phone()
    {
        REQUIRE(p256_generate(priv, pub));
        key = b64url_encode(pub);
    }
};

} // namespace

TEST_CASE("hub reconnect: base64url round trip", "[HubPairing][reconnect]")
{
    std::string all;
    for (int i = 0; i < 256; ++i) all += (char) i;
    for (size_t n : { 0u, 1u, 2u, 3u, 31u, 32u, 65u, 256u }) {
        std::string back;
        REQUIRE(b64url_decode(b64url_encode(all.substr(0, n)), back));
        CHECK(back == all.substr(0, n));
    }
    std::string out;
    CHECK_FALSE(b64url_decode("ab+c", out));
    CHECK(b64url_encode("\xfb\xff") == "-_8");
}

TEST_CASE("hub reconnect: a known phone with a valid proof is approved without the prompt", "[HubPairing][reconnect]")
{
    Phone        phone;
    KnownDevices known;
    REQUIRE(known.remember(phone.key, "Pixel 8", 0));
    Challenges   ch(fake_random());
    const auto   is = ch.issue(1000);
    REQUIRE(!is.nonce.empty());
    const std::string proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    REQUIRE(!proof.empty());
    CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, 2000) == ReconnectVerdict::Approved);

    // The request is born approved, needs no prompt, and is not held up by a prompt for someone else.
    Requests q(fake_random());
    REQUIRE(q.create("192.168.1.50", "Stranger", SECRET_B, 1500).outcome == CreateOutcome::Created);
    const auto c = q.create("192.168.1.20", "Pixel 8", SECRET_A, 2000, true);
    REQUIRE(c.outcome == CreateOutcome::Created);
    CHECK(q.poll(c.id, SECRET_A, 2100).outcome == PollOutcome::Approved);
}

TEST_CASE("hub reconnect: a nonce works once", "[HubPairing][reconnect]")
{
    Phone        phone;
    KnownDevices known;
    known.remember(phone.key, "Pixel 8", 0);
    Challenges        ch(fake_random());
    const auto        is    = ch.issue(0);
    const std::string proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, 10) == ReconnectVerdict::Approved);
    // Replayed: the same nonce and proof again.
    CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, 20) == ReconnectVerdict::BadChallenge);
    CHECK(ch.size() == 0);

    // Expired: a challenge older than RECONNECT_NONCE_TTL_MS.
    const auto        late  = ch.issue(1000);
    const std::string proof2 = reconnect_proof(phone.priv, late.hub_key, late.nonce, SECRET_A, phone.key, HUBID);
    CHECK(verify_reconnect(ch, known, true, true, phone.key, late.nonce, proof2, SECRET_A, HUBID, 1000 + RECONNECT_NONCE_TTL_MS) ==
          ReconnectVerdict::BadChallenge);
    // A nonce this hub never issued.
    CHECK(verify_reconnect(ch, known, true, true, phone.key, b64url_encode(std::string(32, 'n')), proof, SECRET_A, HUBID, 2000) ==
          ReconnectVerdict::BadChallenge);
}

TEST_CASE("hub reconnect: a bad proof falls back to the prompt and spends the nonce", "[HubPairing][reconnect]")
{
    Phone        phone, thief;
    KnownDevices known;
    known.remember(phone.key, "Pixel 8", 0);
    Challenges ch(fake_random());

    SECTION("tampered proof")
    {
        const auto  is    = ch.issue(0);
        std::string proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
        proof[0]          = proof[0] == 'A' ? 'B' : 'A';
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, 10) == ReconnectVerdict::BadProof);
        // The nonce is gone: the correct proof cannot be tried with it afterwards.
        const std::string good = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, good, SECRET_A, HUBID, 20) == ReconnectVerdict::BadChallenge);
    }
    SECTION("claims a known key without holding it")
    {
        const auto        is    = ch.issue(0);
        const std::string proof = reconnect_proof(thief.priv, is.hub_key, is.nonce, SECRET_B, phone.key, HUBID);
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_B, HUBID, 10) == ReconnectVerdict::BadProof);
    }
    SECTION("proof bound to another request secret")
    {
        const auto        is    = ch.issue(0);
        const std::string proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_B, HUBID, 10) == ReconnectVerdict::BadProof);
    }
    SECTION("proof made for another hub")
    {
        const auto        is    = ch.issue(0);
        const std::string proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, "fedcba9876543210");
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, 10) == ReconnectVerdict::BadProof);
    }
    SECTION("no proof at all")
    {
        const auto is = ch.issue(0);
        CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, "", SECRET_A, HUBID, 10) == ReconnectVerdict::BadProof);
    }
}

TEST_CASE("hub reconnect: a forgotten or unknown phone gets the prompt", "[HubPairing][reconnect]")
{
    Phone        phone, stranger;
    KnownDevices known;
    known.remember(phone.key, "Pixel 8", 0);
    Challenges ch(fake_random());

    // Never registered here: a perfectly valid proof for its own key is still not enough.
    auto is = ch.issue(0);
    auto pf = reconnect_proof(stranger.priv, is.hub_key, is.nonce, SECRET_A, stranger.key, HUBID);
    CHECK(verify_reconnect(ch, known, true, true, stranger.key, is.nonce, pf, SECRET_A, HUBID, 10) == ReconnectVerdict::UnknownDevice);

    // Removed (DELETE /push/device, the hub page, "Forget" on the tray).
    CHECK(known.forget(phone.key));
    is = ch.issue(100);
    pf = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, pf, SECRET_A, HUBID, 110) == ReconnectVerdict::UnknownDevice);

    known.remember(phone.key, "Pixel 8", 200);
    known.forget_all();
    is = ch.issue(300);
    pf = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    CHECK(verify_reconnect(ch, known, true, true, phone.key, is.nonce, pf, SECRET_A, HUBID, 310) == ReconnectVerdict::UnknownDevice);
}

TEST_CASE("hub reconnect: with the setting off every request gets the prompt", "[HubPairing][reconnect]")
{
    Phone        phone;
    KnownDevices known;
    known.remember(phone.key, "Pixel 8", 0);
    Challenges        ch(fake_random());
    const auto        is = ch.issue(0);
    const std::string pf = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    CHECK(verify_reconnect(ch, known, false, true, phone.key, is.nonce, pf, SECRET_A, HUBID, 10) == ReconnectVerdict::SettingOff);
    CHECK(ch.size() == 0); // spent all the same
    // A request without a `known` object is simply the prompt.
    CHECK(verify_reconnect(ch, known, true, false, "", "", "", SECRET_A, HUBID, 20) == ReconnectVerdict::NotRequested);
}

TEST_CASE("hub reconnect: the known-device list", "[HubPairing][reconnect]")
{
    Phone        phone;
    KnownDevices known;
    CHECK_FALSE(known.remember("not-a-key", "x", 0));
    CHECK_FALSE(known.remember(b64url_encode(std::string(65, '\x05')), "x", 0)); // not an uncompressed point
    CHECK(known.remember(phone.key, "Pixel 8", 0));
    CHECK(known.remember(phone.key, "Pixel 8 Pro", 5)); // re-registration updates, never duplicates
    REQUIRE(known.entries().size() == 1);
    CHECK(known.find(phone.key)->label == "Pixel 8 Pro");

    // Full: the least recently seen goes.
    KnownDevices many;
    std::vector<std::string> keys;
    for (size_t i = 0; i < MAX_KNOWN_DEVICES; ++i) {
        Phone p;
        keys.push_back(p.key);
        many.remember(p.key, "p", (long long) i + 10);
    }
    many.touch(keys[0], 1000);
    Phone extra;
    many.remember(extra.key, "new", 2000);
    CHECK(many.entries().size() == MAX_KNOWN_DEVICES);
    CHECK(many.find(keys[0]) != nullptr);
    CHECK(many.find(keys[1]) == nullptr);
    CHECK(many.find(extra.key) != nullptr);
}

TEST_CASE("hub reconnect: outstanding challenges are capped", "[HubPairing][reconnect]")
{
    Challenges  ch(fake_random());
    const auto  first = ch.issue(0);
    for (size_t i = 0; i < RECONNECT_MAX_CHALLENGES; ++i) ch.issue(1);
    CHECK(ch.size() == RECONNECT_MAX_CHALLENGES);
    std::string priv, key;
    CHECK_FALSE(ch.consume(first.nonce, 2, priv, key)); // the oldest went first
    CHECK(priv.empty());
}

TEST_CASE("hub reconnect: known-answer vector shared with the app (EdgeSlicerApp#83)", "[HubPairing][reconnect]")
{
    // docs/hub_lan_discovery.md section 4.4. The app side checked the same values against this
    // reconnect_proof() and an independent Python implementation.
    auto unhex = [](const std::string& h) {
        std::string out;
        for (size_t i = 0; i + 1 < h.size(); i += 2) out += (char) std::stoi(h.substr(i, 2), nullptr, 16);
        return out;
    };
    auto hex = [](const std::string& b) {
        static const char* d = "0123456789abcdef";
        std::string        out;
        for (unsigned char c : b) { out += d[c >> 4]; out += d[c & 15]; }
        return out;
    };
    const std::string device_priv = unhex("0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20");
    const std::string hub_priv    = unhex("2122232425262728292a2b2c2d2e2f303132333435363738393a3b3c3d3e3f40");
    const std::string key         = "BFFcPW6545a5BNP-yn9U_c0MwemXvzddylFa0KbDtANfRTa-OlDzGPv5pUdZAqIhUCvvDVfgjFOyzApW8X2fk1Q";
    const std::string hub_key     = "BB8UAUa_sbJR-E9N2-DUzc_Xev2YSpUg41eUAh-DErue7JlaCLH6dwTfPcwLUKlmUmP7dxH5X5-KRJxQluR8iSs";
    const std::string nonce       = "QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVpbXF1eX2A";
    const std::string secret      = "oKGio6SlpqeoqaqrrK2ur7CxsrO0tba3uLm6u7y9vr8";
    const std::string hubid       = "0123456789abcdef";
    const std::string z_hex       = "4fe243908f378aa1c2a69538822e6ed908c3225d8692575507c649901245150a";
    const std::string proof       = "LmbKixwEBl164as0ZnMH_6RvU2y3M6K1g05nxAdrAaw";

    // The encodings are what the doc says they are.
    std::string nonce_raw, secret_raw;
    REQUIRE(b64url_decode(nonce, nonce_raw));
    REQUIRE(b64url_decode(secret, secret_raw));
    REQUIRE(nonce_raw.size() == 32);
    REQUIRE(secret_raw.size() == 32);
    CHECK((unsigned char) nonce_raw.front() == 0x41);
    CHECK((unsigned char) nonce_raw.back() == 0x60);
    CHECK((unsigned char) secret_raw.front() == 0xa0);
    CHECK((unsigned char) secret_raw.back() == 0xbf);
    CHECK(valid_secret(secret));
    CHECK(valid_device_key(key));
    CHECK(valid_device_key(hub_key));

    // Z from both sides of the key agreement.
    std::string key_raw, hub_key_raw, z_device, z_hub;
    REQUIRE(b64url_decode(key, key_raw));
    REQUIRE(b64url_decode(hub_key, hub_key_raw));
    REQUIRE(p256_ecdh(device_priv, hub_key_raw, z_device));
    REQUIRE(p256_ecdh(hub_priv, key_raw, z_hub));
    CHECK(hex(z_device) == z_hex);
    CHECK(hex(z_hub) == z_hex);

    // The app's proof.
    CHECK(reconnect_proof(device_priv, hub_key, nonce, secret, key, hubid) == proof);
}

// ---- POST / DELETE /r/<token>/known-device ----

namespace {

std::string known_body(const std::string& key, const std::string& label = "", const std::string& app_version = "")
{
    std::string b = "{\"key\":\"" + key + "\"";
    if (!label.empty()) b += ",\"label\":\"" + label + "\"";
    if (!app_version.empty()) b += ",\"app_version\":\"" + app_version + "\"";
    return b + "}";
}

ReconnectVerdict try_reconnect(KnownDevices& known, const Phone& phone, long long now)
{
    Challenges ch(fake_random());
    const auto is    = ch.issue(now);
    const auto proof = reconnect_proof(phone.priv, is.hub_key, is.nonce, SECRET_A, phone.key, HUBID);
    return verify_reconnect(ch, known, true, true, phone.key, is.nonce, proof, SECRET_A, HUBID, now + 1);
}

} // namespace

TEST_CASE("known-device: a registered key reconnects without the prompt", "[HubPairing][known_device]")
{
    Phone        phone;
    KnownDevices known;
    // Before: never registered (what the owner's Firebase-less build saw).
    CHECK(try_reconnect(known, phone, 100) == ReconnectVerdict::UnknownDevice);

    auto rep = known_device_route(known, false, known_body(phone.key, "Pixel 9", "1.4.0 (812)"), 1000);
    CHECK(rep.status == 200);
    CHECK(rep.changed);
    CHECK_FALSE(rep.existed);
    CHECK(rep.label == "Pixel 9");
    CHECK(rep.app_version == "1.4.0 (812)");
    CHECK(rep.body.find(phone.key) == std::string::npos); // the answer never echoes the key
    REQUIRE(known.find(phone.key) != nullptr);
    CHECK(known.find(phone.key)->label == "Pixel 9");
    CHECK(try_reconnect(known, phone, 2000) == ReconnectVerdict::Approved);

    // Idempotent: the same key refreshes the label and the last-seen time, never a second row.
    rep = known_device_route(known, false, known_body(phone.key, "Pixel 9 Pro"), 5000);
    CHECK(rep.status == 200);
    CHECK(rep.existed);
    REQUIRE(known.entries().size() == 1);
    CHECK(known.find(phone.key)->label == "Pixel 9 Pro");
    CHECK(known.find(phone.key)->seen_ms == 5000);
    CHECK(known.find(phone.key)->added_ms == 1000);
    // No label sent keeps the one the hub has.
    rep = known_device_route(known, false, known_body(phone.key), 6000);
    CHECK(known.find(phone.key)->label == "Pixel 9 Pro");
    // Labels are cleaned like the prompt's device names; app_version is filtered.
    rep = known_device_route(known, false, known_body(phone.key, "  Pixel\\u0007   9  ", "1.4<script>"), 7000);
    CHECK(known.find(phone.key)->label == "Pixel 9");
    CHECK(rep.app_version == "1.4script");
}

TEST_CASE("known-device: delete sends the phone back to the prompt", "[HubPairing][known_device]")
{
    Phone        phone, other;
    KnownDevices known;
    REQUIRE(known_device_route(known, false, known_body(phone.key, "Pixel 9"), 0).status == 200);
    REQUIRE(known_device_route(known, false, known_body(other.key, "iPhone"), 0).status == 200);

    auto rep = known_device_route(known, true, known_body(phone.key), 10);
    CHECK(rep.status == 200);
    CHECK(rep.existed);
    CHECK(rep.changed);
    CHECK(known.find(phone.key) == nullptr);
    CHECK(known.find(other.key) != nullptr); // only that key
    CHECK(try_reconnect(known, phone, 20) == ReconnectVerdict::UnknownDevice);

    // The same answer when the key is not there, so DELETE cannot probe the list.
    const auto again = known_device_route(known, true, known_body(phone.key), 30);
    CHECK(again.status == 200);
    CHECK(again.body == rep.body);
    CHECK_FALSE(again.changed);
}

TEST_CASE("known-device: a bad key or body is 400 and changes nothing", "[HubPairing][known_device]")
{
    Phone        phone;
    KnownDevices known;
    std::string  off_curve(65, '\x01');
    off_curve[0] = '\x04'; // the right shape, but not a point on P-256
    std::string  raw;
    REQUIRE(b64url_decode(phone.key, raw));
    for (const std::string& body : { std::string("not json"), std::string("[]"), std::string("{}"), std::string("{\"key\":42}"),
                                     known_body("not-a-key"), known_body(b64url_encode(std::string(65, '\x05'))),
                                     known_body(b64url_encode(off_curve)), known_body(b64url_encode(raw.substr(0, 33))),
                                     known_body(phone.key + "AAAA") }) {
        for (bool remove : { false, true }) {
            const auto rep = known_device_route(known, remove, body, 0);
            CHECK(rep.status == 400);
            CHECK_FALSE(rep.changed);
            CHECK(rep.body.find("\"error\"") != std::string::npos);
        }
    }
    CHECK(known.entries().empty());
    CHECK(known_device_route(known, false, "not json", 0).body == "{\"error\":\"bad_json\"}");
    CHECK(known_device_route(known, false, known_body("not-a-key"), 0).body == "{\"error\":\"bad_key\"}");
}

TEST_CASE("known-device: the list stays capped", "[HubPairing][known_device]")
{
    KnownDevices             known;
    std::vector<std::string> keys;
    for (size_t i = 0; i < MAX_KNOWN_DEVICES; ++i) {
        Phone p;
        keys.push_back(p.key);
        REQUIRE(known_device_route(known, false, known_body(p.key, "p"), (long long) i + 10).status == 200);
    }
    CHECK(known.entries().size() == MAX_KNOWN_DEVICES);
    // Refreshing the first one keeps it; the next new phone pushes out the least recently seen.
    REQUIRE(known_device_route(known, false, known_body(keys[0], "p"), 1000).status == 200);
    Phone extra;
    REQUIRE(known_device_route(known, false, known_body(extra.key, "new"), 2000).status == 200);
    CHECK(known.entries().size() == MAX_KNOWN_DEVICES);
    CHECK(known.find(keys[0]) != nullptr);
    CHECK(known.find(keys[1]) == nullptr);
    CHECK(known.find(extra.key) != nullptr);
}

TEST_CASE("known-device: the route sits behind the normal token gate", "[HubPairing][known_device]")
{
    const std::string              token = "AbCdEfGhIjKlMnOpQrStUvWxYz012345";
    const std::vector<std::string> old   = { "OldOldOldOldOldOldOldOldOldOld01" };
    std::string                    rest;
    // Right token: through to the route, from the LAN with phone access on or from loopback.
    CHECK(phone_route_gate("/r/" + token + "/known-device", token, old, true, false, rest) == PhoneGate::Ok);
    CHECK(rest == "/known-device");
    CHECK(phone_route_gate("/r/" + token + "/known-device", token, old, false, true, rest) == PhoneGate::Ok);
    // Phone access off: the LAN gets the plain 404.
    CHECK(phone_route_gate("/r/" + token + "/known-device", token, old, false, false, rest) == PhoneGate::NotFound);
    CHECK(rest.empty());
    // Wrong token: 404; a replaced link: the replaced-link page; neither reaches the route.
    CHECK(phone_route_gate("/r/" + token.substr(1) + "x/known-device", token, old, true, false, rest) == PhoneGate::NotFound);
    CHECK(phone_route_gate("/r//known-device", token, old, true, false, rest) == PhoneGate::NotFound);
    CHECK(phone_route_gate("/known-device", token, old, true, false, rest) == PhoneGate::NotFound);
    CHECK(phone_route_gate("/r/" + old[0] + "/known-device", token, old, true, false, rest) == PhoneGate::ReplacedLink);
    CHECK(phone_route_gate("/r/" + old[0] + "/known-device", token, old, false, false, rest) == PhoneGate::NotFound);
    CHECK(rest.empty());
    // No path after the token: Ok with an empty rest (the server redirects to the slash).
    CHECK(phone_route_gate("/r/" + token, token, old, true, false, rest) == PhoneGate::Ok);
    CHECK(rest.empty());
}

TEST_CASE("the macOS app may announce the hub: its service type is in both Info.plist templates", "[HubPairing]")
{
    // macOS's Local Network privacy refuses a DNS-SD registration whose type the app's Info.plist
    // does not list in NSBonjourServices (DNSServiceRegister: kDNSServiceErr_NoAuth, -65555), so
    // without it the Mac hub is never on the LAN for the phone to find.
    const std::string root = std::string(SLIC3R_TEST_RESOURCES_DIR) + "/..";
    const std::string want = std::string("<string>") + SERVICE_TYPE + "</string>";
    for (const char* rel : { "/cmake/modules/MacOSXBundleInfo.plist.in", "/src/dev-utils/platform/osx/Info.plist.in" }) {
        INFO(rel);
        std::ifstream f(root + rel);
        REQUIRE(f.good());
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string plist = ss.str();
        const size_t      key   = plist.find("<key>NSBonjourServices</key>");
        REQUIRE(key != std::string::npos);
        const size_t end = plist.find("</array>", key);
        REQUIRE(end != std::string::npos);
        CHECK(plist.find(want, key) < end);
    }
}

TEST_CASE("a failed announcement is started again on the next tick", "[HubPairing]")
{
    // macOS refuses the registration until Local Network access is allowed; nothing else changes then.
    CHECK(announce_due(true, false, false));       // same announcement, the last start failed: retry
    CHECK(announce_due(true, true, true));         // changed: restart
    CHECK(announce_due(true, true, false));
    CHECK_FALSE(announce_due(true, false, true));  // unchanged and live: nothing to do
    CHECK_FALSE(announce_due(false, true, false)); // not wanted: never started
    CHECK_FALSE(announce_due(false, false, false));
}
