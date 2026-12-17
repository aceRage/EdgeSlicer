// Edge: regression tests for what EdgeSlicer changes in the automation core ported from OrcaSlicer #17819.
#include <catch2/catch.hpp>

#include "automation_test_utils.hpp"
#include "slic3r/GUI/Mcp/McpHttpServer.hpp"
#include "slic3r/GUI/Mcp/McpOptions.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address_v4.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/system/error_code.hpp>

#include <cstdint>
#include <string>

using namespace Slic3r::GUI::Mcp;
namespace net = boost::asio;
using tcp     = net::ip::tcp;

TEST_CASE("Edge: the MCP port is ephemeral by default and never our page server's", "[Mcp][Edge]")
{
    // 13619 is PAGE_HTTP_PORT and 13618 LOCALHOST_PORT (src/slic3r/GUI/HttpServer.hpp); upstream's default is 13619.
    CHECK(kDefaultPort == 0);
    CHECK(McpLaunchOptions().port == 0);
    CHECK_FALSE(McpLaunchOptions().enable);
}

TEST_CASE("Edge: the server names itself EdgeSlicer", "[Mcp][Edge]")
{
    const ServerInfo defaults;
    CHECK(defaults.name == "edgeslicer");
    CHECK(defaults.title == "EdgeSlicer");

    const ServerInfo info = server_info();
    CHECK(info.name == "edgeslicer");
    CHECK(info.title == "EdgeSlicer");
    CHECK_FALSE(info.version.empty());
    CHECK(info.instructions.rfind("EdgeSlicer", 0) == 0);
}

TEST_CASE("Edge: a file saved without a name carries EdgeSlicer's name", "[Mcp][Edge]")
{
    ScopedTemporaryDir            dir("edge-mcp");
    const boost::filesystem::path file = timestamped_path(dir.path(), "screenshot", ".png");
    CHECK(file.parent_path() == dir.path());
    CHECK(file.filename().string().rfind("EdgeSlicer-screenshot-", 0) == 0);
    CHECK(file.extension() == ".png");
}

TEST_CASE("Edge: the MCP listener's port can't be bound a second time, with address reuse asked for either", "[Mcp][Edge]")
{
    McpHttpServer server("test-token", [](const PostRequest&) { return PostReply{}; });
    std::string   error;
    REQUIRE(server.start(0, error));
    const std::uint16_t port = server.port();
    REQUIRE(port != 0);

    // On Windows a socket that sets SO_REUSEADDR binds a port another socket listens on, unless the listener asked
    // for exclusive use; that is how any local process could take the page server's port over.
    for (const bool reuse : {false, true}) {
        net::io_context           ioc;
        tcp::acceptor             second(ioc);
        boost::system::error_code ec;
        second.open(tcp::v4(), ec);
        REQUIRE_FALSE(ec);
        if (reuse) {
            second.set_option(tcp::acceptor::reuse_address(true), ec);
            REQUIRE_FALSE(ec);
        }
        second.bind(tcp::endpoint(net::ip::address_v4::loopback(), port), ec);
        if (!ec)
            second.listen(net::socket_base::max_listen_connections, ec);
        CHECK(ec.value() != 0);
    }
    server.stop();
}
