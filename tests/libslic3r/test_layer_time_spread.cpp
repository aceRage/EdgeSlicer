// EDGE (consistent layer time PR 1, tests/design_consistent_layer_time.md 9.2 / 10): the layer time spread
// summary maths and its G-code comment format.
#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include "libslic3r/GCode/LayerTimeSpread.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

TEST_CASE("Layer time percentile interpolates between the closest ranks", "[LayerTime]")
{
    const std::vector<float> sorted{ 1.f, 2.f, 3.f, 4.f };
    CHECK_THAT(layer_time_percentile(sorted, 0.f), WithinAbs(1.0, 1e-6));
    CHECK_THAT(layer_time_percentile(sorted, 1.f), WithinAbs(4.0, 1e-6));
    // Even count: the median is the mean of the two middle values.
    CHECK_THAT(layer_time_percentile(sorted, 0.5f), WithinAbs(2.5, 1e-6));
    // Position 0.1 * 3 = 0.3 between 1 and 2.
    CHECK_THAT(layer_time_percentile(sorted, 0.1f), WithinAbs(1.3, 1e-5));
    CHECK_THAT(layer_time_percentile(sorted, 0.9f), WithinAbs(3.7, 1e-5));
    // Clamped, and an empty table is 0.
    CHECK_THAT(layer_time_percentile(sorted, -1.f), WithinAbs(1.0, 1e-6));
    CHECK_THAT(layer_time_percentile(sorted, 2.f), WithinAbs(4.0, 1e-6));
    CHECK_THAT(layer_time_percentile({}, 0.5f), WithinAbs(0.0, 1e-6));
    // A single value is every percentile.
    CHECK_THAT(layer_time_percentile({ 7.f }, 0.9f), WithinAbs(7.0, 1e-6));
}

TEST_CASE("Layer time spread leaves out the first and the last layer", "[LayerTime]")
{
    // Layer 1 (start G-code) and the last layer (end G-code) are huge and must not count.
    const std::vector<float> times{ 500.f, 10.f, 12.f, 11.f, 30.f, 9.f, 400.f };
    const LayerTimeSpread    s = compute_layer_time_spread(times);
    REQUIRE(s.valid());
    CHECK(s.total_layers == 7);
    CHECK(s.layers == 5);
    CHECK(s.first_layer == 2);
    CHECK(s.last_layer == 6);
    CHECK_THAT(s.min, WithinAbs(9.0, 1e-6));
    CHECK(s.min_layer == 6);
    CHECK_THAT(s.max, WithinAbs(30.0, 1e-6));
    CHECK(s.max_layer == 5);
    // Sorted 9 10 11 12 30: median 11, p10 at 0.4 -> 9.4, p90 at 3.6 -> 12 + 0.6 * 18 = 22.8.
    CHECK_THAT(s.median, WithinAbs(11.0, 1e-5));
    CHECK_THAT(s.p10, WithinAbs(9.4, 1e-4));
    CHECK_THAT(s.p90, WithinAbs(22.8, 1e-4));
    CHECK_THAT(s.max_over_min(), WithinAbs(30.0 / 9.0, 1e-5));
}

TEST_CASE("Layer time spread band is inclusive and centred on the median", "[LayerTime]")
{
    // Counted: 8 9 10 12 13 (median 10). Within 2 s inclusive: 8, 9, 10, 12 -> 4 of 5.
    const std::vector<float> times{ 1.f, 8.f, 9.f, 10.f, 12.f, 13.f, 1.f };
    const LayerTimeSpread    s = compute_layer_time_spread(times, 2.f);
    REQUIRE(s.layers == 5);
    CHECK_THAT(s.median, WithinAbs(10.0, 1e-6));
    CHECK(s.in_band == 4);
    CHECK_THAT(s.in_band_percent(), WithinAbs(80.0, 1e-4));
    // A wider band takes the last one in too.
    CHECK(compute_layer_time_spread(times, 3.f).in_band == 5);
}

TEST_CASE("Layer time spread skips layers with no time and reports ties at the first layer", "[LayerTime]")
{
    const std::vector<float> times{ 3.f, 0.f, 5.f, 5.f, 0.f, 8.f, 8.f, 2.f };
    const LayerTimeSpread    s = compute_layer_time_spread(times);
    REQUIRE(s.layers == 4);
    CHECK(s.first_layer == 3);
    CHECK(s.last_layer == 7);
    CHECK(s.min_layer == 3);
    CHECK(s.max_layer == 6);
    CHECK_THAT(s.median, WithinAbs(6.5, 1e-6));
}

TEST_CASE("Layer time spread of too few layers is empty", "[LayerTime]")
{
    CHECK_FALSE(compute_layer_time_spread({}).valid());
    CHECK_FALSE(compute_layer_time_spread({ 5.f }).valid());
    CHECK_FALSE(compute_layer_time_spread({ 5.f, 6.f }).valid());
    // Three layers: only the middle one counts; it is its own median and in band.
    const LayerTimeSpread one = compute_layer_time_spread({ 5.f, 6.f, 7.f });
    REQUIRE(one.layers == 1);
    CHECK_THAT(one.min, WithinAbs(6.0, 1e-6));
    CHECK_THAT(one.max, WithinAbs(6.0, 1e-6));
    CHECK(one.in_band == 1);
    // Every middle layer empty.
    CHECK_FALSE(compute_layer_time_spread({ 5.f, 0.f, 0.f, 7.f }).valid());
}

TEST_CASE("Layer time spread comment format", "[LayerTime]")
{
    const std::vector<float> times{ 500.f, 10.f, 12.f, 11.f, 30.f, 9.f, 400.f };
    const std::string        line = format_layer_time_spread_comment(compute_layer_time_spread(times));
    CHECK(line ==
          "; layer time spread: layers 2-6 of 7 (5 counted), min 9.0 s (layer 6), p10 9.4 s, median 11.0 s, p90 22.8 s, "
          "max 30.0 s (layer 5), max/min 3.3x, within 2.0 s of median 4/5 (80%)\n");
    // One line, and nothing a "; key = value" config reader would take for a setting.
    CHECK(line.find('\n') == line.size() - 1);
    CHECK(line.find('=') == std::string::npos);

    const std::string empty = format_layer_time_spread_comment(compute_layer_time_spread({ 5.f, 6.f }));
    CHECK(empty == "; layer time spread: none (2 layers, first and last left out)\n");
    CHECK(empty.find('=') == std::string::npos);
}
