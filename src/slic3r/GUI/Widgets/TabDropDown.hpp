#ifndef slic3r_GUI_TabDropDown_hpp_
#define slic3r_GUI_TabDropDown_hpp_

#include "TabCtrl.hpp"

#include <wx/combobox.h>

class ComboBox;

// Edge: a TabCtrl that shows its items as one full-width drop-down list instead of a row of tabs, so every page
// is reachable in a narrow sidebar. The items, the selection and the wxEVT_TAB_SEL_CHANGING / CHANGED events are
// the TabCtrl's own; the list only mirrors them. With a single item (or none) it looks like the plain TabCtrl.
class TabDropDown : public TabCtrl
{
public:
    // combo_style: the style of the list's ComboBox (CB_NO_DROP_ICON builds it without loading an icon).
    TabDropDown(wxWindow *      parent,
                wxWindowID      id,
                const wxPoint & pos         = wxDefaultPosition,
                const wxSize &  size        = wxDefaultSize,
                long            style       = 0,
                long            combo_style = wxCB_READONLY);

    bool SetFont(wxFont const &font) override;

    void SetFocus() override;

    void Rescale() override;

    // Whether the items show as a list now (more than one item).
    bool IsDropDown() const { return m_dropdown; }

    ComboBox *GetComboBox() const { return m_combo; }

protected:
    void relayout() override;

    void itemsChanged() override;

    void doRender(wxDC &dc) override;

private:
    void updateMetrics();

    ComboBox * m_combo    = nullptr;
    wxBoxSizer *m_outer   = nullptr; // the tab strip's sizer and the combo box's row; one of them is shown
    wxBoxSizer *m_row     = nullptr; // space, combo box, space
    wxColour   m_shown_colour;
    bool       m_dropdown = false;
};

#endif // !slic3r_GUI_TabDropDown_hpp_
