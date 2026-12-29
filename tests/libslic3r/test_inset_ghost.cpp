#include <catch2/catch.hpp>

#include "libslic3r/ClipperUtils.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/PaintedInsetGhost.hpp"
#include "libslic3r/PaintedInsetSweep.hpp"
#include "libslic3r/Polygon.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"
#include "libslic3r/libslic3r.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <functional>
#include <utility>
#include <vector>

// EdgeSlicer: the sketch of the result in the Inset tool.

using namespace Slic3r;
using PaintedInset::Ghost;

namespace {

// The paint on the triangles of `mesh` whose normal on the plate passes.
Ghost ghost_of(const TriangleMesh &mesh, const Transform3d &trafo, const std::function<bool(const Vec3d &)> &painted)
{
    TriangleSelector             selector(mesh);
    PaintedInset::PaintedSurface surface(mesh.its, trafo);
    for (size_t t = 0; t < mesh.its.indices.size(); ++t)
        if (painted(surface.face(int(t)).normal))
            selector.set_facet(int(t), EnforcerBlockerType::INSET);
    Ghost ghost;
    ghost.add(selector, mesh.its, trafo);
    return ghost;
}

Vec3d corner(const Ghost &ghost, const std::array<int, 3> &triangle, int k) { return ghost.points()[size_t(triangle[size_t(k)])]; }

double area(const Ghost &ghost, const std::vector<std::array<int, 3>> &triangles)
{
    double out = 0.;
    for (const auto &t : triangles)
        out += 0.5 * (corner(ghost, t, 1) - corner(ghost, t, 0)).cross(corner(ghost, t, 2) - corner(ghost, t, 0)).norm();
    return out;
}

double mm2(const Polygons &polygons) { return Slic3r::area(union_ex(polygons)) * SCALING_FACTOR * SCALING_FACTOR; }

} // namespace

TEST_CASE("Inset ghost: a flat top goes down by its own depth", "[InsetGhost]")
{
    Ghost ghost = ghost_of(make_cube(10, 20, 5), Transform3d::Identity(), [](const Vec3d &n) { return n.z() > 0.9; });
    REQUIRE(ghost.floor().size() == 2);
    CHECK(ghost.undersides().empty());
    for (double depth : {0.4, 2., 0.6}) {
        ghost.set_depth(depth, 1.);
        for (const auto &t : ghost.floor())
            for (int k = 0; k < 3; ++k)
                CHECK_THAT(corner(ghost, t, k).z(), Catch::WithinAbs(5. - depth, 1e-6));
        CHECK_THAT(area(ghost, ghost.floor()), Catch::WithinAbs(200., 1e-3));
        // Around the painted area, not along the edge between the two triangles.
        CHECK_THAT(area(ghost, ghost.walls()), Catch::WithinAbs(60. * depth, 1e-3));
    }
}

TEST_CASE("Inset ghost: faces that meet at an edge both end up at their depth", "[InsetGhost]")
{
    // The top and all four sides.
    Ghost ghost = ghost_of(make_cube(10, 20, 5), Transform3d::Identity(), [](const Vec3d &n) { return n.z() > -0.5; });
    ghost.set_depth(0.4, 0.5);
    BoundingBoxf3 box;
    for (const auto &t : ghost.floor())
        for (int k = 0; k < 3; ++k)
            box.merge(corner(ghost, t, k));
    CHECK_THAT(box.min.x(), Catch::WithinAbs(0.5, 1e-6));
    CHECK_THAT(box.max.x(), Catch::WithinAbs(9.5, 1e-6));
    CHECK_THAT(box.min.y(), Catch::WithinAbs(0.5, 1e-6));
    CHECK_THAT(box.max.y(), Catch::WithinAbs(19.5, 1e-6));
    CHECK_THAT(box.max.z(), Catch::WithinAbs(4.6, 1e-6));
    CHECK_THAT(area(ghost, ghost.floor()), Catch::WithinAbs(9. * 19. + 2. * (9. + 19.) * 4.6, 1e-3));
}

