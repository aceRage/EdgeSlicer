#ifndef slic3r_GUI_TabWrap_hpp_
#define slic3r_GUI_TabWrap_hpp_

#include "TabCtrl.hpp"
#include "TabWrapLayout.hpp"
#include "../AgentRegions.hpp"

#include <functional>

// Edge: a TabCtrl that shows its items as rounded boxes on as many rows as its width needs, every row filled, so
// every settings page is in view in a narrow sidebar. After an item's name stands how many settings are changed on
// its page (SetItemChanges()). The items, the selection and the wxEVT_TAB_SEL_CHANGING / CHANGED events are the
// TabCtrl's own; its buttons stay hidden and this window paints the boxes itself.
class TabWrap : public TabCtrl, public Slic3r::GUI::HasAgentRegions
{
public:
    TabWrap(wxWindow *      parent,
            wxWindowID      id,
            const wxPoint & pos   = wxDefaultPosition,
            const wxSize &  size  = wxDefaultSize,
            long            style = 0);

    ~TabWrap();

    bool SetFont(wxFont const &font) override;

    void Rescale() override;

    // The colour of the numbers and round the selected tab, painted as given: the one the changed settings' labels
    // have.
    void SetChangesColour(wxColour const &colour);

    // What the tooltip says about a page with that many changed settings.
    void SetChangesTooltip(std::function<wxString(int)> text) { m_changes_tooltip = std::move(text); }

    int GetRowCount() const { return TabWrapLayout::row_count(m_places); }

    // Where the item is painted, in this window's client coordinates.
    wxRect GetItemRect(unsigned int item) const;

    // The item at a point of this window; -1 for none.
    int HitTest(wxPoint const &pt) const;

    // Whether the item's name has no room and is painted cut.
    bool IsItemCut(unsigned int item) const;

    // The item's tooltip: its name when that is cut, and how many settings are changed. Empty when there is
    // nothing to say.
    wxString GetItemTooltip(unsigned int item) const;

    // Edge: the height depends on the width; a sizer that knows the width asks for it here, so the panel gets it
    // right in one pass while the sidebar is dragged.
    bool InformFirstDirection(int direction, int size, int availableOtherDir) override;

    std::vector<Slic3r::GUI::AgentRegion> agent_regions() const override;

protected:
    void relayout() override;

    void itemsChanged() override;

    void doRender(wxDC &dc) override; // the boxes

    // The names and numbers, on the plain DC: on the anti-aliased one the boxes are drawn on, Windows thickens
    // the letters until a normal font looks bold.
    void drawTexts(wxDC &dc);

    wxSize DoGetBestClientSize() const override;

    bool IsThemeButton() const override { return true; }

    StateColor m_selected_border;     // none: the numbers' colour
    StateColor m_selected_background;

    wxFont m_font, m_count_font;

private:
    void updateMetrics();
    void measure();
    void place();
    int  room(int width) const;
    int  heightFor(int rows) const;
    int  nameRoom(unsigned int item) const;
    void setHover(int item);
    void updateTooltip();

    void onMouse(wxMouseEvent &event);
    void onKey(wxKeyEvent &event);

    std::vector<TabWrapLayout::Place> m_places;
    std::vector<int>                  m_name_widths;
    std::vector<int>                  m_count_widths;

    wxColour                     m_changes_colour;
    std::function<wxString(int)> m_changes_tooltip;

    // Device pixels of this window's display.
    int m_margin_x = 0, m_margin_top = 0, m_margin_bottom = 0, m_frame = 0, m_gap = 0, m_tab_height = 0, m_padding = 0, m_count_gap = 0;

    int  m_height   = 0; // the one the sizers were told
    int  m_hover    = -1;
    int  m_pressed  = -1;
    bool m_focused  = false;
    bool m_by_mouse = false; // the focus came with a click: no focus ring until a key is used
};

#endif // !slic3r_GUI_TabWrap_hpp_
