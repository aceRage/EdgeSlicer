#include "PluginHostSnapshot.hpp"
#include "PluginHostMesh.hpp"

#include <libslic3r/BoundingBox.hpp>
#include <libslic3r/Config.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/Preset.hpp>
#include <libslic3r/PresetBundle.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/TriangleMesh.hpp>

#include <boost/beast/core/detail/base64.hpp>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>
#include <vector>

namespace Slic3r::host_snapshot {
namespace {

using json = nlohmann::json;

json vec3(const Vec3d& v) { return json::array({v.x(), v.y(), v.z()}); }

json bbox(const BoundingBoxf3& bb)
{
    if (!bb.defined)
        return json{{"defined", false}};
    return json{{"defined", true}, {"min", vec3(bb.min)}, {"max", vec3(bb.max)}};
}

// Row-major 4x4, the order mat4_to_numpy fills the numpy array in.
json matrix(const Transform3d& t)
{
    json out = json::array();
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            out.push_back(t.matrix()(i, j));
    return out;
}

std::string to_base64(const void* data, std::size_t size)
{
    std::string out;
    out.resize(boost::beast::detail::base64::encoded_size(size));
    out.resize(boost::beast::detail::base64::encode(out.data(), data, size));
    return out;
}

std::string from_base64(const std::string& text)
{
    std::string raw;
    raw.resize(boost::beast::detail::base64::decoded_size(text.size()));
    const auto r = boost::beast::detail::base64::decode(raw.data(), text.data(), text.size());
    if (r.second != text.size())
        throw std::runtime_error("mesh data is not valid base64");
    raw.resize(r.first);
    return raw;
}

PresetCollection* collection_by_name(PresetBundle& bundle, const std::string& name)
{
    if (name == "prints")
        return &bundle.prints;
    if (name == "printers")
        return &static_cast<PresetCollection&>(bundle.printers);
    if (name == "filaments")
        return &bundle.filaments;
    if (name == "sla_prints")
        return &bundle.sla_prints;
    if (name == "sla_materials")
        return &bundle.sla_materials;
    return nullptr;
}

constexpr const char* k_collections[] = {"prints", "printers", "filaments", "sla_prints", "sla_materials"};

json volume_json(ModelVolume& volume)
{
    const TriangleMesh& mesh = volume.mesh();
    return json{
        {"id", volume.id().id},
        {"name", volume.name},
        {"type", static_cast<int>(volume.type())},
        {"model_part", volume.is_model_part()},
        {"modifier", volume.is_modifier()},
        {"negative", volume.is_negative_volume()},
        {"support_enforcer", volume.is_support_enforcer()},
        {"support_blocker", volume.is_support_blocker()},
        {"support_modifier", volume.is_support_modifier()},
        {"precise_seam", volume.is_precise_seam()},
        {"precise_seam_strong", volume.is_precise_seam_strong()},
        {"precise_seam_weak", volume.is_precise_seam_weak()},
        {"extruder", volume.extruder_id()},
        {"offset", vec3(volume.get_offset())},
        {"rotation", vec3(volume.get_rotation())},
        {"scale", vec3(volume.get_scaling_factor())},
        {"mirror", vec3(volume.get_mirror())},
        {"matrix", matrix(volume.get_matrix())},
        {"facets", mesh.facets_count()},
        {"volume", mesh.stats().volume},
        {"manifold", mesh.stats().manifold()},
        {"mesh_errors", volume.get_repaired_errors_count()},
        {"painted",
         {{"support", volume.is_fdm_support_painted()},
          {"seam", volume.is_seam_painted()},
          {"mm", volume.is_mm_painted()},
          {"fuzzy_skin", volume.is_fuzzy_skin_painted()},
          {"inset", volume.is_inset_painted()},
          {"open_top", volume.is_open_top_painted()}}},
        {"bbox", bbox(bbox_from_stats(mesh.stats()))},
        {"config", config_json(volume.config.get())},
    };
}

json instance_json(const ModelObject& object, ModelInstance& instance)
{
    const Geometry::Transformation& assemble = instance.get_assemble_transformation();
    return json{
        {"id", instance.id().id},
        {"printable", instance.printable},
        {"is_printable", instance.is_printable()},
        {"offset", vec3(instance.get_offset())},
        {"rotation", vec3(instance.get_rotation())},
        {"scale", vec3(instance.get_scaling_factor())},
        {"mirror", vec3(instance.get_mirror())},
        {"matrix", matrix(instance.get_matrix())},
        {"left_handed", instance.is_left_handed()},
        {"assemble_initialized", instance.is_assemble_initialized()},
        {"assemble_offset", vec3(assemble.get_offset())},
        {"assemble_rotation", vec3(assemble.get_rotation())},
        {"assemble_matrix", matrix(assemble.get_matrix())},
        {"offset_to_assembly", vec3(instance.get_offset_to_assembly())},
        {"bbox", bbox(object.instance_bounding_box(instance))},
    };
}

json object_json(ModelObject& object)
{
    json volumes = json::array();
    for (ModelVolume* volume : object.volumes) {
        if (volume != nullptr && volumes.size() < k_max_volumes_per_object)
            volumes.push_back(volume_json(*volume));
    }
    json instances = json::array();
    for (ModelInstance* instance : object.instances) {
        if (instance != nullptr && instances.size() < k_max_instances_per_object)
            instances.push_back(instance_json(object, *instance));
    }
    const bool has_instances = !object.instances.empty();
    return json{
        {"id", object.id().id},
        {"name", object.name},
        {"module_name", object.module_name},
        {"input_file", object.input_file},
        {"printable", object.printable},
        {"facets", object.facets_count()},
        {"parts", object.parts_count()},
        {"materials", object.materials_count()},
        {"mesh_errors", object.get_repaired_errors_count()},
        {"multiparts", object.is_multiparts()},
        {"cut", object.is_cut()},
        {"custom_layering", object.has_custom_layering()},
        {"painted",
         {{"support", object.is_fdm_support_painted()},
          {"seam", object.is_seam_painted()},
          {"mm", object.is_mm_painted()},
          {"fuzzy_skin", object.is_fuzzy_skin_painted()},
          {"inset", object.is_inset_painted()},
          {"open_top", object.is_open_top_painted()}}},
        // min_z/max_z/bounding_box need an instance: an object without one reports 0 / undefined.
        {"min_z", has_instances ? object.min_z() : 0.0},
        {"max_z", has_instances ? object.max_z() : 0.0},
        {"bbox", has_instances ? bbox(object.bounding_box_exact()) : bbox(BoundingBoxf3())},
        {"raw_bbox", bbox(object.raw_mesh_bounding_box())},
        {"config", config_json(object.config.get())},
        {"volumes", std::move(volumes)},
        {"volumes_omitted", object.volumes.size() - std::min(object.volumes.size(), k_max_volumes_per_object)},
        {"instances", std::move(instances)},
        {"instances_omitted", object.instances.size() - std::min(object.instances.size(), k_max_instances_per_object)},
    };
}

void filter_paths(json& node, const std::function<std::string(const std::string&)>& filter)
{
    if (node.is_array()) {
        for (json& child : node)
            filter_paths(child, filter);
        return;
    }
    if (!node.is_object())
        return;
    for (auto it = node.begin(); it != node.end(); ++it) {
        if (it.key() == "config")
            continue; // serialized option values, never a snapshot path field
        if ((it.key() == "file" || it.key() == "input_file") && it.value().is_string())
            it.value() = filter(it.value().get<std::string>());
        else
            filter_paths(it.value(), filter);
    }
}

} // namespace

bool is_secret_config_key(const std::string& key)
{
    // PresetBundle::full_config_secure() erases these; a hosted plugin never sees them either.
    if (is_printer_identity_key(key))
        return true;
    static const char* const k_parts[] = {"password", "apikey", "api_key", "token", "secret", "access_code"};
    for (const char* part : k_parts)
        if (key.find(part) != std::string::npos)
            return true;
    return false;
}

json config_json(const ConfigBase& config)
{
    json out = json::object();
    for (const std::string& key : config.keys()) {
        if (!is_secret_config_key(key))
            out[key] = config.opt_serialize(key);
    }
    return out;
}

json model_json(Model& model)
{
    json objects = json::array();
    for (ModelObject* object : model.objects) {
        if (object != nullptr && objects.size() < k_max_objects)
            objects.push_back(object_json(*object));
    }
    const bool any = !model.objects.empty();
    json       out{
        {"id", model.id().id},
        {"material_count", model.materials.size()},
        {"plate_index", model.curr_plate_index},
        {"designer", model.design_info ? model.design_info->Designer : std::string()},
        {"design_id", model.stl_design_id},
        {"max_z", any ? model.max_z() : 0.0},
        {"painted",
         {{"support", model.is_fdm_support_painted()},
          {"seam", model.is_seam_painted()},
          {"mm", model.is_mm_painted()},
          {"fuzzy_skin", model.is_fuzzy_skin_painted()},
          {"inset", model.is_inset_painted()},
          {"open_top", model.is_open_top_painted()}}},
        {"bbox", any ? bbox(model.bounding_box_exact()) : bbox(BoundingBoxf3())},
        {"bbox_approx", any ? bbox(model.bounding_box_approx()) : bbox(BoundingBoxf3())},
        {"objects", std::move(objects)},
        {"objects_omitted", model.objects.size() - std::min(model.objects.size(), k_max_objects)},
    };
    return out;
}

json mesh_json(Model& model, std::uint64_t object_id, std::uint64_t volume_id)
{
    for (const ModelObject* object : model.objects) {
        if (object == nullptr || object->id().id != object_id)
            continue;
        for (const ModelVolume* volume : object->volumes) {
            if (volume == nullptr || volume->id().id != volume_id)
                continue;
            const indexed_triangle_set& its = volume->mesh().its;
            static_assert(sizeof(stl_vertex) == 3 * sizeof(float), "packed vertex");
            static_assert(sizeof(stl_triangle_vertex_indices) == 3 * sizeof(std::int32_t), "packed triangle");
            const std::size_t raw = its.vertices.size() * sizeof(stl_vertex) + its.indices.size() * sizeof(stl_triangle_vertex_indices);
            if (boost::beast::detail::base64::encoded_size(raw) > k_max_snapshot_bytes)
                throw std::runtime_error("this part's mesh (" + std::to_string(its.indices.size()) +
                                         " triangles) is too large to send to a sandboxed plugin");
            return json{
                {"vertex_count", its.vertices.size()},
                {"triangle_count", its.indices.size()},
                {"vertices", to_base64(its.vertices.data(), its.vertices.size() * sizeof(stl_vertex))},
                {"triangles", to_base64(its.indices.data(), its.indices.size() * sizeof(stl_triangle_vertex_indices))},
            };
        }
    }
    throw std::runtime_error("the part is no longer in the model (call orca.host.model() again)");
}

std::shared_ptr<TriangleMesh> mesh_from_json(const json& mesh)
{
    if (!mesh.is_object() || !mesh.contains("vertices") || !mesh.contains("triangles") || !mesh["vertices"].is_string() ||
        !mesh["triangles"].is_string())
        throw std::runtime_error("malformed mesh from EdgeSlicer");
    const std::string vertices  = from_base64(mesh["vertices"].get<std::string>());
    const std::string triangles = from_base64(mesh["triangles"].get<std::string>());
    if (vertices.size() % sizeof(stl_vertex) != 0 || triangles.size() % sizeof(stl_triangle_vertex_indices) != 0)
        throw std::runtime_error("malformed mesh from EdgeSlicer");
    indexed_triangle_set its;
    its.vertices.resize(vertices.size() / sizeof(stl_vertex));
    its.indices.resize(triangles.size() / sizeof(stl_triangle_vertex_indices));
    if (!vertices.empty())
        std::memcpy(its.vertices.data(), vertices.data(), vertices.size());
    if (!triangles.empty())
        std::memcpy(its.indices.data(), triangles.data(), triangles.size());
    const auto n = static_cast<std::int64_t>(its.vertices.size());
    for (const stl_triangle_vertex_indices& t : its.indices)
        for (int k = 0; k < 3; ++k)
            if (t[k] < 0 || t[k] >= n)
                throw std::runtime_error("malformed mesh from EdgeSlicer (index out of range)");
    return std::make_shared<TriangleMesh>(std::move(its));
}

json preset_json(const Preset& preset)
{
    return json{
        {"type", static_cast<int>(preset.type)},
        {"name", preset.name},
        {"alias", preset.alias},
        {"file", preset.file},
        {"label", preset.label(false)},
        {"label_no_alias", preset.label(true)},
        {"is_default", preset.is_default},
        {"is_external", preset.is_external},
        {"is_system", preset.is_system},
        {"is_visible", preset.is_visible},
        {"is_dirty", preset.is_dirty},
        {"is_compatible", preset.is_compatible},
        {"is_project_embedded", preset.is_project_embedded},
        {"is_user", preset.is_user()},
        {"config", config_json(preset.config)},
    };
}

json bundle_json(PresetBundle& bundle)
{
    json collections = json::object();
    for (const char* name : k_collections) {
        PresetCollection& c     = *collection_by_name(bundle, name);
        const bool        selected = c.get_selected_idx() < c.size();
        json              names = json::array();
        for (const Preset& p : c.get_presets())
            names.push_back(p.name);
        collections[name] = json{
            {"size", c.size()},
            {"names", std::move(names)},
            // A collection with nothing selected (the SLA ones in an FFF bundle) has no selected preset.
            {"selected_name", selected ? c.get_selected_preset_name() : std::string()},
            {"selected", selected ? preset_json(std::as_const(c).get_selected_preset()) : json(nullptr)},
            {"edited", preset_json(c.get_edited_preset())},
        };
    }
    json slots = json::array();
    for (const std::string& name : bundle.filament_presets) {
        const Preset* p = bundle.filaments.find_preset(name);
        slots.push_back(p == nullptr ? json(nullptr) : preset_json(*p));
    }
    return json{
        {"collections", std::move(collections)},
        {"filament_preset_names", bundle.filament_presets},
        {"filament_slots", std::move(slots)},
        {"full_config", config_json(bundle.full_config())},
    };
}

json bundle_preset_json(PresetBundle& bundle, const json& args)
{
    const std::string name = args.is_object() && args.contains("collection") && args["collection"].is_string() ?
                                 args["collection"].get<std::string>() :
                                 std::string();
    PresetCollection* c = collection_by_name(bundle, name);
    if (c == nullptr)
        throw std::invalid_argument("unknown preset collection '" + name + "'");
    if (args.contains("name") && args["name"].is_string()) {
        const Preset* p = c->find_preset(args["name"].get<std::string>());
        if (p == nullptr)
            return json{{"found", false}};
        return json{{"found", true}, {"preset", preset_json(*p)}};
    }
    if (args.contains("index") && args["index"].is_number_integer() && args["index"].get<std::int64_t>() >= 0) {
        const std::size_t index = static_cast<std::size_t>(args["index"].get<std::int64_t>());
        if (index >= c->size())
            throw std::invalid_argument("preset index out of range");
        return json{{"found", true}, {"preset", preset_json(c->preset(index))}};
    }
    throw std::invalid_argument("a preset is asked for by name or by index");
}

void apply_path_filter(json& snapshot, const std::function<std::string(const std::string&)>& filter) { filter_paths(snapshot, filter); }

void check_size(const json& snapshot, const char* what)
{
    if (snapshot.dump().size() > k_max_snapshot_bytes)
        throw std::runtime_error(std::string(what) + " is too large to send to a sandboxed plugin");
}

} // namespace Slic3r::host_snapshot
