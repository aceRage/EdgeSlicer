#include <catch2/catch.hpp>

#include "libslic3r/SurfaceCollision.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <chrono>
#include <cmath>

using namespace Slic3r;
using namespace Slic3r::SurfaceCollision;
using Catch::Matchers::WithinAbs;

namespace {

std::shared_ptr<const MeshIndex> cube_index(double size)
{
    return std::make_shared<const MeshIndex>(std::make_shared<const TriangleMesh>(make_cube(size, size, size)));
}

Transform3d translation(double x, double y, double z)
{
    Transform3d t = Transform3d::Identity();
    t.translate(Vec3d(x, y, z));
    return t;
}

// Big cube A = [0,10]^3 at the origin, plus B.
Result run(const Transform3d &b_trafo, double b_size = 6.)
{
    std::vector<Body> bodies{ { cube_index(10.), Transform3d::Identity() }, { cube_index(b_size), b_trafo } };
    return detect(bodies);
}

} // namespace

TEST_CASE("Surface collision: a cube sitting on another touches with a face", "[SurfaceCollision]")
{
    const Result r = run(translation(2., 2., 10.));
    REQUIRE(r.pairs_tested == 1);
    REQUIRE_THAT(r.contact_area(), WithinAbs(36., 1e-6));
    REQUIRE_THAT(r.segment_length(false), WithinAbs(24., 1e-6));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
    // The patch normal is the outward normal of one face, so it is vertical.
    for (const Patch &p : r.patches)
        REQUIRE_THAT(std::abs(p.normal.z()), WithinAbs(1., 1e-9));
}

TEST_CASE("Surface collision: a gap below the tolerance still touches", "[SurfaceCollision]")
{
    const Result r = run(translation(2., 2., 10.01));
    REQUIRE_THAT(r.contact_area(), WithinAbs(36., 1e-6));
    // Segment ends mix points on either face, 0.01 mm apart in Z.
    REQUIRE_THAT(r.segment_length(false), WithinAbs(24., 1e-3));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
}

TEST_CASE("Surface collision: cubes 0.1 mm apart do not touch", "[SurfaceCollision]")
{
    const Result r = run(translation(2., 2., 10.1));
    REQUIRE(r.empty());
    // Also sideways.
    const Result side = run(translation(10.1, 2., 2.));
    REQUIRE(side.empty());
}

TEST_CASE("Surface collision: cubes far apart are not even paired", "[SurfaceCollision]")
{
    const Result r = run(translation(30., 0., 0.));
    REQUIRE(r.pairs_tested == 0);
    REQUIRE(r.empty());
}

TEST_CASE("Surface collision: overlapping cubes cross along a closed line", "[SurfaceCollision]")
{
    // B = [7,13] x [2,8] x [2,8] pokes through A's right face: a 6 x 6 square on x = 10.
    const Result r = run(translation(7., 2., 2.));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(24., 1e-6));
    REQUIRE_THAT(r.segment_length(false), WithinAbs(0., 1e-9));
    REQUIRE_THAT(r.contact_area(), WithinAbs(0., 1e-9));
    for (const Segment &s : r.segments) {
        REQUIRE_THAT(s.a.x(), WithinAbs(10., 1e-9));
        REQUIRE_THAT(s.b.x(), WithinAbs(10., 1e-9));
    }
}

TEST_CASE("Surface collision: cubes touching along one edge", "[SurfaceCollision]")
{
    // B = [10,20] x [0,10] x [10,20]: only the edge x = 10, z = 10 is shared.
    const Result r = run(translation(10., 0., 10.), 10.);
    REQUIRE_THAT(r.contact_area(), WithinAbs(0., 1e-9));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
    // The 10 mm edge, found from both pairs of faces that meet there.
    const double touch = r.segment_length(false);
    REQUIRE(touch >= 10. - 1e-6);
    REQUIRE(touch <= 20. + 1e-6);
    for (const Segment &s : r.segments) {
        REQUIRE_THAT(s.a.x(), WithinAbs(10., 1e-9));
        REQUIRE_THAT(s.a.z(), WithinAbs(10., 1e-9));
        REQUIRE_THAT(s.b.x(), WithinAbs(10., 1e-9));
        REQUIRE_THAT(s.b.z(), WithinAbs(10., 1e-9));
    }
}

