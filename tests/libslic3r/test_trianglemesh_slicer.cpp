#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <random>
#include <string>

#include <tbb/global_control.h>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleMeshSlicer.hpp"

using namespace Slic3r;

// The slab slicer collects each slab's intersection lines from a parallel loop over the facets.
// Its loops, and therefore the projected polygons, are derived from the order of those lines, so
// the order has to be canonical or the same mesh projects to different polygons run to run.
// The single-threaded projection is the reference; every multi-threaded run must reproduce it
// exactly, vertex order included.
TEST_CASE("Slab slicing projects the same polygons whatever the thread schedule", "[TriangleMeshSlicer]")
{
    // A dense sphere, tilted so no facet is axis aligned: thousands of upward and downward
    // facing facets spread over every slab.
    indexed_triangle_set mesh = its_make_sphere(10., 0.05);
    Transform3d trafo = Transform3d::Identity();
    trafo.rotate(Eigen::AngleAxisd(0.37, Vec3d(0.3, 0.5, 1.).normalized()));
    trafo.translate(Vec3d(1., 2., 0.));
    std::vector<float> zs;
    for (float z = -9.7f; z < 9.7f; z += 0.2f)
        zs.emplace_back(z);

    auto project = [&mesh, &trafo, &zs]() {
        std::vector<Polygons> top, bottom;
        slice_mesh_slabs(mesh, zs, trafo, &top, &bottom, nullptr, []{});
        return std::make_pair(std::move(top), std::move(bottom));
    };

    std::pair<std::vector<Polygons>, std::vector<Polygons>> reference;
    {
        tbb::global_control single_thread(tbb::global_control::max_allowed_parallelism, 1);
        reference = project();
    }
    REQUIRE(reference.first.size() == zs.size());
    REQUIRE(std::any_of(reference.first.begin(), reference.first.end(), [](const Polygons &p) { return !p.empty(); }));
    REQUIRE(std::any_of(reference.second.begin(), reference.second.end(), [](const Polygons &p) { return !p.empty(); }));

    for (int run = 0; run < 3; ++run) {
        DYNAMIC_SECTION("multi-threaded run " << run)
        {
            auto parallel = project();
            CHECK(parallel.first == reference.first);
            CHECK(parallel.second == reference.second);
        }
    }
}

namespace {

// A vertical prism over a convex polygon. Every side face is a planar quad split into two triangles,
// so a slicing plane that crosses the shared diagonal adds a vertex that is not part of the contour.
indexed_triangle_set make_triangulated_prism(const std::vector<Vec2d> &outline, double height)
{
    indexed_triangle_set its;
    const int n = int(outline.size());
    for (const Vec2d &p : outline)
        its.vertices.emplace_back(float(p.x()), float(p.y()), 0.f);
    for (const Vec2d &p : outline)
        its.vertices.emplace_back(float(p.x()), float(p.y()), float(height));
    for (int i = 0; i < n; ++ i) {
        const int j = (i + 1) % n;
        its.indices.emplace_back(i, j, n + j);
        its.indices.emplace_back(i, n + j, n + i);
    }
    for (int i = 1; i + 1 < n; ++ i) {
        its.indices.emplace_back(0, i + 1, i);
        its.indices.emplace_back(n, n + i, n + i + 1);
    }
    return its;
}

// Number of vertices of the single contour sliced at each height, or -1 if there is not exactly one contour.
std::vector<int> contour_vertex_counts(const indexed_triangle_set &its, const std::vector<float> &zs, double rotation)
{
    MeshSlicingParams params;
    params.trafo = Transform3d::Identity();
    params.trafo.rotate(Eigen::AngleAxisd(rotation, Vec3d::UnitZ()));
    std::vector<Polygons> layers = slice_mesh(its, zs, params);
    std::vector<int> out;
    for (const Polygons &polygons : layers)
        out.emplace_back(polygons.size() == 1 ? int(polygons.front().size()) : -1);
    return out;
}

} // namespace

