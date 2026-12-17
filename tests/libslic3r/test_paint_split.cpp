// Paint Split, phase 1 (tests/design_paint_split.md section 5.1): the region and its boundary, the Plane
// cutter, the keep-connected rule (both sides, kerf), Cut::perform_with_cutter_solid and the pick helpers.
//
// The synthetic figures are built with a real boolean union (MeshBoolean::mfd::union_all), so their skin
// has no interior faces and the masks, loops and volumes mean what they say.
#include <catch2/catch.hpp>

#include <libslic3r/AABBMesh.hpp>
#include <libslic3r/CutUtils.hpp>
#include <libslic3r/ColorSplit.hpp>
#include <libslic3r/Geometry.hpp>
#include <libslic3r/MeshBoolean.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/PaintSplit.hpp>
#include <libslic3r/PaintSplitInternal.hpp>
#include <libslic3r/PaintSplitPreview.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <libslic3r/TriangleSelector.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <boost/filesystem.hpp>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <memory>
#include <vector>

#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <tbb/task_arena.h>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

namespace {

const double PS_PI = 3.14159265358979323846;

indexed_triangle_set ps_moved(indexed_triangle_set its, const Vec3d& d)
{
    for (Vec3f& v : its.vertices)
        v += d.cast<float>();
    return its;
}

// A cylinder of radius r from x0 to x1 along +X, its axis through (y, z). A proper rotation, so the
// winding stays outward.
indexed_triangle_set ps_cylinder_x(double r, double x0, double x1, double y, double z)
{
    indexed_triangle_set its = its_make_cylinder(r, x1 - x0, 2. * PS_PI / 48.);
    for (Vec3f& v : its.vertices)
        v = Vec3f(v.z() + float(x0), v.y() + float(y), -v.x() + float(z));
    return its;
}

indexed_triangle_set ps_union(const std::vector<indexed_triangle_set>& parts)
{
    indexed_triangle_set out;
    REQUIRE(MeshBoolean::mfd::union_all(parts, out));
    // The union comes back in floats: vertices Manifold kept apart can land on one float and leave a
    // zero-area sliver, which is not part of the solid. Weld, drop those, and check the skin is closed.
    its_merge_vertices(out);
    const int degenerate = its_remove_degenerate_faces(out);
    its_compactify_vertices(out);
    std::map<uint64_t, int> edge_use;
    for (const Vec3i32& t : out.indices)
        for (int k = 0; k < 3; ++k) {
            int a = t[k], b = t[(k + 1) % 3];
            if (a > b) std::swap(a, b);
            ++edge_use[(uint64_t(uint32_t(a)) << 32) | uint32_t(b)];
        }
    int once = 0, many = 0;
    for (const auto& [e, n] : edge_use) {
        once += n == 1;
        many += n > 2;
    }
    INFO("union: " << out.indices.size() << " faces, " << degenerate << " degenerate removed, " << once
                   << " edges used once, " << many << " edges used more than twice");
    REQUIRE(once == 0);
    REQUIRE(many == 0);
    return out;
}

const Vec3d  PS_HEAD_C(0., 0., 30.);
const double PS_HEAD_R = 12.;

// Torso box, a neck cylinder (r 5), a head sphere (r 12, centre z 30) and two arms (r 3) at x = +-21 whose
// tops (z 25) reach above the neck line. Optionally a "ponytail" (r 1.5) fused to the head only, hanging
// below the neck line behind it.
indexed_triangle_set ps_figure(bool ponytail = false)
{
    std::vector<indexed_triangle_set> parts;
    parts.push_back(ps_moved(its_make_cube(50., 16., 30.), Vec3d(-25., -8., -30.)));
    parts.push_back(ps_moved(its_make_cylinder(5., 24., 2. * PS_PI / 64.), Vec3d(0., 0., -2.)));
    parts.push_back(ps_moved(its_make_sphere(PS_HEAD_R, 2. * PS_PI / 48.), PS_HEAD_C));
    parts.push_back(ps_moved(its_make_cylinder(3., 30., 2. * PS_PI / 48.), Vec3d(21., 0., -5.)));
    parts.push_back(ps_moved(its_make_cylinder(3., 30., 2. * PS_PI / 48.), Vec3d(-21., 0., -5.)));
    if (ponytail)
        parts.push_back(ps_moved(its_make_cylinder(1.5, 16., 2. * PS_PI / 32.), Vec3d(-10.5, 0., 12.)));
    return ps_union(parts);
}

// The facets that belong to the sphere (centre c, radius R): on it, facing away from its centre.
TriangleSelector::TriangleSplittingData ps_mask_sphere(const indexed_triangle_set& its, const Vec3d& c, double R,
                                                       const std::function<bool(const Vec3d&)>& extra = nullptr)
{
    TriangleMesh     tm(its);
    TriangleSelector sel(tm);
    for (int i = 0; i < int(its.indices.size()); ++i) {
        const Vec3i32& t = its.indices[i];
        const Vec3d g = (its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]).cast<double>() / 3.;
        const Vec3d n = its_face_normal(its, i).cast<double>();
        const Vec3d d = g - c;
        if (std::abs(d.norm() - R) < 0.6 && n.dot(d.normalized()) > 0.97 && (!extra || extra(g)))
            sel.set_facet(i, EnforcerBlockerType::ENFORCER);
    }
    return sel.serialize();
}

TriangleSelector::TriangleSplittingData ps_mask_where(const indexed_triangle_set& its, const std::function<bool(int, const Vec3d&)>& pick)
{
    TriangleMesh     tm(its);
    TriangleSelector sel(tm);
    for (int i = 0; i < int(its.indices.size()); ++i) {
        const Vec3i32& t = its.indices[i];
        const Vec3d g = (its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]).cast<double>() / 3.;
        if (pick(i, g))
            sel.set_facet(i, EnforcerBlockerType::ENFORCER);
    }
    return sel.serialize();
}

double ps_facet_area(const indexed_triangle_set& its, int i)
{
    const Vec3i32& t = its.indices[i];
    const Vec3d a = its.vertices[t[0]].cast<double>(), b = its.vertices[t[1]].cast<double>(), c = its.vertices[t[2]].cast<double>();
    return 0.5 * (b - a).cross(c - a).norm();
}

BoundingBoxf3 ps_bbox(const indexed_triangle_set& its)
{
    BoundingBoxf3 bb;
    for (const Vec3f& v : its.vertices)
        bb.merge(v.cast<double>());
    return bb;
}

// A closed cube [-s/2, s/2]^3 whose every face is an n x n grid of quads.
indexed_triangle_set ps_grid_cube(double s, int n)
{
    indexed_triangle_set its;
    const double h = 0.5 * s;
    auto face = [&](const Vec3d& o, const Vec3d& du, const Vec3d& dv) {
        const int base = int(its.vertices.size());
        for (int j = 0; j <= n; ++j)
            for (int i = 0; i <= n; ++i)
                its.vertices.push_back((o + du * (double(i) / n) + dv * (double(j) / n)).cast<float>());
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const int a = base + j * (n + 1) + i, b = a + 1, c = a + (n + 1), d = c + 1;
                its.indices.emplace_back(a, b, d);
                its.indices.emplace_back(a, d, c);
            }
    };
    // du x dv points outward on every face.
    face(Vec3d(-h, -h, h), Vec3d(s, 0, 0), Vec3d(0, s, 0));   // +Z
    face(Vec3d(-h, h, -h), Vec3d(s, 0, 0), Vec3d(0, -s, 0));  // -Z
    face(Vec3d(h, -h, -h), Vec3d(0, s, 0), Vec3d(0, 0, s));   // +X
    face(Vec3d(-h, h, -h), Vec3d(0, -s, 0), Vec3d(0, 0, s));  // -X
    face(Vec3d(h, h, -h), Vec3d(-s, 0, 0), Vec3d(0, 0, s));   // +Y
    face(Vec3d(-h, -h, -h), Vec3d(s, 0, 0), Vec3d(0, 0, s));  // -Y
    its_merge_vertices(its);
    return its;
}

bool ps_has_warning(const PaintSplitPieces& p, PaintSplitWarning w)
{
    return std::find(p.warnings.begin(), p.warnings.end(), w) != p.warnings.end();
}

void ps_log_rejoin(const char* what, const PaintSplitRejoin& r)
{
    WARN("Rejoin measurement (" << what << "): returned " << r.returned << ", body components " << r.body_components_before
                                << " -> " << r.body_components_after << ", piece cut area " << r.piece_cut_area
                                << ", body cut area after re-union " << r.body_cut_area_reunion << ", membrane "
                                << r.membrane_area << ", volume delta " << r.reunion_volume_delta << ", genus "
                                << r.reunion_genus << ", clean " << (r.clean ? "yes" : "no") << ", fallback "
                                << (r.fallback_used ? "yes" : "no"));
}

} // namespace

// ------------------------------------------------------------------------------------------- 1-4 region

