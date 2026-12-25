#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <fstream>
#include <limits>
#include <catch2/catch.hpp>

#include <igl/per_corner_normals.h>

#include "libslic3r/Geometry.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

TEST_CASE("Split empty mesh", "[its_split][its]") {
    using namespace Slic3r;

    indexed_triangle_set its;

    std::vector<indexed_triangle_set> res = its_split(its);

    REQUIRE(res.empty());
}

TEST_CASE("Split simple mesh consisting of one part", "[its_split][its]") {
    using namespace Slic3r;

    auto cube = its_make_cube(10., 10., 10.);

    std::vector<indexed_triangle_set> res = its_split(cube);

    REQUIRE(res.size() == 1);
    REQUIRE(res.front().indices.size() == cube.indices.size());
    REQUIRE(res.front().vertices.size() == cube.vertices.size());
}

void debug_write_obj(const std::vector<indexed_triangle_set> &res, const std::string &name)
{
#ifndef NDEBUG
    size_t part_idx = 0;
    for (auto &part_its : res) {
        its_write_obj(part_its, (name + std::to_string(part_idx++) + ".obj").c_str());
    }
#endif
}

TEST_CASE("Split two non-watertight mesh", "[its_split][its]") {
    using namespace Slic3r;

    auto cube1 = its_make_cube(10., 10., 10.);
    cube1.indices.pop_back();
    auto cube2 = cube1;

    its_transform(cube1, identity3f().translate(Vec3f{-5.f, 0.f, 0.f}));
    its_transform(cube2, identity3f().translate(Vec3f{5.f, 0.f, 0.f}));

    its_merge(cube1, cube2);

    std::vector<indexed_triangle_set> res = its_split(cube1);

    REQUIRE(res.size() == 2);
    REQUIRE(res[0].indices.size() == res[1].indices.size());
    REQUIRE(res[0].indices.size() == cube2.indices.size());
    REQUIRE(res[0].vertices.size() == res[1].vertices.size());
    REQUIRE(res[0].vertices.size() == cube2.vertices.size());

    debug_write_obj(res, "parts_non_watertight");
}

TEST_CASE("Split non-manifold mesh", "[its_split][its]") {
    using namespace Slic3r;

    auto cube = its_make_cube(10., 10., 10.), cube_low = cube;

    its_transform(cube_low, identity3f().translate(Vec3f{10.f, 10.f, 10.f}));
    its_merge(cube, cube_low);
    its_merge_vertices(cube);

    std::vector<indexed_triangle_set> res = its_split(cube);

    REQUIRE(res.size() == 2);
    REQUIRE(res[0].indices.size() == res[1].indices.size());
    REQUIRE(res[0].indices.size() == cube_low.indices.size());
    REQUIRE(res[0].vertices.size() == res[1].vertices.size());
    REQUIRE(res[0].vertices.size() == cube_low.vertices.size());

    debug_write_obj(res, "cubes_non_manifold");
}

TEST_CASE("Split two watertight meshes", "[its_split][its]") {
    using namespace Slic3r;

    auto sphere1 = its_make_sphere(10., 2 * PI / 200.), sphere2 = sphere1;

    its_transform(sphere1, identity3f().translate(Vec3f{-5.f, 0.f, 0.f}));
    its_transform(sphere2, identity3f().translate(Vec3f{5.f, 0.f, 0.f}));

    its_merge(sphere1, sphere2);

    std::vector<indexed_triangle_set> res = its_split(sphere1);

    REQUIRE(res.size() == 2);
    REQUIRE(res[0].indices.size() == res[1].indices.size());
    REQUIRE(res[0].indices.size() == sphere2.indices.size());
    REQUIRE(res[0].vertices.size() == res[1].vertices.size());
    REQUIRE(res[0].vertices.size() == sphere2.vertices.size());

    debug_write_obj(res, "parts_watertight");
}

#include <libslic3r/QuadricEdgeCollapse.hpp>
static float triangle_area(const Vec3f &v0, const Vec3f &v1, const Vec3f &v2)
{
    Vec3f ab = v1 - v0;
    Vec3f ac = v2 - v0;
    return ab.cross(ac).norm() / 2.f;
}

static float triangle_area(const stl_triangle_vertex_indices &triangle_indices, const std::vector<Vec3f> &vertices)
{
    return triangle_area(vertices[triangle_indices[0]],
                         vertices[triangle_indices[1]],
                         vertices[triangle_indices[2]]);
}

#if 0
// clang complains about unused functions
static std::mt19937 create_random_generator() {
    std::random_device rd;
    std::mt19937 gen(rd());
    return gen;
}
#endif

