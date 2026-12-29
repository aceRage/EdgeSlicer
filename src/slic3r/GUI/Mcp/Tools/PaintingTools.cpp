// Rule-based facet painting (supports / seam / multi_material / fuzzy_skin / inset / open_top).
// Edge (mcp gaps PR-07 / Prusa Y1): paint_facets, clear_painting, get_painting.
// Selectors: all, height_band, normal_direction, painted_with. Edge object/part indexes.
// Paint-depth policy (Lance): refuse objects that already carry MM paint while
// paint_depth_mode is bounded, and refuse starting multi_material paint under bounded depth.
// Options that would need depth-aware facet splits are out of this wave.
// Owner D3 (2026-12-18): clear_painting may clear any painting of an MM-painted object under a bounded depth (the
// way out of the refusal); paint_facets keeps the refusal.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/Mcp/Tools/PaintStates.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Jobs/InsetPermanentJob.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/UndoRedo.hpp"

#include "libslic3r/Model.hpp"
#include "libslic3r/PaintDepth.hpp"
#include "libslic3r/PaintedInset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/TriangleMesh.hpp"
#include "libslic3r/TriangleSelector.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

std::string paint_depth_refusal(bool depth_bounded, bool object_mm_painted, bool multi_material_kind, bool clearing)
{
    if (!depth_bounded || clearing)
        return {};
    if (object_mm_painted)
        return "This object carries multi-material paint while paint depth is bounded; MCP will not paint it this wave "
               "(set paint_depth_mode to unlimited, or clear_painting kind multi_material first)";
    if (multi_material_kind)
        return "paint_depth_mode is bounded; MCP will not start multi_material painting this wave (set paint_depth_mode to "
               "unlimited first)";
    return {};
}

const char* paint_kind_name(PaintKind kind)
{
    switch (kind) {
    case PaintKind::Supports: return "supports";
    case PaintKind::Seam: return "seam";
    case PaintKind::MultiMaterial: return "multi_material";
    case PaintKind::FuzzySkin: return "fuzzy_skin";
    case PaintKind::Inset: return "inset";
    case PaintKind::OpenTop: return "open_top";
    }
    return "supports";
}

namespace {

// Review fix (#1541 a): every part of a call builds one TriangleSelector (its neighbour tables) on the UI thread, then
// serialises it twice (the no-change test and the store). The cap keeps that bounded. Not measured at the cap; the
// self-check timed a paint of 3DBenchy (see the PR body). get_painting only reads and keeps the higher cap.
// The cap is k_max_paint_facets, in PaintStates.hpp.
constexpr size_t k_max_facets   = 1000000;
constexpr double k_band_margin  = 1.;
constexpr double k_band_tol     = 1e-3;
constexpr double k_angle_tol    = 1e-5;

void refuse_while_busy(Plater& plater)
{
    if (plater.is_background_process_slicing() || !plater.get_ui_job_worker().is_idle())
        fail("slicing", "A slice or job is running: wait for it (app_wait) first");
}

std::string topmost_undo_label(Plater& plater)
{
    std::string label;
    plater.undo_redo_topmost_string_getter(true, label);
    return label;
}

PaintKind paint_kind_of(const std::string& name)
{
    if (name == "supports")
        return PaintKind::Supports;
    if (name == "seam")
        return PaintKind::Seam;
    if (name == "multi_material")
        return PaintKind::MultiMaterial;
    if (name == "fuzzy_skin")
        return PaintKind::FuzzySkin;
    if (name == "inset")
        return PaintKind::Inset;
    if (name == "open_top")
        return PaintKind::OpenTop;
    fail("invalid_argument", "kind is supports, seam, multi_material, fuzzy_skin, inset or open_top");
}

FacetsAnnotation& annotation_of(ModelVolume& volume, PaintKind kind)
{
    switch (kind) {
    case PaintKind::Supports: return volume.supported_facets;
    case PaintKind::Seam: return volume.seam_facets;
    case PaintKind::MultiMaterial: return volume.mmu_segmentation_facets;
    case PaintKind::FuzzySkin: return volume.fuzzy_skin_facets;
    case PaintKind::Inset: return volume.inset_facets;
    case PaintKind::OpenTop: return volume.open_top_facets;
    }
    return volume.supported_facets;
}

} // namespace

