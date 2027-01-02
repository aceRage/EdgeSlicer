#ifndef slic3r_GUI_NozzleStrip_hpp_
#define slic3r_GUI_NozzleStrip_hpp_

// The Prepare sidebar's nozzle strip (one painted tile per physical nozzle) and the Process tab's nozzle chips
// (tests/design_bambu29_mixed_nozzle_compare.md section 4). Both are painted whole, size from the DIP constants below through
// FromDIP and the Label fonts, wrap onto another row instead of clipping or scrolling, and take their colours from
// StateColor::darkModeColorFor, so the light and dark themes and every DPI work alike. The tile layout and the hotend icon
// follow Bambu Studio's NozzleSlotTile (AGPL-3.0, commit 464f4b8db), at 52 DIP tiles. Since the printer section was made compact
// the icon stands beside the label and the size; the sizes and the layout are in libslic3r/PrinterSectionLayout.hpp.

#include <functional>
#include <vector>

#include <wx/bitmap.h>
#include <wx/colour.h>
#include <wx/font.h>
#include <wx/panel.h>
#include <wx/string.h>
#include <wx/window.h>

#include "slic3r/GUI/AgentRegions.hpp"

class wxBoxSizer;
class wxStaticText;
class wxDC;
class ScalableButton;

namespace Slic3r { namespace GUI {

// Shared look of the strip, the chips and the filament badges.
namespace NozzleStyle {
wxColour tile_background();
wxColour text();
wxColour secondary_text();
wxColour accent();
wxColour divider();
wxColour error();
wxColour pill_background();
wxColour hover_background();
// `c` mixed into `bg` at `alpha` (0..1): the 30 % look of a tile that cannot print.
wxColour faded(const wxColour &c, const wxColour &bg, double alpha);
wxFont   label_font();      // filament badges: Body 9 bold
wxFont   tile_label_font(); // tile labels: Body 12 bold
wxFont   size_font();      // tile size line: Body 14
wxFont   flow_font();      // tile flow line: Body 12
wxFont   chip_font();      // chip label: Body 14 (regular)
wxFont   chip_pill_font(); // chip tools: Body 12
} // namespace NozzleStyle

// What one tile shows.
struct NozzleTileView
{
    wxString              label;      // "R3"
    wxString              size;       // "0.4", "-" when empty
    wxString              flow;       // "Std", "HF"
    std::vector<wxColour> dots;       // the colours of the filaments printing on it
    bool                  used{ false };
    bool                  usable{ true };
    bool                  divider_before{ false };
    wxString              tooltip;
};

// A row of tiles, wrapping onto more rows when the sidebar is narrow.
class NozzleTileRow : public wxWindow, public HasAgentRegions
{
public:
    explicit NozzleTileRow(wxWindow *parent);
    void set_tiles(const std::vector<NozzleTileView> &tiles);
    size_t tile_count() const { return m_tiles.size(); }
    // Screen rectangle of a tile (to anchor its menu).
    wxRect tile_rect(int index) const;
    // For the automation: the tiles, each with its size and flow.
    std::vector<AgentRegion> agent_regions() const override;
    // A tile was clicked (left or right button): its index.
    std::function<void(int)> on_click;
    // The row needs another height (the owner lays the sidebar out again).
    std::function<void()>    on_height_changed;
    // Lays the tiles out for `width` pixels before the row itself is sized (it was hidden), so it is shown at its final height.
    void                     fit_width(int width) { layout_tiles(width); }
    void                     sys_color_changed();
    void                     msw_rescale();

protected:
    wxSize DoGetBestClientSize() const override;

private:
    void   layout_tiles(int width);
    void   update_metrics();
    int    hit(const wxPoint &pt) const;
    void   on_paint(wxPaintEvent &evt);
    void   paint_tile(wxDC &dc, int index, const wxRect &r);
    void   on_size(wxSizeEvent &evt);
    void   on_motion(wxMouseEvent &evt);
    void   on_leave(wxMouseEvent &evt);
    void   on_click_event(wxMouseEvent &evt);
    void   load_icons();

