// EDGE (consistent layer time PR 2, tests/design_consistent_layer_time.md 6.2 and 9.3): the per-layer solver on its
// own, with model layers whose time is fixed + flexible / factor (the shape the real timer has: an eligible line takes
// length / (F f)), clamped where the lines hit their volumetric cap or their minimum print speed.
#include <catch2/catch.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string>

#include "libslic3r/ConsistentLayerTime.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/MemoryMode.hpp"
#include "libslic3r/GCode/WipeTower.hpp"

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

// A layer: `fixed` seconds nothing may change (outer walls, travel, top surfaces) and `flexible` seconds of inner
// features at factor 1. The inner lines stop at hi_clamp x their speed (volumetric cap) and at lo_clamp x (their
// minimum print speed). accel adds a term that grows with speed, as acceleration does on short moves.
struct ModelLayer
{
    double fixed    = 0.;
    double flexible = 0.;
    double hi_clamp = 1e9;
    double lo_clamp = 0.;
    double accel    = 0.;
    int    runs     = 0;

    double operator()(double f)
    {
        ++runs;
        const double g = std::clamp(f, lo_clamp, hi_clamp);
        return fixed + flexible / g + accel * (g - 1.);
    }
};

ConsistentLayerTimeParams params_for(double target)
{
    ConsistentLayerTimeParams p;
    p.target       = target;
    p.tolerance    = 2.;
    p.max_speedup  = 0.5;
    p.max_slowdown = 1.0;
    return p;
}

} // namespace

TEST_CASE("Consistent layer time: a layer within the tolerance is left alone", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 10., 10. };
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(21.5));
    CHECK(res.factor == 1.);
    CHECK(res.estimates == 0);
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK_FALSE(res.cooling_floor);
}

TEST_CASE("Consistent layer time: a long layer is sped up to the target", "[ConsistentLayerTime]")
{
    // 30 s; the target needs the inner features at 20 / 14 = 1.43 x, under the 1.5 x cap.
    ModelLayer layer{ 10., 20. };
    const double t_raw = layer(1.);
    const auto   res   = solve_consistent_layer_time(t_raw, std::ref(layer), params_for(24.));
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK_THAT(res.time, WithinAbs(24., 0.5));
    CHECK(res.factor > 1.);
    CHECK(res.factor <= 1.5);
    // The factor's time is the time the timer gave for it.
    CHECK_THAT(layer(res.factor), WithinAbs(res.time, 1e-9));
    CHECK(res.estimates <= 9);
}

TEST_CASE("Consistent layer time: a long layer beyond the speed-up cap is left untouched", "[ConsistentLayerTime]")
{
    // Owner 2026-12-17: a layer that cannot reach the target is not sped up at all (factor 1, its own time, "long").
    ModelLayer layer{ 10., 20. };
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(15.));
    CHECK(res.status == ConsistentLayerTimeStatus::Long);
    CHECK(res.factor == 1.);
    CHECK_THAT(res.time, WithinAbs(30., 1e-12));
    CHECK(res.estimates == 1);
    CHECK(consistent_layer_time_comment(30., 15., res).find(" speed=1.000 status=long") != std::string::npos);
}

TEST_CASE("Consistent layer time: a layer the volumetric cap keeps long is left untouched", "[ConsistentLayerTime]")
{
    // The lines reach their volumetric cap at 1.2 x, so the target is out of reach: no speed-up.
    ModelLayer layer{ 10., 20. };
    layer.hi_clamp = 1.2;
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(20.));
    CHECK(res.status == ConsistentLayerTimeStatus::Long);
    CHECK(res.factor == 1.);
    CHECK_THAT(res.time, WithinAbs(30., 1e-12));
}

