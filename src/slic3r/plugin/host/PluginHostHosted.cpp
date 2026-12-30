// orca.host model and preset reads for a plugin in edge-plugin-host (2026-12-01).
//
// The helper has no wx application, Plater or PresetBundle of its own. host.model() and
// host.preset_bundle() there ask EdgeSlicer for a snapshot (PluginHostSnapshot.hpp) and hand the
// plugin these Hosted* classes, which answer the same methods as the in-process Model / ModelObject /
// ModelVolume / ModelInstance / PresetBundle / PresetCollection / Preset bindings from that snapshot.
// Leaves stay the real types where the snapshot carries all they need: BoundingBox, TriangleMesh
// (fetched per part on first mesh()), ModelVolumeType and PresetType.
//
// Read-only like the in-process API: preset writes stay refused by orca.host.preset.*.

#include "PluginHostBindings.hpp"
#include "PluginHostSnapshot.hpp"
#include "slic3r/plugin/PluginBindingUtils.hpp"
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>
#include <pybind11/pytypes.h>
#include <pybind11/stl.h>

#include <libslic3r/BoundingBox.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/Preset.hpp>
#include <libslic3r/TriangleMesh.hpp>

#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;
using json   = nlohmann::json;

namespace Slic3r {
namespace {

// One snapshot as EdgeSlicer sent it, shared by every proxy made from it, plus the part meshes
// fetched so far.
struct HostedSnapshot
{
    explicit HostedSnapshot(json d) : data(std::move(d)) {}
    const json                                              data;
    std::mutex                                              mutex;
    std::map<std::uint64_t, std::shared_ptr<TriangleMesh>> meshes;
};

struct HostedRef
{
    std::shared_ptr<HostedSnapshot> snap;
    const json*                     node = nullptr;

