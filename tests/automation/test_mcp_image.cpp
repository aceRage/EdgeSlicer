#include <catch2/catch.hpp>

// Edge, phase 4 of the MCP port: a picture as a tool's result (McpImage.hpp). The size limits, the downscale, the
// PNG and the image block are checked here without a window; the capture itself (GLCanvas3D::render_and_capture()
// and WindowCapture.cpp) needs a running copy and is checked by tools/mcp/edge_mcp.py --check screenshot.

#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/Mcp/McpImage.hpp"
#include "slic3r/GUI/Mcp/McpProtocol.hpp"

#include <miniz.h>

#include <nlohmann/json.hpp>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

using namespace Slic3r::GUI;
using namespace Slic3r::GUI::Mcp;
using nlohmann::json;

namespace {

RgbImage solid(int width, int height, unsigned char r, unsigned char g, unsigned char b)
{
    RgbImage image;
    image.width  = width;
    image.height = height;
    image.rgb.resize(std::size_t(width) * std::size_t(height) * 3);
    for (std::size_t i = 0; i < image.rgb.size(); i += 3) {
        image.rgb[i]     = r;
        image.rgb[i + 1] = g;
        image.rgb[i + 2] = b;
    }
    return image;
}

// Pixels no PNG packs small.
RgbImage noise(int width, int height)
{
    RgbImage image;
    image.width  = width;
    image.height = height;
    image.rgb.resize(std::size_t(width) * std::size_t(height) * 3);
    std::mt19937 gen(17);
    for (unsigned char& c : image.rgb)
        c = static_cast<unsigned char>(gen() & 0xFF);
    return image;
}

std::uint32_t be32(const std::string& s, std::size_t at)
{
    return (std::uint32_t(static_cast<unsigned char>(s[at])) << 24) | (std::uint32_t(static_cast<unsigned char>(s[at + 1])) << 16) |
           (std::uint32_t(static_cast<unsigned char>(s[at + 2])) << 8) | std::uint32_t(static_cast<unsigned char>(s[at + 3]));
}

std::string unbase64(const std::string& text)
{
    static const std::string kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string              out;
    unsigned                 value = 0;
    int                      bits  = 0;
    for (char c : text) {
        if (c == '=')
            break;
        value = (value << 6) | unsigned(kAlphabet.find(c));
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out += char((value >> bits) & 0xFF);
        }
    }
    return out;
}

} // namespace

TEST_CASE("Phase 4: the long edge a caller may ask for is bounded", "[Mcp][Image]")
{
    CHECK(clamp_max_dim(0) == ImageLimits::kDefaultMaxDim);
    CHECK(clamp_max_dim(-5) == ImageLimits::kDefaultMaxDim);
    CHECK(clamp_max_dim(1) == ImageLimits::kMinMaxDim);
    CHECK(clamp_max_dim(800) == 800);
    CHECK(clamp_max_dim(1000000) == ImageLimits::kMaxMaxDim);
    CHECK(ImageLimits::kDefaultMaxDim == 1280);
    CHECK(ImageLimits::kMaxMaxDim == 2000);
}

TEST_CASE("Phase 4: a picture is fitted within the long edge, keeping its shape", "[Mcp][Image]")
{
    int w = 0, h = 0;
    fit_within(3840, 2160, 1280, w, h);
    CHECK(w == 1280);
    CHECK(h == 720);
    fit_within(1000, 4000, 2000, w, h);
    CHECK(w == 500);
    CHECK(h == 2000);
    // Small enough already: unchanged, never enlarged.
    fit_within(640, 480, 1280, w, h);
    CHECK(w == 640);
    CHECK(h == 480);
    // A sliver keeps at least one pixel.
    fit_within(10000, 2, 256, w, h);
    CHECK(w == 256);
    CHECK(h == 1);
}

TEST_CASE("Phase 4: scaling down averages the pixels a target pixel covers", "[Mcp][Image]")
{
    RgbImage src = solid(4, 2, 0, 0, 0);
    // Left half white, right half black.
    for (int y = 0; y < 2; ++y)
        for (int x = 0; x < 2; ++x)
            for (int c = 0; c < 3; ++c)
                src.rgb[(std::size_t(y) * 4 + std::size_t(x)) * 3 + std::size_t(c)] = 255;
    const RgbImage half = scale_down(src, 2, 1);
    REQUIRE(half.valid());
    CHECK(half.rgb == std::vector<unsigned char>{255, 255, 255, 0, 0, 0});
    const RgbImage one = scale_down(src, 1, 1);
    REQUIRE(one.valid());
    CHECK(one.rgb == std::vector<unsigned char>{128, 128, 128});
    // The same size copies; a larger one is refused.
    CHECK(scale_down(src, 4, 2).rgb == src.rgb);
    CHECK_FALSE(scale_down(src, 8, 2).valid());
    CHECK_FALSE(scale_down(RgbImage(), 1, 1).valid());
}