TEST_CASE("Consistent layer time: the volumetric cap limits a reachable speed-up", "[ConsistentLayerTime]")
{
    // 30 s, target 24: 1.43 x is needed, the lines stop at 1.45 x; still in reach.
    ModelLayer layer{ 10., 20. };
    layer.hi_clamp = 1.45;
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(24.));
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK(res.factor > 1.);
    CHECK(res.time >= 24. - 0.5);
}

TEST_CASE("Consistent layer time: a layer with nothing to retime is reported, not changed", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 30., 0. };
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(20.));
    CHECK(res.status == ConsistentLayerTimeStatus::Long);
    CHECK(res.factor == 1.);
    CHECK_THAT(res.time, WithinAbs(30., 1e-12));
}

TEST_CASE("Consistent layer time: a short layer is slowed down to the target", "[ConsistentLayerTime]")
{
    // 10 s; the target needs the inner features at 5 / 9 = 0.56 x, above the 0.5 x cap.
    ModelLayer layer{ 5., 5. };
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(14.));
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK_THAT(res.time, WithinAbs(14., 0.5));
    CHECK(res.factor < 1.);
    CHECK(res.factor >= 0.5);
}

TEST_CASE("Consistent layer time: a short layer beyond the slowdown cap is left at the cap", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 5., 5. };
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params_for(20.));
    CHECK(res.status == ConsistentLayerTimeStatus::Short);
    CHECK_THAT(res.factor, WithinAbs(0.5, 1e-12));
    CHECK_THAT(res.time, WithinAbs(15., 1e-9));
    CHECK_FALSE(res.cooling_floor);
}

TEST_CASE("Consistent layer time: the cooling floor slows a short layer past the cap", "[ConsistentLayerTime]")
{
    // 4 s, 6 s at the 0.5 x cap, still under the filament's 8 s minimum layer time: the inner lines are slowed
    // further (they stop at 0.1 x, their minimum print speed) to reach 8 s, never more than a little past it.
    ModelLayer layer{ 2., 2. };
    layer.lo_clamp = 0.1;
    auto params          = params_for(20.);
    params.cooling_floor = 8.;
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params);
    CHECK(res.cooling_floor);
    CHECK(res.status == ConsistentLayerTimeStatus::Short);
    CHECK(res.time >= 8.);
    CHECK(res.time <= 8.5);
    CHECK(res.factor < 0.5);
}

TEST_CASE("Consistent layer time: the cooling floor cannot be reached when the lines are at their minimum speed", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 2., 2. };
    layer.lo_clamp = 0.4;
    auto params          = params_for(20.);
    params.cooling_floor = 8.;
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params);
    // As slow as the lines go: 2 + 2 / 0.4 = 7 s.
    CHECK(res.cooling_floor);
    CHECK_THAT(res.time, WithinAbs(7., 1e-9));
    CHECK(res.status == ConsistentLayerTimeStatus::Short);
}

TEST_CASE("Consistent layer time: a speed-up never takes a layer under the cooling floor", "[ConsistentLayerTime]")
{
    // 13 s; the aim band is [10, 10.5], not [9.5, 10.5].
    ModelLayer layer{ 2., 11. };
    auto params          = params_for(10.);
    params.cooling_floor = 10.;
    const auto res = solve_consistent_layer_time(layer(1.), std::ref(layer), params);
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK(res.time >= 10.);
    CHECK(res.time <= 10.5);
}

TEST_CASE("Consistent layer time: acceleration-like curvature still converges within the run budget", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 8., 30. };
    layer.accel = 3.;
    const double t_raw = layer(1.);
    layer.runs         = 0;
    const auto res = solve_consistent_layer_time(t_raw, std::ref(layer), params_for(32.));
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
    CHECK_THAT(res.time, WithinAbs(32., 0.5));
    CHECK(res.estimates == layer.runs);
    CHECK(res.estimates <= 9);
}

