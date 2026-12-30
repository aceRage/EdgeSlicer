// An object with none of its mesh corners over the bed still prints on it when it lies right across: a long bar, a sheet
// larger than the bed. Such an object used to count as "outside" and was left out of the slice without a word.
#include <catch2/catch.hpp>

#include "libslic3r/BuildVolume.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <array>
#include <cmath>
#include <string>
#include <vector>

using namespace Slic3r;

namespace {

const std::vector<Vec2d> BED{ { 0., 0. }, { 200., 0. }, { 200., 150. }, { 0., 150. } };
constexpr double         HEIGHT = 100.;

// A box centred at (x, y), its bottom at z, turned about its own axis.
ModelInstance *add_box(Model &model, const std::string &name, double x, double y, double z, const Vec3d &size, double degrees = 0.)
{
    ModelObject *object = model.add_object();
    object->name        = name;
    TriangleMesh mesh   = make_cube(size.x(), size.y(), size.z());
    mesh.translate(float(-size.x() / 2.), float(-size.y() / 2.), float(z));
    object->add_volume(std::move(mesh));
    ModelInstance *instance = object->add_instance();
    instance->set_offset(Vec3d(x, y, 0.));
    instance->set_rotation(Vec3d(0., 0., degrees * M_PI / 180.));
    return instance;
}

ModelInstanceEPrintVolumeState state_of(const std::vector<Vec2d> &bed, double x, double y, double z, const Vec3d &size, double degrees = 0.)
{
    Model model;
    return add_box(model, "box", x, y, z, size, degrees)->calc_print_volume_state(BuildVolume(bed, HEIGHT));
}

std::vector<Vec2d> round_bed(double radius)
{
    std::vector<Vec2d> out;
    for (int i = 0; i < 72; ++i)
        out.emplace_back(radius * std::cos(i * M_PI / 36.), radius * std::sin(i * M_PI / 36.));
    return out;
}

} // namespace

TEST_CASE("A part right across the bed is partly outside, not outside", "[BuildVolume]")
{
    SECTION("a bar over both sides") {
        CHECK(state_of(BED, 100., 75., 0., { 300., 10., 5. }) == ModelInstancePVS_Partly_Outside);
        CHECK(state_of(BED, 100., 75., 0., { 10., 300., 5. }) == ModelInstancePVS_Partly_Outside);
    }
    SECTION("a sheet larger than the bed") {
        CHECK(state_of(BED, 100., 75., 0., { 300., 250., 2. }) == ModelInstancePVS_Partly_Outside);
    }
    SECTION("a bar from corner to corner, and one over a corner only") {
        CHECK(state_of(BED, 100., 75., 0., { 400., 10., 5. }, 40.) == ModelInstancePVS_Partly_Outside);
        CHECK(state_of(BED, 195., 145., 0., { 200., 10., 5. }, -45.) == ModelInstancePVS_Partly_Outside);
    }
    SECTION("a bar sunk into the bed, and one bridging it above the printer's height") {
        CHECK(state_of(BED, 100., 75., -4., { 300., 10., 8. }) == ModelInstancePVS_Partly_Outside);
        CHECK(state_of(BED, 100., 75., 0., { 300., 10., 150. }) == ModelInstancePVS_Partly_Outside);
    }
}

