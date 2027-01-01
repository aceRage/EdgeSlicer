#include "PressDrag.hpp"

#include <wx/cursor.h>
#include <wx/event.h>
#include <wx/settings.h>

#include <memory>
#include <utility>

namespace Slic3r { namespace GUI {

wxPoint PressDrag::place_of(const wxMouseEvent &event)
{
    const auto *window = dynamic_cast<const wxWindow *>(event.GetEventObject());
    return window != nullptr ? window->ClientToScreen(event.GetPosition()) : event.GetPosition();
}

void PressDrag::press(wxWindow *window, const wxPoint &at)
{
    if (m_press.pressed())
        let_go();
    m_window = window;
    m_press.press(at.x, at.y);
    if (!window->HasCapture())
        window->CaptureMouse();
}

bool PressDrag::move(const wxMouseEvent &event)
{
    if (!m_press.pressed())
        return false;
    const auto far_off = [this](wxSystemMetric metric, int usual) {
        const int value = wxSystemSettings::GetMetric(metric, m_window.get());
        return value > 0 ? value : usual;
    };
    const wxPoint at      = place_of(event);
    const bool    started = !m_press.dragging();
    if (!m_press.move(at.x, at.y, far_off(wxSYS_DRAG_X, 4), far_off(wxSYS_DRAG_Y, 4)))
        return true;
    if (started)
        wxSetCursor(wxCursor(wxCURSOR_SIZING)); // the window has the mouse: the cursor stays until the release
    if (on_move)
        on_move({m_press.press_x(), m_press.press_y()}, at, !(event.ControlDown() || event.RawControlDown() || event.AltDown()));
    return true;
}

bool PressDrag::release(const wxMouseEvent &event)
{
    if (!m_press.pressed())
        return false;
    const wxPoint pressed(m_press.press_x(), m_press.press_y());
    const auto    what = m_press.release();
    let_go();
    if (what == SidebarSections::TitlePress::Released::Drop) {
        if (on_drop)
            on_drop(pressed, place_of(event), !(event.ControlDown() || event.RawControlDown() || event.AltDown()));
    } else if (on_click)
        on_click();
    return true;
}

bool PressDrag::lost()
{
    if (!m_press.pressed())
        return false;
    let_go();
    return true;
}

void PressDrag::let_go()
{
    m_press.cancel();
    if (wxWindow *window = m_window.get(); window != nullptr && window->HasCapture())
        window->ReleaseMouse();
    m_window = nullptr;
    wxSetCursor(wxNullCursor);
    if (on_end)
        on_end();
}

void make_draggable(wxWindow *title, const std::vector<wxWindow *> &parts, PressDrag drag, std::function<bool(const wxPoint &)> may_press)
{
    const auto shared = std::make_shared<PressDrag>(std::move(drag));
    const auto press  = [title, shared, may_press](wxMouseEvent &event) {
        const wxPoint at = PressDrag::place_of(event);
        if (!may_press || may_press(title->ScreenToClient(at)))
            shared->press(title, at);
    };
    const auto release = [shared](wxMouseEvent &event) {
        if (!shared->release(event))
            event.Skip();
    };
    std::vector<wxWindow *> windows = parts;
    windows.push_back(title);
    for (wxWindow *window : windows) {
        window->Bind(wxEVT_LEFT_DOWN, press);
        window->Bind(wxEVT_LEFT_DCLICK, press);
        window->Bind(wxEVT_LEFT_UP, release);
    }
    title->Bind(wxEVT_MOTION, [shared](wxMouseEvent &event) {
        if (!shared->move(event))
            event.Skip();
    });
    title->Bind(wxEVT_MOUSE_CAPTURE_LOST, [shared](wxMouseCaptureLostEvent &event) {
        if (!shared->lost())
            event.Skip();
    });
}

}} // namespace Slic3r::GUI
