#pragma once

#include "PluginIpcProtocol.hpp"

#include <nlohmann/json.hpp>

#include <string>
#include <vector>

namespace Slic3r::plugin_ipc {

// Bidirectional length-prefixed JSON channel over a POSIX socketpair fd or a Windows named pipe.
class Channel
{
public:
    Channel() = default;
    Channel(const Channel&)            = delete;
    Channel& operator=(const Channel&) = delete;
    Channel(Channel&& other) noexcept;
    Channel& operator=(Channel&& other) noexcept;
    ~Channel() { close(); }

#ifdef _WIN32
    static Channel from_windows_handle(void* handle);
#else
    static Channel from_posix_fd(int fd);
#endif

    bool valid() const;
    void close();

    // timeout_ms < 0 waits forever. 0 is a non-blocking probe.
    // A read that times out ("truncated IPC message") keeps what arrived of the message: the next
    // read_json goes on from there, so waiting in short slices never loses a byte.
    bool write_json(const nlohmann::json& message, int timeout_ms, std::string& error);
    bool read_json(nlohmann::json& message, int timeout_ms, std::string& error);

    // At least one byte can be read now (never blocks, never consumes).
    bool has_pending_data() const;
    // Wakes a read blocked on another thread (it fails); used to stop a reader thread.
    void cancel_pending_io();

    // Closed-pipe / peer-gone after a successful open.
    bool peer_closed() const { return m_peer_closed; }

private:
    bool write_all(const uint8_t* data, size_t size, int timeout_ms, std::string& error);
    // Fills data from `offset` on; `offset` counts what is there, also when it fails.
    bool read_all(uint8_t* data, size_t size, size_t& offset, int timeout_ms, std::string& error);

#ifdef _WIN32
    void* m_handle = nullptr;
#else
    int m_fd = -1;
#endif
    bool m_peer_closed = false;
    // The message being read: length and body, the first m_rx_got bytes received.
    std::vector<uint8_t> m_rx;
    size_t               m_rx_got = 0;
};

} // namespace Slic3r::plugin_ipc
