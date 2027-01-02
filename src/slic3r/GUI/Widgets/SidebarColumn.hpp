#ifndef slic3r_GUI_SidebarColumn_hpp_
#define slic3r_GUI_SidebarColumn_hpp_

#include <wx/panel.h>

#include <functional>
#include <vector>

class wxChildFocusEvent;
class wxMouseEvent;
class wxScrollBar;
class wxScrollEvent;
class wxSizer;

namespace Slic3r { namespace GUI {

// The width a row of controls needs: its fixed parts, and `giving` for each part that takes what is left.
int row_min_width(const wxSizer &row, int giving);

// One column of the Prepare sidebar: sections one above the other, each at its own height; the growing one (Process) takes the
// height that is left. Without a growing section the column scrolls where the sections do not fit.
class SidebarColumn : public wxPanel
{
public:
    SidebarColumn(wxWindow *parent, const wxString &name);

    // The sections from top to bottom. They become children of this window; let every column go of its sections first.
    void hold(const std::vector<wxWindow *> &sections, wxWindow *growing);
    void release();

    bool grows() const { return m_growing != nullptr; }
    // Of the sections, without the growing one.
    int  fixed_height() const;

    bool Layout() override;

    // Before each layout, with the width of the column: sections that look different when they are narrow.
    std::function<void(int width)> before_layout;
    // After each layout: a floating window follows the height of its sections.
    std::function<void()> on_layout;

private:
    void on_wheel(wxMouseEvent &event);
    void on_scroll(wxScrollEvent &event);
    void on_child_focus(wxChildFocusEvent &event);
    void scroll_to(int offset);

    std::vector<wxWindow *> m_sections;
    wxWindow *              m_growing{ nullptr };
    wxScrollBar *           m_scroll{ nullptr }; // made when a column first needs it
    int                     m_offset{ 0 };
    int                     m_wheel{ 0 };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_SidebarColumn_hpp_
