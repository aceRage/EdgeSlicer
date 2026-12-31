#include "FinBakeJob.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Print.hpp"

#include <boost/format.hpp>
#include <boost/log/trivial.hpp>

namespace Slic3r { namespace GUI {

FinBakeJob::FinBakeJob(Plater *plater, const PrintObject *print_object, ObjectID model_object_id, const FinBakeOptions &options,
                       const std::string &object_name)
    : m_plater(plater), m_print_object(print_object), m_object_id(model_object_id), m_options(options), m_name(object_name)
{}

void FinBakeJob::process(Ctl &ctl)
{
    if (m_print_object == nullptr)
        return;
    ctl.update_status(0, _u8L("Baking the fins"));
    m_support_on = m_print_object->config().enable_support.value;
    try {
        m_result = bake_fins(*m_print_object, m_options);
    } catch (const std::exception &e) {
        // Clipper, the triangulation and the boolean can all throw on degenerate input; report it rather
        // than unwind.
        m_error = e.what();
        return;
    }
    if (ctl.was_canceled())
        return;
    ctl.update_status(100, _u8L("Fins baked."));
}

void FinBakeJob::finalize(bool canceled, std::exception_ptr &eptr)
{
    if (canceled || eptr)
        return;

    if (! m_error.empty()) {
        show_error(m_plater, from_u8((boost::format(_u8L("Could not bake the fins of \"%1%\": %2%")) % m_name % m_error).str()));
        return;
    }
    if (m_result.mesh.indices.empty()) {
        wxGetApp().notification_manager()->push_plater_warning_notification(
            (boost::format(_u8L("Could not bake the fins of \"%1%\": %2%.")) % m_name % _u8L(m_result.error)).str());
        return;
    }

    Model &model   = m_plater->model();
    int    obj_idx = -1;
    for (size_t i = 0; i < model.objects.size(); ++i)
        if (model.objects[i]->id() == m_object_id) {
            obj_idx = int(i);
            break;
        }
    if (obj_idx < 0) {
        wxGetApp().notification_manager()->push_plater_warning_notification(
            (boost::format(_u8L("\"%1%\" was removed while its fins were being baked; nothing was changed.")) % m_name).str());
        return;
    }
    ModelObject *source = model.objects[size_t(obj_idx)];

    // One snapshot for the new geometry and the switched-off live setting, so one Undo takes back both.
    Plater::TakeSnapshot snapshot(m_plater, _u8L("Bake fins"));
    ModelObject *target = apply_fin_bake(model, *source, m_result, m_options);
    if (target == nullptr)
        return;

    ObjectList    *obj_list = wxGetApp().obj_list();
    PartPlateList &plates   = m_plater->get_partplate_list();
    if (m_options.placement == FinBakePlacement::SeparateObject) {
        // Built by hand rather than through load_mesh_object, which would recentre the mesh and drop it
        // into an empty spot of the plate: the fins belong exactly where they were planned (as in
        // StabilizerBakeJob). The mesh's Z is the printed Z, so no ensure_on_bed() either.
        const size_t new_idx = model.objects.size() - 1;
        model.InitializeAssemblyPositions({ target });
        Slic3r::save_object_mesh(*target);
        obj_list->paste_objects_into_list({ new_idx });
        for (size_t i = 0; i < target->instances.size(); ++i)
            plates.notify_instance_update(int(new_idx), int(i));
    } else {
        Slic3r::save_object_mesh(*source);
        obj_list->add_volumes_to_object_in_list(size_t(obj_idx));
        obj_list->changed_object(obj_idx);
        obj_list->notify_instance_updated(obj_idx);
        obj_list->update_info_items(size_t(obj_idx));
    }
    // The live setting went Off on the source.
    obj_list->refresh_object_settings(obj_idx);
    m_plater->changed_object(obj_idx);
    if (PartPlate *plate = plates.get_curr_plate())
        plate->update_slice_result_valid_state(false);

    const bool  brim_only = m_result.brim_fins_on && ! m_result.fins_on && ! m_result.walls_on;
    std::string summary = brim_only ?
        (boost::format(_u8L("Baked %1% brim fins with %2% web beads of \"%3%\" into %4% triangles.")) % m_result.brim_report.fins_standing
         % m_result.brim_webs % m_name % m_result.mesh_report.triangles).str() :
        m_result.walls_on ?
        (boost::format(_u8L("Baked %1% fins and %2% fin walls with %3% tines of \"%4%\" into %5% triangles.")) % m_result.plan.fins.size()
         % m_result.walls.size() % m_result.tines % m_name % m_result.mesh_report.triangles).str() :
        (boost::format(_u8L("Baked %1% fins with %2% tines of \"%3%\" into %4% triangles.")) % m_result.plan.fins.size()
         % m_result.tines % m_name % m_result.mesh_report.triangles).str();
    if (m_options.placement == FinBakePlacement::SeparateObject) {
        summary += " " + (boost::format(_u8L("They are the object \"%1%\": its tines only catch the part, and it does not follow moves "
                                             "of the part or arrange, so bake again after moving the part.")) % target->name).str();
        if (target->instances.size() < source->instances.size())
            summary += " " + _u8L("Copies of the part with another rotation or scale got no fins; bake those separately.");
    } else
        summary += " " + (brim_only ? _u8L("They are a part of the object, so their webs fuse into it, and they are saved and exported with it.") :
                                      _u8L("They are a part of the object, so their tines fuse into it."));
    if (m_result.brim_fins_on && ! brim_only)
        summary += " " + (boost::format(_u8L("Its %1% brim fins are in them too.")) % m_result.brim_report.fins_standing).str();
    if (brim_only)
        summary += " " + _u8L("The object's live brim fins are now off.");
    else if (m_result.brim_fins_on)
        summary += " " + _u8L("The object's live fins, fin walls and brim fins are now off.");
    else if (m_result.walls_on) {
        summary += " " + _u8L("The object's live fins and fin walls are now off.");
        // The walls held the overhang from support; baked, they are geometry and support sees the overhang again.
        if (m_support_on)
            summary += " " + _u8L("Support is on for this object, so it will now also support the overhangs the baked walls hold: "
                                  "turn it off for the object.");
    } else
        summary += " " + _u8L("The object's live fins are now off.");
    if (m_options.brim_ears_off && m_result.brim_fins_on && is_brim_ears_type(m_result.brim_type))
        summary += " " + _u8L("Its brim ears are off, so no ears are placed round the baked fins.");
    if (m_result.brim_report.fins_dropped > 0)
        summary += " " + (boost::format(_u8L("%1% brim fin(s) were left out (support blockers, or no room beside the part).")) % m_result.brim_report.fins_dropped).str();
    if ((m_result.fins_on || m_result.walls_on) && m_result.gap > m_result.sliced_gap + EPSILON)
        summary += " " + (boost::format(_u8L("The fin walls keep a %1% mm gap from the part (the slice used %2% mm).")) % m_result.gap
                          % m_result.sliced_gap).str();
    if (! m_result.report.unreachable.empty())
        summary += " " + (boost::format(_u8L("%1% painted fin spot(s) could not be reached.")) % m_result.report.unreachable.size()).str();
    if (m_result.report.blocked > 0)
        summary += " " + (boost::format(_u8L("%1% fin(s) were left out by support blockers.")) % m_result.report.blocked).str();
    if (m_result.wall_report.blocked > 0)
        summary += " " + (boost::format(_u8L("%1% fin wall(s) were left out by support blockers.")) % m_result.wall_report.blocked).str();
    if (! m_result.wall_report.painted_unreachable.empty())
        summary += " " + (boost::format(_u8L("%1% fin spot(s) painted on a downward face could not be reached by a wall."))
                          % m_result.wall_report.painted_unreachable.size()).str();
    if (! m_result.mesh_report.unioned)
        summary += " " + _u8L("The pieces could not be merged into one solid; they are kept as overlapping solids, which slicers merge.");
    wxGetApp().notification_manager()->push_notification(summary);
}

}} // namespace Slic3r::GUI