// A planar face made of several triangles must not leave the slicing plane's crossing of their shared
// edge in the contour (Orca #15316, #15366): the contour of a plain box is four points at any height,
// whatever the rotation, so contour simplification no longer depends on the slice height.
TEST_CASE("Slicing keeps no vertices where a slice plane crosses the diagonal of a planar quad", "[TriangleMeshSlicer]")
{
    const indexed_triangle_set box = make_triangulated_prism({ { 0., 0. }, { 30., 0. }, { 30., 20. }, { 0., 20. } }, 14.);
    std::vector<float> zs;
    for (float z = 0.37f; z < 13.9f; z += 0.41f)
        zs.emplace_back(z);
    for (const double rotation : { 0., 0.401, 1.1, 2.9 }) {
        CAPTURE(rotation);
        const std::vector<int> counts = contour_vertex_counts(box, zs, rotation);
        for (size_t i = 0; i < zs.size(); ++ i) {
            CAPTURE(zs[i]);
            CHECK(counts[i] == 4);
        }
    }
}

// Only junctions between coplanar triangles are dropped: a genuine, very shallow corner (about 3 degrees)
// stays in the contour (Orca #15364), unlike with a generic collinear-point cleanup.
TEST_CASE("Slicing preserves a shallow corner between two non-coplanar faces", "[TriangleMeshSlicer]")
{
    const indexed_triangle_set prism = make_triangulated_prism({ { 0., 0. }, { 20., 0. }, { 20., 10. }, { 10., 10.5 }, { 0., 10. } }, 10.);
    std::vector<float> zs;
    for (float z = 0.37f; z < 9.9f; z += 0.41f)
        zs.emplace_back(z);
    for (const double rotation : { 0., 0.401, 1.1 }) {
        CAPTURE(rotation);
        const std::vector<int> counts = contour_vertex_counts(prism, zs, rotation);
        for (size_t i = 0; i < zs.size(); ++ i) {
            CAPTURE(zs[i]);
            CHECK(counts[i] == 5);
        }
    }
}

