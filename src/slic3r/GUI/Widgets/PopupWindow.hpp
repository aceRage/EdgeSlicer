#ifndef slic3r_GUI_PopupWindow_hpp_
#define slic3r_GUI_PopupWindow_hpp_

#include <wx/popupwin.h>
#include <wx/weakref.h>

class PopupWindow : public wxPopupTransientWindow
{
public:
    PopupWindow() {}

    ~PopupWindow();

    PopupWindow(wxWindow *parent, int style = wxBORDER_NONE)
        { Create(parent, style); }
    
    bool Create(wxWindow *parent, int flags = wxBORDER_NONE);

#ifdef __WXGTK__
    bool Show(bool show = true) override;
#endif

private:
#ifdef __WXGTK__
    void follow_top_window();

    wxWeakRef<wxWindow> m_top_window;
    void topWindowActiavate(wxActivateEvent &event);
#endif
};

#endif // !slic3r_GUI_PopupWindow_hpp_
