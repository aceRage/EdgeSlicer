// EDGE (consistent layer time PR 1, tests/design_consistent_layer_time.md 9.2 / 10): the layer time spread
// summary maths and its G-code comment format.
#include <catch2/catch.hpp>

#include <string>
#include <vector>

#include "libslic3r/ConsistentLayerTime.hpp"
#include "libslic3r/GCode/LayerTimeSpread.hpp"
#include "libslic3r/GCode/MinLayerTimePause.hpp"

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

// EDGE (consistent layer time PR 6): the preview's records read back from the per-layer comment.
namespace {

ConsistentLayerTimeRecord parsed(const std::string &line)
{
    ConsistentLayerTimeRecord r;
    REQUIRE(parse_consistent_layer_time_comment(line, r));
    return r;
}

ConsistentLayerTimeRecord record(LayerTimeBandState state, float t_raw, float t_out, float target, float wait = -1.f, float pace = -1.f)
{
    ConsistentLayerTimeRecord r;
    r.state  = state;
    r.t_raw  = t_raw;
    r.t_out  = t_out;
    r.target = target;
    r.wait   = wait;
    r.pace   = pace;
    return r;
}

} // namespace

TEST_CASE("Consistent layer time comment reads back as the slicer wrote it", "[LayerTime][ConsistentLayerTime]")
{
    ConsistentLayerTimeResult res;
    res.factor = 0.612;
    res.time   = 15.1;
    res.status = ConsistentLayerTimeStatus::Ok;

    SECTION("the plain line, with and without the ';' the processor strips")
    {
        const std::string line = consistent_layer_time_comment(9.3, 15., res);
        for (const std::string &text : { line, line.substr(1) }) {
            const ConsistentLayerTimeRecord r = parsed(text);
            CHECK_THAT(r.t_raw, WithinAbs(9.3, 1e-4));
            CHECK_THAT(r.t_out, WithinAbs(15.1, 1e-4));
            CHECK_THAT(r.target, WithinAbs(15., 1e-4));
            CHECK_THAT(r.speed, WithinAbs(0.612, 1e-4));
            CHECK(r.state == LayerTimeBandState::InBand);
            CHECK(r.wait < 0.f);
            CHECK(r.pace < 0.f);
            CHECK_FALSE(r.cooling_floor);
        }
    }
    SECTION("every optional field")
    {
        res.cooling_floor = true;
        res.pace          = 12.5;
        res.wait          = 4.2;
        res.time          = 20.;
        const ConsistentLayerTimeRecord r = parsed(consistent_layer_time_comment(6.5, 20., res));
        CHECK(r.cooling_floor);
        CHECK_THAT(r.pace, WithinAbs(12.5, 1e-4));
        CHECK_THAT(r.wait, WithinAbs(4.2, 1e-4));
        CHECK_THAT(r.target, WithinAbs(20., 1e-4));
    }
    SECTION("the statuses")
    {
        res.status = ConsistentLayerTimeStatus::Long;
        CHECK(parsed(consistent_layer_time_comment(40., 15., res)).state == LayerTimeBandState::Long);
        res.status = ConsistentLayerTimeStatus::Short;
        CHECK(parsed(consistent_layer_time_comment(3., 15., res)).state == LayerTimeBandState::Short);
        // A status a newer slicer may write.
        CHECK(parsed("; CONSISTENT_LAYER_TIME t_raw=3.00 t_out=15.00 target=15.00 speed=1.000 status=outer_slowed").state ==
              LayerTimeBandState::Other);
    }
}

