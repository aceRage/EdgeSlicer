#include <catch2/catch.hpp>

#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "slic3r/GUI/GizmoClipperRadius.hpp"

using namespace Slic3r;
using namespace Slic3r::GUI;
using Catch::Matchers::WithinAbs;

// OrcaSlicer #18545: ObjectClipper::on_update took the bounding box of the active
// instance with no check. Selection::get_instance_idx() is -1 while several instances
// of one object are selected, which is the state for one gizmo-data update when that
// object's row is clicked with a paint or cut tool open. The helper is header-only so
// the radius rule can be tested without constructing a GUI canvas.

namespace {

// 20 mm cube centred on the object origin so instance offsets are the box centres.
ModelObject *add_cube(Model &model)
{
    ModelObject *mo = model.add_object();
    TriangleMesh cube(its_make_cube(20., 20., 20.));
    cube.translate(-10.f, -10.f, -10.f);
    mo->add_volume(std::move(cube));
    mo->add_instance();
    return mo;
}

// Same offset ObjectClipper::set_position_by_ratio writes for a clipping plane.
double clipping_plane_offset(const Vec3d &normal, const Vec3d &center, double radius, double pos)
{
    const float dist = float(normal.dot(center));
    return dist - (-radius) - pos * 2 * radius;
}

} // namespace

TEST_CASE("Selecting a multi-instance object keeps the clipper radius", "[GizmoClipper]")
{
    Model model;
    ModelObject *mo = add_cube(model);
    mo->instances[0]->set_offset(Vec3d(0., 0., 10.));
    mo->add_instance();
    mo->instances[1]->set_offset(Vec3d(40., 0., 10.));

    const double previous = 7.25;
    // -1 is what Selection::get_instance_idx() returns for a multi-instance selection.
    REQUIRE_NOTHROW(gizmo_clipper_bb_radius(mo, -1, previous));
    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, -1, previous), WithinAbs(previous, 1e-12));
    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, -2, previous), WithinAbs(previous, 1e-12));
    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, 2, previous), WithinAbs(previous, 1e-12));
    REQUIRE_THAT(gizmo_clipper_bb_radius(nullptr, 0, previous), WithinAbs(previous, 1e-12));
}

TEST_CASE("A single-instance selection sets the clipper radius from that instance", "[GizmoClipper]")
{
    Model model;
    ModelObject *mo = add_cube(model);
    mo->instances[0]->set_offset(Vec3d(5., 6., 10.));

    const double expected = mo->instance_bounding_box(size_t(0)).radius();
    REQUIRE(expected > 0.);
    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, 0, 0.), WithinAbs(expected, 1e-9));
}

TEST_CASE("The single-instance clipping plane still spans that instance", "[GizmoClipper]")
{
    Model model;
    ModelObject *mo = add_cube(model);
    mo->instances[0]->set_offset(Vec3d(5., 6., 10.));

    const double radius = gizmo_clipper_bb_radius(mo, 0, 0.);
    const Vec3d  center = mo->instances[0]->get_offset();
    const Vec3d  normal(0., 0., 1.);
    const double dist   = normal.dot(center);

    // Ratio 0 and 1 sit on the two ends of the instance; 0.5 is the mid-plane through the centre.
    REQUIRE_THAT(clipping_plane_offset(normal, center, radius, 0.), WithinAbs(dist + radius, 1e-6));
    REQUIRE_THAT(clipping_plane_offset(normal, center, radius, 1.), WithinAbs(dist - radius, 1e-6));
    REQUIRE_THAT(clipping_plane_offset(normal, center, radius, 0.5), WithinAbs(dist, 1e-6));
}

TEST_CASE("One instance of a multi-instance object still drives the clipping plane", "[GizmoClipper]")
{
    Model model;
    ModelObject *mo = add_cube(model);
    mo->instances[0]->set_offset(Vec3d(0., 0., 10.));
    mo->add_instance();
    mo->instances[1]->set_offset(Vec3d(40., 0., 10.));
    mo->instances[1]->set_scaling_factor(Vec3d(2., 2., 2.));

    const double radius0 = mo->instance_bounding_box(size_t(0)).radius();
    const double radius1 = mo->instance_bounding_box(size_t(1)).radius();
    REQUIRE(radius1 > radius0);

    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, 0, 0.), WithinAbs(radius0, 1e-9));
    REQUIRE_THAT(gizmo_clipper_bb_radius(mo, 1, 0.), WithinAbs(radius1, 1e-9));

    const Vec3d  center = mo->instances[1]->get_offset();
    const Vec3d  normal(0., 0., 1.);
    const double dist   = normal.dot(center);
    REQUIRE_THAT(clipping_plane_offset(normal, center, radius1, 0.5), WithinAbs(dist, 1e-6));
}
