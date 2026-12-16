#include <catch2/catch.hpp>

#include "slic3r/GUI/WindowAspect.hpp"

#include <cstdlib>

using namespace Slic3r::GUI;

namespace {
// Windows insets of the custom frame: resize borders left/right/bottom, 1 px top.
const Insets k_insets_100 { 8, 1, 8, 8 };
const Insets k_insets_150 { 11, 1, 11, 11 };
const Insets k_zero {};

const SizeWH k_min_100 { 760, 490 };
const SizeWH k_min_150 { 1140, 735 };
const SizeWH k_min_200 { 1520, 980 };

const AspectRatio k_16_9 { 16, 9 };
const AspectRatio k_4_3 { 4, 3 };

// Capture-rect ratio error in pixels: |h - w * r.h / r.w| rounded.
int ratio_error(int w, int h, AspectRatio r) { return std::abs(height_for_width(w, r) - h); }
} // namespace

TEST_CASE("reduce_ratio and rounding helpers", "[WindowAspect]")
{
    CHECK(reduce_ratio(1920, 1080).w == 16);
    CHECK(reduce_ratio(1920, 1080).h == 9);
    CHECK(reduce_ratio(1024, 768).w == 4);
    CHECK(reduce_ratio(1024, 768).h == 3);
    CHECK(reduce_ratio(0, 5).w == 16); // degenerate input falls back to 16:9
    CHECK(height_for_width(1920, k_16_9) == 1080);
    CHECK(height_for_width(1000, k_16_9) == 563); // 562.5 rounds up
    CHECK(width_for_height(1080, k_4_3) == 1440);
}

TEST_CASE("largest_fit gives the exact ratio inside the work area", "[WindowAspect]")
{
    const SizeWH areas[] = { { 1920, 1032 }, { 2560, 1392 }, { 3840, 2112 }, { 1080, 1872 } };
    const Insets insets[] = { k_zero, k_insets_100, k_insets_150 };
    const AspectRatio ratios[] = { k_16_9, k_4_3 };
    for (const SizeWH &a : areas)
        for (const Insets &in : insets)
            for (const AspectRatio &r : ratios) {
                DYNAMIC_SECTION("area " << a.w << "x" << a.h << " inset " << in.left << " ratio " << r.w << ":" << r.h)
                {
                    const SizeWH s = largest_fit(r, a, in, k_min_100);
                    REQUIRE(s.w > 0);
                    REQUIRE(s.h > 0);
                    CHECK(s.w * r.h == s.h * r.w); // exact ratio
                    CHECK(s.w + in.horz() <= a.w);
                    CHECK(s.h + in.vert() <= a.h);
                    // Largest: one more step of the reduced ratio no longer fits.
                    CHECK((s.w + r.w + in.horz() > a.w || s.h + r.h + in.vert() > a.h));
                }
            }
}

TEST_CASE("largest_fit known values", "[WindowAspect]")
{
    // 1080p screen with a 48 px taskbar, 100 % insets: 1904 x 1023 available.
    const SizeWH s = largest_fit(k_16_9, { 1920, 1032 }, k_insets_100, k_min_100);
    CHECK(s.w == 1808);
    CHECK(s.h == 1017);
    const SizeWH t = largest_fit(k_4_3, { 1920, 1032 }, k_insets_100, k_min_100);
    CHECK(t.w == 1364);
    CHECK(t.h == 1023);
    // No insets on 2560x1440: 16:9 fills it.
    const SizeWH u = largest_fit(k_16_9, { 2560, 1440 }, k_zero, k_min_100);
    CHECK(u.w == 2560);
    CHECK(u.h == 1440);
}

TEST_CASE("largest_fit returns zero when the minimum does not fit", "[WindowAspect]")
{
    // 16:9 in a portrait 1080x1872 area at 200 %: width caps the window at 1056 wide < 1520 minimum.
    const SizeWH s = largest_fit(k_16_9, { 1080, 1872 }, k_insets_100, k_min_200);
    CHECK(s.w == 0);
    CHECK(s.h == 0);
    const SizeWH t = largest_fit(k_4_3, { 700, 600 }, k_insets_100, k_min_100);
    CHECK(t.w == 0);
    CHECK(t.h == 0);
    const SizeWH z = largest_fit(k_4_3, { 10, 10 }, k_insets_100, k_min_100);
    CHECK(z.w == 0);
}

