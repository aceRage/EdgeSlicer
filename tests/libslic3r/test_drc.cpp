#include <catch2/catch.hpp>

#include <fstream>
#include <string>
#include <vector>

#include <boost/filesystem.hpp>

#include "libslic3r/Format/DRC.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;
using Catch::Matchers::WithinRel;

static std::string drc_data_path(const char *name) { return std::string(TEST_DATA_DIR) + "/test_drc/" + name; }

// A scratch folder that is removed with the test.
struct DrcTempDir
{
    boost::filesystem::path path;
    DrcTempDir() : path(boost::filesystem::temp_directory_path() / boost::filesystem::unique_path("edge_drc_test_%%%%-%%%%-%%%%"))
    {
        boost::filesystem::create_directories(path);
    }
    ~DrcTempDir()
    {
        boost::system::error_code ec;
        boost::filesystem::remove_all(path, ec);
    }
};

TEST_CASE("A Draco file written by OrcaSlicer loads as a mesh", "[drc]")
{
    // OrcaPlug_v2.drc from OrcaSlicer's handy models: a 22 x 22 x 9.8 mm plug of 9454 triangles.
    TriangleMesh mesh;
    REQUIRE(load_drc(drc_data_path("OrcaPlug_v2.drc").c_str(), &mesh));
    CHECK(mesh.facets_count() == 9454);
    const BoundingBoxf3 bb = mesh.bounding_box();
    CHECK_THAT(bb.size().x(), WithinAbs(22., 0.05));
    CHECK_THAT(bb.size().y(), WithinAbs(22., 0.05));
    CHECK_THAT(bb.size().z(), WithinAbs(9.8, 0.05));
    CHECK(mesh.volume() > 0.);
}

TEST_CASE("Model::read_from_file opens a .drc file as one object", "[drc]")
{
    Model model = Model::read_from_file(drc_data_path("OrcaPlug_v2.drc"));
    REQUIRE(model.objects.size() == 1);
    REQUIRE(model.objects.front()->volumes.size() == 1);
    CHECK(model.objects.front()->name == "OrcaPlug_v2.drc");
    CHECK(model.objects.front()->volumes.front()->mesh().facets_count() == 9454);
}

TEST_CASE("A mesh survives a Draco round trip", "[drc]")
{
    DrcTempDir        dir;
    const std::string file = (dir.path / "sphere.drc").string();
    TriangleMesh      sphere(its_make_sphere(10., PI / 18.));
    const size_t      facets = sphere.facets_count();
    const double      volume = sphere.volume();

    SECTION("without quantization the vertices are exact")
    {
        REQUIRE(store_drc(file.c_str(), &sphere, DRC_BITS_DEFAULT));
        TriangleMesh loaded;
        REQUIRE(load_drc(file.c_str(), &loaded));
        CHECK(loaded.facets_count() == facets);
        // The vertices are exact but come back in another order, so the float sum differs in the last digits.
        CHECK_THAT(loaded.volume(), WithinRel(volume, 1e-4));
    }
    SECTION("with 14 bit quantization the shape is kept closely")
    {
        REQUIRE(store_drc(file.c_str(), &sphere, 14));
        TriangleMesh loaded;
        REQUIRE(load_drc(file.c_str(), &loaded));
        CHECK(loaded.facets_count() == facets);
        CHECK_THAT(loaded.volume(), WithinRel(volume, 1e-3));
    }
}

TEST_CASE("Broken Draco files are refused, not crashed on", "[drc]")
{
    DrcTempDir   dir;
    TriangleMesh mesh;

    SECTION("a missing file")
    {
        CHECK_FALSE(load_drc((dir.path / "missing.drc").string().c_str(), &mesh));
    }
    SECTION("a file that is not Draco")
    {
        const std::string file = (dir.path / "text.drc").string();
        std::ofstream(file, std::ios::binary) << "solid not a draco file\nendsolid\n";
        CHECK_FALSE(load_drc(file.c_str(), &mesh));
    }
    SECTION("a truncated Draco file")
    {
        std::ifstream     in(drc_data_path("OrcaPlug_v2.drc"), std::ios::binary);
        std::vector<char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        REQUIRE(bytes.size() > 4000);
        const std::string file = (dir.path / "cut.drc").string();
        std::ofstream(file, std::ios::binary).write(bytes.data(), 4000);
        CHECK_FALSE(load_drc(file.c_str(), &mesh));
    }
}
