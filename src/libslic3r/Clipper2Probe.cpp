// Clipper2 upgrade stack: version probe for the vendored Clipper2 3.0.0 library.
// Production ClipperUtils (PR2) talks Clipper2; Clipper1 remains for a few dual-stack call sites
// (SVG Path draw, ShortestPath PolyNodes, Arrange/libnest2d).

#include <clipper2/clipper.version.h>

#include <string_view>

namespace Slic3r {
namespace Clipper2Seam {

std::string_view clipper2_vendored_version()
{
    return CLIPPER2_VERSION;
}

} // namespace Clipper2Seam
} // namespace Slic3r
