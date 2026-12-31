#include "McpEndpoint.hpp"

#include "AutomationRuntime.hpp"
#include "McpHttpServer.hpp"
#include "McpPaths.hpp"
#include "McpProtocol.hpp"
#include "McpRequestGate.hpp"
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

using nlohmann::json;

namespace {

std::string shutting_down_reply()
{
    return json{{"jsonrpc", "2.0"}, {"id", nullptr}, {"error", {{"code", -32603}, {"message", "EdgeSlicer is shutting down"}}}}.dump();
}

} // namespace

McpEndpoint::McpEndpoint(AutomationRuntime& runtime, std::string instance) : m_runtime(runtime), m_instance(std::move(instance)) {}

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
    // The token and the discovery file are in <datadir>/mcp. Where that folder cannot be made this user's alone
    // (a drive without access lists), other users of this computer could read them: say so, and go on.
    if (const std::string why = mcp_dir_private_error(path_from_utf8(data_dir())); !why.empty())
        BOOST_LOG_TRIVIAL(warning) << "MCP server: " << why;
    if (token.empty()) {
        err = "MCP server: no token (" + err + ")";
        return false;
    }

    // Request threads of an endpoint closed earlier may still be using the protocol object.
    if (m_final) {
        err = "MCP server: the endpoint was shut down and does not serve again";
        return false;
    }
    if (!m_protocol) {
        m_protocol = std::make_unique<McpProtocol>(m_runtime.catalog(), m_runtime.core(), server_info());
        m_gate     = std::make_shared<RequestGate>();
    }
    m_gate->set(m_protocol.get());
    m_http = std::make_unique<McpHttpServer>(token, [gate = m_gate](const PostRequest& r) -> PostReply {
        RequestGate::Pass pass(*gate);
        if (pass.get() == nullptr)
            return {503, shutting_down_reply()};
        return pass.get()->handle_post(r);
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
                         m_discovery_error, m_instance))
        // Serving anyway: a client configured with the URL and token still connects; the launcher, which needs
        // the file, sees the reason in app_state.
        BOOST_LOG_TRIVIAL(warning) << "MCP server: " << m_discovery_error;
    BOOST_LOG_TRIVIAL(info) << "MCP server listening on http://127.0.0.1:" << m_http->port() << "/mcp";
    return true;
}

void McpEndpoint::shut_down()
{
    m_final = true;
    // First, so a request that was accepted but has not reached the protocol yet gets 503.
    if (m_gate)
        m_gate->shut();
    close();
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
    remove_discovery(path_from_utf8(data_dir()), m_instance);
    BOOST_LOG_TRIVIAL(info) << "MCP server endpoint closed";
}

bool McpEndpoint::drain(std::chrono::milliseconds timeout)
{
    m_final = true;
    // A request that comes after this gets 503 rather than the protocol.
    return !m_gate || m_gate->wait_idle(timeout);
}

json McpEndpoint::describe() const
{
    json out{{"serving", serving()}};
    if (serving()) {
        out["port"]           = port();
        out["url"]            = "http://127.0.0.1:" + std::to_string(port()) + "/mcp";
        out["token_source"]   = m_token_source;
        out["token_file"]     = path_to_utf8(mcp_dir(path_from_utf8(data_dir())) / "token");
        out["discovery_file"] = path_to_utf8(discovery_path(path_from_utf8(data_dir()), m_instance));
        if (!m_instance.empty())
            out["instance"] = m_instance;
        if (!m_discovery_error.empty())
            out["discovery_error"] = m_discovery_error;
    }
    return out;
}

}}} // namespace Slic3r::GUI::Mcp
