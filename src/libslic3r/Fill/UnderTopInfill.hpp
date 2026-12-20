#pragma once

#include "../ClipperUtils.hpp"

#include <algorithm>
#include <utility>
#include <vector>

namespace Slic3r {

// Walk the object's fill surfaces once, from the top down. A column is either
// still in its top shell or in a sparse band with a known number of layers left.
// Intersect at every step: neither a void nor a later solid may restart a band.
class UnderTopInfill
{
public:
    UnderTopInfill(int depth, bool topmost_only) : m_depth(depth), m_topmost_only(topmost_only) {}

    bool active() const { return !m_shell.empty() || !m_bands.empty(); }

    ExPolygons step(ExPolygons tops, ExPolygons solid, const ExPolygons& sparse, const ExPolygons* upper_slices)
    {
        if (m_depth <= 0)
            return {};

        // Covered top fill (e.g. material interfaces or top expansion) can continue a
        // shell from above, but only the exposed part may start a new projection.
        if (!m_shell.empty())
            append(solid, tops);
        if (m_topmost_only && m_seen_top)
            tops.clear();
        else if (!tops.empty() && upper_slices)
            tops = diff_ex(tops, *upper_slices);
        m_seen_top |= !tops.empty();

        if (!m_shell.empty()) {
            // Count from the actual underside, including any layers added for minimum thickness.
            m_bands.push_back({m_depth, std::move(m_shell)});
            m_shell = intersection_ex(m_bands.back().area, solid);
        }
        append(m_shell, std::move(tops));

        ExPolygons mask;
        for (Band& band : m_bands) {
            band.area = intersection_ex(band.area, sparse);
            if (--band.remaining == 0)
                append(mask, std::move(band.area));
            else
                append(mask, band.area);
        }
        m_bands.erase(std::remove_if(m_bands.begin(), m_bands.end(), [](const Band& b) { return b.remaining == 0 || b.area.empty(); }),
                      m_bands.end());
        return mask;
    }

private:
    struct Band
    {
        int        remaining;
        ExPolygons area;
    };

    int               m_depth;
    bool              m_topmost_only;
    bool              m_seen_top{false};
    ExPolygons        m_shell;
    std::vector<Band> m_bands;
};

} // namespace Slic3r