TEST_CASE("Inset ghost: a sphere gets smaller, a sharp edge does not shoot away", "[InsetGhost]")
{
    Ghost ball = ghost_of(make_sphere(10., PI / 36.), Transform3d::Identity(), [](const Vec3d &n) { return n.z() > -0.7; });
    ball.set_depth(0.6, 0.6);
    for (const auto &t : ball.floor())
        for (int k = 0; k < 3; ++k)
            CHECK_THAT(corner(ball, t, k).norm(), Catch::WithinAbs(9.4, 0.02));

    // A blade of 5 degrees.
    const TriangleMesh blade(its_convex_hull(std::vector<Vec3f>{{0, 0, 0}, {20, -0.87f, 0}, {20, 0.87f, 0}, {0, 0, 10}, {20, -0.87f, 10}, {20, 0.87f, 10}, {20, 0, 5}}));
    Ghost ghost = ghost_of(blade, Transform3d::Identity(), [](const Vec3d &n) { return std::abs(n.z()) < 0.1 && n.x() < 0.; });
    REQUIRE_FALSE(ghost.floor().empty());
    ghost.set_depth(1., 1.);
    const size_t count = ghost.points().size() / 2;
    for (size_t i = 0; i < count; ++i)
        CHECK((ghost.points()[count + i] - ghost.points()[i]).norm() < 2.5 + 1e-6);
}

TEST_CASE("Inset ghost: undersides stay where they are", "[InsetGhost]")
{
    Ghost ghost = ghost_of(make_cube(10, 20, 5), Transform3d::Identity(), [](const Vec3d &n) { return n.z() < -0.5 || n.x() > 0.5; });
    ghost.set_depth(1., 1.);
    CHECK(ghost.floor().size() == 2);
    REQUIRE(ghost.undersides().size() == 2);
    for (const auto &t : ghost.undersides())
        for (int k = 0; k < 3; ++k)
            CHECK_THAT(corner(ghost, t, k).z(), Catch::WithinAbs(0., 1e-6));
    for (const auto &t : ghost.floor())
        for (int k = 0; k < 3; ++k)
            CHECK_THAT(corner(ghost, t, k).x(), Catch::WithinAbs(9., 1e-6));
}

TEST_CASE("Inset ghost: mm of the plate on turned, scaled and mirrored parts, and several parts at once", "[InsetGhost]")
{
    const double mirror = GENERATE(1., -1.);
    Transform3d  trafo  = Transform3d::Identity();
    trafo.translate(Vec3d(100., 50., 0.));
    trafo.rotate(Eigen::AngleAxisd(0.4, Vec3d::UnitZ()));
    trafo.scale(Vec3d(2. * mirror, 0.5, 3.));
    Ghost ghost = ghost_of(make_cube(10, 20, 5), trafo, [](const Vec3d &n) { return n.z() > 0.9; });
    // A second part, on its own.
    {
        const TriangleMesh           other = make_cube(4, 4, 4);
        TriangleSelector             selector(other);
        PaintedInset::PaintedSurface surface(other.its, Transform3d::Identity());
        for (size_t t = 0; t < other.its.indices.size(); ++t)
            if (surface.face(int(t)).normal.x() < -0.9)
                selector.set_facet(int(t), EnforcerBlockerType::INSET);
        ghost.add(selector, other.its, Transform3d::Identity());
    }
    ghost.set_depth(0.8, 1.2);
    REQUIRE(ghost.floor().size() == 4);
    for (size_t t = 0; t < 4; ++t)
        for (int k = 0; k < 3; ++k) {
            const Vec3d p = corner(ghost, ghost.floor()[t], k);
            if (t < 2)
                CHECK_THAT(p.z(), Catch::WithinAbs(15. - 0.8, 1e-5));
            else
                CHECK_THAT(p.x(), Catch::WithinAbs(1.2, 1e-5));
        }
    CHECK_THAT(area(ghost, ghost.walls()), Catch::WithinAbs(0.8 * 2. * (20. + 10.) + 1.2 * 16., 1e-3));
    // The floors face the air and the walls the pocket, mirrored or not: what faces away is not drawn.
    const auto across = [&ghost](const std::array<int, 3> &t) {
        return Vec3d((corner(ghost, t, 1) - corner(ghost, t, 0)).cross(corner(ghost, t, 2) - corner(ghost, t, 0)));
    };
    const auto middle = [&ghost](const std::array<int, 3> &t) { return Vec3d((corner(ghost, t, 0) + corner(ghost, t, 1) + corner(ghost, t, 2)) / 3.); };
    CHECK(across(ghost.floor()[0]).z() > 0.);
    CHECK(across(ghost.floor()[1]).z() > 0.);
    CHECK(across(ghost.floor()[2]).x() < 0.);
    const Vec3d centers[2] = { 0.5 * (middle(ghost.floor()[0]) + middle(ghost.floor()[1])), 0.5 * (middle(ghost.floor()[2]) + middle(ghost.floor()[3])) };
    REQUIRE(ghost.walls().size() == 16);
    for (const auto &wall : ghost.walls()) {
        const Vec3d at = middle(wall);
        CHECK(across(wall).dot(centers[at.x() < 50. ? 1 : 0] - at) > 0.);
    }
}