std::vector<Vec3f> its_sample_surface(const indexed_triangle_set &its,
                                      double        sample_per_mm2,
                                      std::mt19937 random_generator) // = create_random_generator())
{
    std::vector<Vec3f> samples;
    std::uniform_real_distribution<float> rand01(0.f, 1.f);
    for (const auto &triangle_indices : its.indices) {
        float area = triangle_area(triangle_indices, its.vertices);
        float countf;
        float fractional = std::modf(area * sample_per_mm2, &countf);
        int count = static_cast<int>(countf);

        float generate = rand01(random_generator);
        if (generate < fractional) ++count;
        if (count == 0) continue;

        const Vec3f &v0 = its.vertices[triangle_indices[0]];
        const Vec3f &v1 = its.vertices[triangle_indices[1]];
        const Vec3f &v2 = its.vertices[triangle_indices[2]];
        for (int c = 0; c < count; c++) {
            // barycentric coordinate
            Vec3f b;
            b[0] = rand01(random_generator);
            b[1] = rand01(random_generator);
            if ((b[0] + b[1]) > 1.f) {
                b[0] = 1.f - b[0];
                b[1] = 1.f - b[1];
            }
            b[2] = 1.f - b[0] - b[1];
            Vec3f pos;
            for (int i = 0; i < 3; i++) {
                pos[i] = b[0] * v0[i] + b[1] * v1[i] + b[2] * v2[i];
            }
            samples.push_back(pos);
        }        
    }
    return samples;
}


#include "libslic3r/AABBTreeIndirect.hpp"

struct CompareConfig
{
    float max_distance = 3.f;
    float max_average_distance = 2.f;
};

bool is_similar(const indexed_triangle_set &from,
             const indexed_triangle_set &to,
             const CompareConfig &cfg)
{
    // create ABBTree
    auto tree = AABBTreeIndirect::build_aabb_tree_over_indexed_triangle_set(
        from.vertices, from.indices);
    float sum_distance = 0.f;
    float max_distance = 0.f;

    auto  collect_distances = [&](const Vec3f &surface_point) {
        size_t hit_idx;
        Vec3f  hit_point;
        float  distance2 =
            AABBTreeIndirect::squared_distance_to_indexed_triangle_set(
                from.vertices, from.indices, tree, surface_point, hit_idx, hit_point);
        float distance = sqrt(distance2);
        if (max_distance < distance) max_distance = distance;
        sum_distance += distance;
    };

    for (const Vec3f &vertex : to.vertices) { 
        collect_distances(vertex);
    }

    for (const Vec3i32 &t : to.indices) {
        Vec3f center(0,0,0);
        for (size_t i = 0; i < 3; ++i) { 
            center += to.vertices[t[i]] / 3;
        }
        collect_distances(center);
    }

    size_t count        = to.vertices.size() + to.indices.size();
    float avg_distance = sum_distance / count;
    if (avg_distance > cfg.max_average_distance || 
        max_distance > cfg.max_distance)
        return false;
    return true;
}

TEST_CASE("Reduce one edge by Quadric Edge Collapse", "[its]")
{
    indexed_triangle_set its;
    its.vertices = {Vec3f(-1.f, 0.f, 0.f), Vec3f(0.f, 1.f, 0.f),
                    Vec3f(1.f, 0.f, 0.f), Vec3f(0.f, 0.f, 1.f),
                    // vertex to be removed
                    Vec3f(0.9f, .1f, -.1f)};
    its.indices  = {Vec3i32(1, 0, 3), Vec3i32(2, 1, 3), Vec3i32(0, 2, 3),
                   Vec3i32(0, 1, 4), Vec3i32(1, 2, 4), Vec3i32(2, 0, 4)};
    // edge to remove is between vertices 2 and 4 on trinagles 4 and 5

    indexed_triangle_set its_ = its; // copy
    // its_write_obj(its, "tetrhedron_in.obj");
    uint32_t wanted_count = its.indices.size() - 1;
    its_quadric_edge_collapse(its, wanted_count);
    // its_write_obj(its, "tetrhedron_out.obj");
    CHECK(its.indices.size() == 4);
    CHECK(its.vertices.size() == 4);

    for (size_t i = 0; i < 3; i++) { 
        CHECK(its.indices[i] == its_.indices[i]);
    }

    for (size_t i = 0; i < 4; i++) {
        if (i == 2) continue;
        CHECK(its.vertices[i] == its_.vertices[i]);
    }

    const Vec3f &v = its.vertices[2]; // new vertex
    const Vec3f &v2 = its_.vertices[2]; // moved vertex
    const Vec3f &v4 = its_.vertices[4]; // removed vertex
    for (size_t i = 0; i < 3; i++) { 
        bool is_between = (v[i] < v4[i] && v[i] > v2[i]) ||
                          (v[i] > v4[i] && v[i] < v2[i]);
        CHECK(is_between);
    }
    CompareConfig cfg;
    cfg.max_average_distance = 0.014f;
    cfg.max_distance         = 0.75f;

    CHECK(is_similar(its, its_, cfg));
    CHECK(is_similar(its_, its, cfg));
}

