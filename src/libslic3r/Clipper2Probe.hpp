#pragma once

#include <string_view>

namespace Slic3r {
namespace Clipper2Seam {

// Version string of the vendored Clipper2 library (see deps_src/clipper2).
// Production ClipperUtils still uses Clipper1 until the migration PR.
std::string_view clipper2_vendored_version();

} // namespace Clipper2Seam
} // namespace Slic3r
