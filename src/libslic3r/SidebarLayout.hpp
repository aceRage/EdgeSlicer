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

// All in pixels.
inline int row_height(int text_h, int text_pad, int min_h) { return std::max(min_h, text_h + text_pad); }

// Text buttons that turn into icon buttons where the room runs out, the last one first.
struct ButtonWidths
{
    int text{ 0 };
    int icon{ 0 };
};
inline std::vector<bool> buttons_with_text(const std::vector<ButtonWidths> &buttons, int width)
{
    std::vector<bool> with_text(buttons.size(), true);
    int               sum = 0;
    for (const ButtonWidths &b : buttons)
        sum += b.text;
    for (size_t i = buttons.size(); i-- > 0 && sum > width;) {
        with_text[i] = false;
        sum += buttons[i].icon - buttons[i].text;
    }
    return with_text;
}

// How many of `count` swatches are drawn in `width`; the rest is a "+n" of `more_w`.
inline int swatches_shown(int count, int width, int swatch, int gap, int more_w)
{
    if (count <= 0 || count * swatch + (count - 1) * gap <= width)
        return std::max(0, count);
    return std::clamp((width - more_w) / (swatch + gap), 0, count - 1);
}

} // namespace SidebarLayout
} // namespace Slic3r

#endif // slic3r_SidebarLayout_hpp_
