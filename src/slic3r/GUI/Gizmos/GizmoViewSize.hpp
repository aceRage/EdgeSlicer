#pragma once

// Edge: the Rotate ring and the Move arrows take their size from the selection's bounding box, so a big
// part (or a small part on a big model) seen up close got a ring or arrows far larger than the 3D view.
// These helpers turn a size in pixels into mm at the gizmo's centre and clamp the gizmo's size to a
// range on screen. Pure maths, so the unit tests can check it without a camera or OpenGL.
//
// The idea of tying a gizmo's size to the viewport is BambuStudio's (ee2d6bc9d5, "gizmo_keep_screen_size":
// radius = 0.2 * smaller viewport side * inv zoom, a fixed size on screen). Edge keeps the bounding box size
// and only caps it, so normal use is unchanged.

#include <algorithm>

namespace Slic3r { namespace GUI {

// The Rotate ring's radius is at most this fraction of the smaller viewport side (so its diameter is at most
// 70 % of it; the grabber sits 15 % further out, at about 40 % of the side from the centre).
constexpr double GizmoRotateMaxRadiusFraction = 0.35;
// ... and at least this many pixels, so it stays usable on a part that is tiny on screen.
constexpr double GizmoRotateMinRadiusPx = 48.0;
// A Move arrow (centre to grabber) is at most this fraction of the smaller viewport side.
constexpr double GizmoMoveMaxLengthFraction = 0.35;

// Length in mm of one screen pixel at a point `depth` mm in front of the camera (along its view direction).
// Ortho: the camera's inverse zoom everywhere. Perspective: the inverse zoom holds on the plane through the
// camera target (`target_distance` mm away, see Camera::apply_projection()) and scales with depth.
// 0 when it cannot be told (no zoom, the point at or behind the camera).
// `min_depth` (the camera's near plane, 0 = none): a point closer than it, or behind the camera, is measured
// on that plane instead, so a centre the camera has passed gets the smallest sensible size, not "unknown".
inline double gizmo_mm_per_pixel(bool perspective, double inv_zoom, double target_distance, double depth, double min_depth = 0.0)
{
    if (!(inv_zoom > 0.0))
        return 0.0;
    if (!perspective)
        return inv_zoom;
    if (min_depth > 0.0 && !(depth >= min_depth))
        depth = min_depth;
    if (!(target_distance > 0.0) || !(depth > 0.0))
        return 0.0;
    return inv_zoom * depth / target_distance;
}

// `natural` (mm) clamped so that it covers between `min_px` pixels and `max_fraction` of the smaller viewport
// side. The maximum wins when the two cross (a tiny viewport). `natural` unchanged when the scale is unknown.
inline double gizmo_clamp_to_view(double natural, double mm_per_pixel, double viewport_width, double viewport_height,
                                  double max_fraction, double min_px = 0.0)
{
    if (!(mm_per_pixel > 0.0) || !(viewport_width > 0.0) || !(viewport_height > 0.0) || !(max_fraction > 0.0))
        return natural;
    const double max_len = max_fraction * std::min(viewport_width, viewport_height) * mm_per_pixel;
    const double min_len = std::min(std::max(min_px, 0.0) * mm_per_pixel, max_len);
    return std::clamp(natural, min_len, max_len);
}

// ---- Move arrows that follow the view (Edge, 2026-12-17) ----------------------------------------------------
// A big part seen up close (a metre-long model, zoomed in on one end) has its bounding box centre near or past the
// edge of the 3D view, and the Move arrows drawn from there run off screen or vanish. The arrows then start from a
// "display anchor" instead: a point of the part's bounding box that shows on screen just far enough from the
// centre's screen position that the anchor and all arrow tips are on screen. Moving is a pure translation along the arrow, so where the arrows start does not change the result.
// All screen positions here are in pixels from the centre of the view, x to the right, y up.

// Where along one screen axis the anchor goes: `c` (the true centre) clamped so that the anchor and every arrow tip
// (offsets `off_min` <= 0 <= `off_max` from the anchor) stay `margin` pixels inside a view `half` pixels to each
// side. A view too small for the arrows centres them.
inline double gizmo_fit_anchor_axis(double c, double half, double off_min, double off_max, double margin)
{
    const double lo = -half + margin - std::min(0.0, off_min);
    const double hi = half - margin - std::max(0.0, off_max);
    if (lo > hi)
        return 0.5 * (lo + hi);
    return std::clamp(c, lo, hi);
}

// How strongly the anchor follows the view, 0 to 1, from how much the natural arrow (`natural`, mm: half the box
// plus the usual gap) exceeds the arrow cap (`cap`, mm). 0 while the arrows are not capped, so a part that fits the
// view keeps its arrows on its centre exactly as before; 1 from 1.5 x the cap. The ramp avoids a jump.
inline double gizmo_follow_weight(double natural, double cap)
{
    if (!(cap > 0.0) || !(natural > cap))
        return 0.0;
    return std::clamp((natural / cap - 1.0) / 0.5, 0.0, 1.0);
}

// The part of the ray origin + t * dir (t >= t_min) inside the box [box_min, box_max] (3 coordinates each, same
// frame): true and [t0, t1] when the ray meets the box. Used to put the display anchor inside the part's box, on
// the ray through the screen point it should show at.
inline bool gizmo_ray_in_box(const double origin[3], const double dir[3], const double box_min[3], const double box_max[3],
                             double t_min, double& t0, double& t1)
{
    t0 = t_min;
    t1 = 1e300;
    for (int i = 0; i < 3; ++i) {
        if (dir[i] == 0.0) {
            if (origin[i] < box_min[i] || origin[i] > box_max[i])
                return false;
            continue;
        }
        double a = (box_min[i] - origin[i]) / dir[i];
        double b = (box_max[i] - origin[i]) / dir[i];
        if (a > b)
            std::swap(a, b);
        t0 = std::max(t0, a);
        t1 = std::min(t1, b);
        if (t0 > t1)
            return false;
    }
    return true;
}

}} // namespace Slic3r::GUI