#include "test_utils.hpp"
TEST_CASE("Simplify mesh by Quadric edge collapse to 5%", "[its]")
{
    TriangleMesh mesh = load_model("frog_legs.obj");
    double original_volume = its_volume(mesh.its);
    uint32_t wanted_count = mesh.its.indices.size() * 0.05;
    REQUIRE_FALSE(mesh.empty());
    indexed_triangle_set its = mesh.its; // copy
    float max_error = std::numeric_limits<float>::max();
    its_quadric_edge_collapse(its, wanted_count, &max_error);
    //its_write_obj(its, "frog_legs_qec.obj");
    CHECK(its.indices.size() <= wanted_count);
    double volume = its_volume(its);
    CHECK(fabs(original_volume - volume) < 33.);

    CompareConfig cfg;
    cfg.max_average_distance = 0.043f;
    cfg.max_distance         = 0.32f;

    CHECK(is_similar(mesh.its, its, cfg));
    CHECK(is_similar(its, mesh.its, cfg));
}

bool exist_triangle_with_twice_vertices(const std::vector<stl_triangle_vertex_indices>& indices)
{
    for (const auto &face : indices)
        if (face[0] == face[1] || 
            face[0] == face[2] || 
            face[1] == face[2]) return true;
    return false;
}

TEST_CASE("Simplify trouble case", "[its]")
{
    TriangleMesh tm = load_model("simplification.obj");
    REQUIRE_FALSE(tm.empty());
    float max_error = std::numeric_limits<float>::max();
    uint32_t wanted_count = 0;
    its_quadric_edge_collapse(tm.its, wanted_count, &max_error);
    CHECK(!exist_triangle_with_twice_vertices(tm.its.indices));
}

TEST_CASE("Simplified cube should not be empty.", "[its]")
{
    auto its = its_make_cube(1, 2, 3);
    float    max_error    = std::numeric_limits<float>::max();
    uint32_t wanted_count = 0;
    its_quadric_edge_collapse(its, wanted_count, &max_error);
    CHECK(!its.indices.empty());
}


TEST_CASE("A box far from the origin has its center of mass at its center and spreads as a box", "[its]")
{
    indexed_triangle_set box = its_make_cube(10., 20., 30.);
    for (Vec3f &v : box.vertices)
        v += Vec3f(1000.f, 2000.f, 300.f);
    const MassProperties solid = its_mass_properties(box);
    CHECK_THAT(solid.volume, WithinRel(10. * 20. * 30., 1e-6));
    CHECK_THAT(solid.mass, WithinRel(solid.volume, 1e-12));
    CHECK_THAT(solid.center.x(), WithinAbs(1005., 1e-6));
    CHECK_THAT(solid.center.y(), WithinAbs(2010., 1e-6));
    CHECK_THAT(solid.center.z(), WithinAbs(315., 1e-6));
    // A box of side a spreads a^2 / 12 along it.
    const Matrix3d spread = Vec3d(100., 400., 900.).asDiagonal() * (1. / 12.);
    CHECK_THAT((solid.spread - spread).norm(), WithinAbs(0., 1e-6));
}

TEST_CASE("The center of mass of a cone lies a quarter of its height above the base", "[its]")
{
    // Neither the surface centroid nor the vertex average lands there.
    const double         h     = 40.;
    const MassProperties solid = its_mass_properties(its_make_cone(10., h));
    CHECK(solid.volume > 0.);
    CHECK_THAT(solid.center.z(), WithinAbs(h / 4., 1e-4));
    CHECK_THAT(solid.center.x(), WithinAbs(0., 1e-4));
    CHECK_THAT(solid.center.y(), WithinAbs(0., 1e-4));
    // 3 h^2 / 80 along the axis.
    CHECK_THAT(solid.spread(2, 2), WithinRel(3. * h * h / 80., 1e-4));
}