namespace {

using Outline = std::vector<Vec2d>;

// Points of an arc around (x, y), a full circle by default. Clockwise if it is a hole.
Outline arc(double x, double y, double radius, int segments, bool hole = false, double from = 0., double to = 2. * PI)
{
    Outline    out;
    const bool closed = to - from > 2. * PI - 1e-9;
    for (int i = 0; i < segments + (closed ? 0 : 1); ++ i) {
        const double angle = from + (to - from) * i / segments;
        out.emplace_back(x + radius * std::cos(angle), y + radius * std::sin(angle));
    }
    if (hole)
        std::reverse(out.begin(), out.end());
    return out;
}

// Add the upright wall over an outline, 10 mm high and made of three rows of triangles. The bodies made of such walls have
// neither top nor bottom, which does not matter for a slice between them.
// "inwards" turns the triangles towards the inside of the outline, for a hole whose points are numbered as a contour's.
void add_wall(indexed_triangle_set &its, const Outline &outline, bool closed = true, bool inwards = false)
{
    const int rows  = 3;
    const int n     = int(outline.size());
    const int first = int(its.vertices.size());
    for (int row = 0; row <= rows; ++ row)
        for (const Vec2d &p : outline)
            its.vertices.emplace_back(float(p.x()), float(p.y()), 10.f * float(row) / float(rows));
    for (int row = 0; row < rows; ++ row)
        for (int i = 0; i < (closed ? n : n - 1); ++ i) {
            const int a = first + row * n + i;
            const int b = first + row * n + (i + 1) % n;
            if (inwards) {
                its.indices.emplace_back(a, b + n, b);
                its.indices.emplace_back(a, a + n, b + n);
            } else {
                its.indices.emplace_back(a, b, b + n);
                its.indices.emplace_back(a, b + n, a + n);
            }
        }
}

// Every triangle gets three corners of its own, as in an STL file.
indexed_triangle_set with_unshared_corners(const indexed_triangle_set &its)
{
    indexed_triangle_set out;
    for (const auto &face : its.indices) {
        const int first = int(out.vertices.size());
        for (int i = 0; i < 3; ++ i)
            out.vertices.emplace_back(its.vertices[face(i)]);
        out.indices.emplace_back(first, first + 1, first + 2);
    }
    return out;
}

indexed_triangle_set with_turned_faces(indexed_triangle_set its, unsigned percent, std::mt19937 &random)
{
    for (auto &face : its.indices)
        if (random() % 100 < percent)
            std::swap(face(1), face(2));
    return its;
}

indexed_triangle_set with_missing_faces(const indexed_triangle_set &its, unsigned percent, std::mt19937 &random)
{
    indexed_triangle_set out;
    out.vertices = its.vertices;
    for (const auto &face : its.indices)
        if (random() % 100 >= percent)
            out.indices.emplace_back(face);
    return out;
}

indexed_triangle_set with_repeated_faces(indexed_triangle_set its, unsigned percent, std::mt19937 &random)
{
    const size_t count = its.indices.size();
    for (size_t i = 0; i < count; ++ i)
        if (random() % 100 < percent) {
            const auto face = its.indices[i];
            its.indices.emplace_back(face);
        }
    return its;
}

// The same mesh with its vertices and triangles in another order. The slicer starts its chains at the lowest edge numbers, so with
// the triangles in order an open outline is found in one piece, but otherwise in many.
indexed_triangle_set with_shuffled_order(const indexed_triangle_set &its, std::mt19937 &random)
{
    // std::shuffle() differs from one standard library to the next.
    auto shuffled = [&random](size_t count) {
        std::vector<int> order(count);
        for (size_t i = 0; i < count; ++ i)
            order[i] = int(i);
        for (size_t i = count; i > 1; -- i)
            std::swap(order[i - 1], order[random() % i]);
        return order;
    };
    indexed_triangle_set   out;
    const std::vector<int> vertex_order = shuffled(its.vertices.size());
    out.vertices = its.vertices;
    for (size_t i = 0; i < vertex_order.size(); ++ i)
        out.vertices[vertex_order[i]] = its.vertices[i];
    for (int i : shuffled(its.indices.size())) {
        const auto &face = its.indices[i];
        out.indices.emplace_back(vertex_order[face(0)], vertex_order[face(1)], vertex_order[face(2)]);
    }
    return out;
}

const std::vector<float> damaged_zs { 0.41f, 2.03f, 3.9f, 5.01f, 6.4f, 8.77f };

// Area in mm2 where two slices differ.
double different_area(const ExPolygons &a, const ExPolygons &b)
{
    return (area(diff_ex(a, b)) + area(diff_ex(b, a))) * SCALING_FACTOR * SCALING_FACTOR;
}

double area_mm2(const ExPolygons &slice) { return area(slice) * SCALING_FACTOR * SCALING_FACTOR; }

// The damaged mesh has to slice as the whole one, up to a share of the area of the whole one.
void check_slices_as(const indexed_triangle_set &damaged, const indexed_triangle_set &whole, double tolerance)
{
    const std::vector<ExPolygons> expected = slice_mesh_ex(whole, damaged_zs);
    const std::vector<ExPolygons> sliced   = slice_mesh_ex(damaged, damaged_zs);
    REQUIRE(expected.size() == damaged_zs.size());
    REQUIRE(sliced.size() == damaged_zs.size());
    for (size_t i = 0; i < damaged_zs.size(); ++ i) {
        CAPTURE(damaged_zs[i]);
        const double whole_area = area_mm2(expected[i]);
        CAPTURE(whole_area);
        CAPTURE(area_mm2(sliced[i]));
        REQUIRE(whole_area > 1.);
        CHECK(different_area(sliced[i], expected[i]) < tolerance * whole_area);
        // The slicer of a single plane numbers the edges on its own.
        const ExPolygons single = union_ex(slice_mesh(damaged, damaged_zs[i], MeshSlicingParams()));
        CHECK(different_area(single, expected[i]) < tolerance * whole_area);
    }
}

struct NamedMesh {
    std::string          name;
    indexed_triangle_set its;
};

std::vector<NamedMesh> meshes_to_damage()
{
    std::vector<NamedMesh> out;
    for (int segments : { 64, 32, 16 }) {
        out.push_back({ "cylinder of " + std::to_string(segments) + " sides", {} });
        add_wall(out.back().its, arc(0, 0, 10., segments));
    }
    for (double wall : { 0.8, 3. }) {
        out.push_back({ "tube with a wall of " + std::to_string(wall) + " mm", {} });
        add_wall(out.back().its, arc(0, 0, 10., 64));
        add_wall(out.back().its, arc(0, 0, 10. - wall, 64, true));
    }
    out.push_back({ "disc with three holes", {} });
    add_wall(out.back().its, arc(0, 0, 12., 96));
    add_wall(out.back().its, arc(-6., 0, 2., 24, true));
    add_wall(out.back().its, arc(6., 0, 1., 24, true));
    add_wall(out.back().its, arc(0, 5., 3., 48, true));
    // The pin inside of the tube is material again.
    out.push_back({ "tube around a pin", {} });
    add_wall(out.back().its, arc(0, 0, 10., 64));
    add_wall(out.back().its, arc(0, 0, 8., 64, true));
    add_wall(out.back().its, arc(0, 0, 5., 48));
    // Two bodies, edges shorter than the gaps that may be closed.
    out.push_back({ "finely meshed cylinder next to a tube", {} });
    add_wall(out.back().its, arc(-5.5, 0, 4.5, 300));
    add_wall(out.back().its, arc(5.5, 0, 5., 200));
    add_wall(out.back().its, arc(5.5, 0, 1., 200, true));
    return out;
}

} // namespace

