// Scene editing: add shapes/volumes, transform, instances, delete.
// Edge (mcp gaps PR-04 / Prusa Y2): transform_objects, add_shape, add_volume, set_instance_count,
// delete_objects. Edge object indexes (object_list), not Prusa object ids. Each mutation is one
// undo step (Plater::TakeSnapshot). plate_arrange lives in PlateTools.cpp (Edge plates).
//
// Not ported: Prusa bed selection; canvas gizmo drag / paint strokes.

#include "slic3r/GUI/Mcp/McpTools.hpp"
#include "slic3r/GUI/CommandCatalog.hpp"
#include "slic3r/GUI/CommandTypes.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Geometry.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Format/bbs_3mf.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/TriangleMesh.hpp"

#include <boost/format.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

using nlohmann::json;

namespace {

// Review fix (#1538 a, c): upper bounds so absurd input (1e300, a 1e9 mm cube) never reaches the selection, the
// model or the background slice. The values are the reviewer's suggestion; the owner has not confirmed them yet.
constexpr int    k_max_instance_count = 100;     // copies of one object, the original included
constexpr double k_max_extent_mm      = 10000.;  // a size, a position or a move, per axis; also the largest result of a scale
constexpr double k_max_scale_factor   = 100.;    // one scale call, per axis
constexpr double k_min_scale_factor   = 0.001;
constexpr double k_min_size_mm        = 0.001;
constexpr double k_max_rotate_deg     = 3600.;   // ten turns, per axis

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

GLCanvas3D& view3d(Plater& plater)
{
    plater.select_view_3D("3D");
    GLCanvas3D* canvas = plater.get_view3D_canvas3D();
    if (canvas == nullptr)
        fail("not_ready", "The 3D view is not up yet");
    return *canvas;
}

ObjectList& object_list()
{
    ObjectList* list = wxGetApp().obj_list();
    if (list == nullptr)
        fail("not_ready", "The object list is not up yet");
    return *list;
}

std::vector<int> objects_arg(const json& args, const char* key, bool required)
{
    std::vector<int> out;
    if (!args.is_object() || !args.contains(key)) {
        if (required)
            fail("invalid_argument", std::string(key) + " is required");
        return out;
    }
    const json& list = args.at(key);
    if (!list.is_array() || list.empty())
        fail("invalid_argument", std::string(key) + " is a non-empty list of object indexes from object_list");
    for (const json& item : list) {
        if (!item.is_number_integer())
            fail("invalid_argument", std::string(key) + " holds object indexes");
        out.push_back(item.get<int>());
    }
    return out;
}

void require_objects(Plater& plater, const std::vector<int>& indexes)
{
    const Model& model = plater.model();
    for (int index : indexes) {
        if (index < 0 || index >= int(model.objects.size()))
            fail("no_such_object", "No object " + std::to_string(index) + ": the project has " +
                                       std::to_string(model.objects.size()));
        if (model.objects[size_t(index)]->is_cut())
            fail("cut_object", "Object " + std::to_string(index) + " is part of a cut: refuse rather than break the cut");
    }
}

void select_objects(Plater& plater, const std::vector<int>& indexes)
{
    GLCanvas3D& canvas = view3d(plater);
    Selection&  sel    = canvas.get_selection();
    sel.remove_all();
    std::vector<int> idxs = indexes;
    sel.add_object_from_idx(idxs);
}

Vec3d vec3_arg(const json& args, const char* key, bool& present, double minimum, double maximum)
{
    present = args.is_object() && args.contains(key);
    if (!present)
        return Vec3d::Zero();
    const json& value = args.at(key);
    if (!value.is_array() || value.size() != 3)
        fail("invalid_argument", std::string(key) + " is [x, y, z]");
    Vec3d out;
    for (int i = 0; i < 3; ++i) {
        if (!value[i].is_number())
            fail("invalid_argument", std::string(key) + " holds numbers");
        out[i] = value[i].get<double>();
        if (!std::isfinite(out[i]) || out[i] < minimum || out[i] > maximum)
            fail("invalid_argument", std::string(key) + " values must be finite numbers from " + std::to_string(minimum) + " to " +
                                         std::to_string(maximum));
    }
    return out;
}

// The schema of one [x, y, z] argument, its bounds included (validate_arguments enforces them before the handler).
json vec3_schema(double minimum, double maximum, const char* description)
{
    return {{"type", "array"},
            {"items", {{"type", "number"}, {"minimum", minimum}, {"maximum", maximum}}},
            {"minItems", 3},
            {"maxItems", 3},
            {"description", description}};
}

const char* shape_title(const std::string& shape)
{
    if (shape == "cube")
        return "Cube";
    if (shape == "cylinder")
        return "Cylinder";
    if (shape == "sphere")
        return "Sphere";
    fail("invalid_argument", "shape is cube, cylinder or sphere");
}

ModelVolumeType volume_type_from_name(const std::string& name)
{
    if (name == "part")
        return ModelVolumeType::MODEL_PART;
    if (name == "negative_volume")
        return ModelVolumeType::NEGATIVE_VOLUME;
    if (name == "modifier")
        return ModelVolumeType::PARAMETER_MODIFIER;
    if (name == "support_blocker")
        return ModelVolumeType::SUPPORT_BLOCKER;
    if (name == "support_enforcer")
        return ModelVolumeType::SUPPORT_ENFORCER;
    fail("invalid_argument", "volume_type is part, negative_volume, modifier, support_blocker or support_enforcer");
}

TriangleMesh make_shape_mesh(const std::string& shape, const Vec3d& size)
{
    // Same facet budget as ObjectList::create_mesh for cylinders/spheres (~1° / 32 steps).
    constexpr double cyl_step = 2. * PI / 180.;
    constexpr double sph_step = 2. * PI / 32.;
    if (shape == "cube")
        return TriangleMesh(its_make_cube(size.x(), size.y(), size.z()));
    if (shape == "cylinder")
        return TriangleMesh(its_make_cylinder(0.5 * size.x(), size.z(), cyl_step));
    if (shape == "sphere")
        return TriangleMesh(its_make_sphere(0.5 * std::max({size.x(), size.y(), size.z()}), sph_step));
    fail("invalid_argument", "shape is cube, cylinder or sphere");
}

json objects_summary(Plater& plater)
{
    json list = json::array();
    for (size_t i = 0; i < plater.model().objects.size(); ++i)
        list.push_back({{"index", i},
                        {"name", plater.model().objects[i]->name},
                        {"instances", plater.model().objects[i]->instances.size()},
                        {"parts", plater.model().objects[i]->volumes.size()}});
    return list;
}

} // namespace