TEST_CASE("Consistent layer time comment: lines that are not records", "[LayerTime][ConsistentLayerTime]")
{
    ConsistentLayerTimeRecord r;
    r.t_out = 99.f;
    // The wait block's tags.
    CHECK_FALSE(parse_consistent_layer_time_comment(std::string(MinLayerTimePause::WAIT_COMMENT_TAG) + "_START", r));
    CHECK_FALSE(parse_consistent_layer_time_comment(MinLayerTimePause::WAIT_COMMENT_TAG, r));
    CHECK_FALSE(parse_consistent_layer_time_comment("; layer time spread: none (3 layers, first and last left out)", r));
    CHECK_FALSE(parse_consistent_layer_time_comment("; CONSISTENT_LAYER_TIME", r));
    // Missing or broken numbers.
    CHECK_FALSE(parse_consistent_layer_time_comment("; CONSISTENT_LAYER_TIME t_raw=1.00 target=15.00 status=ok", r));
    CHECK_FALSE(parse_consistent_layer_time_comment("; CONSISTENT_LAYER_TIME t_raw=1.00 t_out=x target=15.00 status=ok", r));
    // A key inside another key's name is not that key ("xt_out=").
    CHECK_FALSE(parse_consistent_layer_time_comment("; CONSISTENT_LAYER_TIME t_raw=1.00 xt_out=2 target=15.00", r));
    // Left alone on failure.
    CHECK(r.t_out == 99.f);
}

TEST_CASE("Consistent layer time summary for the preview legend", "[LayerTime][ConsistentLayerTime]")
{
    SECTION("no records: nothing to show (mode off)")
    {
        CHECK_FALSE(compute_consistent_layer_time_summary({}, 2.f).valid());
        const std::vector<ConsistentLayerTimeRecord> none(10);
        const ConsistentLayerTimeSummary            s = compute_consistent_layer_time_summary(none, 2.f);
        CHECK_FALSE(s.valid());
        CHECK(s.in_band_percent() == 0.f);
        CHECK(consistent_layer_time_states(none) == std::vector<LayerTimeBandState>(10, LayerTimeBandState::None));
    }
    SECTION("T = 15 s: a long base, waited and paced layers, one short layer")
    {
        std::vector<ConsistentLayerTimeRecord> recs(12);
        // Layer 1 (index 0) is not controlled. Layers 2-3: unreachable long base, untouched.
        recs[1] = record(LayerTimeBandState::Long, 40.f, 40.f, 15.f, 0.f);
        recs[2] = record(LayerTimeBandState::Long, 22.f, 22.f, 15.f, 0.f);
        // Layer 4: sped up into the band.
        recs[3] = record(LayerTimeBandState::InBand, 17.5f, 15.4f, 15.f, 0.f);
        // Layers 5-10: short, paced tower loops and a wait.
        for (size_t i = 4; i < 10; ++i)
            recs[i] = record(LayerTimeBandState::InBand, 6.f, 15.f, 15.f, 2.5f, 20.f);
        // Layer 11: still short (no room to wait).
        recs[10] = record(LayerTimeBandState::Short, 5.f, 9.f, 15.f, 0.f);
        // Layer 12 (last) has no record.
        const ConsistentLayerTimeSummary s = compute_consistent_layer_time_summary(recs, 2.f);
        REQUIRE(s.valid());
        CHECK(s.controlled == 10);
        CHECK(s.in_band == 7);
        CHECK(s.long_layers == 2);
        CHECK(s.short_layers == 1);
        CHECK(s.other == 0);
        CHECK(s.first_long == 2);
        CHECK(s.last_long == 3);
        CHECK_THAT(s.in_band_percent(), WithinAbs(70., 1e-4));
        CHECK_THAT(s.target_min, WithinAbs(15., 1e-6));
        CHECK_THAT(s.target_max, WithinAbs(15., 1e-6));
        CHECK_THAT(s.tolerance, WithinAbs(2., 1e-6));
        CHECK_THAT(s.wait_total, WithinAbs(15., 1e-4));
        CHECK(s.wait_layers == 6);
        CHECK(s.paced_layers == 6);
        // PR 7: the time added comes from the summary line only (against a mode-off print), never from t_out - t_raw.
        CHECK_FALSE(s.time_added_known);
        CHECK(s.time_added == 0.f);
        CHECK(s.target_mode.empty());
        const std::vector<LayerTimeBandState> states = consistent_layer_time_states(recs);
        REQUIRE(states.size() == 12);
        CHECK(states[0] == LayerTimeBandState::None);
        CHECK(states[1] == LayerTimeBandState::Long);
        CHECK(states[5] == LayerTimeBandState::InBand);
        CHECK(states[10] == LayerTimeBandState::Short);
        CHECK(states[11] == LayerTimeBandState::None);
    }
    SECTION("T = 20 s, every layer in band, tolerance unknown (a file without the key)")
    {
        std::vector<ConsistentLayerTimeRecord> recs(5, record(LayerTimeBandState::InBand, 12.f, 20.f, 20.f, 8.f));
        recs[0] = ConsistentLayerTimeRecord{};
        const ConsistentLayerTimeSummary s = compute_consistent_layer_time_summary(recs, -1.f);
        CHECK(s.controlled == 4);
        CHECK_THAT(s.in_band_percent(), WithinAbs(100., 1e-4));
        CHECK(s.tolerance < 0.f);
        CHECK(s.first_long == 0);
        CHECK_THAT(s.wait_total, WithinAbs(32., 1e-4));
        CHECK_FALSE(s.time_added_known);
        CHECK(s.paced_layers == 0);
    }
    SECTION("PR 7: the summary line gives the time added and how the target was chosen")
    {
        std::vector<ConsistentLayerTimeRecord> recs(5, record(LayerTimeBandState::InBand, 12.f, 20.f, 20.f, 8.f));
        ConsistentLayerTimeExportSummary       line;
        REQUIRE(parse_consistent_layer_time_summary(consistent_layer_time_summary_comment(140.25, 1612., 13.4, "ramp", true), line));
        const ConsistentLayerTimeSummary s = compute_consistent_layer_time_summary(recs, 2.f, line);
        CHECK(s.time_added_known);
        CHECK_THAT(s.time_added, WithinAbs(140.2, 0.06));
        CHECK(s.target_mode == "ramp");
        CHECK(s.over_budget);
    }
}

