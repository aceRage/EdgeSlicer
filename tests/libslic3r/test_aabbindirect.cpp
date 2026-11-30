#include <catch2/catch.hpp>
#include <test_utils.hpp>

#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/AABBTreeIndirect.hpp>

using namespace Slic3r;

TEST_CASE("Building a tree over a box, ray caster and closest query", "[AABBIndirect]")
{
    TriangleMesh tmesh = make_cube(1., 1., 1.);

    auto tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(tmesh.its.vertices, tmesh.its.indices);
    REQUIRE(! tree.empty());

    igl::Hit hit;
	bool intersected = AABBTreeIndirect::intersect_ray_first_hit(
		tmesh.its.vertices, tmesh.its.indices,
		tree,
		Vec3d(0.5, 0.5, -5.),
		Vec3d(0., 0., 1.),
		hit);

    REQUIRE(intersected);
    REQUIRE(hit.t == Approx(5.));

    std::vector<igl::Hit> hits;
	bool intersected2 = AABBTreeIndirect::intersect_ray_all_hits(
		tmesh.its.vertices, tmesh.its.indices,
		tree,
        Vec3d(0.3, 0.5, -5.),
		Vec3d(0., 0., 1.),
		hits);
    REQUIRE(intersected2);
    REQUIRE(hits.size() == 2);
    REQUIRE(hits.front().t == Approx(5.));
    REQUIRE(hits.back().t == Approx(6.));

    size_t hit_idx;
    Vec3d  closest_point;
    double squared_distance = AABBTreeIndirect::squared_distance_to_indexed_triangle_set(
		tmesh.its.vertices, tmesh.its.indices,
		tree,
        Vec3d(0.3, 0.5, -5.),
		hit_idx, closest_point);
    REQUIRE(squared_distance == Approx(5. * 5.));
    REQUIRE(closest_point.x() == Approx(0.3));
    REQUIRE(closest_point.y() == Approx(0.5));
    REQUIRE(closest_point.z() == Approx(0.));

    squared_distance = AABBTreeIndirect::squared_distance_to_indexed_triangle_set(
		tmesh.its.vertices, tmesh.its.indices,
		tree,
        Vec3d(0.3, 0.5, 5.),
		hit_idx, closest_point);
    REQUIRE(squared_distance == Approx(4. * 4.));
    REQUIRE(closest_point.x() == Approx(0.3));
    REQUIRE(closest_point.y() == Approx(0.5));
    REQUIRE(closest_point.z() == Approx(1.));
}

// Mac arm64: clang contracted the products in intersect_triangle() into fused multiply-adds, and a
// ray straight down an edge shared by two triangles was rejected by both and fell through the mesh.
// Curved tops lost the surface height under every 45 degree fill line that crossed a spoke of the
// mesh and printed it far too low, so the head check refused the slice (29 fff_print cases).
TEST_CASE("A ray down an edge shared by two triangles hits the mesh", "[AABBIndirect]")
{
    // A shallow dome as a fan of 96 sectors and 24 rings, float vertices, like a sliced model:
    // its spokes run at every multiple of 3.75 degrees, so also along X = Y and X = -Y.
    const double r = 15., h_cyl = 4., h_cap = 1.2;
    const int    rings = 24, sectors = 96;
    const double rs    = (r * r + h_cap * h_cap) / (2. * h_cap);
    auto         cap_z = [&](double rr) { return h_cyl + std::sqrt(rs * rs - rr * rr) - (rs - h_cap); };

    indexed_triangle_set its;
    its.vertices.emplace_back(0.f, 0.f, float(cap_z(0.)));
    for (int i = 1; i <= rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            const double rr = r * double(i) / double(rings), a = 2. * M_PI * double(j) / double(sectors);
            its.vertices.emplace_back(float(rr * std::cos(a)), float(rr * std::sin(a)), float(cap_z(rr)));
        }
    auto ring = [sectors](int i, int j) { return 1 + (i - 1) * sectors + (j % sectors); };
    for (int j = 0; j < sectors; ++j)
        its.indices.emplace_back(0, ring(1, j), ring(1, j + 1));
    for (int i = 1; i < rings; ++i)
        for (int j = 0; j < sectors; ++j) {
            its.indices.emplace_back(ring(i, j), ring(i + 1, j), ring(i + 1, j + 1));
            its.indices.emplace_back(ring(i, j), ring(i + 1, j + 1), ring(i, j + 1));
        }
    const auto tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(its.vertices, its.indices);

    // Down both diagonals in all four quadrants, inside the dome's rim.
    size_t rays = 0, misses = 0;
    for (const Vec2d dir : { Vec2d(1., 1.), Vec2d(-1., 1.), Vec2d(-1., -1.), Vec2d(1., -1.) })
        for (int k = 1; k < 10500; ++k) {
            const double t = 1e-3 * double(k);
            igl::Hit     hit;
            ++rays;
            if (!AABBTreeIndirect::intersect_ray_first_hit(its.vertices, its.indices, tree, Vec3d(t * dir.x(), t * dir.y(), 100.),
                                                           Vec3d(0., 0., -1.), hit))
                ++misses;
        }
    CAPTURE(rays);
    CHECK(misses == 0);
}
