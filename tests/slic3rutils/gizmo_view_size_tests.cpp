#include <catch2/catch.hpp>

#include "slic3r/GUI/Gizmos/GizmoViewSize.hpp"

using namespace Slic3r::GUI;

TEST_CASE("Gizmo mm per pixel: ortho is the inverse zoom everywhere", "[GizmoViewSize]")
{
    CHECK(gizmo_mm_per_pixel(false, 0.5, 1000.0, 10.0) == Approx(0.5));
    CHECK(gizmo_mm_per_pixel(false, 0.5, 1000.0, -10.0) == Approx(0.5));
    CHECK(gizmo_mm_per_pixel(false, 0.0, 1000.0, 10.0) == 0.0);
}

TEST_CASE("Gizmo mm per pixel: perspective scales with the depth", "[GizmoViewSize]")
{
    // The inverse zoom holds on the target plane...
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 800.0) == Approx(0.25));
    // ...a point twice as far is half as big on screen, half as far twice as big.
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 1600.0) == Approx(0.5));
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 400.0) == Approx(0.125));
    // At or behind the camera, or without a distance: unknown.
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 0.0) == 0.0);
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, -5.0) == 0.0);
    CHECK(gizmo_mm_per_pixel(true, 0.25, 0.0, 100.0) == 0.0);
}

TEST_CASE("Gizmo size clamp: unchanged inside the range", "[GizmoViewSize]")
{
    // 1000 x 600 view, 0.1 mm per pixel: at most 0.35 * 600 px = 210 px = 21 mm, at least 48 px = 4.8 mm.
    CHECK(gizmo_clamp_to_view(15.0, 0.1, 1000.0, 600.0, 0.35, 48.0) == Approx(15.0));
}

TEST_CASE("Gizmo size clamp: a big part up close is capped to the smaller view side", "[GizmoViewSize]")
{
    CHECK(gizmo_clamp_to_view(150.0, 0.1, 1000.0, 600.0, 0.35, 48.0) == Approx(21.0));
    // Portrait view: the width is the smaller side.
    CHECK(gizmo_clamp_to_view(150.0, 0.1, 400.0, 900.0, 0.35, 48.0) == Approx(14.0));
    // Zooming in (fewer mm per pixel) shrinks the cap in mm, so the ring keeps its size on screen.
    CHECK(gizmo_clamp_to_view(150.0, 0.05, 1000.0, 600.0, 0.35, 48.0) == Approx(10.5));
}

TEST_CASE("Gizmo size clamp: a tiny part far away gets the minimum on screen", "[GizmoViewSize]")
{
    // 2 mm part at 1 mm per pixel would be 2 px: raised to 48 px = 48 mm.
    CHECK(gizmo_clamp_to_view(2.0, 1.0, 1000.0, 600.0, 0.35, 48.0) == Approx(48.0));
    // No minimum asked for: unchanged.
    CHECK(gizmo_clamp_to_view(2.0, 1.0, 1000.0, 600.0, 0.35) == Approx(2.0));
}

TEST_CASE("Gizmo size clamp: the maximum wins when the range crosses", "[GizmoViewSize]")
{
    // 100 px view: max 35 px, min 48 px -> 35 px.
    CHECK(gizmo_clamp_to_view(1.0, 1.0, 100.0, 100.0, 0.35, 48.0) == Approx(35.0));
    CHECK(gizmo_clamp_to_view(500.0, 1.0, 100.0, 100.0, 0.35, 48.0) == Approx(35.0));
}

TEST_CASE("Gizmo size clamp: unknown scale or empty view leaves the size alone", "[GizmoViewSize]")
{
    CHECK(gizmo_clamp_to_view(150.0, 0.0, 1000.0, 600.0, 0.35, 48.0) == Approx(150.0));
    CHECK(gizmo_clamp_to_view(150.0, 0.1, 0.0, 600.0, 0.35, 48.0) == Approx(150.0));
    CHECK(gizmo_clamp_to_view(150.0, 0.1, 1000.0, 0.0, 0.35, 48.0) == Approx(150.0));
}

TEST_CASE("Gizmo size clamp: perspective end to end", "[GizmoViewSize]")
{
    // Camera 500 mm from its target, zoom 4 px/mm; the gizmo centre 250 mm in front: 0.125 mm per pixel.
    const double mm_px = gizmo_mm_per_pixel(true, 0.25, 500.0, 250.0);
    // 1700 x 900 view: cap 0.35 * 900 px * 0.125 = 39.375 mm on a 105 mm ring radius.
    CHECK(gizmo_clamp_to_view(105.0, mm_px, 1700.0, 900.0, 0.35, 48.0) == Approx(39.375));
}

// ---- 2026-12-17: big parts seen up close (centre near or off the view, near plane, huge parts) ----

TEST_CASE("Gizmo mm per pixel: a centre nearer than the near plane or behind the camera is measured on the near plane", "[GizmoViewSize]")
{
    // Near plane 10 mm, target 800 mm away, inverse zoom 0.25.
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 5.0, 10.0) == Approx(0.25 * 10.0 / 800.0));
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 0.0, 10.0) == Approx(0.25 * 10.0 / 800.0));
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, -300.0, 10.0) == Approx(0.25 * 10.0 / 800.0));
    // Beyond the near plane: unchanged.
    CHECK(gizmo_mm_per_pixel(true, 0.25, 800.0, 400.0, 10.0) == Approx(0.125));
    // So a huge ring behind the camera is capped small instead of left at its natural size.
    const double mm_px = gizmo_mm_per_pixel(true, 0.25, 800.0, -300.0, 10.0);
    CHECK(gizmo_clamp_to_view(5000.0, mm_px, 1000.0, 600.0, 0.35, 48.0) == Approx(0.35 * 600.0 * mm_px));
    // Ortho ignores depth and the near plane.
    CHECK(gizmo_mm_per_pixel(false, 0.25, 800.0, -300.0, 10.0) == Approx(0.25));
}