TEST_CASE("A cavity moves the center of mass away from it", "[its]")
{
    indexed_triangle_set solid  = its_make_cube(20., 20., 20.);
    indexed_triangle_set cavity = its_make_cube(10., 10., 8.);
    for (Vec3f &v : cavity.vertices)
        v += Vec3f(5.f, 5.f, 10.f);
    its_flip_triangles(cavity);
    its_merge(solid, cavity);
    const MassProperties hollow = its_mass_properties(solid);
    // A 20 mm cube centered at z 10 less a 10x10x8 mm cavity centered at z 14.
    CHECK_THAT(hollow.volume, WithinRel(8000. - 800., 1e-6));
    CHECK_THAT(hollow.center.x(), WithinAbs(10., 1e-6));
    CHECK_THAT(hollow.center.y(), WithinAbs(10., 1e-6));
    CHECK_THAT(hollow.center.z(), WithinAbs((8000. * 10. - 800. * 14.) / (8000. - 800.), 1e-6));
}

TEST_CASE("The mass properties follow an affine transformation of the mesh", "[its]")
{
    indexed_triangle_set cone  = its_make_cone(10., 40.);
    const MassProperties solid = its_mass_properties(cone);
    const Transform3d trafo = Geometry::translation_transform({ 50., -20., 7. }) * Geometry::rotation_transform({ 0.3, -0.5, 1.2 }) *
                              Geometry::scale_transform({ 2., 0.5, 1.5 });
    for (Vec3f &v : cone.vertices)
        v = (trafo * v.cast<double>()).cast<float>();
    const MassProperties moved    = its_mass_properties(cone);
    const MassProperties expected = solid.transformed(trafo);
    CHECK_THAT(moved.volume, WithinRel(expected.volume, 1e-5));
    CHECK_THAT(moved.mass, WithinRel(expected.mass, 1e-5));
    CHECK_THAT((moved.center - expected.center).norm(), WithinAbs(0., 1e-4));
    CHECK_THAT((moved.spread - expected.spread).norm(), WithinAbs(0., 1e-3));
}

TEST_CASE("Flipped faces keep the mass properties", "[its]")
{
    indexed_triangle_set cone  = its_make_cone(10., 40.);
    const MassProperties solid = its_mass_properties(cone);
    its_flip_triangles(cone);
    const MassProperties flipped = its_mass_properties(cone);
    CHECK_THAT(flipped.volume, WithinRel(solid.volume, 1e-9));
    CHECK_THAT((flipped.center - solid.center).norm(), WithinAbs(0., 1e-9));
    CHECK_THAT((flipped.spread - solid.spread).norm(), WithinAbs(0., 1e-9));
}

// create_face_neighbors_index() under the parallel policy (its_face_neighbors_par, used by the mesh slicer, the
// short edge collapse and SurfaceMesh) paired an edge from the lower of its two faces and wrote the other face's
// entry too, while that face's own iteration might be reading and writing it on another thread. At an edge where
// more than two faces meet, which face got which neighbour depended on the timing. Cubes standing corner to corner
// in a checkerboard meet four faces to an edge; the parallel index must be the sequential one, every time.
TEST_CASE("The parallel face neighbour index is the sequential one on a non-manifold mesh", "[its][Regression]")
{
    using namespace Slic3r;

    indexed_triangle_set board;
    for (int i = 0; i < 40; ++i)
        for (int j = 0; j < 40; ++j)
            if ((i + j) % 2 == 0) {
                indexed_triangle_set cube = its_make_cube(1., 1., 1.);
                its_transform(cube, identity3f().translate(Vec3f{float(i), float(j), 0.f}));
                its_merge(board, cube);
            }
    its_merge_vertices(board);

    REQUIRE(board.indices.size() == 800 * 12);
    const std::vector<Vec3i32> sequential = its_face_neighbors(board);

    int differing_runs = 0;
    for (int run = 0; run < 100; ++run)
        if (its_face_neighbors_par(board) != sequential)
            ++differing_runs;
    CHECK(differing_runs == 0);

    // A closed manifold mesh, for which both always agreed.
    const indexed_triangle_set sphere = its_make_sphere(10., PI / 90.);
    CHECK(its_face_neighbors_par(sphere) == its_face_neighbors(sphere));
}

// The bundled libigl, which averages the unit normals of the faces without weighting them.
static std::vector<Vec3f> igl_corner_normals(const indexed_triangle_set &its, double threshold_degrees)
{
    Eigen::MatrixXd vertices(its.vertices.size(), 3);
    for (size_t i = 0; i < its.vertices.size(); ++i)
        vertices.row(Eigen::Index(i)) = its.vertices[i].cast<double>().transpose();
    Eigen::MatrixXi indices(its.indices.size(), 3);
    for (size_t i = 0; i < its.indices.size(); ++i)
        indices.row(Eigen::Index(i)) = its.indices[i].transpose();
    Eigen::MatrixXd corner_normals;
    igl::per_corner_normals(vertices, indices, threshold_degrees, corner_normals);
    std::vector<Vec3f> normals(size_t(corner_normals.rows()));
    for (size_t i = 0; i < normals.size(); ++i)
        normals[i] = corner_normals.row(Eigen::Index(i)).transpose().cast<float>();
    return normals;
}

