#include <catch2/catch.hpp>

#include "libslic3r/Fill/UnderTopInfill.hpp"
#include "libslic3r/PrintConfig.hpp"

using namespace Slic3r;

namespace {
ExPolygons strip(double left, double right)
{
    return {
        ExPolygon(Points{Point::new_scale(left, 0), Point::new_scale(right, 0), Point::new_scale(right, 20), Point::new_scale(left, 20)})};
}

void check_mask(const ExPolygons& actual, const ExPolygons& expected)
{
    CHECK(diff_ex(actual, expected).empty());
    CHECK(diff_ex(expected, actual).empty());
}
} // namespace

TEST_CASE("Denser infill starts below the actual shell, even under a walls-only rim", "[UnderTopInfill]")
{
    const bool       topmost = GENERATE(false, true);
    const int        depth   = GENERATE(0, 1, 3);
    UnderTopInfill   projection(depth, topmost);
    const ExPolygons plate = strip(0, 40);
    for (int layer = 100; layer > 0; --layer) {
        CAPTURE(layer, topmost, depth);
        ExPolygons tops, solid, sparse;
        if (layer == 97)
            tops = plate;
        else if (layer >= 94 && layer < 97)
            solid = plate;
        else if (layer < 94 && layer > 3)
            sparse = plate;
        const auto mask = projection.step(tops, solid, sparse, layer >= 97 ? nullptr : &plate);
        check_mask(mask, layer < 94 && layer >= 94 - depth ? plate : ExPolygons{});
    }
}

TEST_CASE("Different top heights reinforce only the sparse footprint beneath each step", "[UnderTopInfill]")
{
    const bool     topmost = GENERATE(false, true);
    UnderTopInfill projection(2, topmost);
    const auto     left = strip(0, 20), right = strip(20, 40), plate = strip(0, 40);
    // The lower top has been expanded into the upper part. The actual exposure ends at x = 20.
    CHECK(projection.step(left, {}, {}, nullptr).empty());
    CHECK(projection.step({}, left, {}, &left).empty());
    check_mask(projection.step(strip(18, 40), {}, strip(0, 18), &left), strip(0, 18));
    check_mask(projection.step({}, right, left, &plate), left);
    // The covered 18–20 strip was still shell, not a new top and not sparse. Its second
    // sparse layer coincides with the first sparse layer under the exposed right terrace.
    check_mask(projection.step({}, {}, plate, &plate), topmost ? strip(18, 20) : strip(18, 40));
    check_mask(projection.step({}, {}, plate, &plate), topmost ? ExPolygons{} : right);
    CHECK(projection.step({}, {}, plate, &plate).empty());
}

TEST_CASE("A band cannot pass through gaps or restart below an unrelated solid", "[UnderTopInfill]")
{
    UnderTopInfill projection(8, false);
    const auto     plate = strip(0, 40), middle = strip(10, 30);
    CHECK(projection.step(plate, {}, {}, nullptr).empty());
    check_mask(projection.step({}, {}, plate, &plate), plate);
    check_mask(projection.step({}, {}, middle, &plate), middle);
    check_mask(projection.step({}, {}, plate, &middle), middle);
    CHECK(projection.step({}, plate, {}, &plate).empty());
    CHECK(projection.step({}, {}, plate, &plate).empty());
    // A covered material interface is not another exposed top.
    CHECK(projection.step(plate, {}, {}, &plate).empty());
    CHECK(projection.step({}, {}, plate, &plate).empty());
}

TEST_CASE("A minimum width skips narrow exposed tops but not a wide top over a narrowing sparse area", "[UnderTopInfill]")
{
    const float    half_width = float(scale_(1.0)); // skip tops narrower than 2 mm
    UnderTopInfill projection(2, false, half_width);
    const auto     wide = strip(0, 20), narrow = strip(30, 31.5), plate = strip(0, 40), neck = strip(5, 6.5);
    // A 20 mm top and a 1.5 mm top (a recessed letter stroke) on the same layer.
    ExPolygons tops = wide;
    append(tops, narrow);
    CHECK(projection.step(tops, {}, {}, nullptr).empty());
    // The sparse area below the wide top narrows to 1.5 mm: the wide top keeps its band there,
    // while the narrow top starts none although sparse infill lies right under it.
    check_mask(projection.step({}, {}, neck, &plate), neck);
    ExPolygons sparse = neck;
    append(sparse, narrow);
    check_mask(projection.step({}, {}, sparse, &plate), neck);
    CHECK(projection.step({}, {}, plate, &plate).empty());

    // Without a minimum width the 1.5 mm top is reinforced like any other.
    UnderTopInfill every_top(2, false);
    CHECK(every_top.step(narrow, {}, {}, nullptr).empty());
    check_mask(every_top.step({}, {}, plate, &plate), narrow);
    check_mask(every_top.step({}, {}, plate, &plate), narrow);
    CHECK(every_top.step({}, {}, plate, &plate).empty());
}

TEST_CASE("Topmost only with a minimum width means the highest top that is wide enough", "[UnderTopInfill]")
{
    UnderTopInfill projection(1, true, float(scale_(1.0)));
    const auto     spire = strip(10, 11), deck = strip(0, 40);
    CHECK(projection.step(spire, {}, {}, nullptr).empty());
    CHECK(projection.step({}, {}, {}, &spire).empty());
    CHECK(projection.step(deck, {}, {}, &spire).empty());
    check_mask(projection.step({}, {}, deck, &deck), diff_ex(deck, spire));
}

TEST_CASE("Denser infill leaves generators with their own spacing plans alone", "[UnderTopInfill]")
{
    for (auto pattern : {ipAdaptiveCubic, ipSupportCubic, ipLightning, ipLockedZag})
        CHECK_FALSE(supports_under_top_infill(pattern, AdaptiveInfillMode::Disabled));
    CHECK_FALSE(supports_under_top_infill(ipGyroid, AdaptiveInfillMode::SteppedShells));
    CHECK(supports_under_top_infill(ipGyroid, AdaptiveInfillMode::Disabled));
    CHECK(supports_under_top_infill(ipGrid, AdaptiveInfillMode::DistanceWarp));
}
