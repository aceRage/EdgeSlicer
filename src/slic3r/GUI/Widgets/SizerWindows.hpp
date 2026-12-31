#ifndef slic3r_GUI_SizerWindows_hpp_
#define slic3r_GUI_SizerWindows_hpp_

#include <wx/sizer.h>
#include <wx/window.h>

namespace Slic3r { namespace GUI {

// Calls visit(wxWindow*) for every window laid out by the sizer, those in the sizers inside it included, in layout
// order. Spacers and empty sizers have none. visit must not add or remove items of these sizers.
template<class Visit> void for_each_sizer_window(const wxSizer *sizer, Visit &&visit)
{
    if (sizer == nullptr)
        return;
    for (const wxSizerItem *item : sizer->GetChildren()) {
        if (wxWindow *window = item->GetWindow())
            visit(window);
        else
            for_each_sizer_window(item->GetSizer(), visit); // null for a spacer
    }
}

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_SizerWindows_hpp_