TEST_CASE("Inset ghost: what the section plane cuts out of a pocket", "[InsetGhost]")
{
    Ghost ghost = ghost_of(make_cube(10, 20, 5), Transform3d::Identity(), [](const Vec3d &n) { return n.z() > 0.9 || n.x() < -0.9; });
    ghost.set_depth(0.6, 1.);
    // At y = 7, seen along y: an L of the top and the side.
    Transform3d to_plane = Transform3d::Identity();
    to_plane.rotate(Eigen::Quaterniond::FromTwoVectors(Vec3d::UnitY(), Vec3d::UnitZ()));
    to_plane.pretranslate(Vec3d(0., 0., -7.));
    CHECK_THAT(mm2(ghost.section(to_plane)), Catch::WithinAbs(10. * 0.6 + 4.4 * 1., 0.01));
    // Level, through the side only.
    Transform3d level = Transform3d::Identity();
    level.pretranslate(Vec3d(0., 0., -2.));
    CHECK_THAT(mm2(ghost.section(level)), Catch::WithinAbs(20., 0.01));
    // Beside the part.
    Transform3d beside = Transform3d::Identity();
    beside.pretranslate(Vec3d(0., 0., -9.));
    CHECK(ghost.section(beside).empty());
}

TEST_CASE("Inset ghost: what a change makes anew", "[InsetGhost]")
{
    using Change = Ghost::Change;
    Ghost::Key key;
    key.paint = 7;
    key.trafo.translate(Vec3d(1., 2., 3.));
    key.depths[0] = { 0.4, 0.5 };
    key.depths[2] = { 0.8, 0.9 };
    CHECK(Ghost::change(Ghost::Key(), key) == Change::Paint);
    CHECK(Ghost::change(key, key) == Change::None);
    Ghost::Key now = key;
    now.depths[2].level = 0.6;
    CHECK(Ghost::change(key, now) == Change::Depth);
    now                 = key;
    now.depths[0].slope = 0.6;
    CHECK(Ghost::change(key, now) == Change::Depth);
    now.paint = 8;
    CHECK(Ghost::change(key, now) == Change::Paint);
    now = key;
    now.trafo.translate(Vec3d(0., 0., 1e-3));
    CHECK(Ghost::change(key, now) == Change::Paint);

    // Paint and its removal are both a new revision, of the part they are on only.
    const TriangleMesh mesh = make_cube(4, 4, 4);
    TriangleSelector   one(mesh), other(mesh);
    CHECK_FALSE(one.has_facets(EnforcerBlockerType::INSET));
    Ghost none;
    none.add(one, mesh.its, Transform3d::Identity());
    CHECK(none.empty());
}