// Area-weighted averages found by comparing every pair of faces around a vertex, to check that comparing groups of
// faces changes nothing.
static std::vector<Vec3f> pairwise_corner_normals(const indexed_triangle_set &its, double threshold_degrees)
{
    const size_t                     num_faces = its.indices.size();
    std::vector<Vec3d>               area_normals(num_faces);
    std::vector<Vec3d>               unit_normals(num_faces);
    std::vector<std::vector<size_t>> vertex_faces(its.vertices.size());
    const double                     nan = std::numeric_limits<double>::quiet_NaN();
    for (size_t f = 0; f < num_faces; ++f) {
        const stl_triangle_vertex_indices &face = its.indices[f];
        const Vec3d                       v0   = its.vertices[face[0]].cast<double>();
        area_normals[f] = (its.vertices[face[1]].cast<double>() - v0).cross(its.vertices[face[2]].cast<double>() - v0);
        const double area_squared = area_normals[f].squaredNorm();
        if (area_normals[f].allFinite() && area_squared > 0.)
            unit_normals[f] = area_normals[f] / std::sqrt(area_squared);
        else
            unit_normals[f] = Vec3d(nan, nan, nan);
        for (int j = 0; j < 3; ++j)
            vertex_faces[size_t(face[j])].push_back(f);
    }
    const double       cos_threshold = std::cos(threshold_degrees * PI / 180.);
    std::vector<Vec3f> normals(3 * num_faces, Vec3f::Zero());
    for (size_t i = 0; i < num_faces; ++i) {
        for (int j = 0; j < 3; ++j) {
            Vec3d sum = Vec3d::Zero();
            for (const size_t f : vertex_faces[size_t(its.indices[i][j])]) {
                const double area_squared = area_normals[f].squaredNorm();
                if (!(area_normals[f].allFinite() && area_squared > 0.))
                    continue;
                // A degenerate face i has a NaN unit normal, so every comparison is false and nothing is added.
                if (unit_normals[i].dot(unit_normals[f]) > cos_threshold)
                    sum += area_normals[f];
            }
            sum.normalize();
            normals[3 * i + size_t(j)] = sum.cast<float>();
        }
    }
    return normals;
}

static indexed_triangle_set rim_fanned_cylinder(int sides)
{
    indexed_triangle_set its;
    for (int z = 0; z < 2; ++z)
        for (int i = 0; i < sides; ++i) {
            const double angle = 2. * PI * i / sides;
            its.vertices.emplace_back(float(10. * std::cos(angle)), float(10. * std::sin(angle)), float(20 * z));
        }
    for (int i = 1; i + 1 < sides; ++i) {
        its.indices.emplace_back(0, i + 1, i);
        its.indices.emplace_back(sides, sides + i, sides + i + 1);
    }
    for (int i = 0; i < sides; ++i) {
        const int next = (i + 1) % sides;
        its.indices.emplace_back(i, next, sides + next);
        its.indices.emplace_back(i, sides + next, sides + i);
    }
    return its;
}

// A triangle fan around an apex raised apex_height above its rim, plus one degenerate face.
static indexed_triangle_set fan_with_degenerate_face(int segments, double radius, const Vec3d &center, double apex_height)
{
    indexed_triangle_set its;
    its.vertices.emplace_back((center + apex_height * Vec3d::UnitZ()).cast<float>());
    for (int i = 0; i < segments; ++i) {
        const double angle = 2. * PI * i / segments;
        its.vertices.emplace_back((center + radius * Vec3d(std::cos(angle), std::sin(angle), 0.)).cast<float>());
    }
    for (int i = 0; i < segments; ++i)
        its.indices.emplace_back(0, 1 + i, 1 + (i + 1) % segments);
    its.indices.emplace_back(1, 1, 2);
    return its;
}

static indexed_triangle_set with_nan_vertex(indexed_triangle_set its, size_t vertex_id)
{
    its.vertices[vertex_id].x() = std::numeric_limits<float>::quiet_NaN();
    return its;
}

