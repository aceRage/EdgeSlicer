#include "PopupWindow.hpp"

static wxWindow *GetTopParent(wxWindow *pWindow)
{
    wxWindow *pWin = pWindow;
    while (pWin->GetParent()) {
        pWin = pWin->GetParent();
        if (auto top = dynamic_cast<wxNonOwnedWindow*>(pWin))
            return top;
    }
    return pWin;
}

bool PopupWindow::Create(wxWindow *parent, int style)
{
    if (!wxPopupTransientWindow::Create(parent, style))
        return false;
#ifdef __WXGTK__
    follow_top_window();
#endif
    return true;
}

PopupWindow::~PopupWindow()
{
#ifdef __WXGTK__
    if (m_top_window)
        m_top_window->Unbind(wxEVT_ACTIVATE, &PopupWindow::topWindowActiavate, this);
#endif
}

#ifdef __WXGTK__
bool PopupWindow::Show(bool show)
{
    if (show)
        follow_top_window();
    return wxPopupTransientWindow::Show(show);
}

// The control this belongs to can have moved to another window (a section of the sidebar).
void PopupWindow::follow_top_window()
{
    wxWindow *top = GetTopParent(this);
    if (top == m_top_window.get())
        return;
    if (m_top_window)
        m_top_window->Unbind(wxEVT_ACTIVATE, &PopupWindow::topWindowActiavate, this);
    m_top_window = top;
    top->Bind(wxEVT_ACTIVATE, &PopupWindow::topWindowActiavate, this);
}

void PopupWindow::topWindowActiavate(wxActivateEvent &event)
{
    event.Skip();
    if (!event.GetActive() && IsShown()) DismissAndNotify();
}
#endif
