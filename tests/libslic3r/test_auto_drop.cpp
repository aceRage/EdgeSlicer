// Per-object Auto-Drop (Orca #11801 / #15465; tests/design_per_object_auto_drop.md): the flag on
// ModelObject, ensure_on_bed() honouring it, and the shared rules in libslic3r/AutoDrop.hpp that the
// GUI's canvas passes, split, merge and project loading use.

#include <catch2/catch.hpp>

#include "libslic3r/AutoDrop.hpp"
#include "libslic3r/LayOnFace.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <optional>
#include <vector>

using namespace Slic3r;
using Catch::Matchers::WithinAbs;

namespace {

// A 10 mm cube whose instance puts its lowest point at `z`.
ModelObject *add_cube(Model &model, double z, bool auto_drop = true)
{
    ModelObject *object = model.add_object();
    object->name        = "cube";
    object->add_volume(make_cube(10., 10., 10.));
    object->add_instance()->set_offset(Vec3d(0., 0., z));
    object->auto_drop = auto_drop;
    return object;
}

double min_z(const ModelObject &object, size_t instance_idx = 0) { return object.instance_bounding_box(instance_idx).min.z(); }

} // namespace

TEST_CASE("Auto-Drop: ensure_on_bed keeps the Z of an object with the flag off, the forced form drops it", "[AutoDrop]")
{
    Model model;
    SECTION("flag on: dropped")
    {
        ModelObject *object = add_cube(model, 5.);
        object->ensure_on_bed();
        CHECK_THAT(min_z(*object), WithinAbs(0., 1e-6));
    }
    SECTION("flag off: kept")
    {
        ModelObject *object = add_cube(model, 5., false);
        object->ensure_on_bed();
        CHECK_THAT(min_z(*object), WithinAbs(5., 1e-6));
        object->ensure_on_bed(true);
        CHECK_THAT(min_z(*object), WithinAbs(5., 1e-6));
    }
    SECTION("flag off, forced: dropped once, the flag stays off (D10)")
    {
        ModelObject *object = add_cube(model, 5., false);
        object->ensure_on_bed(false, true);
        CHECK_THAT(min_z(*object), WithinAbs(0., 1e-6));
        CHECK_FALSE(object->auto_drop);
    }
    SECTION("flag off, under the bed: kept sinking")
    {
        ModelObject *object = add_cube(model, -3., false);
        object->ensure_on_bed(true);
        CHECK_THAT(min_z(*object), WithinAbs(-3., 1e-6));
    }
}

TEST_CASE("Auto-Drop: the flag survives copies", "[AutoDrop]")
{
    Model model;
    ModelObject *object = add_cube(model, 5., false);

    // Clone, copy/paste and fill bed go through add_object(const ModelObject&) / assign_copy.
    ModelObject *copy = model.add_object(*object);
    CHECK_FALSE(copy->auto_drop);
    CHECK_THAT(min_z(*copy), WithinAbs(5., 1e-6));

    Model model_copy(model);
    REQUIRE(model_copy.objects.size() == 2);
    CHECK_FALSE(model_copy.objects[0]->auto_drop);
    CHECK_FALSE(model_copy.objects[1]->auto_drop);

    // Cut clones the object through new_clone().
    ModelObject *cut = nullptr;
    object->clone_for_cut(&cut);
    REQUIRE(cut != nullptr);
    CHECK_FALSE(cut->auto_drop);
    model.objects.push_back(cut); // the model frees it (ModelObject's destructor is private)

    // A new object is born with the flag on.
    CHECK(model.add_object()->auto_drop);
}

TEST_CASE("Auto-Drop: auto_drop_shift, the rule of the canvas passes", "[AutoDrop]")
{
    Model model;
    SECTION("on the bed: no shift")
    {
        CHECK(auto_drop_shift(*add_cube(model, 0.), 0) == 0.);
    }
    SECTION("floating, flag on: down to the bed")
    {
        CHECK_THAT(auto_drop_shift(*add_cube(model, 5.), 0), WithinAbs(-5., 1e-6));
    }
    SECTION("floating, flag off: kept")
    {
        CHECK(auto_drop_shift(*add_cube(model, 5., false), 0) == 0.);
    }
    SECTION("floating, flag off, forced (lay on face): down to the bed")
    {
        AutoDropRule rule;
        rule.force = true;
        CHECK_THAT(auto_drop_shift(*add_cube(model, 5., false), 0, rule), WithinAbs(-5., 1e-6));
    }
    SECTION("sinking stays sinking after a move")
    {
        CHECK(auto_drop_shift(*add_cube(model, -3.), 0) == 0.);
    }
    SECTION("sinking after a rotate of an instance that rested: brought back up")
    {
        AutoDropRule rule;
        rule.min_z_before = 0.;
        CHECK_THAT(auto_drop_shift(*add_cube(model, -3.), 0, rule), WithinAbs(3., 1e-6));
    }
    SECTION("sinking before and after a rotate: stays")
    {
        AutoDropRule rule;
        rule.min_z_before = -2.;
        CHECK(auto_drop_shift(*add_cube(model, -3.), 0, rule) == 0.);
    }
    SECTION("SLA: never sinking")
    {
        AutoDropRule rule;
        rule.sla = true;
        CHECK_THAT(auto_drop_shift(*add_cube(model, -3.), 0, rule), WithinAbs(3., 1e-6));
    }
    SECTION("second instance measured on its own")
    {
        ModelObject *object = add_cube(model, 0.);
        object->add_instance()->set_offset(Vec3d(30., 0., 7.));
        CHECK(auto_drop_shift(*object, 0) == 0.);
        CHECK_THAT(auto_drop_shift(*object, 1), WithinAbs(-7., 1e-6));
        CHECK(auto_drop_shift(*object, 2) == 0.);
        object->auto_drop = false;
        CHECK(auto_drop_shift(*object, 1) == 0.);
    }
}

