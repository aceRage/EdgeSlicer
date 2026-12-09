// MCP port phase 2 (OrcaSlicer #17819; tests/design_orca_mcp_port.md, D16 and section 11): in agent test mode the
// HTTP chokepoint, Http::priv::http_perform, opens no connection to a host other than this computer. Nothing here
// touches the network: the request to the TEST-NET address is refused before curl runs, which the callback proves
// by carrying the refusal text and by returning at once.

#include <catch2/catch.hpp>

#include "libslic3r/AgentTestMode.hpp"
#include "slic3r/Utils/Http.hpp"

#include <chrono>
#include <string>

using namespace Slic3r;

TEST_CASE("Agent test mode: an HTTP request to another host is refused through the error callback", "[AgentTestMode][Http]")
{
    AgentTestMode::ScopedForTests on;
    const unsigned long before = AgentTestMode::refused_count();

    for (const char* url : {"http://192.0.2.1/", "https://example.invalid/update", "http://127.0.0.1@192.0.2.1/"}) {
        bool        completed = false;
        std::string error;
        unsigned    status = 999;
        const auto  start  = std::chrono::steady_clock::now();
        Http::get(url)
            .on_complete([&](std::string, unsigned) { completed = true; })
            .on_error([&](std::string, std::string err, unsigned http_status) {
                error  = std::move(err);
                status = http_status;
            })
            .perform_sync();
        INFO(url);
        CHECK_FALSE(completed);
        CHECK(error == AgentTestMode::refusal("HTTP request to another host"));
        CHECK(status == 0);
        // No connection attempt: 192.0.2.1 would otherwise hang until the connect timeout.
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(2));
    }
    CHECK(AgentTestMode::refused_count() == before + 3);
}
