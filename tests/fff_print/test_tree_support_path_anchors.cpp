// Tree support seam anchors skip loops too small to shrink by two line widths.
//
// BambuStudio #13635 (4979c7b). 787ecce35 (STUDIO-12170) meant to stop cutting anchors from those
// loops. Edge never got the check. shrink_ex already negates its delta, so the Bambu call passed a
// negative argument and grew the polygon instead; this port adds the check with a positive delta.

#include <catch2/catch.hpp>

#include <memory>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/ExtrusionEntityCollection.hpp"
#include "libslic3r/Flow.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/Polyline.hpp"
#include "libslic3r/Print.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/Support/SupportCommon.hpp"
#include "libslic3r/Support/SupportParameters.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

Polygon square_mm(double side)
{
    return Polygon{
        Point::new_scale(0., 0.),
        Point::new_scale(side, 0.),
        Point::new_scale(side, side),
        Point::new_scale(0., side)
    };
}

double paths_length_mm(const ExtrusionEntitiesPtr &ents)
{
    Polylines pls;
    for (const ExtrusionEntity *e : ents)
        e->collect_polylines(pls);
    double l = 0.;
    for (const Polyline &pl : pls)
        l += pl.length();
    return unscale<double>(l);
}

struct PathAnchorFixture
{
    Print              print;
    Model              model;
    Flow               flow{ 0.4f, 0.2f, 0.4f };
    SupportParameters *params{ nullptr };

    PathAnchorFixture()
    {
        init_print({ make_cube(20, 20, 20) }, print, model, DynamicPrintConfig::full_print_config());
        m_params = std::make_unique<SupportParameters>(*print.objects().front());
        // Single-wall branches only: the small-loop check is on the sheath, not the inner wall.
        m_params->tree_branch_diameter_double_wall_area_scaled = 0;
        params = m_params.get();
    }

    ExPolygons closed_square(double side) const
    {
        return closing_ex(Polygons{ square_mm(side) }, float(SCALED_EPSILON),
                          float(SCALED_EPSILON + 0.5 * flow.scaled_width()));
    }

    double extra_length_mm(double side) const
    {
        const ExPolygons closed = closed_square(side);
        REQUIRE_FALSE(closed.empty());
        ExtrusionEntityCollection coll;
        tree_supports_generate_paths(coll.entities, { square_mm(side) }, flow, *params);
        REQUIRE_FALSE(coll.empty());
        return paths_length_mm(coll.entities) - unscale<double>(closed.front().contour.length());
    }

private:
    std::unique_ptr<SupportParameters> m_params;
};

} // namespace

// shrink_ex already negates delta (assert(delta > 0); offset_ex(..., -delta)). Passing a negative
// value grows the polygon, so the result is never empty and the small-loop check never fires.
TEST_CASE("shrink_ex of a small square is empty at two line widths", "[TreeSupport][TreeSupportPaths]")
{
    const Flow     flow{ 0.4f, 0.2f, 0.4f };
    const ExPolygon square{ square_mm(1.2) };
    CHECK(shrink_ex(ExPolygons{ square }, 2.f * flow.scaled_width()).empty());
    CHECK_FALSE(offset_ex(ExPolygons{ square }, 2.f * flow.scaled_width()).empty());
}

TEST_CASE("Tree support path anchors skip loops too small to shrink by two line widths", "[TreeSupport][TreeSupportPaths]")
{
    PathAnchorFixture fx;

    double small_side = 0.;
    double large_side = 0.;
    for (double side = 1.2; side <= 8.0; side += 0.2) {
        const ExPolygons closed = fx.closed_square(side);
        if (closed.empty())
            continue;
        const bool survives_two = !shrink_ex(ExPolygons{ closed.front() }, 2.f * fx.flow.scaled_width()).empty();
        if (!survives_two && small_side == 0.)
            small_side = side;
        if (survives_two) {
            large_side = side;
            break;
        }
    }
    REQUIRE(small_side > 0.);
    REQUIRE(large_side > small_side);

    // Clip of the sheath is 0.15 * spacing (~0.05 mm). An anchor is ~6 * spacing (~2 mm).
    const double extra_small = fx.extra_length_mm(small_side);
    const double extra_large = fx.extra_length_mm(large_side);
    CAPTURE(small_side, large_side, extra_small, extra_large, fx.flow.spacing());
    CHECK(extra_small < 0.3);
    CHECK(extra_large > 1.0);
}