// A mesh whose triangles share no corners has only single lines to offer to the slicer. They used to be dropped, or closed
// one by one, so that nothing or too little of the body was printed.
TEST_CASE("A mesh with triangles that share no corners slices as the joined mesh", "[TriangleMeshSlicer][damaged]")
{
    for (const NamedMesh &mesh : meshes_to_damage())
        DYNAMIC_SECTION(mesh.name) { check_slices_as(with_unshared_corners(mesh.its), mesh.its, 0.001); }
}

TEST_CASE("A mesh with some of its triangles turned slices as the whole mesh", "[TriangleMeshSlicer][damaged]")
{
    for (const NamedMesh &mesh : meshes_to_damage())
        for (unsigned percent : { 3u, 10u, 30u })
            for (unsigned seed : { 1u, 2u, 3u })
                DYNAMIC_SECTION(mesh.name << ", " << percent << " % turned, seed " << seed) {
                    std::mt19937 random(seed);
                    const indexed_triangle_set turned = with_turned_faces(mesh.its, percent, random);
                    check_slices_as(turned, mesh.its, 0.001);
                    check_slices_as(with_shuffled_order(turned, random), mesh.its, 0.001);
                    check_slices_as(with_unshared_corners(turned), mesh.its, 0.001);
                }
}

TEST_CASE("A mesh with some of its triangles stored twice slices as the whole mesh", "[TriangleMeshSlicer][damaged]")
{
    for (const NamedMesh &mesh : meshes_to_damage())
        for (unsigned seed : { 1u, 2u, 3u })
            DYNAMIC_SECTION(mesh.name << ", seed " << seed) {
                std::mt19937 random(seed);
                const indexed_triangle_set repeated = with_repeated_faces(mesh.its, 20, random);
                check_slices_as(repeated, mesh.its, 0.001);
                check_slices_as(with_shuffled_order(repeated, random), mesh.its, 0.001);
                check_slices_as(with_unshared_corners(repeated), mesh.its, 0.001);
            }
}

// The holes left by single missing triangles are smaller than the 2 mm that the slicer closes.
TEST_CASE("Small holes of a mesh are closed by the shortest way", "[TriangleMeshSlicer][damaged]")
{
    for (const NamedMesh &mesh : meshes_to_damage()) {
        if (mesh.name == "cylinder of 32 sides" || mesh.name == "cylinder of 16 sides")
            // Their triangles are wider than 1 mm, two missing neighbors would leave too large a hole.
            continue;
        for (unsigned seed : { 1u, 2u, 3u })
            DYNAMIC_SECTION(mesh.name << ", seed " << seed) {
                std::mt19937 random(seed);
                const indexed_triangle_set missing = with_missing_faces(mesh.its, 2, random);
                check_slices_as(missing, mesh.its, 0.03);
                check_slices_as(with_shuffled_order(missing, random), mesh.its, 0.03);
                check_slices_as(with_unshared_corners(missing), mesh.its, 0.03);
            }
    }
}