TEST_CASE("preset_fits greys presets that do not fit or are under the minimum", "[WindowAspect]")
{
    CHECK_FALSE(preset_fits({ 1920, 1080 }, { 1920, 1032 }, k_insets_100, k_min_100));
    CHECK(preset_fits({ 1920, 1080 }, { 2560, 1392 }, k_insets_100, k_min_100));
    CHECK_FALSE(preset_fits({ 1024, 768 }, { 2560, 1392 }, k_insets_150, k_min_150));
    CHECK_FALSE(preset_fits({ 1280, 720 }, { 3840, 2112 }, k_insets_150, k_min_200));
    CHECK(preset_fits({ 1280, 720 }, { 1920, 1032 }, k_insets_100, k_min_100));
    CHECK(preset_fits({ 1440, 1080 }, { 2560, 1392 }, k_insets_150, k_min_150));
    // Exactly the work area is allowed.
    CHECK(preset_fits({ 1904, 1023 }, { 1920, 1032 }, k_insets_100, k_min_100));
    CHECK_FALSE(preset_fits({ 1905, 1023 }, { 1920, 1032 }, k_insets_100, k_min_100));
}

TEST_CASE("keep_in_work_area moves a window back on screen", "[WindowAspect]")
{
    SECTION("pushed off the right and bottom")
    {
        int x = 1500, y = 600;
        keep_in_work_area(x, y, { 1000, 600 }, 0, 0, { 1920, 1032 });
        CHECK(x == 920);
        CHECK(y == 432);
    }
    SECTION("already inside stays")
    {
        int x = 100, y = 50;
        keep_in_work_area(x, y, { 1000, 600 }, 0, 0, { 1920, 1032 });
        CHECK(x == 100);
        CHECK(y == 50);
    }
    SECTION("negative-origin monitor")
    {
        int x = -3000, y = -200;
        keep_in_work_area(x, y, { 1296, 737 }, -2560, 0, { 2560, 1392 });
        CHECK(x == -2560);
        CHECK(y == 0);
        int x2 = -100, y2 = 1000;
        keep_in_work_area(x2, y2, { 1296, 737 }, -2560, 0, { 2560, 1392 });
        CHECK(x2 == -1296);
        CHECK(y2 == 655);
    }
    SECTION("larger than the work area keeps the top-left on it")
    {
        int x = 50, y = 50;
        keep_in_work_area(x, y, { 3000, 2000 }, 0, 0, { 1920, 1032 });
        CHECK(x == 0);
        CHECK(y == 0);
    }
}

TEST_CASE("lock_ratio prefers the exact preset ratio", "[WindowAspect]")
{
    const AspectRatio preset = k_16_9;
    const AspectRatio a = lock_ratio({ 1808, 1017 }, &preset);
    CHECK(a.w == 16);
    CHECK(a.h == 9);
    // 1 px off from a drag: still the preset ratio.
    const AspectRatio b = lock_ratio({ 1000, 562 }, &preset);
    CHECK(b.w == 16);
    CHECK(b.h == 9);
    // Resized freely since: the current size.
    const AspectRatio c = lock_ratio({ 1700, 900 }, &preset);
    CHECK(c.w == 17);
    CHECK(c.h == 9);
    const AspectRatio d = lock_ratio({ 1024, 768 }, nullptr);
    CHECK(d.w == 4);
    CHECK(d.h == 3);
}

TEST_CASE("constrain_sizing_rect keeps the ratio and the opposite side", "[WindowAspect]")
{
    const Insets in = k_insets_100;
    const SizeWH min_o = k_min_100;
    const SizeWH max_o { 3000, 2000 };
    // Start from a locked 1280x720 capture rect at (100, 100).
    const int L = 100, T = 100, R = L + 1280 + in.horz(), B = T + 720 + in.vert();

    for (int e = 1; e <= 8; ++e) {
        const SizingEdge edge = SizingEdge(e);
        DYNAMIC_SECTION("edge " << e)
        {
            int l = L, t = T, r = R, b = B;
            // Drag 100 px outward on the moved sides.
            const bool ml = edge == SizingEdge::Left || edge == SizingEdge::TopLeft || edge == SizingEdge::BottomLeft;
            const bool mr = edge == SizingEdge::Right || edge == SizingEdge::TopRight || edge == SizingEdge::BottomRight;
            const bool mt = edge == SizingEdge::Top || edge == SizingEdge::TopLeft || edge == SizingEdge::TopRight;
            const bool mb = edge == SizingEdge::Bottom || edge == SizingEdge::BottomLeft || edge == SizingEdge::BottomRight;
            if (ml) l -= 100;
            if (mr) r += 100;
            if (mt) t -= 100;
            if (mb) b += 100;
            constrain_sizing_rect(edge, l, t, r, b, k_16_9, in, min_o, max_o);
            const int cw = r - l - in.horz();
            const int ch = b - t - in.vert();
            CHECK(ratio_error(cw, ch, k_16_9) <= 1);
            CHECK(cw > 1280);
            // Opposite edges stay where they were.
            if (ml) CHECK(r == R); else CHECK(l == L);
            if (mt) CHECK(b == B); else CHECK(t == T);
        }
    }
}

