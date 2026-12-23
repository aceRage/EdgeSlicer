#include <catch2/catch.hpp>

#include "libslic3r/Geometry.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinRel;

TEST_CASE("Triangle selector round-trips painted states above sixteen", "[TriangleSelector][MMUPaint]")
{
    indexed_triangle_set its;
    its.vertices = {
        Vec3f(0.f, 0.f, 0.f),
        Vec3f(1.f, 0.f, 0.f),
        Vec3f(0.f, 1.f, 0.f),
    };
    its.indices = {
        stl_triangle_vertex_indices(0, 1, 2),
    };

    TriangleMesh mesh(its);
    TriangleSelector selector(mesh);

    constexpr int painted_state = 120;
    selector.set_facet(0, static_cast<EnforcerBlockerType>(painted_state));

    auto data = selector.serialize();
    REQUIRE_FALSE(data.triangles_to_split.empty());
    REQUIRE(data.used_states.size() > painted_state);
    CHECK(data.used_states[painted_state]);

    data.reset_used_states();
    REQUIRE(data.update_used_states(size_t(data.triangles_to_split.front().bitstream_start_idx)));
    CHECK(data.used_states[painted_state]);
    CHECK(TriangleSelector::has_facets(data, static_cast<EnforcerBlockerType>(painted_state)));

    TriangleSelector restored(mesh);
    restored.deserialize(data, true, static_cast<EnforcerBlockerType>(painted_state));
    CHECK(restored.has_facets(static_cast<EnforcerBlockerType>(painted_state)));
}

// Pack 4-bit codes into a bitstream, least significant bit first, in the order the decoder reads them.
static std::vector<bool> pack_nibbles(const std::vector<int> &nibbles)
{
    std::vector<bool> bitstream;
    for (const int nibble : nibbles)
        for (int bit = 0; bit < 4; ++bit)
            bitstream.push_back((nibble >> bit) & 1);
    return bitstream;
}

TEST_CASE("A valid paint stream with nested splits round-trips bit for bit", "[TriangleSelector]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);

    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    // A three-side split whose children, in stream order, are: a one-side split (side 2) into two
    // leaves, a two-side split (side 1) into leaves of states 20, 0 and 8, then two plain leaves.
    // State 20 uses one 0b1111 extension; that encoding is the same in Edge and upstream.
    const std::vector<int> triangle_0 = {0b0011,
                                         0b1001, 0b1000, 0b0100,
                                         0b0110, 0b1100, 0b1111, 20 - 18, 0b0000, 0b1100, 8 - 3,
                                         0b1000,
                                         0b0100};
    data.bitstream = pack_nibbles(triangle_0);
    data.triangles_to_split.emplace_back(5, int(data.bitstream.size()));
    const std::vector<bool> triangle_5 = pack_nibbles({0b1100, 3 - 3});
    data.bitstream.insert(data.bitstream.end(), triangle_5.begin(), triangle_5.end());
    data.reset_used_states();
    REQUIRE(data.update_used_states(0));

    TriangleSelector restored(mesh);
    restored.deserialize(data);

    REQUIRE(restored.num_facets(static_cast<EnforcerBlockerType>(20)) == 1);
    REQUIRE(restored.num_facets(EnforcerBlockerType::Extruder3) == 1);
    REQUIRE(restored.serialize() == data);
}

TEST_CASE("Painted states 20 and 200 round-trip through Edge multi-nibble encoding", "[TriangleSelector][Edge][MMUPaint]")
{
    const int painted_state = GENERATE(20, 200);
    INFO("painted state " << painted_state);

    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   selector(mesh);
    selector.set_facet(0, static_cast<EnforcerBlockerType>(painted_state));

    auto data = selector.serialize();
    REQUIRE_FALSE(data.triangles_to_split.empty());
    REQUIRE(data.used_states.size() > size_t(painted_state));
    CHECK(data.used_states[size_t(painted_state)]);

    data.reset_used_states();
    REQUIRE(data.update_used_states(0));
    CHECK(data.used_states[size_t(painted_state)]);
    CHECK(TriangleSelector::has_facets(data, static_cast<EnforcerBlockerType>(painted_state)));

    TriangleSelector restored(mesh);
    REQUIRE_NOTHROW(restored.deserialize(data));
    CHECK(restored.num_facets(static_cast<EnforcerBlockerType>(painted_state)) == 1);
    REQUIRE(restored.serialize() == selector.serialize());
}