TEST_CASE("Paint split region: a cube's top face is one component with one 4-corner loop", "[PaintSplit]")
{
    const indexed_triangle_set cube = its_make_cube(40., 40., 40.);
    const auto mask = ps_mask_where(cube, [&](int i, const Vec3d&) { return its_face_normal(cube, i).z() > 0.9f; });
    const PaintSplitRegion r = paint_split_region(cube, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    REQUIRE(r.loops[0].size() == 1);
    CHECK(r.loops[0][0].pts.size() == 4);
    CHECK(r.loops[0][0].is_outer);
    CHECK_THAT(r.loops[0][0].length, WithinRel(160., 1e-6));
    CHECK_THAT(r.area[0], WithinRel(1600., 1e-6));
    CHECK(r.component_ok(0));
}

TEST_CASE("Paint split region: a sphere cap painted by a sphere cursor gives one closed loop on the surface", "[PaintSplit]")
{
    const double         R  = 20.;
    indexed_triangle_set sp = its_make_sphere(R, 2. * PS_PI / 40.);
    TriangleMesh         tm(sp);
    TriangleSelector     sel(tm);
    // A sphere cursor at the +Z pole, radius 9: sub-facet paint, flooded from the facet under the cursor.
    const Vec3f centre(0.f, 0.f, float(R));
    int         start = 0;
    float       best  = std::numeric_limits<float>::max();
    for (size_t i = 0; i < sp.indices.size(); ++i) {
        const Vec3i32& t = sp.indices[i];
        const float    d = ((sp.vertices[t[0]] + sp.vertices[t[1]] + sp.vertices[t[2]]) / 3.f - centre).norm();
        if (d < best) { best = d; start = int(i); }
    }
    sel.select_patch(start,
                     std::make_unique<TriangleSelector::Sphere>(centre, Vec3f(0.f, 0.f, float(3. * R)), 9.f, Transform3d::Identity(),
                                                                TriangleSelector::ClippingPlane()),
                     EnforcerBlockerType::ENFORCER, Transform3d::Identity(), true);
    const PaintSplitRegion r = paint_split_region(sp, sel.serialize());
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    REQUIRE(r.loops[0].size() == 1);
    const PaintSplitLoop& loop = r.loops[0][0];
    REQUIRE(loop.pts.size() > 8);
    // Closed: the chain came back to its start, so the length is the sum of every segment including the last.
    double len = 0.;
    for (size_t i = 0; i < loop.pts.size(); ++i)
        len += (loop.pts[(i + 1) % loop.pts.size()].pos - loop.pts[i].pos).norm();
    CHECK_THAT(loop.length, WithinRel(len, 1e-6));
    // Every sample lies on the (tessellated) sphere's surface: within its chord sag of radius R.
    const AABBMesh aabb(sp);
    for (const DrawCutSample& s : loop.pts)
        CHECK(aabb.squared_distance(s.pos) < 1e-8);
}

TEST_CASE("Paint split region: bands are cut, small holes are filled at 10 % and kept at 0 %", "[PaintSplit]")
{
    const double               R  = 20.;
    const indexed_triangle_set sp = its_make_sphere(R, 2. * PS_PI / 60.);

    SECTION("a band round the equator") {
        const auto mask = ps_mask_where(sp, [](int, const Vec3d& g) { return std::abs(g.z()) < 4.; });
        const PaintSplitRegion r = paint_split_region(sp, mask);
        REQUIRE(r.error == PaintSplitError::None);
        REQUIRE(r.num_components() == 1);
        CHECK(r.loops[0].size() == 2);
        // Owner 2026-11-25 (D7 reversed): a band is cut as two cuts, each facing into the band.
        CHECK(r.component_ok(0));
        for (int l = 0; l < 2; ++l) {
            const PaintSplitPlane pl = paint_split_fit_loop_plane(r, 0, l);
            REQUIRE(pl.valid);
            CHECK(std::abs(pl.normal.z()) > 0.99);
            // Pointing at the band: from z = +-4 towards z = 0.
            CHECK(pl.normal.z() * pl.point.z() < 0.);
        }
    }
    // Everything above z = -10, except two small unpainted islands round the +Z and +X directions.
    auto island = [&](const Vec3d& g) {
        const Vec3d d = g.normalized();
        return d.dot(Vec3d::UnitZ()) > std::cos(15. * PS_PI / 180.) || d.dot(Vec3d::UnitX()) > std::cos(15. * PS_PI / 180.);
    };
    const auto mask = ps_mask_where(sp, [&](int, const Vec3d& g) { return g.z() > -10. && !island(g); });
    SECTION("two islands, filled at 10 %") {
        const PaintSplitRegion r = paint_split_region(sp, mask);
        REQUIRE(r.error == PaintSplitError::None);
        REQUIRE(r.num_components() == 1);
        CHECK(r.holes_filled[0] == 2);
        CHECK(r.loops[0].size() == 1);
        CHECK(r.component_ok(0));
    }
    SECTION("two islands, kept at 0 %: three loops, cut as three cuts") {
        PaintSplitRegionParams p;
        p.fill_holes_pct = 0.;
        const PaintSplitRegion r = paint_split_region(sp, mask, p);
        REQUIRE(r.error == PaintSplitError::None);
        CHECK(r.holes_filled[0] == 0);
        CHECK(r.loops[0].size() == 3);
        CHECK(r.component_ok(0));
    }
}

TEST_CASE("Paint split region: two cells touching at one vertex are two components", "[PaintSplit]")
{
    const indexed_triangle_set cube = ps_grid_cube(40., 4);
    // On the top face (z = 20) the 10 mm cells [0,10]x[0,10] and [-10,0]x[-10,0] meet at the origin only.
    const auto mask = ps_mask_where(cube, [](int, const Vec3d& g) {
        return g.z() > 19.9 && ((g.x() > 0. && g.x() < 10. && g.y() > 0. && g.y() < 10.) ||
                                (g.x() < 0. && g.x() > -10. && g.y() < 0. && g.y() > -10.));
    });
    const PaintSplitRegion r = paint_split_region(cube, mask);
    REQUIRE(r.error == PaintSplitError::None);
    CHECK(r.num_components() == 2);
    CHECK_THAT(r.area[0], WithinRel(100., 1e-6));
    CHECK_THAT(r.area[1], WithinRel(100., 1e-6));
}

// ------------------------------------------------------------------------------------------- 6 plane fit

TEST_CASE("Paint split plane: a cap tilted by 10 degrees fits within 1 degree", "[PaintSplit]")
{
    const indexed_triangle_set sp = its_make_sphere(20., 2. * PS_PI / 60.);
    const Vec3d nt(std::sin(10. * PS_PI / 180.), 0., std::cos(10. * PS_PI / 180.));
    const auto  mask = ps_mask_where(sp, [&](int, const Vec3d& g) { return g.dot(nt) > 10.; });
    const PaintSplitRegion r = paint_split_region(sp, mask);
    REQUIRE(r.component_ok(0));
    const PaintSplitPlane pl = paint_split_fit_plane(r, 0);
    REQUIRE(pl.valid);
    CHECK(std::acos(std::clamp(pl.normal.dot(nt), -1., 1.)) * 180. / PS_PI < 1.);
    CHECK_THAT(pl.normal.dot(pl.point), WithinAbs(10., 1.));
    CHECK_FALSE(pl.far_from_boundary);
    CHECK_THAT(pl.u.cross(pl.v).dot(pl.normal), WithinAbs(1., 1e-9));

    SECTION("offset, snap and tilt") {
        PaintSplitPlaneParams p;
        p.offset      = 2.;
        p.snap_to_bed = true;
        const PaintSplitPlane s = paint_split_fit_plane(r, 0, p);
        CHECK_THAT(s.normal.z(), WithinAbs(1., 1e-12));
        CHECK_THAT((s.point - pl.point).norm(), WithinAbs(2., 1e-9));
        p.tilt_u_deg = 20.;
        const PaintSplitPlane t = paint_split_fit_plane(r, 0, p);
        CHECK_THAT(std::acos(std::clamp(t.normal.z(), -1., 1.)) * 180. / PS_PI, WithinAbs(20., 1e-6));
    }
}

// ------------------------------------------------------------------------------------------- 7 neckline

TEST_CASE("Paint split: the neckline cut takes the head and leaves the arms on the body", "[PaintSplit]")
{
    const indexed_triangle_set fig  = ps_figure();
    const auto                 mask = ps_mask_sphere(fig, PS_HEAD_C, PS_HEAD_R);
    const PaintSplitRegion     r    = paint_split_region(fig, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    REQUIRE(r.component_ok(0));

    const PaintSplitPlane pl = paint_split_fit_plane(r, 0);
    REQUIRE(pl.valid);
    CHECK(pl.normal.z() > 0.999);
    // The sphere meets the neck at z = 30 - sqrt(144 - 25) = 19.09.
    CHECK_THAT(pl.point.z(), WithinAbs(30. - std::sqrt(119.), 0.3));

    const indexed_triangle_set cutter = paint_split_half_space(pl, ps_bbox(fig));
    const PaintSplitPieces     p      = paint_split_assign(fig, r, 0, cutter, true);
    REQUIRE(p.ok());
    ps_log_rejoin("figure, arms", p.rejoin);

    // The piece is the head: nothing of the arms (|x| >= 18) went with it.
    const BoundingBoxf3 pb = ps_bbox(p.piece);
    CHECK(pb.max.x() < 12.5);
    CHECK(pb.min.x() > -12.5);
    CHECK(pb.min.z() > 18.5);
    CHECK(p.returned_components == 2); // the two arm tops above the neck line came back
    CHECK(p.rejoin.piece_cut_area > 70.);  // the provenance survives: the neck section (pi 25)
    CHECK(its_num_open_edges(p.piece) == 0);
    CHECK(its_num_open_edges(p.body) == 0);
    CHECK(its_number_of_patches(p.piece) == 1);
    CHECK(its_number_of_patches(p.body) == 1);
    CHECK(p.loose.empty());
    // Volume conservation, relative 1e-6.
    CHECK_THAT(p.piece_volume + p.body_volume, WithinRel(p.source_volume, 1e-6));
    CHECK_FALSE(ps_has_warning(p, PaintSplitWarning::VolumeMismatch));
    // The arms are whole: the body's top is the arms' top at z = 25.
    CHECK_THAT(ps_bbox(p.body).max.z(), WithinAbs(25., 1e-3));
}

TEST_CASE("Paint split: ears crossing the plane stay on the body", "[PaintSplit]")
{
    // A head with two ears sticking forward (+X) above its face; the face cap x > 7 is selected. The ears
    // leave the sphere at x ~ 3, so the plane x ~ 7 cuts their tips off as separate components.
    const indexed_triangle_set head = ps_union({ its_make_sphere(10., 2. * PS_PI / 48.), ps_cylinder_x(1.5, -2., 16., 6.5, 7.),
                                                 ps_cylinder_x(1.5, -2., 16., -6.5, 7.) });
    const auto mask = ps_mask_sphere(head, Vec3d::Zero(), 10., [](const Vec3d& g) { return g.x() > 7.; });
    const PaintSplitRegion r = paint_split_region(head, mask);
    REQUIRE(r.component_ok(0));
    const PaintSplitPlane pl = paint_split_fit_plane(r, 0);
    REQUIRE(pl.valid);
    CHECK(pl.normal.x() > 0.99);

    const PaintSplitPieces p = paint_split_assign(head, r, 0, paint_split_half_space(pl, ps_bbox(head)), true);
    REQUIRE(p.ok());
    ps_log_rejoin("head, ears", p.rejoin);
    CHECK(p.returned_components == 2);
    // The face piece has no ear in it: the ears are at |y| = 6.5 +- 1.5, z = 7 +- 1.5.
    const BoundingBoxf3 pb = ps_bbox(p.piece);
    CHECK(pb.max.z() < 7.5);
    CHECK(pb.max.x() < 10.01);
    // The ears are whole on the body, and the body is one piece again.
    CHECK_THAT(ps_bbox(p.body).max.x(), WithinAbs(16., 1e-3));
    CHECK(its_number_of_patches(p.body) == 1);
    CHECK(its_num_open_edges(p.body) == 0);
    CHECK_THAT(p.piece_volume + p.body_volume, WithinRel(p.source_volume, 1e-6));
}

// ------------------------------------------------------------------------------------------- 10, 10b, 10c

TEST_CASE("Paint split keep-connected: a box crossing a separate blob gives the blob back", "[PaintSplit]")
{
    const indexed_triangle_set mesh = ps_union({ its_make_sphere(10., 2. * PS_PI / 48.), ps_moved(its_make_sphere(4., 2. * PS_PI / 32.), Vec3d(16., 0., 0.)) });
    const auto mask = ps_mask_sphere(mesh, Vec3d::Zero(), 10., [](const Vec3d& g) { return g.x() > 6.; });
    const PaintSplitRegion r = paint_split_region(mesh, mask);
    REQUIRE(r.component_ok(0));
    // A hand-built prism along X from x = 5 to x = 16: it takes the face cap and half of the blob.
    const indexed_triangle_set box = ps_moved(its_make_cube(11., 16., 16.), Vec3d(5., -8., -8.));
    const PaintSplitPieces     p   = paint_split_assign(mesh, r, 0, box, true);
    REQUIRE(p.ok());
    ps_log_rejoin("sphere, separate blob", p.rejoin);
    CHECK(p.returned_components == 1);
    CHECK(ps_has_warning(p, PaintSplitWarning::ComponentsReturned));
    CHECK(ps_bbox(p.piece).max.x() < 10.01);
    // The body is the head's rest and the WHOLE blob (x up to 20).
    CHECK(its_number_of_patches(p.body) == 2);
    CHECK_THAT(ps_bbox(p.body).max.x(), WithinAbs(20., 1e-2));
    CHECK_THAT(p.piece_volume + p.body_volume, WithinRel(p.source_volume, 1e-6));

    SECTION("a cutter that misses the region is refused") {
        const indexed_triangle_set far_box = ps_moved(its_make_cube(4., 4., 4.), Vec3d(-30., 0., 0.));
        CHECK(paint_split_assign(mesh, r, 0, far_box, true).error == PaintSplitError::EmptyPiece);
    }
}

TEST_CASE("Paint split body side: a ponytail hanging below the neck line goes with the head", "[PaintSplit]")
{
    const indexed_triangle_set fig  = ps_figure(true);
    const auto                 mask = ps_mask_sphere(fig, PS_HEAD_C, PS_HEAD_R);
    const PaintSplitRegion     r    = paint_split_region(fig, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 1);
    CHECK(r.holes_filled[0] == 1); // the ponytail's root
    REQUIRE(r.component_ok(0));
    const PaintSplitPlane      pl     = paint_split_fit_plane(r, 0);
    const indexed_triangle_set cutter = paint_split_half_space(pl, ps_bbox(fig));

    SECTION("D18 attach (default)") {
        const PaintSplitPieces p = paint_split_assign(fig, r, 0, cutter, true);
        REQUIRE(p.ok());
        CHECK(p.attached_components == 1);
        CHECK(ps_has_warning(p, PaintSplitWarning::PiecesAttached));
        CHECK(p.loose.empty());
        CHECK_THAT(ps_bbox(p.piece).min.z(), WithinAbs(12., 1e-3)); // the ponytail's end
        CHECK(its_number_of_patches(p.body) == 1);
        CHECK(its_number_of_patches(p.piece) == 1);
        CHECK_THAT(p.piece_volume + p.body_volume, WithinRel(p.source_volume, 1e-6));
    }
    SECTION("D18 loose") {
        PaintSplitAssignParams ap;
        ap.loose_mode = PaintSplitLooseMode::Loose;
        const PaintSplitPieces p = paint_split_assign(fig, r, 0, cutter, true, ap);
        REQUIRE(p.ok());
        CHECK(p.attached_components == 0);
        REQUIRE(p.loose.size() == 1);
        CHECK(ps_has_warning(p, PaintSplitWarning::LoosePieces));
        CHECK(ps_bbox(p.piece).min.z() > 18.5);
        CHECK(its_number_of_patches(p.body) == 1);
        CHECK_THAT(p.piece_volume + p.body_volume + p.loose_volume, WithinRel(p.source_volume, 1e-6));
    }
}

TEST_CASE("Paint split kerf: the slot is cut at the neck only, the returned arms keep their volume", "[PaintSplit]")
{
    const indexed_triangle_set fig  = ps_figure();
    const PaintSplitRegion     r    = paint_split_region(fig, ps_mask_sphere(fig, PS_HEAD_C, PS_HEAD_R));
    REQUIRE(r.component_ok(0));
    const PaintSplitPlane      pl     = paint_split_fit_plane(r, 0);
    const indexed_triangle_set cutter = paint_split_half_space(pl, ps_bbox(fig));
    const PaintSplitPieces     plain  = paint_split_assign(fig, r, 0, cutter, true);
    REQUIRE(plain.ok());

    const double               kerf = 0.4;
    const indexed_triangle_set slab = paint_split_slab(pl, ps_bbox(fig), kerf);
    PaintSplitAssignParams     ap;
    ap.kerf_solid = &slab;
    ap.kerf       = kerf;
    const PaintSplitPieces k = paint_split_assign(fig, r, 0, cutter, true, ap);
    REQUIRE(k.ok());
    // Each side loses the neck section times half the kerf, and nothing more: an arm slotted as well would
    // take another 2 x pi 9 x 0.2 = 11.3 mm^3 from the body.
    const double neck_loss = plain.rejoin.piece_cut_area * 0.5 * kerf;
    CHECK_THAT(plain.body_volume - k.body_volume, WithinAbs(neck_loss, 0.1 * neck_loss));
    // The head widens just above the neck line (the sphere's section there is wider than the neck's), so its
    // loss is a little more than the neck section's.
    CHECK(plain.piece_volume - k.piece_volume > 0.9 * neck_loss);
    CHECK(plain.piece_volume - k.piece_volume < 1.4 * neck_loss);
    CHECK(its_number_of_patches(k.body) == 1);
    CHECK(its_num_open_edges(k.body) == 0);
    CHECK_THAT(ps_bbox(k.body).max.z(), WithinAbs(25., 1e-3));
}

// ------------------------------------------------------------------------------------------- 14 refusals

TEST_CASE("Paint split refusals: unrepairable mesh, empty mask, bad component; an open mesh is repaired", "[PaintSplit]")
{
    indexed_triangle_set cube = its_make_cube(20., 20., 20.);
    const auto           mask = ps_mask_where(cube, [](int i, const Vec3d&) { return i < 2; });

    SECTION("open mesh: repaired, not refused (owner 2026-11-25)") {
        indexed_triangle_set open = cube;
        open.indices.pop_back();
        const PaintSplitRegion r = paint_split_region(open, mask);
        CHECK(r.error == PaintSplitError::None);
        CHECK(r.repaired);
        CHECK(r.repair.holes_filled == 1);
        CHECK(r.repair.faces_added == 1);
    }
    SECTION("an edge used by three faces cannot be repaired") {
        indexed_triangle_set bad = cube;
        bad.indices.push_back(bad.indices.front());
        CHECK(paint_split_region(bad, mask).error == PaintSplitError::RepairFailed);
        CHECK(paint_split_assign(bad, paint_split_region(cube, mask), 0, cube, true).error == PaintSplitError::RepairFailed);
    }
    SECTION("empty mask") {
        CHECK(paint_split_region(cube, TriangleSelector::TriangleSplittingData()).error == PaintSplitError::EmptyMask);
    }
    SECTION("bad component") {
        const PaintSplitRegion r = paint_split_region(cube, mask);
        REQUIRE(r.error == PaintSplitError::None);
        CHECK(paint_split_assign(cube, r, 5, cube, true).error == PaintSplitError::BadComponent);
    }
    SECTION("every message is non-empty") {
        for (PaintSplitError e : { PaintSplitError::OpenMesh, PaintSplitError::NonManifold, PaintSplitError::EmptyMask,
                                   PaintSplitError::NoBoundary, PaintSplitError::Band, PaintSplitError::MultiLoop,
                                   PaintSplitError::BadComponent, PaintSplitError::BooleanFailed, PaintSplitError::EmptyPiece,
                                   PaintSplitError::EmptyBody, PaintSplitError::RepairFailed })
            CHECK(std::string(paint_split_error_message(e)).size() > 10);
    }
}

// ------------------------------------------------------------------------------------------- 11 picking

TEST_CASE("Paint split picking: pick colour takes every island, pick segment one", "[PaintSplit]")
{
    const indexed_triangle_set sp = its_make_sphere(20., 2. * PS_PI / 48.);
    const TriangleMesh         tm(sp);
    TriangleSelector           paint(tm);
    const double               c20 = std::cos(20. * PS_PI / 180.);
    double                     area_px = 0., area_mx = 0.;
    int                        seed_px = -1;
    for (int i = 0; i < int(sp.indices.size()); ++i) {
        const Vec3i32& t = sp.indices[i];
        const Vec3d    d = ((sp.vertices[t[0]] + sp.vertices[t[1]] + sp.vertices[t[2]]).cast<double>() / 3.).normalized();
        if (d.x() > c20) {
            paint.set_facet(i, EnforcerBlockerType::Extruder2);
            area_px += ps_facet_area(sp, i);
            if (seed_px < 0) seed_px = i;
        } else if (d.x() < -c20) {
            paint.set_facet(i, EnforcerBlockerType::Extruder2);
            area_mx += ps_facet_area(sp, i);
        } else if (d.z() > c20)
            paint.set_facet(i, EnforcerBlockerType::Extruder3);
        else
            paint.set_facet(i, EnforcerBlockerType::Extruder1);
    }
    const auto data = paint.serialize();
    REQUIRE(seed_px >= 0);

    const auto colour = paint_split_mask_from_paint(tm, data, EnforcerBlockerType::Extruder2);
    CHECK_THAT(paint_split_mask_area(tm, colour), WithinRel(area_px + area_mx, 1e-6));
    const PaintSplitRegion rc = paint_split_region(sp, colour);
    REQUIRE(rc.error == PaintSplitError::None);
    CHECK(rc.num_components() == 2); // one piece per island (D8)

    const auto segment = paint_split_mask_from_paint(tm, data, EnforcerBlockerType::Extruder2, seed_px);
    CHECK_THAT(paint_split_mask_area(tm, segment), WithinRel(area_px, 1e-6));
    const PaintSplitRegion rs = paint_split_region(sp, segment);
    REQUIRE(rs.error == PaintSplitError::None);
    CHECK(rs.num_components() == 1);

    // What the gizmo does on a click: the state under the hit, then the segment from the hit itself.
    const Vec3i32& t   = sp.indices[seed_px];
    const Vec3f    hit = (sp.vertices[t[0]] + sp.vertices[t[1]] + sp.vertices[t[2]]) / 3.f;
    CHECK(paint_split_state_at(tm, data, seed_px, hit) == EnforcerBlockerType::Extruder2);
    const auto from_hit = paint_split_mask_from_paint(tm, data, EnforcerBlockerType::Extruder2, seed_px, &hit);
    CHECK_THAT(paint_split_mask_area(tm, from_hit), WithinRel(area_px, 1e-6));
    // The unpainted state is pickable too (state NONE: here nothing is unpainted).
    CHECK(paint_split_mask_area(tm, paint_split_mask_from_paint(tm, data, EnforcerBlockerType::NONE)) < 1e-9);
}

// ------------------------------------------------------------------------------------------- 12 Cut path

namespace {

double ps_painted_area(const ModelObject* o, EnforcerBlockerType state)
{
    double a = 0.;
    for (const ModelVolume* v : o->volumes) {
        if (!v->is_model_part())
            continue;
        const indexed_triangle_set its = v->mmu_segmentation_facets.get_facets(*v, state);
        for (int i = 0; i < int(its.indices.size()); ++i)
            a += ps_facet_area(its, i);
    }
    return a;
}

double ps_volume_of(const ModelObject* o)
{
    double v = 0.;
    for (const ModelVolume* mv : o->volumes)
        if (mv->is_model_part())
            v += double(its_volume(mv->mesh().its)) * std::abs(mv->get_matrix().matrix().block<3, 3>(0, 0).determinant());
    return v;
}

} // namespace

TEST_CASE("Paint split through Cut: pieces, keep as parts and paint on both halves", "[PaintSplit]")
{
    Model        model;
    ModelObject* mo = model.add_object();
    mo->name        = "cube";
    indexed_triangle_set cube = its_make_cube(40., 40., 40.);
    for (Vec3f& v : cube.vertices) v -= Vec3f(20.f, 20.f, 20.f);
    ModelVolume* vol = mo->add_volume(TriangleMesh(cube));
    mo->add_instance();
    // Colour 2 on +X, colour 3 on the top.
    {
        TriangleSelector sel(vol->mesh());
        for (int i = 0; i < int(vol->mesh().its.indices.size()); ++i) {
            const Vec3f n = its_face_normal(vol->mesh().its, i);
            if (n.x() > 0.9f) sel.set_facet(i, EnforcerBlockerType::Extruder2);
            else if (n.z() > 0.9f) sel.set_facet(i, EnforcerBlockerType::Extruder3);
        }
        vol->mmu_segmentation_facets.set_data(sel.serialize());
    }
    const int                      which = GENERATE(0, 1);
    const Geometry::Transformation inst  = which == 0 ? Geometry::Transformation() :
        Geometry::Transformation(Geometry::assemble_transform(Vec3d(5., 7., 20.), Vec3d(0., 0., 30. * PS_PI / 180.), Vec3d(1.5, 1.5, 1.5)));
    CAPTURE(which);
    mo->instances.front()->set_transformation(inst);

    // The mask: the top face. A flat patch: the plane is pushed 10 mm (scaled) into the cube.
    const auto mask = ps_mask_where(vol->mesh().its, [&](int i, const Vec3d&) { return its_face_normal(vol->mesh().its, i).z() > 0.9f; });
    PaintSplitRegion r = paint_split_region(vol->mesh().its, mask);
    REQUIRE(r.component_ok(0));
    const Transform3d to_cut = mo->instances.front()->get_transformation().get_matrix_no_offset() * vol->get_matrix();
    paint_split_transform(r, to_cut);
    const double          scale = inst.get_scaling_factor().x();
    PaintSplitPlaneParams pp;
    pp.offset = -10. * scale;
    const PaintSplitPlane pl = paint_split_fit_plane(r, 0, pp);
    REQUIRE(pl.valid);
    CHECK(pl.normal.z() > 0.999);
    TriangleMesh in_cut(vol->mesh());
    in_cut.transform(to_cut, true);
    const indexed_triangle_set cutter = paint_split_half_space(pl, in_cut.bounding_box());

    PaintSplitKeep keep;
    keep.mask_volume_idx = 0;
    keep.region          = &r;
    keep.component       = 0;
    const ModelObjectCutAttributes base = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
                                          ModelObjectCutAttribute::KeepPaint;

    SECTION("new object") {
        Cut              cut(mo, 0, Transform3d::Identity(), base);
        PaintSplitReport rep;
        const ModelObjectPtrs& res = cut.perform_with_cutter_solid(cutter, true, keep, &rep);
        REQUIRE(rep.error == PaintSplitError::None);
        REQUIRE(res.size() == 2);
        const double vp = ps_volume_of(res[0]), vb = ps_volume_of(res[1]);
        CHECK_THAT(vp / (vp + vb), WithinRel(0.25, 1e-3));
        // Paint on both halves (spatial remap): the +X face splits 1 : 3, the top stays on the piece.
        const double s2 = scale * scale;
        CHECK_THAT(ps_painted_area(res[0], EnforcerBlockerType::Extruder2), WithinRel(400. * s2, 0.03));
        CHECK_THAT(ps_painted_area(res[1], EnforcerBlockerType::Extruder2), WithinRel(1200. * s2, 0.03));
        CHECK_THAT(ps_painted_area(res[0], EnforcerBlockerType::Extruder3), WithinRel(1600. * s2, 0.03));
        CHECK(ps_painted_area(res[1], EnforcerBlockerType::Extruder3) < 1.);
    }
    SECTION("keep as parts") {
        Cut              cut(mo, 0, Transform3d::Identity(), base | ModelObjectCutAttribute::KeepAsParts);
        PaintSplitReport rep;
        const ModelObjectPtrs& res = cut.perform_with_cutter_solid(cutter, true, keep, &rep);
        REQUIRE(rep.error == PaintSplitError::None);
        REQUIRE(res.size() == 1);
        int parts = 0;
        for (const ModelVolume* v : res[0]->volumes)
            parts += v->is_model_part();
        CHECK(parts == 2);
    }
    SECTION("a refused region returns nothing") {
        PaintSplitRegion bad = r;
        bad.comp_error[0]    = PaintSplitError::Band;
        keep.region          = &bad;
        Cut              cut(mo, 0, Transform3d::Identity(), base);
        PaintSplitReport rep;
        CHECK(cut.perform_with_cutter_solid(cutter, true, keep, &rep).empty());
        CHECK(rep.error == PaintSplitError::Band);
    }
}

// ------------------------------------------------------------------------------------------- repair while splitting
// Owner hand test 2026-11-25: an open part used to be refused with "Repair it first", and Repair dropped the
// painting. The split now closes the part itself and the halves take the painting back.

namespace {

struct PsFigureCut
{
    PaintSplitReport report;
    bool             region_repaired{ false };
    double           piece_volume{ 0. }, body_volume{ 0. };
    double           src_area2{ 0. }, src_area3{ 0. };
    double           piece_area2{ 0. }, piece_area3{ 0. }, body_area2{ 0. }, body_area3{ 0. };
    int              open_edges{ 0 };
    size_t           objects{ 0 };
};

// The figure as one part: colour 2 on the head, colour 3 on the neck; the head masked; cut at the neck
// through Cut::perform_with_cutter_solid with KeepPaint, as the gizmo's Apply does.
PsFigureCut ps_cut_figure(const indexed_triangle_set& mesh)
{
    PsFigureCut  out;
    Model        model;
    ModelObject* mo  = model.add_object();
    mo->name         = "figure";
    ModelVolume* vol = mo->add_volume(TriangleMesh(mesh));
    mo->add_instance();
    const indexed_triangle_set& its = vol->mesh().its;
    const Vec3d                 head = PS_HEAD_C - vol->get_offset();
    {
        TriangleSelector sel(vol->mesh());
        for (int i = 0; i < int(its.indices.size()); ++i) {
            const Vec3i32& t = its.indices[i];
            const Vec3d    g = (its.vertices[t[0]] + its.vertices[t[1]] + its.vertices[t[2]]).cast<double>() / 3. + vol->get_offset();
            const Vec3d    n = its_face_normal(its, i).cast<double>();
            const Vec3d    d = g - PS_HEAD_C;
            const double   radial = Vec2d(g.x(), g.y()).norm();
            if (std::abs(d.norm() - PS_HEAD_R) < 0.6 && n.dot(d.normalized()) > 0.97)
                sel.set_facet(i, EnforcerBlockerType::Extruder2);
            else if (std::abs(radial - 5.) < 0.3 && g.z() > 0.5 && g.z() < 18.)
                sel.set_facet(i, EnforcerBlockerType::Extruder3);
        }
        vol->mmu_segmentation_facets.set_data(sel.serialize());
    }
    out.src_area2 = ps_painted_area(mo, EnforcerBlockerType::Extruder2);
    out.src_area3 = ps_painted_area(mo, EnforcerBlockerType::Extruder3);

    PaintSplitRegion r = paint_split_region(its, ps_mask_sphere(its, head, PS_HEAD_R));
    REQUIRE(r.component_ok(0));
    out.region_repaired = r.repaired;
    paint_split_transform(r, mo->instances.front()->get_transformation().get_matrix_no_offset() * vol->get_matrix());
    const PaintSplitPlane pl = paint_split_fit_plane(r, 0);
    REQUIRE(pl.valid);
    const indexed_triangle_set cutter = paint_split_half_space(pl, mo->instance_bounding_box(0, true));

    PaintSplitKeep keep;
    keep.mask_volume_idx = 0;
    keep.region          = &r;
    Cut cut(mo, 0, Transform3d::Identity(),
            ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower | ModelObjectCutAttribute::KeepPaint);
    const ModelObjectPtrs& res = cut.perform_with_cutter_solid(cutter, true, keep, &out.report);
    out.objects                = res.size();
    if (res.size() != 2)
        return out;
    out.piece_volume = ps_volume_of(res[0]);
    out.body_volume  = ps_volume_of(res[1]);
    out.piece_area2  = ps_painted_area(res[0], EnforcerBlockerType::Extruder2);
    out.piece_area3  = ps_painted_area(res[0], EnforcerBlockerType::Extruder3);
    out.body_area2   = ps_painted_area(res[1], EnforcerBlockerType::Extruder2);
    out.body_area3   = ps_painted_area(res[1], EnforcerBlockerType::Extruder3);
    for (const ModelObject* o : res)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part())
                out.open_edges += int(its_num_open_edges(v->mesh().its));
    return out;
}

} // namespace

TEST_CASE("Paint split repair: an open painted figure splits like the closed one and keeps its paint", "[PaintSplit]")
{
    const indexed_triangle_set closed = ps_figure();
    // Holes: one big torso triangle on the +X side, and two small facets at the top of the painted head.
    indexed_triangle_set open = closed;
    {
        std::vector<int> drop;
        int              torso = -1;
        std::vector<std::pair<double, int>> top;
        for (int i = 0; i < int(open.indices.size()); ++i) {
            const Vec3i32& t = open.indices[i];
            const Vec3d    g = (open.vertices[t[0]] + open.vertices[t[1]] + open.vertices[t[2]]).cast<double>() / 3.;
            if (torso < 0 && g.x() > 24.99 && g.z() < -5.)
                torso = i;
            if ((g - PS_HEAD_C).norm() > 11. && g.z() > 40.)
                top.emplace_back(-g.z(), i);
        }
        REQUIRE(torso >= 0);
        REQUIRE(top.size() >= 3);
        std::sort(top.begin(), top.end());
        drop = { torso, top[0].second, top[2].second };
        std::sort(drop.begin(), drop.end());
        for (auto it = drop.rbegin(); it != drop.rend(); ++it)
            open.indices.erase(open.indices.begin() + *it);
    }
    REQUIRE(its_num_open_edges(open) > 0);

    const PsFigureCut c = ps_cut_figure(closed);
    const PsFigureCut o = ps_cut_figure(open);
    REQUIRE(c.report.error == PaintSplitError::None);
    REQUIRE(o.report.error == PaintSplitError::None);
    CHECK_FALSE(c.region_repaired);
    CHECK(o.region_repaired);
    CHECK(std::find(o.report.warnings.begin(), o.report.warnings.end(), PaintSplitWarning::Repaired) != o.report.warnings.end());
    REQUIRE(o.objects == 2);

    // Watertight pieces.
    CHECK(o.open_edges == 0);
    // The same split as the closed part: the holes were patched flat (the torso one exactly), so the volumes
    // agree to within the two small facets at the top of the head.
    CHECK_THAT(o.piece_volume, WithinRel(c.piece_volume, 0.01));
    CHECK_THAT(o.body_volume, WithinRel(c.body_volume, 0.01));

    // The paint survives on the right pieces: the head colour on the head, the neck colour on the body.
    INFO("open: head colour " << o.piece_area2 << " / " << o.src_area2 << " on the piece, " << o.body_area2 << " on the body; neck colour "
                              << o.body_area3 << " / " << o.src_area3 << " on the body, " << o.piece_area3 << " on the piece");
    REQUIRE(o.src_area2 > 100.);
    REQUIRE(o.src_area3 > 100.);
    CHECK(o.piece_area2 > 0.95 * o.src_area2);
    CHECK(o.body_area3 > 0.95 * o.src_area3);
    CHECK(o.body_area2 < 0.05 * o.src_area2);
    CHECK(o.piece_area3 < 0.05 * o.src_area3);
    WARN("Paint kept through repair + split (open figure): head colour " << 100. * o.piece_area2 / o.src_area2 << " %, neck colour "
                                                                         << 100. * o.body_area3 / o.src_area3 << " %");
}

TEST_CASE("Paint split repair: float slivers are welded, not refused", "[PaintSplit]")
{
    // A closed grid cube whose one top vertex is split in two a few float steps apart, as a boolean exported in
    // floats leaves it: the seam's edges no longer pair up.
    indexed_triangle_set cube = ps_grid_cube(40., 4);
    int                  v    = -1;
    for (int i = 0; i < int(cube.vertices.size()); ++i)
        if (std::abs(cube.vertices[i].z() - 20.f) < 1e-4f && std::abs(cube.vertices[i].x()) < 1e-4f && std::abs(cube.vertices[i].y()) < 1e-4f)
            v = i;
    REQUIRE(v >= 0);
    const int v2 = int(cube.vertices.size());
    cube.vertices.push_back(cube.vertices[v] + Vec3f(4e-6f, 0.f, 0.f));
    int moved = 0;
    for (Vec3i32& t : cube.indices) {
        const Vec3f g = (cube.vertices[t[0]] + cube.vertices[t[1]] + cube.vertices[t[2]]) / 3.f;
        for (int k = 0; k < 3; ++k)
            if (t[k] == v && g.x() > 0.f) {
                t[k] = v2;
                ++moved;
            }
    }
    REQUIRE(moved > 0);
    REQUIRE(its_num_open_edges(cube) > 0);

    indexed_triangle_set  fixed;
    PaintSplitRepairStats st;
    REQUIRE(paint_split_repair(cube, fixed, nullptr, st));
    CHECK(st.needed);
    CHECK(st.welded == 1);
    CHECK(st.holes_filled == 0);
    CHECK(its_num_open_edges(fixed) == 0);

    // The whole split goes through: the top face masked, a slab 10 mm deep taken.
    const auto mask = ps_mask_where(cube, [](int, const Vec3d& g) { return g.z() > 19.9; });
    const PaintSplitRegion r = paint_split_region(cube, mask);
    REQUIRE(r.component_ok(0));
    CHECK(r.repaired);
    CHECK_THAT(r.area[0], WithinRel(1600., 1e-6));
    PaintSplitPlaneParams pp;
    pp.offset                = -10.;
    const PaintSplitPlane pl = paint_split_fit_plane(r, 0, pp);
    const PaintSplitPieces p = paint_split_assign(cube, r, 0, paint_split_half_space(pl, ps_bbox(cube)), true);
    REQUIRE(p.ok());
    CHECK(std::find(p.warnings.begin(), p.warnings.end(), PaintSplitWarning::Repaired) != p.warnings.end());
    CHECK_THAT(p.piece_volume, WithinRel(16000., 1e-4));
    CHECK_THAT(p.body_volume, WithinRel(48000., 1e-4));
    CHECK(its_num_open_edges(p.piece) == 0);
    CHECK(its_num_open_edges(p.body) == 0);
}

// ------------------------------------------------------------------------------------------- several loops
// Owner hand test 2026-11-25 (a painted figure: trousers between a belt and the legs, a hat trim with holes):
// D7 reversed. A region with N edges is split off as its own piece with one cut per edge; the rest falls into
// however many connected pieces result.

namespace {

// A closed cylinder of radius r round the Z axis from z0 to z1, with `rings` rings of side facets (so a band
// can be painted on it) and fanned caps. Outward winding.
indexed_triangle_set ps_ring_cylinder(double r, double z0, double z1, int rings, int seg = 48)
{
    indexed_triangle_set its;
    for (int k = 0; k <= rings; ++k) {
        const double z = z0 + (z1 - z0) * double(k) / double(rings);
        for (int i = 0; i < seg; ++i) {
            const double a = 2. * PS_PI * double(i) / double(seg);
            its.vertices.emplace_back(float(r * std::cos(a)), float(r * std::sin(a)), float(z));
        }
    }
    auto V = [seg](int k, int i) { return k * seg + (i % seg); };
    for (int k = 0; k < rings; ++k)
        for (int i = 0; i < seg; ++i) {
            its.indices.emplace_back(V(k, i), V(k, i + 1), V(k + 1, i + 1));
            its.indices.emplace_back(V(k, i), V(k + 1, i + 1), V(k + 1, i));
        }
    const int bottom = int(its.vertices.size());
    its.vertices.emplace_back(0.f, 0.f, float(z0));
    const int top = int(its.vertices.size());
    its.vertices.emplace_back(0.f, 0.f, float(z1));
    for (int i = 0; i < seg; ++i) {
        its.indices.emplace_back(bottom, V(0, i + 1), V(0, i));
        its.indices.emplace_back(top, V(rings, i), V(rings, i + 1));
    }
    return its;
}

double ps_polygon_disc_area(double r, int seg) { return 0.5 * double(seg) * r * r * std::sin(2. * PS_PI / double(seg)); }

double ps_its_area(const indexed_triangle_set& its)
{
    double a = 0.;
    for (int i = 0; i < int(its.indices.size()); ++i)
        a += ps_facet_area(its, i);
    return a;
}

} // namespace

TEST_CASE("Paint split pick: a click takes the connected patch, Ctrl+click adds and removes patches", "[PaintSplit]")
{
    // Colour 2 on two islands (+X and -X), colour 3 on the top, colour 1 elsewhere.
    const indexed_triangle_set sp = its_make_sphere(20., 2. * PS_PI / 48.);
    const TriangleMesh         tm(sp);
    TriangleSelector           paint(tm);
    const double               c20 = std::cos(20. * PS_PI / 180.);
    double                     area_px = 0., area_mx = 0., area_top = 0.;
    int                        seed_px = -1, seed_mx = -1, seed_top = -1;
    for (int i = 0; i < int(sp.indices.size()); ++i) {
        const Vec3i32& t = sp.indices[i];
        const Vec3d    d = ((sp.vertices[t[0]] + sp.vertices[t[1]] + sp.vertices[t[2]]).cast<double>() / 3.).normalized();
        if (d.x() > c20) {
            paint.set_facet(i, EnforcerBlockerType::Extruder2);
            area_px += ps_facet_area(sp, i);
            if (seed_px < 0) seed_px = i;
        } else if (d.x() < -c20) {
            paint.set_facet(i, EnforcerBlockerType::Extruder2);
            area_mx += ps_facet_area(sp, i);
            if (seed_mx < 0) seed_mx = i;
        } else if (d.z() > c20) {
            paint.set_facet(i, EnforcerBlockerType::Extruder3);
            area_top += ps_facet_area(sp, i);
            if (seed_top < 0) seed_top = i;
        } else
            paint.set_facet(i, EnforcerBlockerType::Extruder1);
    }
    REQUIRE(seed_px >= 0);
    REQUIRE(seed_mx >= 0);
    REQUIRE(seed_top >= 0);
    const auto data   = paint.serialize();
    auto       centre = [&](int f) {
        const Vec3i32& t = sp.indices[f];
        return Vec3f((sp.vertices[t[0]] + sp.vertices[t[1]] + sp.vertices[t[2]]) / 3.f);
    };

    // A plain click on colour 2 takes only the patch under it, not the other island of that colour.
    EnforcerBlockerType picked = EnforcerBlockerType::NONE;
    auto mask = paint_split_pick(tm, data, TriangleSelector::TriangleSplittingData(), seed_px, centre(seed_px), false, &picked);
    CHECK(picked == EnforcerBlockerType::Extruder2);
    CHECK_THAT(paint_split_mask_area(tm, mask), WithinRel(area_px, 1e-6));
    REQUIRE(paint_split_region(sp, mask).num_components() == 1);

    // Ctrl+click on the other island adds it.
    mask = paint_split_pick(tm, data, mask, seed_mx, centre(seed_mx), true);
    CHECK_THAT(paint_split_mask_area(tm, mask), WithinRel(area_px + area_mx, 1e-4));
    // Ctrl+click on a different colour adds that patch too (a region of several colours).
    mask = paint_split_pick(tm, data, mask, seed_top, centre(seed_top), true, &picked);
    CHECK(picked == EnforcerBlockerType::Extruder3);
    CHECK_THAT(paint_split_mask_area(tm, mask), WithinRel(area_px + area_mx + area_top, 1e-4));
    // Ctrl+click on a selected patch takes it out again.
    mask = paint_split_pick(tm, data, mask, seed_px, centre(seed_px), true);
    CHECK_THAT(paint_split_mask_area(tm, mask), WithinRel(area_mx + area_top, 1e-4));
    // A plain click replaces the selection.
    mask = paint_split_pick(tm, data, mask, seed_top, centre(seed_top), false);
    CHECK_THAT(paint_split_mask_area(tm, mask), WithinRel(area_top, 1e-6));

    // Combining a brushed (sub-facet) mask keeps its partial facets.
    TriangleSelector brush(tm);
    brush.select_patch(seed_px, std::make_unique<TriangleSelector::Sphere>(centre(seed_px), Vec3f(5.f * centre(seed_px)), 2.f,
                                                                            Transform3d::Identity(), TriangleSelector::ClippingPlane()),
                       EnforcerBlockerType::ENFORCER, Transform3d::Identity(), true, 0.f);
    const auto   brushed = brush.serialize();
    const double ab      = paint_split_mask_area(tm, brushed);
    REQUIRE(ab > 0.);
    const auto both = paint_split_mask_combine(tm, brushed, mask, PaintSplitMaskOp::Union);
    CHECK_THAT(paint_split_mask_area(tm, both), WithinRel(ab + area_top, 0.05));
}

// The owner's painted figure (not committed): run by hand with PAINT_SPLIT_GRINCH=<copy of the 3MF>.
// Every connected patch of every colour with two or more edges is split; the report lists what happened.
TEST_CASE("Paint split loops: owner's painted figure", "[.][PaintSplitGrinch]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    REQUIRE(!model.objects.empty());
    const ModelVolume* mv = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() && (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mv = v;
    REQUIRE(mv != nullptr);
    const TriangleMesh&                           tm    = mv->mesh();
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    WARN("facets " << tm.its.indices.size());
    // One seed per connected patch: walk the leaves of each state, skipping those an earlier patch covered.
    TriangleSelector sel(tm);
    sel.deserialize(paint, true);
    int tried = 0;
    for (size_t s = 0; s < paint.used_states.size() && tried < 40; ++s) {
        if (!paint.used_states[s])
            continue;
        std::vector<int>           src;
        const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
        std::vector<char>          covered(tm.its.indices.size(), 0);
        for (size_t i = 0; i < leaves.indices.size() && tried < 40; ++i) {
            if (src[i] < 0 || covered[size_t(src[i])])
                continue;
            const Vec3i32& t   = leaves.indices[i];
            const Vec3f    hit = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
            const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
            {
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
            }
            const PaintSplitRegion r = paint_split_region(tm.its, mask);
            if (r.error != PaintSplitError::None || r.num_components() != 1)
                continue;
            const size_t edges = r.loops[0].size();
            if (edges < 2 || r.area[0] < 100.)
                continue;
            ++tried;
            if (std::getenv("PAINT_SPLIT_SKIN") != nullptr) {
                // Option A (skin cut): the colour split's shells on the selection alone.
                for (const bool unlimited : { false, true }) {
                    ColorSplitDepths dd;
                    dd.D = 3.; dd.ws = 0.9; dd.cap_top = 0.6; dd.cap_bottom = 0.6; dd.layer_height = 0.2; dd.unlimited = unlimited;
                    try {
                        const auto t0 = std::chrono::steady_clock::now();
                        const ColorSplitResult cs = split_volume_by_paint(tm.its, mask, dd, ColorSplitParams(), [](int) { return true; });
                        const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                        double vp = 0.;
                        for (const auto& [fil, m] : cs.pieces)
                            vp += its_volume(m);
                        if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0 && !cs.pieces.empty()) {
                            static int skin_no = 0;
                            std::ofstream f(std::string(dump) + "/skin" + std::to_string(++skin_no) + (unlimited ? "u" : "3") + ".txt");
                            for (const auto& [fil, m] : cs.pieces)
                                for (const Vec3i32& t : m.indices) {
                                    f << "S";
                                    for (int k = 0; k < 3; ++k)
                                        f << " " << m.vertices[t[k]].x() << " " << m.vertices[t[k]].y() << " " << m.vertices[t[k]].z();
                                    f << std::endl;
                                }
                        }
                        WARN("  skin " << (unlimited ? "unlimited" : "3 mm") << ": piece " << vp << " mm3, body " << its_volume(cs.body) << " mm3, "
                                       << cs.pieces.size() << " piece mesh(es), " << secs << " s, " << cs.warnings.size() << " warning(s)");
                    } catch (const std::exception& e) {
                        WARN("  skin failed: " << e.what());
                    }
                }
            }
            WARN("state " << s << ": " << edges << " edges, " << r.holes_filled[0] << " holes filled, area " << r.area[0] << " mm2");
            // What Apply does: the nearest-skin split.
            {
                const auto             t0 = std::chrono::steady_clock::now();
                const PaintSplitPieces n  = paint_split_assign_nearest(tm.its, r, 0, PaintSplitSkinParams());
                const double           secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                WARN("  NEAREST: " << (n.ok() ? "ok" : paint_split_error_message(n.error)) << ", piece " << n.piece_volume << " mm3, body "
                                   << n.body_volume << " mm3, " << n.loose.size() << " loose (" << n.loose_volume << " mm3), " << secs << " s");
                CHECK(n.ok());
                if (const char* dump = std::getenv("PAINT_SPLIT_DUMP"); dump != nullptr && *dump != 0 && n.ok()) {
                    static int near_no = 0;
                    std::ofstream f(std::string(dump) + "/near" + std::to_string(++near_no) + ".txt");
                    for (const Vec3i32& t : n.piece.indices) {
                        f << "S";
                        for (int k = 0; k < 3; ++k)
                            f << " " << n.piece.vertices[t[k]].x() << " " << n.piece.vertices[t[k]].y() << " " << n.piece.vertices[t[k]].z();
                        f << std::endl;
                    }
                }
            }
        }
    }
    CHECK(tried > 0);
}

TEST_CASE("Paint split nearest skin: a band round a cylinder comes off along its paint lines", "[PaintSplit]")
{
    const double               R   = 10.;
    const indexed_triangle_set cyl = ps_ring_cylinder(R, 0., 40., 40, 48);
    auto in_band = [](const Vec3d& g) {
        const double th = std::atan2(g.y(), g.x());
        return std::hypot(g.x(), g.y()) > 5. && g.z() > 16. + 2. * std::sin(3. * th) && g.z() < 24.;
    };
    const auto             mask = ps_mask_where(cyl, [&](int, const Vec3d& g) { return in_band(g); });
    const PaintSplitRegion r    = paint_split_region(cyl, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.loops[0].size() == 2);
    PaintSplitSkinParams sp;
    sp.voxel = 0.4;
    const PaintSplitPieces p = paint_split_assign_nearest(cyl, r, 0, sp);
    REQUIRE(p.ok());
    CHECK(p.loose.size() == 1); // the band and the two ends
    CHECK_THAT(p.piece_volume + p.body_volume + p.loose_volume, WithinRel(p.source_volume, 1e-6));
    const AABBMesh piece(p.piece);
    double sel_on = 0., sel_all = 0., unsel_on = 0.;
    for (int i = 0; i < int(cyl.indices.size()); ++i) {
        const Vec3i32& t = cyl.indices[i];
        const Vec3d    g = (cyl.vertices[t[0]] + cyl.vertices[t[1]] + cyl.vertices[t[2]]).cast<double>() / 3.;
        if (std::hypot(g.x(), g.y()) < 5.)
            continue;
        const bool on = piece.squared_distance(g) < 1e-4;
        if (in_band(g)) {
            sel_all += ps_facet_area(cyl, i);
            sel_on += on ? ps_facet_area(cyl, i) : 0.;
        } else if (on)
            unsel_on += ps_facet_area(cyl, i);
    }
    CHECK(sel_on > 0.9 * sel_all);
    CHECK(unsel_on < 0.1 * sel_all);
    // It stays near the band: nothing below z = 10 or above z = 30.
    const BoundingBoxf3 pb = ps_bbox(p.piece);
    CHECK(pb.min.z() > 10.);
    CHECK(pb.max.z() < 30.);
}

TEST_CASE("Paint split nearest skin: holes left in a region stay with the rest", "[PaintSplit]")
{
    const double               R  = 20.;
    const indexed_triangle_set sp = its_make_sphere(R, 2. * PS_PI / 60.);
    auto island = [&](const Vec3d& g) {
        const Vec3d d = g.normalized();
        return d.dot(Vec3d::UnitZ()) > std::cos(15. * PS_PI / 180.) || d.dot(Vec3d::UnitX()) > std::cos(15. * PS_PI / 180.);
    };
    const auto             mask = ps_mask_where(sp, [&](int, const Vec3d& g) { return g.z() > -10. && !island(g); });
    PaintSplitRegionParams rp;
    rp.fill_holes_pct = 0.;
    const PaintSplitRegion r = paint_split_region(sp, mask, rp);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.loops[0].size() == 3);
    PaintSplitSkinParams skin;
    skin.depth = 4.;
    skin.voxel = 0.4;
    const PaintSplitPieces p = paint_split_assign_nearest(sp, r, 0, skin);
    REQUIRE(p.ok());
    CHECK_THAT(p.piece_volume + p.body_volume + p.loose_volume, WithinRel(p.source_volume, 1e-6));
    // A shell about 4 mm deep under the painted skin, open at the two holes.
    const AABBMesh piece(p.piece);
    CHECK(piece.squared_distance(Vec3d(0., 0., R)) > 1.);
    CHECK(piece.squared_distance(Vec3d(R, 0., 0.)) > 1.);
    CHECK(piece.squared_distance(Vec3d(0., R, 0.)) < 0.01);
    CHECK(piece.squared_distance(Vec3d(0., 0., 0.)) > 9.);
    const double shell = 4. / 3. * PS_PI * (R * R * R - (R - 4.) * (R - 4.) * (R - 4.)) * 0.75; // roughly 3/4 of a 4 mm shell
    CHECK(p.piece_volume > 0.5 * shell);
    CHECK(p.piece_volume < 1.3 * shell);
}