TEST_CASE("Consistent layer time: the per-layer comment", "[ConsistentLayerTime]")
{
    ConsistentLayerTimeResult res;
    res.factor = 0.6123;
    res.time   = 20.104;
    res.status = ConsistentLayerTimeStatus::Ok;
    CHECK(consistent_layer_time_comment(12.3, 20., res) ==
          "; CONSISTENT_LAYER_TIME t_raw=12.30 t_out=20.10 target=20.00 speed=0.612 status=ok\n");
    res.status        = ConsistentLayerTimeStatus::Short;
    res.cooling_floor = true;
    const std::string line = consistent_layer_time_comment(4., 20., res);
    CHECK(line.find("status=short cooling_floor=1\n") != std::string::npos);
    // Not a "; key = value" config line.
    CHECK(line.find(" = ") == std::string::npos);
}

TEST_CASE("Consistent layer time: the effective target", "[ConsistentLayerTime]")
{
    DynamicPrintConfig dyn = DynamicPrintConfig::full_print_config();
    dyn.set_deserialize_strict({ { "consistent_layer_time", "1" },
                                 { "consistent_layer_time_target", "6" },
                                 { "slow_down_for_layer_cooling", "1,1" },
                                 { "slow_down_layer_time", "4,9" },
                                 { "filament_diameter", "1.75,1.75" } });
    PrintConfig config;
    config.apply(dyn, true);

    SECTION("raised to the minimum layer time of the filament in use")
    {
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 6.f);
        CHECK(consistent_layer_time_effective_target(config, { 1 }) == 9.f);
    }
    SECTION("a filament without the cooling slowdown does not raise it")
    {
        config.slow_down_for_layer_cooling.values = { 1, 0 };
        CHECK(consistent_layer_time_effective_target(config, { 1 }) == 6.f);
    }
    SECTION("more than one filament in use: the mode does nothing (stage 1, owner 2026-12-17)")
    {
        CHECK(consistent_layer_time_effective_target(config, { 0, 1 }) == 0.f);
        CHECK(consistent_layer_time_effective_target(config, {}) == 6.f);
    }
    SECTION("off, target 0, spiral vase and by object do nothing")
    {
        config.consistent_layer_time.value = false;
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 0.f);
        config.consistent_layer_time.value        = true;
        config.consistent_layer_time_target.value = 0.;
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 0.f);
        config.consistent_layer_time_target.value = 6.;
        config.spiral_mode.value                  = true;
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 0.f);
        config.spiral_mode.value    = false;
        config.print_sequence.value = PrintSequence::ByObject;
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 0.f);
        config.print_sequence.value = PrintSequence::ByLayer;
        CHECK(consistent_layer_time_effective_target(config, { 0 }) == 6.f);
    }
    SECTION("where it only waits: more than one filament, or by object")
    {
        config.consistent_layer_time_wait.value = cltwAway;
        // One filament by layer: the mode itself.
        CHECK_FALSE(consistent_layer_time_wait_only(config, { 0 }));
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 0.f);
        CHECK(consistent_layer_time_wait_only(config, { 0, 1 }));
        // Raised to the longest minimum layer time.
        CHECK(consistent_layer_time_wait_target(config, { 0, 1 }) == 9.f);
        config.consistent_layer_time_target.value = 20.;
        CHECK(consistent_layer_time_wait_target(config, { 0, 1 }) == 20.f);
        config.print_sequence.value = PrintSequence::ByObject;
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 20.f);
        // Automatic: the longest minimum layer time, or nothing.
        config.consistent_layer_time_target.value = 0.;
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 4.f);
        config.slow_down_for_layer_cooling.values = { 0, 0 };
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 0.f);
        config.consistent_layer_time_target.value = 20.;
        config.consistent_layer_time_wait.value   = cltwOff;
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 0.f);
        config.consistent_layer_time_wait.value = cltwAway;
        config.spiral_mode.value                = true;
        CHECK_FALSE(consistent_layer_time_wait_only(config, { 0 }));
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 0.f);
        config.spiral_mode.value           = false;
        config.consistent_layer_time.value = false;
        CHECK(consistent_layer_time_wait_target(config, { 0 }) == 0.f);
    }
}

