#pragma once

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/pybind11.h>
#include <nlohmann/json.hpp>

namespace Slic3r {
class Model;
class PresetBundle;
}

// Internal to plugin/host/: the per-domain registrars of the `orca.host`
// surface, one per translation unit, called by PluginHost::RegisterBindings.
namespace Slic3r::host_bindings {

void register_geometry(pybind11::module_& host); // PluginHostGeometry.cpp
void register_mesh(pybind11::module_& host);     // PluginHostMesh.cpp
void register_presets(pybind11::module_& host);  // PluginHostPresets.cpp
void register_model(pybind11::module_& host);    // PluginHostModel.cpp
void register_app(pybind11::module_& host);      // PluginHostApp.cpp
void register_slicing(pybind11::module_& host);  // PluginHostSlicing.cpp
void register_plugin(pybind11::module_& host);   // PluginHost.cpp
void register_hosted(pybind11::module_& host);   // PluginHostHosted.cpp

// In edge-plugin-host: host.model() / host.preset_bundle() as Hosted* snapshots from EdgeSlicer.
pybind11::object hosted_model();
pybind11::object hosted_preset_bundle();

// Test seam: host.model() / host.preset_bundle() copy this pointer instead of the live Plater.
void set_live_model_for_testing(Model* model);
// Tests only: orca.host.plater() and host.plater.state answer without a wx application.
void set_plater_for_testing(bool on);
bool plater_set_for_testing();
void set_live_preset_bundle_for_testing(PresetBundle* bundle);

// JSON snapshots for the out-of-process host. No raw pointers leave the Edge process.
// Each reads the live Plater model / preset bundle on the GUI thread (or the test seam above)
// and throws std::runtime_error when there is none. See PluginHostSnapshot.hpp for the shapes.
nlohmann::json snapshot_model_json();
nlohmann::json snapshot_model_mesh_json(const nlohmann::json& args); // {"object_id", "volume_id"}
nlohmann::json snapshot_preset_bundle_json();
nlohmann::json snapshot_preset_json(const nlohmann::json& args); // {"collection", "name" | "index"}
nlohmann::json snapshot_app_info_json();
nlohmann::json snapshot_gl_info_json(); // {} before the 3D view exists

} // namespace Slic3r::host_bindings

namespace Slic3r {
void register_unported_capability_types(pybind11::module_& module);
}