TEST_CASE("Paint split nearest skin: a leg fused to a sack comes off without the sack", "[PaintSplit]")
{
    // A leg (cylinder r 5, z 0..40) fused into the side of a "sack" (box x 3..23, z 10..25). The leg's skin is
    // painted; the sack and the leg's foot (bottom cap) are not.
    std::vector<indexed_triangle_set> parts;
    parts.push_back(ps_ring_cylinder(5., 0., 40., 40, 48));
    parts.push_back(ps_moved(ps_grid_cube(20., 20), Vec3d(13., 0., 20.))); // x 3..23, y -10..10, z 10..30
    const indexed_triangle_set mesh = ps_union(parts);
    const auto mask = ps_mask_where(mesh, [&](int i, const Vec3d& g) {
        const double r = std::hypot(g.x(), g.y());
        return std::abs(r - 5.) < 0.3 && g.x() < 3.05 && g.z() > 0.5; // the leg's side, outside the sack
    });
    const PaintSplitRegion r = paint_split_region(mesh, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() >= 1);
    int comp = 0;
    for (int c = 1; c < int(r.num_components()); ++c)
        if (r.area[c] > r.area[comp])
            comp = c;
    PaintSplitSkinParams skin;
    skin.voxel = 0.4;
    const PaintSplitPieces p = paint_split_assign_nearest(mesh, r, comp, skin);
    REQUIRE(p.ok());
    CHECK_THAT(p.piece_volume + p.body_volume + p.loose_volume, WithinRel(p.source_volume, 1e-6));
    // The piece is the leg, plus the bit of the sack's inside that is nearer to the leg's skin than to the sack's
    // own (it ends about halfway): the sack keeps all of its skin and its far side.
    const BoundingBoxf3 pb = ps_bbox(p.piece);
    CHECK(pb.max.x() < 14.);
    CHECK(pb.max.y() < 8.);
    CHECK(pb.min.y() > -8.);
    const AABBMesh piece(p.piece);
    CHECK(piece.squared_distance(Vec3d(20., 0., 20.)) > 16.);
    CHECK(p.body_volume > 0.6 * 20. * 20. * 20.);
    CHECK(p.piece_volume > 0.5 * PS_PI * 25. * 40.);
}

// ------------------------------------------------------------------------------------------- R1: fast, smooth nearest skin
// Design 8 (2026-11-26): the same cut, evaluated coarse to fine with exact roots, refined near the skin, smoothed
// with the seam pinned, and painted by facet provenance.

namespace {

// Every edge of a closed 2-manifold is used by exactly two faces.
void ps_require_closed(const indexed_triangle_set& its)
{
    std::map<uint64_t, int> use;
    for (const Vec3i32& t : its.indices)
        for (int k = 0; k < 3; ++k) {
            int a = t[k], b = t[(k + 1) % 3];
            if (a > b)
                std::swap(a, b);
            ++use[(uint64_t(uint32_t(a)) << 32) | uint32_t(b)];
        }
    int once = 0, many = 0;
    for (const auto& [e, n] : use) {
        once += n == 1;
        many += n > 2;
    }
    CAPTURE(its.indices.size());
    CHECK(once == 0);
    CHECK(many == 0);
}

// The cut face's roughness: the mean angle (degrees) between the normals of neighbouring triangles, by edge length.
double ps_roughness(const indexed_triangle_set& its)
{
    std::map<uint64_t, std::vector<int>> faces;
    for (int f = 0; f < int(its.indices.size()); ++f)
        for (int k = 0; k < 3; ++k) {
            int a = its.indices[f][k], b = its.indices[f][(k + 1) % 3];
            if (a > b)
                std::swap(a, b);
            faces[(uint64_t(uint32_t(a)) << 32) | uint32_t(b)].push_back(f);
        }
    double sum = 0., wsum = 0.;
    for (const auto& [e, fs] : faces) {
        if (fs.size() != 2)
            continue;
        const Vec3d  n0 = its_face_normal(its, fs[0]).cast<double>(), n1 = its_face_normal(its, fs[1]).cast<double>();
        const double l  = (its.vertices[size_t(e >> 32)] - its.vertices[size_t(e & 0xFFFFFFFFu)]).cast<double>().norm();
        if (!std::isfinite(n0.dot(n1)))
            continue;
        sum += l * std::acos(std::clamp(n0.dot(n1), -1., 1.));
        wsum += l;
    }
    return wsum > 0. ? sum / wsum * 180. / PS_PI : 0.;
}

// The piece's seam: its vertices shared by a skin facet and a cut-face facet.
std::vector<Vec3f> ps_seam(const PaintSplitPieces& p)
{
    std::vector<uint8_t> skin(p.piece.vertices.size(), 0), face(p.piece.vertices.size(), 0);
    for (size_t f = 0; f < p.piece.indices.size(); ++f)
        for (int k = 0; k < 3; ++k)
            (p.piece_from_source[f] ? skin : face)[size_t(p.piece.indices[f][k])] = 1;
    std::vector<Vec3f> out;
    for (size_t v = 0; v < skin.size(); ++v)
        if (skin[v] && face[v])
            out.push_back(p.piece.vertices[v]);
    return out;
}

// The piece's seam as segments: the edges shared by a skin facet and a cut-face facet.
std::vector<std::pair<Vec3d, Vec3d>> ps_seam_edges(const PaintSplitPieces& p)
{
    std::map<std::pair<int, int>, int> side; // bit 1 skin, bit 2 cut face
    for (size_t f = 0; f < p.piece.indices.size(); ++f)
        for (int k = 0; k < 3; ++k) {
            int a = p.piece.indices[f][k], b = p.piece.indices[f][(k + 1) % 3];
            if (a > b)
                std::swap(a, b);
            side[{ a, b }] |= p.piece_from_source[f] ? 1 : 2;
        }
    std::vector<std::pair<Vec3d, Vec3d>> out;
    for (const auto& [e, m] : side)
        if (m == 3)
            out.emplace_back(p.piece.vertices[size_t(e.first)].cast<double>(), p.piece.vertices[size_t(e.second)].cast<double>());
    return out;
}

double ps_dist_to_segments(const std::vector<std::pair<Vec3d, Vec3d>>& segs, const Vec3d& q)
{
    double best = std::numeric_limits<double>::max();
    for (const auto& [a, b] : segs) {
        const Vec3d  ab = b - a;
        const double t  = ab.squaredNorm() > 0. ? std::clamp((q - a).dot(ab) / ab.squaredNorm(), 0., 1.) : 0.;
        best            = std::min(best, (a + t * ab - q).norm());
    }
    return best;
}

double ps_dist_to_loops(const PaintSplitRegion& r, const Vec3d& q)
{
    double best = std::numeric_limits<double>::max();
    for (const PaintSplitLoop& loop : r.loops[0])
        for (size_t i = 0; i < loop.pts.size(); ++i) {
            const Vec3d  a = loop.pts[i].pos, b = loop.pts[(i + 1) % loop.pts.size()].pos;
            const Vec3d  ab = b - a;
            const double t  = ab.squaredNorm() > 0. ? std::clamp((q - a).dot(ab) / ab.squaredNorm(), 0., 1.) : 0.;
            best            = std::min(best, (a + t * ab - q).norm());
        }
    return best;
}

// The bits of each split facet of a painting, by facet.
std::map<int, std::vector<bool>> ps_facet_bits(const TriangleSelector::TriangleSplittingData& d)
{
    std::vector<TriangleSelector::TriangleBitStreamMapping> m = d.triangles_to_split;
    std::sort(m.begin(), m.end(), [](const auto& a, const auto& b) { return a.bitstream_start_idx < b.bitstream_start_idx; });
    std::map<int, std::vector<bool>> out;
    for (size_t k = 0; k < m.size(); ++k) {
        const size_t end = k + 1 < m.size() ? size_t(m[k + 1].bitstream_start_idx) : d.bitstream.size();
        out[m[k].triangle_idx].assign(d.bitstream.begin() + m[k].bitstream_start_idx, d.bitstream.begin() + end);
    }
    return out;
}

} // namespace

TEST_CASE("Paint split R1: the sparse field matches the dense one on a sphere's halves", "[PaintSplit][slow]")
{
    // The upper hemisphere is selected: the true cut is the equator plane z = 0.
    const double               R      = 20.;
    const indexed_triangle_set sphere = its_make_sphere(R, 2. * PS_PI / 60.);
    const auto                 mask   = ps_mask_where(sphere, [&](int, const Vec3d& g) { return g.z() > 0.; });
    const PaintSplitRegion     r      = paint_split_region(sphere, mask);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.loops[0].size() == 1);

    PaintSplitSkinParams dense;
    dense.dense = true;
    dense.voxel = 0.4;
    PaintSplitSkinParams sparse;
    sparse.voxel            = 0.4;
    sparse.smoothing        = 0.;
    sparse.allow_complement = false;
    const PaintSplitClaim cd = paint_split_nearest_cutter(sphere, r, 0, dense);
    const PaintSplitClaim cs = paint_split_nearest_cutter(sphere, r, 0, sparse);
    REQUIRE(!cd.mesh.indices.empty());
    REQUIRE(!cs.mesh.indices.empty());
    // The marching tetrahedra give a closed 2-manifold claim, also after the near-skin refinement.
    ps_require_closed(cs.mesh);
    // Coarse to fine: fewer samples than the dense grid at the same voxel, even on this small part whose box is the
    // part itself (the saving grows with the box volume over the surface area).
    WARN("dense " << cd.stats.samples << " samples, " << cd.mesh.indices.size() << " triangles; sparse " << cs.stats.samples
                  << " samples, " << cs.stats.queries << " queries, " << cs.stats.cells << " cells, " << cs.mesh.indices.size()
                  << " triangles, near the skin " << cs.stats.near_skin_voxel << " mm");
    CHECK(cs.stats.samples * 2 < cd.stats.samples);
    CHECK_THAT(cs.stats.near_skin_voxel, WithinAbs(0.05, 1e-9)); // 0.4 mm halved three times

    // The cut face inside the part lies on the equator: exact roots put it there, linear roots on a clamped field less so.
    auto deviation = [&](const indexed_triangle_set& claim) {
        const indexed_triangle_set face = paint_split_claim_cut_surface(sphere, claim);
        double                     worst = 0.;
        for (const Vec3f& v : face.vertices)
            if (std::hypot(v.x(), v.y()) < R - 2.)
                worst = std::max(worst, double(std::abs(v.z())));
        return worst;
    };
    const double dev_d = deviation(cd.mesh), dev_s = deviation(cs.mesh);
    WARN("cut face off the equator: dense " << dev_d << " mm, sparse " << dev_s << " mm");
    CHECK(dev_s < 0.02);
    CHECK(dev_s <= std::max(dev_d, 0.005));

    // The pieces match within voxel tolerance, and both are half the sphere.
    const PaintSplitPieces pd = paint_split_assign_nearest(sphere, r, 0, dense);
    const PaintSplitPieces ps = paint_split_assign_nearest(sphere, r, 0, sparse);
    REQUIRE(pd.ok());
    REQUIRE(ps.ok());
    CHECK_THAT(ps.piece_volume, WithinRel(pd.piece_volume, 0.01));
    CHECK_THAT(ps.piece_volume, WithinRel(0.5 * ps.source_volume, 0.002));
    CHECK_THAT(ps.piece_volume + ps.body_volume + ps.loose_volume, WithinRel(ps.source_volume, 1e-6));

    // The complement (meshed when the selected skin is the larger side) gives the same piece.
    PaintSplitRegion r2 = paint_split_region(sphere, ps_mask_where(sphere, [&](int, const Vec3d& g) { return g.z() > -6.; }));
    REQUIRE(r2.error == PaintSplitError::None);
    PaintSplitSkinParams with = sparse, without = sparse;
    with.allow_complement     = true;
    const PaintSplitPieces pw = paint_split_assign_nearest(sphere, r2, 0, with);
    const PaintSplitPieces po = paint_split_assign_nearest(sphere, r2, 0, without);
    REQUIRE(pw.ok());
    REQUIRE(po.ok());
    CHECK(pw.claim.complement);
    CHECK_FALSE(po.claim.complement);
    CHECK_THAT(pw.piece_volume, WithinRel(po.piece_volume, 0.002));
}

TEST_CASE("Paint split R1: smoothing the cut face leaves the seam on the paint line", "[PaintSplit]")
{
    const double               R   = 10.;
    const indexed_triangle_set cyl = ps_ring_cylinder(R, 0., 40., 40, 48);
    auto in_band = [](const Vec3d& g) {
        const double th = std::atan2(g.y(), g.x());
        return std::hypot(g.x(), g.y()) > 5. && g.z() > 16. + 2. * std::sin(3. * th) && g.z() < 24.;
    };
    const PaintSplitRegion r = paint_split_region(cyl, ps_mask_where(cyl, [&](int, const Vec3d& g) { return in_band(g); }));
    REQUIRE(r.error == PaintSplitError::None);
    PaintSplitSkinParams s0, s1;
    s0.smoothing = 0.;
    s1.smoothing = 1.;
    const PaintSplitPieces p0 = paint_split_assign_nearest(cyl, r, 0, s0);
    const PaintSplitPieces p1 = paint_split_assign_nearest(cyl, r, 0, s1);
    REQUIRE(p0.ok());
    REQUIRE(p1.ok());

    // Smoothing moved the cut face...
    const PaintSplitClaim c0 = paint_split_nearest_cutter(cyl, r, 0, s0);
    const PaintSplitClaim c1 = paint_split_nearest_cutter(cyl, r, 0, s1);
    REQUIRE(c0.mesh.vertices.size() == c1.mesh.vertices.size());
    double moved = 0.;
    for (size_t v = 0; v < c0.mesh.vertices.size(); ++v)
        moved = std::max(moved, double((c0.mesh.vertices[v] - c1.mesh.vertices[v]).norm()));
    WARN("smoothing moved the claim by up to " << moved << " mm; roughness " << ps_roughness(paint_split_claim_cut_surface(cyl, c0.mesh))
                                               << " -> " << ps_roughness(paint_split_claim_cut_surface(cyl, c1.mesh)) << " deg");
    CHECK(moved > 0.01);

    // ... but not the seam: at smoothing 1 it runs where it ran at 0 (the cutter's simplify may drop seam vertices
    // along the line, so each is compared with the other seam's segments).
    const std::vector<Vec3f> seam0 = ps_seam(p0), seam1 = ps_seam(p1);
    REQUIRE(!seam0.empty());
    REQUIRE(!seam1.empty());
    const auto segs0 = ps_seam_edges(p0), segs1 = ps_seam_edges(p1);
    double     worst = 0.;
    for (const Vec3f& v : seam1)
        worst = std::max(worst, ps_dist_to_segments(segs0, v.cast<double>()));
    for (const Vec3f& v : seam0)
        worst = std::max(worst, ps_dist_to_segments(segs1, v.cast<double>()));
    WARN("seam at smoothing 1 off the seam at 0 by up to " << worst << " mm (" << seam0.size() << " / " << seam1.size() << " vertices)");
    // The cutter is simplified by 0.02 mm after smoothing, and since R2 the skin smoothing pins only a 0.15 mm seam
    // band (R1: 0.9 mm), so the seam may move by a few hundredths (0.065 mm measured): within D23's tenth of a mm.
    CHECK(worst < 0.1);
    // And it lies on the paint line.
    double off = 0., sum = 0.;
    for (const Vec3f& v : seam1) {
        const double d = ps_dist_to_loops(r, v.cast<double>());
        off            = std::max(off, d);
        sum += d;
    }
    WARN("seam: " << seam1.size() << " vertices, off the paint line by " << sum / double(seam1.size()) << " mm mean, " << off << " mm worst");
    // On average far inside a tenth of a millimetre. The worst point is one corner of the faceted paint line: 0.07 mm
    // with a 0.2 mm base voxel, 0.17 mm at the 0.6 mm default, whatever the near-skin refinement does. That misses the
    // design's 0.1 mm; snapping the seam to the paint line (D23 b) would remove it.
    CHECK(sum / double(seam1.size()) < 0.03);
    CHECK(off < 0.2);
    CHECK_THAT(p1.piece_volume, WithinRel(p0.piece_volume, 0.02));
}

