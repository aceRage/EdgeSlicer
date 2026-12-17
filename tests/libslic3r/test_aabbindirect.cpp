#include <catch2/catch.hpp>
#include <test_utils.hpp>

#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/AABBTreeIndirect.hpp>
#include <libslic3r/AABBMesh.hpp>

#include <limits>
#include <random>
#include <string>
#include <utility>
#include <vector>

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

// OrcaSlicer #17335: intersect_ray_first_hit() walks the tree with a stack and a branch-free box test chosen by the
// ray's direction. It must return the very hit the recursive search it replaced returned.
namespace {

// The depth-first, left to right recursive search intersect_ray_first_hit() used before, as it was.
template<typename RayIntersectorType, typename Scalar>
bool reference_first_hit(const RayIntersectorType &ray_intersector, size_t node_idx, Scalar min_t, igl::Hit &hit)
{
    const auto &node = ray_intersector.tree.node(node_idx);
    if (! AABBTreeIndirect::detail::ray_box_intersect_invdir(ray_intersector.origin, ray_intersector.invdir,
                                                             node.bbox.template cast<Scalar>(), Scalar(0), min_t))
        return false;
    if (node.is_leaf()) {
        auto   face = ray_intersector.faces[node.idx];
        double t, u, v;
        if (AABBTreeIndirect::detail::intersect_triangle(ray_intersector.origin, ray_intersector.dir,
                                                         ray_intersector.vertices[face(0)], ray_intersector.vertices[face(1)],
                                                         ray_intersector.vertices[face(2)], t, u, v, ray_intersector.eps) &&
            t > 0.) {
            hit = igl::Hit{int(node.idx), -1, float(u), float(v), float(t)};
            return true;
        }
        return false;
    }
    igl::Hit left_hit;
    igl::Hit right_hit;
    bool     left_ret = reference_first_hit(ray_intersector, node_idx * 2 + 1, min_t, left_hit);
    if (left_ret && left_hit.t < min_t) {
        min_t = left_hit.t;
        hit   = left_hit;
    } else
        left_ret = false;
    bool right_ret = reference_first_hit(ray_intersector, node_idx * 2 + 2, min_t, right_hit);
    if (right_ret && right_hit.t < min_t)
        hit = right_hit;
    else
        right_ret = false;
    return left_ret || right_ret;
}

// Unit cube faces split into an n x n grid of triangles: many coplanar triangles sharing edges, so rays
// through edges and vertices hit several triangles at the same distance.
indexed_triangle_set grid_cube(int n)
{
    indexed_triangle_set its;
    for (int axis = 0; axis < 3; ++axis)
        for (int side = 0; side < 2; ++side)
            for (int i = 0; i < n; ++i)
                for (int j = 0; j < n; ++j) {
                    auto vertex = [&](int a, int b) {
                        Vec3f p;
                        p[axis]           = float(side);
                        p[(axis + 1) % 3] = float(a) / n;
                        p[(axis + 2) % 3] = float(b) / n;
                        its.vertices.emplace_back(p);
                        return int(its.vertices.size()) - 1;
                    };
                    int v0 = vertex(i, j), v1 = vertex(i + 1, j), v2 = vertex(i + 1, j + 1), v3 = vertex(i, j + 1);
                    its.indices.emplace_back(v0, v1, v2);
                    its.indices.emplace_back(v0, v2, v3);
                }
    return its;
}

struct FirstHitComparison
{
    size_t rays       = 0;
    size_t hits       = 0;
    size_t mismatches = 0;
};

// Casts `rays` (origin, unit direction) at `mesh` with intersect_ray_first_hit() and with the reference search.
template<typename VectorType>
FirstHitComparison compare_first_hits(const indexed_triangle_set &mesh, const std::vector<std::pair<VectorType, VectorType>> &rays)
{
    using Scalar = typename VectorType::Scalar;
    const auto tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(mesh.vertices, mesh.indices);
    REQUIRE(! tree.empty());
    FirstHitComparison out;
    for (const auto &[origin, dir] : rays) {
        igl::Hit   hit{-1, -1, 0.f, 0.f, 0.f};
        const bool found = AABBTreeIndirect::intersect_ray_first_hit(mesh.vertices, mesh.indices, tree, origin, dir, hit);

        const auto ray_intersector = AABBTreeIndirect::detail::RayIntersector<stl_vertex, stl_triangle_vertex_indices,
                                                                             AABBTreeIndirect::Tree<3, float>, VectorType>{
            mesh.vertices, mesh.indices, tree, origin, dir, VectorType(dir.cwiseInverse()), 0.000001};
        igl::Hit   expected{-1, -1, 0.f, 0.f, 0.f};
        const bool expected_found = reference_first_hit(ray_intersector, size_t(0), std::numeric_limits<Scalar>::infinity(), expected);

        ++ out.rays;
        out.hits += found;
        if (found != expected_found || (found && (hit.id != expected.id || hit.t != expected.t || hit.u != expected.u || hit.v != expected.v)))
            ++ out.mismatches;
    }
    return out;
}

// Rays at a mesh of about unit size, moved by `offset` and scaled by `scale`: on a grid, aimed along the axes or the
// diagonals, so that they run through shared edges and vertices (and zero direction components make the inverse
// direction infinite), and random rays aimed at random vertices, so that most of them hit.
std::vector<std::pair<Vec3d, Vec3d>> rays_at(const indexed_triangle_set &mesh, std::mt19937 &rng, const Vec3d &offset, double scale)
{
    std::uniform_real_distribution<double> coord(-1.5, 2.5);
    std::uniform_real_distribution<double> unit(-1., 1.);
    std::vector<std::pair<Vec3d, Vec3d>>   rays;
    const Vec3d axis_dirs[] = {Vec3d::UnitX(), -Vec3d::UnitX(), Vec3d::UnitY(), -Vec3d::UnitY(), Vec3d::UnitZ(), -Vec3d::UnitZ(),
                               Vec3d(1., 1., 0.).normalized(), Vec3d(1., 1., 1.).normalized(), Vec3d(-1., 0., 1.).normalized()};
    for (int i = -2; i <= 10; ++i)
        for (int j = -2; j <= 10; ++j)
            for (const Vec3d &dir : axis_dirs)
                rays.emplace_back(offset + (Vec3d(i / 8., j / 8., -1.) - dir * 2.) * scale, dir);
    std::uniform_int_distribution<size_t> vertex_idx(0, mesh.vertices.size() - 1);
    for (int i = 0; i < 20000; ++i) {
        const Vec3d origin = offset + Vec3d(coord(rng), coord(rng), coord(rng)) * scale;
        const Vec3d target = mesh.vertices[vertex_idx(rng)].cast<double>() + Vec3d(unit(rng), unit(rng), unit(rng)) * 0.01 * scale;
        if ((target - origin).squaredNorm() > 1e-6 * scale * scale)
            rays.emplace_back(origin, (target - origin).normalized());
    }
    return rays;
}

} // namespace

