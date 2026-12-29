#include "InsetPermanentJob.hpp"

#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/Gizmos/GLGizmosManager.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Plater.hpp"

#include "libslic3r/PresetBundle.hpp"

#include <boost/functional/hash.hpp>

#include <algorithm>
#include <memory>
#include <utility>

namespace Slic3r { namespace GUI {

namespace {

struct Stopped
{};

// Changes whenever something does that the pockets depend on.
std::vector<size_t> state_of(const ModelObject &object)
{
    const auto          changed = [](const ModelConfig &config) { return size_t(config.timestamp()); };
    std::vector<size_t> out{ changed(object.config) };
    const auto          add = [&out](const Transform3d &t) { out.push_back(boost::hash_range(t.data(), t.data() + 16)); };
    for (const ModelInstance *instance : object.instances)
        add(instance->get_matrix());
    for (const ModelVolume *volume : object.volumes) {
        add(volume->get_matrix());
        out.insert(out.end(), { volume->id().id, size_t(volume->mesh_ptr().get()), size_t(volume->type()), changed(volume->config),
                                size_t(volume->inset_facets.timestamp()), size_t(volume->supported_facets.timestamp()), size_t(volume->seam_facets.timestamp()),
                                size_t(volume->mmu_segmentation_facets.timestamp()), size_t(volume->fuzzy_skin_facets.timestamp()),
                                size_t(volume->open_top_facets.timestamp()) });
    }
    return out;
}

} // namespace

InsetPermanentJob::InsetPermanentJob(Plater &plater, const Request &request, ReportFn report)
    : m_plater(plater), m_config(wxGetApp().preset_bundle->full_config()), m_quiet(request.quiet), m_report(std::move(report))
{
    for (const ModelObject *object : plater.model().objects)
        if (std::find(request.objects.begin(), request.objects.end(), object->id()) != request.objects.end() && PaintedInset::can_make_permanent(*object)) {
            Item item;
            item.id    = object->id();
            item.name  = object->name;
            item.state = state_of(*object);
            item.copy  = m_model.add_object(*object);
            for (size_t part : request.parts)
                if (part < item.copy->volumes.size())
                    item.parts.push_back(item.copy->volumes[part]->id());
            m_items.push_back(std::move(item));
        }
}

void InsetPermanentJob::process(Ctl &ctl)
{
    const std::string text = _u8L("Making the insets permanent");
    ctl.update_status(0, text);
    try {
        for (size_t i = 0; i < m_items.size(); ++i) {
            PaintedInset::PermanentOptions options;
            options.parts           = m_items[i].parts;
            options.progress        = [&, i](int percent) { ctl.update_status(int((100 * i + percent) / m_items.size()), text); };
            options.throw_on_cancel = [&ctl]() {
                if (ctl.was_canceled())
                    throw Stopped();
            };
            m_items[i].result = PaintedInset::make_permanent(*m_items[i].copy, m_config, options);
        }
    } catch (const Stopped &) {
    }
}

std::vector<size_t> InsetPermanentJob::find() const
{
    const ModelObjectPtrs &objects = m_plater.model().objects;
    std::vector<size_t>    out;
    for (const Item &item : m_items) {
        const auto it = std::find_if(objects.begin(), objects.end(), [&item](const ModelObject *object) { return object->id() == item.id; });
        if (it == objects.end() || state_of(**it) != item.state)
            return {};
        out.push_back(size_t(it - objects.begin()));
    }
    return out;
}

InsetPermanentJob::Report InsetPermanentJob::apply()
{
    Report     report;
    const bool several = m_items.size() > 1;
    for (const Item &item : m_items) {
        const std::string name = several ? item.name + ": " : std::string();
        // All of them or none.
        if (!item.result.ok()) {
            report.error = name + item.result.error;
            return report;
        }
        report.made += item.result.made;
        for (const std::string &difference : item.result.differences)
            report.differences.push_back(name + difference);
        if (report.warning.empty() && !item.result.warning.empty())
            report.warning = name + item.result.warning;
    }
    const std::string changed = _u8L("The object was changed in the meantime. Nothing was made permanent.");
    if (find().empty()) {
        report.error = changed;
        return report;
    }
    // Projects are not switched while a job runs. If one is all the same, the question would stand over the wrong one.
    if (!m_plater.is_active_project()) {
        report.error = _u8L("Another project is open now. Nothing was made permanent.");
        return report;
    }
    if (!m_quiet) {
        wxString text = _L("The painted insets become part of the mesh, also in exported files. Their depth can no longer be changed.");
        if (!report.differences.empty())
            text += "\n";
        for (const std::string &difference : report.differences)
            text += "\n- " + from_u8(difference);
        MessageDialog dialog(&m_plater, text, _L("Make permanent"), wxOK | wxCANCEL);
        if (dialog.ShowModal() != wxID_OK)
            return report;
    }
    // A painting tool works on the mesh that goes away.
    m_plater.get_view3D_canvas3D()->get_gizmos_manager().reset_all_states();
    const std::vector<size_t> where = find();
    if (where.empty()) {
        report.error = changed;
        return report;
    }
    {
        Plater::TakeSnapshot snapshot(&m_plater, _u8L("Make insets permanent"));
        for (size_t i = 0; i < m_items.size(); ++i)
            PaintedInset::apply_permanent(*m_plater.model().objects[where[i]], m_items[i].result);
    }
    ObjectList *list = m_plater.sidebar().obj_list();
    for (size_t index : where) {
        m_plater.changed_mesh(int(index));
        list->update_item_error_icon(int(index), -1);
        list->update_info_items(index);
        list->refresh_object_settings(int(index));
    }
    report.done = true;
    if (!m_quiet && !report.warning.empty())
        // Not a plater warning: one the user closed would never show again.
        m_plater.get_notification_manager()->push_notification(NotificationType::CustomNotification, NotificationManager::NotificationLevel::WarningNotificationLevel,
                                                               report.warning + " " + _u8L("Undo brings the painted insets back."));
    return report;
}

void InsetPermanentJob::finalize(bool canceled, std::exception_ptr &eptr)
{
    Report report;
    if (canceled || eptr)
        report.error = canceled ? "canceled" : "failed";
    else {
        report = apply();
        if (!m_quiet && !report.error.empty())
            show_error(&m_plater, from_u8(report.error));
    }
    if (m_report)
        m_report(report);
}

bool make_insets_permanent(Plater &plater, const InsetPermanentJob::Request &request, InsetPermanentJob::ReportFn report)
{
    const ModelObjectPtrs &objects = plater.model().objects;
    if (std::none_of(objects.begin(), objects.end(), [&request](const ModelObject *object) {
            return std::find(request.objects.begin(), request.objects.end(), object->id()) != request.objects.end() && PaintedInset::can_make_permanent(*object);
        }))
        return false;
    Worker &worker = plater.get_ui_job_worker();
    return worker.is_idle() && queue_job(worker, std::make_unique<InsetPermanentJob>(plater, request, std::move(report)));
}

}} // namespace Slic3r::GUI
