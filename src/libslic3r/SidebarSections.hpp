#ifndef slic3r_SidebarSections_hpp_
#define slic3r_SidebarSections_hpp_

// The sections of the Prepare sidebar that move as a whole (tests/design_separate_sidebar_sections.md).

#include <algorithm>
#include <array>
#include <cstddef>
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

} // namespace SidebarSections
} // namespace Slic3r

#endif // slic3r_SidebarSections_hpp_
