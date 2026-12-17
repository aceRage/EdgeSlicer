#include <catch2/catch.hpp>

// Edge: the bounded wait dialog_answer gives a system message box that is on the modal stack before its window
// exists (PollUntil.hpp). The waits are counted, not timed, so nothing here sleeps.

#include "slic3r/GUI/Mcp/PollUntil.hpp"

#include <chrono>
#include <optional>
#include <stdexcept>
#include <vector>

using namespace Slic3r::GUI::Mcp;
using namespace std::chrono_literals;

namespace {

struct Run
{
    int                                    calls = 0;
    std::vector<std::chrono::milliseconds> waits;
    int                                    tries = 0;

    // An attempt that gives `calls` as its value from the `from`th call on.
    std::optional<int> poll(int from, std::chrono::milliseconds timeout, std::chrono::milliseconds interval)
    {
        return poll_until([&]() -> std::optional<int> { return ++calls >= from ? std::optional<int>(calls) : std::nullopt; }, timeout, interval,
                          [&](std::chrono::milliseconds step) { waits.push_back(step); }, &tries);
    }
};

} // namespace

TEST_CASE("a poll that succeeds at once does not wait", "[Mcp]")
{
    Run r;
    CHECK(r.poll(1, 1000ms, 50ms) == 1);
    CHECK(r.calls == 1);
    CHECK(r.tries == 1);
    CHECK(r.waits.empty());
}

TEST_CASE("a poll tries again after each wait until it succeeds", "[Mcp]")
{
    Run r;
    CHECK(r.poll(3, 1000ms, 50ms) == 3);
    CHECK(r.tries == 3);
    CHECK(r.waits == std::vector<std::chrono::milliseconds>{50ms, 50ms});
}

TEST_CASE("a poll gives up once its time is slept away, after one last try", "[Mcp]")
{
    Run r;
    CHECK_FALSE(r.poll(1000, 1000ms, 50ms).has_value());
    CHECK(r.waits.size() == 20);
    CHECK(r.calls == 21);
    CHECK(r.tries == 21);

    // The last wait is cut to what is left, and the try after it still counts.
    Run odd;
    CHECK(odd.poll(4, 120ms, 50ms) == 4);
    CHECK(odd.waits == std::vector<std::chrono::milliseconds>{50ms, 50ms, 20ms});

    // No time at all: one try, no wait.
    Run none;
    CHECK_FALSE(none.poll(2, 0ms, 50ms).has_value());
    CHECK(none.calls == 1);
    CHECK(none.waits.empty());

    // An interval of nothing still ends.
    Run zero;
    CHECK_FALSE(zero.poll(1000, 5ms, 0ms).has_value());
    CHECK(zero.calls == 6);
}

TEST_CASE("a wait that throws ends the poll: a stopped call does not go on trying", "[Mcp]")
{
    int calls = 0;
    CHECK_THROWS_AS(poll_until([&]() -> std::optional<int> { ++calls; return std::nullopt; }, 1000ms, 50ms,
                               [&](std::chrono::milliseconds) { if (calls == 2) throw std::runtime_error("stopped"); }),
                    std::runtime_error);
    CHECK(calls == 2);
}
