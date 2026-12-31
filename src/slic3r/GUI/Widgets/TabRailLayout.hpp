#ifndef slic3r_GUI_TabRailLayout_hpp_
#define slic3r_GUI_TabRailLayout_hpp_

// Edge: the rules of the settings pages' icon strip (Widgets/TabWrap in its Icons look) that need no window.

#include <algorithm>
#include <cmath>
#include <string>

namespace TabRailLayout {

// Device pixels of the strip's display.
struct Metrics
{
    int width    = 0; // of a cell
    int cell     = 0; // a cell's height where there is room
    int cell_min = 0; // and the least it gets before the icons go into another column
    int icon     = 0; // the icon's width and height
    int badge    = 0; // the number's height
    int dot      = 0; // the dot's width and height
    int gap      = 0; // round a badge
};

struct Box
{
    int x = 0, y = 0, width = 0, height = 0;

    int  right() const { return x + width; }
    int  bottom() const { return y + height; }
    bool meets(const Box &other) const { return x < other.right() && other.x < right() && y < other.bottom() && other.y < bottom(); }
};

struct Rail
{
    int columns = 1;
    int rows    = 0; // of the first column
    int cell    = 0; // a cell's height
};

// One column of icons, from the top. Where the window is too low for it the cells get lower first, then the icons go
// into more columns: every icon stays in view. A height of 0 or less is one that is not known yet.
inline Rail lay_out(int count, int height, const Metrics &m)
{
    if (count <= 0)
        return {1, 0, m.cell};
    if (height <= 0)
        return {1, count, m.cell};
    for (int columns = 1; columns <= count; ++columns) {
        const int rows = (count + columns - 1) / columns;
        if (const int cell = std::min(m.cell, height / rows); cell >= m.cell_min)
            return {columns, rows, cell};
    }
    return {count, 1, m.cell_min};
}

// The items go down the first column, then down the next.
inline Box cell_box(const Rail &rail, int item, const Metrics &m)
{
    const int rows = std::max(rail.rows, 1);
    return {item / rows * m.width, item % rows * rail.cell, m.width, rail.cell};
}

// How a page with changed settings is marked: with their number, or with a dot where the cell is too low for it.
enum class Mark { None, Dot, Number };

inline Mark mark_for(int changes, int cell, const Metrics &m)
{
    if (changes <= 0)
        return Mark::None;
    return cell >= m.badge + m.icon + 3 * m.gap ? Mark::Number : Mark::Dot;
}

// The number on the icon.
inline std::string badge_text(int changes)
{
    if (changes <= 0)
        return {};
    return changes > 99 ? "99+" : std::to_string(changes);
}

// The icon is in the middle of its cell, and just under the number where there is one.
inline Box icon_box(const Box &cell, Mark mark, const Metrics &m)
{
    int y = cell.y + (cell.height - m.icon) / 2;
    if (mark == Mark::Number)
        y = std::max(y, cell.y + m.badge + 2 * m.gap);
    return {cell.x + (cell.width - m.icon) / 2, y, m.icon, m.icon};
}

// The number or the dot, in the cell's top right corner. `text_width`: the number's.
inline Box mark_box(const Box &cell, Mark mark, int text_width, const Metrics &m)
{
    if (mark == Mark::None)
        return {};
    const int height = mark == Mark::Number ? m.badge : m.dot;
    const int width  = mark == Mark::Number ? std::clamp(text_width + m.badge / 2, m.badge, std::max(m.badge, cell.width - 2 * m.gap)) : m.dot;
    return {cell.right() - m.gap - width, cell.y + m.gap, width, height};
}

// The item an arrow key goes to from `item`; `item` itself where there is none that way. Up and down follow the order
// across the columns; left and right go to the next column, and follow the order too where there is only one.
inline int neighbour(const Rail &rail, int count, int item, int dx, int dy)
{
    if (item < 0 || item >= count)
        return item;
    if (dx != 0 && rail.columns > 1 && rail.rows > 0) {
        const int column = item / rail.rows + dx;
        return column < 0 || column * rail.rows >= count ? item : std::min(item + dx * rail.rows, count - 1);
    }
    return std::clamp(item + (dy != 0 ? dy : dx), 0, count - 1);
}

// Whether dark ink, not white, is the one to read on this colour: on the changed settings' orange, not on our teal.
inline bool dark_ink_on(unsigned char red, unsigned char green, unsigned char blue)
{
    auto linear = [](unsigned char c) {
        const double v = c / 255.;
        return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * linear(red) + 0.7152 * linear(green) + 0.0722 * linear(blue) > 0.28;
}

} // namespace TabRailLayout

#endif // !slic3r_GUI_TabRailLayout_hpp_
