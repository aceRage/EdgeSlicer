// MQTT 3.1.1 as bytes (MqttWire): the packets that are written, those that are read, and what happens with bytes that are
// neither. The vectors are those of the crate this was ported from.

#include <catch2/catch.hpp>

#include "slic3r/Utils/MqttWire.hpp"

#include <random>
#include <string>

using namespace Slic3r::MqttWire;

static std::string bytes(std::initializer_list<int> list)
{
    std::string out;
    for (int b : list)
        out.push_back(char(b));
    return out;
}

TEST_CASE("MQTT: the packets that are sent", "[MqttWire]")
{
    CHECK(connect("ab", 30) == bytes({ 0x10, 0x0e, 0, 4, 'M', 'Q', 'T', 'T', 4, 2, 0, 0x1e, 0, 2, 'a', 'b' }));
    CHECK(subscribe(258, "t") == bytes({ 0x82, 6, 1, 2, 0, 1, 't', 1 }));
    CHECK(acknowledge(0x0102) == bytes({ 0x40, 2, 1, 2 }));
    CHECK(ping() == bytes({ 0xc0, 0 }));
    CHECK(disconnect() == bytes({ 0xe0, 0 }));
    const std::string long_one = publish(7, "t", std::string(200, 9));
    CHECK(long_one.size() == 208);
    CHECK(long_one.substr(0, 8) == bytes({ 0x32, 0xcd, 0x01, 0, 1, 't', 0, 7 }));
}

TEST_CASE("MQTT: packets are cut from the stream as they come in", "[MqttWire]")
{
    const std::string stream = publish(9, "a/b", "hello") + acknowledge(3);
    Frame             f;
    for (size_t n = 0; n < stream.size() - 4; ++n)
        if (cut(stream.data(), n, f) != Cut::More)
            FAIL_CHECK("a packet out of " << n << " bytes");
    REQUIRE(cut(stream.data(), stream.size(), f) == Cut::Packet);
    Packet p;
    REQUIRE(read(f.first, stream.data() + f.body, f.length, p));
    CHECK(p.kind == Packet::Message);
    CHECK(p.id == 9);
    CHECK(p.topic == "a/b");
    CHECK(p.payload == "hello");
    const std::string rest = stream.substr(f.whole());
    REQUIRE(cut(rest.data(), rest.size(), f) == Cut::Packet);
    REQUIRE(read(f.first, rest.data() + f.body, f.length, p));
    CHECK(p.kind == Packet::PubAck);
    CHECK(p.id == 3);
}

TEST_CASE("MQTT: a length that is too large, or no length, ends it", "[MqttWire]")
{
    Frame             f;
    const std::string five = bytes({ 0x30, 0x80, 0x80, 0x80, 0x80, 0x01 }), large = bytes({ 0x30, 0xff, 0xff, 0xff, 0x7f });
    CHECK(cut(five.data(), five.size(), f) == Cut::Broken);
    CHECK(cut(large.data(), large.size(), f) == Cut::Broken); // 256 MB: refused before any of it is stored
}

TEST_CASE("MQTT: answers that break the rules are refused", "[MqttWire]")
{
    Packet     p;
    const auto reads = [&p](int first, const std::string& body) { return read(uint8_t(first), body.data(), body.size(), p); };
    CHECK_FALSE(reads(0x20, bytes({ 0 })));
    CHECK_FALSE(reads(0x40, bytes({ 1 })));
    CHECK_FALSE(reads(0x90, ""));
    CHECK_FALSE(reads(0x30, bytes({ 0, 9, 'a' })));          // a topic longer than the packet
    CHECK_FALSE(reads(0x32, bytes({ 0, 1, 'a', 7 })));       // half a packet id
    CHECK_FALSE(reads(0x32, bytes({ 0, 1, 'a', 0, 0 })));    // packet id 0
    CHECK_FALSE(reads(0x34, bytes({ 0, 1, 'a', 0, 1 })));    // QoS 2
    REQUIRE(reads(0x90, bytes({ 0, 5, 0x80 })));
    CHECK_FALSE(p.taken);
    REQUIRE(reads(0x90, bytes({ 0, 5, 1 })));
    CHECK(p.taken);
    REQUIRE(reads(0x20, bytes({ 0, 5 })));
    CHECK(p.code == 5);
}

TEST_CASE("MQTT: random and damaged bytes never read past the end", "[MqttWire]")
{
    std::mt19937      random(4711);
    const std::string good = publish(77, "FAKE0001/response", "{\"id\":1}") + subscribe(1, "x") + acknowledge(2);
    size_t            packets = 0;
    for (int round = 0; round < 20000; ++round) {
        std::string s;
        if (round % 2) {
            s = good;
            for (int i = 0; i < 3; ++i)
                s[random() % s.size()] = char(random());
            s.resize(random() % (s.size() + 1));
        } else {
            s.resize(random() % 40);
            for (char& c : s)
                c = char(random());
        }
        s.shrink_to_fit();
        size_t at = 0;
        Frame  f;
        while (cut(s.data() + at, s.size() - at, f) == Cut::Packet) {
            REQUIRE(at + f.whole() <= s.size());
            Packet p;
            if (!read(f.first, s.data() + at + f.body, f.length, p))
                break;
            REQUIRE(p.topic.size() + p.payload.size() <= f.length);
            at += f.whole();
            ++packets;
        }
    }
    CHECK(packets > 0);
}