const FacetsAnnotation& annotation_of(const ModelVolume& volume, PaintKind kind)
{
    return annotation_of(const_cast<ModelVolume&>(volume), kind);
}

namespace {

bool paint_depth_bounded()
{
    PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return false;
    const DynamicPrintConfig& cfg = bundle->prints.get_edited_preset().config;
    const auto*               opt = cfg.option<ConfigOptionEnum<PaintDepthMode>>("paint_depth_mode");
    return opt != nullptr && opt->value != pdmUnlimited;
}

bool object_is_mm_painted(const ModelObject& object)
{
    for (const ModelVolume* volume : object.volumes)
        if (volume != nullptr && volume->is_model_part() && volume->is_mm_painted())
            return true;
    return false;
}

void refuse_paint_depth(const ModelObject& object, PaintKind kind, bool clearing)
{
    const std::string why = paint_depth_refusal(paint_depth_bounded(), object_is_mm_painted(object), kind == PaintKind::MultiMaterial, clearing);
    if (!why.empty())
        fail("paint_depth", why);
}

Transform3d world_transform(const ModelObject& object, const ModelVolume& volume, int instance_index)
{
    if (instance_index < 0 || instance_index >= int(object.instances.size()))
        fail("bad_instance", "instance index is out of range");
    return object.instances[size_t(instance_index)]->get_matrix() * volume.get_matrix();
}

struct PaintTarget
{
    ModelObject*              object{nullptr};
    int                       object_index{-1};
    int                       instance_index{0};
    std::vector<ModelVolume*> parts;
};

PaintTarget find_target(Plater& plater, const json& args, bool mutating)
{
    Model& model = plater.model();
    const int object_index = arg_int(args, "object", -1);
    if (object_index < 0 || object_index >= int(model.objects.size()))
        fail("no_such_object", "No object " + std::to_string(object_index));
    ModelObject* object = model.objects[size_t(object_index)];
    if (object->instances.empty())
        fail("no_instance", "The object has no instance");

    PaintTarget target;
    target.object        = object;
    target.object_index  = object_index;
    target.instance_index = arg_int(args, "instance", 0);
    if (target.instance_index < 0 || target.instance_index >= int(object->instances.size()))
        fail("bad_instance", "instance index is out of range");

    size_t facet_count = 0;
    const bool has_part = args.contains("part");
    const int  part_arg = has_part ? arg_int(args, "part", -1) : -1;
    for (size_t i = 0; i < object->volumes.size(); ++i) {
        ModelVolume* volume = object->volumes[i];
        if (volume == nullptr || !volume->is_model_part())
            continue;
        if (has_part && int(i) != part_arg)
            continue;
        target.parts.push_back(volume);
        facet_count += volume->mesh().facets_count();
    }
    if (target.parts.empty())
        fail(has_part ? "no_such_part" : "no_part",
             has_part ? "No model part with that part index" : "The object has no model part to paint");
    const size_t cap = mutating ? k_max_paint_facets : k_max_facets;
    if (facet_count > cap)
        fail("too_many_facets", "The parts have " + std::to_string(facet_count) + " facets; this tool " +
                                    (mutating ? "changes painting on" : "reads") + " at most " + std::to_string(cap));
    return target;
}

EnforcerBlockerType read_state(PaintKind kind, const json& args, const char* state_key, const char* extruder_key, const char* slot_key, bool for_paint)
{
    const std::string state_name = arg_string(args, state_key);
    const bool        is_extruder = state_name == "extruder";
    if (args.contains(extruder_key) && !is_extruder)
        fail("invalid_argument", std::string(extruder_key) + " belongs only with state extruder");
    if (args.contains(slot_key) && state_name != "inset")
        fail("invalid_argument", std::string(slot_key) + " belongs only with state inset");

    if (state_name == "none")
        return EnforcerBlockerType::NONE;

    if ((kind == PaintKind::Supports || kind == PaintKind::Seam) && state_name == "enforcer")
        return EnforcerBlockerType::ENFORCER;
    if ((kind == PaintKind::Supports || kind == PaintKind::Seam) && state_name == "blocker")
        return EnforcerBlockerType::BLOCKER;
    if (kind == PaintKind::FuzzySkin && state_name == "fuzzy_skin")
        return EnforcerBlockerType::FUZZY_SKIN;
    if (kind == PaintKind::Inset && state_name == "inset") {
        const int slot = arg_int(args, slot_key, 1);
        if (slot < 1 || slot > PaintedInset::MAX_SLOTS)
            fail("invalid_argument", std::string(slot_key) + " is 1 to " + std::to_string(PaintedInset::MAX_SLOTS));
        return EnforcerBlockerType(slot);
    }
    if (kind == PaintKind::OpenTop && state_name == "open_top")
        return EnforcerBlockerType::OPEN_TOP;

    if (kind != PaintKind::MultiMaterial || !is_extruder)
        fail("invalid_argument", "state does not belong to this painting kind");

    if (!args.contains(extruder_key))
        fail("invalid_argument", std::string("state extruder needs ") + extruder_key);
    const int extruder = arg_int(args, extruder_key, 0);
    if (extruder < 1 || extruder > int(EnforcerBlockerType::ExtruderMax))
        fail("invalid_argument", "extruder is out of range (1-based filament slot)");
    if (for_paint) {
        PresetBundle* bundle = wxGetApp().preset_bundle;
        const size_t  slots  = bundle != nullptr ? bundle->filament_presets.size() : 0;
        if (slots < 2)
            fail("single_extruder", "The selected printer has only one material slot");
        if (size_t(extruder) > slots)
            fail("bad_extruder", "extruder " + std::to_string(extruder) + " is past the filament slot count");
    }
    return EnforcerBlockerType(extruder);
}

json state_to_json(PaintKind kind, EnforcerBlockerType state)
{
    if (state == EnforcerBlockerType::NONE)
        return "none";
    if (kind == PaintKind::FuzzySkin && state == EnforcerBlockerType::FUZZY_SKIN)
        return "fuzzy_skin";
    if (kind == PaintKind::Inset)
        return {{"state", "inset"}, {"slot", int(state)}};
    if (kind == PaintKind::OpenTop && state == EnforcerBlockerType::OPEN_TOP)
        return "open_top";
    if (kind == PaintKind::MultiMaterial) {
        json out{{"state", "extruder"}, {"extruder", int(state)}};
        return out;
    }
    if (state == EnforcerBlockerType::ENFORCER)
        return "enforcer";
    if (state == EnforcerBlockerType::BLOCKER)
        return "blocker";
    return {{"state", "extruder"}, {"extruder", int(state)}};
}

json states_json(PaintKind kind, TriangleSelector& selector, const Transform3d& world)
{
    std::map<EnforcerBlockerType, json> by_state;
    // Walk original + split leaves via get_facets into per-type meshes.
    std::vector<indexed_triangle_set> per_type;
    selector.get_facets(per_type);
    for (size_t type = 0; type < per_type.size(); ++type) {
        const indexed_triangle_set& its = per_type[type];
        if (its.indices.empty())
            continue;
        const auto state = EnforcerBlockerType(type);
        double     area  = 0.;
        double     z_min = 0.;
        double     z_max = 0.;
        bool       first = true;
        for (const stl_triangle_vertex_indices& face : its.indices) {
            const Vec3d a = world * its.vertices[face[0]].cast<double>();
            const Vec3d b = world * its.vertices[face[1]].cast<double>();
            const Vec3d c = world * its.vertices[face[2]].cast<double>();
            area += (b - a).cross(c - a).norm() / 2.;
            const double lo = std::min({a.z(), b.z(), c.z()});
            const double hi = std::max({a.z(), b.z(), c.z()});
            if (first) {
                z_min = lo;
                z_max = hi;
                first = false;
            } else {
                z_min = std::min(z_min, lo);
                z_max = std::max(z_max, hi);
            }
        }
        by_state[state] = {{"state", state_to_json(kind, state)},
                           {"triangle_count", int(its.indices.size())},
                           {"area", area},
                           {"z_min", z_min},
                           {"z_max", z_max}};
    }
    json out = json::array();
    for (auto& [_, row] : by_state)
        out.push_back(std::move(row));
    return out;
}

} // namespace

