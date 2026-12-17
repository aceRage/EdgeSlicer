#include <catch2/catch.hpp>

#include <cstddef>
#include <random>
#include <vector>

#include "libslic3r/KDTreeIndirect.hpp"
#include "libslic3r/Point.hpp"

using namespace Slic3r;

// OrcaSlicer #17335: the seam placer's visibility sums the nearby samples in the order visit_nearby_points() hands them
// over, in float. To keep the seams, that must be the very order find_nearby_points() lists them in.
TEST_CASE("visit_nearby_points visits the points find_nearby_points returns, in the same order", "[KDTreeIndirect]")
{
    std::mt19937                          rng(17335);
    std::uniform_real_distribution<float> coord(0.f, 10.f);
    std::vector<Vec3f>                    points(5000);
    for (Vec3f &p : points)
        p = Vec3f(coord(rng), coord(rng), coord(rng));
    auto coordinate_fn = [&points](size_t idx, size_t dimension) { return points[idx][dimension]; };
    const KDTreeIndirect<3, float, decltype(coordinate_fn)> tree(coordinate_fn, points.size());

    size_t nonempty = 0;
    for (int i = 0; i < 500; ++ i) {
        const Vec3f  center(coord(rng), coord(rng), coord(rng));
        const float  radius   = 0.2f + 0.002f * float(i);
        const std::vector<size_t> expected = find_nearby_points(tree, center, radius);
        std::vector<size_t>       visited;
        visit_nearby_points(tree, center, radius, [&visited](size_t idx) { visited.push_back(idx); });
        CHECK(visited == expected);
        nonempty += ! expected.empty();
    }
    CHECK(nonempty > 100);
}
