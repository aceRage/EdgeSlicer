#pragma once

#include "libslic3r/Geometry.hpp"
#include "libslic3r/Point.hpp"

namespace Slic3r {
namespace GUI {

// The offset delta, in the frame the instance's matrix maps from, that moves a part by `displacement` in world space.
// Selection::move_to_center() (Center, Drop to Bed, Center Plate) applies it to a part's volume offset.
//
// The instance matrix itself is inverted: rotation * scale * mirror, rebuilt from the decomposed pieces, does not
// rebuild a skewed instance (rotated, then scaled along a world axis), and the part then lands off the target.
// OrcaSlicer #17550.
inline Vec3d instance_local_displacement(const Geometry::Transformation& instance, const Vec3d& displacement)
{
    return instance.get_matrix_no_offset().inverse() * displacement;
}

} // namespace GUI
} // namespace Slic3r
