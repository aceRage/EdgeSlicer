#pragma once

#include "libslic3r/Model.hpp"
#include "slic3r/GUI/SelectedSingleInstance.hpp"

namespace Slic3r {
namespace GUI {

// Bounding-box radius ObjectClipper stores for the clipping plane, given the gizmo's
// model object and SelectionInfo::get_active_instance().
//
// get_active_instance() is -1 whenever the selection does not resolve to exactly one
// instance. That happens for one gizmo-data update when the object-list row of a
// multi-instance object is clicked while a paint, cut, brim-ears or mesh-boolean tool
// is still open: GLCanvas3D::update_gizmos_on_off_state() updates the gizmo first and
// only then closes the tool. ObjectClipper::on_update used to pass that -1 to
// ModelObject::instance_bounding_box, which indexes instances[-1] (OrcaSlicer #18545).
// Keep previous_radius in that case; the tool is closed right after, as before.
inline double gizmo_clipper_bb_radius(const ModelObject *mo, int active_inst, double previous_radius)
{
    if (mo == nullptr)
        return previous_radius;
    const ModelInstance *inst = selected_single_instance(mo->instances, active_inst);
    if (inst == nullptr)
        return previous_radius;
    return mo->instance_bounding_box(*inst).radius();
}

} // namespace GUI
} // namespace Slic3r
