#include <catch2/catch.hpp>
#include <catch2/matchers/catch_matchers.hpp>

#include "libslic3r/Point.hpp"
#include "slic3r/GUI/Gizmos/GLGizmoPainterBase.hpp"

#include <cmath>
#include <vector>

using namespace Slic3r;
using namespace Slic3r::GUI;
using Catch::Matchers::WithinAbs;

namespace {

double triangle_area(const stl_vertex& a, const stl_vertex& b, const stl_vertex& c) { return std::abs((a - b).cross(a - c).norm()) / 2.0; }

// Previous gap-area walk: identity indices 0,1,2,... into packed vertices.
double indexed_fragment_area(const TrianglePatch& patch, int stride, float max_limit_area)
{
    double                    total_area  = 0.f;
    const std::vector<float>& vertices    = patch.patch_vertices;
    const size_t              index_count = vertices.size() / size_t(stride);
    for (size_t i = 0; i + 2 < index_count; i += 3) {
        const int  i0 = int(i);
        const int  i1 = int(i + 1);
        const int  i2 = int(i + 2);
        stl_vertex v0(vertices[i0 * stride], vertices[i0 * stride + 1], vertices[i0 * stride + 2]);
        stl_vertex v1(vertices[i1 * stride], vertices[i1 * stride + 1], vertices[i1 * stride + 2]);
        stl_vertex v2(vertices[i2 * stride], vertices[i2 * stride + 1], vertices[i2 * stride + 2]);
        total_area += std::abs((v0 - v1).cross(v0 - v2).norm()) / 2;
        if (total_area >= max_limit_area)
            break;
    }
    return total_area;
}

} // namespace

TEST_CASE("Paint patch positions layout stores three unique vertices", "[PaintPatch]")
{
    TrianglePatch    patch;
    const stl_vertex a(0.f, 0.f, 0.f);
    const stl_vertex b(2.f, 0.f, 0.f);
    const stl_vertex c(0.f, 2.f, 0.f);
    const stl_vertex d(2.f, 2.f, 0.f);

    patch.append_triangle(a, b, c, false);
    patch.append_triangle(b, d, c, false);

    REQUIRE(patch.patch_vertices.size() == 18);
    REQUIRE(patch.patch_vertices.size() / 3 == 6);
    CHECK(patch.triangle_indices.empty());

    CHECK_THAT(patch.patch_vertices[0], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[3], WithinAbs(2.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[7], WithinAbs(2.f, 1e-6));
}

TEST_CASE("Paint patch wireframe layout stores barycentric corners", "[PaintPatch]")
{
    TrianglePatch    patch;
    const stl_vertex a(1.f, 2.f, 3.f);
    const stl_vertex b(4.f, 5.f, 6.f);
    const stl_vertex c(7.f, 8.f, 9.f);

    patch.append_triangle(a, b, c, true);

    REQUIRE(patch.patch_vertices.size() == 18);
    REQUIRE(patch.patch_vertices.size() / 6 == 3);
    CHECK(patch.triangle_indices.empty());

    CHECK_THAT(patch.patch_vertices[0], WithinAbs(1.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[3], WithinAbs(1.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[4], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[5], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[9], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[10], WithinAbs(1.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[11], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[15], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[16], WithinAbs(0.f, 1e-6));
    CHECK_THAT(patch.patch_vertices[17], WithinAbs(1.f, 1e-6));
}

TEST_CASE("Paint patch gap area matches the indexed vertex walk", "[PaintPatch]")
{
    // Keep the combined area under GapAreaMax so the fragment walk does not stop early.
    const stl_vertex a(0.f, 0.f, 0.f);
    const stl_vertex b(2.f, 0.f, 0.f);
    const stl_vertex c(0.f, 1.5f, 0.f);
    const stl_vertex d(2.f, 1.5f, 0.f);
    const double     expected = triangle_area(a, b, c) + triangle_area(b, d, c);

    TrianglePatch positions;
    positions.append_triangle(a, b, c, false);
    positions.append_triangle(b, d, c, false);

    TrianglePatch wireframe;
    wireframe.append_triangle(a, b, c, true);
    wireframe.append_triangle(b, d, c, true);

    const float  full_limit        = 100.f;
    const double positions_area    = positions.fragment_area(3, full_limit);
    const double wireframe_area    = wireframe.fragment_area(6, full_limit);
    const double indexed_positions = indexed_fragment_area(positions, 3, full_limit);
    const double indexed_wireframe = indexed_fragment_area(wireframe, 6, full_limit);

    CHECK_THAT(positions_area, WithinAbs(expected, 1e-5));
    CHECK_THAT(wireframe_area, WithinAbs(expected, 1e-5));
    CHECK_THAT(positions_area, WithinAbs(indexed_positions, 1e-6));
    CHECK_THAT(wireframe_area, WithinAbs(indexed_wireframe, 1e-6));
    CHECK_THAT(positions_area, WithinAbs(wireframe_area, 1e-6));
}

TEST_CASE("Paint patch gap area stops at the fragment limit", "[PaintPatch]")
{
    TrianglePatch patch;
    patch.append_triangle(stl_vertex(0.f, 0.f, 0.f), stl_vertex(4.f, 0.f, 0.f), stl_vertex(0.f, 4.f, 0.f), false);
    patch.append_triangle(stl_vertex(0.f, 0.f, 1.f), stl_vertex(4.f, 0.f, 1.f), stl_vertex(0.f, 4.f, 1.f), false);

    const double first_triangle = triangle_area(stl_vertex(0.f, 0.f, 0.f), stl_vertex(4.f, 0.f, 0.f), stl_vertex(0.f, 4.f, 0.f));
    const double capped         = patch.fragment_area(3, float(first_triangle));
    const double full           = patch.fragment_area(3, 100.f);

    CHECK_THAT(capped, WithinAbs(first_triangle, 1e-5));
    CHECK(full > capped);
}

TEST_CASE("Paint patch indices stay available for the MMU renderer", "[PaintPatch]")
{
    TrianglePatch patch;
    patch.append_triangle(stl_vertex(0.f, 0.f, 0.f), stl_vertex(1.f, 0.f, 0.f), stl_vertex(0.f, 1.f, 0.f), false);
    REQUIRE(patch.triangle_indices.empty());

    patch.triangle_indices = {0, 1, 2};
    REQUIRE(patch.triangle_indices.size() == 3);
    CHECK(patch.triangle_indices[0] == 0);
    CHECK(patch.triangle_indices[2] == 2);
}
