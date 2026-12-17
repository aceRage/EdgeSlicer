// MCP port (OrcaSlicer #17819), EdgeSlicer's own: the gate that keeps a request from reaching the protocol once
// shutdown has started, and that tells the owner when the last request has returned.
#include <catch2/catch.hpp>

#include "slic3r/GUI/Mcp/McpRequestGate.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

using Slic3r::GUI::Mcp::McpRequestGate;
using namespace std::chrono_literals;

TEST_CASE("Request gate: nothing is handed out before a target is set or after shut()", "[mcp][gate]")
{
    McpRequestGate<int> gate;
    int                 target = 7;

    CHECK(gate.enter() == nullptr);
    CHECK(gate.active() == 0);

    gate.set(&target);
    {
        McpRequestGate<int>::Pass pass(gate);
        REQUIRE(pass.get() == &target);
        CHECK(gate.active() == 1);
    }
    CHECK(gate.active() == 0);

    gate.shut();
    {
        McpRequestGate<int>::Pass pass(gate);
        CHECK(pass.get() == nullptr);
        CHECK(gate.active() == 0);
    }
    CHECK(gate.wait_idle(0ms));
}

TEST_CASE("Request gate: wait_idle() waits for the request inside and refuses the ones after it", "[mcp][gate]")
{
    McpRequestGate<int> gate;
    int                 target = 7;
    gate.set(&target);

    std::promise<void> inside, release;
    std::atomic<bool>  returned{false}, got_target{false};
    std::thread        request([&] {
        // No Catch2 assertion on this thread: its macros are not thread-safe.
        McpRequestGate<int>::Pass pass(gate);
        got_target = pass.get() == &target;
        inside.set_value();
        release.get_future().wait();
        returned = true;
    });
    inside.get_future().wait();
    REQUIRE(got_target);

    // Shutdown starts while a request is inside: it is not idle yet, and a new request gets nothing.
    CHECK_FALSE(gate.wait_idle(50ms));
    CHECK(gate.enter() == nullptr);
    CHECK(gate.active() == 1);

    release.set_value();
    // The owner may destroy the target only after this returns true, which is after the request has returned.
    CHECK(gate.wait_idle(5s));
    CHECK(gate.active() == 0);
    request.join();
    CHECK(returned);
    CHECK(gate.enter() == nullptr);
}