TEST_CASE("Consistent layer time summary line", "[LayerTime][ConsistentLayerTime]")
{
    ConsistentLayerTimeExportSummary s;
    SECTION("round trip")
    {
        const std::string line = consistent_layer_time_summary_comment(-12.34, 900., 8., "auto", false);
        CHECK(line == "; CONSISTENT_LAYER_TIME_SUMMARY time_added=-12.3 time_off=900.0 target=8.00 mode=auto\n");
        REQUIRE(parse_consistent_layer_time_summary(line, s));
        CHECK(s.valid);
        CHECK_THAT(s.time_added, WithinAbs(-12.3, 1e-4));
        CHECK_THAT(s.time_off, WithinAbs(900., 1e-4));
        CHECK_THAT(s.target, WithinAbs(8., 1e-4));
        CHECK(s.mode == "auto");
        CHECK_FALSE(s.over_budget);
        // As the processor hands it over: without the ';'.
        ConsistentLayerTimeExportSummary t;
        REQUIRE(parse_consistent_layer_time_summary(" CONSISTENT_LAYER_TIME_SUMMARY time_added=5.0 mode=manual over_budget=1", t));
        CHECK(t.mode == "manual");
        CHECK(t.over_budget);
    }
    SECTION("not the summary: a layer record, a wait tag, no time")
    {
        CHECK_FALSE(parse_consistent_layer_time_summary("; CONSISTENT_LAYER_TIME t_raw=1 t_out=2 target=3 status=ok", s));
        CHECK_FALSE(parse_consistent_layer_time_summary(";CONSISTENT_LAYER_TIME_WAIT 3.2s", s));
        CHECK_FALSE(parse_consistent_layer_time_summary("; CONSISTENT_LAYER_TIME_SUMMARY mode=auto", s));
        CHECK_FALSE(s.valid);
        // A record line is not a summary, and the record parser never takes the summary.
        ConsistentLayerTimeRecord r;
        CHECK_FALSE(parse_consistent_layer_time_comment("; CONSISTENT_LAYER_TIME_SUMMARY time_added=1.0 mode=auto", r));
    }
}