TEST_CASE("Surface collision: a cube turned 45 degrees about Z sitting on another", "[SurfaceCollision]")
{
    Transform3d t = translation(5., 5., 10.);
    t.rotate(Eigen::AngleAxisd(PI / 4., Vec3d::UnitZ()));
    t.translate(Vec3d(-3., -3., 0.));
    const Result r = run(t);
    REQUIRE_THAT(r.contact_area(), WithinAbs(36., 1e-6));
    REQUIRE_THAT(r.segment_length(false), WithinAbs(24., 1e-6));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
}

TEST_CASE("Surface collision: a cube turned 45 degrees about X resting on an edge", "[SurfaceCollision]")
{
    Transform3d t = translation(5., 5., 10. + 3. * std::sqrt(2.));
    t.rotate(Eigen::AngleAxisd(PI / 4., Vec3d::UnitX()));
    t.translate(Vec3d(-3., -3., -3.));
    const Result r = run(t);
    REQUIRE_THAT(r.contact_area(), WithinAbs(0., 1e-9));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
    const double touch = r.segment_length(false);
    REQUIRE(touch >= 6. - 1e-6);
    REQUIRE(touch <= 12. + 1e-6);

    SECTION("pressed 1 mm into the cube below it crosses")
    {
        const Result pressed = run(translation(0., 0., -1.) * t);
        REQUIRE(pressed.segment_length(true) > 6.);
    }
}

TEST_CASE("Surface collision: a mirrored part keeps its faces pointing out", "[SurfaceCollision]")
{
    // Mirrored in X about its own middle: same box [2,8] x [2,8] x [10,16].
    Transform3d t = translation(8., 2., 10.);
    t.scale(Vec3d(-1., 1., 1.));
    const Result r = run(t);
    REQUIRE_THAT(r.contact_area(), WithinAbs(36., 1e-6));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
}

TEST_CASE("Surface collision: parts of one mesh used twice (instances) share the tree", "[SurfaceCollision]")
{
    auto index = cube_index(10.);
    std::vector<Body> bodies{ { index, Transform3d::Identity() }, { index, translation(10., 0., 0.) } };
    const Result r = detect(bodies);
    REQUIRE_THAT(r.contact_area(), WithinAbs(100., 1e-6));
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
}

TEST_CASE("Surface collision: a cancelled run says so", "[SurfaceCollision]")
{
    auto sphere = std::make_shared<const MeshIndex>(std::make_shared<const TriangleMesh>(make_sphere(10., 2. * PI / 100.)));
    std::vector<Body> bodies{ { sphere, Transform3d::Identity() }, { sphere, translation(5., 0., 0.) } };
    const Result r = detect(bodies, Params(), []() { return true; });
    REQUIRE(r.cancelled);
}

