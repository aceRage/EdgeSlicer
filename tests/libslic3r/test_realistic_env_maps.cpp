// Realistic view environment maps (OrcaSlicer #18534): which files the Environment map list offers,
// and which file a stored choice resolves to. Listing is GL-free (libslic3r/RealisticEnvMaps).

#include <catch2/catch.hpp>

#include "libslic3r/RealisticEnvMaps.hpp"

#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include <fstream>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

void write_stub(const fs::path &path)
{
    std::ofstream(path.string()) << "x";
}

std::vector<std::string> names_of(const std::vector<fs::path> &files, const fs::path &user_dir)
{
    std::vector<std::string> names;
    for (const fs::path &file : files)
        names.push_back((file.parent_path() == user_dir ? "user/" : "shipped/") + file.filename().string());
    return names;
}

} // namespace

TEST_CASE("realistic env maps keep PNG and JPEG and skip other files", "[RealisticEnvMap]")
{
    const fs::path root = fs::temp_directory_path() / "edge-realistic-env-maps-ext";
    fs::remove_all(root);
    fs::create_directories(root);
    for (const char *name : { "b.JPG", "a.png", "c.jpeg", "d.bmp", "e.txt" })
        write_stub(root / name);

    boost::system::error_code ec;
    fs::create_symlink("loop.png", root / "loop.png", ec);

    const std::vector<fs::path> files = realistic_env_map_files_in(root);
    std::vector<std::string>    names;
    for (const fs::path &file : files)
        names.push_back(file.filename().string());
    CHECK(names == std::vector<std::string>{ "a.png", "b.JPG", "c.jpeg" });

    fs::remove_all(root);
}

TEST_CASE("realistic env maps list shipped files then the user's own", "[RealisticEnvMap]")
{
    const fs::path root      = fs::temp_directory_path() / "edge-realistic-env-maps-list";
    const fs::path resources = root / "resources";
    const fs::path data      = root / "data";
    const fs::path shipped   = resources / REALISTIC_ENV_MAPS_DIR;
    const fs::path user      = data / REALISTIC_ENV_MAPS_DIR;
    fs::remove_all(root);
    fs::create_directories(shipped);
    write_stub(shipped / "Studio A Light.jpg");
    write_stub(shipped / "Studio B Dark.jpg");

    CHECK(names_of(realistic_env_map_files(resources, data), user) ==
          std::vector<std::string>{ "shipped/Studio A Light.jpg", "shipped/Studio B Dark.jpg" });

    fs::create_directories(user);
    write_stub(user / "My Studio.png");
    write_stub(user / "Studio B Dark.jpg");
    write_stub(user / "notes.txt");
    CHECK(names_of(realistic_env_map_files(resources, data), user) ==
          std::vector<std::string>{ "shipped/Studio A Light.jpg", "user/Studio B Dark.jpg", "user/My Studio.png" });

    fs::remove_all(root);
}

TEST_CASE("realistic env maps resolve disable a missing name and a present file", "[RealisticEnvMap]")
{
    const fs::path a = "shipped/Studio A Light.jpg";
    const fs::path b = "user/Mine.png";
    const std::vector<fs::path> files{ a, b };

    CHECK(resolve_realistic_env_map("disable", files).empty());
    CHECK(resolve_realistic_env_map("", files).empty());
    CHECK(resolve_realistic_env_map("Mine.png", files) == b);
    CHECK(resolve_realistic_env_map("gone.jpg", files) == a);
    CHECK(resolve_realistic_env_map("Mine.png", {}).empty());
}

TEST_CASE("realistic env maps ship the six studio images", "[RealisticEnvMap]")
{
    const fs::path resources = fs::path(TEST_DATA_DIR) / ".." / ".." / "resources";
    const auto     files     = realistic_env_map_files_in(resources / REALISTIC_ENV_MAPS_DIR);
    std::vector<std::string> names;
    for (const fs::path &file : files)
        names.push_back(file.filename().string());
    // Baked by scripts/bake_realistic_env_maps.py from the Showcase HDRIs; see resources/env_maps/README.md.
    CHECK(names == std::vector<std::string>{ "Loft Studio Dark.jpg", "Loft Studio Light.jpg", "Softbox Studio Dark.jpg",
                                             "Softbox Studio Light.jpg", "Workshop Window Dark.jpg",
                                             "Workshop Window Light.jpg" });
}
