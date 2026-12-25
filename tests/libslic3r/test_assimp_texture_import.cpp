#include <catch2/catch.hpp>

#include "libslic3r/Format/AssimpImport.hpp"
#include "libslic3r/TexturePainting.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <array>
#include <map>
#include <set>
#include <string>
#include <utility>

using namespace Slic3r;

namespace {

std::string assimp_path(const char *name)
{
    return std::string(TEST_DATA_DIR) + "/test_assimp/" + name;
}

} // namespace

// Regression for MR720 i6: solid baseColorFactor materials carry no bitmap, so
// the import gate used to see neither textures nor precomputed face colours and
// both regions inherited the default filament.
TEST_CASE("Solid materials become per-face colours", "[assimp]")
{
    TexturedMesh mesh;
    std::string  error;
    REQUIRE(load_assimp_textured_model(assimp_path("two_material_solid.gltf"), mesh, &error));

    REQUIRE(mesh.textures.empty());
    REQUIRE(mesh.indices.size() == 12);
    REQUIRE(mesh.precomputed_face_colors.size() == mesh.indices.size());

    const std::set<std::array<std::size_t, 3>> colors(
        mesh.precomputed_face_colors.begin(), mesh.precomputed_face_colors.end());
    REQUIRE(colors.size() == 2);
    REQUIRE(colors.count({255, 0, 0}) == 1);
    REQUIRE(colors.count({0, 255, 0}) == 1);

    // The dialog's compute path: two clusters, each matched to its own filament.
    PaintedMesh             painted;
    TexturePaintingSettings settings;
    settings.target_colors_num = 4;
    REQUIRE(face_colors_to_painting(mesh, painted, settings));
    REQUIRE(painted.cluster_colors.size() == 2);
    REQUIRE(painted.face_colors.size() == painted.indices.size());

    const std::vector<std::array<float, 4>> filaments = {{1.f, 0.f, 0.f, 1.f}, {0.f, 1.f, 0.f, 1.f}};
    const std::vector<FilamentMatch>        matches = match_clusters_to_filaments(painted.cluster_colors, filaments, {});
    REQUIRE(matches.size() == 2);
    for (const FilamentMatch &match : matches) {
        if (match.cluster_color == std::array<std::size_t, 3>{255, 0, 0})
            REQUIRE(match.filament_index == 0);
        else if (match.cluster_color == std::array<std::size_t, 3>{0, 255, 0})
            REQUIRE(match.filament_index == 1);
        else
            FAIL("unexpected cluster colour");
    }
}

// Assimp splits vertices wherever any attribute differs (here: the two glTF
// primitives each carry their own copy of the cube's 8 corners). The importer
// welds identical positions so the cube is closed - no open edge to "repair" -
// and keeps the UVs per face corner (review 2026-12-17, finding m).
TEST_CASE("Assimp import welds identical positions and keeps per-corner UVs", "[assimp]")
{
    TexturedMesh mesh;
    REQUIRE(load_assimp_textured_model(assimp_path("two_material_solid.gltf"), mesh, nullptr));

    REQUIRE(mesh.indices.size() == 12);
    CHECK(mesh.vertices.size() == 8);
    REQUIRE(mesh.has_face_uvs());
    CHECK(mesh.uv_indices.size() == mesh.indices.size());
    CHECK(mesh.material_ids.size() == mesh.indices.size());
    for (const auto &uv : mesh.uv_indices)
        for (int i : uv)
            CHECK((i >= 0 && size_t(i) < mesh.uv_coords.size()));

    // Closed: every undirected edge is shared by exactly two triangles.
    std::map<std::pair<int, int>, int> edge_use;
    for (const auto &f : mesh.indices)
        for (int i = 0; i < 3; ++i) {
            const int a = f[i], b = f[(i + 1) % 3];
            ++edge_use[{std::min(a, b), std::max(a, b)}];
        }
    for (const auto &[edge, count] : edge_use)
        CHECK(count == 2);
}