TEST_CASE("Paint split R1: the pieces' painting is copied facet for facet", "[PaintSplit][slow]")
{
    Model        model;
    ModelObject* mo = model.add_object();
    mo->name        = "ball";
    ModelVolume* vol = mo->add_volume(TriangleMesh(its_make_sphere(20., 2. * PS_PI / 48.)));
    mo->add_instance();
    const indexed_triangle_set& src = vol->mesh().its;
    // Colour 2 on whole facets at +X, colour 3 brushed (split facets) across the equator at -Y.
    {
        TriangleSelector sel(vol->mesh());
        for (int i = 0; i < int(src.indices.size()); ++i) {
            const Vec3i32& t = src.indices[i];
            if ((src.vertices[t[0]] + src.vertices[t[1]] + src.vertices[t[2]]).x() > 3.f * 8.f)
                sel.set_facet(i, EnforcerBlockerType::Extruder2);
        }
        const Vec3f c(0.f, -20.f, 0.f);
        int         seed = -1;
        double      best = 1e9;
        for (int i = 0; i < int(src.indices.size()); ++i) {
            const Vec3i32& t = src.indices[i];
            const double   d = ((src.vertices[t[0]] + src.vertices[t[1]] + src.vertices[t[2]]) / 3.f - c).norm();
            if (d < best)
                best = d, seed = i;
        }
        sel.select_patch(seed, std::make_unique<TriangleSelector::Sphere>(c, Vec3f(0.f, -100.f, 0.f), 4.f, Transform3d::Identity(),
                                                                          TriangleSelector::ClippingPlane()),
                         EnforcerBlockerType::Extruder3, Transform3d::Identity(), true, 0.f);
        vol->mmu_segmentation_facets.set_data(sel.serialize());
    }
    const TriangleSelector::TriangleSplittingData paint = vol->mmu_segmentation_facets.get_data();
    REQUIRE(!paint.triangles_to_split.empty());
    const std::map<int, std::vector<bool>> src_bits = ps_facet_bits(paint);

    PaintSplitRegion r = paint_split_region(src, ps_mask_where(src, [&](int, const Vec3d& g) { return g.z() > 0.; }));
    REQUIRE(r.component_ok(0));
    PaintSplitKeep keep;
    keep.mask_volume_idx = 0;
    keep.region          = &r;
    keep.nearest_skin    = true;
    keep.skin.voxel      = 0.4;
    Cut cut(mo, 0, Transform3d::Identity(),
            ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower | ModelObjectCutAttribute::KeepPaint);
    PaintSplitReport       rep;
    const ModelObjectPtrs& res = cut.perform_with_paint_split_planes(keep, &rep);
    REQUIRE(rep.error == PaintSplitError::None);
    REQUIRE(res.size() == 2);
    CHECK(rep.exact_paint);
    WARN("paint carry: " << rep.paint_copied << " copied, " << rep.paint_resampled << " resampled, " << rep.paint_unpainted
                         << " unpainted; paint " << rep.times.paint << " s");
    CHECK(rep.paint_copied > 0.9 * double(src.indices.size()));

    // Every result facet that is a source facet carries that facet's painting, bit for bit; the cut face is unpainted.
    const AABBMesh tree(src);
    size_t         matched = 0, split_matched = 0, bad = 0, face_painted = 0;
    for (const ModelObject* o : res)
        for (const ModelVolume* v : o->volumes) {
            if (!v->is_model_part())
                continue;
            const TriangleSelector::TriangleSplittingData d    = v->mmu_segmentation_facets.get_data();
            const std::map<int, std::vector<bool>>        bits = ps_facet_bits(d);
            TriangleSelector                              sel(v->mesh());
            sel.deserialize(d, true);
            const indexed_triangle_set& its = v->mesh().its;
            const Transform3d           m   = v->get_matrix();
            for (int f = 0; f < int(its.indices.size()); ++f) {
                Vec3d p[3];
                for (int k = 0; k < 3; ++k)
                    p[k] = m * its.vertices[its.indices[f][k]].cast<double>();
                int          sf = -1;
                Vec3d        cp;
                const double d2 = tree.squared_distance((p[0] + p[1] + p[2]) / 3., sf, cp);
                bool         same = sf >= 0 && d2 < 1e-8;
                for (int k = 0; same && k < 3; ++k)
                    same = (p[k] - src.vertices[src.indices[sf][k]].cast<double>()).norm() < 1e-4;
                if (!same) {
                    // Off the skin: the cut face, left unpainted.
                    if (sf >= 0 && d2 > 1e-4) {
                        const auto it = bits.find(f);
                        face_painted += it != bits.end();
                    }
                    continue;
                }
                ++matched;
                const auto a = src_bits.find(sf), b = bits.find(f);
                if ((a == src_bits.end()) != (b == bits.end()) || (a != src_bits.end() && a->second != b->second))
                    ++bad;
                else if (a != src_bits.end())
                    ++split_matched;
            }
        }
    WARN("matched " << matched << " facets, " << split_matched << " of them painted, " << bad << " differ, " << face_painted
                    << " cut-face facets painted");
    CHECK(matched > 0.9 * double(src.indices.size()));
    CHECK(split_matched > 10);
    CHECK(bad == 0);
    CHECK(face_painted == 0);

    // The spatial remap (exact_paint off) still works and is what the timers compare against.
    keep.exact_paint = false;
    Cut              cut2(mo, 0, Transform3d::Identity(),
                          ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower | ModelObjectCutAttribute::KeepPaint);
    PaintSplitReport rep2;
    REQUIRE(cut2.perform_with_paint_split_planes(keep, &rep2).size() == 2);
    CHECK_FALSE(rep2.exact_paint);
}

namespace {
double ps_roughness_near_skin(const indexed_triangle_set& face, const indexed_triangle_set& part, double band); // R2, below
double ps_roughness_band(const indexed_triangle_set& face, const AABBMesh& tree, double lo, double hi);
} // namespace

// The owner's figure, through the Cut the way PaintSplitJob runs it: every multi-edge patch in turn on the body the
// last cut left, as new objects and as parts. Run by hand with PAINT_SPLIT_GRINCH=<copy of the 3MF>. Knobs (env):
// PAINT_SPLIT_ENGINES dense,sparse; PAINT_SPLIT_MODES objects,parts; PAINT_SPLIT_VOXEL, _SMOOTH, _REFINE, _ROOTS,
// _MAXCELLS for the sparse engine.
TEST_CASE("Paint split R1: owner's figure through the Cut, timed", "[.][PaintSplitGrinchApply]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    auto env_d = [](const char* n, double def) {
        const char* v = std::getenv(n);
        return v != nullptr && *v != 0 ? std::atof(v) : def;
    };
    auto env_s = [](const char* n, const char* def) {
        const char* v = std::getenv(n);
        return std::string(v != nullptr && *v != 0 ? v : def);
    };
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    REQUIRE(!model.objects.empty());
    ModelObject* src_obj = nullptr;
    int          src_vol = -1;
    for (ModelObject* o : model.objects)
        for (size_t i = 0; i < o->volumes.size(); ++i) {
            const ModelVolume* v = o->volumes[i];
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() &&
                (src_vol < 0 || v->mesh().its.indices.size() > src_obj->volumes[size_t(src_vol)]->mesh().its.indices.size()))
                src_obj = o, src_vol = int(i);
        }
    REQUIRE(src_obj != nullptr);
    const ModelVolume*                            mv    = src_obj->volumes[size_t(src_vol)];
    const TriangleMesh&                           tm    = mv->mesh();
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    const Transform3d to_cut = src_obj->instances.front()->get_transformation().get_matrix_no_offset() * mv->get_matrix();
    WARN("facets " << tm.its.indices.size());

    // The regions: every connected patch of every colour with two or more edges (as the loops harness picks them).
    std::vector<PaintSplitRegion> regions;
    std::vector<TriangleSelector::TriangleSplittingData> region_masks;
    {
        TriangleSelector sel(tm);
        sel.deserialize(paint, true);
        std::vector<char> covered(tm.its.indices.size(), 0);
        for (size_t s = 0; s < paint.used_states.size(); ++s) {
            if (!paint.used_states[s])
                continue;
            std::vector<int>           src;
            const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
            for (size_t i = 0; i < leaves.indices.size(); ++i) {
                if (src[i] < 0 || covered[size_t(src[i])])
                    continue;
                const Vec3i32& t    = leaves.indices[i];
                const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
                const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
                PaintSplitRegion r = paint_split_region(tm.its, mask);
                if (r.error != PaintSplitError::None || r.num_components() != 1 || r.loops[0].size() < 2 || r.area[0] < 100.)
                    continue;
                paint_split_transform(r, to_cut);
                const BoundingBoxf3 rb = ps_bbox(r.surface.indices.empty() ? r.surface : [&] {
                    indexed_triangle_set sel_its;
                    sel_its.vertices = r.surface.vertices;
                    for (size_t q = 0; q < r.surface.indices.size(); ++q)
                        if (r.facet_comp[q] == 0)
                            sel_its.indices.push_back(r.surface.indices[q]);
                    its_compactify_vertices(sel_its);
                    return sel_its;
                }());
                WARN("region " << regions.size() + 1 << ": colour " << s << ", " << r.loops[0].size() << " edges, " << r.area[0]
                               << " mm2, box " << rb.min.transpose() << " .. " << rb.max.transpose());
                regions.push_back(std::move(r));
                region_masks.push_back(mask);
            }
        }
    }
    WARN(regions.size() << " regions");
    REQUIRE(!regions.empty());
    // R3: PAINT_SPLIT_ONLY=3 (or "3,5") keeps only those regions (1-based), for the gate sweep.
    if (const std::string only = env_s("PAINT_SPLIT_ONLY", ""); !only.empty()) {
        std::vector<PaintSplitRegion>                        kept;
        std::vector<TriangleSelector::TriangleSplittingData> kept_masks;
        for (size_t k = 0; k < regions.size(); ++k)
            if (("," + only + ",").find("," + std::to_string(k + 1) + ",") != std::string::npos)
                kept.push_back(std::move(regions[k])), kept_masks.push_back(region_masks[k]);
        regions.swap(kept);
        region_masks.swap(kept_masks);
        WARN("only regions " << only << ": " << regions.size());
        REQUIRE(!regions.empty());
    }
    // Each region's selected skin, sampled: a later region's rest piece must stay the body (as the gizmo passes it).
    std::vector<std::vector<Vec3d>> skins(regions.size());
    for (size_t k = 0; k < regions.size(); ++k)
        for (size_t f = 0; f < regions[k].surface.indices.size() && skins[k].size() < 256; ++f)
            if (regions[k].facet_comp[f] == 0) {
                const Vec3i32& t = regions[k].surface.indices[f];
                skins[k].push_back((regions[k].surface.vertices[t[0]] + regions[k].surface.vertices[t[1]] + regions[k].surface.vertices[t[2]])
                                       .cast<double>() / 3.);
            }

    // Engines: dense (P2), r1 (R1: no skin smoothing), sparse (the shipped defaults). R2 modes: onepass /
    // onepass_parts (the regions that stay apart in one mask, in one Cut). Knobs: PAINT_SPLIT_SKIN_SMOOTH, _PIN, _RAMP,
    // _EXTRA, _DEPTH.
    const std::string engines = env_s("PAINT_SPLIT_ENGINES", "r1,sparse");
    const std::string modes   = env_s("PAINT_SPLIT_MODES", "isolated,onepass,onepass_parts");
    auto has_mode = [&modes](const std::string& m) { return ("," + modes + ",").find("," + m + ",") != std::string::npos; };
    for (const std::string eng : { "dense", "r1", "sparse" }) {
        if (engines.find(eng) == std::string::npos)
            continue;
        const bool dense = eng == "dense";
        PaintSplitSkinParams skin;
        skin.dense = dense;
        skin.depth = env_d("PAINT_SPLIT_DEPTH", 0.);
        if (!dense) {
            // Unset knobs keep the shipped defaults.
            skin.voxel           = env_d("PAINT_SPLIT_VOXEL", skin.voxel);
            skin.smoothing       = env_d("PAINT_SPLIT_SMOOTH", skin.smoothing);
            skin.skin_refine     = int(env_d("PAINT_SPLIT_REFINE", double(skin.skin_refine)));
            skin.root_iterations = int(env_d("PAINT_SPLIT_ROOTS", double(skin.root_iterations)));
            skin.max_cells       = size_t(env_d("PAINT_SPLIT_MAXCELLS", double(skin.max_cells)));
            skin.skin_smoothing  = env_d("PAINT_SPLIT_SKIN_SMOOTH", skin.skin_smoothing);
            skin.skin_pin          = env_d("PAINT_SPLIT_PIN", skin.skin_pin);
            skin.skin_ramp         = env_d("PAINT_SPLIT_RAMP", skin.skin_ramp);
            skin.skin_extra_passes = int(env_d("PAINT_SPLIT_EXTRA", double(skin.skin_extra_passes)));
            // R3: the fused-neighbour gate (180 = off, R2) and the "taken from a neighbour" measure.
            skin.cone_deg       = env_d("PAINT_SPLIT_CONE", skin.cone_deg);
            skin.cone_normal_mm = env_d("PAINT_SPLIT_CONE_NORMAL", skin.cone_normal_mm);
            skin.cone_ramp      = env_d("PAINT_SPLIT_CONE_RAMP", skin.cone_ramp);
        }
        if (eng == "r1") {
            skin.skin_smoothing = 0.;
        }
        const std::string engine_s = eng == "dense" ? "P2 (dense field, spatial paint remap)" :
                                     eng == "r1"    ? "R1 (sparse field, no skin smoothing)" :
                                                      "R2 (sparse field, skin smoothing " + std::to_string(skin.skin_smoothing) + ")";
        const char*       engine   = engine_s.c_str();

        // Roughness of each region's cut face, on the original part.
        {
            TriangleMesh in_cut(tm);
            in_cut.transform(to_cut, true);
            // As the split does: on the repaired part.
            indexed_triangle_set  fixed;
            PaintSplitRepairStats rs;
            const bool            repaired = paint_split_repair(in_cut.its, fixed, nullptr, rs);
            const indexed_triangle_set& part = repaired && rs.needed ? fixed : in_cut.its;
            const AABBMesh              part_tree(part);
            for (size_t k = 0; k < regions.size(); ++k) {
                const auto            t0    = std::chrono::steady_clock::now();
                const PaintSplitClaim claim = paint_split_nearest_cutter(part, regions[k], 0, skin);
                const double          secs  = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                const indexed_triangle_set face = paint_split_claim_cut_surface(part, claim.mesh);
                std::map<uint64_t, int> use;
                for (const Vec3i32& t : claim.mesh.indices)
                    for (int q = 0; q < 3; ++q)
                        ++use[(uint64_t(uint32_t(t[q])) << 32) | uint32_t(t[(q + 1) % 3])];
                size_t open = 0, repeated = 0;
                for (const auto& [e, n] : use) {
                    repeated += n > 1;
                    open += use.count((e << 32) | (e >> 32)) == 0;
                }
                WARN(engine << " region " << k + 1 << " claim: " << secs << " s (field " << claim.stats.setup_s + claim.stats.field_s
                            << " s, mesh " << claim.stats.mesh_s << " s, smooth " << claim.stats.smooth_s << " s), voxel " << claim.stats.voxel
                            << " mm, near the skin " << claim.stats.near_skin_voxel << " mm, " << claim.stats.cells << " cells, "
                            << claim.stats.samples << " samples, " << claim.stats.queries << " queries, " << claim.mesh.indices.size()
                            << " triangles" << (claim.complement ? " (complement)" : "") << ", open half-edges " << open
                            << ", repeated half-edges " << repeated << "; cut face " << face.indices.size() << " triangles, roughness "
                            << ps_roughness(face) << " deg, within 2 mm of the skin " << ps_roughness_near_skin(face, part, 2.)
                            << " deg, 0.3-2 mm " << ps_roughness_band(face, part_tree, 0.3, 2.) << " deg, 0-0.3 mm "
                            << ps_roughness_band(face, part_tree, 0., 0.3) << " deg, area " << ps_its_area(face)
                            << " mm2; cone " << skin.cone_deg << " deg (normal " << skin.cone_normal_mm << " mm), closure "
                            << claim.stats.closure << " cells");
            }
        }

        // R2 one pass: every region in one Cut, from the union of their masks (one region, a component each).
        for (const bool as_parts : { false, true }) {
            if (!has_mode(as_parts ? "onepass_parts" : "onepass"))
                continue;
            // One Apply cuts the components of one mask, and touching patches merge into one: take the regions in
            // turn and keep each one that stays a component of its own (the owner's figure: its six patches touch).
            TriangleSelector::TriangleSplittingData all = region_masks.front();
            std::vector<size_t>                     picked{ 0 };
            for (size_t k = 1; k < region_masks.size(); ++k) {
                const auto             trial = paint_split_mask_combine(tm, all, region_masks[k], PaintSplitMaskOp::Union);
                const PaintSplitRegion tr    = paint_split_region(tm.its, trial);
                if (tr.error == PaintSplitError::None && tr.num_components() == picked.size() + 1)
                    all = trial, picked.push_back(k);
            }
            {
                std::string list;
                for (size_t k : picked)
                    list += " " + std::to_string(k + 1);
                WARN(engine << " one pass: regions" << list << " stay apart in one mask");
            }
            PaintSplitRegion ur = paint_split_region(tm.its, all);
            REQUIRE(ur.error == PaintSplitError::None);
            paint_split_transform(ur, to_cut);
            std::vector<int> comps;
            for (size_t c = 0; c < ur.num_components(); ++c)
                if (ur.component_ok(int(c)))
                    comps.push_back(int(c));
            WARN(engine << " one pass: the union mask has " << ur.num_components() << " components, " << comps.size() << " cut");
            Model        holder;
            ModelObject* current = holder.add_object(*src_obj);
            PaintSplitKeep keep;
            keep.mask_volume_idx = src_vol;
            keep.region          = &ur;
            keep.nearest_skin    = true;
            keep.skin            = skin;
            keep.exact_paint     = !dense;
            keep.components      = comps;
            ModelObjectCutAttributes attrs = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
                                             ModelObjectCutAttribute::KeepPaint;
            if (as_parts)
                attrs = attrs | ModelObjectCutAttribute::KeepAsParts;
            const auto             t_all = std::chrono::steady_clock::now();
            Cut                    cut(current, 0, Transform3d::Identity(), attrs);
            PaintSplitReport       rep;
            const ModelObjectPtrs& res = cut.perform_with_paint_split_planes(keep, &rep);
            const double           all_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_all).count();
            for (size_t k = 0; k < rep.region_times.size(); ++k) {
                const PaintSplitTimes& t = rep.region_times[k];
                WARN(engine << (as_parts ? " one pass (parts)" : " one pass (objects)") << " component " << comps[k] + 1 << ": field "
                            << t.field << " + mesh " << t.mesh << " + smooth/import " << t.smooth << " s, booleans " << t.cut << " s, piece "
                            << rep.region_piece_volume[k] << " mm3");
            }
            const PaintSplitTimes& t = rep.times;
            WARN(engine << (as_parts ? " one pass (parts)" : " one pass (objects)") << ": "
                        << (rep.error == PaintSplitError::None ? "ok" : paint_split_error_message(rep.error)) << " (bad index " << rep.bad_index
                        << "), APPLY TOTAL " << all_s << " s = repair " << t.repair << " + field " << t.field << " + mesh " << t.mesh
                        << " + smooth " << t.smooth << " + booleans/exports " << t.cut << " + wrapper " << t.wrapper << " + paint " << t.paint
                        << "; " << res.size() << " object(s), " << rep.loose_parts << " rest piece(s), body " << rep.body_volume
                        << " mm3, loose " << rep.loose_volume << " mm3; paint " << rep.paint_copied << "/" << rep.paint_resampled << "/"
                        << rep.paint_unpainted);
            CHECK(rep.error == PaintSplitError::None);
        }

        for (int mode = 0; mode < 3; ++mode) {
            // isolated: each region alone on the uncut part (new objects); objects / parts: in turn, as the job does.
            const bool isolated = mode == 0, as_parts = mode == 2;
            if (!has_mode(isolated ? "isolated" : as_parts ? "parts" : "objects"))
                continue;
            const char* TAG = "__ps_mask__";
            Model       holder;
            ModelObject* current = holder.add_object(*src_obj);
            current->volumes[size_t(src_vol)]->name = TAG;
            int          mask_idx = src_vol;
            ModelObjectCutAttributes attrs = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
                                             ModelObjectCutAttribute::KeepPaint;
            if (as_parts)
                attrs = attrs | ModelObjectCutAttribute::KeepAsParts;
            auto find_tag = [](const ModelObject& o, const std::string& name) {
                for (size_t i = 0; i < o.volumes.size(); ++i)
                    if (o.volumes[i]->is_model_part() && o.volumes[i]->name == name)
                        return int(i);
                return -1;
            };
            const auto t_all = std::chrono::steady_clock::now();
            double     sum_field = 0., sum_cut = 0., sum_paint = 0.;
            const char* label = isolated ? " isolated" : as_parts ? " parts" : " objects";
            for (size_t k = 0; k < regions.size() && mask_idx >= 0; ++k) {
                if (isolated && k > 0) {
                    current = holder.add_object(*src_obj);
                    current->volumes[size_t(src_vol)]->name = TAG;
                    mask_idx = src_vol;
                }
                PaintSplitKeep keep;
                keep.mask_volume_idx = mask_idx;
                keep.region          = &regions[k];
                keep.nearest_skin    = true;
                keep.skin            = skin;
                keep.exact_paint     = !dense;
                for (size_t d = k + 1; d < regions.size(); ++d)
                    keep.assign.body_hints.insert(keep.assign.body_hints.end(), skins[d].begin(), skins[d].end());
                Cut                    cut(current, 0, Transform3d::Identity(), attrs);
                PaintSplitReport       rep;
                const ModelObjectPtrs& res = cut.perform_with_paint_split_planes(keep, &rep);
                const PaintSplitTimes& t   = rep.times;
                WARN(engine << label << " region " << k + 1 << ": "
                            << (rep.error == PaintSplitError::None ? "ok" : paint_split_error_message(rep.error)) << ", total " << t.total
                            << " s = repair " << t.repair << " + field " << t.field << " + mesh " << t.mesh << " + smooth " << t.smooth
                            << " + cut " << t.cut << " + wrapper " << t.wrapper << " + paint " << t.paint << "; piece " << rep.piece_volume
                            << " mm3, body " << rep.body_volume << " mm3, loose " << rep.loose_volume << " mm3; cutter "
                            << rep.claim.triangles << " -> " << rep.claim.simplified << " triangles at " << rep.claim.voxel << " mm; paint "
                            << (rep.exact_paint ? "exact" : "remap") << " " << rep.paint_copied << "/" << rep.paint_resampled << "/"
                            << rep.paint_unpainted);
                CHECK(rep.error == PaintSplitError::None);
                if (isolated && rep.error == PaintSplitError::None && res.size() >= 2) {
                    // R3: holes show as extra shells or a changed genus of the piece and the body.
                    auto shells = [](const ModelObject& o) {
                        size_t n = 0;
                        for (const ModelVolume* v : o.volumes)
                            if (v->is_model_part())
                                n += its_number_of_patches(v->mesh().its);
                        return n;
                    };
                    auto genus = [](const ModelObject& o) {
                        long long chi = 0;
                        for (const ModelVolume* v : o.volumes)
                            if (v->is_model_part()) {
                                const indexed_triangle_set& its = v->mesh().its;
                                std::set<std::pair<int, int>> e;
                                for (const Vec3i32& t : its.indices)
                                    for (int q = 0; q < 3; ++q)
                                        e.emplace(std::min(t[q], t[(q + 1) % 3]), std::max(t[q], t[(q + 1) % 3]));
                                chi += (long long)its.vertices.size() - (long long)e.size() + (long long)its.indices.size();
                            }
                        return chi;
                    };
                    WARN(engine << " isolated region " << k + 1 << " (cone " << skin.cone_deg << "): piece " << shells(*res[0])
                                << " shell(s), Euler characteristic " << genus(*res[0]) << "; body " << shells(*res.back())
                                << " shell(s), Euler characteristic " << genus(*res.back()) << ", " << res.size() << " object(s), returned "
                                << rep.returned_components << ", attached " << rep.attached_components << ", loose " << rep.loose_parts);
                }
                if (!isolated && rep.error != PaintSplitError::None) {
                    // Region 4 diagnosis: the mask part in the cut frame against the region (both should coincide), and how
                    // much of the region's selected skin lies on that part.
                    const ModelVolume* mvv = current->volumes[size_t(mask_idx)];
                    TriangleMesh       now(mvv->mesh());
                    now.transform(current->instances.front()->get_transformation().get_matrix_no_offset() * mvv->get_matrix(), true);
                    const AABBMesh tree(now.its);
                    size_t         on = 0, all_sel = 0;
                    for (size_t q = 0; q < regions[k].surface.indices.size(); ++q)
                        if (regions[k].facet_comp[q] == 0) {
                            const Vec3i32& tq = regions[k].surface.indices[q];
                            ++all_sel;
                            on += tree.squared_distance((regions[k].surface.vertices[tq[0]] + regions[k].surface.vertices[tq[1]] +
                                                         regions[k].surface.vertices[tq[2]]).cast<double>() / 3.) < 1e-6;
                        }
                    WARN("refusal at region " << k + 1 << ": the mask part's box in the cut frame " << now.bounding_box().center().transpose()
                                              << " (" << current->volumes.size() << " volume(s), volume offset "
                                              << mvv->get_offset().transpose() << "), the selected skin on it " << on << " / " << all_sel);
                }
                if (isolated && rep.error != PaintSplitError::None)
                    continue;
                if (rep.error != PaintSplitError::None || res.empty())
                    break;
                sum_field += t.field + t.mesh + t.smooth;
                sum_cut += t.repair + t.cut + t.wrapper;
                sum_paint += t.paint;
                if (isolated)
                    continue;
                if (as_parts) {
                    current  = holder.add_object(*res.front());
                    mask_idx = find_tag(*current, std::string(TAG) + "_B");
                    if (mask_idx >= 0)
                        current->volumes[size_t(mask_idx)]->name = TAG;
                    if (int a = find_tag(*current, std::string(TAG) + "_A"); a >= 0)
                        current->volumes[size_t(a)]->name = "piece " + std::to_string(k + 1);
                    for (int l = 1;; ++l) {
                        const int i = find_tag(*current, std::string(TAG) + "_loose" + std::to_string(l));
                        if (i < 0)
                            break;
                        current->volumes[size_t(i)]->name = "rest";
                    }
                } else {
                    REQUIRE(res.size() >= 2);
                    current = holder.add_object(*res[1]);
                    for (int l = 1;; ++l) {
                        const int i = find_tag(*current, std::string(TAG) + "_loose" + std::to_string(l));
                        if (i < 0)
                            break;
                        current->delete_volume(size_t(i));
                    }
                    mask_idx = find_tag(*current, TAG);
                }
            }
            const double all = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_all).count();
            WARN(engine << label << ": APPLY TOTAL " << all << " s for " << regions.size()
                        << " regions (field " << sum_field << " s, cut " << sum_cut << " s, paint " << sum_paint << " s)");
        }
    }
}

// ============================================================================================ R2
namespace {

// The cut face's roughness next to the skin: ps_roughness over the face's triangles whose centroid lies within `band`
// of the part's skin (the owner's R1 complaint: "rough around the skin selection").
double ps_roughness_near_skin(const indexed_triangle_set& face, const indexed_triangle_set& part, double band)
{
    const AABBMesh       tree(part);
    indexed_triangle_set sub;
    sub.vertices = face.vertices;
    for (const Vec3i32& t : face.indices) {
        const Vec3d g = (face.vertices[t[0]] + face.vertices[t[1]] + face.vertices[t[2]]).cast<double>() / 3.;
        if (tree.squared_distance(g) < band * band)
            sub.indices.push_back(t);
    }
    return ps_roughness(sub);
}

// Two bands round a cylinder, 1 mm of unselected skin apart (their claims meet inside), and the top cap: one mask,
// three components.
struct PsThreeRegions
{
    indexed_triangle_set                    cyl;
    TriangleSelector::TriangleSplittingData mask;
    PaintSplitRegion                        region;
};
PsThreeRegions ps_three_regions()
{
    PsThreeRegions f;
    f.cyl  = ps_ring_cylinder(10., 0., 40., 40, 48);
    f.mask = ps_mask_where(f.cyl, [](int, const Vec3d& g) {
        const double th = std::atan2(g.y(), g.x());
        const bool   side = std::hypot(g.x(), g.y()) > 5.;
        const bool   a    = side && g.z() > 11. + 1.5 * std::sin(2. * th) && g.z() < 18.;
        const bool   b    = side && g.z() > 19. && g.z() < 26. + 1.5 * std::sin(3. * th);
        const bool   cap  = g.z() > 39.9; // the top cap's fan
        return a || b || cap;
    });
    f.region = paint_split_region(f.cyl, f.mask);
    return f;
}

} // namespace