    const json& at(const char* key) const
    {
        auto it = node->find(key);
        if (it == node->end())
            throw std::runtime_error(std::string("EdgeSlicer's snapshot has no '") + key + "'");
        return *it;
    }
    bool               flag(const char* key) const { return node->value(key, false); }
    std::string        text(const char* key) const { return node->value(key, std::string()); }
    double             number(const char* key) const { return node->value(key, 0.0); }
    std::uint64_t      id() const { return node->value("id", std::uint64_t(0)); }
    const json&        list(const char* key) const { return at(key); }
    HostedRef          child(const char* key, std::size_t index, const char* what) const
    {
        const json& items = list(key);
        if (index >= items.size())
            throw py::index_error(std::string(what) + " index out of range");
        return HostedRef{snap, &items[index]};
    }
};

struct HostedModel : HostedRef {};
struct HostedModelObject : HostedRef { std::uint64_t object_id = 0; };
struct HostedModelVolume : HostedRef { std::uint64_t object_id = 0; };
struct HostedModelInstance : HostedRef {};

py::tuple tuple3(const json& v)
{
    if (!v.is_array() || v.size() != 3)
        return py::make_tuple(0.0, 0.0, 0.0);
    return py::make_tuple(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

Vec3d vec3(const json& v)
{
    if (!v.is_array() || v.size() != 3)
        return Vec3d::Zero();
    return Vec3d(v[0].get<double>(), v[1].get<double>(), v[2].get<double>());
}

BoundingBoxf3 bbox(const json& b)
{
    if (!b.is_object() || !b.value("defined", false))
        return BoundingBoxf3();
    return BoundingBoxf3(vec3(b.value("min", json())), vec3(b.value("max", json())));
}

py::object matrix(const json& m)
{
    Transform3d t = Transform3d::Identity();
    if (m.is_array() && m.size() == 16)
        for (int i = 0; i < 4; ++i)
            for (int j = 0; j < 4; ++j)
                t.matrix()(i, j) = m[i * 4 + j].get<double>();
    return mat4_to_numpy(t);
}

std::vector<std::string> config_keys(const json& config)
{
    std::vector<std::string> keys;
    if (config.is_object())
        for (auto it = config.begin(); it != config.end(); ++it)
            keys.push_back(it.key());
    return keys;
}

py::object config_value(const json& config, const std::string& key)
{
    if (!config.is_object())
        return py::none();
    auto it = config.find(key);
    if (it == config.end() || !it->is_string())
        return py::none();
    return py::cast(it->get<std::string>());
}

bool painted(const HostedRef& ref, const char* kind) { return ref.at("painted").value(kind, false); }

template<class T> T make_ref(const HostedRef& ref)
{
    T out;
    out.snap = ref.snap;
    out.node = ref.node;
    return out;
}

HostedModelObject object_ref(const HostedRef& ref)
{
    HostedModelObject o = make_ref<HostedModelObject>(ref);
    o.object_id         = ref.id();
    return o;
}

HostedModelVolume volume_ref(const HostedModelObject& parent, std::size_t index)
{
    HostedModelVolume v = make_ref<HostedModelVolume>(parent.child("volumes", index, "volume"));
    v.object_id         = parent.object_id;
    return v;
}

std::shared_ptr<TriangleMesh> volume_mesh(const HostedModelVolume& volume)
{
    const std::uint64_t volume_id = volume.id();
    {
        std::lock_guard<std::mutex> lock(volume.snap->mutex);
        auto it = volume.snap->meshes.find(volume_id);
        if (it != volume.snap->meshes.end())
            return it->second;
    }
    // call_host lets go of the GIL while EdgeSlicer answers.
    const json reply = plugin_ipc::call_host("host.model.mesh", json{{"object_id", volume.object_id}, {"volume_id", volume_id}});
    std::shared_ptr<TriangleMesh> mesh = host_snapshot::mesh_from_json(reply);
    std::lock_guard<std::mutex> lock(volume.snap->mutex);
    return volume.snap->meshes.emplace(volume_id, std::move(mesh)).first->second;
}

// ---- presets ------------------------------------------------------------------------------------

struct HostedPreset
{
    std::shared_ptr<const json> data;
    const json& at(const char* key) const { return data->at(key); }
};

struct HostedPresetBundle
{
    std::shared_ptr<const json> data;
};

struct HostedPresetCollection
{
    std::shared_ptr<const json> bundle;
    std::string                 key;
    const json& at(const char* field) const { return bundle->at("collections").at(key).at(field); }
};

HostedPreset preset_of(const json& p) { return HostedPreset{std::make_shared<const json>(p)}; }

py::object fetch_preset(const HostedPresetCollection& c, json args)
{
    args["collection"] = c.key;
    const json reply   = plugin_ipc::call_host("host.preset_bundle.preset", args);
    if (!reply.value("found", false))
        return py::none();
    return py::cast(preset_of(reply.at("preset")));
}

// None when nothing is selected in the collection (the SLA ones in an FFF bundle).
py::object selected_of(const HostedPresetCollection& c)
{
    const json& p = c.at("selected");
    return p.is_object() ? py::cast(preset_of(p)) : py::none();
}

HostedPresetCollection collection(const HostedPresetBundle& b, const char* key) { return HostedPresetCollection{b.data, key}; }

} // namespace

py::object host_bindings::hosted_model()
{
    auto snap = std::make_shared<HostedSnapshot>(plugin_ipc::call_host("host.model"));
    HostedModel m;
    m.snap = snap;
    m.node = &snap->data;
    return py::cast(std::move(m));
}

py::object host_bindings::hosted_preset_bundle()
{
    return py::cast(HostedPresetBundle{std::make_shared<const json>(plugin_ipc::call_host("host.preset_bundle"))});
}

void host_bindings::register_hosted(py::module_& host)
{
    py::class_<HostedModelVolume>(host, "AppModelVolume", "A ModelVolume read from EdgeSlicer by a sandboxed plugin.")
        .def("id", [](const HostedModelVolume& r) { return r.id(); })
        .def_property_readonly("name", [](const HostedModelVolume& v) { return v.text("name"); })
        .def("type", [](const HostedModelVolume& v) { return static_cast<ModelVolumeType>(v.at("type").get<int>()); })
        .def("is_model_part", [](const HostedModelVolume& v) { return v.flag("model_part"); })
        .def("is_modifier", [](const HostedModelVolume& v) { return v.flag("modifier"); })
        .def("is_negative_volume", [](const HostedModelVolume& v) { return v.flag("negative"); })
        .def("is_support_enforcer", [](const HostedModelVolume& v) { return v.flag("support_enforcer"); })
        .def("is_support_blocker", [](const HostedModelVolume& v) { return v.flag("support_blocker"); })
        .def("is_support_modifier", [](const HostedModelVolume& v) { return v.flag("support_modifier"); })
        .def("is_precise_seam", [](const HostedModelVolume& v) { return v.flag("precise_seam"); })
        .def("is_precise_seam_strong", [](const HostedModelVolume& v) { return v.flag("precise_seam_strong"); })
        .def("is_precise_seam_weak", [](const HostedModelVolume& v) { return v.flag("precise_seam_weak"); })
        .def("extruder_id", [](const HostedModelVolume& v) { return v.node->value("extruder", -1); })
        .def("offset", [](const HostedModelVolume& v) { return tuple3(v.at("offset")); })
        .def("rotation", [](const HostedModelVolume& v) { return tuple3(v.at("rotation")); })
        .def("scaling_factor", [](const HostedModelVolume& v) { return tuple3(v.at("scale")); })
        .def("mirror", [](const HostedModelVolume& v) { return tuple3(v.at("mirror")); })
        .def("matrix", [](const HostedModelVolume& v) { return matrix(v.at("matrix")); },
             "Volume-to-object 4x4 float64 affine matrix (copy). Requires numpy.")
        .def("facets_count", [](const HostedModelVolume& v) { return v.node->value("facets", std::size_t(0)); })
        .def("volume", [](const HostedModelVolume& v) { return v.number("volume"); })
        .def("bounding_box", [](const HostedModelVolume& v) { return bbox(v.at("bbox")); })
        .def("is_manifold", [](const HostedModelVolume& v) { return v.flag("manifold"); })
        .def("mesh", &volume_mesh, "The part's TriangleMesh (local coordinates), fetched from EdgeSlicer on first use.")
        .def("mesh_errors_count", [](const HostedModelVolume& v) { return v.node->value("mesh_errors", 0); })
        .def("is_fdm_support_painted", [](const HostedModelVolume& v) { return painted(v, "support"); })
        .def("is_seam_painted", [](const HostedModelVolume& v) { return painted(v, "seam"); })
        .def("is_mm_painted", [](const HostedModelVolume& v) { return painted(v, "mm"); })
        .def("is_fuzzy_skin_painted", [](const HostedModelVolume& v) { return painted(v, "fuzzy_skin"); })
        .def("is_inset_painted", [](const HostedModelVolume& v) { return painted(v, "inset"); })
        .def("is_open_top_painted", [](const HostedModelVolume& v) { return painted(v, "open_top"); })
        .def("config_keys", [](const HostedModelVolume& v) { return config_keys(v.at("config")); })
        .def("config_value", [](const HostedModelVolume& v, const std::string& key) { return config_value(v.at("config"), key); });

    py::class_<HostedModelInstance>(host, "AppModelInstance", "A ModelInstance read from EdgeSlicer by a sandboxed plugin.")
        .def("id", [](const HostedModelInstance& r) { return r.id(); })
        .def_property_readonly("printable", [](const HostedModelInstance& i) { return i.flag("printable"); })
        .def("is_printable", [](const HostedModelInstance& i) { return i.flag("is_printable"); })
        .def("offset", [](const HostedModelInstance& i) { return tuple3(i.at("offset")); })
        .def("rotation", [](const HostedModelInstance& i) { return tuple3(i.at("rotation")); })
        .def("scaling_factor", [](const HostedModelInstance& i) { return tuple3(i.at("scale")); })
        .def("mirror", [](const HostedModelInstance& i) { return tuple3(i.at("mirror")); })
        .def("matrix", [](const HostedModelInstance& i) { return matrix(i.at("matrix")); },
             "Object-to-world 4x4 float64 affine matrix (copy). Requires numpy.")
        .def("is_left_handed", [](const HostedModelInstance& i) { return i.flag("left_handed"); })
        .def("is_assemble_initialized", [](const HostedModelInstance& i) { return i.flag("assemble_initialized"); })
        .def("assemble_offset", [](const HostedModelInstance& i) { return tuple3(i.at("assemble_offset")); })
        .def("assemble_rotation", [](const HostedModelInstance& i) { return tuple3(i.at("assemble_rotation")); })
        .def("assemble_matrix", [](const HostedModelInstance& i) { return matrix(i.at("assemble_matrix")); },
             "Assemble-view 4x4 float64 affine matrix (copy). Requires numpy.")
        .def("offset_to_assembly", [](const HostedModelInstance& i) { return tuple3(i.at("offset_to_assembly")); })
        .def("bounding_box", [](const HostedModelInstance& i) { return bbox(i.at("bbox")); });

    py::class_<HostedModelObject>(host, "AppModelObject", "A ModelObject read from EdgeSlicer by a sandboxed plugin.")
        .def("id", [](const HostedModelObject& r) { return r.id(); })
        .def_property_readonly("name", [](const HostedModelObject& o) { return o.text("name"); })
        .def_property_readonly("module_name", [](const HostedModelObject& o) { return o.text("module_name"); })
        .def_property_readonly("input_file", [](const HostedModelObject& o) { return o.text("input_file"); })
        .def_property_readonly("printable", [](const HostedModelObject& o) { return o.flag("printable"); })
        .def("instance_count", [](const HostedModelObject& o) { return o.list("instances").size(); })
        .def("volume_count", [](const HostedModelObject& o) { return o.list("volumes").size(); })
        .def("instances", [](const HostedModelObject& o) {
            py::list out;
            for (std::size_t i = 0; i < o.list("instances").size(); ++i)
                out.append(py::cast(make_ref<HostedModelInstance>(o.child("instances", i, "instance"))));
            return out;
        })
        .def("instance", [](const HostedModelObject& o, std::size_t index) {
            return make_ref<HostedModelInstance>(o.child("instances", index, "instance"));
        })
        .def("volumes", [](const HostedModelObject& o) {
            py::list out;
            for (std::size_t i = 0; i < o.list("volumes").size(); ++i)
                out.append(py::cast(volume_ref(o, i)));
            return out;
        })
        .def("volume", [](const HostedModelObject& o, std::size_t index) { return volume_ref(o, index); })
        .def("bounding_box", [](const HostedModelObject& o) { return bbox(o.at("bbox")); })
        .def("raw_mesh_bounding_box", [](const HostedModelObject& o) { return bbox(o.at("raw_bbox")); })
        .def("min_z", [](const HostedModelObject& o) { return o.number("min_z"); })
        .def("max_z", [](const HostedModelObject& o) { return o.number("max_z"); })
        .def("facets_count", [](const HostedModelObject& o) { return o.node->value("facets", std::size_t(0)); })
        .def("parts_count", [](const HostedModelObject& o) { return o.node->value("parts", std::size_t(0)); })
        .def("materials_count", [](const HostedModelObject& o) { return o.node->value("materials", std::size_t(0)); })
        .def("mesh_errors_count", [](const HostedModelObject& o) { return o.node->value("mesh_errors", 0); })
        .def("is_multiparts", [](const HostedModelObject& o) { return o.flag("multiparts"); })
        .def("is_cut", [](const HostedModelObject& o) { return o.flag("cut"); })
        .def("has_custom_layering", [](const HostedModelObject& o) { return o.flag("custom_layering"); })
        .def("is_fdm_support_painted", [](const HostedModelObject& o) { return painted(o, "support"); })
        .def("is_seam_painted", [](const HostedModelObject& o) { return painted(o, "seam"); })
        .def("is_mm_painted", [](const HostedModelObject& o) { return painted(o, "mm"); })
        .def("is_fuzzy_skin_painted", [](const HostedModelObject& o) { return painted(o, "fuzzy_skin"); })
        .def("is_inset_painted", [](const HostedModelObject& o) { return painted(o, "inset"); })
        .def("is_open_top_painted", [](const HostedModelObject& o) { return painted(o, "open_top"); })
        .def("config_keys", [](const HostedModelObject& o) { return config_keys(o.at("config")); })
        .def("config_value", [](const HostedModelObject& o, const std::string& key) { return config_value(o.at("config"), key); });

    py::class_<HostedModel>(host, "AppModel",
                            "The plater's model read from EdgeSlicer by a sandboxed plugin (a snapshot; call "
                            "orca.host.model() again for a fresh one).")
        .def("id", [](const HostedModel& r) { return r.id(); })
        .def("object_count", [](const HostedModel& m) { return m.list("objects").size(); })
        .def("object", [](const HostedModel& m, std::size_t index) { return object_ref(m.child("objects", index, "model object")); })
        .def("objects", [](const HostedModel& m) {
            py::list out;
            for (std::size_t i = 0; i < m.list("objects").size(); ++i)
                out.append(py::cast(object_ref(m.child("objects", i, "model object"))));
            return out;
        })
        .def("objects_omitted", [](const HostedModel& m) { return m.node->value("objects_omitted", std::size_t(0)); },
             "Objects left out of this snapshot (a scene over the hosted limit). 0 in-process.")
        .def("bounding_box", [](const HostedModel& m) { return bbox(m.at("bbox")); })
        .def("bounding_box_approx", [](const HostedModel& m) { return bbox(m.at("bbox_approx")); })
        .def("max_z", [](const HostedModel& m) { return m.number("max_z"); })
        .def("material_count", [](const HostedModel& m) { return m.node->value("material_count", std::size_t(0)); })
        .def("is_fdm_support_painted", [](const HostedModel& m) { return painted(m, "support"); })
        .def("is_seam_painted", [](const HostedModel& m) { return painted(m, "seam"); })
        .def("is_mm_painted", [](const HostedModel& m) { return painted(m, "mm"); })
        .def("is_fuzzy_skin_painted", [](const HostedModel& m) { return painted(m, "fuzzy_skin"); })
        .def("is_inset_painted", [](const HostedModel& m) { return painted(m, "inset"); })
        .def("is_open_top_painted", [](const HostedModel& m) { return painted(m, "open_top"); })
        .def("current_plate_index", [](const HostedModel& m) { return m.node->value("plate_index", 0); })
        .def("designer", [](const HostedModel& m) { return m.text("designer"); })
        .def("design_id", [](const HostedModel& m) { return m.text("design_id"); });

    py::class_<HostedPreset>(host, "AppPreset", "A Preset read from EdgeSlicer by a sandboxed plugin.")
        .def_property_readonly("type", [](const HostedPreset& p) { return static_cast<Preset::Type>(p.at("type").get<int>()); })
        .def_property_readonly("name", [](const HostedPreset& p) { return p.data->value("name", std::string()); })
        .def_property_readonly("alias", [](const HostedPreset& p) { return p.data->value("alias", std::string()); })
        .def_property_readonly("file", [](const HostedPreset& p) { return p.data->value("file", std::string()); })
        .def_property_readonly("bundle_id", [](const HostedPreset&) { return std::string(); },
                               "Orca preset bundles are not part of this Edge build: always empty.")
        .def_property_readonly("is_default", [](const HostedPreset& p) { return p.data->value("is_default", false); })
        .def_property_readonly("is_external", [](const HostedPreset& p) { return p.data->value("is_external", false); })
        .def_property_readonly("is_system", [](const HostedPreset& p) { return p.data->value("is_system", false); })
        .def_property_readonly("is_visible", [](const HostedPreset& p) { return p.data->value("is_visible", true); })
        .def_property_readonly("is_dirty", [](const HostedPreset& p) { return p.data->value("is_dirty", false); })
        .def_property_readonly("is_compatible", [](const HostedPreset& p) { return p.data->value("is_compatible", true); })
        .def_property_readonly("is_project_embedded", [](const HostedPreset& p) { return p.data->value("is_project_embedded", false); })
        .def("is_user", [](const HostedPreset& p) { return p.data->value("is_user", false); })
        .def("is_from_bundle", [](const HostedPreset&) { return false; })
        .def("label", [](const HostedPreset& p, bool no_alias) {
            return p.data->value(no_alias ? "label_no_alias" : "label", std::string());
        }, py::arg("no_alias") = false)
        .def("config_keys", [](const HostedPreset& p) { return config_keys(p.at("config")); })
        .def("config_value", [](const HostedPreset& p, const std::string& key) { return config_value(p.at("config"), key); });

    py::class_<HostedPresetCollection>(host, "AppPresetCollection", "A PresetCollection read from EdgeSlicer by a sandboxed plugin.")
        .def("size", [](const HostedPresetCollection& c) { return c.at("size").get<std::size_t>(); })
        .def("get_selected_preset", [](const HostedPresetCollection& c) { return selected_of(c); })
        .def("selected_preset", [](const HostedPresetCollection& c) { return selected_of(c); })
        .def("get_selected_preset_name", [](const HostedPresetCollection& c) { return c.at("selected_name").get<std::string>(); })
        .def("selected_preset_name", [](const HostedPresetCollection& c) { return c.at("selected_name").get<std::string>(); })
        .def("get_edited_preset", [](const HostedPresetCollection& c) { return preset_of(c.at("edited")); })
        .def("edited_preset", [](const HostedPresetCollection& c) { return preset_of(c.at("edited")); })
        .def("preset", [](const HostedPresetCollection& c, std::size_t index) -> py::object {
            if (index >= c.at("size").get<std::size_t>())
                throw py::index_error("preset index out of range");
            return fetch_preset(c, json{{"index", index}});
        })
        .def("find_preset", [](const HostedPresetCollection& c, const std::string& name) -> py::object {
            // The selected preset as saved is already in the snapshot; any other comes on demand.
            if (!name.empty() && name == c.at("selected_name").get<std::string>() && c.at("selected").is_object())
                return py::cast(preset_of(c.at("selected")));
            return fetch_preset(c, json{{"name", name}});
        })
        .def("preset_names", [](const HostedPresetCollection& c) { return c.at("names").get<std::vector<std::string>>(); });

    py::class_<HostedPresetBundle>(host, "AppPresetBundle",
                                   "The preset bundle read from EdgeSlicer by a sandboxed plugin (a snapshot; print-host "
                                   "credentials are left out).")
        .def_property_readonly("prints", [](const HostedPresetBundle& b) { return collection(b, "prints"); })
        .def_property_readonly("printers", [](const HostedPresetBundle& b) { return collection(b, "printers"); })
        .def_property_readonly("filaments", [](const HostedPresetBundle& b) { return collection(b, "filaments"); })
        .def_property_readonly("sla_prints", [](const HostedPresetBundle& b) { return collection(b, "sla_prints"); })
        .def_property_readonly("sla_materials", [](const HostedPresetBundle& b) { return collection(b, "sla_materials"); })
        .def("current_process_preset", [](const HostedPresetBundle& b) { return preset_of(b.data->at("collections").at("prints").at("edited")); })
        .def("current_print_preset", [](const HostedPresetBundle& b) { return preset_of(b.data->at("collections").at("prints").at("edited")); })
        .def("current_printer_preset", [](const HostedPresetBundle& b) { return preset_of(b.data->at("collections").at("printers").at("edited")); })
        .def("current_filament_preset_names", [](const HostedPresetBundle& b) {
            return b.data->at("filament_preset_names").get<std::vector<std::string>>();
        })
        .def("current_filament_presets", [](const HostedPresetBundle& b) {
            py::list out;
            for (const json& p : b.data->at("filament_slots"))
                out.append(p.is_object() ? py::cast(preset_of(p)) : py::none());
            return out;
        })
        .def("full_config_keys", [](const HostedPresetBundle& b) { return config_keys(b.data->at("full_config")); })
        .def("full_config_value", [](const HostedPresetBundle& b, const std::string& key) {
            return config_value(b.data->at("full_config"), key);
        });
}

} // namespace Slic3r
