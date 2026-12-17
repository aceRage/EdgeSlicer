#pragma once

#include <algorithm>
#include <chrono>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp {

// Calls `attempt` until it gives a value or `timeout` has been slept away, `interval` at a time, and returns what
// the last call gave: an empty optional when the time ran out. `attempt` returns a std::optional and is called at
// least once, and once more after the last sleep. `sleep` is given each wait; it may throw to end the poll (a
// stopped call). The time is counted in the waits asked for, not read from a clock, so what an attempt itself
// takes is on top. For a caller off the UI thread whose attempts each run a short closure there: the UI thread is
// free between them.
template<class Attempt, class Sleep>
auto poll_until(Attempt&& attempt, std::chrono::milliseconds timeout, std::chrono::milliseconds interval, Sleep&& sleep, int* tries = nullptr)
    -> decltype(attempt())
{
    if (interval <= std::chrono::milliseconds(0))
        interval = std::chrono::milliseconds(1);
    int  count  = 1;
    auto result = attempt();
    for (std::chrono::milliseconds waited(0); !result && waited < timeout; ++count) {
        const std::chrono::milliseconds step = std::min(interval, timeout - waited);
        sleep(step);
        waited += step;
        result = attempt();
    }
    if (tries != nullptr)
        *tries = count;
    return result;
}

}}} // namespace Slic3r::GUI::Mcp
