#include "AgentPointer.hpp"

#include "libslic3r/AgentTestMode.hpp"

namespace Slic3r { namespace GUI { namespace AgentPointer {

namespace {

struct Shared
{
    State       state;
    bool        engaged = false;
    bool        input   = false;
    std::string menu;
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
}

void begin_input()
{
    if (!AgentTestMode::enabled())
        return;
    shared().input = true;
    shared().menu.clear();
}

void end_input() { shared().input = false; }

bool input_active() { return shared().input && AgentTestMode::enabled(); }

bool menu_suppressed(const std::string& menu)
{
    if (!input_active())
        return false;
    shared().menu = menu;
    return true;
}

std::string take_suppressed_menu()
{
    std::string out;
    out.swap(shared().menu);
    return out;
}

}}} // namespace Slic3r::GUI::AgentPointer