TEST_CASE("Inset ghost: two depths on a flat top, with a step between them", "[InsetGhost][InsetGhostSlots]")
{
    // One of the two triangles of the top each: the border is the diagonal.
    const TriangleMesh mesh = make_cube(10, 20, 5);
    TriangleSelector   selector(mesh);
    int                slot = 1;
    for (int t = 0; t < int(mesh.its.indices.size()); ++t)
        if (its_face_normal(mesh.its, t).z() > 0.9f)
            selector.set_facet(t, EnforcerBlockerType(slot++));
    REQUIRE(slot == 3);
    Ghost ghost;
    ghost.add(selector, mesh.its, Transform3d::Identity());
    REQUIRE(ghost.floor(1).size() == 1);
    REQUIRE(ghost.floor(2).size() == 1);
    CHECK(ghost.floor(3).empty());
    REQUIRE(ghost.steps().size() == 1);
    CHECK(ghost.steps().front().slot == 1);
    CHECK(ghost.steps().front().other == 2);
    for (const std::pair<double, double> &depths : std::vector<std::pair<double, double>>{{0.4, 1.2}, {2., 0.6}, {0.8, 0.8}}) {
        CAPTURE(depths.first, depths.second);
        Ghost::SlotDepths both;
        both[0] = {depths.first, 9.};
        both[1] = {depths.second, 9.};
        ghost.set_depth(both);
        for (int s : {1, 2})
            for (int k = 0; k < 3; ++k)
                CHECK_THAT(corner(ghost, ghost.floor(s).front(), k).z(), Catch::WithinAbs(5. - (s == 1 ? depths.first : depths.second), 1e-6));
        // Around the paint to the floor of each, and no wall where they touch but the step, which is there for both sides.
        CHECK_THAT(area(ghost, ghost.walls(1)), Catch::WithinAbs(30. * depths.first, 1e-3));
        CHECK_THAT(area(ghost, ghost.walls(2)), Catch::WithinAbs(30. * depths.second, 1e-3));
        CHECK_THAT(area(ghost, ghost.steps().front().triangles), Catch::WithinAbs(2. * std::sqrt(500.) * std::abs(depths.first - depths.second), 1e-3));
    }
}

TEST_CASE("Inset ghost: an edge between two depths", "[InsetGhost][InsetGhostSlots]")
{
    // The top by 0.4 mm, the sides by 0.5 mm in x and 1.5 mm in y.
    const TriangleMesh mesh = make_cube(10, 20, 5);
    TriangleSelector   selector(mesh);
    for (int t = 0; t < int(mesh.its.indices.size()); ++t) {
        const Vec3f n = its_face_normal(mesh.its, t);
        if (n.z() > -0.5f)
            selector.set_facet(t, EnforcerBlockerType(n.z() > 0.5f ? 1 : std::abs(n.x()) > 0.5f ? 2 : 4));
    }
    Ghost ghost;
    ghost.add(selector, mesh.its, Transform3d::Identity());
    Ghost::SlotDepths depths;
    depths[0] = {0.4, 9.};
    depths[1] = {9., 0.5};
    depths[3] = {9., 1.5};
    ghost.set_depth(depths);
    BoundingBoxf3 box;
    double        floors = 0.;
    for (int slot : {1, 2, 4}) {
        floors += area(ghost, ghost.floor(slot));
        for (const auto &t : ghost.floor(slot))
            for (int k = 0; k < 3; ++k)
                box.merge(corner(ghost, t, k));
    }
    CHECK_THAT(box.min.x(), Catch::WithinAbs(0.5, 1e-6));
    CHECK_THAT(box.max.x(), Catch::WithinAbs(9.5, 1e-6));
    CHECK_THAT(box.min.y(), Catch::WithinAbs(1.5, 1e-6));
    CHECK_THAT(box.max.y(), Catch::WithinAbs(18.5, 1e-6));
    CHECK_THAT(box.max.z(), Catch::WithinAbs(4.6, 1e-6));
    CHECK_THAT(floors, Catch::WithinAbs(9. * 17. + 2. * (9. + 17.) * 4.6, 1e-3));
    // Both sides of an edge end in the same line: no steps.
    for (const Ghost::Steps &steps : ghost.steps())
        CHECK_THAT(area(ghost, steps.triangles), Catch::WithinAbs(0., 1e-3));
}

