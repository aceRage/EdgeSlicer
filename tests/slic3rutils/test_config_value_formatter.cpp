// Port OrcaSlicer #18392: Compare presets can request an extruder offset that exists only on the
// other printer. get_at() then falls back to the first point, or asserts on an empty vector.
#include <catch2/catch.hpp>

#include <string>

#include "libslic3r/Config.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "slic3r/GUI/UnsavedChangesDialog.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;

TEST_CASE("Comparing printer presets shows missing extruder offsets as undefined", "[ConfigValueFormatter][Regression]")
{
    DynamicPrintConfig config;
    config.set_key_value("extruder_offset", new ConfigOptionPoints());
    CHECK(get_string_value("extruder_offset#0", config) == "Undef");

    config.set_key_value("extruder_offset", new ConfigOptionPoints{Vec2d(3, 4)});
    CHECK(get_string_value("extruder_offset#0", config).utf8_string() == "[3,4]");
    CHECK(get_string_value("extruder_offset#1", config) == "Undef");
}
