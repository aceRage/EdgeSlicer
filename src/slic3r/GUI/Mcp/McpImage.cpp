// Edge, the MCP port: see McpImage.hpp.

#include "McpImage.hpp"

#include <miniz.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace Slic3r { namespace GUI { namespace Mcp {

int clamp_max_dim(int asked)
{
    if (asked <= 0)
        return ImageLimits::kDefaultMaxDim;
    return std::clamp(asked, ImageLimits::kMinMaxDim, ImageLimits::kMaxMaxDim);
}

void fit_within(int width, int height, int max_dim, int& out_width, int& out_height)
{
    out_width  = std::max(width, 1);
    out_height = std::max(height, 1);
    const int long_edge = std::max(out_width, out_height);
    if (max_dim <= 0 || long_edge <= max_dim)
        return;
    const double scale = double(max_dim) / double(long_edge);
    out_width  = std::clamp(int(std::lround(out_width * scale)), 1, max_dim);
    out_height = std::clamp(int(std::lround(out_height * scale)), 1, max_dim);
}

RgbImage scale_down(const RgbImage& src, int width, int height)
{
    RgbImage out;
    if (!src.valid() || width <= 0 || height <= 0 || width > src.width || height > src.height)
        return out;
    if (width == src.width && height == src.height)
        return src;
    out.width  = width;
    out.height = height;
    out.rgb.resize(std::size_t(width) * std::size_t(height) * 3);
    // Each target pixel is the mean of the block of source pixels it covers: [x0, x1) x [y0, y1), never empty.
    for (int y = 0; y < height; ++y) {
        const int y0 = int(std::int64_t(y) * src.height / height);
        const int y1 = std::max(y0 + 1, int(std::int64_t(y + 1) * src.height / height));
        for (int x = 0; x < width; ++x) {
            const int     x0 = int(std::int64_t(x) * src.width / width);
            const int     x1 = std::max(x0 + 1, int(std::int64_t(x + 1) * src.width / width));
            std::uint64_t sum[3] = {0, 0, 0};
            for (int sy = y0; sy < y1; ++sy) {
                const unsigned char* p = src.rgb.data() + (std::size_t(sy) * std::size_t(src.width) + std::size_t(x0)) * 3;
                for (int sx = x0; sx < x1; ++sx, p += 3) {
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                }
            }
            const std::uint64_t n = std::uint64_t(x1 - x0) * std::uint64_t(y1 - y0);
            unsigned char*      d = out.rgb.data() + (std::size_t(y) * std::size_t(width) + std::size_t(x)) * 3;
            d[0] = static_cast<unsigned char>((sum[0] + n / 2) / n);
            d[1] = static_cast<unsigned char>((sum[1] + n / 2) / n);
            d[2] = static_cast<unsigned char>((sum[2] + n / 2) / n);
        }
    }
    return out;
}

std::string encode_png(const RgbImage& image)
{
    if (!image.valid())
        return {};
    std::size_t size = 0;
    void*       data = tdefl_write_image_to_png_file_in_memory_ex(image.rgb.data(), image.width, image.height, 3, &size, MZ_DEFAULT_LEVEL, 0);
    if (data == nullptr)
        return {};
    std::string png(static_cast<const char*>(data), size);
    mz_free(data);
    return png;
}

std::string base64(const std::string& bytes)
{
    static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string       out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < bytes.size(); i += 3) {
        const unsigned v = (unsigned(static_cast<unsigned char>(bytes[i])) << 16) | (unsigned(static_cast<unsigned char>(bytes[i + 1])) << 8) |
                           unsigned(static_cast<unsigned char>(bytes[i + 2]));
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += kAlphabet[v & 63];
    }
    if (i + 1 == bytes.size()) {
        const unsigned v = unsigned(static_cast<unsigned char>(bytes[i])) << 16;
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += "==";
    } else if (i + 2 == bytes.size()) {
        const unsigned v = (unsigned(static_cast<unsigned char>(bytes[i])) << 16) | (unsigned(static_cast<unsigned char>(bytes[i + 1])) << 8);
        out += kAlphabet[(v >> 18) & 63];
        out += kAlphabet[(v >> 12) & 63];
        out += kAlphabet[(v >> 6) & 63];
        out += '=';
    }
    return out;
}

bool encode_for_reply(const RgbImage& capture, int max_dim, EncodedImage& out, std::string& err, std::size_t max_png_bytes)
{
    out = EncodedImage();
    if (!capture.valid()) {
        err = "The capture gave no picture";
        return false;
    }
    if (capture.width > ImageLimits::kMaxSourceEdge || capture.height > ImageLimits::kMaxSourceEdge) {
        err = "The capture is too large (" + std::to_string(capture.width) + "x" + std::to_string(capture.height) + ")";
        return false;
    }
    int width = 0, height = 0;
    fit_within(capture.width, capture.height, clamp_max_dim(max_dim), width, height);
    for (;;) {
        const RgbImage scaled = scale_down(capture, width, height);
        std::string    png    = encode_png(scaled);
        if (png.empty()) {
            err = "The picture could not be encoded";
            return false;
        }
        if (png.size() <= max_png_bytes || (width == 1 && height == 1)) {
            out.png    = std::move(png);
            out.width  = width;
            out.height = height;
            return true;
        }
        width                = std::max(1, width / 2);
        height               = std::max(1, height / 2);
        out.shrunk_for_bytes = true;
    }
}

void paste(RgbImage& dst, const RgbImage& src, int x, int y, const std::vector<ImageRect>& covered)
{
    const int x0 = std::max(0, x), y0 = std::max(0, y);
    const int x1 = std::min(dst.width, x + src.width), y1 = std::min(dst.height, y + src.height);
    for (int row = y0; row < y1; ++row)
        for (int from = x0; from < x1;) {
            // The next piece of the row: up to a covered part, or past it.
            int  to   = x1;
            bool skip = false;
            for (const ImageRect& rect : covered) {
                if (row < rect.y || row >= rect.y + rect.height || rect.width <= 0)
                    continue;
                if (from >= rect.x && from < rect.x + rect.width) {
                    skip = true;
                    to   = std::min(x1, rect.x + rect.width);
                    break;
                }
                if (rect.x > from)
                    to = std::min(to, rect.x);
            }
            if (!skip)
                std::memcpy(dst.rgb.data() + (std::size_t(row) * std::size_t(dst.width) + std::size_t(from)) * 3,
                            src.rgb.data() + (std::size_t(row - y) * std::size_t(src.width) + std::size_t(from - x)) * 3, std::size_t(to - from) * 3);
            from = to;
        }
}

nlohmann::json image_block(const std::string& png)
{
    return {{"type", "image"}, {"mimeType", "image/png"}, {"data", base64(png)}};
}

}}} // namespace Slic3r::GUI::Mcp