TEST_CASE("Auto-Drop: lay on face drops an object with the flag off and keeps the flag (D10)", "[AutoDrop]")
{
    Model model;
    ModelObject *object = add_cube(model, 5., false);
    lay_on_face(*object, 0, Vec3d(1., 0., 0.));
    CHECK_THAT(min_z(*object), WithinAbs(0., 1e-6));
    CHECK_FALSE(object->auto_drop);
}

TEST_CASE("Auto-Drop: split pieces inherit the parent's flag (D12)", "[AutoDrop]")
{
    // Two cubes in one part, the second 20 mm higher: split() makes two objects.
    auto make_parent = [](Model &model, bool auto_drop) {
        TriangleMesh mesh = make_cube(10., 10., 10.);
        TriangleMesh upper = make_cube(10., 10., 10.);
        upper.translate(30.f, 0.f, 20.f);
        mesh.merge(upper);
        ModelObject *parent = model.add_object();
        parent->name        = "pair";
        parent->add_volume(std::move(mesh));
        parent->add_instance();
        parent->auto_drop = auto_drop;
        parent->ensure_on_bed();
        return parent;
    };

    for (const bool parent_flag : { true, false }) {
        DYNAMIC_SECTION("parent Auto-Drop " << parent_flag)
        {
            Model           model;
            ModelObject    *parent = make_parent(model, parent_flag);
            ModelObjectPtrs pieces;
            parent->split(&pieces);
            REQUIRE(pieces.size() == 2);
            for (const ModelObject *piece : pieces)
                CHECK(piece->auto_drop == parent_flag);
            // The upper piece floats, so a parent with the flag on asks once; one with it off does not ask.
            CHECK((auto_drop_floats(*pieces[0]) || auto_drop_floats(*pieces[1])));
            CHECK(split_needs_auto_drop_question(*parent, pieces) == parent_flag);
        }
    }

    SECTION("no floating piece: no question")
    {
        Model        model;
        ModelObject *parent = model.add_object();
        TriangleMesh mesh   = make_cube(10., 10., 10.);
        TriangleMesh beside = make_cube(10., 10., 10.);
        beside.translate(30.f, 0.f, 0.f);
        mesh.merge(beside);
        parent->add_volume(std::move(mesh));
        parent->add_instance();
        ModelObjectPtrs pieces;
        parent->split(&pieces);
        REQUIRE(pieces.size() == 2);
        CHECK_FALSE(split_needs_auto_drop_question(*parent, pieces));
    }
}

TEST_CASE("Auto-Drop: a move the drop takes back is no change", "[AutoDrop]")
{
    Model model;
    // add_cube() puts the instance so that the cube's lowest point is at its z offset
    auto moved_by = [](const ModelObject &object, const Vec3d &by) {
        Transform3d t = object.instances.front()->get_matrix();
        t.translation() += by;
        return t;
    };
    SECTION("resting, moved up or down in z: dropped back")
    {
        const ModelObject *object = add_cube(model, 0.);
        CHECK(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(0., 0., 7.))));
        // pushed into the bed it stays sinking, so that one is a change
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(0., 0., -3.))));
        // not moved at all
        CHECK(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d::Zero())));
    }
    SECTION("moved in x or y as well: a change")
    {
        const ModelObject *object = add_cube(model, 0.);
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(1., 0., 7.))));
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(0., -1., 7.))));
    }
    SECTION("turned as well: a change")
    {
        const ModelObject *object = add_cube(model, 0.);
        Transform3d        t      = moved_by(*object, Vec3d(0., 0., 7.));
        t.rotate(Eigen::AngleAxisd(0.3, Vec3d::UnitZ()));
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, t));
    }
    SECTION("Auto-Drop off: the object keeps its new height")
    {
        const ModelObject *object = add_cube(model, 0., false);
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(0., 0., 7.))));
    }
    SECTION("floating before the move: the drop takes it to the bed, which is a change")
    {
        const ModelObject *object = add_cube(model, 5.);
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d(0., 0., 7.))));
        CHECK_FALSE(auto_drop_undoes_move(*object, 0, moved_by(*object, Vec3d::Zero())));
    }
}

TEST_CASE("Auto-Drop: a merged object has the flag off only when every source has it off (D13)", "[AutoDrop]")
{
    Model              model;
    const ModelObject *on   = add_cube(model, 0.);
    const ModelObject *off1 = add_cube(model, 5., false);
    const ModelObject *off2 = add_cube(model, 9., false);

    CHECK(merged_auto_drop({ on, off1 }));
    CHECK(merged_auto_drop({ off1, on, off2 }));
    CHECK_FALSE(merged_auto_drop({ off1, off2 }));
    CHECK_FALSE(merged_auto_drop({ off1 }));
    CHECK(merged_auto_drop({ on }));
    CHECK(merged_auto_drop({}));
}

TEST_CASE("Auto-Drop: the flag of an object read from a project (D8)", "[AutoDrop]")
{
    // A stored attribute always decides.
    CHECK(project_object_auto_drop(true, false, true, true));
    CHECK_FALSE(project_object_auto_drop(false, false, false, false));
    // Orca 2.4.x: off on a build item.
    CHECK_FALSE(project_object_auto_drop(std::nullopt, true, false, false));
    // Nothing stored: on, except a floating object opened with the import preference off.
    CHECK(project_object_auto_drop(std::nullopt, false, false, false));
    CHECK(project_object_auto_drop(std::nullopt, false, true, false));
    CHECK(project_object_auto_drop(std::nullopt, false, false, true));
    CHECK_FALSE(project_object_auto_drop(std::nullopt, false, true, true));
}
