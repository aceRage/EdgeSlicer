#ifndef slic3r_GUI_TextSize_hpp_
#define slic3r_GUI_TextSize_hpp_

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

// Preferences > General > Text size (AppConfig["text_size"], in percent), and what follows from it. Plain numbers, no wxWidgets,
// so it can be tested. Read once at start, before the first font is made: every window keeps copies of the shared fonts.
//
// Three things follow the text size:
//  - the shared fonts (Label::sysFont) and the system font of the windows (get_default_font_for_dpi): font_points()
//  - em_unit(), the unit of the settings pages, the columns of tables and most dialogs: em()
//  - the heights of rows and buttons that hold one line of text (Label::TextDIP): box()
// Icons, margins and everything else measured with FromDIP() keep their size.
// At 100 % each function returns its input, so nothing moves.
namespace Slic3r { namespace GUI { namespace TextSize {

// 85 % is left out: on a screen at 100 % it gives the same whole pixel heights as 80 % for the three most used fonts.
constexpr std::array<int, 6> PERCENTS{80, 90, 95, 100, 110, 120};
constexpr int                DEFAULT_PERCENT = 100;
constexpr const char        *CONFIG_KEY      = "text_size"; // AppConfig

// The smallest font a reduced text size makes: 7 pt at 96 DPI (9 px), and the same height on macOS, where a point is a pixel.
#ifdef __APPLE__
constexpr double MIN_POINTS = 9.;
#else
constexpr double MIN_POINTS = 7.;
#endif

inline bool is_valid(int percent) { return std::find(PERCENTS.begin(), PERCENTS.end(), percent) != PERCENTS.end(); }

// The stored setting. Empty, damaged and unknown values mean 100 %.
inline int parse(const std::string &stored)
{
    for (int percent : PERCENTS)
        if (stored == std::to_string(percent))
            return percent;
    return DEFAULT_PERCENT;
}

namespace detail { inline int current = DEFAULT_PERCENT; }
// The text size this process runs with.
inline int  percent() { return detail::current; }
inline bool is_default() { return detail::current == DEFAULT_PERCENT; }
inline void set_percent(int value) { detail::current = is_valid(value) ? value : DEFAULT_PERCENT; }

// `points` is the size at 100 %. A reduced text never goes below MIN_POINTS, unless it is smaller than that at 100 % already.
inline double font_points(double points, int percent)
{
    if (percent == DEFAULT_PERCENT)
        return points;
    return std::max(points * percent / 100., std::min(points, MIN_POINTS));
}

// Whole units, rounded up so that text which fits at 100 % keeps fitting. Zero and negative values (wxDefaultCoord) pass through.
inline int scale_up(int value, int percent)
{
    return value <= 0 || percent == DEFAULT_PERCENT ? value : (value * percent + 99) / 100;
}
inline int em(int display_em, int percent) { return scale_up(display_em, percent); }
inline int box(int pixels, int percent) { return scale_up(pixels, percent); }
// For a box that also holds an icon or an arrow, and has to stay as wide or high as at 100 %: grows, never shrinks.
inline int room(int pixels, int percent) { return scale_up(pixels, std::max(percent, DEFAULT_PERCENT)); }

// The width a sidebar saved at text size `saved` gets at text size `percent`: its rows need more room in a larger text,
// and it goes back when the text does. A reduced text keeps the width, which then shows more of each row.
constexpr const char *LAYOUT_KEY = "window_layout_text_size"; // AppConfig: the text size "window_layout" was saved at
inline int layout_width(int pixels, int saved, int percent)
{
    const int from = std::max(saved, DEFAULT_PERCENT), to = std::max(percent, DEFAULT_PERCENT);
    return pixels <= 0 || from == to ? pixels : (pixels * to + from / 2) / from;
}

// The width of a settings field in em. The arrow and the paddings in it keep their size, so a reduced text gets one em more.
inline int field_width_em(int width_em, int percent) { return percent < DEFAULT_PERCENT ? width_em + 1 : width_em; }

// The 3D view's ImGui font in pixels, in half pixel steps.
inline float imgui_font(float pixels, int percent)
{
    return percent == DEFAULT_PERCENT ? pixels : std::round(pixels * float(percent) / 50.f) / 2.f;
}

inline float factor() { return 0.01f * float(percent()); }

}}} // namespace Slic3r::GUI::TextSize

#endif // slic3r_GUI_TextSize_hpp_