TEST_CASE("Paint split R2: one pass gives the per-region pieces, with no slivers", "[PaintSplit][slow]")
{
    const PsThreeRegions f = ps_three_regions();
    REQUIRE(f.region.error == PaintSplitError::None);
    REQUIRE(f.region.num_components() == 3);
    const std::vector<int> comps = { 0, 1, 2 };
    PaintSplitSkinParams   sp;
    sp.voxel = 0.5;

    const auto                  t0    = std::chrono::steady_clock::now();
    const PaintSplitMultiPieces multi = paint_split_assign_nearest_multi(f.cyl, f.region, comps, sp);
    const double                t_one = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    REQUIRE(multi.ok());
    REQUIRE(multi.pieces.size() == 3);
    double sum = multi.body_volume + multi.loose_volume;
    for (double v : multi.piece_volume)
        sum += v;
    CHECK_THAT(sum, WithinRel(multi.source_volume, 1e-5));

    // Each region alone on the uncut part (R1's path): the same pieces within voxel tolerance. The one pass is the
    // same partition; only the order of the booleans differs.
    const auto t1    = std::chrono::steady_clock::now();
    for (size_t k = 0; k < comps.size(); ++k) {
        const PaintSplitPieces alone = paint_split_assign_nearest(f.cyl, f.region, comps[k], sp);
        REQUIRE(alone.ok());
        CAPTURE(k, alone.piece_volume, multi.piece_volume[k]);
        CHECK_THAT(multi.piece_volume[k], WithinRel(alone.piece_volume, 0.02));
        // The piece is closed.
        ps_require_closed(multi.pieces[k]);
    }
    const double t_alone = std::chrono::duration<double>(std::chrono::steady_clock::now() - t1).count();
    // No film where two claims meet: every rest piece is a real one (the strip between the bands, the bottom).
    for (const indexed_triangle_set& l : multi.loose)
        CHECK(std::abs(its_volume(l)) > 1.);
    WARN("one pass " << t_one << " s, regions alone " << t_alone << " s; " << multi.loose.size() << " rest piece(s), body "
                     << multi.body_volume << " mm3");
}

TEST_CASE("Paint split R2: a one-pass Cut gives N pieces and the body, objects or parts", "[PaintSplit][slow]")
{
    const PsThreeRegions f = ps_three_regions();
    REQUIRE(f.region.num_components() == 3);
    for (const bool as_parts : { false, true }) {
        DYNAMIC_SECTION((as_parts ? "parts" : "objects")) {
            Model        model;
            ModelObject* mo = model.add_object();
            mo->name        = "cyl";
            ModelVolume* v  = mo->add_volume(TriangleMesh(f.cyl));
            v->name         = "mask";
            mo->add_instance();
            PaintSplitKeep keep;
            keep.mask_volume_idx = 0;
            keep.region          = &f.region;
            keep.nearest_skin    = true;
            keep.skin.voxel      = 0.5;
            keep.components      = { 0, 1, 2 };
            ModelObjectCutAttributes attrs = ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower |
                                             ModelObjectCutAttribute::KeepPaint;
            if (as_parts)
                attrs = attrs | ModelObjectCutAttribute::KeepAsParts;
            Cut                    cut(mo, 0, Transform3d::Identity(), attrs);
            PaintSplitReport       rep;
            const ModelObjectPtrs& res = cut.perform_with_paint_split_planes(keep, &rep);
            REQUIRE(rep.error == PaintSplitError::None);
            REQUIRE(rep.region_times.size() == 3);
            std::set<std::string> names;
            for (const ModelObject* o : res)
                for (const ModelVolume* vol : o->volumes)
                    names.insert(vol->name);
            if (as_parts) {
                REQUIRE(res.size() == 1);
                CHECK(names.count("mask_A1") == 1);
                CHECK(names.count("mask_A2") == 1);
                CHECK(names.count("mask_A3") == 1);
                CHECK(names.count("mask_B") == 1);
            } else {
                REQUIRE(res.size() == 4); // three pieces, then the body (with its rest pieces as "_looseN" parts)
                for (size_t k = 0; k < 3; ++k)
                    CHECK(res[k]->volumes.size() == 1);
                CHECK(names.count("mask_loose1") == 1);
            }
        }
    }
}

TEST_CASE("Paint split R2: the preview worker cancels cleanly and hands its claims to Apply", "[PaintSplit][slow]")
{
    const PsThreeRegions f    = ps_three_regions();
    auto                 mesh = std::make_shared<const TriangleMesh>(f.cyl);
    std::atomic<int>     notified{ 0 };
    PaintSplitPreviewWorker worker([&notified]() { ++notified; });
    auto input = [&](uint64_t gen, bool claims, double voxel) {
        PaintSplitPreviewInput in;
        in.generation = gen;
        in.mesh       = mesh;
        in.mask       = f.mask;
        in.claims     = claims;
        in.skin.voxel = voxel;
        return in;
    };

    // Cancel right away: nothing is left behind.
    worker.start(input(1, true, 0.2));
    worker.cancel();
    CHECK_FALSE(worker.running());
    CHECK(worker.take().empty());

    // A newer request makes the older one's results stale: they are never stored.
    worker.start(input(2, true, 0.2));
    worker.start(input(3, false, 0.5));
    worker.wait();
    std::vector<PaintSplitPreviewResult> r3 = worker.take();
    REQUIRE(!r3.empty());
    for (const PaintSplitPreviewResult& r : r3) {
        CHECK(r.generation == 3);
        CHECK(r.stage == PaintSplitPreviewResult::Stage::Region);
    }
    REQUIRE(r3.back().region);
    CHECK(r3.back().region->num_components() == 3);

    // Show cut: the region, then coarse, then fine claims; the fine ones are Apply's (reused, same pieces).
    PaintSplitPreviewInput in4 = input(4, true, 0.5);
    in4.region                 = r3.back().region;
    in4.part                   = r3.back().part;
    worker.start(std::move(in4));
    worker.wait();
    std::vector<PaintSplitPreviewResult> r4 = worker.take();
    REQUIRE(r4.size() == 3);
    CHECK(r4[0].stage == PaintSplitPreviewResult::Stage::Region);
    CHECK(r4[1].stage == PaintSplitPreviewResult::Stage::Coarse);
    CHECK(r4[2].stage == PaintSplitPreviewResult::Stage::Fine);
    CHECK(r4[1].claims.front()->stats.voxel > r4[2].claims.front()->stats.voxel);
    REQUIRE(r4[2].claims.size() == 3);
    REQUIRE(r4[2].surfaces.size() == 3);
    for (const indexed_triangle_set& s : r4[2].surfaces)
        CHECK(!s.indices.empty());
    CHECK(notified.load() > 0);

    PaintSplitSkinParams sp;
    sp.voxel                          = 0.5;
    const PaintSplitMultiPieces fresh = paint_split_assign_nearest_multi(f.cyl, *r4[2].region, r4[2].comps, sp);
    const PaintSplitMultiPieces reuse = paint_split_assign_nearest_multi(f.cyl, *r4[2].region, r4[2].comps, sp, r4[2].claims);
    REQUIRE(fresh.ok());
    REQUIRE(reuse.ok());
    CHECK(fresh.claims_reused == 0);
    CHECK(reuse.claims_reused == 3);
    for (size_t k = 0; k < 3; ++k)
        CHECK_THAT(reuse.piece_volume[k], WithinRel(fresh.piece_volume[k], 1e-3)); // claims come out in thread order: 1.2e-4 seen on the VM
    // A claim computed with other settings is not reused.
    PaintSplitSkinParams other        = sp;
    other.smoothing                   = 0.2;
    const PaintSplitMultiPieces stale = paint_split_assign_nearest_multi(f.cyl, *r4[2].region, r4[2].comps, other, r4[2].claims);
    REQUIRE(stale.ok());
    CHECK(stale.claims_reused == 0);
}

TEST_CASE("Paint split R2: smoothing along the skin keeps the seam on the paint line and calms the wall beside it", "[PaintSplit]")
{
    const double               R   = 10.;
    const indexed_triangle_set cyl = ps_ring_cylinder(R, 0., 40., 40, 48);
    auto in_band = [](const Vec3d& g) {
        const double th = std::atan2(g.y(), g.x());
        return std::hypot(g.x(), g.y()) > 5. && g.z() > 16. + 2. * std::sin(3. * th) && g.z() < 24.;
    };
    const PaintSplitRegion r = paint_split_region(cyl, ps_mask_where(cyl, [&](int, const Vec3d& g) { return in_band(g); }));
    REQUIRE(r.error == PaintSplitError::None);
    PaintSplitSkinParams r1, r2;
    r1.skin_smoothing = 0.;
    const PaintSplitClaim c1 = paint_split_nearest_cutter(cyl, r, 0, r1);
    const PaintSplitClaim c2 = paint_split_nearest_cutter(cyl, r, 0, r2);
    REQUIRE(!c1.mesh.indices.empty());
    REQUIRE(!c2.mesh.indices.empty());
    ps_require_closed(c2.mesh);
    const indexed_triangle_set f1 = paint_split_claim_cut_surface(cyl, c1.mesh), f2 = paint_split_claim_cut_surface(cyl, c2.mesh);
    // The wall beside the seam (0.3 to 2 mm from the skin) is what the owner saw: it follows the paint line's zigzag
    // less. The thin rim right at the seam is pinned, so it keeps the zigzag.
    const AABBMesh tree(cyl);
    const double   wall1 = ps_roughness_band(f1, tree, 0.3, 2.), wall2 = ps_roughness_band(f2, tree, 0.3, 2.);
    WARN("roughness 0.3-2 mm from the skin: R1 " << wall1 << " deg, R2 " << wall2 << " deg; within 2 mm " << ps_roughness_near_skin(f1, cyl, 2.)
                                                 << " -> " << ps_roughness_near_skin(f2, cyl, 2.) << " deg; whole face " << ps_roughness(f1)
                                                 << " -> " << ps_roughness(f2) << " deg");
    CHECK(wall2 < wall1);

    // The seam stays on the paint line: the seam band is pinned. (One corner of the zigzag stays 0.17 mm off at the
    // 0.6 mm voxel, as in R1, whatever the smoothing: D23 b is still the owner's call.)
    const PaintSplitPieces p1 = paint_split_assign_nearest(cyl, r, 0, r1);
    const PaintSplitPieces p2 = paint_split_assign_nearest(cyl, r, 0, r2);
    REQUIRE(p1.ok());
    REQUIRE(p2.ok());
    auto seam_off = [&](const PaintSplitPieces& p, double& mean) {
        const std::vector<Vec3f> seam = ps_seam(p);
        double                   off = 0., sum = 0.;
        for (const Vec3f& v : seam) {
            const double d = ps_dist_to_loops(r, v.cast<double>());
            off            = std::max(off, d);
            sum += d;
        }
        mean = seam.empty() ? 1e9 : sum / double(seam.size());
        return off;
    };
    double       mean1 = 0., mean2 = 0.;
    const double worst1 = seam_off(p1, mean1), worst2 = seam_off(p2, mean2);
    WARN("seam off the paint line: R1 " << mean1 << " mm mean, " << worst1 << " mm worst; R2 " << mean2 << " mm mean, " << worst2 << " mm worst");
    CHECK(mean2 < 0.03);
    CHECK(worst2 < 0.2);
    CHECK(worst2 <= worst1 + 0.01);
    CHECK_THAT(p2.piece_volume, WithinRel(p1.piece_volume, 0.02));
    CHECK_THAT(p2.piece_volume + p2.body_volume + p2.loose_volume, WithinRel(p2.source_volume, 1e-6));

    // With a Depth the piece stays the same size.
    r1.depth = r2.depth       = 2.;
    const PaintSplitPieces d1 = paint_split_assign_nearest(cyl, r, 0, r1);
    const PaintSplitPieces d2 = paint_split_assign_nearest(cyl, r, 0, r2);
    REQUIRE(d1.ok());
    REQUIRE(d2.ok());
    WARN("Depth 2 mm: piece " << d1.piece_volume << " -> " << d2.piece_volume << " mm3");
    CHECK_THAT(d2.piece_volume, WithinRel(d1.piece_volume, 0.05));
}

namespace {
// ps_roughness over the face's triangles whose centroid lies between `lo` and `hi` mm from the part's skin.
double ps_roughness_band(const indexed_triangle_set& face, const AABBMesh& tree, double lo, double hi)
{
    indexed_triangle_set sub;
    sub.vertices = face.vertices;
    for (const Vec3i32& t : face.indices) {
        const double d = std::sqrt(tree.squared_distance((face.vertices[t[0]] + face.vertices[t[1]] + face.vertices[t[2]]).cast<double>() / 3.));
        if (d >= lo && d < hi)
            sub.indices.push_back(t);
    }
    return ps_roughness(sub);
}
} // namespace

// Tuning sweep for the R2 skin smoothing on the band fixture (run by hand): roughness by distance from the skin, the
// seam's distance from the paint line and where its worst point is.
TEST_CASE("Paint split R2: skin smoothing sweep", "[.][PaintSplitSweep]")
{
    const indexed_triangle_set cyl = ps_ring_cylinder(10., 0., 40., 40, 48);
    auto in_band = [](const Vec3d& g) {
        const double th = std::atan2(g.y(), g.x());
        return std::hypot(g.x(), g.y()) > 5. && g.z() > 16. + 2. * std::sin(3. * th) && g.z() < 24.;
    };
    const PaintSplitRegion r = paint_split_region(cyl, ps_mask_where(cyl, [&](int, const Vec3d& g) { return in_band(g); }));
    REQUIRE(r.error == PaintSplitError::None);
    const AABBMesh tree(cyl);
    struct Cfg
    {
        const char* name;
        double      skin, pin, snapr;
        int         extra;
        bool        normal, snap;
        double      smooth, ramp;
    };
    const char* only = std::getenv("PAINT_SPLIT_SWEEP");
    const std::vector<Cfg> cfgs = {
        { "r1", 0., -1., -1., -1, false, false, 0.5, -1. },
        { "default", 0.75, -1., -1., -1, false, false, 0.5, -1. },
        { "full", 1., -1., -1., -1, false, false, 0.5, -1. },
        { "r1_snap3", 0., -1., 3., -1, false, true, 0.5, -1. },
        { "r1_snap5", 0., -1., 5., -1, false, true, 0.5, -1. },
        { "u05_e40", 0.5, -1., -1., 40, false, false, 0.5, -1. },
        { "u05_e0", 0.5, -1., -1., 0, false, false, 0.5, -1. },
        { "u05_e10", 0.5, -1., -1., 10, false, false, 0.5, -1. },
        { "u05_e0_pin03", 0.5, 0.3, -1., 0, false, false, 0.5, -1. },
        { "u05_e0_pin05", 0.5, 0.5, -1., 0, false, false, 0.5, -1. },
        { "u05_e0_ramp12", 0.5, -1., -1., 0, false, false, 0.5, 1.2 },
        { "u05_e0_ramp3", 0.5, -1., -1., 0, false, false, 0.5, 3.0 },
        { "u1_e0", 1., -1., -1., 0, false, false, 0.5, -1. },
        { "u1_e20", 1., -1., -1., 20, false, false, 0.5, -1. },
        { "u1_e0_ramp3", 1., -1., -1., 0, false, false, 0.5, 3.0 },
        { "u1_e0_pin03_ramp3", 1., 0.3, -1., 0, false, false, 0.5, 3.0 },
        { "u05_e0_snap3", 0.5, -1., 3., 0, false, true, 0.5, -1. },
        { "u1_e0_snap3", 1., -1., 3., 0, false, true, 0.5, -1. },
        { "u1_e0_ramp3_snap3", 1., -1., 3., 0, false, true, 0.5, 3.0 },
        { "smooth1_u1_e0", 1., -1., -1., 0, false, false, 1.0, -1. },
    };
    for (const Cfg& c : cfgs) {
        PaintSplitSkinParams p;
        p.skin_smoothing    = c.skin;
        p.skin_pin          = c.pin;
        p.skin_extra_passes = c.extra;
        p.smoothing         = c.smooth;
        p.skin_ramp         = c.ramp;
        if (only != nullptr && *only != 0 && std::string(only).find(c.name) == std::string::npos)
            continue;
        const PaintSplitClaim      cl   = paint_split_nearest_cutter(cyl, r, 0, p);
        const indexed_triangle_set face = paint_split_claim_cut_surface(cyl, cl.mesh);
        const PaintSplitPieces     pc   = paint_split_assign_nearest(cyl, r, 0, p);
        double                     worst = 0., sum = 0.;
        Vec3d                      wp    = Vec3d::Zero();
        const std::vector<Vec3f>   seam  = ps_seam(pc);
        for (const Vec3f& v : seam) {
            const double d = ps_dist_to_loops(r, v.cast<double>());
            sum += d;
            if (d > worst)
                worst = d, wp = v.cast<double>();
        }
        // The claim vertex nearest the worst seam point, and the loop point nearest it.
        double cv = 1e9, lp = 1e9;
        for (const Vec3f& v : cl.mesh.vertices)
            cv = std::min(cv, (v.cast<double>() - wp).norm());
        for (const PaintSplitLoop& loop : r.loops[0])
            for (const DrawCutSample& sm : loop.pts)
                lp = std::min(lp, (sm.pos - wp).norm());
        WARN(c.name << ": roughness 0-0.3 " << ps_roughness_band(face, tree, 0., 0.3) << ", 0.3-1 " << ps_roughness_band(face, tree, 0.3, 1.)
                    << ", 1-2 " << ps_roughness_band(face, tree, 1., 2.) << ", 2+ " << ps_roughness_band(face, tree, 2., 1e9) << ", all "
                    << ps_roughness(face) << " deg; seam mean " << sum / double(std::max<size_t>(1, seam.size())) << " worst " << worst
                    << " mm at " << wp.transpose() << " (claim vertex " << cv << " mm, loop point " << lp << " mm away); snapped "
                    << 0 << "; piece " << pc.piece_volume << " mm3; " << cl.mesh.indices.size() << " tris");
    }
}

// ============================================================================================ R3
// Design 8.4 G4 (owner 2026-11-28): the normal-cone gate. Under a paint line that runs along a crease (a leg fused into
// a sack) a wedge of the inside is exactly as near to the leg's skin as to the sack's; R2 left it to rounding. With the
// gate on it goes to the rest, and a point outside the cone under its nearest selected skin is never claimed.
namespace {

// Inside a closed mesh: the parity of the hits of a slightly skewed ray.
bool ps_inside(const AABBMesh& tree, const Vec3d& p)
{
    const std::vector<AABBMesh::hit_result> hits = tree.query_ray_hits(p, Vec3d(0.31, 0.17, 0.93).normalized());
    int                                     n    = 0;
    for (const AABBMesh::hit_result& h : hits)
        n += h.is_hit() && h.distance() > 1e-9;
    return (n % 2) == 1;
}

// A leg (cylinder r 5, z 0..25) fused into the bottom of a sack (box 30 x 30, z 20..50). The leg's skin outside the
// sack is painted (its side and its foot): the paint line is the ring at z 20, in the crease.
struct PsFusedLeg
{
    indexed_triangle_set mesh;
    PaintSplitRegion     region;
    int                  comp{ 0 };
};
PsFusedLeg ps_fused_leg()
{
    PsFusedLeg f;
    f.mesh = ps_union({ ps_ring_cylinder(5., 0., 25., 25, 48), ps_moved(ps_grid_cube(30., 30), Vec3d(0., 0., 35.)) });
    const auto mask = ps_mask_where(f.mesh, [](int, const Vec3d& g) {
        return g.z() < 19.95;
    });
    f.region = paint_split_region(f.mesh, mask);
    REQUIRE(f.region.error == PaintSplitError::None);
    for (int c = 1; c < int(f.region.num_components()); ++c)
        if (f.region.area[c] > f.region.area[f.comp])
            f.comp = c;
    return f;
}

// A sharp pyramid (base 8 x 8 at z 14, apex at z 30) on a cube (30, centred): above the cube's top (z 15) the spike is
// 7.5 mm across at its foot and 15 mm tall, 281.25 mm3.
indexed_triangle_set ps_spiked_cube()
{
    indexed_triangle_set pyr;
    pyr.vertices = { Vec3f(-4.f, -4.f, 14.f), Vec3f(4.f, -4.f, 14.f), Vec3f(4.f, 4.f, 14.f), Vec3f(-4.f, 4.f, 14.f), Vec3f(0.f, 0.f, 30.f) };
    pyr.indices  = { Vec3i32(0, 2, 1), Vec3i32(0, 3, 2), Vec3i32(0, 1, 4), Vec3i32(1, 2, 4), Vec3i32(2, 3, 4), Vec3i32(3, 0, 4) };
    if (its_volume(pyr) < 0.)
        its_flip_triangles(pyr);
    return ps_union({ ps_grid_cube(30., 30), pyr });
}

} // namespace

