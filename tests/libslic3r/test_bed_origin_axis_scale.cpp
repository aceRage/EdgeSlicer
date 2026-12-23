#include <catch2/catch.hpp>

#include "libslic3r/BuildVolume.hpp"

#include <algorithm>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

// Bed3D::set_shape scales the viewport origin axes to 10% of the shorter plate edge
// (bounding_volume2d), not 10% of the 3D build-volume max size. These cases lock the
// BuildVolume inputs of that formula for the tall and rectangular beds named in the
// upstream visual check. Bed3D itself is GUI/OpenGL and is not linked here.

namespace {

double short_plate_edge(const BuildVolume &volume)
{
    const Vec2d plate_size = volume.bounding_volume2d().size();
    return std::min(plate_size.x(), plate_size.y());
}

double origin_axis_stem_length(const BuildVolume &volume)
{
    return 0.1 * short_plate_edge(volume);
}

BuildVolume rect_volume(double x, double y, double z)
{
    return BuildVolume({ { 0., 0. }, { x, 0. }, { x, y }, { 0., y } }, z);
}

} // namespace

TEST_CASE("Bed origin axes use the short plate edge on a tall volume", "[BuildVolume][BedAxes]")
{
    // Typical slightly tall bed: Ender-5 family 220 x 220 x 300. Old scale used Z.
    const BuildVolume volume = rect_volume(220., 220., 300.);
    REQUIRE_THAT(volume.bounding_volume().max_size(), WithinAbs(300., 1e-9));
    REQUIRE_THAT(short_plate_edge(volume), WithinAbs(220., 1e-9));
    REQUIRE_THAT(origin_axis_stem_length(volume), WithinAbs(22., 1e-9));
}

TEST_CASE("Bed origin axes use the short plate edge on a rectangular volume", "[BuildVolume][BedAxes]")
{
    // Wide bed: Volumic SH65 family 650 x 300 x 300. Old scale used X.
    const BuildVolume volume = rect_volume(650., 300., 300.);
    REQUIRE_THAT(volume.bounding_volume().max_size(), WithinAbs(650., 1e-9));
    REQUIRE_THAT(short_plate_edge(volume), WithinAbs(300., 1e-9));
    REQUIRE_THAT(origin_axis_stem_length(volume), WithinAbs(30., 1e-9));
}

TEST_CASE("Bed origin axes stay the same on a cube-shaped volume", "[BuildVolume][BedAxes]")
{
    const BuildVolume volume = rect_volume(256., 256., 256.);
    REQUIRE_THAT(volume.bounding_volume().max_size(), WithinAbs(256., 1e-9));
    REQUIRE_THAT(short_plate_edge(volume), WithinAbs(256., 1e-9));
    REQUIRE_THAT(origin_axis_stem_length(volume), WithinAbs(25.6, 1e-9));
}

TEST_CASE("Bed origin axes ignore printable height when Z is the longest edge", "[BuildVolume][BedAxes]")
{
    // Tall delta-style volume: plate is square, Z is much larger.
    const BuildVolume volume = rect_volume(276., 240., 565.);
    REQUIRE_THAT(volume.bounding_volume().max_size(), WithinAbs(565., 1e-9));
    REQUIRE_THAT(short_plate_edge(volume), WithinAbs(240., 1e-9));
    REQUIRE_THAT(origin_axis_stem_length(volume), WithinAbs(24., 1e-9));
}
