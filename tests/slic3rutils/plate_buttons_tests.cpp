#include <catch2/catch.hpp>

// The plate buttons at the left of the Preview. Slicing all plates after "Duplicate Current Plate" crashed: the drawing
// went over the first N buttons, N being the number of plates with objects, and the new plate had no button.

#include "slic3r/GUI/PlateButtons.hpp"

using namespace Slic3r::GUI::PlateButtons;

namespace {

const PlateState unsliced{UNSLICED, -1.f};
const PlateState sliced{SLICED, 100.f};
PlateState       at(float percent) { return {SLICING, percent}; }

} // namespace

TEST_CASE("The plate buttons are made anew when the plates are others", "[PlateButtons]")
{
    const std::vector<Button> made{{11, true}, {12, true}};
    CHECK_FALSE(is_stale(made, made));
    CHECK(is_stale({}, made));
    CHECK_FALSE(is_stale({}, {}));

    CHECK(is_stale(made, {{11, true}, {12, true}, {13, true}}));  // a plate was added or duplicated
    CHECK(is_stale(made, {{11, true}}));                          // the last one was deleted
    CHECK(is_stale(made, {{12, true}, {13, true}}));              // one deleted, one added: the same number
    CHECK(is_stale(made, {{12, true}, {11, true}}));              // another order
    CHECK(is_stale(made, {{21, true}, {22, true}}));              // undo, or another project
}

TEST_CASE("A plate button waits for its picture and keeps the one it has", "[PlateButtons]")
{
    CHECK(is_stale({{11, false}}, {{11, true}}));
    CHECK_FALSE(is_stale({{11, false}}, {{11, false}}));
    CHECK_FALSE(is_stale({{11, true}}, {{11, false}}));
}

TEST_CASE("What a plate button says about its plate", "[PlateButtons]")
{
    CHECK(plate_state(true, true, true, 100.f).state == SLICED);
    CHECK(plate_state(true, false, true, 100.f).state == SLICE_FAILED);
    CHECK(plate_state(false, false, false, -1.f).state == SLICE_FAILED);
    CHECK(plate_state(false, false, true, -1.f).state == UNSLICED);
    CHECK(plate_state(false, false, true, 0.f).state == SLICING);
    CHECK(plate_state(false, false, true, 40.f).percent == 40.f);
}

TEST_CASE("Slice all names the plate that is sliced", "[PlateButtons]")
{
    SECTION("the duplicate of a sliced plate") {
        const SlicingPlate found = slicing_plate({sliced, at(30.f)}, 1);
        CHECK(found.plate == 1);
        CHECK(found.percent == 30.f);
    }
    SECTION("a plate behind an empty one: three plates, two with objects") {
        const SlicingPlate found = slicing_plate({unsliced, sliced, at(60.f)}, 2);
        CHECK(found.plate == 2);
        CHECK(found.percent == 60.f);
    }
    SECTION("the current plate goes before one that kept an old percentage") {
        CHECK(slicing_plate({at(10.f), unsliced, at(90.f)}, 0).plate == 0);
        CHECK(slicing_plate({unsliced, unsliced, at(90.f)}, 0).plate == 2);
    }
    SECTION("no plate says it is sliced: the current one, nothing done") {
        const SlicingPlate found = slicing_plate({sliced, unsliced}, 1);
        CHECK(found.plate == 1);
        CHECK(found.percent == 0.f);
    }
    SECTION("no plates, or a current plate that is not there") {
        CHECK(slicing_plate({}, 0).plate == 0);
        CHECK(slicing_plate({}, -1).plate == 0);
        CHECK(slicing_plate({unsliced}, 5).percent == 0.f);
    }
}