json painted_states_json(const ModelVolume& volume, PaintKind kind, const TriangleSelector::TriangleSplittingData& data, const Transform3d& world)
{
    json out = json::array();
    if (data.triangles_to_split.empty())
        return out;
    TriangleSelector selector(volume.mesh());
    selector.deserialize(data, false);
    std::vector<indexed_triangle_set> per_type;
    selector.get_facets(per_type);
    for (size_t type = 0; type < per_type.size(); ++type) {
        const indexed_triangle_set& its = per_type[type];
        if (type == size_t(EnforcerBlockerType::NONE) || its.indices.empty())
            continue;
        double        area = 0.;
        BoundingBoxf3 box;
        for (const stl_triangle_vertex_indices& face : its.indices) {
            const Vec3d a = world * its.vertices[face[0]].cast<double>();
            const Vec3d b = world * its.vertices[face[1]].cast<double>();
            const Vec3d c = world * its.vertices[face[2]].cast<double>();
            area += (b - a).cross(c - a).norm() / 2.;
            box.merge(a);
            box.merge(b);
            box.merge(c);
        }
        out.push_back({{"state", state_to_json(kind, EnforcerBlockerType(type))},
                       {"triangle_count", int(its.indices.size())},
                       {"area", area},
                       {"min", {box.min.x(), box.min.y(), box.min.z()}},
                       {"max", {box.max.x(), box.max.y(), box.max.z()}}});
    }
    return out;
}