TEST_CASE("A truncated or malformed paint stream drops only the damaged triangle", "[TriangleSelector][Regression]")
{
    struct Case
    {
        const char      *name;
        std::vector<int> nibbles;
    };
    // Loop + DYNAMIC_SECTION: Catch2 v2 has no StringMaker for this aggregate.
    const Case cases[] = {
        {"three-side split missing two children", {0b0011, 0b1000, 0b1000}},
        {"leaf missing its state nibble", {0b1100}},
        {"leaf missing its second state nibble", {0b1100, 0b1111}},
        {"all-F extension stream",
         {0b1100, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF}},
        {"splits nested past the end",
         {0b0011, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF, 0xF}},
        {"one-side split of the nonexistent side 3", {0b1101, 0b1000, 0b1000}},
    };

    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   intact(mesh);
    intact.set_facet(0, EnforcerBlockerType::Extruder2);

    for (const auto &c : cases) {
        DYNAMIC_SECTION(c.name)
        {
            // Triangle 0 stays intact, triangle 1 carries the damaged stream.
            TriangleSelector::TriangleSplittingData data = intact.serialize();
            data.triangles_to_split.emplace_back(1, int(data.bitstream.size()));
            const std::vector<bool> damaged = pack_nibbles(c.nibbles);
            data.bitstream.insert(data.bitstream.end(), damaged.begin(), damaged.end());

            TriangleSelector restored(mesh);
            REQUIRE_NOTHROW(restored.deserialize(data));
            // Triangle 1 unwinds completely, so the selector holds exactly the intact paint.
            REQUIRE(restored.serialize() == intact.serialize());

            REQUIRE_NOTHROW(TriangleSelector::has_facets(data, EnforcerBlockerType::Extruder3));

            TriangleSelector::TriangleSplittingData recomputed = data;
            recomputed.reset_used_states();
            REQUIRE_FALSE(recomputed.update_used_states(0));
            REQUIRE(std::none_of(recomputed.used_states.begin(), recomputed.used_states.end(), [](bool used) { return used; }));
        }
    }
}

TEST_CASE("update_used_states leaves used_states untouched on a truncated stream", "[TriangleSelector][Regression]")
{
    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    data.bitstream = pack_nibbles({0b1100}); // leaf prefix, missing the state nibble
    data.reset_used_states();
    data.used_states[size_t(EnforcerBlockerType::Extruder2)] = true;

    REQUIRE_FALSE(data.update_used_states(0));
    for (size_t i = 0; i < data.used_states.size(); ++i) {
        if (i == size_t(EnforcerBlockerType::Extruder2))
            REQUIRE(data.used_states[i]);
        else
            REQUIRE_FALSE(data.used_states[i]);
    }
}

