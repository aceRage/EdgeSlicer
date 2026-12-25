#pragma once

// Edge: what the 3D view's code asks the system about the mouse and the modifier keys beside the event it handles.
// A person's copy reads wx as before; in agent test mode, once a canvas command has sent the view an event, the
// simulated pointer answers (AgentPointer.hpp), because the hidden desktop's real pointer and keys never move.

#include "AgentPointer.hpp"

#include <wx/mousestate.h>
#include <wx/utils.h>

namespace Slic3r { namespace GUI {

// wxGetKeyState() for WXK_SHIFT, WXK_CONTROL and WXK_ALT.
inline bool canvas_key_down(wxKeyCode key)
{
    if (AgentPointer::engaged()) {
        const AgentPointer::State& s = AgentPointer::state();
        switch (key) {
        case WXK_SHIFT: return s.shift;
        case WXK_CONTROL: return s.ctrl;
        case WXK_ALT: return s.alt;
        default: break;
        }
    }
    return wxGetKeyState(key);
}

// wxGetMouseState().LeftIsDown()
inline bool canvas_left_button_down()
{
    return AgentPointer::engaged() ? AgentPointer::state().left : wxGetMouseState().LeftIsDown();
}

}} // namespace Slic3r::GUI
