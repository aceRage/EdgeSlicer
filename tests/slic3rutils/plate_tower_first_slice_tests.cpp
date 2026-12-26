// A plate that gets its prime tower from a filament change added in the preview failed its first slice with "Prime Tower
// is partially outside the printable area": only a reload of the 3D scene corrected the stored tower position, and it ran
// after the check. PartPlateList::fit_wipe_tower_to_plate() is that correction, now also made before every check (that
// Plater calls it before Print::apply() is not covered here, it needs the application).
//
// GUI_App.hpp first: Windows headers that PartPlate.hpp's boost::asio path needs.
#include "slic3r/GUI/GUI_App.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/PartPlate.hpp"

#include <catch2/catch.hpp>

using namespace Slic3r;
// Slic3r::PartPlateList is also forward-declared (UndoRedo.hpp), so name the GUI one in full.
using GuiPlateList = Slic3r::GUI::PartPlateList;

namespace {

// A 324 x 200 mm bed (Snapmaker J1) with one 20 mm cube in the middle and two filaments in the project. The tower sits
// at the default corner of a deeper bed: nothing complained while the plate had no tower.
struct TowerPlate
{
    static constexpr double WIDTH = 324., DEPTH = 200.;

    Model              model;
    GuiPlateList       list;
    DynamicPrintConfig config; // the project's full config, position included

    TowerPlate() : list(int(WIDTH), int(DEPTH), 200, nullptr, &model, ptFFF), config(DynamicPrintConfig::full_print_config())
    {
        const Pointfs bed{ { 0., 0. }, { WIDTH, 0. }, { WIDTH, DEPTH }, { 0., DEPTH } };
        list.set_shapes(bed, {}, "", 0.f, 0.f);
        add_cube(); // on the plate, now that the plate has its shape
        config.set_key_value("printable_area", new ConfigOptionPoints(bed));
        config.set_key_value("filament_colour", new ConfigOptionStrings({ "#FF0000", "#0000FF" }));
        config.set_key_value("filament_diameter", new ConfigOptionFloats({ 1.75, 1.75 })); // how many filaments there are
        config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
        config.set_key_value("prime_tower_width", new ConfigOptionFloat(35.));
        config.set_key_value("prime_volume", new ConfigOptionFloat(45.));
        place_tower(18., 185.);
    }

    void add_cube()
    {
        ModelObject *object = model.add_object();
        object->add_volume(make_cube(20., 20., 20.));
        object->add_instance()->set_offset(Vec3d(WIDTH / 2., DEPTH / 2., 0.));
        object->invalidate_bounding_box();
        REQUIRE(list.get_plate(0)->add_instance(int(model.objects.size()) - 1, 0, false) == 0);
    }

    void place_tower(double x, double y)
    {
        config.set_key_value("wipe_tower_x", new ConfigOptionFloats({ x }));
        config.set_key_value("wipe_tower_y", new ConfigOptionFloats({ y }));
    }

    // What the preview's slider and the layer_command tool store: filament 2 from a layer on.
    void change_filament_at(double print_z)
    {
        CustomGCode::Item item;
        item.print_z  = print_z;
        item.type     = CustomGCode::ToolChange;
        item.extruder = 2;
        CustomGCode::Info info;
        info.mode = CustomGCode::MultiExtruder;
        info.gcodes.push_back(item);
        model.plates_custom_gcodes[0] = info;
    }

    bool fit(GUI::WipeTowerRelocation *relocation = nullptr)
    {
        // The full config the app passes is a copy that holds the project's position.
        const DynamicPrintConfig full = config;
        return list.fit_wipe_tower_to_plate(0, full, config, relocation);
    }

    Vec2d position() const
    {
        return { config.option<ConfigOptionFloats>("wipe_tower_x")->get_at(0), config.option<ConfigOptionFloats>("wipe_tower_y")->get_at(0) };
    }

    // The tower with its brim, on the bed?
    bool tower_on_bed()
    {
        const WipeTowerFootprint footprint = list.get_plate(0)->estimate_wipe_tower_footprint(config);
        REQUIRE(footprint.depth > 0.);
        const Vec2d pos = position();
        return pos.x() - footprint.brim_width >= 0. && pos.y() - footprint.brim_width >= 0. &&
               pos.x() + footprint.width + footprint.brim_width <= WIDTH && pos.y() + footprint.depth + footprint.brim_width <= DEPTH;
    }

    void check_not_moved()
    {
        const Vec2d before = position();
        CHECK_FALSE(fit());
        CHECK(position() == before);
    }
};

} // namespace

TEST_CASE("A filament change at a layer gives the plate a tower that fits before it is checked", "[PartPlateList][PrimeTower]")
{
    TowerPlate plate;
    // One filament in use: no tower, so the stored position is nobody's business.
    plate.check_not_moved();

    plate.change_filament_at(10.);
    REQUIRE_FALSE(plate.tower_on_bed());
    GUI::WipeTowerRelocation relocation;
    CHECK(plate.fit(&relocation));
    CHECK(relocation.moved);
    CHECK_FALSE(relocation.overlaps_objects);
    CHECK(plate.tower_on_bed());
    // The scene reload that follows finds nothing left to do, and says nothing again.
    plate.check_not_moved();
}

TEST_CASE("Every other way a plate gets a tower is fitted too", "[PartPlateList][PrimeTower]")
{
    TowerPlate plate;
    SECTION("a second object with the second filament")
    {
        plate.add_cube();
        plate.model.objects.back()->instances.front()->set_offset(Vec3d(200., 60., 0.));
        plate.model.objects.back()->config.set("extruder", 2);
    }
    SECTION("the tower switched on")
    {
        plate.change_filament_at(10.);
        plate.config.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
        plate.check_not_moved();
        plate.config.set_key_value("enable_prime_tower", new ConfigOptionBool(true));
    }
    SECTION("supports printed with the second filament")
    {
        plate.config.set_key_value("enable_support", new ConfigOptionBool(true));
        plate.config.set_key_value("support_filament", new ConfigOptionInt(2));
    }
    CHECK(plate.fit());
    CHECK(plate.tower_on_bed());
    plate.check_not_moved();
}

TEST_CASE("A prime tower that fits stays where the user put it", "[PartPlateList][PrimeTower]")
{
    TowerPlate plate;
    plate.change_filament_at(10.);
    plate.place_tower(60., 90.);
    REQUIRE(plate.tower_on_bed());
    plate.check_not_moved();
}

TEST_CASE("A plate printed by object with two copies has no tower to move", "[PartPlateList][PrimeTower]")
{
    TowerPlate plate;
    plate.change_filament_at(10.);
    plate.config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByObject));
    SECTION("two objects")
    {
        plate.add_cube();
        plate.check_not_moved();
    }
    SECTION("one object")
    {
        CHECK(plate.fit());
        CHECK(plate.tower_on_bed());
    }
}

TEST_CASE("A prime tower no position holds is left outside for the check to refuse", "[PartPlateList][PrimeTower]")
{
    TowerPlate plate;
    plate.change_filament_at(10.);
    plate.config.set_key_value("prime_tower_width", new ConfigOptionFloat(400.));
    plate.config.set_key_value("wipe_tower_wall_type", new ConfigOptionEnum<WipeTowerWallType>(WipeTowerWallType::wtwRectangle));
    plate.fit();
    CHECK_FALSE(plate.tower_on_bed());
    // It settles: no slice moves it again.
    plate.check_not_moved();
}