TEST_CASE("Sixteen F extension nibbles plus C is state 255, plus D is 256 and rejected", "[TriangleSelector][MMUPaint][Regression]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);

    SECTION("16xF+C is accepted as ExtruderMax")
    {
        std::vector<int> nibbles = {0b1100};
        nibbles.insert(nibbles.end(), 16, 0xF);
        nibbles.push_back(0xC);

        TriangleSelector::TriangleSplittingData data;
        data.triangles_to_split.emplace_back(0, 0);
        data.bitstream = pack_nibbles(nibbles);
        data.reset_used_states();
        REQUIRE(data.update_used_states(0));
        REQUIRE(data.used_states[size_t(EnforcerBlockerType::ExtruderMax)]);
        REQUIRE(TriangleSelector::has_facets(data, EnforcerBlockerType::ExtruderMax));

        TriangleSelector restored(mesh);
        REQUIRE_NOTHROW(restored.deserialize(data));
        REQUIRE(restored.num_facets(EnforcerBlockerType::ExtruderMax) == 1);

        // Direct call so the ExtruderMax range check in read_leaf_state is not only
        // covered indirectly by update_used_states / deserialize.
        TriangleSelector::TriangleSplittingData leaf;
        std::vector<int> ext = nibbles;
        ext.erase(ext.begin());
        leaf.bitstream = pack_nibbles(ext);
        int ibit = 0;
        int s    = -1;
        REQUIRE(leaf.read_leaf_state(0b1100, ibit, s));
        REQUIRE(s == int(EnforcerBlockerType::ExtruderMax));
    }

    SECTION("16xF+D is rejected as state 256")
    {
        std::vector<int> nibbles = {0b1100};
        nibbles.insert(nibbles.end(), 16, 0xF);
        nibbles.push_back(0xD);

        TriangleSelector::TriangleSplittingData data;
        data.triangles_to_split.emplace_back(0, 0);
        data.bitstream = pack_nibbles(nibbles);
        data.reset_used_states();
        REQUIRE_FALSE(data.update_used_states(0));
        REQUIRE(std::none_of(data.used_states.begin(), data.used_states.end(), [](bool used) { return used; }));
        REQUIRE_FALSE(TriangleSelector::has_facets(data, EnforcerBlockerType::ExtruderMax));

        TriangleSelector restored(mesh);
        REQUIRE_NOTHROW(restored.deserialize(data));
        REQUIRE(restored.serialize().triangles_to_split.empty());

        // Pins TriangleSelector.cpp read_leaf_state's `state <= ExtruderMax` check:
        // 16×F + D decodes as 256, and deleting that comparison makes this REQUIRE_FALSE fail.
        TriangleSelector::TriangleSplittingData leaf;
        std::vector<int> ext = nibbles;
        ext.erase(ext.begin());
        leaf.bitstream = pack_nibbles(ext);
        int ibit = 0;
        int s    = -1;
        REQUIRE_FALSE(leaf.read_leaf_state(0b1100, ibit, s));
        REQUIRE(s == 256);
    }
}

TEST_CASE("A paint state above max_ebt is dropped to NONE without aborting", "[TriangleSelector][Regression]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   painted(mesh);
    painted.set_facet(0, static_cast<EnforcerBlockerType>(20));

    TriangleSelector restored(mesh);
    REQUIRE_NOTHROW(restored.deserialize(painted.serialize(), true, EnforcerBlockerType::Extruder3));
    REQUIRE(restored.num_facets(static_cast<EnforcerBlockerType>(20)) == 0);
    REQUIRE(restored.num_facets(EnforcerBlockerType::NONE) >= 1);
}

TEST_CASE("A split tree deeper than 256 does not claim a colour no facet has", "[TriangleSelector][Regression]")
{
    // 256 nested one-side splits (special side 0), each with a NONE sibling leaf, then a 257th
    // split whose children are Extruder2. deserialize / update_used_states / has_facets all stop
    // at depth 256, so Extruder2 is never a loaded facet.
    std::vector<int> nibbles;
    for (int depth = 0; depth < 256; ++depth) {
        nibbles.push_back(0b0001);
        nibbles.push_back(0b0000);
    }
    nibbles.push_back(0b0001);
    nibbles.push_back(0b1000);
    nibbles.push_back(0b1000);

    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    data.bitstream = pack_nibbles(nibbles);
    data.reset_used_states();
    REQUIRE_FALSE(data.update_used_states(0));
    REQUIRE(std::none_of(data.used_states.begin(), data.used_states.end(), [](bool used) { return used; }));
    REQUIRE_FALSE(TriangleSelector::has_facets(data, EnforcerBlockerType::Extruder2));

    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   restored(mesh);
    REQUIRE_NOTHROW(restored.deserialize(data));
    REQUIRE(restored.num_facets(EnforcerBlockerType::Extruder2) == 0);
}

TEST_CASE("has_facets does not report an early match from a tree deeper than 256", "[TriangleSelector][Regression]")
{
    // Same skinny chain as the depth-cap test, but the shallow sibling leaves are Extruder2.
    // deserialize drops the whole triangle once the 257th split is seen, so has_facets must
    // not return true from those early matching leaves.
    std::vector<int> nibbles;
    for (int depth = 0; depth < 256; ++depth) {
        nibbles.push_back(0b0001);
        nibbles.push_back(0b1000);
    }
    nibbles.push_back(0b0001);
    nibbles.push_back(0b0000);
    nibbles.push_back(0b0000);

    TriangleSelector::TriangleSplittingData data;
    data.triangles_to_split.emplace_back(0, 0);
    data.bitstream = pack_nibbles(nibbles);
    data.reset_used_states();
    REQUIRE_FALSE(data.update_used_states(0));
    REQUIRE_FALSE(TriangleSelector::has_facets(data, EnforcerBlockerType::Extruder2));

    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   restored(mesh);
    REQUIRE_NOTHROW(restored.deserialize(data));
    REQUIRE(restored.num_facets(EnforcerBlockerType::Extruder2) == 0);
}

