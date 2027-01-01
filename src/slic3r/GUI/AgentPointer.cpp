#include "AgentPointer.hpp"

#include "libslic3r/AgentTestMode.hpp"

#include <utility>

namespace Slic3r { namespace GUI { namespace AgentPointer {

namespace {

struct Shared
{
    State       state;
    bool        engaged = false;
    bool        input   = false;
    Held        held;
    DeferredMenu menu;
};

Shared& shared()
{
    static Shared s;
    return s;
}

} // namespace

bool engaged() { return shared().engaged && AgentTestMode::enabled(); }

const State& state() { return shared().state; }

bool set(const State& state)
{
    if (!AgentTestMode::enabled())
        return false;
    shared().state   = state;
    shared().engaged = true;
    return true;
}

void let_go()
{
    shared().state   = State();
    shared().engaged = false;
    shared().held    = Held();
}

Held held() { return engaged() ? shared().held : Held(); }

bool hold(const Held& keys)
{
    if (!AgentTestMode::enabled())
        return false;
    shared().held = keys;
    return true;
}

void begin_input()
{
    if (!AgentTestMode::enabled())
        return;
    shared().input = true;
    shared().menu  = {};
}

void end_input() { shared().input = false; }

bool input_active() { return shared().input && AgentTestMode::enabled(); }

bool defer_menu(std::string name, std::function<void()> open)
{
    if (!input_active())
        return false;
    shared().menu = {std::move(name), std::move(open)};
    return true;
}

DeferredMenu take_deferred_menu()
{
    DeferredMenu out = std::move(shared().menu);
    shared().menu    = {};
    return out;
}

}}} // namespace Slic3r::GUI::AgentPointer
