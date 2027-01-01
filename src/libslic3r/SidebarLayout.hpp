#ifndef slic3r_SidebarLayout_hpp_
#define slic3r_SidebarLayout_hpp_

// The sizes every section of the Prepare sidebar shares, and the parts of its layout that can be worked out without a window
// (and so be tested). The constants are DIP: the sidebar passes them through FromDIP(). The Printer section's own sizes are in
// PrinterSectionLayout.hpp.

#include <algorithm>
#include <vector>

namespace Slic3r {
namespace SidebarLayout {

// Title bars, boxes and list rows are as high as their text needs: 26 DIP with the 14 px font at 100 %, lower or higher with a
// smaller or larger font, never too low to click.
constexpr int ROW_H        = 26;
constexpr int ROW_TEXT_PAD = 8;  // above and below the text together
constexpr int ROW_MIN_H    = 22;

constexpr int SIDE_MARGIN = 8;  // left and right of a section's content
constexpr int ROW_GAP     = 4;  // between two rows of a section
constexpr int ITEM_BORDER = 2;  // around a box in the two-column lists: the rows are ROW_GAP apart
constexpr int LABEL_GAP   = 8;  // between a label and its box
constexpr int ICON_BTN    = 22; // an icon button of a title bar or a row
constexpr int TEXT_BTN_H  = 22; // a small text button in a row
constexpr int GRIP_H      = 8;  // the strip above the first section: drag it to undock the sidebar

constexpr int SWATCH     = 20; // a filament's colour in the folded Filaments title
constexpr int SWATCH_GAP = 2;

constexpr int COLUMN_EM     = 42; // a sidebar column as it comes, in em
constexpr int FILAMENT_EM   = 12; // the box with a filament preset's name, at least
constexpr int LIST_ROWS_TWO = 3;  // rows shown of the filament and Color Mixing lists in two columns; more scroll
constexpr int LIST_ROWS_ONE = 6;  // ... in one column

// All in pixels.
inline int row_height(int text_h, int text_pad, int min_h) { return std::max(min_h, text_h + text_pad); }

// How many of `count` swatches are drawn in `width`; the rest is a "+n" of `more_w`.
inline int swatches_shown(int count, int width, int swatch, int gap, int more_w)
{
    if (count <= 0 || count * swatch + (count - 1) * gap <= width)
        return std::max(0, count);
    return std::clamp((width - more_w) / (swatch + gap), 0, count - 1);
}

inline int list_rows(int count, int columns) { return columns > 1 ? (count + columns - 1) / columns : count; }

// Whether the filaments stand in two columns or in one. `need`: of two readable rows beside each other; a sidebar as it comes,
// `shipped`, has two in any case. `slack`: as much wider for the way back to two, so that the list does not jump at the limit.
inline int list_columns(int count, int now, int width, int need, int shipped, int slack)
{
    if (count < 2)
        return 1;
    return width >= std::min(need, shipped - slack) + (now > 1 ? 0 : slack) ? 2 : 1;
}

// How many of `widths`, the most important first, fit in `room`.
inline int parts_shown(const std::vector<int> &widths, int room)
{
    int shown = 0;
    for (const int width : widths) {
        room -= width;
        if (room < 0)
            break;
        ++shown;
    }
    return shown;
}

// The label column of the settings: `full` while `rest`, the other parts of a row, fits beside it in `room`, else what is left.
inline int label_width(int room, int rest, int full, int smallest)
{
    return std::clamp(room - rest, std::min(smallest, full), full);
}

} // namespace SidebarLayout
} // namespace Slic3r

#endif // slic3r_SidebarLayout_hpp_
