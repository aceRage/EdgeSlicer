#ifndef slic3r_PrinterSectionLayout_hpp_
#define slic3r_PrinterSectionLayout_hpp_

// The sizes of the Prepare sidebar's Printer section and the layout of its nozzle tiles, worked out without a window so
// they can be tested. The constants are DIP: the sidebar passes them through FromDIP(), and the heights of
// rows with text through Label::TextDIP() (Preferences > Text size) or RowHeight(), which measures the text. What all sections share is in
// SidebarLayout.hpp.

#include <algorithm>
#include <cstddef>
#include <vector>

#include "SidebarLayout.hpp"

namespace Slic3r {
namespace PrinterSection {

constexpr int TITLE_H         = SidebarLayout::ROW_H; // the title bar; collapsed, the whole section
constexpr int TITLE_COVER     = 20; // the printer's picture in the collapsed title bar
constexpr int SIDE_MARGIN     = SidebarLayout::SIDE_MARGIN;  // left and right of the card, the bed type row and the nozzles: all share these edges
constexpr int ROW_GAP         = SidebarLayout::ROW_GAP;  // above each row, and below the last one
constexpr int CARD_H          = 36; // the printer card
constexpr int CARD_COVER      = 28; // the printer's picture in it
constexpr int CONTROL_H       = SidebarLayout::ROW_H; // the bed type, nozzle diameter and flow boxes
constexpr int LABEL_GAP       = SidebarLayout::LABEL_GAP;  // between a label and its box
constexpr int NOZZLE_HEADER_H = 24; // the clickable "Nozzles" line, with its own space above and below the text

constexpr int TILE_MIN_W  = 52;
constexpr int TILE_GAP    = 3;
constexpr int TILE_PAD_X  = 4;
constexpr int TILE_PAD_Y  = 3;
constexpr int TILE_ICON_H = 28;
constexpr int TILE_ICON_GAP = 3; // between the icon and the label and size beside it
constexpr int TILE_LINE_OVERLAP = 3; // the label's and the size's line boxes share this much of their empty space
constexpr int TILE_DOT_D  = 5;
constexpr int TILE_DOT_GAP = 1;
constexpr int TILE_FLOW_GAP = 2; // between the flow type and the dots
constexpr int TILE_MAX_DOTS = 4;
constexpr int DIVIDER_W   = 7; // gap + 1 DIP line + gap

// The parts of a tile, measured in pixels. The icon stands left of the label and the size; the flow type and the dots of the
// filaments printing on the nozzle share the line below.
struct TileParts
{
    int icon_w{ 0 }, icon_h{ 0 };
    int label_w{ 0 }, label_h{ 0 };
    int size_w{ 0 }, size_h{ 0 };
    int flow_w{ 0 }, flow_h{ 0 };
    int dots_w{ 0 };
};
// The DIP constants above in pixels.
struct TileSpacing
{
    int min_w{ TILE_MIN_W }, pad_x{ TILE_PAD_X }, pad_y{ TILE_PAD_Y };
    int icon_gap{ TILE_ICON_GAP }, line_overlap{ TILE_LINE_OVERLAP }, flow_gap{ TILE_FLOW_GAP };
    int gap{ TILE_GAP }, divider_w{ DIVIDER_W };
};

inline int dots_width(size_t count, int dot, int gap)
{
    const int shown = int(std::min<size_t>(count, size_t(TILE_MAX_DOTS)));
    return shown == 0 ? 0 : shown * dot + (shown - 1) * gap;
}

// The height of the upper block: the icon, or the label over the size, whichever is taller.
inline int tile_upper_height(const TileParts &p, const TileSpacing &s)
{
    return std::max(p.icon_h, p.label_h + p.size_h - s.line_overlap);
}
inline int tile_width(const TileParts &p, const TileSpacing &s)
{
    const int upper = p.icon_w + s.icon_gap + std::max(p.label_w, p.size_w);
    const int lower = p.flow_w + (p.dots_w > 0 ? s.flow_gap + p.dots_w : 0);
    return std::max(s.min_w, 2 * s.pad_x + std::max(upper, lower));
}
inline int tile_height(const TileParts &p, const TileSpacing &s) { return 2 * s.pad_y + tile_upper_height(p, s) + p.flow_h; }

struct TilePlace
{
    int  x{ 0 }, y{ 0 };
    int  divider_x{ -1 }; // the line before this tile, -1 = none
};
struct TileLayout
{
    std::vector<TilePlace> tiles;
    int                    rows{ 0 };
    int                    height{ 0 };
};
// Tiles left to right, onto another row rather than clipped. `width` <= 0: not known yet, one row.
inline TileLayout layout_tiles(const std::vector<bool> &divider_before, int width, int tile_w, int tile_h, const TileSpacing &s)
{
    TileLayout out;
    int        x = 0, y = 0;
    for (bool divider : divider_before) {
        int step = x > 0 ? (divider ? s.divider_w : s.gap) : 0;
        if (x > 0 && width > 0 && x + step + tile_w > width) {
            x = 0;
            y += tile_h + s.gap;
            step = 0;
            ++out.rows;
        }
        TilePlace place;
        if (divider && step > 0)
            place.divider_x = x + step / 2;
        x += step;
        place.x = x;
        place.y = y;
        out.tiles.push_back(place);
        x += tile_w;
    }
    if (!out.tiles.empty()) {
        ++out.rows;
        out.height = y + tile_h;
    }
    return out;
}

// What the section's rows add up to in DIP, the title bar and the 1 px line under it included. `nozzle_body_h` is the height of
// the tiles, or CONTROL_H for a single nozzle's Diameter / Flow row; 0 = no nozzle section.
inline int section_height(int nozzle_body_h, bool collapsed, bool nozzles_collapsed)
{
    int h = TITLE_H + 1;
    if (collapsed)
        return h;
    h += ROW_GAP + CARD_H + ROW_GAP + CONTROL_H;
    if (nozzle_body_h > 0)
        h += NOZZLE_HEADER_H + (nozzles_collapsed ? 0 : nozzle_body_h);
    return h + ROW_GAP;
}

} // namespace PrinterSection
} // namespace Slic3r

#endif // slic3r_PrinterSectionLayout_hpp_
