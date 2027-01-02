#include "MqttWire.hpp"

namespace Slic3r {
namespace MqttWire {

static void put16(std::string& out, size_t n)
{
    out.push_back(char((n >> 8) & 0xff));
    out.push_back(char(n & 0xff));
}

static void put_text(std::string& out, const std::string& text)
{
    const size_t n = text.size() < 0xffff ? text.size() : 0xffff;
    put16(out, n);
    out.append(text, 0, n);
}

static std::string packet(uint8_t first, const std::string& body)
{
    std::string out(1, char(first));
    size_t      n = body.size();
    do {
        uint8_t b = uint8_t(n & 0x7f);
        n >>= 7;
        out.push_back(char(n > 0 ? b | 0x80 : b));
    } while (n > 0);
    return out + body;
}

std::string connect(const std::string& client_id, uint16_t keep_alive_s)
{
    std::string body;
    put_text(body, "MQTT");
    body.push_back(4);    // 3.1.1
    body.push_back(0x02); // a clean session
    put16(body, keep_alive_s);
    put_text(body, client_id);
    return packet(0x10, body);
}

std::string subscribe(uint16_t id, const std::string& topic)
{
    std::string body;
    put16(body, id);
    put_text(body, topic);
    body.push_back(1);
    return packet(0x82, body);
}

std::string publish(uint16_t id, const std::string& topic, const std::string& payload)
{
    std::string body;
    body.reserve(topic.size() + payload.size() + 4);
    put_text(body, topic);
    put16(body, id);
    body += payload;
    return packet(0x32, body);
}

std::string acknowledge(uint16_t id)
{
    std::string body;
    put16(body, id);
    return packet(0x40, body);
}

std::string ping() { return packet(0xc0, {}); }
std::string disconnect() { return packet(0xe0, {}); }

Cut cut(const char* bytes, size_t size, Frame& frame)
{
    if (size < 2)
        return Cut::More;
    size_t length = 0;
    for (size_t i = 0; i < 4; ++i) {
        if (1 + i >= size)
            return Cut::More;
        const uint8_t b = uint8_t(bytes[1 + i]);
        length |= size_t(b & 0x7f) << (7 * i);
        if (length > LARGEST)
            return Cut::Broken;
        if ((b & 0x80) == 0) {
            frame.first  = uint8_t(bytes[0]);
            frame.body   = 2 + i;
            frame.length = length;
            return size - frame.body >= length ? Cut::Packet : Cut::More;
        }
    }
    return Cut::Broken; // a length of five bytes
}

bool read(uint8_t first, const char* body, size_t size, Packet& out)
{
    out = Packet();
    const auto at = [body](size_t i) { return uint8_t(body[i]); };
    switch (first >> 4) {
    case 2: // CONNACK
        if (size < 2)
            return false;
        out.kind = Packet::ConnAck;
        out.code = at(1);
        return true;
    case 3: { // PUBLISH
        const int qos = (first >> 1) & 3;
        if (qos > 1 || size < 2) // nothing is subscribed to at QoS 2
            return false;
        const size_t name = (size_t(at(0)) << 8) | at(1);
        size_t       from = 2 + name;
        if (from > size)
            return false;
        out.topic.assign(body + 2, name);
        if (qos == 1) {
            if (size - from < 2)
                return false;
            out.id = uint16_t((at(from) << 8) | at(from + 1));
            if (out.id == 0)
                return false;
            from += 2;
        }
        out.payload.assign(body + from, size - from);
        out.kind = Packet::Message;
        return true;
    }
    case 4: // PUBACK
        if (size < 2)
            return false;
        out.kind = Packet::PubAck;
        out.id   = uint16_t((at(0) << 8) | at(1));
        return true;
    case 9: // SUBACK
        if (size < 2)
            return false;
        out.kind  = Packet::SubAck;
        out.id    = uint16_t((at(0) << 8) | at(1));
        out.taken = size > 2;
        for (size_t i = 2; i < size; ++i)
            out.taken = out.taken && at(i) <= 2;
        return true;
    default: return true;
    }
}

} // namespace MqttWire
} // namespace Slic3r