TEST_CASE("Parts beside, on and under the bed keep their state", "[BuildVolume]")
{
    SECTION("inside, also from edge to edge") {
        CHECK(state_of(BED, 100., 75., 0., { 50., 50., 50. }) == ModelInstancePVS_Inside);
        CHECK(state_of(BED, 100., 75., 0., { 200., 150., 5. }) == ModelInstancePVS_Inside);
    }
    SECTION("over the edge with a corner on the bed") {
        CHECK(state_of(BED, 200., 75., 0., { 50., 50., 5. }) == ModelInstancePVS_Partly_Outside);
        CHECK(state_of(BED, 100., 75., 0., { 50., 50., 150. }) == ModelInstancePVS_Partly_Outside);
    }
    SECTION("beside the bed, and touching its edge") {
        CHECK(state_of(BED, 260., 75., 0., { 50., 300., 5. }) == ModelInstancePVS_Fully_Outside);
        CHECK(state_of(BED, 225.001, 75., 0., { 50., 300., 5. }) == ModelInstancePVS_Fully_Outside);
    }
    SECTION("a bar slanted past a corner: only its bounding box meets the bed") {
        CHECK(state_of(BED, 215., 165., 0., { 200., 10., 5. }, -45.) == ModelInstancePVS_Fully_Outside);
    }
    SECTION("wholly under the bed, and wholly above the printer's height") {
        CHECK(state_of(BED, 100., 75., -20., { 300., 10., 8. }) == ModelInstancePVS_Fully_Outside);
        CHECK(state_of(BED, 100., 75., 120., { 300., 10., 8. }) == ModelInstancePVS_Fully_Outside);
    }
    SECTION("a frame round the bed") {
        Model        model;
        ModelObject *object = model.add_object();
        for (const auto &[x, y, w, d] : std::vector<std::array<double, 4>>{ { 100., -20., 300., 10. }, { 100., 170., 300., 10. }, { -20., 75., 10., 200. }, { 220., 75., 10., 200. } }) {
            TriangleMesh mesh = make_cube(w, d, 5.);
            mesh.translate(float(x - w / 2.), float(y - d / 2.), 0.f);
            if (object->volumes.empty())
                object->add_volume(std::move(mesh));
            else {
                TriangleMesh all = object->volumes.front()->mesh();
                all.merge(mesh);
                object->clear_volumes();
                object->add_volume(std::move(all));
            }
        }
        CHECK(object->add_instance()->calc_print_volume_state(BuildVolume(BED, HEIGHT)) == ModelInstancePVS_Fully_Outside);
    }
}

TEST_CASE("A part right across a round or a cut bed is partly outside", "[BuildVolume]")
{
    const std::vector<Vec2d> round = round_bed(100.);
    REQUIRE(BuildVolume(round, HEIGHT).type() == BuildVolume_Type::Circle);
    CHECK(state_of(round, 0., 0., 0., { 300., 10., 5. }) == ModelInstancePVS_Partly_Outside);
    CHECK(state_of(round, 0., 0., 0., { 300., 300., 5. }) == ModelInstancePVS_Partly_Outside);
    // In the corner of the bounding box, off the round bed.
    CHECK(state_of(round, 85., 85., 0., { 60., 6., 5. }, -45.) == ModelInstancePVS_Fully_Outside);
    CHECK(state_of(round, 0., 0., 0., { 100., 100., 5. }) == ModelInstancePVS_Inside);

    const std::vector<Vec2d> cut{ { 0., 0. }, { 200., 0. }, { 200., 100. }, { 150., 150. }, { 0., 150. } };
    REQUIRE(BuildVolume(cut, HEIGHT).type() == BuildVolume_Type::Convex);
    CHECK(state_of(cut, 100., 75., 0., { 300., 10., 5. }) == ModelInstancePVS_Partly_Outside);
    // Along the cut corner, outside of it.
    CHECK(state_of(cut, 185., 135., 0., { 60., 6., 5. }, -45.) == ModelInstancePVS_Fully_Outside);
}

TEST_CASE("The objects a slice leaves out are named", "[BuildVolume]")
{
    // Two plates side by side.
    std::vector<Vec2d> second = BED;
    for (Vec2d &p : second)
        p.x() += 240.;
    const std::vector<BuildVolume> plates{ BuildVolume(BED, HEIGHT), BuildVolume(second, HEIGHT) };

    Model model;
    add_box(model, "first plate", 100., 75., 0., { 20., 20., 5. });
    add_box(model, "second plate", 340., 75., 0., { 20., 20., 5. });
    add_box(model, "over the edge", 200., 75., 0., { 20., 20., 5. });
    add_box(model, "off", 100., 400., 0., { 20., 20., 5. });
    add_box(model, "off, not to be printed", 100., 500., 0., { 20., 20., 5. })->printable = false;
    model.objects.front()->add_instance()->set_offset(Vec3d(100., 600., 0.));

    std::vector<std::string> names;
    for (const ModelInstance *instance : model.printable_instances_outside(plates))
        names.push_back(instance->get_object()->name);
    CHECK(names == std::vector<std::string>{ "first plate", "off" });
}
