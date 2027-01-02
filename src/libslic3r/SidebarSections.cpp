#include "SidebarSections.hpp"

#include <set>
#include <tuple>
#include <utility>

#include "nlohmann/json.hpp"

namespace Slic3r {
namespace SidebarSections {

// ---- Arrangement -------------------------------------------------------------------------------------------------------------

Arrangement::Arrangement() { m_columns[0].assign(ALL.begin(), ALL.end()); }

size_t Arrangement::column_of(Section section) const
{
    for (size_t i = 0; i < COUNT; ++i)
        if (std::find(m_columns[i].begin(), m_columns[i].end(), section) != m_columns[i].end())
            return i;
    return 0;
}

size_t Arrangement::own_column(Section section)
{
    const size_t from = column_of(section);
    if (m_columns[from].size() == 1)
        return from;
    // It shares a column, so the three sections fill two columns at most.
    size_t to = 1;
    while (to + 1 < COUNT && !m_columns[to].empty())
        ++to;
    m_columns[from].erase(std::find(m_columns[from].begin(), m_columns[from].end(), section));
    m_columns[to].push_back(section);
    return to;
}

// Below the last section that usually stands above it.
static void insert_in_order(std::vector<Section> &column, Section section)
{
    size_t at = 0;
    for (size_t i = 0; i < column.size(); ++i)
        if (column[i] < section)
            at = i + 1;
    column.insert(column.begin() + at, section);
}

size_t Arrangement::to_column(Section section, size_t into)
{
    const size_t from = column_of(section);
    if (into >= COUNT || from == into)
        return 0;
    m_columns[from].erase(std::find(m_columns[from].begin(), m_columns[from].end(), section));
    insert_in_order(m_columns[into], section);
    return fill_first();
}

bool Arrangement::can_move(Section section, int by) const
{
    const std::vector<Section> &column = m_columns[column_of(section)];
    const auto                  at     = std::find(column.begin(), column.end(), section);
    return by < 0 ? at != column.begin() : at != column.end() && at + 1 != column.end();
}

bool Arrangement::move(Section section, int by)
{
    if (!can_move(section, by))
        return false;
    std::vector<Section> &column = m_columns[column_of(section)];
    const auto            at     = std::find(column.begin(), column.end(), section);
    std::iter_swap(at, by < 0 ? at - 1 : at + 1);
    return true;
}

size_t Arrangement::insert(const std::vector<Section> &sections, size_t into, size_t index)
{
    if (into >= COUNT || sections.empty())
        return 0;
    const auto moves = [&sections](Section section) { return std::find(sections.begin(), sections.end(), section) != sections.end(); };
    std::vector<Section> target = m_columns[into];
    index                       = std::min(index, target.size());
    index -= size_t(std::count_if(target.begin(), target.begin() + index, moves));
    for (std::vector<Section> &column : m_columns)
        column.erase(std::remove_if(column.begin(), column.end(), moves), column.end());
    m_columns[into].insert(m_columns[into].begin() + index, sections.begin(), sections.end());
    return fill_first();
}

size_t Arrangement::fill_first()
{
    if (!m_columns[0].empty())
        return 0;
    for (const Section section : ALL)
        for (size_t i = 1; i < COUNT; ++i)
            if (std::find(m_columns[i].begin(), m_columns[i].end(), section) != m_columns[i].end()) {
                m_columns[0].swap(m_columns[i]);
                return i;
            }
    return 0;
}

Arrangement Arrangement::from_columns(const std::array<std::vector<Section>, COUNT> &columns)
{
    Arrangement       out;
    std::set<Section> seen;
    for (size_t i = 0; i < COUNT; ++i) {
        out.m_columns[i].clear();
        for (const Section section : columns[i])
            if (seen.insert(section).second)
                out.m_columns[i].push_back(section);
    }
    for (const Section section : ALL)
        if (seen.count(section) == 0)
            insert_in_order(out.m_columns[0], section);
    out.fill_first();
    return out;
}

// ---- Places ------------------------------------------------------------------------------------------------------------------

void separate(const Arrangement &arrangement, Placements &places)
{
    std::set<std::tuple<Side, int, int>> taken;
    int                                  outer = 0;
    for (size_t i = 0; i < COUNT; ++i) {
        // Its window would stay, hidden and with the smallest and largest size that the last sections needed.
        if (arrangement.column(i).empty())
            places[i].floating = false;
        else if (!places[i].floating)
            outer = std::max(outer, places[i].layer);
    }
    for (size_t i = 0; i < COUNT; ++i) {
        Placement &place = places[i];
        place.bottom     = place.bottom && is_compact(arrangement, places, i);
        if (arrangement.column(i).empty() || place.floating)
            continue;
        if (!taken.insert({place.side, place.layer, place.row}).second) {
            place.layer = ++outer;
            place.row   = 0;
            taken.insert({place.side, place.layer, place.row});
        }
    }
}

bool is_compact(const Arrangement &arrangement, const Placements &places, size_t column)
{
    const std::vector<Section> &sections = arrangement.column(column);
    return !sections.empty() && !places[column].floating && std::find(sections.begin(), sections.end(), Section::Process) == sections.end();
}

std::optional<size_t> main_column(const Arrangement &arrangement, const Placements &places)
{
    for (size_t i = 0; i < COUNT; ++i)
        if (!arrangement.column(i).empty() && !places[i].floating)
            return i;
    return std::nullopt;
}

// The other compact column of a side, if there is one.
static std::optional<size_t> compact_on(const Arrangement &arrangement, const Placements &places, Side side, size_t but)
{
    for (size_t i = 0; i < COUNT; ++i)
        if (i != but && is_compact(arrangement, places, i) && places[i].side == side)
            return i;
    return std::nullopt;
}

bool can_move(const Arrangement &arrangement, const Placements &places, Section section, Move move)
{
    const size_t column = arrangement.column_of(section);
    const bool   alone  = arrangement.alone(section);
    switch (move) {
    case Move::Window: return !alone || !places[column].floating;
    case Move::LeftColumn: return !alone || places[column].floating || places[column].side != Side::Left;
    case Move::RightColumn: return !alone || places[column].floating || places[column].side != Side::Right;
    case Move::Top: return is_compact(arrangement, places, column) && places[column].bottom;
    case Move::Bottom: return is_compact(arrangement, places, column) && !places[column].bottom;
    case Move::Up: return arrangement.can_move(section, -1);
    case Move::Down: return arrangement.can_move(section, 1);
    case Move::Back: return main_column(arrangement, places) != column;
    }
    return false;
}

// The column that became column 0 brings its place.
static void take_over(Placements &places, size_t from)
{
    if (from != 0)
        places[0] = places[from];
}

bool apply_move(Arrangement &arrangement, Placements &places, Section section, Move move, const Rect &window)
{
    if (!can_move(arrangement, places, section, move))
        return false;
    const size_t from = arrangement.column_of(section);
    switch (move) {
    case Move::Up: return arrangement.move(section, -1);
    case Move::Down: return arrangement.move(section, 1);
    case Move::Top:
    case Move::Bottom: places[from].bottom = move == Move::Bottom; break;
    case Move::Back:
        if (const std::optional<size_t> into = main_column(arrangement, places))
            take_over(places, arrangement.to_column(section, *into));
        else
            places[from].floating = false;
        break;
    case Move::Window: {
        const size_t to    = arrangement.own_column(section);
        places[to]         = places[from];
        places[to].floating = true;
        places[to].window  = window;
        break;
    }
    case Move::LeftColumn:
    case Move::RightColumn: {
        const size_t to    = arrangement.own_column(section);
        int          outer = 0; // the UV editor docks at 0
        for (size_t i = 0; i < COUNT; ++i)
            if (i != to && !arrangement.column(i).empty() && !places[i].floating)
                outer = std::max(outer, places[i].layer);
        places[to]          = places[from];
        places[to].floating = false;
        places[to].side     = move == Move::RightColumn ? Side::Right : Side::Left;
        places[to].layer    = outer + 1;
        places[to].row      = 0;
        // At the free end of the side.
        const std::optional<size_t> other = compact_on(arrangement, places, places[to].side, to);
        places[to].bottom                 = other && !places[*other].bottom;
        break;
    }
    }
    separate(arrangement, places);
    return true;
}

void close_window(Arrangement &arrangement, Placements &places, size_t column)
{
    if (column >= COUNT || arrangement.column(column).empty() || !places[column].floating)
        return;
    const std::optional<size_t> into = main_column(arrangement, places);
    if (!into) {
        places[column].floating = false;
    } else {
        // Column 0 empties with its last section only.
        const std::vector<Section> sections = arrangement.column(column);
        for (const Section section : sections)
            take_over(places, arrangement.to_column(section, *into));
    }
    separate(arrangement, places);
}

// ---- Dragging ----------------------------------------------------------------------------------------------------------------

bool whole_column(const Arrangement &arrangement, const Dragged &what)
{
    return !what.section || arrangement.column(what.column).size() <= 1;
}

std::vector<Section> dragged_sections(const Arrangement &arrangement, const Dragged &what)
{
    return whole_column(arrangement, what) ? arrangement.column(what.column) : std::vector<Section>{*what.section};
}

std::vector<size_t> docked_columns(const Arrangement &arrangement, const Placements &places, Side side, bool compact)
{
    std::vector<size_t> out;
    for (size_t i = 0; i < COUNT; ++i)
        if (!arrangement.column(i).empty() && !places[i].floating && places[i].side == side)
            out.push_back(i);
    std::stable_sort(out.begin(), out.end(), [&](size_t a, size_t b) {
        if (compact && is_compact(arrangement, places, a) != is_compact(arrangement, places, b))
            return is_compact(arrangement, places, b);
        return places[a].layer != places[b].layer ? places[a].layer > places[b].layer : places[a].row < places[b].row;
    });
    return out;
}

std::array<Rect, COUNT> column_rects(const Arrangement &arrangement, const Placements &places, const Scene &scene)
{
    std::array<Rect, COUNT> out;
    Rect                    view = scene.area;
    for (const Side side : {Side::Left, Side::Right})
        for (const size_t column : docked_columns(arrangement, places, side, scene.compact)) {
            if (scene.compact && is_compact(arrangement, places, column))
                continue;
            const int width = places[column].width > 0 ? places[column].width : scene.width;
            out[column]     = {side == Side::Left ? view.x : view.x + view.w - width, view.y, width, view.h};
            view.w -= width + scene.sash;
            if (side == Side::Left)
                view.x += width + scene.sash;
        }
    if (scene.compact) {
        const std::array<Rect, COUNT> compact = compact_rects(arrangement, places, view, scene);
        for (size_t i = 0; i < COUNT; ++i)
            if (is_compact(arrangement, places, i))
                out[i] = compact[i];
    }
    return out;
}

int min_width(const Arrangement &arrangement, size_t column, const std::array<int, COUNT> &min_widths)
{
    int width = 0;
    for (const Section section : arrangement.column(column))
        width = std::max(width, min_widths[size_t(section)]);
    return width;
}

std::array<Rect, COUNT> compact_rects(const Arrangement &arrangement, const Placements &places, const Rect &view, const Scene &scene)
{
    // There are two at most: the third column has the Process section.
    std::vector<size_t> columns;
    for (const Side side : {Side::Left, Side::Right})
        for (const size_t column : docked_columns(arrangement, places, side, true))
            if (is_compact(arrangement, places, column))
                columns.push_back(column);
    const bool stacked = columns.size() == 2 && places[columns[0]].side == places[columns[1]].side &&
                         places[columns[0]].bottom != places[columns[1]].bottom;

    std::array<int, COUNT> widths{}, heights{};
    for (const size_t column : columns) {
        widths[column]  = std::max(places[column].width > 0 ? places[column].width : scene.width, min_width(arrangement, column, scene.min_widths));
        heights[column] = scene.frame;
        for (const Section section : arrangement.column(column))
            heights[column] += scene.heights[size_t(section)];
    }
    // Too wide: first down to what their sections need, each by the same part of what it has more, and then below that.
    const auto narrow = [&](const std::vector<size_t> &beside) {
        const long long room  = std::max<long long>(0, view.w - (long long) beside.size() * scene.sash);
        long long       total = 0, least = 0;
        for (const size_t column : beside) {
            total += widths[column];
            least += std::min(widths[column], min_width(arrangement, column, scene.min_widths));
        }
        if (total <= room)
            return;
        for (const size_t column : beside) {
            const long long width = widths[column], low = std::min<long long>(width, min_width(arrangement, column, scene.min_widths));
            widths[column] = int(least >= room ? low * room / std::max(1LL, least) : low + (width - low) * (room - least) / (total - least));
        }
    };
    if (stacked) {
        for (const size_t column : columns)
            narrow({column});
        // Not high enough for both: the smaller one keeps its height, up to half of it, and the other scrolls.
        const int room = std::max(0, view.h - scene.sash);
        int      *less = &heights[columns[0]], *more = &heights[columns[1]];
        if (*less + *more > room) {
            if (*less > *more)
                std::swap(less, more);
            *less = std::min(*less, room / 2);
            *more = room - *less;
        }
    } else
        narrow(columns);

    std::array<Rect, COUNT> out;
    std::array<int, 2>      used{};
    for (const size_t column : columns) {
        const bool left   = places[column].side == Side::Left;
        int       &offset = used[left ? 0 : 1];
        const int  width = widths[column], height = std::min(heights[column], view.h); // higher than the view: it scrolls
        out[column] = {left ? view.x + offset : view.x + view.w - offset - width, places[column].bottom ? view.y + view.h - height : view.y,
                       width, height};
        if (!stacked)
            offset += width + scene.sash;
    }
    return out;
}

int covered_width(const std::vector<Covered> &side, int from, int to)
{
    int width = 0;
    for (const Covered &column : side)
        if (column.bottom > from && column.top < to)
            width = std::max(width, column.width);
    return width;
}

int toolbars_top(const std::array<std::vector<Covered>, 2> &covered, int view_width, int view_height, int height, int enough)
{
    std::vector<int> tops{0};
    for (const std::vector<Covered> &side : covered)
        for (const Covered &column : side)
            if (column.bottom <= view_height * 2 / 3)
                tops.push_back(column.bottom);
    std::sort(tops.begin(), tops.end());
    const auto free_at = [&](int top) {
        return view_width - covered_width(covered[0], top, top + height) - covered_width(covered[1], top, top + height);
    };
    // The lower, the more is free: what the lowest place has is the most there is, and a little less will do.
    const int most = free_at(tops.back());
    for (const int top : tops)
        if (const int width = free_at(top); width >= enough || (width > 0 && width >= most * 0.85))
            return top;
    return tops.back();
}

int panels_bottom(const std::array<std::vector<Covered>, 2> &covered, int view_width, int view_height, int top, int enough)
{
    std::array<std::vector<Covered>, 2> upside_down;
    for (size_t side = 0; side < covered.size(); ++side)
        for (const Covered &column : covered[side])
            if (column.bottom > top)
                upside_down[side].push_back({column.width, view_height - column.bottom, view_height - column.top});
    return view_height - toolbars_top(upside_down, view_width, view_height, view_height - top, enough);
}

bool preview_panels_left(const Arrangement &arrangement, const Placements &places)
{
    const Placement &process = places[arrangement.column_of(Section::Process)];
    return !process.floating && process.side == Side::Right && compact_on(arrangement, places, Side::Right, COUNT) &&
           !compact_on(arrangement, places, Side::Left, COUNT);
}

Span free_edge(const std::array<std::vector<Covered>, 2> &covered, Side side, int view_width, int bottom, int enough)
{
    const size_t         own = side == Side::Left ? 0 : 1;
    std::vector<Covered> in_the_way = covered[own];
    for (const Covered &column : covered[1 - own])
        if (view_width - column.width < enough)
            in_the_way.push_back(column);
    std::sort(in_the_way.begin(), in_the_way.end(), [](const Covered &a, const Covered &b) { return a.top < b.top; });
    Span best;
    int  free_from = 0;
    const auto free_to = [&](int to) {
        if (to - free_from > best.height())
            best = {free_from, to};
    };
    for (const Covered &column : in_the_way) {
        free_to(std::min(column.top, bottom));
        free_from = std::max(free_from, column.bottom);
    }
    free_to(bottom);
    return best;
}

PreviewPanels preview_panels(const std::array<std::vector<Covered>, 2> &covered, bool left, int view_width, int left_bottom, int bottom, int enough, int need, int slack,
                             const PreviewPanels &now)
{
    const auto fits = [&](bool at_left, const Span &span) { return span.height() >= need - (now.fits && now.left == at_left ? slack : 0); };
    if (left)
        if (const Span span = free_edge(covered, Side::Left, view_width, left_bottom, enough); fits(true, span))
            return {true, true, span};
    if (const Span span = free_edge(covered, Side::Right, view_width, bottom, enough); fits(false, span))
        return {false, true, span};
    return {false, false, {0, bottom}};
}

Drop drop_at(const Arrangement &arrangement, const Placements &places, const Dragged &what, int x, int y, bool may_dock, const Scene &scene)
{
    const bool whole = whole_column(arrangement, what);
    const Drop window{Drop::Kind::Window};
    const std::vector<Section> sections = dragged_sections(arrangement, what);
    const bool compact = scene.compact && std::find(sections.begin(), sections.end(), Section::Process) == sections.end();
    // The end of a side that is free, or where the pointer is.
    const auto at_bottom = [&](Side side) {
        if (!compact)
            return false;
        const std::optional<size_t> other = compact_on(arrangement, places, side, whole ? what.column : COUNT);
        return other ? !places[*other].bottom : y >= scene.view.y + scene.view.h / 2;
    };

    // Number `outside` among the columns of a side: a column that moves as a whole is not one of them.
    const auto beside = [&](size_t column, bool nearer_to_view) {
        Drop drop{Drop::Kind::Column, places[column].side};
        drop.bottom = compact && is_compact(arrangement, places, column) ? places[column].bottom : at_bottom(drop.side);
        for (const size_t other : docked_columns(arrangement, places, drop.side, scene.compact)) {
            if (other == column) {
                drop.outside += nearer_to_view ? 1 : 0;
                break;
            }
            drop.outside += whole && other == what.column ? 0 : 1;
        }
        return drop;
    };

    // The windows are above the docked columns.
    for (const bool floating : {true, false})
        for (size_t i = 0; i < COUNT; ++i) {
            const Rect &rect = scene.columns[i];
            if (arrangement.column(i).empty() || places[i].floating != floating || !rect.contains(x, y))
                continue;
            // A window that is dragged is always under the pointer: what counts is what lies below it.
            if (whole && floating && i == what.column)
                continue;
            if (!may_dock)
                return window;
            // A docked column has to leave its place first.
            if (whole && i == what.column)
                return {};
            if (!floating) {
                const bool left = x < rect.x + scene.column_edge, right = x >= rect.x + rect.w - scene.column_edge;
                if (left || right)
                    return beside(i, left == (places[i].side == Side::Right));
            }
            const std::vector<Section> &column = arrangement.column(i);
            Drop                        join{Drop::Kind::Join};
            join.into = i;
            while (join.index < column.size()) {
                const Rect &section = scene.sections[size_t(column[join.index])];
                if (y < section.y + section.h / 2)
                    break;
                ++join.index;
            }
            if (i == what.column) {
                const size_t at = size_t(std::find(column.begin(), column.end(), *what.section) - column.begin());
                if (join.index == at || join.index == at + 1)
                    return {};
            }
            return join;
        }

    if (may_dock && scene.view.contains(x, y)) {
        const bool left = x < scene.view.x + scene.view_edge, right = x >= scene.view.x + scene.view.w - scene.view_edge;
        if (left || right) {
            Drop drop{Drop::Kind::Column, left ? Side::Left : Side::Right};
            // Nearest to the view, but under the pointer: a compact column pushes the others away from the edge of the view.
            for (const size_t other : docked_columns(arrangement, places, drop.side, scene.compact))
                if (!(whole && other == what.column) && !(scene.compact && is_compact(arrangement, places, other)))
                    ++drop.outside;
            drop.bottom = at_bottom(drop.side);
            return drop;
        }
        // Straight up or down from a compact column: to the other end of its side.
        if (compact && is_compact(arrangement, places, what.column)) {
            const Side side = places[what.column].side;
            Drop       drop{Drop::Kind::Column, side};
            drop.bottom = !places[what.column].bottom;
            for (const size_t other : docked_columns(arrangement, places, side, true))
                drop.outside += is_compact(arrangement, places, other) ? 0 : 1;
            if (!compact_on(arrangement, places, side, what.column) && drop_hint(arrangement, places, what, drop, {}, scene).contains(x, y))
                return drop;
        }
    }
    return window;
}

bool apply_drop(Arrangement &arrangement, Placements &places, const Dragged &what, const Drop &drop, const Rect &window, bool compact)
{
    if (what.column >= COUNT || arrangement.column(what.column).empty())
        return false;
    const Arrangement  before        = arrangement;
    const Placements   before_places = places;
    const bool         whole         = whole_column(arrangement, what);
    const auto         own_column    = [&] {
        const size_t to = whole ? what.column : arrangement.own_column(*what.section);
        if (to != what.column)
            places[to] = places[what.column];
        return to;
    };
    switch (drop.kind) {
    case Drop::Kind::None: return false;
    case Drop::Kind::Window: {
        const size_t to     = own_column();
        places[to].floating = true;
        places[to].window   = window;
        break;
    }
    case Drop::Kind::Column: {
        const size_t to     = own_column();
        places[to].floating = true; // not one of the docked ones
        std::vector<size_t> order = docked_columns(arrangement, places, drop.side, compact);
        order.insert(order.begin() + std::min(drop.outside, order.size()), to);
        places[to].floating = false;
        places[to].side     = drop.side;
        places[to].bottom   = drop.bottom;
        // Layer 0 is the UV editor's, which docks beside them.
        for (size_t i = 0; i < order.size(); ++i) {
            places[order[i]].layer = int(order.size() - i);
            places[order[i]].row   = 0;
        }
        break;
    }
    case Drop::Kind::Join:
        if (drop.into >= COUNT || arrangement.column(drop.into).empty())
            return false;
        take_over(places, arrangement.insert(dragged_sections(arrangement, what), drop.into, drop.index));
        break;
    }
    separate(arrangement, places);
    return arrangement != before || places != before_places;
}

Rect drop_hint(const Arrangement &arrangement, const Placements &places, const Dragged &what, const Drop &drop, const Rect &window, const Scene &scene)
{
    switch (drop.kind) {
    case Drop::Kind::None: break;
    case Drop::Kind::Window: return window;
    case Drop::Kind::Column: {
        Arrangement arranged = arrangement;
        Placements  placed   = places;
        apply_drop(arranged, placed, what, drop, window, scene.compact);
        return column_rects(arranged, placed, scene)[arranged.column_of(dragged_sections(arrangement, what).front())];
    }
    case Drop::Kind::Join: {
        const std::vector<Section> &column = arrangement.column(drop.into);
        if (column.empty())
            break;
        const Rect &rect  = scene.columns[drop.into];
        const bool  below = drop.index >= column.size();
        const Rect &next  = scene.sections[size_t(below ? column.back() : column[drop.index])];
        const int   y     = (below ? next.y + next.h : next.y) - scene.bar / 2;
        return {next.x, std::clamp(y, rect.y, std::max(rect.y, rect.y + rect.h - scene.bar)), next.w, scene.bar};
    }
    }
    return {};
}

// ---- Saving ------------------------------------------------------------------------------------------------------------------

constexpr int SAVED_VERSION = 1;

std::string save(const Arrangement &arrangement, const Placements &places)
{
    if (arrangement.is_default())
        return {};
    nlohmann::json columns = nlohmann::json::array();
    for (size_t i = 0; i < COUNT; ++i) {
        nlohmann::json sections = nlohmann::json::array();
        for (const Section section : arrangement.column(i))
            sections.push_back(name(section));
        nlohmann::json column{{"sections", std::move(sections)}};
        if (places[i].bottom)
            column["bottom"] = true;
        if (i > 0 && !arrangement.column(i).empty()) {
            const Placement &place = places[i];
            column["floating"]     = place.floating;
            column["side"]         = place.side == Side::Right ? "right" : "left";
            column["layer"]        = place.layer;
            column["row"]          = place.row;
            column["width"]        = place.width;
            column["window"]       = {place.window.x, place.window.y, place.window.w, place.window.h};
        }
        columns.push_back(std::move(column));
    }
    return nlohmann::json{{"version", SAVED_VERSION}, {"columns", std::move(columns)}}.dump();
}

static int number(const nlohmann::json &value, int low, int high)
{
    if (!value.is_number())
        return std::clamp(0, low, high);
    const double number = value.get<double>();
    return number <= low ? low : number >= high ? high : int(number); // before the cast: a damaged number may not fit an int
}

static int number(const nlohmann::json &object, const char *key, int low, int high)
{
    const auto it = object.find(key);
    return it == object.end() ? std::clamp(0, low, high) : number(*it, low, high);
}

bool load(const std::string &text, Arrangement &arrangement, Placements &places)
{
    arrangement = Arrangement();
    if (text.empty())
        return false;
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (!root.is_object() || number(root, "version", 0, 1000000) != SAVED_VERSION)
        return false;
    const auto saved = root.find("columns");
    if (saved == root.end() || !saved->is_array())
        return false;

    constexpr int                           FAR_OFF = 1000000; // pixels, for a damaged position; the screens decide later
    std::array<std::vector<Section>, COUNT> columns;
    Placements                              loaded = places;
    for (size_t i = 0; i < std::min(COUNT, saved->size()); ++i) {
        const nlohmann::json &column = (*saved)[i];
        if (!column.is_object())
            continue;
        if (const auto sections = column.find("sections"); sections != column.end() && sections->is_array())
            for (const nlohmann::json &value : *sections)
                for (const Section section : ALL)
                    if (value.is_string() && value.get<std::string>() == name(section))
                        columns[i].push_back(section);
        const auto bottom = column.find("bottom");
        loaded[i].bottom  = bottom != column.end() && bottom->is_boolean() && bottom->get<bool>();
        if (i == 0)
            continue;
        Placement  place;
        place.bottom        = loaded[i].bottom;
        const auto floating = column.find("floating");
        const auto side     = column.find("side");
        place.floating      = floating != column.end() && floating->is_boolean() && floating->get<bool>();
        place.side          = side != column.end() && side->is_string() && side->get<std::string>() == "right" ? Side::Right : Side::Left;
        place.layer         = number(column, "layer", 0, 1000);
        place.row           = number(column, "row", 0, 1000);
        place.width         = number(column, "width", 0, 20000);
        if (const auto window = column.find("window"); window != column.end() && window->is_array() && window->size() == 4)
            place.window = {number((*window)[0], -FAR_OFF, FAR_OFF), number((*window)[1], -FAR_OFF, FAR_OFF),
                            number((*window)[2], 0, 20000), number((*window)[3], 0, 20000)};
        loaded[i] = place;
    }
    arrangement = Arrangement::from_columns(columns);
    places      = loaded;
    for (size_t i = 0; i < COUNT; ++i)
        places[i].bottom = places[i].bottom && is_compact(arrangement, places, i);
    return true;
}

std::string without_panes(const std::string &layout, const std::vector<std::string> &names)
{
    // "|" and ";" within a value are escaped with a backslash.
    std::vector<std::string> parts(1);
    for (size_t i = 0; i < layout.size(); ++i) {
        if (layout[i] == '\\' && i + 1 < layout.size()) {
            parts.back() += layout[i];
            parts.back() += layout[++i];
        } else if (layout[i] == '|')
            parts.emplace_back();
        else
            parts.back() += layout[i];
    }
    const auto field = [](const std::string &pane, const std::string &key) -> std::string {
        const std::string whole = ";" + pane;
        const size_t      at    = whole.find(";" + key + "=");
        if (at == std::string::npos)
            return {};
        const size_t start = at + key.size() + 2;
        return whole.substr(start, whole.find(';', start) - start);
    };
    const auto dock_of = [&field](const std::string &pane) {
        return "dock_size(" + field(pane, "dir") + "," + field(pane, "layer") + "," + field(pane, "row") + ")=";
    };
    const auto is_removed = [&](const std::string &part) {
        return part.rfind("name=", 0) == 0 && std::find(names.begin(), names.end(), field(part, "name")) != names.end();
    };
    std::set<std::string> gone, kept;
    for (const std::string &part : parts)
        if (part.rfind("name=", 0) == 0)
            (is_removed(part) ? gone : kept).insert(dock_of(part));
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        const std::string &part = parts[i];
        if (is_removed(part))
            continue;
        if (part.rfind("dock_size(", 0) == 0) {
            const std::string dock = part.substr(0, part.find('=') + 1);
            if (gone.count(dock) > 0 && kept.count(dock) == 0)
                continue;
        }
        out += part;
        if (i + 1 < parts.size())
            out += '|';
    }
    return out;
}

} // namespace SidebarSections
} // namespace Slic3r