TEST_CASE("First ray hit matches the depth-first search", "[AABBIndirect]")
{
    std::mt19937                           rng(42);
    std::uniform_real_distribution<double> coord(-1.5, 2.5);
    std::uniform_real_distribution<double> unit(-1., 1.);

    indexed_triangle_set soup;
    for (int i = 0; i < 300; ++i) {
        Vec3f a(coord(rng), coord(rng), coord(rng));
        int   base = int(soup.vertices.size());
        soup.vertices.emplace_back(a);
        soup.vertices.emplace_back(a + Vec3f(unit(rng), unit(rng), unit(rng)) * 0.5f);
        soup.vertices.emplace_back(a + Vec3f(unit(rng), unit(rng), unit(rng)) * 0.5f);
        soup.indices.emplace_back(base, base + 1, base + 2);
    }
    const std::vector<std::pair<const char *, indexed_triangle_set>> meshes{
        {"grid cube", grid_cube(8)}, {"sphere", its_make_sphere(1., PI / 20.)}, {"triangle soup", soup}};
    for (const auto &[name, mesh] : meshes) {
        INFO(name);
        const FirstHitComparison cmp = compare_first_hits(mesh, rays_at(mesh, rng, Vec3d::Zero(), 1.));
        CAPTURE(cmp.rays, cmp.hits);
        CHECK(cmp.hits > cmp.rays / 2);
        CHECK(cmp.mismatches == 0);
    }
}

