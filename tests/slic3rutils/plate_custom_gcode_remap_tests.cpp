// OrcaSlicer #17569: custom G-codes (colour changes) live in Model::plates_custom_gcodes keyed by plate
// index. "Move plate to front" reordered the plates but left that map alone, so every plate's colour
// changes ended up on a different plate. They are re-keyed by plate ID now.
//
// GUI_App.hpp first: Windows headers that PartPlate.hpp's boost::asio path needs.
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/Model.hpp"
#include "slic3r/GUI/PartPlate.hpp"

#include <catch2/catch.hpp>

using namespace Slic3r;
// Slic3r::PartPlateList is also forward-declared (UndoRedo.hpp), so name the GUI one in full.
using GuiPlateList = Slic3r::GUI::PartPlateList;

namespace {

CustomGCode::Info one_change_at(double print_z)
{
    CustomGCode::Info info;
    info.mode = CustomGCode::SingleExtruder;
    CustomGCode::Item item;
    item.print_z  = print_z;
    item.type     = CustomGCode::ColorChange;
    item.extruder = 1;
    item.color    = "#FF0000";
    info.gcodes.push_back(item);
    return info;
}

double first_print_z(const Model& model, int plate)
{
    const auto it = model.plates_custom_gcodes.find(plate);
    return it == model.plates_custom_gcodes.end() || it->second.gcodes.empty() ? -1. : it->second.gcodes.front().print_z;
}

} // namespace

TEST_CASE("Moving a plate to the front moves its custom G-codes with it", "[PartPlateList][PlateCustomGCode]")
{
    Model        model;
    GuiPlateList list(270, 270, 270, nullptr, &model, ptFFF);
    REQUIRE(list.create_plate(false) == 1);
    REQUIRE(list.create_plate(false) == 2);

    // A different layer on each plate.
    model.plates_custom_gcodes[0] = one_change_at(1.);
    model.plates_custom_gcodes[1] = one_change_at(2.);
    model.plates_custom_gcodes[2] = one_change_at(3.);

    REQUIRE(list.move_plate_to_index(2, 0) == 0);

    CHECK(model.plates_custom_gcodes.size() == 3);
    CHECK(first_print_z(model, 0) == Approx(3.));
    CHECK(first_print_z(model, 1) == Approx(1.));
    CHECK(first_print_z(model, 2) == Approx(2.));
}

TEST_CASE("Moving a plate with no custom G-codes leaves the others with theirs", "[PartPlateList][PlateCustomGCode]")
{
    Model        model;
    GuiPlateList list(270, 270, 270, nullptr, &model, ptFFF);
    REQUIRE(list.create_plate(false) == 1);
    REQUIRE(list.create_plate(false) == 2);

    model.plates_custom_gcodes[0] = one_change_at(1.);

    REQUIRE(list.move_plate_to_index(1, 0) == 0);
    // Plate 1 (no entry) went to the front; the plate that had the entry is second now.
    CHECK(model.plates_custom_gcodes.size() == 1);
    CHECK(first_print_z(model, 1) == Approx(1.));
    CHECK(first_print_z(model, 0) == Approx(-1.));
}
