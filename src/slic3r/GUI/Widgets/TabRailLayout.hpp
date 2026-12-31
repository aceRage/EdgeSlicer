#ifndef slic3r_GUI_TabRailLayout_hpp_
#define slic3r_GUI_TabRailLayout_hpp_

// Edge: the rules of the settings pages' icons beside the sidebar (SettingsPageTabs) that need no window: a column of
// icons that sticks out of the sidebar's edge into the 3D view.

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace TabRailLayout {

// The edge of the 3D view the icons are joined to: the one the sidebar is at. None: they are not shown.
enum class Side { None, Left, Right };

// What the icons show.
struct Page
{
    std::string name; // as shown
    std::string icon; // resources/images; empty: the first letter of the name
    int         changes = 0;

    bool operator==(const Page &other) const { return name == other.name && icon == other.icon && changes == other.changes; }
};

struct Content
{
    Side              side     = Side::None;
    float             top      = 0; // where the settings page starts: on the screen, or in the 3D view once it is placed there
    int               selected = -1;
    std::vector<Page> pages;

    bool operator==(const Content &other) const
    {
        return side == other.side && top == other.top && selected == other.selected && pages == other.pages;
    }
};

// Pixels of the 3D view.
struct Metrics
{
    float width    = 0; // of the whole column
    float cell     = 0; // an icon's share of its height where there is room
    float cell_min = 0; // and the least it gets while there is any
    float pad      = 0; // over the first icon and under the last
    float icon     = 0; // the icon's width and height
    float badge    = 0; // the number's height
    float dot      = 0; // the dot's width and height
    float gap      = 0; // round a badge
    float radius   = 0; // of the two outer corners
    float space    = 0; // kept free between the column and what the view itself shows there
};

// `scale`: 1 on a display of 100 %.
inline Metrics metrics_at(float scale)
{
    auto px = [scale](float dip) { return std::max(1.f, std::round(dip * scale)); };
    Metrics m;
    m.width    = px(34);
    m.cell     = px(34);
    m.cell_min = px(22);
    m.pad      = px(3);
    m.icon     = px(18);
    m.badge    = px(11);
    m.dot      = px(5);
    m.gap      = px(1);
    m.radius   = px(8);
    m.space    = px(6);
    return m;
}

struct Box
{
    float x = 0, y = 0, width = 0, height = 0;

    float right() const { return x + width; }
    float bottom() const { return y + height; }
    bool  meets(const Box &other) const { return x < other.right() && other.x < right() && y < other.bottom() && other.y < bottom(); }
};

struct Rail
{
    Side  side = Side::None;
    Box   box;      // the whole column
    float cell = 0; // an icon's share of its height
    float pad  = 0;
};

// Where the 3D view has room for the column.
struct Room
{
    float width  = 0; // of the view
    float height = 0;
    float top    = 0; // under the toolbars in the corner
    float bottom = 0; // over what is in the lower corner (the view cube)
};

// The column starts at `top`, where the settings page starts, as far as it has room there: in a low window it moves up.
// Where the whole edge is too short for it its cells get lower, and only then it goes on into the lower corner.
inline Rail lay_out(int count, float top, const Room &room, Side side, const Metrics &m)
{
    if (count <= 0 || side == Side::None || room.width < m.width)
        return {};
    float bottom = std::min(room.bottom, room.height);
    if (bottom - room.top < count * m.cell_min + 2 * m.pad)
        bottom = room.height;
    const float cell   = std::clamp(std::floor((bottom - room.top - 2 * m.pad) / count), m.cell_min, m.cell);
    const float height = count * cell + 2 * m.pad;
    const float lowest = std::max(0.f, std::floor(bottom - height));
    const float y      = std::round(std::clamp(top, std::min(room.top, lowest), lowest));
    return {side, {side == Side::Left ? 0.f : room.width - m.width, y, m.width, height}, cell, m.pad};
}

inline Box cell_box(const Rail &rail, int item)
{
    return {rail.box.x, rail.box.y + rail.pad + item * rail.cell, rail.box.width, rail.cell};
}

// How a page with changed settings is marked: with their number, or with a dot where the cell is too low for it.
enum class Mark { None, Dot, Number };

inline Mark mark_for(int changes, float cell, const Metrics &m)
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
    float y = cell.y + std::floor((cell.height - m.icon) / 2);
    if (mark == Mark::Number)
        y = std::max(y, cell.y + m.badge + 2 * m.gap);
    return {cell.x + std::floor((cell.width - m.icon) / 2), y, m.icon, m.icon};
}

// The number or the dot, in the cell's top right corner. `text_width`: the number's.
inline Box mark_box(const Box &cell, Mark mark, float text_width, const Metrics &m)
{
    if (mark == Mark::None)
        return {};
    const float height = mark == Mark::Number ? m.badge : m.dot;
    const float width  = mark == Mark::Number ? std::clamp(std::ceil(text_width + m.badge / 2), m.badge, std::max(m.badge, cell.width - 4 * m.gap)) : m.dot;
    return {cell.right() - 2 * m.gap - width, cell.y + m.gap, width, height};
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
