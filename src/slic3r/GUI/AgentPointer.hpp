#pragma once

// Edge: the simulated pointer and modifier keys of agent test mode. The canvas commands (Mcp/Tools/CanvasTools.cpp)
// hand GLCanvas3D the wx events a mouse would, and what the 3D view's code asks the system for on top of an event (is
// Shift held, where is the pointer) is answered from here once such an event was sent, through CanvasInput.hpp. No
// real pointer is moved and no real key is pressed.
//
// Every setter does nothing and answers false outside agent test mode, so for everybody else engaged() is false and
// the wrappers read the system as before. UI thread only. No wx here, so tests can use it without a window.

#include <functional>
#include <string>

namespace Slic3r { namespace GUI { namespace AgentPointer {

struct State
{
    const void* canvas = nullptr; // the wxGLCanvas the pointer is over; another canvas reads it as outside
    double      x = -1., y = -1.; // canvas pixels from the top left
    bool        inside = false;
    bool        left = false, middle = false, right = false;
    bool        shift = false, ctrl = false, alt = false;

    bool any_button() const { return left || middle || right; }
};

// Whether the simulated pointer stands in for the real one: from the first set() until let_go().
bool         engaged();
const State& state();
bool         set(const State& state);
// The real pointer takes over again: a person pressed a button in the view of a test copy they have in front of them.
void let_go();

// The modifier keys canvas_key pressed and has not let go of: a later click, drag, wheel or key of a canvas command
// starts and ends with them down. None outside agent test mode; let_go() forgets them.
struct Held
{
    bool shift = false, ctrl = false, alt = false;

    bool any() const { return shift || ctrl || alt; }
};
Held held();
bool hold(const Held& keys);

// While input is on its way no context menu is opened: the menu waits for an answer (AgentMenu.hpp), and the command that
// clicked would wait with it. The canvas's right-click menu asks defer_menu() with its name and what opens it; the
// command takes it once its gesture is over.
struct DeferredMenu
{
    std::string           name; // "plate", "object" ...
    std::function<void()> open;
};
void         begin_input();
void         end_input();
bool         input_active();
bool         defer_menu(std::string name, std::function<void()> open); // true: do not open it now
DeferredMenu take_deferred_menu(); // the last one since begin_input(), then forgotten

}}} // namespace Slic3r::GUI::AgentPointer
