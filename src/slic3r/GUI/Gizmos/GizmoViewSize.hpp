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
inline double gizmo_mm_per_pixel(bool perspective, double inv_zoom, double target_distance, double depth)
{
    if (!(inv_zoom > 0.0))
        return 0.0;
    if (!perspective)
        return inv_zoom;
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

}} // namespace Slic3r::GUI
