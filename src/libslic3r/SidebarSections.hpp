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
#include <cstdlib>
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
    bool contains(int px, int py) const { return px >= x && px < x + w && py >= y && py < y + h; }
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
    // Into column `into`, at its usual place between the others there. Returns the column whose place column 0 has to take (its
    // sections are in column 0 now): 0 when column 0 stays where it is.
    size_t to_column(Section section, size_t into);
    // Some sections, in their order, into column `into` above its section number `index` (or below the last one), counted
    // before they leave. Returns as to_column().
    size_t insert(const std::vector<Section> &sections, size_t into, size_t index);
    // `by` -1: one up, 1: one down. False: it is the first or last one of its column.
    bool   can_move(Section section, int by) const;
    bool   move(Section section, int by);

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
    bool bottom{ false }; // a compact column (is_compact()): at the lower end of the view, not at the upper one
    Rect window;      // floating, on the screen; no size = not known
    bool operator==(const Placement &o) const
    {
        return floating == o.floating && side == o.side && layer == o.layer && row == o.row && width == o.width && bottom == o.bottom &&
               window == o.window;
    }
};
using Placements = std::array<Placement, COUNT>;

// Two columns docked in the same place would share it one above the other: the later one goes outside of every column.
// A column without sections does not float, and only a compact one is at the bottom.
void separate(const Arrangement &arrangement, Placements &places);

// A docked column without the Process section is only as high as its sections: it lies over the edge of the 3D view, which goes on
// below it. One with Process takes the whole height, and the view starts beside it.
bool is_compact(const Arrangement &arrangement, const Placements &places, size_t column);

// What the user knows as "the sidebar": column 0, or while that one floats, the first docked column. It has the collapse button.
// None: every column floats.
std::optional<size_t> main_column(const Arrangement &arrangement, const Placements &places);

// What the menu of a section title does. Top and Bottom are for compact columns.
enum class Move { Window, LeftColumn, RightColumn, Top, Bottom, Up, Down, Back };
constexpr std::array<Move, 8> MOVES{ Move::Window, Move::LeftColumn, Move::RightColumn, Move::Top, Move::Bottom, Move::Up, Move::Down, Move::Back };
bool can_move(const Arrangement &arrangement, const Placements &places, Section section, Move move);
// `window`: where the section's window opens (Move::Window). False: nothing to do.
bool apply_move(Arrangement &arrangement, Placements &places, Section section, Move move, const Rect &window = {});
// Closing the window of a floating column: its sections go back to the sidebar, or the column docks when nothing else is.
void close_window(Arrangement &arrangement, Placements &places, size_t column);

// ---- Dragging ----------------------------------------------------------------------------------------------------------------

// A section by its title, or a whole column by its grip or its window.
struct Dragged
{
    size_t                 column{ 0 };
    std::optional<Section> section;
};
std::vector<Section> dragged_sections(const Arrangement &arrangement, const Dragged &what);
// The column moves, not a part of it.
bool                 whole_column(const Arrangement &arrangement, const Dragged &what);

// What is on the screen while something is dragged.
struct Scene
{
    Rect                    area;     // the columns and the 3D view between them
    Rect                    view;     // the 3D view
    std::array<Rect, COUNT> columns;  // with the grip or the title bar; no size: not shown
    std::array<Rect, COUNT> sections; // by Section
    int                     width{ 0 };      // of a column that has none of its own
    int                     sash{ 0 };       // between a column and the view
    int                     column_edge{ 0 }; // so far inside a docked column its sides take a new column
    int                     view_edge{ 0 };   // and so far inside the 3D view
    int                     bar{ 0 };        // height of the bar that shows where a section goes in
    bool                    compact{ false }; // compact columns can be shown (is_compact()); else every column is full height
    std::array<int, COUNT>  heights{};        // by Section, as far as it needs them
    std::array<int, COUNT>  min_widths{};     // by Section
    int                     frame{ 0 };       // what a compact column adds: its grip and its lower border
};

struct Drop
{
    enum class Kind {
        None,   // where it was
        Window, // a window of its own
        Column, // a column of its own, docked at `side` with `outside` other columns between it and the window's edge
        Join,   // into column `into`, above its section `index`
    };
    Kind   kind{ Kind::None };
    Side   side{ Side::Left };
    size_t outside{ 0 };
    size_t into{ 0 };
    size_t index{ 0 };
    bool   bottom{ false }; // a compact column at the lower end of the view
    bool   operator==(const Drop &o) const
    {
        return kind == o.kind && side == o.side && outside == o.outside && into == o.into && index == o.index && bottom == o.bottom;
    }
};

