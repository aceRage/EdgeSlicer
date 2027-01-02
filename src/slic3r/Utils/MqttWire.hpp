#ifndef slic3r_MqttWire_hpp_
#define slic3r_MqttWire_hpp_

#include <cstddef>
#include <cstdint>
#include <string>

// The packets of MQTT 3.1.1 that talking to a printer through its account's broker takes, as bytes and back. No
// connection and no state (MqttTls has those), so that every rule about hostile input can be tested by itself.
//
// Ported from crates/edge-devices/src/snapmaker/mqtt.rs of EdgeSlicerRS (the same owner's, AGPL-3.0).

namespace Slic3r {
namespace MqttWire {

// The largest packet taken: a printer's answer is a few KB.
constexpr size_t LARGEST = 4u * 1024 * 1024;

// A clean session: the broker keeps nothing for a client that is gone. No will, no name, no password.
std::string connect(const std::string& client_id, uint16_t keep_alive_s);
std::string subscribe(uint16_t packet, const std::string& topic);                            // QoS 1
std::string publish(uint16_t packet, const std::string& topic, const std::string& payload); // QoS 1, not retained, never a repeat
std::string acknowledge(uint16_t packet);
std::string ping();
std::string disconnect();

enum class Cut {
    Packet, // `frame` is the first packet of the bytes
    More,   // not all of it is there yet
    Broken, // not MQTT, or larger than LARGEST
};
struct Frame
{
    uint8_t first { 0 };
    size_t  body { 0 }; // where the body begins, and its length
    size_t  length { 0 };
    size_t  whole() const { return body + length; }
};
Cut cut(const char* bytes, size_t size, Frame& frame);

struct Packet
{
    enum Kind { ConnAck, SubAck, PubAck, Message, Other } kind { Other };
    int         code { 0 };     // ConnAck: 0 = taken
    uint16_t    id { 0 };       // SubAck, PubAck; Message: 0 = none to acknowledge
    bool        taken { false }; // SubAck
    std::string topic, payload; // Message
};
// False: the packet breaks the rules, and the connection is not to be used further.
bool read(uint8_t first, const char* body, size_t size, Packet& out);

} // namespace MqttWire
} // namespace Slic3r

#endif
