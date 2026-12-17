#include <catch2/catch.hpp>

#include "slic3r/GUI/SelectionLocalDisplacement.hpp"

using namespace Slic3r;
using Slic3r::GUI::instance_local_displacement;

// OrcaSlicer #17550: Selection::move_to_center() (Center, Drop to Bed, Center Plate) moved a part of a skewed
// instance (rotated, then scaled along a world axis) by the wrong amount, because it inverted
// rotation * scale * mirror instead of the instance matrix. Drop to Bed goes through the same function with a
// straight-down displacement, so it is covered here too.

namespace {

// A skewed instance: rotate 30 degrees about Z, then scale Y by 2 in world space.
Geometry::Transformation skewed_instance()
{
    Geometry::Transformation t;
    Transform3d m = Transform3d::Identity();
    m.scale(Vec3d(1., 2., 1.));
    m = m * Geometry::rotation_transform(Vec3d(0., 0., PI / 6.));
    m.translation() = Vec3d(10., 20., 5.);
    t.set_matrix(m);
    return t;
}

// What a part's volume offset change does to its world position: the instance matrix maps it.
Vec3d world_shift(const Geometry::Transformation& instance, const Vec3d& local)
{
    return instance.get_matrix_no_offset() * local;
}

} // namespace

TEST_CASE("A part of a skewed instance moves by the requested world displacement", "[SelectionLocalDisplacement]")
{
    const Geometry::Transformation instance = skewed_instance();
    const Vec3d                    wanted(12.5, -7.25, 0.);

    const Vec3d local = instance_local_displacement(instance, wanted);

    CHECK(world_shift(instance, local).isApprox(wanted, 1e-9));
}

TEST_CASE("Drop to Bed on a skewed instance moves straight down", "[SelectionLocalDisplacement]")
{
    const Geometry::Transformation instance = skewed_instance();
    const Vec3d                    down(0., 0., -3.5);

    const Vec3d local = instance_local_displacement(instance, down);

    const Vec3d shift = world_shift(instance, local);
    CHECK(shift.x() == Approx(0.).margin(1e-9));
    CHECK(shift.y() == Approx(0.).margin(1e-9));
    CHECK(shift.z() == Approx(-3.5));
}

TEST_CASE("The rotation * scale * mirror formula missed a skewed instance", "[SelectionLocalDisplacement]")
{
    const Geometry::Transformation instance = skewed_instance();
    const Vec3d                    wanted(12.5, -7.25, 0.);

    const Vec3d old_local = (instance.get_rotation_matrix() * instance.get_scaling_factor_matrix() * instance.get_mirror_matrix()).inverse() * wanted;

    CHECK_FALSE(world_shift(instance, old_local).isApprox(wanted, 1e-6));
}

TEST_CASE("A plain rotated and scaled instance is unchanged by the fix", "[SelectionLocalDisplacement]")
{
    Geometry::Transformation instance;
    instance.set_rotation(Vec3d(0., 0., PI / 3.));
    instance.set_scaling_factor(Vec3d(2., 2., 2.));
    instance.set_mirror(Vec3d(-1., 1., 1.));
    const Vec3d wanted(4., 9., -2.);

    const Vec3d old_local = (instance.get_rotation_matrix() * instance.get_scaling_factor_matrix() * instance.get_mirror_matrix()).inverse() * wanted;
    const Vec3d new_local = instance_local_displacement(instance, wanted);

    CHECK(new_local.isApprox(old_local, 1e-9));
    CHECK(world_shift(instance, new_local).isApprox(wanted, 1e-9));
}