TEST_CASE("The 3D view goes into a window's picture around the windows that lie over it", "[Mcp][Image]")
{
    RgbImage window{6, 4, std::vector<unsigned char>(6 * 4 * 3, 1)};
    const RgbImage view{5, 4, std::vector<unsigned char>(5 * 4 * 3, 9)};
    const auto rows = [&window] {
        std::vector<std::string> out;
        for (int y = 0; y < window.height; ++y) {
            out.emplace_back();
            for (int x = 0; x < window.width; ++x)
                out.back() += window.rgb[std::size_t(y * window.width + x) * 3 + 2] == 9 ? 'v' : '.';
        }
        return out;
    };
    SECTION("nothing over it, clipped to the picture")
    {
        paste(window, view, 2, 1);
        CHECK(rows() == std::vector<std::string>{"......", "..vvvv", "..vvvv", "..vvvv"});
        paste(window, view, -3, -3);
        CHECK(rows() == std::vector<std::string>{"vv....", "..vvvv", "..vvvv", "..vvvv"});
        paste(window, view, 40, 40);
        CHECK(rows()[3] == "..vvvv");
    }
    SECTION("two columns that share a part, and one outside")
    {
        paste(window, view, 1, 0, {{0, 0, 3, 2}, {2, 1, 2, 2}, {5, 3, 9, 9}, {-9, -9, 2, 2}});
        CHECK(rows() == std::vector<std::string>{"...vvv", "....vv", ".v..vv", ".vvvv."});
    }
}

TEST_CASE("Phase 4: base64 pads as the standard says", "[Mcp][Image]")
{
    CHECK(base64("") == "");
    CHECK(base64("f") == "Zg==");
    CHECK(base64("fo") == "Zm8=");
    CHECK(base64("foo") == "Zm9v");
    CHECK(base64("foob") == "Zm9vYg==");
    CHECK(base64("fooba") == "Zm9vYmE=");
    CHECK(base64("foobar") == "Zm9vYmFy");
    CHECK(base64(std::string("\xFF\x00\xFE", 3)) == "/wD+");
}

TEST_CASE("Phase 4: the PNG is an 8-bit RGB image of the given size that decodes to the same pixels", "[Mcp][Image]")
{
    RgbImage image = solid(5, 3, 10, 200, 30);
    image.rgb[0] = 255; // one pixel differs, at the top left
    image.rgb[1] = 0;
    image.rgb[2] = 0;
    const std::string png = encode_png(image);
    REQUIRE(png.size() > 33);
    CHECK(png.compare(0, 8, std::string("\x89PNG\r\n\x1a\n", 8)) == 0);
    CHECK(png.compare(12, 4, "IHDR") == 0);
    CHECK(be32(png, 16) == 5);
    CHECK(be32(png, 20) == 3);
    CHECK(int(static_cast<unsigned char>(png[24])) == 8); // bit depth
    CHECK(int(static_cast<unsigned char>(png[25])) == 2); // colour type RGB
    CHECK(int(static_cast<unsigned char>(png[28])) == 0); // not interlaced

    // The pixels, unpacked here: the chunks' IDAT data inflated gives one filter byte and the row's RGB per row.
    // (libslic3r's PNG reader is not used: it would pull most of libslic3r into this suite's link.)
    std::string packed;
    for (std::size_t at = 8; at + 12 <= png.size();) {
        const std::size_t size = be32(png, at);
        if (png.compare(at + 4, 4, "IDAT") == 0)
            packed.append(png, at + 8, size);
        at += 12 + size;
    }
    std::vector<unsigned char> raw(3 * (1 + 5 * 3));
    mz_ulong                   raw_size = mz_ulong(raw.size());
    REQUIRE(mz_uncompress(raw.data(), &raw_size, reinterpret_cast<const unsigned char*>(packed.data()), mz_ulong(packed.size())) == MZ_OK);
    REQUIRE(raw_size == raw.size());
    for (int y = 0; y < 3; ++y) {
        const unsigned char* row = raw.data() + std::size_t(y) * 16;
        REQUIRE(int(row[0]) == 0); // filter: none
        for (int x = 0; x < 5; ++x) {
            const unsigned char* p     = row + 1 + x * 3;
            const bool           first = x == 0 && y == 0; // rows top to bottom: the odd pixel is the first
            CHECK(int(p[0]) == (first ? 255 : 10));
            CHECK(int(p[1]) == (first ? 0 : 200));
            CHECK(int(p[2]) == (first ? 0 : 30));
        }
    }

    CHECK(encode_png(RgbImage()).empty());
}