// The docked columns of a side, from the window's edge to the view. With `compact` the compact ones are the last, nearest to
// the view, whatever their layers: below one further out there would be nothing to see.
std::vector<size_t> docked_columns(const Arrangement &arrangement, const Placements &places, Side side, bool compact);
// Where the docked columns are: no size for the others. From `scene` the area, the usual width and what a compact column needs.
std::array<Rect, COUNT> column_rects(const Arrangement &arrangement, const Placements &places, const Scene &scene);
// As narrow as the sections of a column allow.
int min_width(const Arrangement &arrangement, size_t column, const std::array<int, COUNT> &min_widths);
// Only the compact ones, at the edges of `view`. Wider than the view together: all of them narrower, so that they fit beside
// each other. Two at the two ends of one side lie above each other, and share the height when it is not enough for both.
std::array<Rect, COUNT> compact_rects(const Arrangement &arrangement, const Placements &places, const Rect &view, const Scene &scene);
// How far a compact column reaches into the view from the left or the right, and from where to where down.
struct Covered
{
    int  width{ 0 };
    int  top{ 0 };
    int  bottom{ 0 };
    bool operator==(const Covered &o) const { return width == o.width && top == o.top && bottom == o.bottom; }
};
// The most that the columns of a side cover between `from` and `to`.
int covered_width(const std::vector<Covered> &side, int from, int to);
// How far down in the view its toolbars, `height` high, start: at the top, beside the compact columns, or below some of them when
// less than `enough` of the width is free there. Never in the lowest third of the view.
int toolbars_top(const std::array<std::vector<Covered>, 2> &covered, int view_width, int view_height, int height, int enough);
// How far down the panels of Preview, from `top`, go: to the lower edge, or to the top of some of the columns at the bottom when
// less than `enough` of the width is free beside them. Never in the upper third of the view.
int panels_bottom(const std::array<std::vector<Covered>, 2> &covered, int view_width, int view_height, int top, int enough);

// Preview's legend and layers slider belong to the right edge of the view. To the left one when Process is docked at the right with
// every compact column beside it: then nothing covers the left edge.
bool preview_panels_left(const Arrangement &arrangement, const Placements &places);

struct Span
{
    int  top{ 0 };
    int  bottom{ 0 };
    int  height() const { return bottom - top; }
    bool operator==(const Span &o) const { return top == o.top && bottom == o.bottom; }
};
// The highest free part of an edge of the view above `bottom`. A column at the other edge is in the way as well when it leaves less
// than `enough` of the width.
Span free_edge(const std::array<std::vector<Covered>, 2> &covered, Side side, int view_width, int bottom, int enough);

// Where the legend and the layers slider are, from top to bottom: at the edge in the free part of it when that is `need` high. Too low
// at the left edge (a small window): at the right one if there is room.
struct PreviewPanels
{
    bool left{ false };
    bool fits{ true }; // no: at the right, beside the columns and the whole height
    Span span;
};
// The edges end at `bottom`, the left one at `left_bottom` (above the view cube). `now`: the last answer. Having found room they keep
// it until `slack` of `need` is missing, so that they do not jump at the limit.
PreviewPanels preview_panels(const std::array<std::vector<Covered>, 2> &covered, bool left, int view_width, int left_bottom, int bottom, int enough, int need, int slack,
                             const PreviewPanels &now);

// What letting go at this place does. `may_dock` false: always a window (a key is held).
Drop drop_at(const Arrangement &arrangement, const Placements &places, const Dragged &what, int x, int y, bool may_dock, const Scene &scene);
// `window`: where a window opens. `compact` as in the scene of the drop. False: nothing changed.
bool apply_drop(Arrangement &arrangement, Placements &places, const Dragged &what, const Drop &drop, const Rect &window, bool compact);
// Where that is: the window or the column as it will be, or a bar between two sections.
Rect drop_hint(const Arrangement &arrangement, const Placements &places, const Dragged &what, const Drop &drop, const Rect &window, const Scene &scene);

// The left button on a title: a click folds the section, on the release, and a drag takes it along. A release without a press
// on the same title is neither: a dialog or a list closed on the press, and that was not for the title under it.
class TitlePress
{
public:
    enum class Released { Nothing, Click, Drop };

    void press(int x, int y)
    {
        m_state = State::Pressed;
        m_x     = x;
        m_y     = y;
    }
    // True while it is a drag: from the first move further than the system's distance for one.
    bool move(int x, int y, int far_x, int far_y)
    {
        if (m_state == State::Pressed && (std::abs(x - m_x) > far_x || std::abs(y - m_y) > far_y))
            m_state = State::Dragging;
        return dragging();
    }
    Released release()
    {
        const State was = m_state;
        m_state         = State::Up;
        return was == State::Dragging ? Released::Drop : was == State::Pressed ? Released::Click : Released::Nothing;
    }
    void cancel() { m_state = State::Up; }

    bool pressed() const { return m_state != State::Up; }
    bool dragging() const { return m_state == State::Dragging; }
    int  press_x() const { return m_x; }
    int  press_y() const { return m_y; }

private:
    enum class State { Up, Pressed, Dragging };
    State m_state{ State::Up };
    int   m_x{ 0 }, m_y{ 0 };
};

// AppConfig "sidebar_sections": the arrangement and the places of columns 1 and 2; of column 0 only the end of the view it is at.
// Empty for the default one.
std::string save(const Arrangement &arrangement, const Placements &places);
// False: nothing saved, damaged or from a later version; the default then. The rest of column 0's place is left alone.
bool load(const std::string &text, Arrangement &arrangement, Placements &places);

// A wxAUI layout string ("layout2|name=...|dock_size(...)=...|") without the panes `names`, as versions that do not know them
// wrote it. A dock only they were in goes too.
std::string without_panes(const std::string &layout, const std::vector<std::string> &names);

// How far a column can scroll. With the Process section it never does: that one takes the height that is left.
inline int max_scroll(bool with_process, int content_h, int window_h) { return with_process ? 0 : std::max(0, content_h - window_h); }

} // namespace SidebarSections
} // namespace Slic3r

#endif // slic3r_SidebarSections_hpp_