TEST_CASE("First ray hit matches the depth-first search on a real mesh", "[AABBIndirect]")
{
    // A model from a file: thousands of random rays and the grid rays. (Float rays are left out: intersect_triangle()
    // takes double vectors only in EdgeSlicer, and every caller casts double rays.)
    TriangleMesh mesh;
    REQUIRE(mesh.ReadSTLFile((std::string(TEST_DATA_DIR) + "/test_3mf/Prusa.stl").c_str()));
    const indexed_triangle_set &its = mesh.its;
    REQUIRE(its.indices.size() > 100);
    const BoundingBoxf3 bbox = mesh.bounding_box();
    std::mt19937        rng(17335);
    const std::vector<std::pair<Vec3d, Vec3d>> rays = rays_at(its, rng, bbox.min, bbox.size().maxCoeff());

    const FirstHitComparison cmp = compare_first_hits(its, rays);
    CAPTURE(cmp.rays, cmp.hits);
    CHECK(cmp.rays > 5000);
    CHECK(cmp.hits > cmp.rays / 4);
    CHECK(cmp.mismatches == 0);
}

// EDGE (project memory 2026-12-14): every GLVolume's picking raycaster owns an AABBMesh. It used to build a
// vertex-face index and a face-neighbour index nobody read (40 bytes per triangle on top of the tree). The tree
// is all it keeps now: at most 2 * next power of two nodes of 32 bytes per triangle, and the queries are unchanged.
TEST_CASE("AABBMesh keeps only its tree and still answers ray and distance queries", "[AABBIndirect]")
{
    const indexed_triangle_set sphere = its_make_sphere(10., PI / 180.);
    REQUIRE(sphere.indices.size() > 50000);
    const AABBMesh emesh(sphere, true);

    const size_t triangles  = sphere.indices.size();
    const size_t tree_bound = (2 * next_highest_power_of_2(triangles) - 1) * sizeof(AABBTreeIndirect::Tree3f::Node);
    CAPTURE(triangles, emesh.memory_size(), tree_bound);
    CHECK(emesh.memory_size() <= tree_bound + 1024);
    CHECK(emesh.memory_size() >= triangles * sizeof(AABBTreeIndirect::Tree3f::Node));

    // A ray from below along +Z hits the bottom of the sphere at z = -10, on a face whose normal points down.
    const AABBMesh::hit_result hit = emesh.query_ray_hit(Vec3d(0.01, 0.02, -50.), Vec3d(0., 0., 1.));
    REQUIRE(hit.is_hit());
    CHECK(hit.distance() == Approx(40.).margin(0.05));
    CHECK(hit.normal().z() < -0.99);
    CHECK(emesh.normal_by_face_id(hit.face()).z() < -0.99);
    // Both crossings of the sphere.
    CHECK(emesh.query_ray_hits(Vec3d(0.01, 0.02, -50.), Vec3d(0., 0., 1.)).size() == 2);

    // A copy queries the same mesh with its own tree.
    const AABBMesh copy(emesh);
    CHECK(copy.memory_size() == emesh.memory_size());
    int   face = -1;
    Vec3d closest;
    CHECK(std::sqrt(copy.squared_distance(Vec3d(0., 0., 20.), face, closest)) == Approx(10.).margin(0.05));
    CHECK(face >= 0);
}