TEST_CASE("Phase 4: a capture is scaled to the long edge asked for, within the limits", "[Mcp][Image]")
{
    EncodedImage out;
    std::string  err;
    // Default: 1280 on the long edge.
    REQUIRE(encode_for_reply(solid(2560, 1440, 40, 40, 40), 0, out, err));
    CHECK(out.width == 1280);
    CHECK(out.height == 720);
    CHECK_FALSE(out.shrunk_for_bytes);
    CHECK(be32(out.png, 16) == 1280);
    CHECK(be32(out.png, 20) == 720);
    // More than the maximum is brought down to it.
    REQUIRE(encode_for_reply(solid(4000, 1000, 40, 40, 40), 100000, out, err));
    CHECK(out.width == ImageLimits::kMaxMaxDim);
    CHECK(out.height == 500);
    // A small capture is not enlarged.
    REQUIRE(encode_for_reply(solid(300, 200, 40, 40, 40), 2000, out, err));
    CHECK(out.width == 300);
    CHECK(out.height == 200);
}

TEST_CASE("Phase 4: a capture that is no picture, or too large, is refused", "[Mcp][Image]")
{
    EncodedImage out;
    std::string  err;
    CHECK_FALSE(encode_for_reply(RgbImage(), 1280, out, err));
    CHECK_FALSE(err.empty());
    // Sizes that do not match the pixels.
    RgbImage wrong = solid(4, 4, 0, 0, 0);
    wrong.width    = 5;
    CHECK_FALSE(encode_for_reply(wrong, 1280, out, err));
    // Over the source limit on one edge: refused before any pixel is touched.
    RgbImage huge;
    huge.width  = ImageLimits::kMaxSourceEdge + 1;
    huge.height = 1;
    huge.rgb.resize(std::size_t(huge.width) * 3);
    err.clear();
    CHECK_FALSE(encode_for_reply(huge, 1280, out, err));
    CHECK(err.find("too large") != std::string::npos);
    CHECK(out.png.empty());
}

TEST_CASE("Phase 4: a PNG over the byte limit is halved until it fits", "[Mcp][Image]")
{
    const RgbImage capture = noise(400, 300);
    EncodedImage   whole;
    std::string    err;
    REQUIRE(encode_for_reply(capture, 2000, whole, err));
    CHECK(whole.width == 400);
    CHECK_FALSE(whole.shrunk_for_bytes);
    REQUIRE(whole.png.size() > 100000); // noise does not pack

    EncodedImage capped;
    REQUIRE(encode_for_reply(capture, 2000, capped, err, 60000));
    CHECK(capped.shrunk_for_bytes);
    CHECK(capped.png.size() <= 60000);
    CHECK(capped.width < 400);
    CHECK(capped.width * 3 == capped.height * 4); // 4:3 kept
    // The reply's limit itself is a few megabytes: one call cannot return more.
    CHECK(ImageLimits::kMaxPngBytes <= 8u * 1024u * 1024u);
}

TEST_CASE("Phase 4: a picture goes into a tool's reply as an MCP image block after the text", "[Mcp][Image]")
{
    const std::string png   = encode_png(solid(2, 2, 1, 2, 3));
    const json        block = image_block(png);
    CHECK(block["type"] == "image");
    CHECK(block["mimeType"] == "image/png");
    CHECK(unbase64(block["data"].get<std::string>()) == png);

    ToolResult result = ToolResult::ok({{"width", 2}, {"height", 2}});
    result.content.push_back(block);
    const json reply = McpProtocol::result_to_json(result, false);
    REQUIRE(reply["content"].size() == 2);
    CHECK(reply["content"][0]["type"] == "text");
    CHECK(json::parse(reply["content"][0]["text"].get<std::string>())["width"] == 2);
    CHECK(reply["content"][1] == block);
    CHECK_FALSE(reply.contains("isError"));
}
