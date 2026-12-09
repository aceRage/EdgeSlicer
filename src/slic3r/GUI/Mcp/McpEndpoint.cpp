#include "McpEndpoint.hpp"

#include "AutomationRuntime.hpp"
#include "McpHttpServer.hpp"
#include "McpPaths.hpp"
#include "McpProtocol.hpp"
#include "McpToken.hpp"

#include "slic3r/GUI/CommandTypes.hpp"

#include "libslic3r/Utils.hpp"
#include "libslic3r/libslic3r.h"

#include <boost/log/trivial.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#ifdef _WIN32
#include <process.h>
#define getpid _getpid
#else
#include <unistd.h>
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

// HTTP request threads can outlive the server they came from; they reach the protocol through this gate, which
// drain() closes before the endpoint goes away.
struct RequestGate
{
    std::mutex              mutex;
    std::condition_variable cv;
    McpProtocol*            protocol = nullptr;
    int                     active   = 0;
};

using nlohmann::json;

namespace {

std::string shutting_down_reply()
{
    return json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32603}, {"message", "EdgeSlicer is shutting down"}}}}.dump();
}

} // namespace

McpEndpoint::McpEndpoint(AutomationRuntime& runtime) : m_runtime(runtime) {}

McpEndpoint::~McpEndpoint() { close(); }

bool McpEndpoint::serving() const { return m_http != nullptr && m_http->running(); }

uint16_t McpEndpoint::port() const { return m_http ? m_http->port() : 0; }

bool McpEndpoint::open(int port, std::string& err)
{
    if (serving())
        return true;

    std::string token;
    if (const char* env = boost::nowide::getenv("EDGE_MCP_TOKEN"); env != nullptr && *env != '\0') {
        token          = env;
        m_token_source = "EDGE_MCP_TOKEN";
    } else {
        token          = load_or_create_token(path_from_utf8(data_dir()), err);
        m_token_source = "file";
    }
    if (token.empty()) {
        err = "MCP server: no token (" + err + ")";
        return false;
    }

    // Request threads of an endpoint closed earlier may still be using the protocol object.
    if (!m_protocol) {
        m_protocol       = std::make_unique<McpProtocol>(m_runtime.catalog(), m_runtime.core(), server_info());
        m_gate           = std::make_shared<RequestGate>();
        m_gate->protocol = m_protocol.get();
    }
    m_http = std::make_unique<McpHttpServer>(token, [gate = m_gate](const PostRequest& r) -> PostReply {
        McpProtocol* protocol = nullptr;
        {
            std::lock_guard<std::mutex> lock(gate->mutex);
            protocol = gate->protocol;
            if (protocol == nullptr)
                return {503, shutting_down_reply()};
            ++gate->active;
        }
        struct Leave
        {
            RequestGate& gate;
            ~Leave()
            {
                {
                    std::lock_guard<std::mutex> lock(gate.mutex);
                    --gate.active;
                }
                gate.cv.notify_all();
            }
        } leave{*gate};
        return protocol->handle_post(r);
    });
    // The client scope opens before the port does: a request that arrives at once must find it open.
    m_runtime.open_client_scope();
    if (!m_http->start(uint16_t(port), err)) {
        err = "MCP server: cannot listen on 127.0.0.1:" + std::to_string(port) + " (" + err + ")";
        m_http.reset();
        m_runtime.close_client_scope();
        BOOST_LOG_TRIVIAL(error) << err;
        return false;
    }

    m_discovery_error.clear();
    if (!write_discovery(path_from_utf8(data_dir()),
                         {{"url", "http://127.0.0.1:" + std::to_string(m_http->port()) + "/mcp"},
                          {"port", m_http->port()},
                          {"pid", int(getpid())},
                          {"version", Snapmaker_VERSION},
                          {"token", token}},
                         m_discovery_error))
        // Serving anyway: a client configured with the URL and token still connects; the launcher, which needs
        // the file, sees the reason in app_state.
        BOOST_LOG_TRIVIAL(warning) << "MCP server: " << m_discovery_error;
    BOOST_LOG_TRIVIAL(info) << "MCP server listening on http://127.0.0.1:" << m_http->port() << "/mcp";
    return true;
}

void McpEndpoint::close()
{
    m_runtime.close_client_scope();
    if (!m_http)
        return;
    // Requests in flight may be waiting on the UI thread, which is running this; drain() waits for
    // them before the endpoint goes away.
    m_http->stop(false);
    m_http.reset();
    remove_discovery(path_from_utf8(data_dir()));
    BOOST_LOG_TRIVIAL(info) << "MCP server endpoint closed";
}

bool McpEndpoint::drain(std::chrono::milliseconds timeout)
{
    if (!m_gate)
        return true;
    std::unique_lock<std::mutex> lock(m_gate->mutex);
    // A request that comes after this gets 503 rather than the protocol.
    m_gate->protocol = nullptr;
    return m_gate->cv.wait_for(lock, timeout, [this] { return m_gate->active == 0; });
}

json McpEndpoint::describe() const
{
    json out{{"serving", serving()}};
    if (serving()) {
        out["port"]           = port();
        out["url"]            = "http://127.0.0.1:" + std::to_string(port()) + "/mcp";
        out["token_source"]   = m_token_source;
        out["token_file"]     = path_to_utf8(mcp_dir(path_from_utf8(data_dir())) / "token");
        out["discovery_file"] = path_to_utf8(discovery_path(path_from_utf8(data_dir())));
        if (!m_discovery_error.empty())
            out["discovery_error"] = m_discovery_error;
    }
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