Vec3d object_parts_centre(const ModelObject& object)
{
    BoundingBoxf3 box;
    for (const ModelVolume* volume : object.volumes)
        if (volume->is_model_part())
            box.merge(volume->mesh().transformed_bounding_box(volume->get_matrix()));
    return box.defined ? box.center() : Vec3d::Zero();
}

void register_scene_tools(CommandCatalog& catalog)
{
    NativeCommand add_shape = change_tool(
        "add_shape", L("Add shape"), "Objects",
        "Adds a cube, cylinder or sphere as a new object on the current plate (Edge plates, not Prusa beds), "
        "with the app's default primitive size. Place and resize afterwards with transform_objects. One undo "
        "step. Reply: index of the new object, its name, undo_label.",
        object_schema({{"shape", enum_prop({"cube", "cylinder", "sphere"}, "Primitive to add.")}}, {"shape"}),
        [](const json& args, ToolContext& ctx) {
            const std::string shape = arg_string(args, "shape");
            const char*       title = shape_title(shape);
            return ToolResult::ok(ctx.run_ui([title] {
                Plater&     plater = ui_plater();
                refuse_while_busy(plater);
                ObjectList& list   = object_list();
                view3d(plater).get_selection().remove_all();
                list.unselect_objects();
                const size_t before = plater.model().objects.size();
                // interactive=false: built-in default size, no size dialog.
                list.load_shape_object(title, false);
                if (plater.model().objects.size() <= before)
                    fail("add_failed", "The shape was not added");
                const int index = int(plater.model().objects.size()) - 1;
                return json{{"index", index},
                            {"name", plater.model().objects[size_t(index)]->name},
                            {"undo_label", topmost_undo_label(plater)},
                            {"objects", plater.model().objects.size()}};
            }));
        });
    catalog.add(add_shape);

    NativeCommand add_volume = change_tool(
        "add_volume", L("Add volume to object"), "Objects",
        "Adds a cube, cylinder or sphere to an existing object as a part, negative volume, modifier, support "
        "blocker or support enforcer. `object` is its index from object_list. `size` is [x,y,z] mm; `position` "
        "is the volume centre in object coordinates (default: the centre of the object's parts). One undo "
        "step. Reply: object, part (new volume index), undo_label. No separate part_select: the object index "
        "is enough.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"volume_type", enum_prop({"part", "negative_volume", "modifier", "support_blocker", "support_enforcer"},
                                                 "What the volume is for.")},
                       {"shape", enum_prop({"cube", "cylinder", "sphere"}, "Primitive to add.")},
                       {"size", vec3_schema(k_min_size_mm, k_max_extent_mm, "[x, y, z] mm, each 0.001 to 10000.")},
                       {"position", vec3_schema(-k_max_extent_mm, k_max_extent_mm, "[x, y, z] mm in object coordinates, each -10000 to 10000.")}},
                      {"object", "volume_type", "shape", "size"}),
        [](const json& args, ToolContext& ctx) {
            const int         object_idx = arg_int(args, "object", -1);
            const std::string type_name  = arg_string(args, "volume_type");
            const std::string shape      = arg_string(args, "shape");
            bool              has_size = false, has_pos = false;
            const Vec3d       size     = vec3_arg(args, "size", has_size, k_min_size_mm, k_max_extent_mm);
            const Vec3d       position = vec3_arg(args, "position", has_pos, -k_max_extent_mm, k_max_extent_mm);
            shape_title(shape); // validate
            const ModelVolumeType type = volume_type_from_name(type_name);
            return ToolResult::ok(ctx.run_ui([=] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                require_objects(plater, {object_idx});
                ModelObject& object = *plater.model().objects[size_t(object_idx)];
                if (object.instances.empty())
                    fail("no_instance", "Object " + std::to_string(object_idx) + " has no instance");

                ObjectList& list = object_list();
                // Select the whole object so the object list / gizmos agree after the add.
                std::vector<ObjectVolumeID> ids{{&object, nullptr}};
                list.select_items(ids);

                Plater::TakeSnapshot snapshot(&plater, std::string("Add volume: ") + shape_title(shape));

                TriangleMesh mesh = make_shape_mesh(shape, size);
                const BoundingBoxf3 mesh_bb = mesh.bounding_box();
                mesh.translate(-mesh_bb.center().cast<float>());

                const Vec3d centre = has_pos ? position : object_parts_centre(object);
                ModelVolume* volume = object.add_volume(std::move(mesh), type);
                volume->name        = std::string(shape_title(shape));
                volume->source.is_from_builtin_objects = true;
                int extruder_id = 0;
                if (volume->type() == ModelVolumeType::MODEL_PART && object.config.has("extruder"))
                    extruder_id = object.config.opt_int("extruder");
                volume->config.set_key_value("extruder", new ConfigOptionInt(extruder_id));

                volume->set_offset(centre);

                Slic3r::save_object_mesh(object);
                list.reorder_volumes_and_get_selection(object_idx, [volume](const ModelVolume* v) { return v == volume; });
                if (type == ModelVolumeType::MODEL_PART)
                    view3d(plater).update_instance_printable_state_for_object(size_t(object_idx));
                list.notify_instance_updated(object_idx);
                plater.update();

                int part = -1;
                for (size_t i = 0; i < object.volumes.size(); ++i)
                    if (object.volumes[i] == volume)
                        part = int(i);
                return json{{"object", object_idx},
                            {"part", part},
                            {"part_name", volume->name},
                            {"volume_type", type_name},
                            {"undo_label", topmost_undo_label(plater)}};
            }));
        });
    catalog.add(add_volume);

    NativeCommand transform = change_tool(
        "transform_objects", L("Move, rotate or scale objects"), "Objects",
        "Moves, rotates and scales whole objects together around their common centre (Edge object indexes from "
        "object_list). Scale is applied first, then rotation (degrees around X/Y/Z), then translate (mm); all "
        "three are relative to where the objects are now: `scale` multiplies the current size ([2,2,2] twice "
        "makes them 4x), it does not set an absolute factor. Bounds: scale 0.001..100 per call and the result "
        "at most 10000 mm per axis; translate -10000..10000 mm; rotate -3600..3600 degrees. At least one of "
        "translate, rotate and scale is required. `place_on_bed` (default true) drops them onto the plate "
        "afterwards. One undo step. Plate membership follows the transform (Edge plates). Reply `size` is the "
        "selection's bounding box size after the change.",
        object_schema({{"objects", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"minItems", 1},
                                    {"description", "Object indexes from object_list."}}},
                       {"translate", vec3_schema(-k_max_extent_mm, k_max_extent_mm, "[x, y, z] mm to move by, each -10000 to 10000.")},
                       {"rotate", vec3_schema(-k_max_rotate_deg, k_max_rotate_deg, "[x, y, z] degrees to turn by, each -3600 to 3600.")},
                       {"scale", vec3_schema(k_min_scale_factor, k_max_scale_factor, "[x, y, z] multipliers of the current size, each 0.001 to 100.")},
                       {"place_on_bed", prop("boolean", "Put the objects back on the plate after the change; default true.")}},
                      {"objects"}),
        [](const json& args, ToolContext& ctx) {
            const std::vector<int> objects = objects_arg(args, "objects", true);
            bool has_t = false, has_r = false, has_s = false;
            const Vec3d translate = vec3_arg(args, "translate", has_t, -k_max_extent_mm, k_max_extent_mm);
            const Vec3d rotate    = vec3_arg(args, "rotate", has_r, -k_max_rotate_deg, k_max_rotate_deg);
            const Vec3d scale     = vec3_arg(args, "scale", has_s, k_min_scale_factor, k_max_scale_factor);
            const bool  on_bed    = arg_bool(args, "place_on_bed", true);
            if (!has_t && !has_r && !has_s)
                fail("invalid_argument", "Give at least one of translate, rotate and scale");
            return ToolResult::ok(ctx.run_ui([=] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                require_objects(plater, objects);
                GLCanvas3D& canvas = view3d(plater);
                select_objects(plater, objects);
                Selection& sel = canvas.get_selection();
                if (sel.is_empty())
                    fail("no_selection", "Could not select those objects");
                if (has_s) {
                    const Vec3d result = sel.get_bounding_box().size().cwiseProduct(scale);
                    if (result.maxCoeff() > k_max_extent_mm)
                        fail("invalid_argument", "That scale would make the objects larger than 10000 mm on an axis");
                }

                Plater::TakeSnapshot snapshot(&plater, "Transform Objects");

                // Order matches Prusa SceneToolGroup: scale, rotate, translate around the joint centre.
                if (has_s) {
                    // Review fix (#1538 b): relative, so `scale` is always a multiplier of the current size. The
                    // absolute type it had set a target factor for one single-instance object only, and multiplied
                    // for anything else (Selection::scale_and_translate converts only a single full instance).
                    TransformationType t; // world, joint
                    t.set_relative();
                    sel.setup_cache();
                    sel.scale(scale, t);
                    canvas.do_scale("");
                }
                if (has_r) {
                    TransformationType t;
                    t.set_relative();
                    sel.setup_cache();
                    sel.rotate(Vec3d(rotate.x(), rotate.y(), rotate.z()) * (PI / 180.0), t);
                    canvas.do_rotate("");
                }
                if (has_t) {
                    TransformationType t;
                    t.set_relative();
                    sel.setup_cache();
                    sel.translate(translate, t);
                    canvas.do_move("");
                }
                if (on_bed) {
                    // Selection::ensure_on_bed is private; ModelObject::ensure_on_bed is the public path.
                    for (int index : objects)
                        plater.model().objects[size_t(index)]->ensure_on_bed();
                }

                canvas.set_as_dirty();
                plater.update();
                const Vec3d size = sel.get_bounding_box().size();
                return json{{"objects", objects},
                            {"undo_label", topmost_undo_label(plater)},
                            {"place_on_bed", on_bed},
                            {"size", {size.x(), size.y(), size.z()}}};
            }));
        });
    catalog.add(transform);

    NativeCommand set_instances = change_tool(
        "set_instance_count", L("Set number of copies"), "Objects",
        "Sets how many instances (copies) an object has on its plate, including the original (1..100). New "
        "copies are offset beside the last instance; call plate_arrange afterwards to pack them. Lowering the "
        "count removes trailing instances (not the whole object). One undo step. Edge object index from "
        "object_list.",
        object_schema({{"object", {{"type", "integer"}, {"minimum", 0}, {"description", "Object index from object_list."}}},
                       {"count", {{"type", "integer"}, {"minimum", 1}, {"maximum", k_max_instance_count},
                                  {"description", "Number of copies including the original."}}}},
                      {"object", "count"}),
        [](const json& args, ToolContext& ctx) {
            const int object_idx = arg_int(args, "object", -1);
            const int count      = arg_int(args, "count", -1);
            if (count < 1 || count > k_max_instance_count)
                fail("invalid_argument", "count is 1.." + std::to_string(k_max_instance_count));
            return ToolResult::ok(ctx.run_ui([=] {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                require_objects(plater, {object_idx});
                ModelObject* object = plater.model().objects[size_t(object_idx)];
                if (object->instances.empty())
                    fail("no_instance", "Object " + std::to_string(object_idx) + " has no instance");

                const int current = int(object->instances.size());
                if (count == current)
                    return json{{"object", object_idx},
                                {"instances", current},
                                {"undo_label", topmost_undo_label(plater)},
                                {"changed", false}};

                // Plater::increase_instances / decrease_instances are compiled out (#if 0) on Edge; do the
                // same work here so MCP can still set copies as one undo step.
                ObjectList& list = object_list();
                select_objects(plater, {object_idx});
                Plater::TakeSnapshot snapshot(&plater, (boost::format("Set numbers of copies to %1%") % count).str());

                if (count > current) {
                    ModelInstance* last = object->instances.back();
                    GLCanvas3D&    canvas = view3d(plater);
                    const double   offset_base = canvas.get_size_proportional_to_max_bed_size(0.05);
                    double         offset      = offset_base;
                    for (int i = current; i < count; ++i, offset += offset_base) {
                        const Vec3d offset_vec = last->get_offset() + Vec3d(offset, offset, 0.0);
                        object->add_instance(offset_vec, last->get_scaling_factor(), last->get_rotation(), last->get_mirror());
                    }
                    list.increase_object_instances(size_t(object_idx), size_t(count - current));
                } else {
                    for (int i = 0; i < current - count; ++i)
                        object->delete_last_instance();
                    list.decrease_object_instances(size_t(object_idx), size_t(current - count));
                }

                plater.update();
                plater.schedule_background_process();
                return json{{"object", object_idx},
                            {"instances", object->instances.size()},
                            {"undo_label", topmost_undo_label(plater)},
                            {"changed", true}};
            }));
        });
    catalog.add(set_instances);

    NativeCommand delete_objects = change_tool(
        "delete_objects", L("Delete objects"), "Objects",
        "Deletes whole objects (all their instances) by index from object_list. Use only when asked. One undo "
        "step (as Delete Selected). Refused for cut objects. Reply: deleted indexes and remaining object count.",
        object_schema({{"objects", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}}, {"minItems", 1},
                                    {"description", "Object indexes to delete."}}}},
                      {"objects"}),
        [](const json& args, ToolContext& ctx) {
            std::vector<int> objects = objects_arg(args, "objects", true);
            return ToolResult::ok(ctx.run_ui([objects]() mutable {
                Plater& plater = ui_plater();
                refuse_while_busy(plater);
                require_objects(plater, objects);
                // Delete highest indexes first so lower indexes stay stable only for validation; selection
                // delete removes them together as one undo step.
                std::sort(objects.begin(), objects.end());
                objects.erase(std::unique(objects.begin(), objects.end()), objects.end());
                select_objects(plater, objects);
                const size_t before = plater.model().objects.size();
                plater.remove_selected();
                if (plater.model().objects.size() >= before)
                    fail("delete_failed", "The objects were not deleted");
                return json{{"deleted", objects},
                            {"objects", plater.model().objects.size()},
                            {"undo_label", topmost_undo_label(plater)},
                            {"remaining", objects_summary(plater)}};
            }));
        });
    catalog.add(delete_objects);
}

}}} // namespace Slic3r::GUI::Mcp
