#pragma once

#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

class AutomationRuntime;
class McpHttpServer;
class McpProtocol;
template<class T> class McpRequestGate;

// The MCP server, the automation runtime's front end: HTTP on the loopback, the protocol, the request gate, the
// token and the discovery file. It reaches the runtime's core through the protocol and holds the runtime by
// reference; the runtime does not know it. GUI_App owns it, opens it once the runtime has started, closes it before
// the runtime stops and destroys it first.
//
// Edge, the MCP port: OrcaSlicer's McpEndpoint (#17819) without the takeover of a port another window
// holds. EdgeSlicer serves only with --mcp, on a scratch data folder of its own and on a port the system picks
// (0) unless --mcp-port names one, so two copies never want the same port. The token comes from EDGE_MCP_TOKEN or
// <datadir>/mcp/token, and the port in use is published in <datadir>/mcp/server.json.
class McpEndpoint
{
public:
    // `instance`: the --mcp-instance name, "" for none. It picks the discovery file (McpToken.hpp).
    explicit McpEndpoint(AutomationRuntime& runtime, std::string instance = {});
    McpEndpoint(const McpEndpoint&)            = delete;
    McpEndpoint& operator=(const McpEndpoint&) = delete;
    // Closes it. The owner drains first.
    ~McpEndpoint();

    // Opens HTTP on 127.0.0.1:`port` (0: a port the system picks) and opens the runtime's client scope. False
    // with `err` set when it cannot listen. UI thread.
    bool open(int port, std::string& err);
    // Closes the socket, removes the discovery file and closes the runtime's client scope. The request gate stays
    // for requests in flight. UI thread.
    void close();
    // close() for good, when the application starts to shut down: from this call on no request reaches the
    // protocol (one already inside it finishes; drain() waits for it) and open() refuses.
    void shut_down();
    // After close(): waits until no request thread is inside the protocol; false when one still is after
    // `timeout`, and the endpoint and the runtime must then be leaked. An endpoint that has been drained does not
    // serve again: a later request gets 503.
    bool drain(std::chrono::milliseconds timeout);

    bool     serving() const;
    uint16_t port() const;
    // Where the token in use comes from: "file" or "EDGE_MCP_TOKEN".
    const std::string& token_source() const { return m_token_source; }

    // {serving} and, while serving, {port, url, token_source, token_file, discovery_file, discovery_error?, instance?}.
    nlohmann::json describe() const;

private:
    AutomationRuntime& m_runtime;
    const std::string  m_instance;

    std::string m_token_source;
    std::string m_discovery_error;

    // Made by the first open() and kept across close(): request threads of an endpoint closed earlier may still be
    // inside the protocol, which they reach through the gate.
    std::unique_ptr<McpProtocol>   m_protocol;
    using RequestGate = McpRequestGate<McpProtocol>;
    std::shared_ptr<RequestGate>   m_gate;
    bool                           m_final { false };
    std::unique_ptr<McpHttpServer> m_http;
};

}}} // namespace Slic3r::GUI::Mcp
