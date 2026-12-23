# Clipper2 (vendored)

- Upstream: [PolyClipping/Clipper2](https://github.com/PolyClipping/Clipper2) **3.0.0**
- Taken from OrcaSlicer `main` (`deps_src/clipper2`) after Orca #18293 (3.0.0) and #18349 (`HasStrayPaths`)
- License: Boost Software License 1.0 (see headers)

## Local patches (keep on upgrade)

Marked with `Orca:` in the sources:

| Change | File |
| --- | --- |
| Concave joins at edge crossing | `Clipper2Lib/src/clipper.offset.cpp` |
| Rounded arc steps | `Clipper2Lib/src/clipper.offset.cpp` |
| `ClipperOffset::HasStrayPaths()` | `Clipper2Lib/include/clipper2/clipper.offset.h` |
| MSVC: `static constexpr` for IsTwistARegion locals (upstream PolyClipping) | `Clipper2Lib/src/clipper.engine.cpp` |
| MSVC: `NOMINMAX` on Clipper2 target | `CMakeLists.txt` |

`clipper2_z.cpp` / `clipper2_z.hpp` compile a Z-enabled second copy under `Clipper2Lib_Z`.

## Edge stack note

PR1 vendored this library. PR2 migrates production `ClipperUtils` / `ClipperZUtils` onto Clipper2.
Arrangement (libnest2d's offset, union and difference) also runs on Clipper2, with upstream's finite bin for an unbounded bed (`Arrange.cpp`).
PR4 removed Clipper1 (`deps_src/clipper`, `src/libslic3r/clipper.{hpp,cpp}`), as upstream OrcaSlicer #15969 did. `src/libslic3r/Int128.hpp` is still an excerpt of Clipper1's 128-bit helper, with its licence header.

Edge differences from upstream's `CMakeLists.txt`: `NOMINMAX` on Windows, and no `-Werror` off Windows (Edge's global `-Wno-error=enum-constexpr-conversion` is unknown to Clang 21, which `-Werror` turns into a build stop).
