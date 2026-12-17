// Clipper2 upgrade seam (PR1): prove the vendored Clipper2 3.0.0 library links
// into libslic3r while production geometry still goes through Clipper1
// (clipper.hpp / ClipperUtils). Later PRs migrate ClipperUtils onto Clipper2.
//
// Do not call Clipper2 from slicing paths from this file.

#include <clipper2/clipper.version.h>

#include <string_view>

namespace Slic3r {
namespace Clipper2Seam {

// Keep a live reference so the Clipper2 static lib is not dropped as unused.
std::string_view clipper2_vendored_version()
{
    return CLIPPER2_VERSION;
}

} // namespace Clipper2Seam
} // namespace Slic3r