// PR 3 (and the PR 2 floor overshoot): the frustum's fourth layer, 2.53 s, with its inner lines all at the filament's
// minimum print speed from a factor of 0.12 on (9.6 s there). Searched from a factor of 0.02, the floor bracket spent
// its runs on the flat stretch and, out of runs, kept the slowest point it had: 9.56 s for an 8 s floor (PR 2 printed
// 9.62 s). The caller now passes the factor where the lines all clamp, and the search lands in the floor band.
TEST_CASE("Consistent layer time: the cooling floor search starts where the inner lines all reach their minimum speed", "[ConsistentLayerTime]")
{
    ModelLayer layer{ 1.563, 0.967 };
    layer.lo_clamp = 0.12;
    auto params          = params_for(8.);
    params.cooling_floor = 8.;
    params.floor_factor  = 0.12;
    const double t_raw = layer(1.);
    const auto   res   = solve_consistent_layer_time(t_raw, std::ref(layer), params);
    CAPTURE(t_raw, res.time, res.factor, res.estimates);
    CHECK(res.cooling_floor);
    CHECK(res.time >= 8.);
    CHECK(res.time <= 8.5);
    CHECK(res.status == ConsistentLayerTimeStatus::Ok);
}

TEST_CASE("Consistent layer time: the status of a layer time", "[ConsistentLayerTime]")
{
    CHECK(consistent_layer_time_status(8., 8., 2.) == ConsistentLayerTimeStatus::Ok);
    CHECK(consistent_layer_time_status(6., 8., 2.) == ConsistentLayerTimeStatus::Ok);
    CHECK(consistent_layer_time_status(5.9, 8., 2.) == ConsistentLayerTimeStatus::Short);
    CHECK(consistent_layer_time_status(10.1, 8., 2.) == ConsistentLayerTimeStatus::Long);
    // No target: nothing is long or short.
    CHECK(consistent_layer_time_status(100., 0., 2.) == ConsistentLayerTimeStatus::Ok);
}

TEST_CASE("Consistent layer time: the per-layer comment with the wait", "[ConsistentLayerTime]")
{
    ConsistentLayerTimeResult res;
    res.factor = 0.5;
    res.time   = 8.;
    res.status = ConsistentLayerTimeStatus::Ok;
    // The wait off: no wait field (the PR 2 line).
    CHECK(consistent_layer_time_comment(2.5, 8., res).find("wait=") == std::string::npos);
    res.wait = 0.;
    CHECK(consistent_layer_time_comment(9., 8., res) ==
          "; CONSISTENT_LAYER_TIME t_raw=9.00 t_out=8.00 target=8.00 speed=0.500 status=ok wait=0.00\n");
    res.wait = 4.256;
    CHECK(consistent_layer_time_comment(2.5, 8., res) ==
          "; CONSISTENT_LAYER_TIME t_raw=2.50 t_out=8.00 target=8.00 speed=0.500 status=ok wait=4.26\n");
}

// EDGE (consistent layer time PR 4, design 6.4): the time tower's paced loops, from their speed down to the slowest
// tower speed. A model layer: `fixed` seconds plus loops that take `loops` seconds at pace 1 (time / pace).
namespace {
struct PacedLayer
{
    double fixed = 0.;
    double loops = 0.;
    int    runs  = 0;
    double operator()(double f)
    {
        ++runs;
        return fixed + loops / f;
    }
};
} // namespace

TEST_CASE("Consistent layer time: the time tower is paced to the target", "[ConsistentLayerTime]")
{
    PacedLayer layer{ 4., 1. }; // 5 s at pace 1, the target 8 s: pace 1/4 gives 8 s
    const ConsistentLayerTimePace res = solve_consistent_layer_time_pace(layer(1.), 0.1, std::ref(layer), 8., 1.);
    CHECK(res.factor < 1.);
    CHECK(res.factor >= 0.1);
    CHECK_THAT(res.time, WithinAbs(8., 0.25));
    CHECK(res.estimates <= 6);
}

