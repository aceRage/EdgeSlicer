// Orca #17617 (step A): adding a part keeps every instance in place, and the assembly view poses survive
// deleting a part and splitting an object. Model side only; the GUI callers (ObjectList, GLCanvas3D::do_scale)
// are not reachable without a wx app.

#include <catch2/catch.hpp>

#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <vector>

using namespace Slic3r;

namespace {

ModelInstance *add_instance(ModelObject &object, const Vec3d &offset, const Vec3d &rotation, const Vec3d &scale)
{
    Geometry::Transformation t;
    t.set_offset(offset);
    t.set_rotation(rotation);
    t.set_scaling_factor(scale);
    ModelInstance *instance = object.add_instance();
    instance->set_transformation(t);
    return instance;
}

void set_assembly_pose(ModelInstance &instance, const Vec3d &offset, const Vec3d &rotation, const Vec3d &scale)
{
    Geometry::Transformation t;
    t.set_offset(offset);
    t.set_rotation(rotation);
    t.set_scaling_factor(scale);
    instance.set_assemble_transformation(t);
}

// Where a volume of an instance is, on the plate or in the assembly view.
BoundingBoxf3 plate_box(const ModelObject &object, size_t instance_idx, size_t volume_idx)
{
    const ModelVolume &volume = *object.volumes[volume_idx];
    return volume.mesh().transformed_bounding_box(object.instances[instance_idx]->get_matrix() * volume.get_matrix());
}

BoundingBoxf3 assembly_box(const ModelObject &object, size_t instance_idx, size_t volume_idx)
{
    const ModelVolume &volume = *object.volumes[volume_idx];
    return volume.mesh().transformed_bounding_box(object.instances[instance_idx]->get_assemble_transformation().get_matrix() *
                                                  volume.get_matrix());
}

bool same_box(const BoundingBoxf3 &a, const BoundingBoxf3 &b, double eps = 1e-4)
{
    return (a.min - b.min).cwiseAbs().maxCoeff() < eps && (a.max - b.max).cwiseAbs().maxCoeff() < eps;
}

struct Poses
{
    // [instance][volume]
    std::vector<std::vector<BoundingBoxf3>> plate;
    std::vector<std::vector<BoundingBoxf3>> assembly;
    std::vector<bool>                       initialized;
};

Poses poses_of(const ModelObject &object)
{
    Poses poses;
    for (size_t i = 0; i < object.instances.size(); ++i) {
        poses.plate.emplace_back();
        poses.assembly.emplace_back();
        poses.initialized.push_back(object.instances[i]->is_assemble_initialized());
        for (size_t v = 0; v < object.volumes.size(); ++v) {
            poses.plate.back().push_back(plate_box(object, i, v));
            poses.assembly.back().push_back(assembly_box(object, i, v));
        }
    }
    return poses;
}

void check_unchanged(const Poses &before, const ModelObject &object, const Vec3d &plate_shift = Vec3d::Zero())
{
    REQUIRE(before.plate.size() == object.instances.size());
    for (size_t i = 0; i < object.instances.size(); ++i) {
        INFO("instance " << i);
        CHECK(object.instances[i]->is_assemble_initialized() == before.initialized[i]);
        for (size_t v = 0; v < object.volumes.size(); ++v) {
            INFO("volume " << v);
            BoundingBoxf3 expected = before.plate[i][v];
            expected.translate(plate_shift);
            CHECK(same_box(plate_box(object, i, v), expected));
            if (before.initialized[i])
                CHECK(same_box(assembly_box(object, i, v), before.assembly[i][v]));
        }
    }
}

// A 10 mm cube part and a second, turned part beside it; three instances, the first two with assembly poses of
// their own, the third without one.
ModelObject *add_object_with_instances(Model &model, bool auto_drop)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(10., 10., 10.));
    object->auto_drop = auto_drop;

    add_instance(*object, Vec3d(50., 50., 0.), Vec3d(0., 0., 0.5), Vec3d(1.5, 1.5, 1.5));
    add_instance(*object, Vec3d(120., 40., 0.), Vec3d(0., 0., 0.5 * PI), Vec3d(1., 1., 1.));
    add_instance(*object, Vec3d(80., 120., 0.), Vec3d(0., 0., -0.3), Vec3d(1., 2., 1.));
    set_assembly_pose(*object->instances[0], Vec3d(-40., 10., 5.), Vec3d(0., 0., 0.2), Vec3d(1.5, 1.5, 1.5));
    set_assembly_pose(*object->instances[1], Vec3d(30., -20., 0.), Vec3d(0.4, 0., 0.), Vec3d(1., 1., 1.));
    return object;
}