namespace {

// The cube both tests below start from: 20 mm-in-metres (0.02) and away from the origin, as a
// file in metres would place it.
indexed_triangle_set raw_cube_in_meters()
{
    indexed_triangle_set its = its_make_cube(0.02, 0.02, 0.02);
    for (Vec3f &v : its.vertices)
        v += Vec3f(0.1f, 0.2f, 0.05f);
    return its;
}

// Half the faces one colour, half the other, matched to filaments 1 and 2.
PaintedMesh painted_from(const indexed_triangle_set &its, float scale)
{
    PaintedMesh painted;
    for (const Vec3f &v : its.vertices)
        painted.vertices.push_back({v.x() * scale, v.y() * scale, v.z() * scale});
    for (const Vec3i32 &f : its.indices)
        painted.indices.push_back({f[0], f[1], f[2]});
    for (size_t i = 0; i < its.indices.size(); ++i)
        painted.face_colors.push_back(i < its.indices.size() / 2 ? std::array<std::size_t, 3>{255, 0, 0}
                                                                  : std::array<std::size_t, 3>{0, 255, 0});
    painted.cluster_colors = {{255, 0, 0}, {0, 255, 0}};
    return painted;
}

std::vector<FilamentMatch> two_matches()
{
    std::vector<FilamentMatch> matches(2);
    matches[0].cluster_index = 0; matches[0].filament_index = 0;
    matches[1].cluster_index = 1; matches[1].filament_index = 1;
    return matches;
}

// What Plater::load_files does to a freshly read FBX object before the texture dialog.
ModelObject *add_loaded_object(Model &model)
{
    ModelObject *obj = model.add_object("cube", "cube.fbx", TriangleMesh(raw_cube_in_meters()));
    obj->center_around_origin(false);
    return obj;
}

void check_same_geometry(const ModelObject &painted_obj, const ModelObject &reference)
{
    const ModelVolume &vol = *painted_obj.volumes.front();
    const ModelVolume &ref = *reference.volumes.front();
    const BoundingBoxf3 bb     = vol.mesh().transformed_bounding_box(vol.get_matrix());
    const BoundingBoxf3 ref_bb = ref.mesh().transformed_bounding_box(ref.get_matrix());
    CHECK(bb.size().isApprox(ref_bb.size(), 1e-3));
    CHECK((bb.center() - ref_bb.center()).norm() < 1e-3);
    CHECK((painted_obj.origin_translation - reference.origin_translation).norm() < 1e-3);
}

void check_painted_halves(const ModelVolume &vol)
{
    CHECK(vol.mmu_segmentation_facets.get_facets(vol, EnforcerBlockerType::Extruder1).indices.size() == 6);
    CHECK(vol.mmu_segmentation_facets.get_facets(vol, EnforcerBlockerType::Extruder2).indices.size() == 6);
}

} // namespace

// Review 2026-12-17 (f): Plater now runs the "maybe in meters?" prompt after the texture dialog for a
// single textured file (Snapmaker's defer_load_prompts), so the painted mesh - built from the raw
// texture mesh in the file's units - replaces an unconverted volume and the conversion scales the
// painted result. The object must end up exactly where and as large as the plain geometry would.
TEST_CASE("Painted mesh applied before the meter conversion keeps size and offset", "[assimp]")
{
    Model reference_model;
    ModelObject *reference = add_loaded_object(reference_model);
    reference_model.convert_from_meters(true);
    REQUIRE(reference->volumes.front()->source.is_converted_from_meters);

    Model model;
    ModelObject *obj = add_loaded_object(model);
    ModelVolume *vol = obj->volumes.front();

    // Stale per-face data from an earlier mesh must not survive the replacement (review finding l).
    {
        TriangleSelector selector(vol->mesh());
        selector.set_facet(0, EnforcerBlockerType::ENFORCER);
        vol->supported_facets.set(selector);
        vol->seam_facets.set(selector);
        vol->exterior_facets.set(selector);
    }

    REQUIRE(apply_painted_mesh_to_volume(painted_from(raw_cube_in_meters(), 1.f), two_matches(), *vol));
    CHECK(vol->supported_facets.empty());
    CHECK(vol->seam_facets.empty());
    CHECK(vol->exterior_facets.empty());
    CHECK_FALSE(vol->has_texture_uv());

    model.convert_from_meters(true);
    REQUIRE(vol->source.is_converted_from_meters);

    check_same_geometry(*obj, *reference);
    CHECK(vol->mesh().bounding_box().size().isApprox(Vec3d(20., 20., 20.), 1e-3));
    check_painted_halves(*vol);
}