TEST_CASE("TriangleSelector resample paints a strip finer than the facets", "[TriangleSelector][PaintTransfer]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   sel(mesh);
    sel.resample([](const Vec3f &p) {
        TriangleSelector::SampledState s;
        if (p.z() > 9.999f && p.x() < 2.5f)
            s.state = EnforcerBlockerType::Extruder2;
        return s;
    }, 0.05f);

    REQUIRE(sel.has_facets(EnforcerBlockerType::Extruder2));
}

TEST_CASE("TriangleSelector resample skip leaves those facets unpainted", "[TriangleSelector][PaintTransfer]")
{
    const TriangleMesh mesh = make_cube(10., 10., 10.);
    std::vector<bool>  skip(mesh.its.indices.size(), true);
    TriangleSelector   sel(mesh);
    sel.resample([](const Vec3f &) {
        TriangleSelector::SampledState s;
        s.state = EnforcerBlockerType::Extruder2;
        return s;
    }, 0.2f, &skip);
    REQUIRE_FALSE(sel.has_facets(EnforcerBlockerType::Extruder2));
}

// OrcaSlicer #17679. Paints a sphere of the given radius at the middle of the top face of a cube
// of the given size, shown at the given scale, and returns how many painted triangles that left.
static size_t painted_triangles(float size, float scale, float radius_world)
{
    const TriangleMesh mesh = make_cube(size, size, size);
    TriangleSelector selector(mesh);
    Transform3d trafo = Transform3d::Identity();
    trafo.scale(double(scale));
    const Vec3f center(0.5f * size, 0.5f * size, size);
    int top_facet = -1;
    for (int i = 0; i < int(mesh.its.indices.size()) && top_facet < 0; ++i) {
        const auto &f = mesh.its.indices[i];
        const Vec3f a = mesh.its.vertices[f[0]], b = mesh.its.vertices[f[1]], c = mesh.its.vertices[f[2]];
        if (a.z() == size && b.z() == size && c.z() == size)
            top_facet = i;
    }
    REQUIRE(top_facet >= 0);
    selector.select_patch(top_facet,
                          std::make_unique<TriangleSelector::Sphere>(center, center + Vec3f(0.f, 0.f, size), radius_world, trafo,
                                                                     TriangleSelector::ClippingPlane()),
                          EnforcerBlockerType::ENFORCER, trafo, true);
    return selector.get_facets(EnforcerBlockerType::ENFORCER).indices.size();
}

TEST_CASE("A brush splits a scaled-down mesh as finely as the same mesh at full size", "[TriangleSelector][Regression]")
{
    // A 1 mm cube, and a 100 mm cube shown at 1%: the same part in the world.
    const size_t full_size   = painted_triangles(1.f, 1.f, 0.25f);
    const size_t scaled_down = painted_triangles(100.f, 0.01f, 0.25f);
    CAPTURE(full_size, scaled_down);
    REQUIRE(full_size > 0);
    CHECK(scaled_down < 2 * full_size);
}

// Paint state's total area on a mesh and its area-weighted centroid, measured on the leaf triangles of the deserialized paint.
static std::pair<double, Vec3d> painted_area_and_centroid(const TriangleMesh &mesh, const TriangleSelector::TriangleSplittingData &data,
                                                          EnforcerBlockerType state)
{
    TriangleSelector selector(mesh);
    selector.deserialize(data);
    const indexed_triangle_set facets = selector.get_facets(state);
    double area = 0.;
    Vec3d  moment = Vec3d::Zero();
    for (const stl_triangle_vertex_indices &f : facets.indices) {
        const Vec3f &a = facets.vertices[f(0)], &b = facets.vertices[f(1)], &c = facets.vertices[f(2)];
        const double facet_area = 0.5 * double((b - a).cross(c - a).norm());
        area += facet_area;
        moment += facet_area * (a + b + c).cast<double>() / 3.;
    }
    return {area, area > 0. ? Vec3d(moment / area) : Vec3d::Zero()};
}