// Adds a part the way ObjectList::load_generic_subobject() does: in the frame of the selected instance (here the
// first one), beside its bounding box.
ModelVolume *add_part_beside_first_instance(ModelObject &object)
{
    const BoundingBoxf3 instance_bb = object.instance_bounding_box(0);
    ModelVolume        *volume      = object.add_volume(make_cube(5., 5., 5.));
    const Transform3d   inverse     = object.instances[0]->get_transformation().get_matrix_no_offset().inverse();
    volume->set_transformation(inverse);
    const BoundingBoxf3 mesh_bb = volume->mesh().bounding_box();
    const Vec3d offset = Vec3d(instance_bb.max.x(), instance_bb.min.y(), instance_bb.min.z()) + 0.5 * mesh_bb.size() -
                         object.instances[0]->get_offset();
    volume->set_offset(inverse * offset);
    object.invalidate_bounding_box();
    return volume;
}

} // namespace

TEST_CASE("Adding a part keeps every instance in place, on the plate and in the assembly view", "[Model][AssemblyPose]")
{
    SECTION("Auto-Drop on, resting on the bed")
    {
        Model        model;
        ModelObject *object = add_object_with_instances(model, true);
        object->ensure_on_bed();
        add_part_beside_first_instance(*object);
        const Poses before = poses_of(*object);

        object->bake_instance_transformation_into_volumes();

        check_unchanged(before, *object);
        // The first instance's rotation and scale went into the volumes: exactly identity, offset kept.
        const Geometry::Transformation &first = object->instances[0]->get_transformation();
        CHECK(first.get_matrix_no_offset().isApprox(Transform3d::Identity()));
        CHECK(first.get_matrix_no_offset().matrix() == Transform3d::Identity().matrix());
        CHECK(first.get_offset().isApprox(Vec3d(50., 50., object->instances[0]->get_offset().z())));
        CHECK(std::abs(object->instance_bounding_box(0).min.z()) < 1e-4);
        CHECK_FALSE(object->instances[2]->is_assemble_initialized());
    }
    SECTION("Auto-Drop off, floating: nothing drops")
    {
        Model        model;
        ModelObject *object = add_object_with_instances(model, false);
        object->translate_instances(Vec3d(0., 0., 15.));
        // Tilt the first instance, so that the volumes get a rotation that is not about Z.
        Geometry::Transformation tilted = object->instances[0]->get_transformation();
        tilted.set_rotation(Vec3d(0.3, 0.2, 0.5));
        object->instances[0]->set_transformation(tilted);
        object->invalidate_bounding_box();
        add_part_beside_first_instance(*object);
        const Poses before = poses_of(*object);

        object->bake_instance_transformation_into_volumes();

        check_unchanged(before, *object);
        CHECK(object->instance_bounding_box(1).min.z() > 5.);
    }
    SECTION("Auto-Drop on, floating: every instance drops by the same height, as before the port")
    {
        Model        model;
        ModelObject *object = add_object_with_instances(model, true);
        object->ensure_on_bed();
        object->translate_instances(Vec3d(0., 0., 15.));
        add_part_beside_first_instance(*object);
        const Poses  before = poses_of(*object);
        const double drop   = -object->instance_bounding_box(0).min.z();

        object->bake_instance_transformation_into_volumes();

        check_unchanged(before, *object, Vec3d(0., 0., drop));
        CHECK(std::abs(object->instance_bounding_box(0).min.z()) < 1e-4);
    }
    SECTION("Without the assembly update the assembly poses are left alone")
    {
        Model        model;
        ModelObject *object = add_object_with_instances(model, true);
        object->ensure_on_bed();
        const Transform3d assembly0 = object->instances[0]->get_assemble_transformation().get_matrix();

        object->bake_instance_transformation_into_volumes(false);

        CHECK(object->instances[0]->get_assemble_transformation().get_matrix().isApprox(assembly0));
        CHECK_FALSE(object->instances[2]->is_assemble_initialized());
    }
}

TEST_CASE("Deleting a part keeps the last part in place in the assembly view", "[Model][AssemblyPose]")
{
    Model        model;
    ModelObject *object = add_object_with_instances(model, true);
    // A second part, turned and moved, which is the one left.
    ModelVolume *second = object->add_volume(make_cube(6., 8., 4.));
    Geometry::Transformation part;
    part.set_offset(Vec3d(12., 3., 2.));
    part.set_rotation(Vec3d(0., 0.7, 0.3));
    part.set_scaling_factor(Vec3d(1., 1.2, 0.8));
    second->set_transformation(part);
    object->invalidate_bounding_box();

    Poses before = poses_of(*object);
    object->delete_volume(0);
    REQUIRE(object->volumes.size() == 1);
    // The part's transform went into the instances.
    CHECK(object->volumes.front()->get_matrix().isApprox(Transform3d::Identity()));
    for (std::vector<BoundingBoxf3> *boxes : { &before.plate[0], &before.plate[1], &before.plate[2] })
        boxes->erase(boxes->begin());
    for (std::vector<BoundingBoxf3> *boxes : { &before.assembly[0], &before.assembly[1], &before.assembly[2] })
        boxes->erase(boxes->begin());
    check_unchanged(before, *object);
}

