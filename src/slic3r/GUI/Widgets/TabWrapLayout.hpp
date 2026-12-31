#ifndef slic3r_GUI_TabWrapLayout_hpp_
#define slic3r_GUI_TabWrapLayout_hpp_

// Edge: the rules of the wrapping settings page tabs (Widgets/TabWrap) that need no window.

#include <algorithm>
#include <climits>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace TabWrapLayout {

struct Place
{
    int row   = 0;
    int x     = 0; // from the left end of the row
    int width = 0;
};

// Places tabs of the given widths in rows of `room` with `gap` between two tabs. As few rows as hold them, in
// their order, and shared out so that the widest row is as narrow as it can be. Every row is then filled: what is
// left over goes to its tabs in equal parts. A tab wider than the room gets a row of its own and the room's width.
inline std::vector<Place> lay_out(std::vector<int> widths, int room, int gap)
{
    const int          count = int(widths.size());
    std::vector<Place> places(widths.size());
    if (count == 0)
        return places;
    room = std::max(room, 1);
    gap  = std::max(gap, 0);
    for (int& width : widths)
        width = std::clamp(width, 1, room);

    auto span = [&](int from, int to) {
        int sum = gap * (to - from - 1);
        for (int i = from; i < to; ++i)
            sum += widths[i];
        return sum;
    };
    // widest[k][i]: the narrowest the widest row can be with the first i tabs on k rows; cut[k][i]: where its last
    // row starts.
    std::vector<std::vector<int>> widest(count + 1, std::vector<int>(count + 1, INT_MAX));
    std::vector<std::vector<int>> cut(count + 1, std::vector<int>(count + 1, 0));
    widest[0][0] = 0;
    int rows     = 0;
    do {
        ++rows;
        for (int i = rows; i <= count; ++i)
            for (int from = rows - 1; from < i; ++from) {
                if (widest[rows - 1][from] == INT_MAX)
                    continue;
                const int worst = std::max(widest[rows - 1][from], span(from, i));
                if (worst < widest[rows][i]) {
                    widest[rows][i] = worst;
                    cut[rows][i]    = from;
                }
            }
    } while (widest[rows][count] > room && rows < count);

    for (int row = rows - 1, end = count; row >= 0; --row) {
        const int from = cut[row + 1][end];
        const int left = std::max(0, room - span(from, end));
        const int tabs = end - from;
        int       x    = 0;
        for (int i = from; i < end; ++i) {
            const int width = widths[i] + left / tabs + (i - from < left % tabs ? 1 : 0);
            places[i]       = {row, x, width};
            x += width + gap;
        }
        end = from;
    }
    return places;
}

inline int row_count(const std::vector<Place>& places) { return places.empty() ? 0 : places.back().row + 1; }

// The tab an arrow key goes to from `item`; `item` itself where there is none that way. Left and right follow the
// tabs' order across the rows. Up and down (dy -1, 1) go to the nearest tab of the next row; with a single row they
// follow the order too.
inline int neighbour(const std::vector<Place>& places, int item, int dx, int dy)
{
    const int count = int(places.size());
    if (item < 0 || item >= count)
        return item;
    if (dy != 0 && row_count(places) == 1)
        dx = dy;
    if (dx != 0)
        return std::clamp(item + dx, 0, count - 1);
    const int middle = places[item].x * 2 + places[item].width;
    int       best = item, distance = INT_MAX;
    for (int i = 0; i < count; ++i)
        if (places[i].row == places[item].row + dy)
            if (const int d = std::abs(places[i].x * 2 + places[i].width - middle); d < distance) {
                best     = i;
                distance = d;
            }
    return best;
}

// How many settings of a page are changed: those of `keys` whose flags have none of the bits of `unchanged`. A key
// with an index ("nozzle_diameter#1") belongs to its setting, and a setting counts once. Keys without flags are not
// counted; with `own`, neither are settings that are not in it.
inline int count_changes(const std::vector<std::string>& keys, const std::map<std::string, int>& flags, int unchanged,
                         const std::vector<std::string>* own = nullptr)
{
    std::set<std::string> changed;
    for (const std::string& key : keys)
        if (const auto it = flags.find(key); it != flags.end() && (it->second & unchanged) == 0) {
            const std::string setting = key.substr(0, key.find('#'));
            if (own == nullptr || std::find(own->begin(), own->end(), setting) != own->end())
                changed.insert(setting);
        }
    return int(changed.size());
}

} // namespace TabWrapLayout

#endif // !slic3r_GUI_TabWrapLayout_hpp_