// The other order, the one apply_painted_mesh_to_volume compensates for itself: a volume already
// converted from meters receives a painted mesh in millimetres (source.mesh_offset still in metres).
TEST_CASE("Painted mesh applied to a converted-scale volume keeps size and offset", "[assimp]")
{
    Model reference_model;
    ModelObject *reference = add_loaded_object(reference_model);
    reference_model.convert_from_meters(true);

    Model model;
    ModelObject *obj = add_loaded_object(model);
    model.convert_from_meters(true);
    ModelVolume *vol = obj->volumes.front();
    REQUIRE(vol->source.is_converted_from_meters);

    REQUIRE(apply_painted_mesh_to_volume(painted_from(raw_cube_in_meters(), 1000.f), two_matches(), *vol));

    check_same_geometry(*obj, *reference);
    CHECK(vol->mesh().bounding_box().size().isApprox(Vec3d(20., 20., 20.), 1e-3));
    check_painted_halves(*vol);
}

// A single flat colour has nothing to simplify or map: keep the plain geometry
// path so untextured single-material models do not open the import dialog.
TEST_CASE("A single solid material stays on the geometry path", "[assimp]")
{
    TexturedMesh mesh;
    REQUIRE(load_assimp_textured_model(assimp_path("single_material_solid.gltf"), mesh, nullptr));

    REQUIRE(mesh.textures.empty());
    REQUIRE(mesh.indices.size() == 6);
    REQUIRE(mesh.precomputed_face_colors.empty());
}

// Multi-texture models pack their bitmaps into one vertical atlas. The remapped
// atlas UVs must use the same (dim - 1) texel convention as get_pixel_color();
// mapping by the full extents put each band's edge rows between two bitmaps, so
// bilinear taps blended neighbouring colours and a two-colour model reported
// hundreds of distinct samples (and painted blended colours along the seams).
TEST_CASE("Multi-texture atlas keeps flat colours flat", "[assimp]")
{
    auto flat_texture = [](unsigned char r, unsigned char g, unsigned char b) {
        TextureImage img;
        img.width    = 8;
        img.height   = 8;
        img.channels = 3;
        img.data.resize(8 * 8 * 3);
        for (size_t p = 0; p < 8 * 8; ++p) {
            img.data[p * 3 + 0] = r;
            img.data[p * 3 + 1] = g;
            img.data[p * 3 + 2] = b;
        }
        return img;
    };

    // Closed tetrahedron; one of its faces has all three UVs in v = 0.95..1, the
    // band that used to bleed into the next atlas row.
    auto add_tetrahedron = [](TexturedMesh &mesh, float x, int material) {
        const int base = static_cast<int>(mesh.vertices.size());
        mesh.vertices.push_back({x, 0.f, 0.f});
        mesh.vertices.push_back({x + 1.f, 0.f, 0.f});
        mesh.vertices.push_back({x, 1.f, 0.f});
        mesh.vertices.push_back({x, 0.f, 1.f});
        mesh.uvs.push_back({0.f, 0.95f});
        mesh.uvs.push_back({1.f, 0.95f});
        mesh.uvs.push_back({0.5f, 1.f});
        mesh.uvs.push_back({0.5f, 0.5f});
        const std::array<std::array<int, 3>, 4> faces = {{{{0, 2, 1}}, {{0, 1, 3}}, {{1, 2, 3}}, {{2, 0, 3}}}};
        for (const auto &face : faces) {
            mesh.indices.push_back({base + face[0], base + face[1], base + face[2]});
            mesh.material_ids.push_back(material);
        }
    };

    TexturedMesh mesh;
    add_tetrahedron(mesh, 0.f, 0);
    add_tetrahedron(mesh, 3.f, 1);
    mesh.textures.push_back(flat_texture(255, 0, 0));
    mesh.textures.push_back(flat_texture(0, 255, 0));
    mesh.material_texture_map = {0, 1};
    mesh.material_colors.push_back({1.f, 0.f, 0.f, 1.f});
    mesh.material_colors.push_back({0.f, 1.f, 0.f, 1.f});

    PaintedMesh             painted;
    TexturePaintingSettings settings;
    settings.oversampling_iters = 1;
    std::vector<std::array<std::size_t, 3>> sampled;
    REQUIRE(texture_to_painting(mesh, painted, settings, nullptr, nullptr, &sampled));
    REQUIRE(!sampled.empty());

    const std::set<std::array<std::size_t, 3>> colors(sampled.begin(), sampled.end());
    REQUIRE(colors.size() == 2);
    REQUIRE(colors.count({255, 0, 0}) == 1);
    REQUIRE(colors.count({0, 255, 0}) == 1);
}

