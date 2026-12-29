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
    key.level = 0.4;
    key.slope = 0.5;
    CHECK(Ghost::change(Ghost::Key(), key) == Change::Paint);
    CHECK(Ghost::change(key, key) == Change::None);
    Ghost::Key now = key;
    now.level      = 0.6;
    CHECK(Ghost::change(key, now) == Change::Depth);
    now       = key;
    now.slope = 0.6;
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
    const TriangleMesh ball = make_sphere(20., PI / steps);
    TriangleSelector   selector(ball);
    for (size_t t = 0; t < ball.its.indices.size(); ++t)
        selector.set_facet(int(t), EnforcerBlockerType::INSET);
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
    CHECK_FALSE(ghost.section(Transform3d::Identity()).empty());
    const double cut = ms();
    // The section slider, through the whole ball.
    double slowest = 0.;
    for (double z = -12.; z < 19.; z += 2.) {
        Transform3d level = Transform3d::Identity();
        level.pretranslate(Vec3d(0., 0., -z));
        ms();
        CHECK_FALSE(ghost.section(level).empty());
        slowest = std::max(slowest, ms());
    }
    WARN(ghost.floor().size() << " painted triangles: made in " << made << " ms, depth " << moved << " ms, section " << cut << " ms, slowest " << slowest << " ms");
}