// A flat fan plus one small face at its apex for each direction on a 1 degree grid, except 3 to 7 degrees from the
// fan, where faces would sit near the 5 degree threshold. The small faces come first.
static indexed_triangle_set fan_with_scattered_faces(int segments, int grid)
{
    indexed_triangle_set its       = fan_with_degenerate_face(segments, 10., Vec3d::Zero(), 0.);
    const size_t         fan_faces = its.indices.size();
    for (int a = 0; a < grid; ++a)
        for (int b = 0; b < grid; ++b) {
            const Vec3d  normal = Vec3d(std::tan((a - grid / 2) * PI / 180.), std::tan((b - grid / 2) * PI / 180.), 1.).normalized();
            const double tilt   = std::acos(std::clamp(normal.z(), -1., 1.)) * 180. / PI;
            if (tilt > 3. && tilt < 7.)
                continue;
            const Vec3d side = normal.unitOrthogonal();
            its.vertices.emplace_back(side.cast<float>());
            its.vertices.emplace_back(normal.cross(side).cast<float>());
            its.indices.emplace_back(0, int(its.vertices.size()) - 2, int(its.vertices.size()) - 1);
        }
    std::rotate(its.indices.begin(), its.indices.begin() + fan_faces, its.indices.end());
    return its;
}