// A model can mix one bitmap with a baseColorFactor-only material. The solid
// swatch is appended as the atlas's last two rows; targeting the very last row
// makes its UV exactly 1.0, which get_pixel_color() wraps back to row 0 (the
// bitmap), so the solid cube was painted with the texture colour.
TEST_CASE("A solid material after a texture keeps its own colour", "[assimp]")
{
    auto flat_texture = [](unsigned char r, unsigned char g, unsigned char b) {
        TextureImage img;
        img.width    = 16;
        img.height   = 16;
        img.channels = 3;
        img.data.resize(16 * 16 * 3);
        for (size_t p = 0; p < 16 * 16; ++p) {
            img.data[p * 3 + 0] = r;
            img.data[p * 3 + 1] = g;
            img.data[p * 3 + 2] = b;
        }
        return img;
    };

    auto add_tetrahedron = [](TexturedMesh &mesh, float x, int material) {
        const int base = static_cast<int>(mesh.vertices.size());
        mesh.vertices.push_back({x, 0.f, 0.f});
        mesh.vertices.push_back({x + 1.f, 0.f, 0.f});
        mesh.vertices.push_back({x, 1.f, 0.f});
        mesh.vertices.push_back({x, 0.f, 1.f});
        mesh.uvs.push_back({0.f, 0.f});
        mesh.uvs.push_back({1.f, 0.f});
        mesh.uvs.push_back({0.f, 1.f});
        mesh.uvs.push_back({1.f, 1.f});
        const std::array<std::array<int, 3>, 4> faces = {{{{0, 2, 1}}, {{0, 1, 3}}, {{1, 2, 3}}, {{2, 0, 3}}}};
        for (const auto &face : faces) {
            mesh.indices.push_back({base + face[0], base + face[1], base + face[2]});
            mesh.material_ids.push_back(material);
        }
    };

    TexturedMesh mesh;
    add_tetrahedron(mesh, 0.f, 0); // bitmap material
    add_tetrahedron(mesh, 3.f, 1); // baseColorFactor-only material
    mesh.textures.push_back(flat_texture(0, 255, 0));
    mesh.material_texture_map = {0, -1};
    mesh.material_colors.push_back({0.f, 1.f, 0.f, 1.f});
    mesh.material_colors.push_back({1.f, 0.f, 0.f, 1.f});

    PaintedMesh             painted;
    TexturePaintingSettings settings;
    settings.oversampling_iters = 1;
    std::vector<std::array<std::size_t, 3>> sampled;
    REQUIRE(texture_to_painting(mesh, painted, settings, nullptr, nullptr, &sampled));
    REQUIRE(!sampled.empty());

    const std::set<std::array<std::size_t, 3>> colors(sampled.begin(), sampled.end());
    REQUIRE(colors.size() == 2);
    REQUIRE(colors.count({0, 255, 0}) == 1);
    REQUIRE(colors.count({255, 0, 0}) == 1);
}