TEST_CASE("Consistent layer time: the time tower stops at its slowest speed and leaves the rest to the wait", "[ConsistentLayerTime]")
{
    PacedLayer layer{ 2., 1. }; // at the slowest pace (0.5) the layer takes 4 s of the 8
    const ConsistentLayerTimePace res = solve_consistent_layer_time_pace(layer(1.), 0.5, std::ref(layer), 8., 1.);
    CHECK_THAT(res.factor, WithinAbs(0.5, 1e-9));
    CHECK_THAT(res.time, WithinAbs(4., 1e-9));
    CHECK(res.estimates == 1);
}

TEST_CASE("Consistent layer time: a layer at the target is not paced", "[ConsistentLayerTime]")
{
    PacedLayer layer{ 7.9, 1. };
    const ConsistentLayerTimePace res = solve_consistent_layer_time_pace(layer(1.), 0.1, std::ref(layer), 8., 1.);
    CHECK(res.factor == 1.);
    CHECK(res.estimates == 0);
    PacedLayer nothing{ 5., 0. }; // no tower loops: slower changes nothing
    const ConsistentLayerTimePace none = solve_consistent_layer_time_pace(nothing(1.), 0.1, std::ref(nothing), 8., 1.);
    CHECK(none.factor == 1.);
    CHECK_THAT(none.time, WithinAbs(5., 1e-9));
}

TEST_CASE("Consistent layer time: the per-layer comment with the tower pace", "[ConsistentLayerTime]")
{
    ConsistentLayerTimeResult res;
    res.factor = 0.5;
    res.time   = 8.;
    res.status = ConsistentLayerTimeStatus::Ok;
    res.wait   = 1.;
    res.pace   = 12.5;
    CHECK(consistent_layer_time_comment(2.5, 8., res) ==
          "; CONSISTENT_LAYER_TIME t_raw=2.50 t_out=8.00 target=8.00 speed=0.500 status=ok pace=12.5 wait=1.00\n");
}

TEST_CASE("Consistent layer time: when the time tower is asked for", "[ConsistentLayerTime][Config]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "consistent_layer_time", "1" }, { "consistent_layer_time_target", "8" } });
    CHECK(consistent_layer_time_tower_requested(config));
    SECTION("the tower off")
    {
        config.set_deserialize_strict("consistent_layer_time_tower", "0");
        CHECK_FALSE(consistent_layer_time_tower_requested(config));
    }
    SECTION("the mode off")
    {
        config.set_deserialize_strict("consistent_layer_time", "0");
        CHECK_FALSE(consistent_layer_time_tower_requested(config));
    }
    SECTION("the automatic target (0, PR 7): asked for, except in Low RAM mode, which refuses it")
    {
        config.set_deserialize_strict("consistent_layer_time_target", "0");
        const MemoryMode before = memory_mode_setting();
        set_memory_mode(MemoryMode::Normal);
        const bool normal = consistent_layer_time_tower_requested(config);
        set_memory_mode(MemoryMode::Low);
        const bool low = consistent_layer_time_tower_requested(config);
        set_memory_mode(before);
        CHECK(normal);
        CHECK_FALSE(low);
    }
    SECTION("spiral vase")
    {
        config.set_deserialize_strict("spiral_mode", "1");
        CHECK_FALSE(consistent_layer_time_tower_requested(config));
    }
    SECTION("by object")
    {
        config.set_deserialize_strict("print_sequence", "by object");
        CHECK_FALSE(consistent_layer_time_tower_requested(config));
    }
}