TEST_CASE("Paint split R3: the gate off is R2's claim whatever its other settings", "[PaintSplit]")
{
    const PsFusedLeg f = ps_fused_leg();
    PaintSplitSkinParams off;
    off.cone_deg = 180.;
    PaintSplitSkinParams off2 = off;
    off2.cone_normal_mm      = 3.;
    off2.cone_ramp           = 0.;
    const PaintSplitPart  part = paint_split_prepare_part(f.mesh);
    const PaintSplitClaim a    = paint_split_nearest_cutter(part, f.region, f.comp, off);
    const PaintSplitClaim b    = paint_split_nearest_cutter(part, f.region, f.comp, off2);
    REQUIRE(!a.mesh.indices.empty());
    CHECK(a.key == b.key);
    // The same triangles (the threads may hand them over in another order).
    auto tris = [](const indexed_triangle_set& its) {
        std::vector<std::array<float, 9>> out;
        for (const Vec3i32& t : its.indices) {
            int r = 0;
            for (int q = 1; q < 3; ++q)
                if (std::lexicographical_compare(its.vertices[t[q]].data(), its.vertices[t[q]].data() + 3, its.vertices[t[r]].data(),
                                                 its.vertices[t[r]].data() + 3))
                    r = q;
            std::array<float, 9> a;
            for (int q = 0; q < 3; ++q)
                for (int d = 0; d < 3; ++d)
                    a[size_t(3 * q + d)] = its.vertices[t[(r + q) % 3]][d];
            out.push_back(a);
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    CHECK(a.mesh.indices.size() == b.mesh.indices.size());
    CHECK(tris(a.mesh) == tris(b.mesh));
    // On, it is another claim (and another key).
    PaintSplitSkinParams on;
    const PaintSplitClaim c = paint_split_nearest_cutter(part, f.region, f.comp, on);
    CHECK(c.key != a.key);
    CHECK(paint_split_cone_on(on));
    CHECK_FALSE(paint_split_cone_on(off));
}

TEST_CASE("Paint split R3: a leg fused into a sack comes off whole and the sack keeps its inside", "[PaintSplit][slow]")
{
    const double leg_volume = ps_polygon_disc_area(5., 48) * 20.; // the leg below the sack's bottom
    SECTION("from below, the paint line in the crease")
    {
        const PsFusedLeg f = ps_fused_leg();
        for (const double cone : { 180., 75. }) {
            PaintSplitSkinParams skin;
            skin.cone_deg          = cone;
            const PaintSplitPieces p = paint_split_assign_nearest(f.mesh, f.region, f.comp, skin);
            REQUIRE(p.ok());
            const PaintSplitClaim cl = paint_split_nearest_cutter(f.mesh, f.region, f.comp, skin);
            WARN("cone " << cone << ": piece " << p.piece_volume << " mm3 (the leg " << leg_volume << "), body " << p.body_volume
                         << ", piece top z " << ps_bbox(p.piece).max.z());
            CHECK_THAT(p.piece_volume + p.body_volume + p.loose_volume, WithinRel(p.source_volume, 1e-6));
            if (cone < 180.) {
                ps_require_closed(cl.mesh);
                const AABBMesh piece(p.piece);
                for (const Vec3d& q : { Vec3d(0., 0., 1.), Vec3d(0., 0., 10.), Vec3d(0., 0., 19.5), Vec3d(4., 0., 19.5), Vec3d(4.3, 0., 2.) }) {
                    CAPTURE(q.transpose());
                    CHECK(ps_inside(piece, q));
                }
                for (const Vec3d& q : { Vec3d(0., 0., 20.5), Vec3d(0., 0., 24.), Vec3d(3., 0., 21.), Vec3d(0., 0., 35.), Vec3d(6., 0., 20.5) }) {
                    CAPTURE(q.transpose());
                    CHECK_FALSE(ps_inside(piece, q));
                }
                CHECK(p.piece_volume > 0.97 * leg_volume);
                CHECK(p.piece_volume < 1.03 * leg_volume);
                CHECK(ps_bbox(p.piece).max.z() < 20.6); // the voxel's overshoot past the flat junction
                CHECK(its_number_of_patches(p.piece) == 1);
                CHECK(p.loose.empty());
            }
        }
    }
    SECTION("from the side, the leg's caps painted too")
    {
        // A leg (r 5, z 0..40) through the side of a sack (box x 3..23, z 10..30): its skin outside the sack is painted.
        const indexed_triangle_set mesh =
            ps_union({ ps_ring_cylinder(5., 0., 40., 40, 48), ps_moved(ps_grid_cube(20., 20), Vec3d(13., 0., 20.)) });
        const auto mask = ps_mask_where(mesh, [](int, const Vec3d& g) { return std::hypot(g.x(), g.y()) < 5.01 && std::abs(g.x() - 3.) > 0.01; });
        const PaintSplitRegion r = paint_split_region(mesh, mask);
        REQUIRE(r.error == PaintSplitError::None);
        int comp = 0;
        for (int c = 1; c < int(r.num_components()); ++c)
            if (r.area[c] > r.area[comp])
                comp = c;
        // The cylinder less its segment beyond x = 3 where it is inside the sack (z 10..30).
        const double seg   = 25. * std::acos(0.6) - 3. * 4.;
        const double whole = ps_polygon_disc_area(5., 48) * 40. - seg * 20.;
        {
            PaintSplitSkinParams off;
            off.cone_deg             = 180.;
            const PaintSplitPieces o = paint_split_assign_nearest(mesh, r, comp, off);
            WARN("side entry, gate off: piece " << (o.ok() ? o.piece_volume : -1.) << " mm3");
        }
        PaintSplitSkinParams skin; // the default: the gate on
        const PaintSplitPieces p = paint_split_assign_nearest(mesh, r, comp, skin);
        REQUIRE(p.ok());
        WARN("side entry: piece " << p.piece_volume << " mm3 (the leg outside the sack " << whole << ")");
        const AABBMesh piece(p.piece);
        for (const Vec3d& q : { Vec3d(8., 0., 20.), Vec3d(4., 0., 20.), Vec3d(4., 2., 12.) }) {
            CAPTURE(q.transpose());
            CHECK_FALSE(ps_inside(piece, q));
        }
        for (const Vec3d& q : { Vec3d(0., 0., 20.), Vec3d(2.5, 0., 20.), Vec3d(4., 0., 5.), Vec3d(0., 0., 39.5) }) {
            CAPTURE(q.transpose());
            CHECK(ps_inside(piece, q));
        }
        CHECK(p.piece_volume > 0.95 * whole);
        CHECK(p.piece_volume < 1.03 * whole);
        CHECK(its_number_of_patches(p.piece) == 1);
    }
}

TEST_CASE("Paint split R3: the gate opens no holes under a sharp convex bump", "[PaintSplit][slow]")
{
    const indexed_triangle_set mesh  = ps_spiked_cube();
    const double               spike = 7.5 * 7.5 * 15. / 3.;
    const AABBMesh             part(mesh);
    SECTION("the top and the spike painted: the gate changes nothing")
    {
        const auto             mask = ps_mask_where(mesh, [](int, const Vec3d& g) { return g.z() > 14.95; });
        const PaintSplitRegion r    = paint_split_region(mesh, mask);
        REQUIRE(r.error == PaintSplitError::None);
        REQUIRE(r.num_components() == 1);
        PaintSplitSkinParams off, on;
        off.cone_deg = 180.;
        const PaintSplitPieces a = paint_split_assign_nearest(mesh, r, 0, off);
        const PaintSplitPieces b = paint_split_assign_nearest(mesh, r, 0, on);
        REQUIRE(a.ok());
        REQUIRE(b.ok());
        WARN("top and spike: piece " << a.piece_volume << " mm3 off, " << b.piece_volume << " mm3 on");
        CHECK_THAT(b.piece_volume, WithinRel(a.piece_volume, 0.01));
        CHECK(its_number_of_patches(b.piece) == 1);
        CHECK(its_number_of_patches(b.body) == 1);
        const AABBMesh piece(b.piece);
        for (const Vec3d& q : { Vec3d(0., 0., 29.), Vec3d(0., 0., 22.), Vec3d(0., 0., 15.5), Vec3d(3., 3., 15.5), Vec3d(10., 10., 14.) }) {
            CAPTURE(q.transpose());
            CHECK(ps_inside(piece, q));
        }
    }
    SECTION("the spike alone painted: it comes off whole")
    {
        const auto             mask = ps_mask_where(mesh, [](int, const Vec3d& g) { return g.z() > 15.05; });
        const PaintSplitRegion r    = paint_split_region(mesh, mask);
        REQUIRE(r.error == PaintSplitError::None);
        REQUIRE(r.num_components() == 1);
        PaintSplitSkinParams skin;
        const PaintSplitPieces p = paint_split_assign_nearest(mesh, r, 0, skin);
        REQUIRE(p.ok());
        const PaintSplitClaim cl = paint_split_nearest_cutter(mesh, r, 0, skin);
        ps_require_closed(cl.mesh);
        WARN("spike: piece " << p.piece_volume << " mm3 (the spike " << spike << "), closure " << cl.stats.closure << " cells");
        // The spike's sloping sides' inward normals reach a little below the cube's top (nearest skin): no hole, a bit more.
        CHECK(p.piece_volume > 0.95 * spike);
        CHECK(p.piece_volume < 1.25 * spike);
        CHECK(its_number_of_patches(p.piece) == 1);
        CHECK(its_number_of_patches(p.body) == 1);
        const AABBMesh piece(p.piece);
        for (const Vec3d& q : { Vec3d(0., 0., 29.5), Vec3d(0., 0., 22.), Vec3d(0., 0., 15.3), Vec3d(3., 3., 15.3), Vec3d(0.2, 0., 28.) }) {
            CAPTURE(q.transpose());
            CHECK(ps_inside(piece, q));
        }
        for (const Vec3d& q : { Vec3d(0., 0., 13.), Vec3d(0., 0., 10.), Vec3d(10., 0., 14.5) }) {
            CAPTURE(q.transpose());
            CHECK_FALSE(ps_inside(piece, q));
        }
    }
}

// ============================================================================================ R4
// Design 8.4 G3 (owner 2026-11-28): "Split by painted colour" opens the gizmo, whose "Select every colour" selects every
// colour patch but the part's own filament, each connected patch of one colour its own region (by_colour).
namespace {

// A 30 mm grid cube painted: the top Extruder2 (900 mm2), the +X side above z = -5 Extruder3 (600 mm2, touching the top
// along their edge), one 1 mm2 speck of Extruder4 on -Y, the -X side Extruder1 (the part's own filament) and, with
// `all_over`, everything else Extruder5.
struct PsColourCube
{
    indexed_triangle_set                    mesh;
    TriangleSelector::TriangleSplittingData paint;
};
PsColourCube ps_colour_cube(bool all_over)
{
    PsColourCube c;
    c.mesh = ps_grid_cube(30., 30);
    const TriangleMesh tm(c.mesh);
    TriangleSelector   sel(tm);
    for (int i = 0; i < int(c.mesh.indices.size()); ++i) {
        const Vec3d n = its_face_normal(c.mesh, i).cast<double>();
        const Vec3i32& t = c.mesh.indices[i];
        const Vec3d    g = (c.mesh.vertices[t[0]] + c.mesh.vertices[t[1]] + c.mesh.vertices[t[2]]).cast<double>() / 3.;
        if (n.z() > 0.9)
            sel.set_facet(i, EnforcerBlockerType::Extruder2);
        else if (n.x() > 0.9 && g.z() > -5.)
            sel.set_facet(i, EnforcerBlockerType::Extruder3);
        else if (n.y() < -0.9 && g.x() > 0. && g.x() < 1. && g.z() > 0. && g.z() < 1.)
            sel.set_facet(i, EnforcerBlockerType::Extruder4);
        else if (n.x() < -0.9)
            sel.set_facet(i, EnforcerBlockerType::Extruder1);
        else if (all_over)
            sel.set_facet(i, EnforcerBlockerType::Extruder5);
    }
    c.paint = sel.serialize();
    return c;
}

} // namespace

TEST_CASE("Paint split R4: every colour makes one region per colour patch, without the part's own filament", "[PaintSplit]")
{
    const PsColourCube c = ps_colour_cube(false);
    const TriangleMesh tm(c.mesh);

    // The gizmo's mask: every painted state but Extruder1, as one state.
    const auto one = paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::Extruder1, true);
    CHECK_THAT(paint_split_mask_area(tm, one), WithinRel(1501., 1e-6));
    // As one state the touching top and side are one region (the plain mask's rule), the speck another.
    const PaintSplitRegion merged = paint_split_region(c.mesh, one);
    REQUIRE(merged.error == PaintSplitError::None);
    CHECK(merged.num_components() == 2);

    // By colour: the top and the side are two regions with their filaments; the speck stays with the rest.
    PaintSplitRegionParams rp;
    rp.by_colour = true;
    const auto             multi = paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::Extruder1, false);
    const PaintSplitRegion r     = paint_split_region(c.mesh, multi, rp);
    REQUIRE(r.error == PaintSplitError::None);
    REQUIRE(r.num_components() == 2);
    REQUIRE(r.comp_state.size() == 2);
    CHECK(r.specks_dropped == 1);
    CHECK(r.body_state == 0);
    std::map<int, double> area_by_state;
    for (size_t k = 0; k < 2; ++k) {
        CHECK(r.component_ok(int(k)));
        area_by_state[r.comp_state[k]] = r.area[k];
    }
    REQUIRE(area_by_state.count(2) == 1);
    REQUIRE(area_by_state.count(3) == 1);
    CHECK_THAT(area_by_state[2], WithinRel(900., 1e-6));
    CHECK_THAT(area_by_state[3], WithinRel(600., 1e-6));

    // Only the part's own filament painted: nothing to select.
    TriangleSelector only_base(tm);
    for (int i = 0; i < int(c.mesh.indices.size()); ++i)
        if (its_face_normal(c.mesh, i).x() < -0.9f)
            only_base.set_facet(i, EnforcerBlockerType::Extruder1);
    CHECK(paint_split_every_colour_mask(tm, only_base.serialize(), EnforcerBlockerType::Extruder1, true).triangles_to_split.empty());
}

TEST_CASE("Paint split R4: a part painted all over keeps its biggest colour patch as the body", "[PaintSplit]")
{
    const PsColourCube c = ps_colour_cube(true);
    const TriangleMesh tm(c.mesh);
    PaintSplitRegionParams rp;
    rp.by_colour = true;
    // NONE as the base keeps every state: no surface is left unselected.
    const PaintSplitRegion r = paint_split_region(c.mesh, paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::NONE, false), rp);
    REQUIRE(r.error == PaintSplitError::None);
    // Extruder5 (2999 mm2, the bottom and three sides) is the biggest patch and stays; the speck stays too.
    CHECK(r.body_state == 5);
    CHECK(r.specks_dropped == 1);
    REQUIRE(r.num_components() == 3);
    std::set<int> states(r.comp_state.begin(), r.comp_state.end());
    CHECK(states == std::set<int>{ 1, 2, 3 });
}

TEST_CASE("Paint split R4: touching colour patches come off in one pass, each its own closed piece", "[PaintSplit][slow]")
{
    const PsColourCube     c = ps_colour_cube(false);
    const TriangleMesh     tm(c.mesh);
    PaintSplitRegionParams rp;
    rp.by_colour = true;
    const PaintSplitRegion r = paint_split_region(c.mesh, paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::Extruder1, false), rp);
    REQUIRE(r.error == PaintSplitError::None);
    const std::vector<int> comps = paint_split_pass_components(r);
    REQUIRE(comps.size() == 2);
    PaintSplitSkinParams sp;
    sp.voxel = 0.5;
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(c.mesh, r, comps, sp);
    REQUIRE(m.ok());
    REQUIRE(m.pieces.size() == 2);
    double sum = m.body_volume + m.loose_volume;
    for (size_t k = 0; k < 2; ++k) {
        CAPTURE(k, m.piece_volume[k]);
        ps_require_closed(m.pieces[k]);
        CHECK(its_number_of_patches(m.pieces[k]) == 1);
        // Each piece is a real wedge under its patch, not a film.
        CHECK(m.piece_volume[k] > 500.);
        sum += m.piece_volume[k];
    }
    CHECK_THAT(sum, WithinRel(m.source_volume, 1e-5));
    // No slivers where the two claims meet.
    for (const indexed_triangle_set& l : m.loose)
        CHECK(std::abs(its_volume(l)) > 1.);
    WARN("every colour: pieces " << m.piece_volume[0] << " + " << m.piece_volume[1] << " mm3, body " << m.body_volume << " mm3, "
                                 << m.loose.size() << " rest piece(s)");
}

// The R4 knob measurement (run by hand): what Advanced's "Smooth along the skin" and "Fused-neighbour cone" change. Per
// region and setting: how far the cut face moves against the defaults (mean, 95th percentile, max, share of its vertices
// moved over 0.1 and 0.2 mm), the roughness next to the skin and the claim's time. Always on the R2 wavy band and the R3
// fused leg; with PAINT_SPLIT_GRINCH also on the owner's figure's biggest colour patches (PAINT_SPLIT_KNOBS_N, default 6).
namespace {
void ps_measure_knobs(const std::string& name, const indexed_triangle_set& mesh, const PaintSplitRegion& r, int comp)
{
    const PaintSplitPart part = paint_split_prepare_part(mesh);
    if (!part.ok) {
        WARN(name << ": the part could not be prepared");
        return;
    }
    const AABBMesh skin_tree(part.mesh);
    struct Setting { const char* name; double skin; double cone; };
    const std::vector<Setting> settings = { { "default (skin 0.75, cone 75)", 0.75, 75. },
                                            { "skin 0", 0., 75. }, { "skin 0.5", 0.5, 75. }, { "skin 1", 1., 75. },
                                            { "cone 30", 0.75, 30. }, { "cone 120", 0.75, 120. }, { "cone 179", 0.75, 179. },
                                            { "cone off (180)", 0.75, 180. } };
    indexed_triangle_set      base_face;
    std::unique_ptr<AABBMesh> base_tree;
    for (const Setting& st : settings) {
        PaintSplitSkinParams p;
        p.skin_smoothing = st.skin;
        p.cone_deg       = st.cone;
        const auto                              t0    = std::chrono::steady_clock::now();
        const PaintSplitClaim                   cl    = paint_split_nearest_cutter(part, r, comp, p);
        const double                            secs  = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        const std::vector<indexed_triangle_set> faces = paint_split_claim_cut_surfaces(part.mesh, { &cl });
        const indexed_triangle_set              face  = faces.empty() ? indexed_triangle_set() : faces.front();
        const double rough_skin = ps_roughness_band(face, skin_tree, 0., 0.3), rough_near = ps_roughness_band(face, skin_tree, 0.3, 1.);
        if (!base_tree) {
            base_face = face;
            if (base_face.indices.empty()) {
                WARN(name << ": no cut face");
                return;
            }
            base_tree = std::make_unique<AABBMesh>(base_face);
            WARN(name << " " << st.name << ": face " << face.indices.size() << " tris, roughness 0-0.3 mm " << rough_skin << " deg, 0.3-1 mm "
                      << rough_near << " deg, voxel " << cl.stats.voxel << " / " << cl.stats.near_skin_voxel << " mm, " << secs << " s");
            continue;
        }
        std::vector<double> d;
        d.reserve(face.vertices.size());
        for (const Vec3f& v : face.vertices)
            d.push_back(std::sqrt(base_tree->squared_distance(v.cast<double>())));
        std::sort(d.begin(), d.end());
        double sum = 0.;
        size_t over01 = 0, over02 = 0;
        for (double x : d) {
            sum += x;
            over01 += x > 0.1;
            over02 += x > 0.2;
        }
        const double n = double(std::max<size_t>(1, d.size()));
        WARN(name << " " << st.name << ": moved mean " << (d.empty() ? 0. : sum / n) << " mm, p95 " << (d.empty() ? 0. : d[size_t(0.95 * (n - 1))])
                  << " mm, max " << (d.empty() ? 0. : d.back()) << " mm; " << 100. * double(over01) / n << " % over 0.1 mm, "
                  << 100. * double(over02) / n << " % over 0.2 mm; roughness 0-0.3 mm " << rough_skin << " deg, 0.3-1 mm " << rough_near
                  << " deg; " << secs << " s");
    }
}
} // namespace

TEST_CASE("Paint split R4: Advanced knob measurement", "[.][PaintSplitKnobs]")
{
    {
        // R2's wavy band round a cylinder (the skin smoothing fixture).
        const indexed_triangle_set cyl = ps_ring_cylinder(10., 0., 40., 40, 48);
        const PaintSplitRegion     r   = paint_split_region(cyl, ps_mask_where(cyl, [](int, const Vec3d& g) {
            const double th = std::atan2(g.y(), g.x());
            return std::hypot(g.x(), g.y()) > 5. && g.z() > 16. + 2. * std::sin(3. * th) && g.z() < 24.;
        }));
        REQUIRE(r.error == PaintSplitError::None);
        ps_measure_knobs("band", cyl, r, 0);
    }
    {
        // R3's leg fused into a sack (the cone fixture).
        const PsFusedLeg f = ps_fused_leg();
        ps_measure_knobs("fused leg", f.mesh, f.region, f.comp);
    }
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0)
        return;
    const char*  nenv = std::getenv("PAINT_SPLIT_KNOBS_N");
    const size_t nmax = nenv != nullptr && *nenv != 0 ? size_t(std::atoi(nenv)) : 6;
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const ModelVolume*        mv    = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() &&
                (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mv = v;
    REQUIRE(mv != nullptr);
    const TriangleMesh&                           tm    = mv->mesh();
    const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
    WARN("facets " << tm.its.indices.size() << ", open edges " << its_num_open_edges(tm.its));

    // The biggest connected patches of every colour (what Pick colour takes per click).
    struct Patch { double area; int state; TriangleSelector::TriangleSplittingData mask; };
    std::vector<Patch> patches;
    {
        TriangleSelector sel(tm);
        sel.deserialize(paint, true);
        std::vector<char> covered(tm.its.indices.size(), 0);
        for (size_t s = 1; s < paint.used_states.size(); ++s) {
            if (!paint.used_states[s])
                continue;
            std::vector<int>           src;
            const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
            for (size_t i = 0; i < leaves.indices.size(); ++i) {
                if (src[i] < 0 || covered[size_t(src[i])])
                    continue;
                const Vec3i32& t    = leaves.indices[i];
                const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
                const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
                TriangleSelector m(tm);
                m.deserialize(mask, true);
                std::vector<int> msrc;
                m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                for (int f : msrc)
                    if (f >= 0)
                        covered[size_t(f)] = 1;
                const double a = paint_split_mask_area(tm, mask);
                if (a >= 100.)
                    patches.push_back({ a, int(s), mask });
            }
        }
    }
    std::sort(patches.begin(), patches.end(), [](const Patch& a, const Patch& b) { return a.area > b.area; });
    if (patches.size() > nmax)
        patches.resize(nmax);
    REQUIRE(!patches.empty());
    for (size_t ri = 0; ri < patches.size(); ++ri) {
        const PaintSplitRegion r = paint_split_region(tm.its, patches[ri].mask);
        if (r.error != PaintSplitError::None || r.num_components() == 0) {
            std::string why;
            try {
                extract_color_patches(tm.its, patches[ri].mask);
            } catch (const std::exception& e) {
                why = e.what();
            }
            WARN("region " << ri + 1 << ": " << paint_split_error_message(r.error) << " (" << why << "; repair needed " << r.repair.needed
                           << ", ok " << r.repair.ok << ", non-manifold edges " << r.repair.nonmanifold_edges << ")");
            continue;
        }
        int comp = 0;
        for (int k = 1; k < int(r.num_components()); ++k)
            if (r.area[size_t(k)] > r.area[size_t(comp)])
                comp = k;
        ps_measure_knobs("grinch region " + std::to_string(ri + 1) + " (state " + std::to_string(patches[ri].state) + ", " +
                             std::to_string(int(patches[ri].area)) + " mm2, " + std::to_string(r.loops[size_t(comp)].size()) + " edges)",
                         tm.its, r, comp);
    }
}

// ============================================================================================ Rust worker P0 (spike)
// tests/design_paint_split_rust_worker.md P0: fixtures for the out-of-process Rust spike (tools/paint_split_worker) and
// the C++ reference outputs its oracle compares with. Both cases are hidden and only write files; no shipped behaviour
// changes.
//   PSW_DUMP_DIR=<dir> [PAINT_SPLIT_GRINCH=<3mf>]  libslic3r_tests "[PaintSplitWorkerDump]"
//       writes <dir>/<fixture>/{part.psm, surface.psm, manifest.json}
//   PSW_FIXTURE=<dir>/<fixture> PSW_OUT=<name>       libslic3r_tests "[PaintSplitWorkerRef]"
//       runs paint_split_assign_nearest_multi once on that fixture and writes <fixture>/<name>/ (claims, pieces, body,
//       loose as .psm with attribute -1 = cut face, 0 = source skin, and result.json with times and peak RSS)
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif
#include <boost/crc.hpp>
#include <nlohmann/json.hpp>

namespace {

// .psm (design 1.2): magic PSM1, version 1, nv, nf, flags (bit 0 = per-facet i32 attribute), nv x 3 f32, nf x 3 u32,
// [nf x i32], crc32 of everything before it.
void psw_write_psm(const std::string& path, const indexed_triangle_set& its, const std::vector<int32_t>* attr)
{
    std::vector<unsigned char> buf;
    auto put = [&buf](const void* p, size_t n) { buf.insert(buf.end(), (const unsigned char*) p, (const unsigned char*) p + n); };
    const uint32_t ver = 1, nv = uint32_t(its.vertices.size()), nf = uint32_t(its.indices.size()), flags = attr != nullptr ? 1u : 0u;
    put("PSM1", 4);
    put(&ver, 4), put(&nv, 4), put(&nf, 4), put(&flags, 4);
    for (const Vec3f& v : its.vertices)
        put(v.data(), 12);
    for (const Vec3i32& t : its.indices) {
        const uint32_t q[3] = { uint32_t(t[0]), uint32_t(t[1]), uint32_t(t[2]) };
        put(q, 12);
    }
    if (attr != nullptr) {
        REQUIRE(attr->size() == its.indices.size());
        put(attr->data(), attr->size() * 4);
    }
    boost::crc_32_type crc;
    crc.process_bytes(buf.data(), buf.size());
    const uint32_t c = crc.checksum();
    put(&c, 4);
    std::ofstream f(path, std::ios::binary);
    f.write((const char*) buf.data(), std::streamsize(buf.size()));
    REQUIRE(f.good());
}

bool psw_read_psm(const std::string& path, indexed_triangle_set& its, std::vector<int32_t>& attr)
{
    std::ifstream f(path, std::ios::binary);
    std::vector<unsigned char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (buf.size() < 24 || std::memcmp(buf.data(), "PSM1", 4) != 0)
        return false;
    boost::crc_32_type crc;
    crc.process_bytes(buf.data(), buf.size() - 4);
    uint32_t stored;
    std::memcpy(&stored, buf.data() + buf.size() - 4, 4);
    if (stored != crc.checksum())
        return false;
    uint32_t h[4];
    std::memcpy(h, buf.data() + 4, 16);
    const uint32_t nv = h[1], nf = h[2], flags = h[3];
    size_t o = 20;
    its.vertices.resize(nv);
    std::memcpy(its.vertices.data(), buf.data() + o, size_t(nv) * 12), o += size_t(nv) * 12;
    its.indices.resize(nf);
    for (uint32_t i = 0; i < nf; ++i, o += 12) {
        uint32_t q[3];
        std::memcpy(q, buf.data() + o, 12);
        its.indices[i] = Vec3i32(int(q[0]), int(q[1]), int(q[2]));
    }
    attr.clear();
    if (flags & 1u) {
        attr.resize(nf);
        std::memcpy(attr.data(), buf.data() + o, size_t(nf) * 4);
    }
    return true;
}

nlohmann::json psw_skin_json(const PaintSplitSkinParams& s)
{
    return { { "depth", s.depth },           { "voxel", s.voxel },
             { "smoothing", s.smoothing },   { "max_cells", s.max_cells },
             { "skin_refine", s.skin_refine }, { "root_iterations", s.root_iterations },
             { "allow_complement", s.allow_complement }, { "simplify", s.simplify },
             { "skin_smoothing", s.skin_smoothing }, { "skin_pin", s.skin_pin },
             { "skin_ramp", s.skin_ramp },   { "skin_extra_passes", s.skin_extra_passes },
             { "cone_deg", s.cone_deg },     { "cone_normal_mm", s.cone_normal_mm },
             { "cone_ramp", s.cone_ramp } };
}

PaintSplitSkinParams psw_skin_from(const nlohmann::json& j)
{
    PaintSplitSkinParams s;
    s.depth             = j.at("depth").get<double>();
    s.voxel             = j.at("voxel").get<double>();
    s.smoothing         = j.at("smoothing").get<double>();
    s.max_cells         = j.at("max_cells").get<size_t>();
    s.skin_refine       = j.at("skin_refine").get<int>();
    s.root_iterations   = j.at("root_iterations").get<int>();
    s.allow_complement  = j.at("allow_complement").get<bool>();
    s.simplify          = j.at("simplify").get<double>();
    s.skin_smoothing    = j.at("skin_smoothing").get<double>();
    s.skin_pin          = j.at("skin_pin").get<double>();
    s.skin_ramp         = j.at("skin_ramp").get<double>();
    s.skin_extra_passes = j.at("skin_extra_passes").get<int>();
    s.cone_deg          = j.at("cone_deg").get<double>();
    s.cone_normal_mm    = j.at("cone_normal_mm").get<double>();
    s.cone_ramp         = j.at("cone_ramp").get<double>();
    return s;
}

// One fixture: the part (prepared, cut frame), the region (cut frame) and the components of one pass.
void psw_dump_fixture(const std::string& root, const std::string& name, const indexed_triangle_set& mesh, const PaintSplitRegion& region,
                      std::vector<int> comps, const PaintSplitSkinParams& skin, const std::string& note)
{
    REQUIRE(region.error == PaintSplitError::None);
    if (comps.empty())
        for (int c = 0; c < int(region.num_components()); ++c)
            if (region.component_ok(c))
                comps.push_back(c);
    const PaintSplitPart part = paint_split_prepare_part(mesh);
    REQUIRE(part.ok);
    const std::string dir = root + "/" + name;
    boost::filesystem::create_directories(dir);
    psw_write_psm(dir + "/part.psm", part.mesh, nullptr);
    std::vector<int32_t> fc(region.facet_comp.begin(), region.facet_comp.end());
    psw_write_psm(dir + "/surface.psm", region.surface, &fc);
    nlohmann::json j;
    j["format"]       = "paint_split_worker_fixture";
    j["version"]      = 1;
    j["name"]         = name;
    j["note"]         = note;
    j["units"]        = "mm";
    j["frame"]        = "cut";
    j["part"]         = "part.psm";
    j["surface"]      = "surface.psm";
    j["part_repaired"] = part.repair.needed;
    j["comps"]        = comps;
    j["skin"]         = psw_skin_json(skin);
    nlohmann::json comp_j = nlohmann::json::array();
    for (size_t c = 0; c < region.num_components(); ++c) {
        nlohmann::json loops = nlohmann::json::array();
        for (const PaintSplitLoop& l : region.loops[c]) {
            nlohmann::json pts = nlohmann::json::array();
            for (const DrawCutSample& s : l.pts)
                pts.push_back({ s.pos.x(), s.pos.y(), s.pos.z() });
            loops.push_back(pts);
        }
        comp_j.push_back({ { "area", region.area[c] }, { "ok", region.component_ok(int(c)) }, { "loops", loops } });
    }
    j["components"] = comp_j;
    std::ofstream(dir + "/manifest.json") << j.dump(1);
    WARN("fixture " << name << ": part " << part.mesh.indices.size() << " facets (repaired " << part.repair.needed << "), surface "
                    << region.surface.indices.size() << " facets, " << region.num_components() << " components, " << comps.size()
                    << " cut");
}

double psw_peak_rss_mb()
{
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS pmc;
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
        return double(pmc.PeakWorkingSetSize) / (1024. * 1024.);
#endif
    return 0.;
}

} // namespace

