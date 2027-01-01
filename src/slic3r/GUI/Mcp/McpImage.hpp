#pragma once

// A picture as a tool's result: its size limits, the downscale, the PNG and the MCP image block.
//
// Edge, the MCP port (OrcaSlicer #17819). Upstream keeps this inside its wx capture code
// (ScreenCapture.cpp: fit_within(), and RecordingTools.cpp: encode_png(), base64()). Here it is a unit of the
// automation core with no wxWidgets, so tests/automation checks the limits and the encoding without a window.
// A capture hands over plain RGB rows; nothing here reads a window or writes a file.

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Packed RGB, 8 bits a channel, rows top to bottom.
struct RgbImage
{
    int                        width  = 0;
    int                        height = 0;
    std::vector<unsigned char> rgb;

    bool valid() const { return width > 0 && height > 0 && rgb.size() == std::size_t(width) * std::size_t(height) * 3; }
};

// In an image's pixels.
struct ImageRect
{
    int x = 0, y = 0, width = 0, height = 0;
};

// Copies `src` into `dst` at (x, y), clipped to `dst`, and not into `covered` (in `dst`).
void paste(RgbImage& dst, const RgbImage& src, int x, int y, const std::vector<ImageRect>& covered = {});

struct ImageLimits
{
    // The long edge of the picture a tool returns, in pixels: what a caller may ask for, and the default.
    static constexpr int kMinMaxDim     = 256;
    static constexpr int kDefaultMaxDim = 1280;
    static constexpr int kMaxMaxDim     = 2000;
    // A capture larger than this on either edge is refused before any work on it: no window of ours is.
    static constexpr int kMaxSourceEdge = 16384;
    // The PNG a tool returns is at most this many bytes; a larger one is scaled down further until it fits.
    static constexpr std::size_t kMaxPngBytes = 6u * 1024u * 1024u;
};

// `asked` brought into [kMinMaxDim, kMaxMaxDim]; 0 or less gives the default.
int clamp_max_dim(int asked);

// The largest size within `max_dim` on its long edge that keeps the aspect ratio, never below 1 on an edge. A size
// already small enough is unchanged.
void fit_within(int width, int height, int max_dim, int& out_width, int& out_height);

// `src` scaled down to the given size by averaging the source pixels each target pixel covers. The size must not
// be larger than the source on either edge; an equal size copies.
RgbImage scale_down(const RgbImage& src, int width, int height);

// A PNG of the image (8-bit RGB, not interlaced); empty when it cannot be made.
std::string encode_png(const RgbImage& image);

// Standard base64 with padding.
std::string base64(const std::string& bytes);

// What a tool's reply carries for a picture.
struct EncodedImage
{
    std::string png;    // the PNG's bytes
    int         width  = 0;
    int         height = 0;
    bool        shrunk_for_bytes = false; // scaled below max_dim because the PNG was over kMaxPngBytes
};

// The picture a tool returns for a capture: scaled to `max_dim` on its long edge (clamped as clamp_max_dim()
// does) and, while its PNG is over `max_png_bytes`, halved again. False with `err` for an image that is not valid
// or is over kMaxSourceEdge, and when no PNG can be made.
bool encode_for_reply(const RgbImage& capture, int max_dim, EncodedImage& out, std::string& err,
                      std::size_t max_png_bytes = ImageLimits::kMaxPngBytes);

// {"type":"image","mimeType":"image/png","data":<base64>}: an MCP image content block.
nlohmann::json image_block(const std::string& png);

}}} // namespace Slic3r::GUI::Mcp
