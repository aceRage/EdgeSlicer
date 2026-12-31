#ifndef slic3r_GUI_TabWrap_hpp_
#define slic3r_GUI_TabWrap_hpp_

#include "TabCtrl.hpp"
#include "TabRailLayout.hpp"
#include "TabWrapLayout.hpp"
#include "../AgentRegions.hpp"

#include <functional>
#include <map>
#include <string>

// Edge: a TabCtrl that shows its items as rounded boxes on as many rows as its width needs, every row filled, so
// every settings page is in view in a narrow sidebar. After an item's name stands how many settings are changed on
// its page (SetItemChanges()). The items, the selection and the wxEVT_TAB_SEL_CHANGING / CHANGED events are the
// TabCtrl's own; its buttons stay hidden and this window paints the boxes itself.
//
// In its other look, Icons, the same items are a narrow column of icons (SetItemIcon()) that belongs left of the page:
// the name and the number of changed settings are in the tooltip, the number on the icon too. Items, selection, events
// and what the automation reads are those of the tabs.
class TabWrap : public TabCtrl, public Slic3r::GUI::HasAgentRegions
{
public:
    enum class Look { Tabs, Icons };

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

    // The window that lays this one out has to give it another place too: over the page, or left of it.
    void SetLook(Look look);
    Look GetLook() const { return m_look; }

    // Gives the bitmap of an icon by its name, `size` DIP high, for this window's display: in its own colours, or all
    // of it in `ink` when that is a colour. Without one, or for a bitmap that is not OK, the first letter of the
    // item's name stands in.
    using IconLoader = std::function<wxBitmap(const std::string &icon, int size, const wxColour &ink)>;
    void SetIconLoader(IconLoader loader);

    int GetRowCount() const { return TabWrapLayout::row_count(m_places); }

    // The columns the icons are on: more than one where the window is too low for all of them.
    int GetColumnCount() const { return m_rail.columns; }

    // How the item's changed settings are marked on its icon, and where; the rectangles are in client coordinates.
    TabRailLayout::Mark GetItemMark(unsigned int item) const;
    wxRect              GetItemIconRect(unsigned int item) const;
    wxRect              GetItemMarkRect(unsigned int item) const;

    // Where the item is painted, in this window's client coordinates.
    wxRect GetItemRect(unsigned int item) const;

    // The item at a point of this window; -1 for none.
    int HitTest(wxPoint const &pt) const;

    // Whether the item's name has no room and is painted cut.
    bool IsItemCut(unsigned int item) const;

    // The item's tooltip: its name when that is cut or an icon stands for it, and how many settings are changed.
    // Empty when there is nothing to say.
    wxString GetItemTooltip(unsigned int item) const;

    // Edge: the height depends on the width; a sizer that knows the width asks for it here, so the panel gets it
    // right in one pass while the sidebar is dragged. The icons' width depends on the height in the same way.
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
    void updateLabel();

    int                    itemCount() const; // the items that have a place
    int                    railWidth(const TabRailLayout::Rail &rail) const;
    void                   placeIcons();
    TabRailLayout::Box     cellOf(unsigned int item) const;
    const wxBitmap &       iconOf(unsigned int item, const wxColour &ink);
    void                   renderIcons(wxDC &dc); // the boxes, the numbers' grounds and the dots
    void                   drawIcons(wxDC &dc);   // the icons, letters and numbers

    void onMouse(wxMouseEvent &event);
    void onKey(wxKeyEvent &event);

    std::vector<TabWrapLayout::Place> m_places;
    std::vector<int>                  m_name_widths;
    std::vector<int>                  m_count_widths;

    Look                            m_look = Look::Tabs;
    TabRailLayout::Metrics          m_metrics;
    TabRailLayout::Rail             m_rail;
    int                             m_rail_items = 0;
    int                             m_rail_width = 0; // the one the sizers were told
    int                             m_line       = 0; // between the icons and the page
    IconLoader                      m_load_icon;
    std::map<std::string, wxBitmap> m_icon_cache;
    wxFont                          m_badge_font;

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
