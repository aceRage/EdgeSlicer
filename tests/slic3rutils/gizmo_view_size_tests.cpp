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
