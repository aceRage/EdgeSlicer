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

size_t Arrangement::merge(size_t from, size_t into, bool above)
{
    if (from >= COUNT || into >= COUNT || from == into || m_columns[from].empty() || m_columns[into].empty())
        return 0;
    std::vector<Section> &target = m_columns[into];
    target.insert(above ? target.begin() : target.end(), m_columns[from].begin(), m_columns[from].end());
    m_columns[from].clear();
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
        if (arrangement.column(i).empty() || place.floating)
            continue;
        if (!taken.insert({place.side, place.layer, place.row}).second) {
            place.layer = ++outer;
            place.row   = 0;
            taken.insert({place.side, place.layer, place.row});
        }
    }
}

std::optional<size_t> main_column(const Arrangement &arrangement, const Placements &places)
{
    for (size_t i = 0; i < COUNT; ++i)
        if (!arrangement.column(i).empty() && !places[i].floating)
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

void merge(Arrangement &arrangement, Placements &places, size_t from, size_t into, bool above)
{
    take_over(places, arrangement.merge(from, into, above));
    separate(arrangement, places);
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
        if (i == 0)
            continue;
        Placement  place;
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