TEST_CASE("Gizmo anchor: a centre on screen with room for the arrows stays put", "[GizmoViewSize]")
{
    // 1000 px wide view (half 500), arrows reaching 200 px to the right and 50 px to the left, 24 px margin.
    CHECK(gizmo_fit_anchor_axis(0.0, 500.0, -50.0, 200.0, 24.0) == Approx(0.0));
    CHECK(gizmo_fit_anchor_axis(-300.0, 500.0, -50.0, 200.0, 24.0) == Approx(-300.0));
}

TEST_CASE("Gizmo anchor: a centre off screen comes back just far enough for the arrows", "[GizmoViewSize]")
{
    // Centre 3000 px left of the middle: the anchor goes to the left edge plus the margin and the left arrow tips.
    CHECK(gizmo_fit_anchor_axis(-3000.0, 500.0, -50.0, 200.0, 24.0) == Approx(-500.0 + 24.0 + 50.0));
    // Centre far right: the right edge minus the margin and the 200 px arrow, so the tip stays on screen.
    CHECK(gizmo_fit_anchor_axis(3000.0, 500.0, -50.0, 200.0, 24.0) == Approx(500.0 - 24.0 - 200.0));
    // Near the edge but on screen, the arrow pointing out would leave the view: pulled in.
    CHECK(gizmo_fit_anchor_axis(450.0, 500.0, 0.0, 200.0, 24.0) == Approx(276.0));
}

TEST_CASE("Gizmo anchor: a view too small for the arrows centres them", "[GizmoViewSize]")
{
    // 200 px view, arrows 300 px to the right: lo = -76, hi = -224 -> middle -150.
    CHECK(gizmo_fit_anchor_axis(1000.0, 100.0, 0.0, 300.0, 24.0) == Approx(-150.0));
}

TEST_CASE("Gizmo anchor: only a part bigger than the view follows, ramped in", "[GizmoViewSize]")
{
    CHECK(gizmo_follow_weight(10.0, 21.0) == 0.0);   // arrows not capped: exactly as before
    CHECK(gizmo_follow_weight(21.0, 21.0) == 0.0);
    CHECK(gizmo_follow_weight(26.25, 21.0) == Approx(0.5));
    CHECK(gizmo_follow_weight(31.5, 21.0) == Approx(1.0));
    CHECK(gizmo_follow_weight(5000.0, 21.0) == Approx(1.0)); // a metre-long part up close
    CHECK(gizmo_follow_weight(5000.0, 0.0) == 0.0);           // unknown scale
}

TEST_CASE("Gizmo anchor: the ray through the anchor's screen point meets the part's box", "[GizmoViewSize]")
{
    // A 2000 x 40 x 40 mm part (centred box).
    const double bmin[3] = {-1000.0, -20.0, -20.0};
    const double bmax[3] = {1000.0, 20.0, 20.0};
    double t0 = 0.0, t1 = 0.0;
    // Straight down onto the part 800 mm along X: in the box from z 20 to z -20.
    const double o1[3] = {800.0, 0.0, 500.0}, d1[3] = {0.0, 0.0, -1.0};
    REQUIRE(gizmo_ray_in_box(o1, d1, bmin, bmax, 0.0, t0, t1));
    CHECK(t0 == Approx(480.0));
    CHECK(t1 == Approx(520.0));
    // Past the end of the part: misses.
    const double o2[3] = {1200.0, 0.0, 500.0};
    CHECK_FALSE(gizmo_ray_in_box(o2, d1, bmin, bmax, 0.0, t0, t1));
    // A slanted ray from a perspective eye, through the far end of a long flat part.
    const double o3[3] = {0.0, -1000.0, 1000.0}, d3[3] = {900.0, 1000.0, -1000.0};
    REQUIRE(gizmo_ray_in_box(o3, d3, bmin, bmax, 0.0, t0, t1));
    CHECK(t0 == Approx(0.98));
    CHECK(t1 == Approx(1.02));
    // The box behind the eye: no hit with t >= 0 (perspective), a hit with any t (ortho).
    const double d4[3] = {0.0, 0.0, 1.0};
    CHECK_FALSE(gizmo_ray_in_box(o1, d4, bmin, bmax, 0.0, t0, t1));
    CHECK(gizmo_ray_in_box(o1, d4, bmin, bmax, -1e300, t0, t1));
    // Parallel to a face, outside it: misses; inside it: hits.
    const double o5[3] = {0.0, 50.0, 500.0};
    CHECK_FALSE(gizmo_ray_in_box(o5, d1, bmin, bmax, 0.0, t0, t1));
    const double o6[3] = {-2000.0, 0.0, 0.0}, d6[3] = {1.0, 0.0, 0.0};
    REQUIRE(gizmo_ray_in_box(o6, d6, bmin, bmax, 0.0, t0, t1));
    CHECK(t0 == Approx(1000.0));
    CHECK(t1 == Approx(3000.0));
}
