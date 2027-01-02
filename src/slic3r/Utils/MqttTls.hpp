#ifndef slic3r_MqttTls_hpp_
#define slic3r_MqttTls_hpp_

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

// One MQTT 3.1.1 connection over TLS with a client certificate (Boost.Asio and OpenSSL).
//
// TLS 1.2 or newer; the broker's certificate must chain to a root this computer trusts (on Windows its ROOT store), or to
// Config::ca_pem for this one connection, and must be issued to the very host that was asked for. There is no way to turn
// that off. Certificate and key are read from memory and never stored.
//
// Nothing is ever sent late: a packet waits for no reconnect, nothing is sent twice, and settle() says for each message
// whether it can have left this computer. When it may have, and the broker has not confirmed it, the connection is cut, so
// that what still sits in it does not arrive after its sender has given up.

namespace Slic3r {

class MqttTls
{
public:
    enum class Fault {
        None,
        Address,     // not a host name this computer may connect to
        Unreachable,
        TimedOut,
        Untrusted,   // the broker's certificate has no trusted root, or is over
        OtherName,   // the broker's certificate is issued to another host
        Unreadable,  // our own certificate or its key
        Certificate, // the broker did not take our certificate
        Refused,     // the broker did not let the client in
        Broken,      // the connection ended
        Stopped,     // the caller did not want it any more
    };
    struct Config
    {
        std::string host;
        uint16_t    port { 8883 };
        std::string client_id;
        std::string cert_pem, key_pem; // ours; wiped by whoever made them
        std::string ca_pem;            // further roots for this broker, "" = none
        std::string test_roots_pem;    // as ca_pem, and only looked at when `host` is this computer
        int         keep_alive_s { 30 };
        int         silence_ms { 45000 }; // not a word from the broker for this long, pings included: broken
        int         connect_ms { 12000 }; // all of it: name, connection, handshake, the broker's yes
        int         write_ms { 10000 };   // one packet
        std::function<bool()> wanted;     // asked about once a second, on the connection's thread; no = close()
    };
    // On the connection's own thread; must not wait for anything.
    using OnMessage = std::function<void(const std::string& topic, const std::string& payload)>;

    // Blocks for up to connect_ms. nullptr: `fault` says why. `stop` is asked now and then.
    static std::unique_ptr<MqttTls> open(const Config& config, OnMessage on_message, std::function<void()> on_end, const std::function<bool()>& stop,
                                         Fault& fault);
    ~MqttTls(); // cuts the connection
    MqttTls(const MqttTls&)            = delete;
    MqttTls& operator=(const MqttTls&) = delete;

    bool  alive() const;
    Fault fault() const; // why it ended

    enum class Heard { Yes, No, NoAnswer, Broken };
    Heard subscribe(const std::string& topic, int timeout_ms);

    // Puts a message (QoS 1) in the queue; 0 = the connection has ended and nothing was sent.
    uint64_t publish(const std::string& topic, const std::string& payload);
    enum class Left {
        Nothing, // no byte of it has left, and none will
        Maybe,   // the broker did not confirm it: the connection has been cut
        Yes,     // the broker has it
    };
    // Ends the wait for a message: what became of it. Once per message.
    Left settle(uint64_t ticket);
    // Ends it because the other side has answered: nothing is cut.
    void answered(uint64_t ticket);

    // Says goodbye to the broker, then ends. What was still queued is dropped.
    void close();
    void cut();

    struct Impl;

private:
    explicit MqttTls(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> m_impl;
};

} // namespace Slic3r

#endif
