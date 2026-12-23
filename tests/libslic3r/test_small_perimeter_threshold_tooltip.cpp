// OrcaSlicer #18485: small_perimeter_threshold is a radius. GCode::extrude_loop compares each
// closed wall loop with 2π × the value (SMALL_PERIMETER_LENGTH). The Speed tab tooltip used to
// call that value a length, so it was set far too small.

#include <edge_test_scratch.hpp>
#include <catch2/catch.hpp>

#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/libslic3r.h"

#include <string>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

TEST_CASE("Small perimeters threshold tooltip says the value is a radius", "[Config]")
{
    const ConfigOptionDef *def = print_config_def.get("small_perimeter_threshold");
    REQUIRE(def != nullptr);
    CHECK(def->label == "Small perimeters threshold");
    CHECK(def->tooltip ==
          "Sets which walls count as small perimeters. A closed wall loop is printed at the "
          "\"Small perimeters\" speed when it is no longer than the circumference of a circle of this "
          "radius (2π × this value). For example, 1 mm covers round loops up to 2 mm in diameter. "
          "Set to 0 to disable.");
    CHECK(def->tooltip.find("radius") != std::string::npos);
    CHECK(def->tooltip.find("length") == std::string::npos);
}

TEST_CASE("Small perimeter cutoff length is 2 pi times the threshold radius", "[Config]")
{
    // loop.length() is scaled; 1 mm radius covers a circumference of 2π mm.
    CHECK_THAT(unscale<double>(SMALL_PERIMETER_LENGTH(1.0)), WithinAbs(2.0 * PI, 1e-9));
    CHECK_THAT(unscale<double>(SMALL_PERIMETER_LENGTH(0.0)), WithinAbs(0.0, 1e-9));
}
