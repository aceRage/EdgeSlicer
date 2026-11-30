// OrcaSlicer #17730: resource textures whose full path is longer than Windows' MAX_PATH are listed
// and loaded. The files are written through extended_path(), as plugin extraction writes them.
#include <catch2/catch.hpp>

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>
#include <boost/system/error_code.hpp>
#include <wx/image.h>
#include <wx/imagbmp.h>

#include <cstdint>
#include <string>
#include <vector>

#include <libslic3r/Utils.hpp>
#include <slic3r/GUI/TextureLibrary.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>

#include "plugin_test_utils.hpp"

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

// A 4x4, 24-bit, uncompressed gray BMP.
std::string make_gray_bmp(int size, std::uint8_t value)
{
    const int          row_bytes  = (size * 3 + 3) / 4 * 4;
    const std::uint32_t pixel_data = std::uint32_t(row_bytes) * std::uint32_t(size);
    const std::uint32_t file_size  = 54u + pixel_data;
    std::string        out;
    auto put16 = [&out](std::uint16_t v) { out.push_back(char(v & 0xFF)); out.push_back(char(v >> 8)); };
    auto put32 = [&out](std::uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(char((v >> (8 * i)) & 0xFF)); };
    out += "BM";
    put32(file_size);
    put32(0);
    put32(54);
    put32(40);
    put32(std::uint32_t(size));
    put32(std::uint32_t(size));
    put16(1);
    put16(24);
    put32(0);
    put32(pixel_data);
    put32(2835);
    put32(2835);
    put32(0);
    put32(0);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x)
            for (int c = 0; c < 3; ++c)
                out.push_back(char(value));
        for (int pad = size * 3; pad < row_bytes; ++pad)
            out.push_back('\0');
    }
    return out;
}

// A file named with 240 characters (below the NTFS 255 limit per component) inside `dir`, so its full
// path is longer than the 260-character MAX_PATH the Win32 APIs enforce when LongPathsEnabled is off.
fs::path write_long_path_file(const fs::path& dir, const std::string& ext, const std::string& contents)
{
    const fs::path file = dir / (std::string(240, 'a') + ext);
    REQUIRE(file.string().size() > 260);
    fs::create_directories(extended_path(dir));
    fs::ofstream out(extended_path(file), std::ios::binary | std::ios::trunc);
    REQUIRE(bool(out));
    out.write(contents.data(), std::streamsize(contents.size()));
    out.close();
    REQUIRE(bool(out));
    return file;
}

} // namespace

TEST_CASE("A texture whose full path is longer than MAX_PATH is listed", "[PluginResourceTexture][PluginFsUtils]")
{
    ScopedTemporaryDir root("tex-long");
    const fs::path     file = write_long_path_file(root.path() / "textures", ".png", "not decoded by the listing");

    std::string                    error;
    const std::vector<std::string> files =
        collect_resource_texture_files((root.path() / "textures").string(), root.path().string(), error);

    CHECK(error.empty());
    REQUIRE(files.size() == 1);
    CHECK(fs::path(files.front()).filename() == file.filename());

    // ScopedTemporaryDir's plain remove_all cannot reach past MAX_PATH on Windows.
    boost::system::error_code ec;
    fs::remove(extended_path(file), ec);
}

TEST_CASE("A texture whose full path is longer than MAX_PATH loads", "[PluginResourceTexture]")
{
    // A BMP is not a PNG, so this goes through the decode fallback that used to reopen the file by name.
    if (!wxImage::FindHandler(wxBITMAP_TYPE_BMP))
        wxImage::AddHandler(new wxBMPHandler);

    ScopedTemporaryDir root("tex-long-load");
    const fs::path     file = write_long_path_file(root.path() / "textures", ".bmp", make_gray_bmp(4, 128));

    std::string error;
    const auto  bytes = GUI::load_texture_image_data(file.string(), error);

    CHECK(error.empty());
    REQUIRE(bytes != nullptr);
    CHECK_FALSE(bytes->empty());

    boost::system::error_code ec;
    fs::remove(extended_path(file), ec);
}