TEST_CASE("Paint split worker P0: dump fixtures", "[.][PaintSplitWorkerDump]")
{
    const char* root_c = std::getenv("PSW_DUMP_DIR");
    if (root_c == nullptr || *root_c == 0) {
        WARN("PSW_DUMP_DIR not set");
        return;
    }
    const std::string          root(root_c);
    const PaintSplitSkinParams skin; // the shipped defaults (voxel 0 = 0.6 mm, Depth Unlimited, cone 75)
    const char*                only_c = std::getenv("PSW_DUMP_ONLY"); // "grinch": skip the synthetic fixtures
    const bool                 synthetic = only_c == nullptr || std::string(only_c) != "grinch";

    // 1. Two bands round a cylinder and its top cap: three components in one pass (one-pass exclusions).
    if (synthetic) {
        const PsThreeRegions f = ps_three_regions();
        psw_dump_fixture(root, "cyl3", f.cyl, f.region, { 0, 1, 2 }, skin, "ps_three_regions: two bands and the top cap, one pass");
        // 5. The already-split body (re-split, design fixture 5): the C++ body of that pass, a new band painted on it.
        const PaintSplitMultiPieces mp = paint_split_assign_nearest_multi(f.cyl, f.region, { 0, 1, 2 }, skin);
        REQUIRE(mp.ok());
        const auto band = ps_mask_where(mp.body, [](int, const Vec3d& g) {
            return std::hypot(g.x(), g.y()) > 9.9 && g.z() > 3. && g.z() < 8.;
        });
        const PaintSplitRegion rr = paint_split_region(mp.body, band);
        if (rr.error == PaintSplitError::None && rr.num_components() > 0)
            psw_dump_fixture(root, "resplit", mp.body, rr, {}, skin, "cyl3's C++ body, re-split by a band at z 3..8");
        else
            WARN("resplit: paint_split_region refused the C++ body: " << paint_split_error_message(rr.error) << " (P-1)");
    }
    // 2. A leg fused into a sack: the paint line in the crease (the R3 cone gate).
    if (synthetic) {
        const PsFusedLeg f = ps_fused_leg();
        psw_dump_fixture(root, "fused_leg", f.mesh, f.region, { f.comp }, skin, "ps_fused_leg: leg fused into a sack, paint line in the crease");
    }
    // 3. The figure with a ponytail, the head painted (a hard-surface-ish union of primitives).
    if (synthetic) {
        const indexed_triangle_set fig  = ps_figure(true);
        const auto                 mask = ps_mask_sphere(fig, PS_HEAD_C, PS_HEAD_R);
        psw_dump_fixture(root, "figure_head", fig, paint_split_region(fig, mask), {}, skin, "ps_figure(ponytail): the head painted");
    }
    // 4. A fine sphere (about 160k facets) with a thin band round its equator and a cap: a mid-size benchmark.
    if (synthetic) {
        const indexed_triangle_set sp   = its_make_sphere(30., 2. * PS_PI / 400.);
        const auto                 mask = ps_mask_where(sp, [](int, const Vec3d& g) { return std::abs(g.z()) < 2.5 || g.z() > 24.; });
        psw_dump_fixture(root, "sphere_band", sp, paint_split_region(sp, mask), {}, skin, "sphere r 30, a 5 mm equator band and a cap");
    }
    // 6. The owner's figure (PAINT_SPLIT_GRINCH): the one-pass union mask of [PaintSplitGrinchApply], in the cut frame.
    if (const char* path = std::getenv("PAINT_SPLIT_GRINCH"); path != nullptr && *path != 0) {
        DynamicPrintConfig        config;
        ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
        Model model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
        ModelObject* src_obj = nullptr;
        int          src_vol = -1;
        for (ModelObject* o : model.objects)
            for (size_t i = 0; i < o->volumes.size(); ++i) {
                const ModelVolume* v = o->volumes[i];
                if (v->is_model_part() && !v->mmu_segmentation_facets.empty() &&
                    (src_vol < 0 || v->mesh().its.indices.size() > src_obj->volumes[size_t(src_vol)]->mesh().its.indices.size()))
                    src_obj = o, src_vol = int(i);
            }
        REQUIRE(src_obj != nullptr);
        const ModelVolume*                            mv    = src_obj->volumes[size_t(src_vol)];
        const TriangleMesh&                           tm    = mv->mesh();
        const TriangleSelector::TriangleSplittingData paint = mv->mmu_segmentation_facets.get_data();
        const Transform3d to_cut = src_obj->instances.front()->get_transformation().get_matrix_no_offset() * mv->get_matrix();
        std::vector<TriangleSelector::TriangleSplittingData> masks;
        const char*  ml        = std::getenv("PSW_GRINCH_MIN_LOOPS");
        const size_t min_loops = ml != nullptr && *ml != 0 ? size_t(std::atoi(ml)) : 1;
        size_t       rejected[4] = { 0, 0, 0, 0 };
        std::map<int, size_t> refused_by; // PaintSplitError -> patches
        const bool facets_only = std::getenv("PSW_GRINCH_FACETS") != nullptr;
        if (!facets_only) {
            TriangleSelector sel(tm);
            sel.deserialize(paint, true);
            std::vector<char> covered(tm.its.indices.size(), 0);
            for (size_t s = 0; s < paint.used_states.size(); ++s) {
                if (!paint.used_states[s])
                    continue;
                std::vector<int>           src;
                const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(s), &src);
                for (size_t i = 0; i < leaves.indices.size(); ++i) {
                    if (src[i] < 0 || covered[size_t(src[i])])
                        continue;
                    const Vec3i32& t    = leaves.indices[i];
                    const Vec3f    hit  = (leaves.vertices[t[0]] + leaves.vertices[t[1]] + leaves.vertices[t[2]]) / 3.f;
                    const auto     mask = paint_split_pick(tm, paint, TriangleSelector::TriangleSplittingData(), src[i], hit, false);
                    TriangleSelector m(tm);
                    m.deserialize(mask, true);
                    std::vector<int> msrc;
                    m.get_facets_strict(EnforcerBlockerType::ENFORCER, &msrc);
                    for (int f : msrc)
                        if (f >= 0)
                            covered[size_t(f)] = 1;
                    const PaintSplitRegion r = paint_split_region(tm.its, mask);
                    // Any closed patch of 100 mm2 or more (the loops harness also asked for two edges, which the owner's
                    // current file no longer has: [PaintSplitGrinchApply] finds 0 regions on it).
                    if (r.error != PaintSplitError::None || r.num_components() != 1 || r.loops[0].size() < min_loops || r.area[0] < 100.) {
                        ++rejected[r.error != PaintSplitError::None ? 0 : r.num_components() != 1 ? 1 : r.loops[0].size() < min_loops ? 2 : 3];
                        if (r.error != PaintSplitError::None)
                            ++refused_by[int(r.error)];
                        continue;
                    }
                    masks.push_back(mask);
                }
            }
        }
        WARN("grinch: " << masks.size() << " patches kept; rejected: " << rejected[0] << " refused, " << rejected[1] << " not one component, "
                        << rejected[2] << " too few edges, " << rejected[3] << " under 100 mm2");
        for (const auto& [e, n] : refused_by)
            WARN("grinch: " << n << " patches refused by paint_split_region: " << paint_split_error_message(PaintSplitError(e)) << " (code " << e << ")");
        if (masks.empty()) {
            // paint_split_region refuses every patch of the current file (P-1: extract_color_patches). The engine only needs a
            // closed part and a per-facet component labelling, so label the part's own facets by the painted state covering
            // most of each, and take the three biggest same-colour patches (100 mm2 or more) other than the biggest one.
            TriangleMesh in_cut(tm);
            in_cut.transform(to_cut, true);
            const size_t        nf = tm.its.indices.size();
            std::vector<int>    fstate(nf, 0);
            std::vector<double> best(nf, 0.);
            TriangleSelector    sel(tm);
            sel.deserialize(paint, true);
            for (size_t st = 0; st < paint.used_states.size(); ++st) {
                if (!paint.used_states[st])
                    continue;
                std::vector<int>           src;
                const indexed_triangle_set leaves = sel.get_facets_strict(EnforcerBlockerType(st), &src);
                std::vector<double>        acc(nf, 0.);
                for (size_t i = 0; i < leaves.indices.size(); ++i)
                    if (src[i] >= 0)
                        acc[size_t(src[i])] += ps_facet_area(leaves, int(i));
                for (size_t f = 0; f < nf; ++f)
                    if (acc[f] > best[f])
                        best[f] = acc[f], fstate[f] = int(st);
            }
            indexed_triangle_set  fixed;
            std::vector<int>      old_to_new;
            PaintSplitRepairStats rs;
            REQUIRE(paint_split_repair(in_cut.its, fixed, &old_to_new, rs));
            const indexed_triangle_set& surf = rs.needed ? fixed : in_cut.its;
            std::vector<int>            state(surf.indices.size(), -1);
            for (size_t f = 0; f < nf; ++f)
                if (!rs.needed)
                    state[f] = fstate[f];
                else if (old_to_new[f] >= 0)
                    state[size_t(old_to_new[f])] = fstate[f];
            // Same-state patches, connected across edges.
            std::map<std::pair<int, int>, std::vector<int>> efaces;
            for (int f = 0; f < int(surf.indices.size()); ++f)
                for (int q = 0; q < 3; ++q) {
                    int a = surf.indices[f][q], b = surf.indices[f][(q + 1) % 3];
                    efaces[{ std::min(a, b), std::max(a, b) }].push_back(f);
                }
            std::vector<std::vector<int>> nb(surf.indices.size());
            for (const auto& [e, fs] : efaces)
                for (int x : fs)
                    for (int y : fs)
                        if (x != y && state[size_t(x)] == state[size_t(y)] && state[size_t(x)] >= 0)
                            nb[size_t(x)].push_back(y);
            std::vector<int>    patch(surf.indices.size(), -1);
            std::vector<double> parea;
            for (int f0 = 0; f0 < int(surf.indices.size()); ++f0) {
                if (patch[size_t(f0)] >= 0 || state[size_t(f0)] < 0)
                    continue;
                const int        id = int(parea.size());
                double           a  = 0.;
                std::vector<int> stack{ f0 };
                patch[size_t(f0)] = id;
                while (!stack.empty()) {
                    const int f = stack.back();
                    stack.pop_back();
                    a += ps_facet_area(surf, f);
                    for (int g : nb[size_t(f)])
                        if (patch[size_t(g)] < 0)
                            patch[size_t(g)] = id, stack.push_back(g);
                }
                parea.push_back(a);
            }
            std::vector<int> order(parea.size());
            for (size_t i = 0; i < order.size(); ++i)
                order[i] = int(i);
            std::sort(order.begin(), order.end(), [&](int x, int y) { return parea[size_t(x)] > parea[size_t(y)]; });
            PaintSplitRegion fr;
            fr.surface = surf;
            fr.facet_comp.assign(surf.indices.size(), -1);
            for (size_t k = 1; k < order.size() && fr.area.size() < 3; ++k) {
                if (parea[size_t(order[k])] < 100.)
                    break;
                const int c = int(fr.area.size());
                for (size_t f = 0; f < surf.indices.size(); ++f)
                    if (patch[f] == order[k])
                        fr.facet_comp[f] = c;
                fr.area.push_back(parea[size_t(order[k])]);
                fr.comp_error.push_back(PaintSplitError::None);
                fr.loops.emplace_back();
                fr.holes_filled.push_back(0);
            }
            WARN("grinch: " << parea.size() << " same-colour facet patches; the biggest " << (parea.empty() ? 0. : parea[size_t(order[0])])
                            << " mm2 is left whole; cut " << fr.area.size() << " (repair needed " << rs.needed << ")");
            REQUIRE(!fr.area.empty());
            psw_dump_fixture(root, "grinch", surf, fr, {}, skin,
                             "owner's paintsplit_grinch.3mf: per-facet colour patches (paint_split_region refuses the file, P-1)");
            return;
        }
        auto all = masks.front();
        size_t picked = 1;
        for (size_t k = 1; k < masks.size(); ++k) {
            const auto             trial = paint_split_mask_combine(tm, all, masks[k], PaintSplitMaskOp::Union);
            const PaintSplitRegion tr    = paint_split_region(tm.its, trial);
            if (tr.error == PaintSplitError::None && tr.num_components() == picked + 1)
                all = trial, ++picked;
        }
        PaintSplitRegion ur = paint_split_region(tm.its, all);
        REQUIRE(ur.error == PaintSplitError::None);
        paint_split_transform(ur, to_cut);
        TriangleMesh in_cut(tm);
        in_cut.transform(to_cut, true);
        psw_dump_fixture(root, "grinch", in_cut.its, ur, {}, skin, "owner's paintsplit_grinch.3mf, the one-pass union mask");
    }
}

TEST_CASE("Paint split worker P0: C++ reference run", "[.][PaintSplitWorkerRef]")
{
    const char* fx_c  = std::getenv("PSW_FIXTURE");
    const char* out_c = std::getenv("PSW_OUT");
    if (fx_c == nullptr || *fx_c == 0 || out_c == nullptr || *out_c == 0) {
        WARN("PSW_FIXTURE / PSW_OUT not set");
        return;
    }
    const auto        t_proc = std::chrono::steady_clock::now();
    const std::string fx(fx_c), out = fx + "/" + out_c;
    nlohmann::json    man;
    std::ifstream(fx + "/manifest.json") >> man;
    indexed_triangle_set part, surface;
    std::vector<int32_t> none, fc;
    REQUIRE(psw_read_psm(fx + "/part.psm", part, none));
    REQUIRE(psw_read_psm(fx + "/surface.psm", surface, fc));
    PaintSplitRegion region;
    region.surface = surface;
    region.facet_comp.assign(fc.begin(), fc.end());
    for (const auto& c : man["components"]) {
        region.area.push_back(c["area"].get<double>());
        region.comp_error.push_back(c["ok"].get<bool>() ? PaintSplitError::None : PaintSplitError::NoBoundary);
        region.loops.emplace_back();
        region.holes_filled.push_back(0);
    }
    const std::vector<int>     comps = man["comps"].get<std::vector<int>>();
    const PaintSplitSkinParams skin  = psw_skin_from(man["skin"]);
    const double               load_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_proc).count();

    const auto                  t0  = std::chrono::steady_clock::now();
    const PaintSplitMultiPieces mp  = paint_split_assign_nearest_multi(part, region, comps, skin);
    const double                eng = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    const double                peak = psw_peak_rss_mb();

    boost::filesystem::create_directories(out);
    nlohmann::json r;
    r["engine"]   = "cpp";
    r["error"]    = int(mp.error);
    r["error_message"] = mp.ok() ? "" : paint_split_error_message(mp.error);
    r["bad_index"] = mp.bad_index;
    r["engine_s"] = eng;
    r["load_s"]   = load_s;
    r["peak_rss_mb"] = peak;
    r["source_volume"] = mp.source_volume;
    r["body_volume"]   = mp.body_volume;
    r["loose_volume"]  = mp.loose_volume;
    r["piece_volume"]  = mp.piece_volume;
    r["returned_components"] = mp.returned_components;
    nlohmann::json w = nlohmann::json::array();
    for (PaintSplitWarning x : mp.warnings)
        w.push_back(int(x));
    r["warnings"] = w;
    r["times_total"] = { { "repair", mp.total.repair }, { "field", mp.total.field }, { "mesh", mp.total.mesh }, { "smooth", mp.total.smooth }, { "cut", mp.total.cut } };
    nlohmann::json per = nlohmann::json::array();
    for (size_t k = 0; k < mp.times.size(); ++k) {
        const PaintSplitClaimStats& c = mp.claims[k];
        per.push_back({ { "field", mp.times[k].field }, { "mesh", mp.times[k].mesh }, { "smooth_import", mp.times[k].smooth }, { "cut", mp.times[k].cut },
                        { "voxel", c.voxel }, { "near_skin_voxel", c.near_skin_voxel }, { "complement", c.complement },
                        { "cells", c.cells }, { "samples", c.samples }, { "queries", c.queries }, { "triangles", c.triangles },
                        { "simplified", c.simplified }, { "closure", c.closure } });
    }
    r["per_comp"] = per;
    auto attr_of = [](const std::vector<uint8_t>& from) {
        std::vector<int32_t> a(from.size());
        for (size_t i = 0; i < from.size(); ++i)
            a[i] = from[i] ? 0 : -1;
        return a;
    };
    if (mp.ok()) {
        for (size_t k = 0; k < mp.pieces.size(); ++k) {
            const auto a = attr_of(mp.pieces_from_source[k]);
            psw_write_psm(out + "/piece_" + std::to_string(k) + ".psm", mp.pieces[k], &a);
        }
        const auto ab = attr_of(mp.body_from_source);
        psw_write_psm(out + "/body.psm", mp.body, &ab);
        for (size_t i = 0; i < mp.loose.size(); ++i) {
            const auto a = attr_of(mp.loose_from_source[i]);
            psw_write_psm(out + "/loose_" + std::to_string(i) + ".psm", mp.loose[i], &a);
        }
        r["pieces"] = mp.pieces.size();
        r["loose"]  = mp.loose.size();
        // The claims themselves (before the booleans), to tell a field-port difference from a Manifold one.
        const PaintSplitPart pp = paint_split_prepare_part(part);
        for (size_t k = 0; k < comps.size(); ++k) {
            const PaintSplitClaim c = paint_split_nearest_cutter(pp, region, comps[k], paint_split_pass_params(skin, comps, k));
            psw_write_psm(out + "/claim_" + std::to_string(k) + ".psm", c.mesh, nullptr);
            r["per_comp"][k]["claim_complement"] = c.complement;
        }
    }
    r["process_s"] = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_proc).count();
    std::ofstream(out + "/result.json") << r.dump(1);
    WARN("C++ reference " << fx << ": " << (mp.ok() ? "ok" : paint_split_error_message(mp.error)) << ", engine " << eng << " s, peak RSS "
                          << peak << " MB, " << mp.pieces.size() << " pieces, " << mp.loose.size() << " loose");
    CHECK(mp.ok());
}

// ------------------------------------------------------------------------------------------- re-split (P-1)
// tests/design_paint_split_rust_worker.md P-1: a body an earlier Paint Split exported from Manifold is closed by its
// indices but keeps vertices Manifold held apart in doubles that round to one float. extract_color_patches() used to
// weld those by position, which pinched the body into zero-area faces, so splitting it again said "not a clean solid".

namespace {

// Every undirected edge used exactly twice and no face repeating an index.
bool ps_closed_by_indices(const indexed_triangle_set& its)
{
    std::map<uint64_t, int> use;
    for (const Vec3i32& t : its.indices) {
        if (t[0] == t[1] || t[1] == t[2] || t[2] == t[0])
            return false;
        for (int k = 0; k < 3; ++k) {
            int a = t[k], b = t[(k + 1) % 3];
            if (a > b)
                std::swap(a, b);
            ++use[(uint64_t(uint32_t(a)) << 32) | uint32_t(b)];
        }
    }
    for (const auto& [e, n] : use)
        if (n != 2)
            return false;
    return !its.indices.empty();
}

// Vertices that share their position with another vertex.
size_t ps_position_duplicates(const indexed_triangle_set& its)
{
    std::map<std::array<float, 3>, int> seen;
    for (const Vec3f& v : its.vertices)
        ++seen[{ v.x(), v.y(), v.z() }];
    size_t n = 0;
    for (const auto& [p, k] : seen)
        if (k > 1)
            n += size_t(k);
    return n;
}

// Splits vertex `v` of a closed mesh into two at the SAME float position, as a Manifold export leaves a vertex pair
// kept apart in doubles: half of v's umbrella moves to the new vertex and two zero-area faces close the seam, so the
// mesh stays closed by its indices while welding by position turns those two faces degenerate. Returns the new index.
int ps_split_vertex_in_place(indexed_triangle_set& its, int v)
{
    // v's umbrella in order: a face (v, a, b) is followed by the face (v, b, c).
    std::map<int, int> by_first; // a -> face
    for (int f = 0; f < int(its.indices.size()); ++f) {
        const Vec3i32& t = its.indices[f];
        for (int k = 0; k < 3; ++k)
            if (t[k] == v)
                by_first[t[(k + 1) % 3]] = f;
    }
    REQUIRE(by_first.size() >= 4);
    auto after_v = [&](int f, int step) {
        const Vec3i32& t = its.indices[f];
        for (int k = 0; k < 3; ++k)
            if (t[k] == v)
                return t[(k + step) % 3];
        return -1;
    };
    std::vector<int> fan{ by_first.begin()->second };
    while (fan.size() < by_first.size()) {
        const auto it = by_first.find(after_v(fan.back(), 2));
        REQUIRE(it != by_first.end());
        if (it->second == fan.front())
            break;
        fan.push_back(it->second);
    }
    REQUIRE(fan.size() == by_first.size());
    const int v2 = int(its.vertices.size());
    its.vertices.push_back(its.vertices[size_t(v)]);
    const size_t half = fan.size() / 2;
    // The first half of the fan moves to v2. The seam runs along v - n_in (the first moved face's first neighbour,
    // which the kept face before it uses as n_in -> v) and v - n_out (the last moved face's second neighbour, which
    // the kept face after it uses as v -> n_out). The moved faces then use v2 -> n_in and n_out -> v2.
    const int n_in = after_v(fan.front(), 1), n_out = after_v(fan[half - 1], 2);
    REQUIRE(n_in != n_out);
    for (size_t i = 0; i < half; ++i)
        for (int k = 0; k < 3; ++k)
            if (its.indices[size_t(fan[i])][k] == v)
                its.indices[size_t(fan[i])][k] = v2;
    // One zero-area face per seam edge pairs both sides; their v - v2 edges pair each other.
    its.indices.emplace_back(v, n_in, v2);  // v -> n_in, n_in -> v2, v2 -> v
    its.indices.emplace_back(n_out, v, v2); // n_out -> v, v -> v2, v2 -> n_out
    return v2;
}

// The vertex with the most faces among those `pick` accepts (-1 if none).
int ps_busiest_vertex(const indexed_triangle_set& its, const std::function<bool(const Vec3f&)>& pick)
{
    std::vector<int> valence(its.vertices.size(), 0);
    for (const Vec3i32& t : its.indices)
        for (int k = 0; k < 3; ++k)
            ++valence[size_t(t[k])];
    int best = -1;
    for (int i = 0; i < int(its.vertices.size()); ++i)
        if (pick(its.vertices[size_t(i)]) && (best < 0 || valence[size_t(i)] > valence[size_t(best)]))
            best = i;
    return best;
}

} // namespace

TEST_CASE("Paint split re-split: a body closed by its indices with float duplicates is not welded into a pinch", "[PaintSplit]")
{
    indexed_triangle_set cube = ps_grid_cube(40., 4);
    REQUIRE(ps_closed_by_indices(cube));
    // The top face's centre vertex.
    const int v = ps_busiest_vertex(cube, [](const Vec3f& p) {
        return std::abs(p.x()) < 1e-4f && std::abs(p.y()) < 1e-4f && std::abs(p.z() - 20.f) < 1e-4f;
    });
    REQUIRE(v >= 0);
    ps_split_vertex_in_place(cube, v);
    // The fixture: closed by its indices, but a weld by position pinches it (what made the old weld refuse it).
    REQUIRE(ps_closed_by_indices(cube));
    CHECK(ps_position_duplicates(cube) == 2);
    {
        indexed_triangle_set welded = cube;
        its_merge_vertices(welded);
        CHECK_FALSE(ps_closed_by_indices(welded));
        WARN("welded copy: " << its_num_open_edges(welded) << " open edges");
    }

    const auto mask = ps_mask_where(cube, [](int, const Vec3d& g) { return g.z() > 19.9; });
    // Split by colour's patch extraction takes it as it is.
    const ColorPatches patches = extract_color_patches(cube, mask);
    CHECK(ps_closed_by_indices(patches.surface));
    // And so does the Paint Split region: no repair, no refusal, the whole top face.
    const PaintSplitRegion r = paint_split_region(cube, mask);
    REQUIRE(r.error == PaintSplitError::None);
    CHECK_FALSE(r.repaired);
    REQUIRE(r.num_components() == 1);
    CHECK(r.component_ok(0));
    CHECK_THAT(r.area[0], WithinRel(1600., 1e-6));
}

TEST_CASE("Paint split re-split: a split body splits again, by colour and through the Cut", "[PaintSplit][slow]")
{
    // First split: the colour cube's top and side patches come off in one pass.
    const PsColourCube     c = ps_colour_cube(false);
    const TriangleMesh     tm(c.mesh);
    PaintSplitRegionParams rp;
    rp.by_colour = true;
    const PaintSplitRegion r1 = paint_split_region(c.mesh, paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::Extruder1, false), rp);
    REQUIRE(r1.error == PaintSplitError::None);
    const std::vector<int> comps1 = paint_split_pass_components(r1);
    REQUIRE(comps1.size() == 2);
    PaintSplitSkinParams sp;
    sp.voxel = 0.5;
    const PaintSplitMultiPieces m1 = paint_split_assign_nearest_multi(c.mesh, r1, comps1, sp);
    REQUIRE(m1.ok());
    REQUIRE(m1.pieces.size() == 2);
    // The export contract: every piece and the body closed by their indices after the rounding to floats.
    for (const indexed_triangle_set& p : m1.pieces)
        CHECK(ps_closed_by_indices(p));
    REQUIRE(ps_closed_by_indices(m1.body));

    // The body as an earlier export leaves it: Manifold's float duplicates. This one may have none of its own, so one
    // pair is made on the -X face (the Extruder1 side, the face the second split takes).
    indexed_triangle_set body = m1.body;
    const size_t         own  = ps_position_duplicates(body);
    WARN("first split's body: " << body.indices.size() << " facets, " << own << " vertices sharing a position");
    const int seam = ps_busiest_vertex(body, [](const Vec3f& p) { return p.x() < -14.99f && std::abs(p.y()) < 10.f && std::abs(p.z()) < 10.f; });
    REQUIRE(seam >= 0);
    ps_split_vertex_in_place(body, seam);
    REQUIRE(ps_closed_by_indices(body));
    REQUIRE(ps_position_duplicates(body) >= 2);
    const double body_volume = its_volume(body);
    REQUIRE(body_volume > 1000.);

    // Second split: the -X face (painted afresh, as the owner would) comes off the body.
    const auto mask2 = ps_mask_where(body, [&body](int i, const Vec3d& g) {
        return g.x() < -14.9 && its_face_normal(body, i).x() < -0.9f;
    });
    const PaintSplitRegion r2 = paint_split_region(body, mask2);
    REQUIRE(r2.error == PaintSplitError::None);
    CHECK_FALSE(r2.repaired);
    REQUIRE(r2.num_components() == 1);
    REQUIRE(r2.component_ok(0));

    SECTION("one pass")
    {
        const PaintSplitMultiPieces m2 = paint_split_assign_nearest_multi(body, r2, { 0 }, sp);
        REQUIRE(m2.ok());
        REQUIRE(m2.pieces.size() == 1);
        ps_require_closed(m2.pieces[0]);
        ps_require_closed(m2.body);
        CHECK(its_number_of_patches(m2.pieces[0]) == 1);
        CHECK(m2.piece_volume[0] > 100.);
        CHECK_THAT(m2.source_volume, WithinRel(body_volume, 1e-5));
        CHECK_THAT(m2.piece_volume[0] + m2.body_volume + m2.loose_volume, WithinRel(body_volume, 1e-5));
        // And the re-split pieces are re-splittable in turn.
        CHECK(ps_closed_by_indices(m2.pieces[0]));
        CHECK(ps_closed_by_indices(m2.body));
    }
    SECTION("through the Cut, as Apply does")
    {
        Model        model;
        ModelObject* mo = model.add_object();
        mo->name        = "body";
        ModelVolume* mv = mo->add_volume(TriangleMesh(body));
        mv->name        = "body";
        mo->add_instance();
        PaintSplitKeep keep;
        keep.mask_volume_idx = 0;
        keep.region          = &r2;
        keep.nearest_skin    = true;
        keep.skin.voxel      = 0.5;
        keep.components      = { 0 };
        Cut                    cut(mo, 0, Transform3d::Identity(),
                                   ModelObjectCutAttribute::KeepUpper | ModelObjectCutAttribute::KeepLower | ModelObjectCutAttribute::KeepPaint);
        PaintSplitReport       rep;
        const ModelObjectPtrs& res = cut.perform_with_paint_split_planes(keep, &rep);
        REQUIRE(rep.error == PaintSplitError::None);
        REQUIRE(res.size() == 2); // the piece, then the body
        double sum = 0.;
        for (const ModelObject* o : res)
            for (const ModelVolume* vol : o->volumes) {
                CAPTURE(vol->name);
                ps_require_closed(vol->mesh().its);
                sum += its_volume(vol->mesh().its);
            }
        CHECK_THAT(sum, WithinRel(body_volume, 1e-4));
    }
}