static double painted_area(const TriangleMesh &mesh, const TriangleSelector::TriangleSplittingData &data, EnforcerBlockerType state)
{
    return painted_area_and_centroid(mesh, data, state).first;
}

// Brush strokes cycling through every paint state over the sphere, deep enough to subdivide the facets.
// States 18 and up use Edge's multi-nibble leaf encoding (0b1111 extensions), so they need covering too.
static TriangleSelector::TriangleSplittingData brush_paint(const TriangleMesh &mesh, int strokes)
{
    TriangleSelector selector(mesh);
    const int step = std::max(1, int(mesh.its.indices.size()) / strokes);
    for (int facet = 0, i = 0; facet < int(mesh.its.indices.size()); facet += step, ++i) {
        const stl_triangle_vertex_indices &f = mesh.its.indices[facet];
        const Vec3f center = (mesh.its.vertices[f(0)] + mesh.its.vertices[f(1)] + mesh.its.vertices[f(2)]) / 3.f;
        auto cursor = std::make_unique<TriangleSelector::Sphere>(center, 2.f * center, 1.f, Transform3d::Identity(),
                                                                 TriangleSelector::ClippingPlane());
        selector.select_patch(facet, std::move(cursor), EnforcerBlockerType(1 + i % int(EnforcerBlockerType::ExtruderMax)), Transform3d::Identity(), true);
    }
    return selector.serialize();
}

TEST_CASE("Remapping paint onto an unchanged mesh copies it exactly", "[TriangleSelector][PaintRemap]")
{
    const TriangleMesh mesh  = make_sphere(20., 2 * PI / 48);
    const auto         paint = brush_paint(mesh, 64);
    REQUIRE(!paint.triangles_to_split.empty());

    SECTION("same coordinates") {
        REQUIRE(TriangleSelector::remap_painting(mesh.its, paint, mesh.its, Transform3d::Identity(), {}) == paint);
    }
    SECTION("target shifted, as after recentering a volume") {
        const Vec3d  shift(12.345, -6.789, 3.21);
        TriangleMesh shifted = mesh;
        shifted.translate(-shift.cast<float>());
        REQUIRE(TriangleSelector::remap_painting(mesh.its, paint, shifted.its, Geometry::translation_transform(shift), {}) == paint);
    }
}

TEST_CASE("Remapping paint onto a mesh with rotated triangle vertices keeps the paint", "[TriangleSelector][PaintRemap]")
{
    const TriangleMesh mesh  = make_sphere(20., 2 * PI / 48);
    const auto         paint = brush_paint(mesh, 64);

    TriangleMesh rotated = mesh;
    for (size_t i = 0; i < rotated.its.indices.size(); ++i) {
        stl_triangle_vertex_indices &f = rotated.its.indices[i];
        for (size_t r = 0; r < i % 3; ++r)
            f = stl_triangle_vertex_indices(f(1), f(2), f(0));
    }

    const auto remapped = TriangleSelector::remap_painting(mesh.its, paint, rotated.its, Transform3d::Identity(), {});
    for (int state = 1; state <= int(EnforcerBlockerType::ExtruderMax); ++state) {
        const auto [expected_area, expected_centroid] = painted_area_and_centroid(mesh, paint, EnforcerBlockerType(state));
        if (expected_area <= 0.)
            continue;
        const auto [area, centroid] = painted_area_and_centroid(rotated, remapped, EnforcerBlockerType(state));
        // A midpoint split gives every child the same share of the area whichever side is special,
        // so the area alone would not notice the paint landing on the wrong children. Its centroid does.
        REQUIRE_THAT(area, WithinRel(expected_area, 1e-5));
        REQUIRE((centroid - expected_centroid).norm() < 1e-4);
    }
}