    std::vector<NozzleTileView> m_tiles;
    std::vector<wxRect>         m_rects;
    std::vector<int>            m_dividers; // x of each divider line, with its row's y
    std::vector<int>            m_divider_y;
    int                         m_tile_w{ 0 };
    int                         m_tile_h{ 0 };
    int                         m_height{ 0 };
    int                         m_hover{ -1 };
    wxBitmap                    m_icon;
    wxBitmap                    m_icon_faded;
};

// The nozzle section: a header line ("Nozzles", sync, "Settings") above the tile row, or above the owner's own controls on a
// printer without tiles (one nozzle: Diameter / Flow). A click on the header folds the section to that line, which then
// carries a summary of the nozzles.
class NozzleStrip : public wxPanel
{
public:
    explicit NozzleStrip(wxWindow *parent);
    NozzleTileRow *tiles() { return m_row; }
    // The controls shown instead of the tiles; made with this window as their parent.
    void           set_controls(wxWindow *controls);
    // Tiles or the controls. Not IsShown(): the row is hidden too while the section is folded.
    void           use_tiles(bool tiles);
    bool           tiles_active() const { return m_tiles_active; }
    void           show_sync(bool show);
    void           set_title(const wxString &title);
    // The header's text while folded, and its tooltip. `warning`: a nozzle needs attention, the summary turns red.
    void           set_summary(const wxString &summary, const wxString &tooltip, bool warning);
    void           set_collapsed(bool collapsed);
    bool           is_collapsed() const { return m_collapsed; }
    // Before the section is shown again: its width, so the tiles come up at their final height.
    void           fit_width(int width) { m_row->fit_width(width); }
    // Of its line and, when they show, one tile.
    int            min_width() const;
    std::function<void()> on_settings;
    std::function<void()> on_sync;
    std::function<void()> on_toggle; // the header was clicked
    void           sys_color_changed();
    void           msw_rescale();

private:
    void           update_body();
    void           update_summary();
    void           apply_sizes();

    wxBoxSizer     *m_header{ nullptr };
    ScalableButton *m_chevron{ nullptr };
    wxStaticText   *m_title{ nullptr };
    wxStaticText   *m_summary{ nullptr };
    wxStaticText   *m_settings{ nullptr };
    ScalableButton *m_sync{ nullptr };
    NozzleTileRow  *m_row{ nullptr };
    wxWindow       *m_controls{ nullptr };
    wxString        m_summary_text;
    wxString        m_summary_tooltip;
    bool            m_summary_warning{ false };
    bool            m_tiles_active{ false };
    bool            m_sync_wanted{ true };
    bool            m_collapsed{ false };
};

// What one chip of the Process tab shows.
struct NozzleChipView
{
    wxString label;   // "Plate", "0.4 Std"
    wxString tools;   // "R1-R5" (empty for Plate)
    bool     edited{ false };
    bool     missing{ false };
    wxString tooltip;
};

// [Plate] [0.4 Std L] [0.4 Std R1-R5] [0.6 Std R6]: one chip per selector entry, wrapping onto a second row.
class NozzleChipRow : public wxWindow
{
public:
    explicit NozzleChipRow(wxWindow *parent);
    void set_chips(const std::vector<NozzleChipView> &chips, int selected);
    void set_selected(int index);
    int  selected() const { return m_selected; }
    const std::vector<NozzleChipView> &chips() const { return m_chips; }
    std::function<void(int)> on_pick;
    std::function<void()>    on_height_changed;
    int                      one_row_width() const; // of all chips beside each other
    void                     sys_color_changed() { Refresh(); }
    void                     msw_rescale();

protected:
    wxSize DoGetBestClientSize() const override;

private:
    void layout_chips(int width);
    int  chip_height() const;
    int  hit(const wxPoint &pt) const;
    void on_paint(wxPaintEvent &evt);
    void on_size(wxSizeEvent &evt);
    void on_motion(wxMouseEvent &evt);
    void on_leave(wxMouseEvent &evt);
    void on_click_event(wxMouseEvent &evt);
    int  chip_width(int index) const;

    std::vector<NozzleChipView> m_chips;
    std::vector<wxRect>         m_rects;
    int                         m_selected{ 0 };
    int                         m_hover{ -1 };
    int                         m_height{ 0 };
};

}} // namespace Slic3r::GUI

#endif // slic3r_GUI_NozzleStrip_hpp_