// The owner's already-split figure (not committed): every painted part, the pieces of an earlier split among them, is
// taken as it is and gives a region. Run by hand with PAINT_SPLIT_GRINCH=<copy of the 3MF>; PAINT_SPLIT_RESPLIT_CUT=1
// also splits the smallest such piece's biggest colour patch off.
TEST_CASE("Paint split re-split: owner's already-split figure", "[.][PaintSplitResplit]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    REQUIRE(!model.objects.empty());
    const ModelVolume* smallest = nullptr;
    PaintSplitRegion   smallest_region;
    int                parts = 0;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes) {
            if (!v->is_model_part() || v->mmu_segmentation_facets.empty())
                continue;
            ++parts;
            const TriangleMesh& tm = v->mesh();
            indexed_triangle_set welded = tm.its;
            its_merge_vertices(welded);
            const bool   closed  = ps_closed_by_indices(tm.its);
            const size_t open_w  = its_num_open_edges(welded);
            WARN(o->name << " / " << v->name << ": " << tm.its.indices.size() << " facets, closed by indices "
                         << (closed ? "yes" : "no") << ", " << its_num_open_edges(tm.its) << " open edges as loaded, "
                         << ps_position_duplicates(tm.its) << " vertices sharing a position, " << open_w
                         << " open edges after the old weld");
            const EnforcerBlockerType base = EnforcerBlockerType(std::clamp(v->extruder_id() > 0 ? v->extruder_id() : 1, 1,
                                                                            int(EnforcerBlockerType::ExtruderMax)));
            const auto mask = paint_split_every_colour_mask(tm, v->mmu_segmentation_facets.get_data(), base, false);
            if (mask.triangles_to_split.empty()) {
                WARN("  nothing painted but the part's own filament");
                continue;
            }
            PaintSplitRegionParams rp;
            rp.by_colour             = true;
            PaintSplitRegion r       = paint_split_region(tm.its, mask, rp);
            CAPTURE(o->name, v->name);
            CHECK(r.error == PaintSplitError::None);
            WARN("  region: " << paint_split_error_message(r.error) << ", " << r.num_components() << " components");
            if (r.error == PaintSplitError::None && r.num_components() > 0 &&
                (smallest == nullptr || tm.its.indices.size() < smallest->mesh().its.indices.size())) {
                smallest        = v;
                smallest_region = std::move(r);
            }
        }
    CHECK(parts > 0);
    if (smallest == nullptr || std::getenv("PAINT_SPLIT_RESPLIT_CUT") == nullptr)
        return;
    int comp = 0;
    for (int k = 1; k < int(smallest_region.num_components()); ++k)
        if (smallest_region.area[size_t(k)] > smallest_region.area[size_t(comp)])
            comp = k;
    const auto                  t0 = std::chrono::steady_clock::now();
    const PaintSplitMultiPieces m  = paint_split_assign_nearest_multi(smallest->mesh().its, smallest_region, { comp }, PaintSplitSkinParams());
    REQUIRE(m.ok());
    double sum = m.body_volume + m.loose_volume;
    for (size_t k = 0; k < m.pieces.size(); ++k) {
        ps_require_closed(m.pieces[k]);
        sum += m.piece_volume[k];
    }
    CHECK_THAT(sum, WithinRel(m.source_volume, 1e-4));
    WARN("re-split " << smallest->name << " patch " << comp << ": " << m.pieces.size() << " piece(s), "
                     << std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() << " s");
}

// ------------------------------------------------------------------------------------------- speed (P0 follow-up)
// tests/paint_split_rust_p0_results.md section 6: the final rest split from one export instead of Manifold::Decompose
// (identical pieces), claims in a fixed triangle order and an order-independent R3 tie rule (determinism). The engine
// switches (PaintSplitInternal.hpp) give the behaviour each change replaced, so one build measures both.
namespace {

// A mesh as the sorted list of its triangles by position (each from its smallest corner, the winding kept), with the
// flag of each: equal when two meshes hold the same triangles, whatever their vertex and facet order.
using PssTri = std::array<float, 10>;
std::vector<PssTri> pss_canonical(const indexed_triangle_set& its, const std::vector<uint8_t>& flag)
{
    std::vector<PssTri> out;
    out.reserve(its.indices.size());
    for (size_t f = 0; f < its.indices.size(); ++f) {
        const Vec3i32& t   = its.indices[f];
        auto           key = [&](int k) {
            const Vec3f& v = its.vertices[size_t(t[k])];
            return std::array<float, 3>{ v.x(), v.y(), v.z() };
        };
        int s = 0;
        for (int k = 1; k < 3; ++k)
            if (key(k) < key(s))
                s = k;
        PssTri r;
        for (int k = 0; k < 3; ++k) {
            const auto p = key((s + k) % 3);
            r[size_t(3 * k)] = p[0], r[size_t(3 * k + 1)] = p[1], r[size_t(3 * k + 2)] = p[2];
        }
        r[9] = f < flag.size() ? float(flag[f]) : -1.f;
        out.push_back(r);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// The largest distance from a vertex of either mesh to the other one.
double pss_max_distance(const indexed_triangle_set& a, const indexed_triangle_set& b)
{
    if (a.indices.empty() || b.indices.empty())
        return a.indices.empty() && b.indices.empty() ? 0. : std::numeric_limits<double>::infinity();
    auto one = [](const indexed_triangle_set& from, const indexed_triangle_set& to) {
        const AABBMesh      tree(to);
        std::vector<double> d(from.vertices.size(), 0.);
        tbb::parallel_for(tbb::blocked_range<size_t>(0, d.size()), [&](const tbb::blocked_range<size_t>& r) {
            for (size_t v = r.begin(); v < r.end(); ++v)
                d[v] = std::sqrt(tree.squared_distance(from.vertices[v].cast<double>()));
        });
        return d.empty() ? 0. : *std::max_element(d.begin(), d.end());
    };
    return std::max(one(a, b), one(b, a));
}

// Two splits of the same part, compared: the counts, the volumes, the surfaces.
struct PssDiff
{
    bool   counts{ false };         // pieces, loose pieces and specks
    bool   identical{ false };      // counts, and every mesh the same triangles with the same flags
    double max_rel_volume{ 0. };    // pieces, body, loose total
    double max_distance{ -1. };     // pieces and body (-1: not measured)
};
PssDiff pss_diff(const PaintSplitMultiPieces& a, const PaintSplitMultiPieces& b, bool distances)
{
    PssDiff d;
    d.counts = a.pieces.size() == b.pieces.size() && a.loose.size() == b.loose.size() && a.rest_specks == b.rest_specks;
    auto rel = [](double x, double y) { return std::abs(x - y) / std::max(1e-9, std::max(std::abs(x), std::abs(y))); };
    d.max_rel_volume = std::max(rel(a.body_volume, b.body_volume), rel(a.loose_volume, b.loose_volume));
    d.identical      = d.counts && pss_canonical(a.body, a.body_from_source) == pss_canonical(b.body, b.body_from_source);
    for (size_t k = 0; k < std::min(a.pieces.size(), b.pieces.size()); ++k) {
        d.max_rel_volume = std::max(d.max_rel_volume, rel(a.piece_volume[k], b.piece_volume[k]));
        d.identical      = d.identical && pss_canonical(a.pieces[k], a.pieces_from_source[k]) == pss_canonical(b.pieces[k], b.pieces_from_source[k]);
    }
    for (size_t i = 0; d.counts && i < a.loose.size(); ++i)
        d.identical = d.identical && pss_canonical(a.loose[i], a.loose_from_source[i]) == pss_canonical(b.loose[i], b.loose_from_source[i]);
    if (distances) {
        d.max_distance = pss_max_distance(a.body, b.body);
        for (size_t k = 0; k < std::min(a.pieces.size(), b.pieces.size()); ++k)
            d.max_distance = std::max(d.max_distance, pss_max_distance(a.pieces[k], b.pieces[k]));
    }
    return d;
}

// The claims of one pass, as paint_split_assign_nearest_multi() computes them (for its `cached`: both runs then cut the
// same claims, so only the booleans and the rest split can differ).
std::vector<std::shared_ptr<const PaintSplitClaim>> pss_claims(const indexed_triangle_set& mesh, const PaintSplitRegion& region,
                                                               const std::vector<int>& comps, const PaintSplitSkinParams& skin)
{
    const PaintSplitPart part = paint_split_prepare_part(mesh);
    REQUIRE(part.ok);
    std::vector<std::shared_ptr<const PaintSplitClaim>> claims(comps.size());
    for (size_t k = 0; k < comps.size(); ++k)
        claims[k] = std::make_shared<const PaintSplitClaim>(
            paint_split_nearest_cutter(part, region, comps[k], paint_split_pass_params(skin, comps, k)));
    return claims;
}

struct PssFixture
{
    std::string          name;
    indexed_triangle_set mesh;
    PaintSplitRegion     region;
    std::vector<int>     comps;
};
std::vector<PssFixture> pss_fixtures()
{
    std::vector<PssFixture> fx;
    {
        const PsThreeRegions f = ps_three_regions();
        REQUIRE(f.region.num_components() == 3);
        fx.push_back({ "cyl3", f.cyl, f.region, { 0, 1, 2 } });
    }
    {
        const PsFusedLeg f = ps_fused_leg();
        fx.push_back({ "fused leg", f.mesh, f.region, { f.comp } });
    }
    {
        const PsColourCube     c = ps_colour_cube(false);
        const TriangleMesh     tm(c.mesh);
        PaintSplitRegionParams rp;
        rp.by_colour = true;
        PaintSplitRegion r = paint_split_region(c.mesh, paint_split_every_colour_mask(tm, c.paint, EnforcerBlockerType::Extruder1, false), rp);
        REQUIRE(r.error == PaintSplitError::None);
        const std::vector<int> comps = paint_split_pass_components(r);
        fx.push_back({ "colour cube", c.mesh, std::move(r), comps });
    }
    return fx;
}

double pss_secs(std::chrono::steady_clock::time_point t0) { return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }

// Restores the shipped engine on scope exit (a failed REQUIRE must not leave a switch set for later cases).
struct PssSwitchGuard
{
    ~PssSwitchGuard()
    {
        PaintSplitDetail::EngineSwitches& s = PaintSplitDetail::engine_switches();
        s.rest_decompose = false;
        s.claim_unsorted = false;
        s.tie_first_facet = false;
    }
};

} // namespace

TEST_CASE("Paint split speed: the rest split from one export gives Decompose's pieces", "[PaintSplit][slow]")
{
    PssSwitchGuard             guard;
    PaintSplitDetail::EngineSwitches& sw = PaintSplitDetail::engine_switches();
    const PaintSplitSkinParams skin; // the shipped defaults
    size_t                     exercised = 0;
    for (const PssFixture& f : pss_fixtures()) {
        CAPTURE(f.name);
        REQUIRE(!f.comps.empty());
        const auto claims = pss_claims(f.mesh, f.region, f.comps, skin);
        sw.rest_decompose = true;
        auto                        t0  = std::chrono::steady_clock::now();
        const PaintSplitMultiPieces old = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, skin, claims);
        const double                t_old = pss_secs(t0);
        sw.rest_decompose = false;
        const size_t splits_before = sw.rest_export_splits.load();
        t0                          = std::chrono::steady_clock::now();
        const PaintSplitMultiPieces now = paint_split_assign_nearest_multi(f.mesh, f.region, f.comps, skin, claims);
        const double                t_now = pss_secs(t0);
        REQUIRE(old.ok());
        REQUIRE(now.ok());
        CHECK(sw.rest_export_splits.load() == splits_before + 1); // the new path ran
        CHECK(old.claims_reused == int(f.comps.size()));
        CHECK(now.claims_reused == int(f.comps.size()));
        CHECK(now.rest_specks == old.rest_specks);
        REQUIRE(now.loose.size() == old.loose.size());
        REQUIRE(now.pieces.size() == old.pieces.size());
        // The same triangles, bit for bit, with the same source flags; only their order inside each mesh differs.
        CHECK(pss_canonical(now.body, now.body_from_source) == pss_canonical(old.body, old.body_from_source));
        for (size_t i = 0; i < now.loose.size(); ++i) {
            CAPTURE(i);
            CHECK(pss_canonical(now.loose[i], now.loose_from_source[i]) == pss_canonical(old.loose[i], old.loose_from_source[i]));
        }
        for (size_t k = 0; k < now.pieces.size(); ++k) {
            CHECK(pss_canonical(now.pieces[k], now.pieces_from_source[k]) == pss_canonical(old.pieces[k], old.pieces_from_source[k]));
            CHECK(now.piece_volume[k] == old.piece_volume[k]);
        }
        // Manifold's volume formula, summed in another facet order.
        CHECK_THAT(now.body_volume, WithinRel(old.body_volume, 1e-12));
        CHECK_THAT(now.loose_volume, WithinRel(old.loose_volume, 1e-12));
        CHECK(now.warnings == old.warnings);
        exercised += now.loose.size() + now.rest_specks;
        WARN(f.name << ": " << now.pieces.size() << " piece(s), " << now.loose.size() << " loose, " << now.rest_specks
                    << " speck(s); booleans " << old.total.cut << " s by Decompose, " << now.total.cut << " s by the export ("
                    << t_old << " / " << t_now << " s in all)");
    }
    // At least one fixture has a rest of more than one piece (otherwise the split is not tested).
    CHECK(exercised > 0);
}

// The owner's figure (PAINT_SPLIT_GRINCH, a copy), by hand: "Select every colour" and Apply as the gizmo does them, timed
// before and after (PAINT_SPLIT_SPEED_RUNS, default 3, interleaved; medians), with the identity of the pieces on shared
// claims and the run-to-run spread. PAINT_SPLIT_SPEED_N > 0 cuts only the N biggest patches.
TEST_CASE("Paint split speed: owner's figure, before and after", "[.][PaintSplitSpeedGrinch]")
{
    const char* path = std::getenv("PAINT_SPLIT_GRINCH");
    if (path == nullptr || *path == 0) {
        WARN("PAINT_SPLIT_GRINCH not set");
        return;
    }
    auto env_i = [](const char* n, int def) {
        const char* v = std::getenv(n);
        return v != nullptr && *v != 0 ? std::atoi(v) : def;
    };
    const int runs = std::max(1, env_i("PAINT_SPLIT_SPEED_RUNS", 3));
    const int nmax = env_i("PAINT_SPLIT_SPEED_N", 0);
    PssSwitchGuard                    guard;
    PaintSplitDetail::EngineSwitches& sw = PaintSplitDetail::engine_switches();

    DynamicPrintConfig        config;
    ConfigSubstitutionContext ctxt{ ForwardCompatibilitySubstitutionRule::Enable };
    Model                     model = Model::read_from_file(path, &config, &ctxt, LoadStrategy::LoadModel | LoadStrategy::Silence);
    const ModelObject*        mo    = nullptr;
    const ModelVolume*        mv    = nullptr;
    for (const ModelObject* o : model.objects)
        for (const ModelVolume* v : o->volumes)
            if (v->is_model_part() && !v->mmu_segmentation_facets.empty() &&
                (mv == nullptr || v->mesh().its.indices.size() > mv->mesh().its.indices.size()))
                mo = o, mv = v;
    REQUIRE(mv != nullptr);
    const TriangleMesh& tm   = mv->mesh();
    const auto          base = EnforcerBlockerType(std::clamp(mv->extruder_id() > 0 ? mv->extruder_id() : 1, 1, int(EnforcerBlockerType::ExtruderMax)));
    const auto          mask = paint_split_every_colour_mask(tm, mv->mmu_segmentation_facets.get_data(), base, false);
    PaintSplitRegionParams rp;
    rp.by_colour       = true;
    PaintSplitRegion r = paint_split_region(tm.its, mask, rp);
    WARN(mo->name << " / " << mv->name << ": " << tm.its.indices.size() << " facets; region: " << paint_split_error_message(r.error) << ", "
                  << r.num_components() << " components");
    REQUIRE(r.error == PaintSplitError::None);
    const Transform3d to_cut = mo->instances.front()->get_transformation().get_matrix_no_offset() * mv->get_matrix();
    paint_split_transform(r, to_cut);
    TriangleMesh in_cut(tm);
    in_cut.transform(to_cut, true);
    std::vector<int> comps = paint_split_pass_components(r);
    if (nmax > 0 && int(comps.size()) > nmax) {
        std::vector<int> by_area = comps;
        std::stable_sort(by_area.begin(), by_area.end(), [&r](int a, int b) { return r.area[size_t(a)] > r.area[size_t(b)]; });
        by_area.resize(size_t(nmax));
        std::vector<int> kept;
        for (int c : comps)
            if (std::find(by_area.begin(), by_area.end(), c) != by_area.end())
                kept.push_back(c);
        comps.swap(kept);
    }
    REQUIRE(!comps.empty());
    WARN(comps.size() << " component(s) cut in one pass");
    const PaintSplitSkinParams skin;

    struct Cfg
    {
        const char* name;
        bool        rest_decompose;
        bool        claim_unsorted;
        bool        tie_first_facet;
    };
    const std::vector<Cfg> cfgs = { { "before (Decompose)", true, true, true },
                                    { "after (rest split)", false, true, true },
                                    { "+ claim order", false, false, true },
                                    { "+ tie rule", false, false, false } };
    auto set = [&sw](const Cfg& c) {
        sw.rest_decompose  = c.rest_decompose;
        sw.claim_unsorted  = c.claim_unsorted;
        sw.tie_first_facet = c.tie_first_facet;
    };
    std::vector<std::vector<double>>                 total(cfgs.size()), cut(cfgs.size());
    std::vector<std::vector<PaintSplitMultiPieces>>  first(cfgs.size());
    for (int run = 0; run < runs; ++run)
        for (size_t c = 0; c < cfgs.size(); ++c) {
            set(cfgs[c]);
            const auto            t0 = std::chrono::steady_clock::now();
            PaintSplitMultiPieces m  = paint_split_assign_nearest_multi(in_cut.its, r, comps, skin);
            total[c].push_back(pss_secs(t0));
            REQUIRE(m.ok());
            cut[c].push_back(m.total.cut);
            WARN(cfgs[c].name << " run " << run + 1 << ": " << total[c].back() << " s (field " << m.total.field << ", mesh " << m.total.mesh
                              << ", smooth " << m.total.smooth << ", booleans " << m.total.cut << "); " << m.pieces.size() << " pieces, "
                              << m.loose.size() << " loose, " << m.rest_specks << " specks");
            if (first[c].size() < 2)
                first[c].push_back(std::move(m));
        }
    auto median = [](std::vector<double> v) {
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    for (size_t c = 0; c < cfgs.size(); ++c)
        WARN(cfgs[c].name << ": median " << median(total[c]) << " s in all, booleans " << median(cut[c]) << " s (" << runs << " runs)");
    // The run-to-run spread of each engine (fresh claims each run).
    for (size_t c = 0; c < cfgs.size(); ++c)
        if (first[c].size() == 2) {
            const PssDiff d = pss_diff(first[c][0], first[c][1], true);
            WARN(cfgs[c].name << ", run 1 against run 2: counts " << (d.counts ? "same" : "differ") << ", identical "
                              << (d.identical ? "yes" : "no") << ", volume " << d.max_rel_volume << " (relative), surface "
                              << d.max_distance << " mm");
        }
    // Each engine against the first (fresh claims each).
    for (size_t c = 1; c < cfgs.size(); ++c) {
        const PssDiff d = pss_diff(first[0][0], first[c][0], true);
        WARN(cfgs[0].name << " against " << cfgs[c].name << ": counts " << (d.counts ? "same" : "differ") << ", identical "
                          << (d.identical ? "yes" : "no") << ", volume " << d.max_rel_volume << " (relative), surface " << d.max_distance << " mm");
    }
    // The rest split's identity on shared claims.
    {
        const auto claims = pss_claims(in_cut.its, r, comps, skin);
        sw.rest_decompose = true;
        const PaintSplitMultiPieces a = paint_split_assign_nearest_multi(in_cut.its, r, comps, skin, claims);
        sw.rest_decompose = false;
        const PaintSplitMultiPieces b = paint_split_assign_nearest_multi(in_cut.its, r, comps, skin, claims);
        REQUIRE(a.ok());
        REQUIRE(b.ok());
        const PssDiff d = pss_diff(a, b, false);
        WARN("shared claims, Decompose against the rest split: counts " << (d.counts ? "same" : "differ") << ", identical "
                                                                       << (d.identical ? "yes" : "no") << ", volume " << d.max_rel_volume
                                                                       << " (relative); booleans " << a.total.cut << " s against "
                                                                       << b.total.cut << " s; " << b.loose.size() << " loose, "
                                                                       << b.rest_specks << " specks");
        CHECK(d.identical);
        CHECK(d.max_rel_volume < 1e-12);
    }
}

TEST_CASE("Paint split determinism: a claim and its pieces do not depend on the thread count", "[PaintSplit][slow]")
{
    PssSwitchGuard                    guard;
    PaintSplitDetail::EngineSwitches& sw = PaintSplitDetail::engine_switches();
    const PsThreeRegions              f  = ps_three_regions();
    REQUIRE(f.region.num_components() == 3);
    const std::vector<int>     comps = { 0, 1, 2 };
    const PaintSplitSkinParams skin;
    const PaintSplitPart       part = paint_split_prepare_part(f.cyl);
    REQUIRE(part.ok);
    auto claim_in = [&](int threads) {
        tbb::task_arena arena(threads);
        PaintSplitClaim c;
        arena.execute([&]() { c = paint_split_nearest_cutter(part, f.region, comps[1], paint_split_pass_params(skin, comps, 1)); });
        return c;
    };
    auto multi_in = [&](int threads) {
        tbb::task_arena       arena(threads);
        PaintSplitMultiPieces m;
        arena.execute([&]() { m = paint_split_assign_nearest_multi(f.cyl, f.region, comps, skin); });
        return m;
    };
    auto same_mesh = [](const indexed_triangle_set& a, const indexed_triangle_set& b) {
        return a.vertices == b.vertices && a.indices == b.indices;
    };
    const int many = std::max(4, int(std::thread::hardware_concurrency()));
    {
        // Before: the thread-local order (only reported; one thread against many usually differs).
        sw.claim_unsorted     = true;
        const PaintSplitClaim a = claim_in(1), b = claim_in(many);
        sw.claim_unsorted     = false;
        WARN("unsorted claim, 1 thread against " << many << ": " << (same_mesh(a.mesh, b.mesh) ? "the same" : "different") << " ("
                                                 << a.mesh.indices.size() << " / " << b.mesh.indices.size() << " triangles)");
    }
    const PaintSplitClaim a = claim_in(1), b = claim_in(many);
    REQUIRE(!a.mesh.indices.empty());
    CHECK(same_mesh(a.mesh, b.mesh)); // bit for bit, in the same order
    const PaintSplitMultiPieces m1 = multi_in(1), m2 = multi_in(many);
    REQUIRE(m1.ok());
    REQUIRE(m2.ok());
    REQUIRE(m1.pieces.size() == m2.pieces.size());
    REQUIRE(m1.loose.size() == m2.loose.size());
    for (size_t k = 0; k < m1.pieces.size(); ++k) {
        CHECK(same_mesh(m1.pieces[k], m2.pieces[k]));
        CHECK(m1.pieces_from_source[k] == m2.pieces_from_source[k]);
        CHECK(m1.piece_volume[k] == m2.piece_volume[k]);
    }
    CHECK(same_mesh(m1.body, m2.body));
    CHECK(m1.body_volume == m2.body_volume);
    for (size_t i = 0; i < m1.loose.size(); ++i) {
        CAPTURE(i, m1.loose[i].indices.size(), m2.loose[i].indices.size());
        // (If only the order differs, the canonical forms agree.)
        CAPTURE(pss_canonical(m1.loose[i], m1.loose_from_source[i]) == pss_canonical(m2.loose[i], m2.loose_from_source[i]));
        CHECK(same_mesh(m1.loose[i], m2.loose[i]));
        CHECK(m1.loose_from_source[i] == m2.loose_from_source[i]);
    }
    CHECK(m1.loose_volume == m2.loose_volume);
}

TEST_CASE("Paint split determinism: R3's tie rule does not depend on the skin's facet order", "[PaintSplit]")
{
    PssSwitchGuard                    guard;
    PaintSplitDetail::EngineSwitches& sw = PaintSplitDetail::engine_switches();
    const PsFusedLeg                  f  = ps_fused_leg();
    const PaintSplitSkinParams        skin;
    REQUIRE(paint_split_cone_on(skin));
    const PaintSplitPart part = paint_split_prepare_part(f.mesh);
    REQUIRE(part.ok);
    // The same region with its surface's facets in reverse order (the corners of each kept): every distance is the
    // same, only the tree's order among equally near facets changes.
    PaintSplitRegion rev = f.region;
    std::reverse(rev.surface.indices.begin(), rev.surface.indices.end());
    std::reverse(rev.facet_comp.begin(), rev.facet_comp.end());
    auto same_mesh = [](const indexed_triangle_set& a, const indexed_triangle_set& b) {
        return a.vertices == b.vertices && a.indices == b.indices;
    };
    {
        sw.tie_first_facet    = true;
        const PaintSplitClaim a = paint_split_nearest_cutter(part, f.region, f.comp, skin);
        const PaintSplitClaim b = paint_split_nearest_cutter(part, rev, f.comp, skin);
        sw.tie_first_facet    = false;
        WARN("tie by the facet returned, facets reversed: the claim is " << (same_mesh(a.mesh, b.mesh) ? "the same" : "different") << ", "
                                                                         << a.mesh.indices.size() << " / " << b.mesh.indices.size()
                                                                         << " triangles, " << pss_max_distance(a.mesh, b.mesh) << " mm apart");
    }
    const PaintSplitClaim a = paint_split_nearest_cutter(part, f.region, f.comp, skin);
    const PaintSplitClaim b = paint_split_nearest_cutter(part, rev, f.comp, skin);
    REQUIRE(!a.mesh.indices.empty());
    // A nearest point at a shared vertex may still come out a few ulps apart from another facet, so not bit for bit:
    // what must go is the rule's flip between the rest and the selection (P0: up to 0.8 mm).
    const double apart = pss_max_distance(a.mesh, b.mesh);
    WARN("tie over every facet, facets reversed: the claim is " << (same_mesh(a.mesh, b.mesh) ? "the same" : "different") << ", " << apart
                                                                << " mm apart");
    CHECK_THAT(apart, WithinAbs(0., 1e-3));
    // And the leg still comes off: the new rule changes ties only.
    const PaintSplitMultiPieces m = paint_split_assign_nearest_multi(f.mesh, f.region, { f.comp }, skin);
    REQUIRE(m.ok());
    REQUIRE(m.pieces.size() == 1);
    ps_require_closed(m.pieces[0]);
}
