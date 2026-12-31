#include <catch2/catch.hpp>

// Preferences > General > Text size: the rules every font, em_unit and one-line box height goes through (Widgets/TextSize.hpp).

#include "slic3r/GUI/Widgets/TextSize.hpp"

#include <cmath>
#include <vector>

using namespace Slic3r::GUI;
using Catch::Matchers::WithinAbs;

namespace {
// Label::sysFont(): 4/5 of the nominal size in points, except on macOS.
double label_points(int nominal)
{
#ifdef __APPLE__
    return nominal;
#else
    return nominal * 4 / 5;
#endif
}
// The whole pixels Windows makes of a font size (wxNativeFontInfo::SetPixelSize at 96 DPI and up).
int pixels(double points, int dpi = 96) { return int(std::lround(points * dpi / 72.)); }

const std::vector<int> LABELS{8, 9, 10, 11, 12, 13, 14, 15, 16, 18, 20, 24, 28, 32, 36, 48};
} // namespace

TEST_CASE("Text size: the setting is read, damaged values mean 100 %", "[TextSize]")
{
    for (int percent : TextSize::PERCENTS) {
        CHECK(TextSize::parse(std::to_string(percent)) == percent);
        CHECK(TextSize::is_valid(percent));
    }
    for (const char *text : {"", "0", "-80", "85", "1000", "80%", " 80", "abc", "99999999999999999999"}) {
        INFO(text);
        CHECK(TextSize::parse(text) == 100);
    }
    CHECK(TextSize::is_valid(TextSize::DEFAULT_PERCENT));
}

TEST_CASE("Text size: 100 % changes nothing", "[TextSize]")
{
    for (int nominal : LABELS)
        CHECK_THAT(TextSize::font_points(label_points(nominal), 100), WithinAbs(label_points(nominal), 0.));
    for (int value : {-1, 0, 1, 10, 13, 24, 32, 420}) {
        CHECK(TextSize::em(value, 100) == value);
        CHECK(TextSize::box(value, 100) == value);
    }
    CHECK_THAT(TextSize::imgui_font(15.f, 100), WithinAbs(15., 0.));
    CHECK_THAT(TextSize::imgui_font(18.7f, 100), WithinAbs(double(18.7f), 0.)); // not rounded either
}

TEST_CASE("Text size: larger settings never make a font smaller", "[TextSize]")
{
    for (int nominal : LABELS) {
        double last = 0.;
        for (int percent : TextSize::PERCENTS) {
            const double points = TextSize::font_points(label_points(nominal), percent);
            INFO(nominal << " at " << percent << " %");
            CHECK(points >= last);
            last = points;
        }
    }
}

TEST_CASE("Text size: small texts stay readable", "[TextSize]")
{
    for (int nominal : LABELS) {
        const double base = label_points(nominal);
        for (int percent : TextSize::PERCENTS) {
            INFO(nominal << " at " << percent << " %");
            // At least the floor, or the size it has at 100 % where that is below the floor already.
            CHECK(TextSize::font_points(base, percent) >= std::min(base, TextSize::MIN_POINTS));
        }
        if (base <= TextSize::MIN_POINTS)
            CHECK_THAT(TextSize::font_points(base, 80), WithinAbs(base, 0.));
        CHECK_THAT(TextSize::font_points(base, 120), WithinAbs(base * 1.2, 1e-9));
    }
}

#ifndef __APPLE__
TEST_CASE("Text size: every step shows in the usual text at 100 % display scaling", "[TextSize]")
{
    // Body_14: the labels of the settings pages.
    std::vector<int> heights;
    for (int percent : TextSize::PERCENTS)
        heights.push_back(pixels(TextSize::font_points(label_points(14), percent)));
    CHECK(heights == std::vector<int>{12, 13, 14, 15, 16, 18});
    // Why 85 % is not offered: the same pixels as 80 %.
    CHECK(pixels(label_points(14) * 0.85) == heights.front());
}
#endif

TEST_CASE("Text size: em and box heights keep holding their text", "[TextSize]")
{
    for (int dpi : {96, 120, 144, 192, 288})
        for (int percent : TextSize::PERCENTS) {
            INFO(dpi << " dpi at " << percent << " %");
            const int display_em = 10 * dpi / 96;
            const int em         = TextSize::em(display_em, percent);
            // Never less than the exact share, never a whole pixel more.
            CHECK(em * 100 >= display_em * percent);
            CHECK(em * 100 < display_em * percent + 100);
            // The 24 pixel button of a dialog holds Body_12 with a pixel to spare above and below.
            const int button = TextSize::box(24 * dpi / 96, percent);
            const int text   = pixels(TextSize::font_points(label_points(12), percent), dpi) * 4 / 3; // height of a line
            CHECK(button >= text + 2);
        }
    CHECK(TextSize::em(10, 80) == 8);
    CHECK(TextSize::box(-1, 80) == -1); // wxDefaultCoord
    CHECK(TextSize::box(0, 120) == 0);
    CHECK(TextSize::box(1, 80) == 1);
}

TEST_CASE("Text size: the 3D view's font follows in half pixels", "[TextSize]")
{
    CHECK_THAT(TextSize::imgui_font(15.f, 80), WithinAbs(12., 1e-6));
    CHECK_THAT(TextSize::imgui_font(15.f, 90), WithinAbs(13.5, 1e-6));
    CHECK_THAT(TextSize::imgui_font(15.f, 95), WithinAbs(14.5, 1e-6));
    CHECK_THAT(TextSize::imgui_font(15.f, 120), WithinAbs(18., 1e-6));
}

TEST_CASE("Text size: an unknown value cannot be made current", "[TextSize]")
{
    const int before = TextSize::percent();
    TextSize::set_percent(90);
    CHECK(TextSize::percent() == 90);
    CHECK_THAT(TextSize::factor(), WithinAbs(0.9, 1e-6));
    TextSize::set_percent(85);
    CHECK(TextSize::percent() == 100);
    TextSize::set_percent(before);
}

TEST_CASE("Text size: boxes that hold an icon keep their size in a smaller text", "[TextSize]")
{
    CHECK(TextSize::room(96, 80) == 96);
    CHECK(TextSize::room(96, 100) == 96);
    CHECK(TextSize::room(96, 120) == 116);
    CHECK(TextSize::field_width_em(12, 100) == 12);
    CHECK(TextSize::field_width_em(12, 120) == 12);
    CHECK(TextSize::field_width_em(12, 80) == 13);
}

TEST_CASE("Text size: the saved sidebar width follows a larger text and comes back", "[TextSize]")
{
    // Unchanged setting: the user's own width stays, whatever the size.
    for (int percent : TextSize::PERCENTS)
        for (int width : {-1, 0, 300, 420, 777})
            CHECK(TextSize::layout_width(width, percent, percent) == width);
    // Smaller texts keep it too.
    CHECK(TextSize::layout_width(420, 100, 80) == 420);
    CHECK(TextSize::layout_width(420, 80, 95) == 420);
    CHECK(TextSize::layout_width(420, 100, 120) == 504);
    for (int width = 200; width < 900; ++width) {
        CHECK(TextSize::layout_width(TextSize::layout_width(width, 100, 120), 120, 80) == width);
        CHECK(TextSize::layout_width(TextSize::layout_width(width, 100, 110), 110, 100) == width);
    }
}
