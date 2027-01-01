#ifndef slic3r_SidebarSections_hpp_
#define slic3r_SidebarSections_hpp_

// The sections of the Prepare sidebar that move as a whole (tests/design_separate_sidebar_sections.md): which column holds
// which section, where the columns are, and how that is saved. No windows here: the Plater does what this says.
//
// Up to three columns. Column 0 is the sidebar itself (its place is in AppConfig "window_layout", as ever); columns 1 and 2
// appear when a section leaves it. A column is docked at the left or right of the 3D view, or floats in a window of its own.

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

namespace Slic3r {
namespace SidebarSections {

// In the order the sidebar shows them.
enum class Section { Printer, Filaments, Process };
constexpr size_t                     COUNT = 3;
constexpr std::array<Section, COUNT> ALL{Section::Printer, Section::Filaments, Section::Process};

// For window names, the saved layout and the log; not shown to the user.
constexpr const char *name(Section section)
{
    return section == Section::Printer ? "printer" : section == Section::Filaments ? "filaments" : "process";
}

// In screen pixels.
struct Rect
{
    int x{ 0 }, y{ 0 }, w{ 0 }, h{ 0 };
    bool operator==(const Rect &o) const { return x == o.x && y == o.y && w == o.w && h == o.h; }
    bool operator!=(const Rect &o) const { return !(*this == o); }
};

// Where a saved window opens: where it was, as long as its title bar (`title_h` high) can still be taken with the mouse, that is
// at least `grab_w` of it is on one of the `screens`. Else (its monitor is gone, or has another size now) all of it on the
// screen it overlaps most, or on the first one, the main screen.
inline Rect rect_on_screens(const Rect &window, const std::vector<Rect> &screens, int title_h, int grab_w)
{
    if (screens.empty())
        return window;
    const auto overlap = [](int a, int a_len, int b, int b_len) { return std::max(0, std::min(a + a_len, b + b_len) - std::max(a, b)); };
    const Rect *best      = &screens.front();
    long long   best_area = 0;
    for (const Rect &screen : screens) {
        const int across = overlap(window.x, window.w, screen.x, screen.w);
        if (across > 0 && across >= std::min(grab_w, window.w) && window.y >= screen.y && window.y + title_h <= screen.y + screen.h)
            return window;
        if (const long long area = (long long) across * overlap(window.y, window.h, screen.y, screen.h); area > best_area) {
            best      = &screen;
            best_area = area;
        }
    }
    Rect moved = window;
    moved.w    = std::min(window.w, best->w);
    moved.h    = std::min(window.h, best->h);
    moved.x    = std::clamp(window.x, best->x, best->x + best->w - moved.w);
    moved.y    = std::clamp(window.y, best->y, best->y + best->h - moved.h);
    return moved;
}

// Which column holds which section, from top to bottom. Every section is in exactly one column, and column 0 is never empty.
class Arrangement
{
public:
    Arrangement();

    const std::vector<Section> &column(size_t index) const { return m_columns[index]; }
    size_t                      column_of(Section section) const;
    bool                        alone(Section section) const { return m_columns[column_of(section)].size() == 1; }
    // Everything in the sidebar, in the usual order.
    bool                        is_default() const { return *this == Arrangement(); }
    bool                        operator==(const Arrangement &o) const { return m_columns == o.m_columns; }
    bool                        operator!=(const Arrangement &o) const { return !(*this == o); }

    // A column with only this section in it, and which one that is.
    size_t own_column(Section section);
    // Into column `into`, at its usual place between the others there. Returns as merge().
    size_t to_column(Section section, size_t into);
    // `by` -1: one up, 1: one down. False: it is the first or last one of its column.
    bool   can_move(Section section, int by) const;
    bool   move(Section section, int by);
    // Column `from` was dropped above or below column `into`. Returns the column whose place column 0 has to take (its sections
    // are in column 0 now): 0 when column 0 stays where it is.
    size_t merge(size_t from, size_t into, bool above);

    // From saved columns, with any of the sections missing, twice or in a column 0 left empty.
    static Arrangement from_columns(const std::array<std::vector<Section>, COUNT> &columns);

private:
    size_t fill_first();

    std::array<std::vector<Section>, COUNT> m_columns;
};

enum class Side { Left, Right };

struct Placement
{
    bool floating{ false };
    // Docked: columns on the same side lie beside each other, a higher layer nearer the window's edge, and within a layer a
    // lower row nearer the edge.
    Side side{ Side::Left };
    int  layer{ 0 };
    int  row{ 0 };
    int  width{ 0 };  // docked; 0 = as shipped
    Rect window;      // floating, on the screen; no size = not known
    bool operator==(const Placement &o) const
    {
        return floating == o.floating && side == o.side && layer == o.layer && row == o.row && width == o.width && window == o.window;
    }
};
using Placements = std::array<Placement, COUNT>;

// Two columns docked in the same place would share it one above the other: the later one goes outside of every column.
// A column without sections does not float.
void separate(const Arrangement &arrangement, Placements &places);

// What the user knows as "the sidebar": column 0, or while that one floats, the first docked column. It has the collapse button.
// None: every column floats.
std::optional<size_t> main_column(const Arrangement &arrangement, const Placements &places);

// What the menu of a section title does.
enum class Move { Window, LeftColumn, RightColumn, Up, Down, Back };
constexpr std::array<Move, 6> MOVES{ Move::Window, Move::LeftColumn, Move::RightColumn, Move::Up, Move::Down, Move::Back };
bool can_move(const Arrangement &arrangement, const Placements &places, Section section, Move move);
// `window`: where the section's window opens (Move::Window). False: nothing to do.
bool apply_move(Arrangement &arrangement, Placements &places, Section section, Move move, const Rect &window = {});
// Closing the window of a floating column: its sections go back to the sidebar, or the column docks when nothing else is.
void close_window(Arrangement &arrangement, Placements &places, size_t column);
// A column dropped on another one (Arrangement::merge()).
void merge(Arrangement &arrangement, Placements &places, size_t from, size_t into, bool above);

// AppConfig "sidebar_sections": the arrangement and the places of columns 1 and 2. Empty for the default one.
std::string save(const Arrangement &arrangement, const Placements &places);
// False: nothing saved, damaged or from a later version; the default then. Column 0's place is left alone.
bool load(const std::string &text, Arrangement &arrangement, Placements &places);

// A wxAUI layout string ("layout2|name=...|dock_size(...)=...|") without the panes `names`, as versions that do not know them
// wrote it. A dock only they were in goes too.
std::string without_panes(const std::string &layout, const std::vector<std::string> &names);

// How far a column can scroll. With the Process section it never does: that one takes the height that is left.
inline int max_scroll(bool with_process, int content_h, int window_h) { return with_process ? 0 : std::max(0, content_h - window_h); }

} // namespace SidebarSections
} // namespace Slic3r

#endif // slic3r_SidebarSections_hpp_