TEST_CASE("Splitting a scaled object keeps each part in place in the assembly view", "[Model][AssemblyPose]")
{
    // Orca #17617 test, Catch2 v2; Edge's split() has no remap_paint argument.
    Model model;
    ModelObject *object = model.add_object();
    ModelInstance *instance = object->add_instance();
    instance->set_scaling_factor(Vec3d::Constant(2.));
    Geometry::Transformation assembly = instance->get_transformation();
    assembly.set_rotation(Z, 0.5 * PI);
    assembly.set_offset(Vec3d(40., 30., 10.));
    instance->set_assemble_transformation(assembly);

    std::vector<Transform3d> expected;
    for (double x : {0., 20.}) {
        ModelVolume *volume = object->add_volume(make_cube(10., 10., 10.));
        volume->set_offset(Vec3d(x, 0., 0.));
        expected.push_back(assembly.get_matrix() * volume->get_matrix());
    }

    ModelObjectPtrs parts;
    object->split(&parts);
    REQUIRE(parts.size() == expected.size());
    for (size_t i = 0; i < parts.size(); ++i) {
        const ModelObject &part = *parts[i];
        const Transform3d actual = part.instances.front()->get_assemble_transformation().get_matrix() * part.volumes.front()->get_matrix();
        CHECK(actual.isApprox(expected[i]));
    }
}

TEST_CASE("Splitting keeps every piece of every instance in place, on the plate and in the assembly view", "[Model][AssemblyPose]")
{
    for (const bool multi_part : { false, true }) {
        DYNAMIC_SECTION((multi_part ? "two parts" : "one part of two shells"))
        {
            Model        model;
            ModelObject *object = model.add_object();
            object->name        = "pair";
            TriangleMesh first  = make_cube(10., 10., 10.);
            TriangleMesh second = make_cube(10., 10., 10.);
            second.translate(25.f, 5.f, 0.f);
            if (multi_part) {
                object->add_volume(std::move(first));
                object->add_volume(std::move(second));
            } else {
                first.merge(second);
                object->add_volume(std::move(first));
            }
            add_instance(*object, Vec3d(50., 50., 0.), Vec3d(0., 0., 0.5), Vec3d(1.5, 1.5, 1.5));
            add_instance(*object, Vec3d(150., 40., 0.), Vec3d(0., 0., 0.5 * PI), Vec3d(1., 2., 1.));
            set_assembly_pose(*object->instances[0], Vec3d(-40., 10., 5.), Vec3d(0., 0., 0.2), Vec3d(1.5, 1.5, 1.5));
            set_assembly_pose(*object->instances[1], Vec3d(30., -20., 0.), Vec3d(0.4, 0., 0.), Vec3d(1., 2., 1.));
            object->ensure_on_bed();

            // The whole object's boxes per instance; the pieces must fill them exactly.
            std::vector<BoundingBoxf3> plate_before, assembly_before;
            for (size_t i = 0; i < object->instances.size(); ++i) {
                BoundingBoxf3 plate, assembly;
                for (size_t v = 0; v < object->volumes.size(); ++v) {
                    plate.merge(plate_box(*object, i, v));
                    assembly.merge(assembly_box(*object, i, v));
                }
                plate_before.push_back(plate);
                assembly_before.push_back(assembly);
            }

            ModelObjectPtrs pieces;
            object->split(&pieces);
            REQUIRE(pieces.size() == 2);
            for (size_t i = 0; i < 2; ++i) {
                INFO("instance " << i);
                BoundingBoxf3 plate, assembly;
                for (const ModelObject *piece : pieces) {
                    REQUIRE(piece->instances.size() == 2);
                    REQUIRE(piece->volumes.size() == 1);
                    CHECK(piece->instances[i]->is_assemble_initialized());
                    plate.merge(plate_box(*piece, i, 0));
                    assembly.merge(assembly_box(*piece, i, 0));
                }
                CHECK(same_box(plate, plate_before[i]));
                CHECK(same_box(assembly, assembly_before[i]));
            }
        }
    }
}
