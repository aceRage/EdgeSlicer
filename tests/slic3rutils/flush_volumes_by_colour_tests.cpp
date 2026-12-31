// The flushing volumes the command line gives to filament pairs a project's table leaves out
// (flush_volumes_by_colour(), used by complete_flush_volumes()). Here and not in libslic3r_tests: the colour
// calculation needs RGB2HSV() from libslic3r_gui.
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/Plater.hpp"

#include <catch2/catch.hpp>

#include "libslic3r/FlushVolCalc.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;

namespace {

DynamicPrintConfig project(const std::vector<std::string> &colours)
{
    DynamicPrintConfig config;
    config.set_key_value("nozzle_diameter", new ConfigOptionFloats{ 0.4 });
    config.set_key_value("filament_diameter", new ConfigOptionFloats(std::vector<double>(colours.size(), 1.75)));
    config.set_key_value("filament_colour", new ConfigOptionStrings(colours));
    config.set_key_value("flush_volumes_matrix", new ConfigOptionFloats{ 0. });
    return config;
}

} // namespace

TEST_CASE("Missing flushing volumes are computed from the filament colours", "[ShortFlushTable]")
{
    DynamicPrintConfig     config    = project({ "#7F1020", "#FFFFFF", "#0000FF" });
    const std::vector<int> min_flush = { 100, 107, 0 };
    const auto             pair      = [&config]() {
        return [values = config.option<ConfigOptionFloats>("flush_volumes_matrix")->values](size_t from, size_t to) { return values[from * 3 + to]; };
    };

    SECTION("as Re-calculate does, with the least flush of the filament flushed out")
    {
        const FlushVolumesCompletion result = complete_flush_volumes(config, flush_volumes_by_colour(config, min_flush, 3));
        CHECK(result.by_colour == 6);
        CHECK(result.by_default == 0);
        const auto value = pair();
        CHECK(value(0, 1) == FlushVolCalculator(100, g_max_flush_volume).calc_flush_vol(255, 0x7F, 0x10, 0x20, 255, 255, 255, 255));
        CHECK(value(1, 0) == FlushVolCalculator(107, g_max_flush_volume).calc_flush_vol(255, 255, 255, 255, 255, 0x7F, 0x10, 0x20));
        CHECK(value(2, 1) == FlushVolCalculator(0, g_max_flush_volume).calc_flush_vol(255, 0, 0, 255, 255, 255, 255, 255));
        CHECK(value(1, 1) == 0.);
    }
    SECTION("support filaments")
    {
        config.set_key_value("filament_is_support", new ConfigOptionBools{ false, false, true });
        complete_flush_volumes(config, flush_volumes_by_colour(config, min_flush, 3));
        const auto value = pair();
        CHECK(value(0, 2) == g_flush_volume_to_support);
        CHECK(value(2, 0) >= g_min_flush_volume_from_support);
    }
    SECTION("a colour that is only padding, or not a colour, takes the default volume")
    {
        complete_flush_volumes(config, flush_volumes_by_colour(config, min_flush, 2));
        CHECK(pair()(0, 2) == 280.);
        CHECK(pair()(0, 1) != 280.);
        config = project({ "#7F1020", "", "#0000FF" });
        const FlushVolumesCompletion result = complete_flush_volumes(config, flush_volumes_by_colour(config, min_flush, 3));
        CHECK(result.by_colour == 2);
        CHECK(result.by_default == 4);
        CHECK(pair()(0, 1) == 280.);
    }
}

TEST_CASE("The least flush volumes accept lists shorter than the filaments", "[ShortFlushTable]")
{
    DynamicPrintConfig config = project({ "#FF0000", "#00FF00", "#0000FF" });
    config.set_key_value("nozzle_volume", new ConfigOptionFloat(107.));
    config.set_key_value("long_retractions_when_cut", new ConfigOptionBools());
    config.set_key_value("filament_long_retractions_when_cut", new ConfigOptionBools{ false });
    config.set_key_value("filament_retraction_distances_when_cut", new ConfigOptionFloats{ 18. });
    CHECK(GUI::get_min_flush_volumes(config).size() == 3);
}