// Review #1528 (e): with the filament's minimum layer time at the target, a paced layer never ends under it.
TEST_CASE("Consistent layer time: the time tower pace never ends under the cooling floor", "[ConsistentLayerTime]")
{
    const double floor_s = GENERATE(8., 6.);
    CAPTURE(floor_s);
    for (const double fixed : { 4., 5.5, 6.8, 7.7 }) {
        CAPTURE(fixed);
        PacedLayer layer{ fixed, 1. }; // fixed + 1 s at pace 1: 7.8 s and 8.7 s are the old band's edge cases
        const double                  t_now = layer(1.);
        const ConsistentLayerTimePace res   = solve_consistent_layer_time_pace(t_now, 0.1, std::ref(layer), 8., 1., floor_s);
        if (t_now >= floor_s && t_now >= 8. - 0.25) {
            // Already in the band above the floor: not paced.
            CHECK(res.factor == 1.);
            continue;
        }
        CHECK(res.time >= floor_s - 1e-9);
        CHECK(res.time >= 8. - 0.25 - 1e-9);
        CHECK(res.time <= 8.25 + 1e-9);
        CHECK(res.estimates <= 6);
    }
}

TEST_CASE("Consistent layer time: the time tower pace out of runs keeps the long end", "[ConsistentLayerTime]")
{
    PacedLayer layer{ 4., 1. };
    const ConsistentLayerTimePace res = solve_consistent_layer_time_pace(layer(1.), 0.1, std::ref(layer), 8., 1., 8., 1);
    // One run: the slowest pace (14 s), over the band rather than under the floor.
    CHECK(res.time >= 8.);
    CHECK(res.estimates == 1);
}

TEST_CASE("Consistent layer time: when a plate prints the time tower", "[ConsistentLayerTime][Config]")
{
    DynamicPrintConfig config = DynamicPrintConfig::full_print_config();
    config.set_deserialize_strict({ { "consistent_layer_time", "1" }, { "consistent_layer_time_target", "8" } });
    CHECK(consistent_layer_time_tower_possible(config, 1));
    SECTION("more than one filament: never (stage 1)")
    {
        CHECK_FALSE(consistent_layer_time_tower_possible(config, 2));
        CHECK_FALSE(consistent_layer_time_tower_possible(config, 0));
    }
    SECTION("not asked for")
    {
        config.set_deserialize_strict("consistent_layer_time_tower", "0");
        CHECK_FALSE(consistent_layer_time_tower_possible(config, 1));
    }
    SECTION("sparse tower layers skipped, unless smooth timelapse needs every layer")
    {
        config.set_deserialize_strict("wipe_tower_no_sparse_layers", "1");
        CHECK_FALSE(consistent_layer_time_tower_possible(config, 1));
        config.set_deserialize_strict("timelapse_type", "1");
        CHECK(consistent_layer_time_tower_possible(config, 1));
    }
    SECTION("sparse tower layers combined")
    {
        config.set_deserialize_strict("wipe_tower_sparse_layers_combination", "1");
        CHECK_FALSE(consistent_layer_time_tower_possible(config, 1));
    }
    SECTION("PR 7: the automatic target (0) too, but not in Low RAM mode, which refuses it")
    {
        config.set_deserialize_strict("consistent_layer_time_target", "0");
        const MemoryMode before = memory_mode_setting();
        set_memory_mode(MemoryMode::Normal);
        const bool normal_possible = consistent_layer_time_tower_possible(config, 1);
        const bool normal_refused  = consistent_layer_time_auto_refused_low_ram(config);
        set_memory_mode(MemoryMode::Low);
        const bool low_possible = consistent_layer_time_tower_possible(config, 1);
        const bool low_refused  = consistent_layer_time_auto_refused_low_ram(config);
        set_memory_mode(before);
        CHECK(normal_possible);
        CHECK_FALSE(normal_refused);
        CHECK_FALSE(low_possible);
        CHECK(low_refused);
    }
    SECTION("the same rule as the PrintConfig helpers")
    {
        for (const char *no_sparse : { "0", "1" })
            for (const char *combine : { "0", "1" })
                for (const char *timelapse : { "0", "1" }) {
                    CAPTURE(no_sparse, combine, timelapse);
                    config.set_deserialize_strict({ { "wipe_tower_no_sparse_layers", no_sparse },
                                                    { "wipe_tower_sparse_layers_combination", combine },
                                                    { "timelapse_type", timelapse } });
                    PrintConfig pc;
                    pc.apply(config, true);
                    CHECK(consistent_layer_time_tower_possible(config, 1) ==
                          (!wipe_tower_sparse_layers_skipped(pc) && !wipe_tower_sparse_layers_combined(pc)));
                }
    }
}

