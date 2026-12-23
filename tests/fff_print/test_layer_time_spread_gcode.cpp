// EDGE (consistent layer time PR 1, tests/design_consistent_layer_time.md 10): the exported G-code carries one
// "; layer time spread:" line, filled in by the processor's post-process from the same per-layer estimate the
// result (and the preview's Layer Time view) holds, outside the executable and config blocks.
#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include "libslic3r/GCode/GCodeProcessor.hpp"
#include "libslic3r/GCode/LayerTimeSpread.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"

#include "test_data.hpp"

using namespace Slic3r;
using namespace Slic3r::Test;

namespace {

size_t count_of(const std::string &text, const std::string &what)
{
    size_t n = 0;
    for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size()))
        ++n;
    return n;
}

} // namespace

TEST_CASE("G-code carries the layer time spread summary line", "[LayerTime][GCode]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({
        { "layer_height", "0.2" },
        { "initial_layer_print_height", "0.2" },
        { "skirt_loops", 0 },
        { "brim_type", "no_brim" },
    });
    // A pyramid: the layers get shorter towards the tip, so there is a spread to report.
    Print print;
    Model model;
    init_print({ TestMesh::pyramid }, print, model, config);
    GCodeProcessorResult result;
    const std::string    gcode = Slic3r::Test::gcode(print, result);
    REQUIRE(!gcode.empty());

    const std::string tag = "; layer time spread: ";
    REQUIRE(count_of(gcode, tag) == 1);
    // The placeholder was replaced.
    CHECK(gcode.find("_GP_LAYER_TIME_SPREAD_PLACEHOLDER") == std::string::npos);

    const size_t      at   = gcode.find(tag);
    const std::string line = gcode.substr(at, gcode.find('\n', at) + 1 - at);
    INFO(line);

    // Same numbers as the helper on the result's Normal-mode layer table.
    const std::vector<float> &times =
        result.print_statistics.modes[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Normal)].layers_times;
    REQUIRE(times.size() > 3);
    const LayerTimeSpread spread = compute_layer_time_spread(times);
    REQUIRE(spread.valid());
    CHECK(line == format_layer_time_spread_comment(spread));
    CHECK(spread.max > spread.min);

    // Placement: after the executable block, ahead of the config block and of the time estimate the
    // firmwares read from the last lines.
    const size_t exec_end     = gcode.find("; EXECUTABLE_BLOCK_END");
    const size_t config_start = gcode.find("; CONFIG_BLOCK_START");
    const size_t estimate     = gcode.rfind("; estimated printing time");
    REQUIRE(exec_end != std::string::npos);
    CHECK(exec_end < at);
    if (config_start != std::string::npos)
        CHECK(at < config_start);
    if (estimate != std::string::npos)
        CHECK(at < estimate);
    // Not a "; key = value" line.
    CHECK(line.find('=') == std::string::npos);
}