namespace {

void paint_all(TriangleSelector& selector, int facet_count, EnforcerBlockerType state)
{
    selector.reset();
    if (state == EnforcerBlockerType::NONE)
        return;
    for (int i = 0; i < facet_count; ++i)
        selector.set_facet(i, state);
}

void paint_by_normal(TriangleSelector&               selector,
                     const indexed_triangle_set&     its,
                     const Transform3d&              world,
                     const Vec3d&                    world_direction,
                     double                          max_angle_deg,
                     EnforcerBlockerType             state)
{
    const Eigen::Matrix3d normal_to_world = world.linear().inverse().transpose();
    const Vec3d           direction       = world_direction.normalized();
    const double          min_dot         = std::cos(max_angle_deg * M_PI / 180.) - k_angle_tol;
    for (int i = 0; i < int(its.indices.size()); ++i) {
        const Vec3d world_normal = (normal_to_world * its_face_normal(its, i).cast<double>()).normalized();
        if (world_normal.dot(direction) >= min_dot)
            selector.set_facet(i, state);
    }
}

void paint_height_band(TriangleSelector&             selector,
                       const indexed_triangle_set&   its,
                       const Transform3d&            world,
                       double                        z_min,
                       double                        z_max,
                       EnforcerBlockerType           state,
                       bool                          split_facets)
{
    const double band_bottom = z_min - k_band_tol;
    const double band_top    = z_max + k_band_tol;
    if (!split_facets) {
        for (int i = 0; i < int(its.indices.size()); ++i) {
            const auto& face = its.indices[size_t(i)];
            bool        hit  = false;
            for (int k = 0; k < 3; ++k) {
                const double z = (world * its.vertices[face[k]].cast<double>()).z();
                if (z >= band_bottom && z <= band_top) {
                    hit = true;
                    break;
                }
            }
            if (hit)
                selector.set_facet(i, state);
        }
        return;
    }

    const float  height = float(band_top - band_bottom);
    const float  z_bot  = float(band_bottom);
    // Camera source unused by HeightRange tests; identity-ish mesh point.
    const Vec3f  source = (world.inverse() * Vec3d(0., 0., (band_bottom + band_top) / 2.)).cast<float>();
    auto         cursor = std::make_unique<TriangleSelector::HeightRange>(z_bot, source, height, world, TriangleSelector::ClippingPlane{});
    Transform3d  no_translate = world;
    no_translate.translation().setZero();
    selector.select_patch(0, std::move(cursor), state, no_translate, true);
}

using Painter = std::function<void(TriangleSelector&, ModelVolume&, FacetsAnnotation&)>;

// What the paint gizmos do after a stroke changes the model (GLGizmoMmuSegmentation::notify_paint_changed,
// GLGizmoFdmSupports::update_model_object), plus a redraw of the 3D view: multi-material paint is drawn there outside
// the gizmo, keyed on the facets' timestamp (GLVolume::render), so the next frame shows it.
void refresh_after_paint(Plater& plater, int object_index, PaintKind kind)
{
    if (ObjectList* list = wxGetApp().obj_list())
        list->update_info_items(object_index);
    plater.get_partplate_list().notify_instance_update(object_index, 0);
    if (kind == PaintKind::MultiMaterial)
        plater.notify_filament_usage_changed();
    if (GLCanvas3D* canvas = plater.get_view3D_canvas3D()) {
        canvas->set_as_dirty();
        canvas->request_extra_frame();
    }
    plater.schedule_background_process();
}

json apply_painting(Plater& plater, PaintTarget& target, PaintKind kind, const Painter& painter, const char* snapshot_name, bool clearing)
{
    refuse_paint_depth(*target.object, kind, clearing);
    // Review fix (#1541 a, b): paint every part on its own selector first and compare with what the model holds. Only
    // when something changes is an undo step taken (before the model changes) and the result stored; the reply's
    // states come from the same selector, so no second one is built.
    struct Painted
    {
        ModelVolume*                      part;
        std::unique_ptr<TriangleSelector> selector;
        bool                              changed;
    };
    std::vector<Painted> painted;
    bool                 any_changed = false;
    for (ModelVolume* part : target.parts) {
        auto              selector   = std::make_unique<TriangleSelector>(part->mesh());
        FacetsAnnotation& annotation = annotation_of(*part, kind);
        selector->deserialize(annotation.get_data(), false);
        painter(*selector, *part, annotation);
        const bool changed = selector->serialize() != annotation.get_data();
        any_changed        = any_changed || changed;
        painted.push_back({part, std::move(selector), changed});
    }
    std::string undo_label;
    if (any_changed) {
        {
            Plater::TakeSnapshot snapshot(&plater, snapshot_name, UndoRedo::SnapshotType::GizmoAction);
            for (Painted& p : painted)
                if (p.changed)
                    annotation_of(*p.part, kind).set(*p.selector);
        }
        refresh_after_paint(plater, target.object_index, kind);
        undo_label = topmost_undo_label(plater);
    }
    json volumes = json::array();
    for (Painted& p : painted) {
        size_t part_index = 0;
        for (; part_index < target.object->volumes.size(); ++part_index)
            if (target.object->volumes[part_index] == p.part)
                break;
        volumes.push_back({{"part", int(part_index)},
                           {"facet_count", int(p.part->mesh().facets_count())},
                           {"changed", p.changed},
                           {"states", states_json(kind, *p.selector, world_transform(*target.object, *p.part, target.instance_index))}});
    }
    return {{"object", target.object_index},
            {"kind", paint_kind_name(kind)},
            {"changed", any_changed},
            {"volumes", std::move(volumes)},
            {"undo_label", any_changed ? json(undo_label) : json(nullptr)}};
}

std::optional<std::string> unused_select_arg(const json& args, const std::string& select)
{
    struct Pair
    {
        const char* arg;
        const char* sel;
    };
    for (const Pair& p : {Pair{"z_min", "height_band"},
                          Pair{"z_max", "height_band"},
                          Pair{"max_angle", "normal_direction"},
                          Pair{"painted_state", "painted_with"},
                          Pair{"painted_extruder", "painted_with"},
                          Pair{"painted_slot", "painted_with"}}) {
        if (args.contains(p.arg) && select != p.sel)
            return std::string("Argument ") + p.arg + " belongs to select " + p.sel;
    }
    return std::nullopt;
}

} // namespace