// EDGE (consistent layer time PR 7, design 6.1 / 6.3): the automatic target and the ramp, on probes alone.
namespace {

ConsistentLayerTimeProbe controlled_probe(double t_raw, double t_min, double t_off, double t_max = std::numeric_limits<double>::infinity())
{
    ConsistentLayerTimeProbe p;
    p.controlled = true;
    p.t_raw      = t_raw;
    p.t_min      = t_min;
    p.t_max      = t_max;
    p.t_off      = t_off;
    return p;
}

} // namespace

TEST_CASE("Consistent layer time: what a controlled layer ends with at a target", "[ConsistentLayerTime]")
{
    const double inf = std::numeric_limits<double>::infinity();
    // Long, but reachable at the speed-up cap: brought to the target (or only to the cap when that is within the band).
    CHECK(consistent_layer_time_predict(controlled_probe(20., 12., 0.), 15., 2.) == 15.);
    CHECK(consistent_layer_time_predict(controlled_probe(20., 16., 0.), 15., 2.) == 16.);
    // Unreachable even at the cap: left as it is.
    CHECK(consistent_layer_time_predict(controlled_probe(30., 17.5, 0.), 15., 2.) == 30.);
    // In the band: as it is.
    CHECK(consistent_layer_time_predict(controlled_probe(14., 10., 0.), 15., 2.) == 14.);
    // Short: the wait brings it to the target; without a wait only to its slowest.
    CHECK(consistent_layer_time_predict(controlled_probe(5., 4., 0., inf), 15., 2.) == 15.);
    CHECK(consistent_layer_time_predict(controlled_probe(5., 4., 0., 9.), 15., 2.) == 9.);
    // A layer the mode does not control: as printed.
    ConsistentLayerTimeProbe first;
    first.t_on = 33.;
    CHECK(consistent_layer_time_predict(first, 15., 2.) == 33.);
}