// How many times longer smoothing takes than computing the face normals of the same mesh, best of 3 runs each.
// Other work on the machine can slow one of the two, so a ratio over the limit is measured again, 5 times at most.
static double smoothing_time_ratio(const indexed_triangle_set &its, double rounding, double limit)
{
    const auto best_ms = [](const auto &run) {
        double best = std::numeric_limits<double>::max();
        for (int i = 0; i < 3; ++i) {
            const auto started = std::chrono::steady_clock::now();
            run();
            best = std::min(best, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
        }
        return best;
    };
    double ratio = std::numeric_limits<double>::max();
    for (int attempt = 0; attempt < 5 && ratio >= limit; ++attempt) {
        const double face_normals_ms = best_ms([&its] { REQUIRE(its_face_normals(its).size() == its.indices.size()); });
        const double smoothing_ms    = best_ms([&its, rounding] { REQUIRE(its_smooth_corner_normals(its, 5., rounding).size() == 3 * its.indices.size()); });
        ratio = std::min(ratio, smoothing_ms / face_normals_ms);
    }
    return ratio;
}

static float max_deviation_between(const std::vector<Vec3f> &normals, const std::vector<Vec3f> &expected)
{
    REQUIRE(normals.size() == expected.size());
    float max_deviation = 0.f;
    for (size_t corner = 0; corner < normals.size(); ++corner)
        max_deviation = std::max(max_deviation, (normals[corner] - expected[corner]).norm());
    return max_deviation;
}

TEST_CASE("Smooth corner normals weight faces by area and leave out faces beyond the threshold", "[its]")
{
    // Around vertex 0: a flat face, one with half its area tilted 3 degrees across their shared edge 0-1, and one
    // tilted 6 degrees the other way, which is beyond 5 degrees from both.
    const float                s3 = 0.05233596f, c3 = 0.99862953f;
    const float                s6 = 0.10452846f, c6 = 0.99452190f;
    const indexed_triangle_set its({{0, 2, 1}, {0, 1, 3}, {0, 4, 5}},
                                   {{0.f, 0.f, 0.f}, {10.f, 0.f, 0.f}, {0.f, -20.f, 0.f}, {0.f, 10.f * c3, 10.f * s3},
                                    {-10.f, 0.f, 0.f}, {0.f, -10.f * c6, 10.f * s6}});
    const Vec3f flat(0.f, 0.f, 1.f);
    const Vec3f tilted(0.f, -s3, c3);
    const Vec3f beyond(0.f, s6, c6);
    // (2 * flat + tilted) normalized, 1 degree from flat. Without the weights it would be 1.5 degrees: (0, -0.026177, 0.999657).
    const Vec3f shared(0.f, -0.0174506f, 0.9998477f);
    const std::vector<Vec3f> expected{shared, flat, shared, shared, shared, tilted, beyond, beyond, beyond};
    CHECK_THAT(max_deviation_between(its_smooth_corner_normals(its, 5.), expected), WithinAbs(0., 1e-5));
}

TEST_CASE("Smooth corner normals match libigl where the averaged faces have equal areas or directions", "[its]")
{
    const indexed_triangle_set its = GENERATE(its_make_cylinder(10., 20., PI / 180.), rim_fanned_cylinder(180), its_make_cube(10., 20., 30.));
    CHECK_THAT(max_deviation_between(its_smooth_corner_normals(its, 5.), igl_corner_normals(its, 5.)), WithinAbs(0., 1e-5));
}

TEST_CASE("Smooth corner normals match comparing every pair of faces around a vertex", "[its]")
{
    // The raised fan's faces differ by up to 5 degrees around its apex, at the smoothing threshold.
    const indexed_triangle_set its =
        GENERATE(its_make_sphere(10., PI / 90.), its_make_sphere(10., PI / 12.), its_make_cylinder(10., 20., PI / 180.),
                 rim_fanned_cylinder(180), fan_with_degenerate_face(400, 10., Vec3d::Zero(), 0.),
                 fan_with_degenerate_face(400, 10., Vec3d(150., 150., 0.), 0.),
                 fan_with_degenerate_face(360, 10., Vec3d::Zero(), 10. * std::tan(2.5 * PI / 180.)),
                 with_nan_vertex(fan_with_degenerate_face(400, 10., Vec3d::Zero(), 0.5), 5), its_make_cube(10., 20., 30.));
    const std::vector<Vec3f> normals = its_smooth_corner_normals(its, 5.);
    CHECK(std::all_of(normals.begin(), normals.end(), [](const Vec3f &normal) { return normal.allFinite(); }));
    CHECK_THAT(max_deviation_between(normals, pairwise_corner_normals(its, 5.)), WithinAbs(0., 1e-5));
}

// Tilts the mesh by tilt_degrees and rounds its coordinates to step, as a mesh file with few decimals does.
static indexed_triangle_set tilted_and_rounded(indexed_triangle_set its, double tilt_degrees, double step)
{
    its_transform(its, Geometry::rotation_transform({tilt_degrees * PI / 180., 0., 0.3}));
    for (stl_vertex &vertex : its.vertices)
        vertex = ((vertex.cast<double>() / step).array().round() * step).matrix().cast<float>();
    return its;
}

// A flat 20 mm plate fanned from one corner, with the opposite corner rounded by slivers 0.04 mm wide at most.
static indexed_triangle_set plate_with_slivers()
{
    indexed_triangle_set its;
    its.vertices = {{0.f, 0.f, 0.f}, {20.f, 0.f, 0.f}};
    for (int i = 0; i <= 40; ++i) {
        const double angle = 0.5 * PI * i / 40;
        its.vertices.emplace_back(float(19. + std::cos(angle)), float(19. + std::sin(angle)), 0.f);
    }
    its.vertices.emplace_back(0.f, 20.f, 0.f);
    for (int i = 1; i + 1 < int(its.vertices.size()); ++i)
        its.indices.emplace_back(0, i, i + 1);
    return its;
}

static double max_degrees_from(const Vec3d &direction, const std::vector<Vec3f> &normals)
{
    double min_cos = 1.;
    for (const Vec3f &normal : normals)
        min_cos = std::min(min_cos, normal.cast<double>().dot(direction));
    return std::acos(std::clamp(min_cos, -1., 1.)) * 180. / PI;
}

TEST_CASE("Smooth corner normals of a flat face joined by slivers ignore the rounding of its coordinates", "[its]")
{
    const indexed_triangle_set its   = tilted_and_rounded(plate_with_slivers(), 5.5, 0.001);
    const Vec3d                plane = Geometry::rotation_transform({5.5 * PI / 180., 0., 0.3}).linear() * Vec3d::UnitZ();
    // Averaging alone leaves the slivers tilted, as the vertices on the rounded corner belong to slivers only.
    CHECK(max_degrees_from(plane, its_smooth_corner_normals(its, 5.)) > 0.3);
    CHECK(max_degrees_from(plane, its_smooth_corner_normals(its, 5., 0.001)) < 0.05);
}

TEST_CASE("Smooth corner normals ignore a vertex exactly one rounding step off a flat face", "[its]")
{
    // In floats, one step of 0.001 mm is slightly longer than 0.001.
    const float                z = GENERATE(0.f, 100.f);
    const indexed_triangle_set its({{0, 1, 2}, {0, 3, 1}}, {{0.f, 0.f, z}, {20.f, 0.f, z}, {10.f, 20.f, z}, {10.f, -0.05f, z + 0.001f}});
    CHECK(max_degrees_from(Vec3d::UnitZ(), its_smooth_corner_normals(its, 5.)) > 1.);
    CHECK(max_degrees_from(Vec3d::UnitZ(), its_smooth_corner_normals(its, 5., 0.001)) < 0.05);
}

TEST_CASE("Smooth corner normals take the direction of a thick face over that of a longer sliver with more area", "[its]")
{
    // The first face is flat and 0.6 mm thick. The second one, 0.02 mm thick and 50 mm long, has more area and is tilted
    // 0.5 degrees by its last vertex. The third one, 10 times thinner, continues the second one.
    const Vec3f                b(1.f, 0.f, 0.f);
    const Vec3f                c(50.f, 1.f, 0.009f);
    const indexed_triangle_set its({{0, 2, 1}, {0, 1, 3}, {0, 3, 4}}, {{0.f, 0.f, 0.f}, b, {0.5f, -0.6f, 0.f}, c, 0.5f * c - 0.095f * b});
    CHECK(max_degrees_from(Vec3d::UnitZ(), its_smooth_corner_normals(its, 5.)) > 0.3);
    CHECK(max_degrees_from(Vec3d::UnitZ(), its_smooth_corner_normals(its, 5., 0.01)) < 0.05);
}

TEST_CASE("Ignoring the rounding of the coordinates keeps the smooth corner normals of real shapes", "[its]")
{
    // The last one is a plate with a 0.05 mm wide chamfer at 4 degrees, which drops 3.5 times the rounding.
    indexed_triangle_set chamfered;
    const float          drop = float(0.05 * std::tan(4. * PI / 180.));
    chamfered.vertices = {{0.f, 0.f, 0.f}, {20.f, 0.f, 0.f}, {20.f, 20.f, 0.f}, {0.f, 20.f, 0.f}, {20.05f, 0.f, -drop}, {20.05f, 20.f, -drop}};
    chamfered.indices  = {{0, 1, 2}, {0, 2, 3}, {1, 4, 5}, {1, 5, 2}};
    const indexed_triangle_set its = tilted_and_rounded(GENERATE_COPY(its_make_sphere(10., PI / 90.), its_make_sphere(10., PI / 12.),
                                                                      its_make_torus(20., 2., 0.05, 0.3), chamfered), 5.5, 0.001);
    const std::vector<Vec3f> expected = its_smooth_corner_normals(its, 5.);
    const std::vector<Vec3f> normals  = its_smooth_corner_normals(its, 5., 0.001);
    CHECK_THAT(max_deviation_between(normals, expected), WithinAbs(0., 1e-6));
}

TEST_CASE("Smooth corner normals are zero for a mesh with an index outside its vertices", "[its]")
{
    indexed_triangle_set its = fan_with_degenerate_face(10, 10., Vec3d::Zero(), 1.);
    its.indices.emplace_back(0, 1, int(its.vertices.size()));
    for (const Vec3f &normal : its_smooth_corner_normals(its, 5.))
        CHECK_THAT(normal.norm(), WithinAbs(0., 0.));
}

TEST_CASE("Smoothing a large tilted flat fan far from the origin costs a small multiple of its face normals", "[its][slow]")
{
    // Tilted, so rounding its vertices to float scatters the face normals.
    indexed_triangle_set its = fan_with_degenerate_face(30000, 50., Vec3d::Zero(), 0.);
    its_transform(its, Geometry::translation_transform({150., 150., 100.}) * Geometry::rotation_transform({0.5, 0.3, 0.}));
    const double ratio = smoothing_time_ratio(its, GENERATE(0., 0.001), 100.);
    // Comparing every pair of faces around the apex takes thousands of times longer.
    CHECK(ratio < 100.);
}

TEST_CASE("Smoothing a fan with thousands of faces that repeat its apex costs a small multiple of its face normals", "[its][slow]")
{
    const int            segments = 30000;
    indexed_triangle_set its      = fan_with_degenerate_face(segments, 10., Vec3d::Zero(), 0.);
    for (int i = 1; i <= segments; ++i)
        its.indices.emplace_back(0, 0, i);
    const double ratio = smoothing_time_ratio(its, GENERATE(0., 0.001), 100.);
    // Looking for the neighbors of those faces around the apex takes hundreds of times longer.
    CHECK(ratio < 100.);
}

TEST_CASE("Smoothing a vertex shared by one large flat group and thousands of small ones costs a small multiple of its face normals", "[its][slow]")
{
    const double ratio = smoothing_time_ratio(fan_with_scattered_faces(1000000, 80), GENERATE(0., 0.001), 100.);
    // Scanning every face once per group, or every group for each face, takes hundreds of times longer.
    CHECK(ratio < 100.);
}

TEST_CASE("A torus has its own segment counts around the ring and around the tube", "[its]")
{
    const double               r     = 20.;
    const double               h     = 2.;
    const indexed_triangle_set torus = its_make_torus(r, h, 0.05, 0.3);
    // ceil(2 pi / 0.05) = 126 segments around the ring, ceil(2 pi / 0.3) = 21 around the tube.
    CHECK(torus.vertices.size() == 126 * 21);
    CHECK(torus.indices.size() == 2 * 126 * 21);
    // The true torus holds 2 pi^2 r h^2; 21 segments around the tube lose about 1.5 % of it.
    CHECK_THAT(its_mass_properties(torus).volume, WithinRel(2. * PI * PI * r * h * h, 0.02));
}