TEST_CASE("constrain_sizing_rect side and top edges drive the right dimension", "[WindowAspect]")
{
    const Insets in = k_insets_100;
    SECTION("right edge: width drives, height grows down")
    {
        int l = 0, t = 0, r = 1600 + in.horz(), b = 720 + in.vert();
        constrain_sizing_rect(SizingEdge::Right, l, t, r, b, k_16_9, in, k_min_100, { 0, 0 });
        CHECK(r - l - in.horz() == 1600);
        CHECK(b - t - in.vert() == 900);
        CHECK(t == 0);
    }
    SECTION("bottom edge: height drives, width grows right")
    {
        int l = 0, t = 0, r = 1280 + in.horz(), b = 900 + in.vert();
        constrain_sizing_rect(SizingEdge::Bottom, l, t, r, b, k_16_9, in, k_min_100, { 0, 0 });
        CHECK(r - l - in.horz() == 1600);
        CHECK(b - t - in.vert() == 900);
        CHECK(l == 0);
    }
    SECTION("ratio holds for the capture rect, not the outer rect")
    {
        int l = 0, t = 0, r = 1920 + in.horz(), b = 100;
        constrain_sizing_rect(SizingEdge::Right, l, t, r, b, k_16_9, in, k_min_100, { 0, 0 });
        CHECK(b - t == 1080 + in.vert());
        CHECK(r - l == 1920 + in.horz());
    }
}

TEST_CASE("constrain_sizing_rect clamps both dimensions together", "[WindowAspect]")
{
    const Insets in = k_insets_100;
    SECTION("at the minimum")
    {
        // Drag far too small: min outer 760x490 -> capture min 744x481; 16:9 needs width >= ceil(481*16/9) = 856.
        int l = 0, t = 0, r = 300, b = 200;
        constrain_sizing_rect(SizingEdge::BottomRight, l, t, r, b, k_16_9, in, k_min_100, { 0, 0 });
        const int cw = r - l - in.horz();
        const int ch = b - t - in.vert();
        CHECK(cw == 856);
        CHECK(ch == 482); // 856 * 9 / 16 = 481.5 rounds to 482
        CHECK(r - l >= k_min_100.w);
        CHECK(b - t >= k_min_100.h);
        int l2 = 0, t2 = 0, r2 = 300, b2 = 200;
        constrain_sizing_rect(SizingEdge::Top, l2, t2, r2, b2, k_4_3, in, k_min_100, { 0, 0 });
        CHECK(b2 - t2 >= k_min_100.h);
        CHECK(r2 - l2 >= k_min_100.w);
        CHECK(ratio_error(r2 - l2 - in.horz(), b2 - t2 - in.vert(), k_4_3) <= 1);
        CHECK(b2 == 200); // top edge moved, bottom fixed
    }
    SECTION("at the maximum")
    {
        const SizeWH max_o { 2576, 1209 }; // capture max 2560x1200 -> 16:9 width capped at 2133
        int l = 0, t = 0, r = 5000, b = 100;
        constrain_sizing_rect(SizingEdge::Right, l, t, r, b, k_16_9, in, k_min_100, max_o);
        const int cw = r - l - in.horz();
        const int ch = b - t - in.vert();
        CHECK(cw == 2133);
        CHECK(ch <= 1200);
        CHECK(ratio_error(cw, ch, k_16_9) <= 1);
        CHECK(r - l <= max_o.w);
        CHECK(b - t <= max_o.h);
    }
}