TEST_CASE("Remapping paint onto a changed triangle still paints it", "[TriangleSelector][PaintRemap]")
{
    const TriangleMesh mesh = make_sphere(20., 2 * PI / 48);
    TriangleSelector   selector(mesh);
    selector.set_facet(0, EnforcerBlockerType::Extruder2);
    selector.set_facet(1, EnforcerBlockerType::Extruder3);
    const auto paint = selector.serialize();

    // Replace facet 0 by three facets meeting at its centroid, as a repair re-triangulating it would.
    indexed_triangle_set its = mesh.its;
    const stl_triangle_vertex_indices f = its.indices[0];
    its.vertices.emplace_back((its.vertices[f(0)] + its.vertices[f(1)] + its.vertices[f(2)]) / 3.f);
    const int c = int(its.vertices.size()) - 1;
    its.indices[0] = stl_triangle_vertex_indices(f(0), f(1), c);
    its.indices.emplace_back(f(1), f(2), c);
    its.indices.emplace_back(f(2), f(0), c);
    const TriangleMesh changed(its);

    const auto remapped = TriangleSelector::remap_painting(mesh.its, paint, changed.its, Transform3d::Identity(), {});
    // The changed facet is painted again geometrically, which is approximate. Its unchanged neighbor keeps its paint exactly.
    REQUIRE_THAT(painted_area(changed, remapped, EnforcerBlockerType::Extruder2),
                 WithinRel(painted_area(mesh, paint, EnforcerBlockerType::Extruder2), 0.05));
    REQUIRE_THAT(painted_area(changed, remapped, EnforcerBlockerType::Extruder3),
                 WithinRel(painted_area(mesh, paint, EnforcerBlockerType::Extruder3), 1e-5));
}

TEST_CASE("Remapping ignores existing paint whose triangle index is out of range", "[TriangleSelector][PaintRemap][Regression]")
{
    const TriangleMesh mesh  = make_sphere(20., 2 * PI / 48);
    const auto         paint = brush_paint(mesh, 64);

    // deserialize() rejects this stream as a whole, so it must not keep any face from being copied either.
    TriangleSelector::TriangleSplittingData existing;
    existing.triangles_to_split.emplace_back(paint.triangles_to_split.front().triangle_idx, 0);
    existing.triangles_to_split.emplace_back(int(mesh.its.indices.size()) + 100, 4);
    existing.bitstream = pack_nibbles({1, 1});

    REQUIRE(TriangleSelector::remap_painting(mesh.its, paint, mesh.its, Transform3d::Identity(), std::cref(existing)) == paint);
}

TEST_CASE("Remapping paint from an inside out mesh does not copy it to faces facing the other way", "[TriangleSelector][PaintRemap]")
{
    const TriangleMesh mesh  = make_sphere(20., 2 * PI / 48);
    const auto         paint = brush_paint(mesh, 64);

    // The same winding means the opposite facing here, as the source's normals are turned around.
    REQUIRE(TriangleSelector::remap_painting(mesh.its, paint, mesh.its, Transform3d::Identity(), {}, true).triangles_to_split.empty());
}

TEST_CASE("Remapping copies Edge multi-nibble leaf states exactly", "[TriangleSelector][PaintRemap][Edge]")
{
    // Paint-split / MMU channels use states past 17; Edge encodes them with a 0b1111 extension loop.
    // A copied unchanged face must keep those bits, not truncate like Orca's single optional nibble would.
    const TriangleMesh mesh = make_cube(10., 10., 10.);
    TriangleSelector   selector(mesh);
    const int          high_states[] = {20, 200, int(EnforcerBlockerType::ExtruderMax)};
    for (size_t i = 0; i < 3; ++i)
        selector.set_facet(int(i), EnforcerBlockerType(high_states[i]));
    const auto paint = selector.serialize();
    REQUIRE(paint.used_states[size_t(EnforcerBlockerType::ExtruderMax)]);

    TriangleMesh rotated = mesh;
    for (size_t i = 0; i < rotated.its.indices.size(); ++i) {
        stl_triangle_vertex_indices &f = rotated.its.indices[i];
        f = stl_triangle_vertex_indices(f(1), f(2), f(0));
    }

    const auto remapped = TriangleSelector::remap_painting(mesh.its, paint, rotated.its, Transform3d::Identity(), {});
    for (int state : high_states) {
        REQUIRE_THAT(painted_area(rotated, remapped, EnforcerBlockerType(state)),
                     WithinRel(painted_area(mesh, paint, EnforcerBlockerType(state)), 1e-5));
        REQUIRE(TriangleSelector::has_facets(remapped, EnforcerBlockerType(state)));
    }
    // Unchanged coordinates + no rotation of the identity mesh: bit-identical including used_states.
    REQUIRE(TriangleSelector::remap_painting(mesh.its, paint, mesh.its, Transform3d::Identity(), {}) == paint);
}