void register_painting_tools(CommandCatalog& catalog)
{
    NativeCommand paint = change_tool(
        "paint_facets", L("Paint facets"), "Objects",
        "Paints model-part facets by rule (not a brush): kind supports|seam|multi_material|fuzzy_skin|inset|open_top; "
        "select all|height_band|normal_direction|painted_with. Edge `object` / optional `part` indexes. "
        "state none|enforcer|blocker|fuzzy_skin|inset (+ depth slot)|open_top|extruder (+ extruder slot). "
        "open_top: level tops there print without top shell layers. One undo step, none when nothing "
        "changes (reply changed false, undo_label null). At most 300000 facets per call (too_many_facets). "
        "Refused for paint-depth (bounded paint_depth_mode with MM paint, or starting multi_material under bounded depth); "
        "clear_painting is the way out.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "Part index; all model parts when omitted."}}},
                       {"kind", enum_prop({"supports", "seam", "multi_material", "fuzzy_skin", "inset", "open_top"}, "Painting kind.")},
                       {"state", enum_prop({"none", "enforcer", "blocker", "fuzzy_skin", "inset", "open_top", "extruder"}, "Paint state.")},
                       {"extruder", {{"type", "integer"}, {"minimum", 1}, {"description", "1-based filament slot for state extruder."}}},
                       {"slot", {{"type", "integer"}, {"minimum", 1}, {"maximum", PaintedInset::MAX_SLOTS},
                                 {"description", "Depth slot for state inset, default 1. The depths are the object settings inset_depth, inset_depth_2, "
                                                 "inset_depth_3 and inset_depth_4; 0 in the last three means as deep as inset_depth."}}},
                       {"select", enum_prop({"all", "height_band", "normal_direction", "painted_with"}, "Facet selection rule.")},
                       {"z_min", prop("number", "height_band lower Z (mm); object bottom when omitted.")},
                       {"z_max", prop("number", "height_band upper Z (mm); object top when omitted.")},
                       {"split_facets", prop("boolean", "height_band: split triangles at band edges; default true.")},
                       {"direction", {{"type", "array"}, {"items", {{"type", "number"}, {"minimum", -1e6}, {"maximum", 1e6}}}, {"minItems", 3}, {"maxItems", 3},
                                      {"description", "normal_direction world vector; default [0,0,-1]."}}},
                       {"max_angle", prop("number", "normal_direction max angle degrees.")},
                       {"painted_state", enum_prop({"none", "enforcer", "blocker", "fuzzy_skin", "inset", "open_top", "extruder"}, "painted_with current state.")},
                       {"painted_extruder", {{"type", "integer"}, {"minimum", 1}, {"description", "painted_with extruder when painted_state is extruder."}}},
                       {"painted_slot", {{"type", "integer"}, {"minimum", 1}, {"maximum", PaintedInset::MAX_SLOTS}, {"description", "painted_with depth slot when painted_state is inset; default 1."}}},
                       {"instance", {{"type", "integer"}, {"minimum", 0}, {"description", "Instance for world Z/normals; default 0."}}}},
                      {"object", "kind", "state", "select"}),
        [](const json& args, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([args] {
                Plater&          plater = ui_plater();
                refuse_while_busy(plater);
                PaintTarget      target = find_target(plater, args, true);
                const PaintKind  kind   = paint_kind_of(arg_string(args, "kind"));
                refuse_paint_depth(*target.object, kind, false);
                const EnforcerBlockerType state = read_state(kind, args, "state", "extruder", "slot", true);
                const std::string         select = arg_string(args, "select");
                if (auto err = unused_select_arg(args, select))
                    fail("invalid_argument", *err);

                Painter painter;
                if (select == "all") {
                    painter = [state](TriangleSelector& selector, ModelVolume& part, FacetsAnnotation&) {
                        paint_all(selector, int(part.mesh().facets_count()), state);
                    };
                } else if (select == "height_band") {
                    if (!args.contains("z_min") && !args.contains("z_max"))
                        fail("invalid_argument", "height_band needs z_min, z_max or both");
                    const BoundingBoxf3 box = target.object->instance_bounding_box(target.instance_index);
                    const double        lo  = box.min.z() - k_band_margin;
                    const double        hi  = box.max.z() + k_band_margin;
                    double              z_min = args.contains("z_min") ? std::max(arg_double(args, "z_min", lo), lo) : lo;
                    double              z_max = args.contains("z_max") ? std::min(arg_double(args, "z_max", hi), hi) : hi;
                    if (args.contains("z_min") && args.contains("z_max") && arg_double(args, "z_min", 0) >= arg_double(args, "z_max", 0))
                        fail("invalid_argument", "z_min must be below z_max");
                    if (z_min >= z_max)
                        fail("band_misses", "The height band does not reach the object");
                    const bool split = arg_bool(args, "split_facets", true);
                    painter = [target, state, z_min, z_max, split](TriangleSelector& selector, ModelVolume& part, FacetsAnnotation&) {
                        paint_height_band(selector, part.mesh().its, world_transform(*target.object, part, target.instance_index), z_min, z_max,
                                          state, split);
                    };
                } else if (select == "normal_direction") {
                    if (!args.contains("max_angle"))
                        fail("invalid_argument", "normal_direction needs max_angle");
                    Vec3d direction{0., 0., -1.};
                    if (args.contains("direction")) {
                        const json& d = args.at("direction");
                        direction     = Vec3d(d.at(0).get<double>(), d.at(1).get<double>(), d.at(2).get<double>());
                    }
                    // Review cleanup: [1e308, 1e308, 0] overflowed in normalized(); the schema bounds each value to
                    // +-1e6 and a vector this short has no direction.
                    if (!direction.allFinite() || direction.cwiseAbs().maxCoeff() > 1e6 || direction.norm() < 1e-9)
                        fail("invalid_argument", "direction is a non-zero [x, y, z] with each value from -1e6 to 1e6");
                    const double max_angle = arg_double(args, "max_angle", 0.);
                    if (max_angle < 0. || max_angle > 180.)
                        fail("invalid_argument", "max_angle is 0..180");
                    painter = [target, state, direction, max_angle](TriangleSelector& selector, ModelVolume& part, FacetsAnnotation&) {
                        paint_by_normal(selector, part.mesh().its, world_transform(*target.object, part, target.instance_index), direction,
                                        max_angle, state);
                    };
                } else if (select == "painted_with") {
                    if (!args.contains("painted_state"))
                        fail("invalid_argument", "painted_with needs painted_state");
                    const EnforcerBlockerType painted = read_state(kind, args, "painted_state", "painted_extruder", "painted_slot", false);
                    painter = [state, painted](TriangleSelector& selector, ModelVolume&, FacetsAnnotation& annotation) {
                        EnforcerBlockerStateMap map{};
                        for (size_t i = 0; i < map.size(); ++i)
                            map[i] = EnforcerBlockerType(i);
                        map[size_t(painted)] = state;
                        // Remap split leaves via deserialize's state_map; apply_painting then set()s.
                        selector.deserialize(annotation.get_data(), false, EnforcerBlockerType::ExtruderMax,
                                             EnforcerBlockerType::NONE, EnforcerBlockerType::NONE, &map);
                    };
                } else {
                    fail("invalid_argument", "select is all, height_band, normal_direction or painted_with");
                }

                return apply_painting(plater, target, kind, painter, "MCP paint facets", false);
            }));
        });
    catalog.add(paint);

    NativeCommand clear = change_tool(
        "clear_painting", L("Clear painting"), "Objects",
        "Clears one painting kind from the object's model parts (or one `part`). One undo step, none when there "
        "was nothing to clear (changed false). Works on an object with multi-material paint even while "
        "paint_depth_mode is bounded (owner D3): clearing kind multi_material is the way out of paint_facets' "
        "paint_depth refusal. At most 300000 facets per call.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index."}}},
                       {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "Part index; all model parts when omitted."}}},
                       {"kind", enum_prop({"supports", "seam", "multi_material", "fuzzy_skin", "inset", "open_top"}, "Painting kind to clear.")}},
                      {"object", "kind"}),
        [](const json& args, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([args] {
                Plater&         plater = ui_plater();
                refuse_while_busy(plater);
                PaintTarget     target = find_target(plater, args, true);
                const PaintKind kind   = paint_kind_of(arg_string(args, "kind"));
                return apply_painting(plater, target, kind,
                                      [](TriangleSelector& selector, ModelVolume& part, FacetsAnnotation&) {
                                          paint_all(selector, int(part.mesh().facets_count()), EnforcerBlockerType::NONE);
                                      },
                                      "MCP clear painting", true);
            }));
        });
    catalog.add(clear);

    NativeCommand get = inspect_tool(
        "get_painting", L("Get painting"),
        "Lists painting states per model part for an object: area, triangle_count, z_min/z_max per state, for each "
        "kind that has paint, with the depth slot of inset paint. Edge `object` / optional `part`.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index."}}},
                       {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "Part index; all model parts when omitted."}}},
                       {"instance", {{"type", "integer"}, {"minimum", 0}, {"description", "Instance for world heights; default 0."}}}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            return ToolResult::ok(ctx.run_ui([args] {
                Plater&     plater = ui_plater();
                PaintTarget target = find_target(plater, args, false);
                json        volumes = json::array();
                for (ModelVolume* part : target.parts) {
                    json painting = json::object();
                    for (PaintKind kind : kPaintKinds) {
                        const FacetsAnnotation& annotation = annotation_of(*part, kind);
                        if (annotation.empty())
                            continue;
                        TriangleSelector selector(part->mesh());
                        selector.deserialize(annotation.get_data(), false);
                        painting[paint_kind_name(kind)] =
                            states_json(kind, selector, world_transform(*target.object, *part, target.instance_index));
                    }
                    size_t part_index = 0;
                    for (; part_index < target.object->volumes.size(); ++part_index)
                        if (target.object->volumes[part_index] == part)
                            break;
                    volumes.push_back({{"part", int(part_index)},
                                       {"facet_count", int(part->mesh().facets_count())},
                                       {"painting", std::move(painting)}});
                }
                return json{{"object", target.object_index}, {"volumes", std::move(volumes)}};
            }));
        });
    get.group = "Objects";
    catalog.add(get);

    NativeCommand permanent = change_tool(
        "make_inset_permanent", L("Make inset permanent"), "Objects",
        "Cuts the painted insets of an object (or of one `part`) into its mesh, as the Inset tool's Make permanent does, without asking. "
        "Slices the object once and waits for it. One undo step restores mesh, painting and settings. Reply: made, differences (what "
        "will not be as in the print of the painted object), warning (only when the cut mesh may touch itself), undo_label. Refused with the reason (cannot_make) when it cannot be done.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index."}}},
                       {"part", {{"type", "integer"}, {"minimum", 0}, {"description", "Part index; all painted parts when omitted."}}},
                       {"timeout_s", {{"type", "number"}, {"minimum", 1}, {"maximum", 600}, {"description", "Stop waiting after this long (default 120); it may still finish."}}}},
                      {"object"}),
        [](const json& args, ToolContext& ctx) {
            const auto timeout = std::chrono::milliseconds(int(arg_double(args, "timeout_s", 120) * 1000));
            // Written and read on the UI thread only.
            const auto report = std::make_shared<std::optional<InsetPermanentJob::Report>>();
            ctx.run_ui([args, report] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                PaintTarget                target = find_target(plater, args, false);
                InsetPermanentJob::Request request;
                request.objects = {target.object->id()};
                request.quiet   = true;
                if (args.contains("part"))
                    request.parts = {size_t(arg_int(args, "part", 0))};
                if (std::none_of(target.parts.begin(), target.parts.end(), [](const ModelVolume* part) { return part->is_inset_painted(); }))
                    fail("not_painted", "There is no painted inset to make permanent");
                if (!make_insets_permanent(plater, request, [report](const InsetPermanentJob::Report& done) { *report = done; }))
                    fail("busy", "The app is busy with another task; try again");
                return json(true);
            });
            const auto start = std::chrono::steady_clock::now();
            for (;;) {
                const json done = ctx.run_ui([args, report]() -> json {
                    if (!report->has_value())
                        return nullptr;
                    const InsetPermanentJob::Report& r = **report;
                    if (!r.done)
                        fail("cannot_make", r.error);
                    json out = {{"object", arg_int(args, "object", -1)}, {"made", r.made}, {"differences", r.differences}, {"undo_label", topmost_undo_label(ui_plater())}};
                    if (!r.warning.empty())
                        out["warning"] = r.warning;
                    return out;
                });
                if (!done.is_null())
                    return ToolResult::ok(done);
                if (std::chrono::steady_clock::now() - start >= timeout || ctx.cancelled())
                    return ToolResult::ok({{"satisfied", false}, {"note", "Still working; call app_wait {for:\"idle\"} then get_painting."}});
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
            }
        });
    catalog.add(permanent);
}

}}} // namespace Slic3r::GUI::Mcp
