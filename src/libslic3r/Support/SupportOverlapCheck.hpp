#pragma once

// EdgeSlicer: a check after support generation that no support extrusion runs inside the object's own slices.
// Support generators keep their areas out of the part by an XY distance, so a support line inside the part is
// a generator bug (organic trees printed through a part on the owner's support_collision.3mf, PR #1431). The
// check only reports; it never changes the support.

#include <cstddef>
#include <string>

namespace Slic3r {

class PrintObject;

namespace support_overlap {

struct Report
{
    // Support layers that print inside the object's slices at their height.
    size_t layers  = 0;
    // print_z of the lowest such layer.
    double first_z = 0.;
    // The largest overlap on one layer: length of support centreline inside the slices x its line width, mm^2.
    double max_area_mm2 = 0.;

    bool empty() const { return layers == 0; }
};

// Overlaps smaller than this on a layer are ignored (rounding, lines grazing a wall).
constexpr double MIN_AREA_MM2 = 0.05;
// The slices are shrunk by this before testing, so a line along the outline itself does not count.
constexpr double INSET_MM = 0.005;

// Support layers whose print_z equals an object layer's print_z: the support extrusions (support_fills) whose
// centreline lies inside that layer's slices (lslices shrunk by INSET_MM), counted as length x width per layer.
// Layers between object layers (independent support layer heights, rafts) are not checked.
Report check(const PrintObject &object, double min_area_mm2 = MIN_AREA_MM2);

// The non-critical warning text for a report, empty when the report is empty.
std::string warning_text(const Report &report, const std::string &object_name);

} // namespace support_overlap
} // namespace Slic3r