TEST_CASE("Inset ghost: a spot of another depth inside a pocket", "[InsetGhost][InsetGhostSlots]")
{
    // Painted as finely as the brush does, on the top only: a sliver of a side would pull the edge in.
    const TriangleMesh mesh = make_cube(10, 20, 5);
    TriangleSelector   selector(mesh, 0.1f);
    selector.resample([](const Vec3f &p) {
        TriangleSelector::SampledState state;
        state.leaf_area = 0.3f;
        state.state     = EnforcerBlockerType(p.z() < 4.9999f ? 0 : std::hypot(p.x() - 4.f, p.y() - 9.f) < 2.f ? 3 : 1);
        return state;
    }, 0.1f);
    Ghost ghost;
    ghost.add(selector, mesh.its, Transform3d::Identity());
    Ghost::SlotDepths depths;
    depths[0] = {0.4, 0.4};
    depths[2] = {1.2, 1.2};
    ghost.set_depth(depths);
    const double spot = area(ghost, ghost.floor(3));
    CHECK_THAT(spot, Catch::WithinAbs(4. * PI, 0.5));
    CHECK_THAT(area(ghost, ghost.floor(1)) + spot, Catch::WithinAbs(200., 1e-3));
    CHECK_THAT(area(ghost, ghost.walls(1)), Catch::WithinAbs(60. * 0.4, 1e-3));
    CHECK(ghost.walls(3).empty());
    REQUIRE(ghost.steps().size() == 1);
    CHECK(area(ghost, ghost.steps().front().triangles) > 2. * 4. * PI * 0.8 * 0.95);
    // The section sees each in its own depth.
    const auto at = [&ghost](double z, int slot) {
        Transform3d level = Transform3d::Identity();
        level.pretranslate(Vec3d(0., 0., -z));
        return mm2(ghost.section(level, slot));
    };
    CHECK_THAT(at(4.8, 1) + at(4.8, 3), Catch::WithinAbs(200., 0.05));
    CHECK_THAT(at(4.2, 1), Catch::WithinAbs(0., 0.01));
    CHECK_THAT(at(4.2, 3), Catch::WithinAbs(spot, 0.05));
}

TEST_CASE("Inset ghost: nothing painted", "[InsetGhost]")
{
    Ghost ghost = ghost_of(make_cube(10, 20, 5), Transform3d::Identity(), [](const Vec3d &) { return false; });
    CHECK(ghost.empty());
    ghost.set_depth(1., 1.);
    CHECK(ghost.points().empty());
    CHECK(ghost.section(Transform3d::Identity()).empty());
}

// How long the sketch takes on large paint: [InsetGhostSpeed], run by hand.
TEST_CASE("Inset ghost: speed", "[.][InsetGhostSpeed]")
{
    const double steps = GENERATE(60., 150., 400.);
    const int    slots = GENERATE(1, 4);
    const TriangleMesh ball = make_sphere(20., PI / steps);
    TriangleSelector   selector(ball);
    for (size_t t = 0; t < ball.its.indices.size(); ++t)
        selector.set_facet(int(t), EnforcerBlockerType(1 + int(t / 50) % slots));
    auto       start = std::chrono::steady_clock::now();
    const auto ms    = [&start]() {
        const auto   now  = std::chrono::steady_clock::now();
        const double took = std::chrono::duration<double, std::milli>(now - start).count();
        start             = now;
        return took;
    };
    Ghost ghost;
    ghost.add(selector, ball.its, Transform3d::Identity());
    const double made = ms();
    ghost.set_depth(0.6, 0.6);
    const double moved = ms();
    const auto section = [&ghost, slots](const Transform3d &to_plane) {
        Polygons all;
        for (int slot = 1; slot <= slots; ++slot)
            append(all, ghost.section(to_plane, slot));
        return all;
    };
    CHECK_FALSE(section(Transform3d::Identity()).empty());
    const double cut = ms();
    // The section slider, through the whole ball.
    double slowest = 0.;
    for (double z = -12.; z < 19.; z += 2.) {
        Transform3d level = Transform3d::Identity();
        level.pretranslate(Vec3d(0., 0., -z));
        ms();
        CHECK_FALSE(section(level).empty());
        slowest = std::max(slowest, ms());
    }
    WARN(ball.its.indices.size() << " triangles, " << slots << " slots: made in " << made << " ms, depth " << moved << " ms, section " << cut << " ms, slowest " << slowest << " ms");
}