// Where a crack runs through a wall, the nearest ends are connected. A crack narrower than the wall is closed, a wider one stays
// open and the wall ends there. The inside of the tube must never be filled.
TEST_CASE("A cracked tube stays a tube", "[TriangleMeshSlicer][damaged]")
{
    const double       radius = 10.;
    std::vector<float> zs;
    for (int layer = 0; layer < 50; ++ layer)
        zs.emplace_back(0.1f + 0.2f * float(layer));
    for (double wall : { 0.4, 0.8, 1.5, 3. })
        for (double crack : { 0.05, 0.1, 0.5, 1., 1.9 })
            for (const std::string variant : { "in order", "shuffled", "unshared corners" })
                DYNAMIC_SECTION("wall " << wall << " mm, crack " << crack << " mm, " << variant) {
                    // Half the angle of the crack, which is measured at the outside.
                    const double         gap = 0.5 * crack / radius;
                    indexed_triangle_set its;
                    add_wall(its, arc(0, 0, radius, 64, false, gap, 2. * PI - gap), false);
                    add_wall(its, arc(0, 0, radius - wall, 64, false, gap, 2. * PI - gap), false, true);
                    const double ring   = PI * (radius * radius - (radius - wall) * (radius - wall));
                    const double open   = ring * (1. - gap / PI);
                    std::mt19937 random(5);
                    if (variant == "shuffled")
                        its = with_shuffled_order(its, random);
                    else if (variant == "unshared corners")
                        its = with_unshared_corners(its);
                    for (const ExPolygons &slice : slice_mesh_ex(its, zs)) {
                        CAPTURE(area_mm2(slice));
                        REQUIRE(slice.size() == 1);
                        // The crack is narrower at the inside of the tube, thus leave out the widths close to the wall.
                        if (crack < 0.8 * wall) {
                            CHECK(slice.front().holes.size() == 1);
                            CHECK(std::abs(area_mm2(slice) - ring) < 0.02 * ring);
                        } else if (crack > 1.2 * wall) {
                            CHECK(slice.front().holes.empty());
                            CHECK(std::abs(area_mm2(slice) - open) < 0.02 * ring);
                        }
                    }
                }
}

TEST_CASE("Gaps of an outline are closed up to 2 mm", "[TriangleMeshSlicer][damaged]")
{
    for (double crack : { 0.5, 1.9, 2.1, 4. })
        DYNAMIC_SECTION("crack of " << crack << " mm") {
            const double         gap = std::asin(0.5 * crack / 10.);
            indexed_triangle_set its;
            add_wall(its, arc(0, 0, 10., 64, false, gap, 2. * PI - gap), false);
            for (const ExPolygons &slice : slice_mesh_ex(its, damaged_zs)) {
                if (crack < 2.)
                    CHECK(std::abs(area_mm2(slice) - PI * 100.) < 2.);
                else
                    CHECK(slice.empty());
            }
        }
}

// Nothing about a mesh without faults may change: neither the points of its loops, nor where they start, nor their orientation.
TEST_CASE("The loops of a whole mesh are the ones of its triangles", "[TriangleMeshSlicer]")
{
    // Two bodies that overlap, and a hole.
    indexed_triangle_set its;
    add_wall(its, arc(0, 0, 10., 64));
    add_wall(its, arc(0, 0, 7., 48, true));
    add_wall(its, arc(8.5, 0, 1., 32));
    for (const Polygons &loops : slice_mesh(its, damaged_zs, MeshSlicingParams())) {
        REQUIRE(loops.size() == 3);
        std::vector<double> areas;
        for (const Polygon &loop : loops)
            areas.emplace_back(loop.area() * SCALING_FACTOR * SCALING_FACTOR);
        std::sort(areas.begin(), areas.end());
        CHECK(std::abs(areas[0] + 0.5 * 48. * 49. * std::sin(2. * PI / 48.)) < 0.01);
        CHECK(std::abs(areas[1] - 0.5 * 32. * std::sin(2. * PI / 32.)) < 0.01);
        CHECK(std::abs(areas[2] - 0.5 * 64. * 100. * std::sin(2. * PI / 64.)) < 0.01);
    }
}