TEST_CASE("Consistent layer time: the automatic target", "[ConsistentLayerTime]")
{
    // Ten controlled layers, fastest times 1..10 s (a cone: the base is slowest), mode-off times as written.
    std::vector<ConsistentLayerTimeProbe> probes;
    ConsistentLayerTimeProbe              first;
    first.t_on  = 30.;
    first.t_off = 30.;
    probes.push_back(first);
    for (int i = 10; i >= 1; --i)
        probes.push_back(controlled_probe(1.2 * i, double(i), 1.2 * i));
    ConsistentLayerTimeAutoParams params;
    params.tolerance    = 1.;
    params.max_increase = 100.;

    SECTION("90 %: the ninth fastest layer, less the tolerance")
    {
        const ConsistentLayerTimeAutoPlan plan = plan_consistent_layer_time_auto(probes, params);
        // The 9th smallest t_min is 9 s: 9 - 1 = 8 s brings 9 of the 10 layers within 1 s.
        CHECK_THAT(plan.target, WithinAbs(8., 1e-9));
        CHECK_FALSE(plan.ramp);
        CHECK(plan.targets.size() == probes.size());
        CHECK(plan.targets[0] == 0.);
        for (size_t i = 1; i < probes.size(); ++i)
            CHECK(plan.targets[i] == plan.target);
        size_t long_layers = 0;
        for (size_t i = 1; i < probes.size(); ++i)
            long_layers += probes[i].t_min > plan.target + params.tolerance;
        CHECK(long_layers == 1);
        // The base is the mode-off time of every layer (30 + 1.2 * 55); the first layer adds nothing.
        CHECK_THAT(plan.base, WithinAbs(30. + 1.2 * 55., 1e-9));
        double added = 0.;
        for (size_t i = 1; i < probes.size(); ++i)
            added += consistent_layer_time_predict(probes[i], plan.target, params.tolerance) - probes[i].t_off;
        CHECK_THAT(plan.added, WithinAbs(added, 1e-9));
    }
    SECTION("100 %: every layer; 50 %: half of them")
    {
        params.share = 1.;
        CHECK_THAT(plan_consistent_layer_time_auto(probes, params).target, WithinAbs(9., 1e-9));
        params.share = 0.5;
        CHECK_THAT(plan_consistent_layer_time_auto(probes, params).target, WithinAbs(4., 1e-9));
    }
    SECTION("rounded up to 0.1 s; never under the cooling floor or 1 s")
    {
        probes[2].t_min = 9.33;
        probes[1].t_min = 10.;
        // 9th smallest t_min is now 9.33: 8.33 is rounded up to 8.4.
        CHECK_THAT(plan_consistent_layer_time_auto(probes, params).target, WithinAbs(8.4, 1e-9));
        params.cooling_floor = 12.;
        CHECK_THAT(plan_consistent_layer_time_auto(probes, params).target, WithinAbs(12., 1e-9));
        params.cooling_floor = 0.;
        params.tolerance     = 30.;
        CHECK_THAT(plan_consistent_layer_time_auto(probes, params).target, WithinAbs(1., 1e-9));
    }
    SECTION("no controlled layer: the floor, nothing added")
    {
        const ConsistentLayerTimeAutoPlan plan = plan_consistent_layer_time_auto({ first }, params);
        CHECK(plan.target == 1.);
        CHECK(plan.added == 0.);
        CHECK_FALSE(plan.ramp);
    }
    SECTION("over the time budget: a ramp, at most 2 % a layer, never above the constant target, cheaper")
    {
        params.max_increase = 0.05;
        const ConsistentLayerTimeAutoPlan constant_plan = [&] {
            ConsistentLayerTimeAutoParams p = params;
            p.max_increase                  = 100.;
            return plan_consistent_layer_time_auto(probes, p);
        }();
        const ConsistentLayerTimeAutoPlan plan = plan_consistent_layer_time_auto(probes, params);
        REQUIRE(plan.ramp);
        CHECK(plan.target == constant_plan.target);
        CHECK_THAT(plan.added_constant, WithinAbs(constant_plan.added, 1e-9));
        CHECK(plan.added < plan.added_constant);
        CHECK(plan.targets[0] == 0.);
        for (size_t i = 1; i < probes.size(); ++i) {
            CAPTURE(i);
            CHECK(plan.targets[i] <= plan.target + 1e-9);
            CHECK(plan.targets[i] >= 1.);
            if (i > 1) {
                const double hi = std::max(plan.targets[i], plan.targets[i - 1]), lo = std::min(plan.targets[i], plan.targets[i - 1]);
                // 2 %, plus the 0.01 s the targets are rounded to.
                CHECK(lo >= hi * 0.98 - 0.011);
            }
        }
        // Still more than 5 % added: flagged.
        CHECK(plan.over_budget == (plan.added > 0.05 * plan.base + 1e-6));
    }
    SECTION("within the budget: no ramp")
    {
        params.max_increase = 10.;
        const ConsistentLayerTimeAutoPlan plan = plan_consistent_layer_time_auto(probes, params);
        CHECK_FALSE(plan.ramp);
        CHECK_FALSE(plan.over_budget);
    }
}