TEST_CASE("Surface collision: two 100k-triangle spheres", "[SurfaceCollision]")
{
    using clock = std::chrono::steady_clock;
    const auto t0     = clock::now();
    auto       mesh   = std::make_shared<const TriangleMesh>(make_sphere(20., 2. * PI / 316.));
    const auto t1     = clock::now();
    auto       sphere = std::make_shared<const MeshIndex>(mesh);
    const auto t2     = clock::now();
    REQUIRE(mesh->its.indices.size() > 90000);

    std::vector<Body> overlapping{ { sphere, Transform3d::Identity() }, { sphere, translation(30., 0., 0.) } };
    const Result      cross = detect(overlapping);
    const auto        t3    = clock::now();
    // The two spheres cross along a circle of radius sqrt(20^2 - 15^2) = 13.23 mm.
    const double circle = 2. * PI * std::sqrt(400. - 225.);
    REQUIRE(cross.segment_length(true) > 0.95 * circle);
    REQUIRE(cross.segment_length(true) < 1.05 * circle);

    std::vector<Body> apart{ { sphere, Transform3d::Identity() }, { sphere, translation(40.1, 0., 0.) } };
    const Result      none = detect(apart);
    const auto        t4   = clock::now();
    REQUIRE(none.empty());

    const auto ms = [](clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    WARN("Surface collision timing: " << mesh->its.indices.size() << " triangles per sphere; tree build " << ms(t2 - t1)
                                      << " ms; overlapping pair " << ms(t3 - t2) << " ms (" << cross.triangle_tests
                                      << " triangle tests); 0.1 mm apart " << ms(t4 - t3) << " ms; mesh generation " << ms(t1 - t0) << " ms");
}

// ---- Chaining into lines (owner feedback 2026-12-11: one clean line per seam) ----

namespace {

std::shared_ptr<const MeshIndex> mesh_index(TriangleMesh mesh)
{
    return std::make_shared<const MeshIndex>(std::make_shared<const TriangleMesh>(std::move(mesh)));
}

double total_line_length(const Result &r)
{
    double len = 0.;
    for (const SeamLine &l : r.lines)
        len += l.length();
    return len;
}

} // namespace

TEST_CASE("Surface collision lines: a cube on another gives one closed touch loop", "[SurfaceCollision]")
{
    const Result r = run(translation(2., 2., 10.));
    REQUIRE(r.lines.size() == 1);
    REQUIRE(r.lines.front().closed);
    REQUIRE_THAT(r.lines.front().length(false), WithinAbs(24., 1e-6));
    REQUIRE_THAT(r.lines.front().length(true), WithinAbs(0., 1e-9));
    // Simplified to the square's corners (plus at most the loop's start if it is mid-edge).
    REQUIRE(r.lines.front().points.size() >= 4);
    REQUIRE(r.lines.front().points.size() <= 5);
}

TEST_CASE("Surface collision lines: overlapping cubes give one closed crossing loop", "[SurfaceCollision]")
{
    const Result r = run(translation(7., 2., 2.));
    REQUIRE(r.lines.size() == 1);
    REQUIRE(r.lines.front().closed);
    REQUIRE_THAT(r.lines.front().length(true), WithinAbs(24., 1e-6));
}

TEST_CASE("Surface collision lines: a cylinder pushed into a box is one closed red loop", "[SurfaceCollision]")
{
    // Box [0,30]^3; cylinder r = 5, 180 sides, from z = 25 to 45 at the middle of the top.
    std::vector<Body> bodies{ { mesh_index(make_cube(30., 30., 30.)), Transform3d::Identity() },
                              { mesh_index(make_cylinder(5., 20.)), translation(15., 15., 25.) } };
    const Result r = detect(bodies);
    INFO("segments " << r.segments.size() << ", lines " << r.lines.size());
    REQUIRE(r.segments.size() >= 180);
    REQUIRE(r.lines.size() == 1);
    const SeamLine &loop = r.lines.front();
    REQUIRE(loop.closed);
    REQUIRE(loop.points.size() <= r.segments.size());
    REQUIRE_THAT(loop.length(false), WithinAbs(0., 1e-9));
    const double circle = 2. * PI * 5.;
    REQUIRE(loop.length(true) > 0.99 * circle);
    REQUIRE(loop.length(true) < 1.0001 * circle);
    for (const Vec3d &p : loop.points)
        REQUIRE_THAT(p.z(), WithinAbs(30., 1e-6));
}

TEST_CASE("Surface collision lines: a sphere sunk 1 mm into a box is one closed red loop", "[SurfaceCollision]")
{
    TriangleMesh sphere = make_sphere(10., 2. * PI / 64.);
    const double min_z  = sphere.bounding_box().min.z();
    std::vector<Body> bodies{ { mesh_index(make_cube(30., 30., 30.)), Transform3d::Identity() },
                              { mesh_index(std::move(sphere)), translation(15., 15., 30. - 1. - min_z) } };
    const Result r = detect(bodies);
    REQUIRE(r.lines.size() == 1);
    REQUIRE(r.lines.front().closed);
    REQUIRE(r.lines.front().length(true) > 0.);
    REQUIRE_THAT(r.lines.front().length(false), WithinAbs(0., 1e-9));
}

TEST_CASE("Surface collision lines: a sphere resting on a box touches only at a point", "[SurfaceCollision]")
{
    TriangleMesh sphere = make_sphere(10., 2. * PI / 64.);
    const double min_z  = sphere.bounding_box().min.z();
    std::vector<Body> bodies{ { mesh_index(make_cube(30., 30., 30.)), Transform3d::Identity() },
                              { mesh_index(std::move(sphere)), translation(15., 15., 30. - min_z) } };
    const Result r = detect(bodies);
    // A point contact has no length: nothing red, nothing to draw.
    REQUIRE_THAT(r.segment_length(true), WithinAbs(0., 1e-9));
    REQUIRE(total_line_length(r) < 1e-6);
}

TEST_CASE("Surface collision lines: short runs take their neighbours' kind", "[SurfaceCollision]")
{
    SECTION("a short touch island inside crossing turns red")
    {
        std::vector<char> c{ 1, 1, 1, 0, 1, 1 };
        smooth_runs(c, { 1., 1., 1., 0.3, 1., 1. }, false, 1.);
        REQUIRE(c == std::vector<char>{ 1, 1, 1, 1, 1, 1 });
    }
    SECTION("a short crossing end turns touch")
    {
        std::vector<char> c{ 1, 1, 0, 0, 0, 0 };
        smooth_runs(c, { 0.2, 0.2, 1., 1., 1., 1. }, false, 1.);
        REQUIRE(c == std::vector<char>{ 0, 0, 0, 0, 0, 0 });
    }
    SECTION("long runs stay")
    {
        std::vector<char> c{ 1, 1, 0, 0 };
        smooth_runs(c, { 2., 2., 2., 2. }, false, 1.);
        REQUIRE(c == std::vector<char>{ 1, 1, 0, 0 });
    }
    SECTION("a loop's first and last runs are one run")
    {
        // 0.4 + 0.4 of touch across the seam of the loop: 0.8 < 1, so it turns red.
        std::vector<char> c{ 0, 1, 1, 1, 1, 0 };
        smooth_runs(c, { 0.4, 1., 1., 1., 1., 0.4 }, true, 1.);
        REQUIRE(c == std::vector<char>{ 1, 1, 1, 1, 1, 1 });
        // As an open line each end is its own short run, and each turns red too.
        std::vector<char> o{ 0, 1, 1, 1, 1, 0 };
        smooth_runs(o, { 0.4, 1., 1., 1., 1., 0.4 }, false, 1.);
        REQUIRE(o == std::vector<char>{ 1, 1, 1, 1, 1, 1 });
    }
}

TEST_CASE("Surface collision lines: shuffled, flipped and doubled pieces of a circle chain into one loop", "[SurfaceCollision]")
{
    const int            n = 120;
    std::vector<Segment> segs;
    for (int k = 0; k < n; ++k) {
        const double a0 = 2. * PI * k / n, a1 = 2. * PI * (k + 1) / n;
        Segment      s;
        s.a        = Vec3d(10. * std::cos(a0), 10. * std::sin(a0), 0.);
        s.b        = Vec3d(10. * std::cos(a1), 10. * std::sin(a1), 0.);
        s.crossing = k % 10 != 3; // every tenth piece (0.52 mm) touch: speckle
        if (k % 3 == 0)
            std::swap(s.a, s.b);
        // A hair off, well under the weld distance.
        s.b += Vec3d(2e-4, 0., 0.);
        segs.push_back(s);
        if (k % 7 == 0)
            segs.push_back(s); // duplicate
    }
    // Zero-length piece.
    Segment zero;
    zero.a = zero.b = Vec3d(10., 0., 0.);
    segs.push_back(zero);
    // Deterministic shuffle.
    for (size_t i = 0; i < segs.size(); ++i)
        std::swap(segs[i], segs[(i * 37 + 11) % segs.size()]);

    const std::vector<SeamLine> lines = chain_segments(segs);
    REQUIRE(lines.size() == 1);
    REQUIRE(lines.front().closed);
    REQUIRE_THAT(lines.front().length(false), WithinAbs(0., 1e-9));
    REQUIRE(lines.front().length(true) > 62.);
    REQUIRE(lines.front().length(true) < 63.);
}
