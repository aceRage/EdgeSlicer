#pragma once

// Read-only snapshots of the app's model and presets for a plugin running in edge-plugin-host
// (2026-12-01). EdgeSlicer builds them on its GUI thread from the live Plater model and preset
// bundle; the helper reads them through the Hosted* Python classes (PluginHostHosted.cpp). Only
// plain data crosses the channel: numbers, strings and serialized config values, never a pointer.
//
// What is withheld: print-host credentials and other secret config keys (erased, as in
// PresetBundle::full_config_secure), and local paths the plugin's grants do not cover (the
// caller filters them with apply_path_filter after the snapshot).

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace Slic3r {
class ConfigBase;
class Model;
class Preset;
class PresetBundle;
class TriangleMesh;
} // namespace Slic3r

namespace Slic3r::host_snapshot {

// Limits of one model snapshot. Past them the lists are cut and the snapshot says how many were
// left out ("objects_omitted", "volumes_omitted", "instances_omitted").
inline constexpr std::size_t k_max_objects              = 4096;
inline constexpr std::size_t k_max_volumes_per_object   = 1024;
inline constexpr std::size_t k_max_instances_per_object = 1024;
// A snapshot or a mesh larger than this is refused (the IPC frame limit is 16 MiB).
inline constexpr std::size_t k_max_snapshot_bytes = 12u * 1024u * 1024u;

// True for a config key whose value is a credential or a print-host address: never sent.
bool is_secret_config_key(const std::string& key);

// {key: serialized value} of every option, secret keys left out.
nlohmann::json config_json(const ConfigBase& config);

// The model graph with every value the orca.host Model/ModelObject/ModelVolume/ModelInstance
// accessors return. Meshes stay in EdgeSlicer (see mesh_json).
nlohmann::json model_json(Model& model);

// One volume's mesh, looked up by ObjectID: {"vertices": base64 float32 xyz, "triangles":
// base64 int32 abc, "vertex_count", "triangle_count"}. Throws std::runtime_error when the volume
// is gone (the model changed since the snapshot) or the mesh is over k_max_snapshot_bytes.
nlohmann::json mesh_json(Model& model, std::uint64_t object_id, std::uint64_t volume_id);
// Rebuilds the mesh in the helper. Throws std::runtime_error on malformed data.
std::shared_ptr<TriangleMesh> mesh_from_json(const nlohmann::json& mesh);

// One preset: identity, flags, label() with and without alias, and its config.
nlohmann::json preset_json(const Preset& preset);

// The bundle as host.preset_bundle() shows it: per collection (prints, printers, filaments,
// sla_prints, sla_materials) the size, every preset name, the selected name and the selected
// and edited presets in full; the filament slots; full_config. Other presets come on demand
// (bundle_preset_json).
nlohmann::json bundle_json(PresetBundle& bundle);
// {"found": false} or {"found": true, "preset": preset_json}. Args: {"collection", "name"} or
// {"collection", "index"}. Throws std::invalid_argument on a bad collection or index.
nlohmann::json bundle_preset_json(PresetBundle& bundle, const nlohmann::json& args);

// Replace every local path in a model or bundle snapshot (ModelObject.input_file, Preset.file)
// with filter(path); the filter returns an empty string for a path the plugin may not see.
void apply_path_filter(nlohmann::json& snapshot, const std::function<std::string(const std::string&)>& filter);

// Throws std::runtime_error when the snapshot is over k_max_snapshot_bytes.
void check_size(const nlohmann::json& snapshot, const char* what);

} // namespace Slic3r::host_snapshot
