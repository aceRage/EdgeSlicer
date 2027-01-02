#include "PluginHostRpc.hpp"

#include "PluginIpcProtocol.hpp"
#include "PluginLocalhostRelay.hpp"

#include <libslic3r/BoundingBox.hpp>
#include <libslic3r/Model.hpp>
#include <libslic3r/TriangleMesh.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginConfig.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginOpenApi.hpp>
#include <slic3r/plugin/PluginPresetWriteApi.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/host/PluginHostBindings.hpp>
#include <slic3r/plugin/host/PluginHostSnapshot.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/OrcaApiVersion.hpp>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <stdexcept>
#include <unordered_set>

namespace Slic3r::plugin_ipc {
namespace {

const std::unordered_set<std::string>& allowed_methods()
{
    static const std::unordered_set<std::string> k = {
        "host.model",
        "host.model.mesh",
        "host.preset_bundle",
        "host.preset_bundle.preset",
        "host.app_info",
        "host.gl_info",
        "host.plugin.storage",
        plugin_import::k_method_downloads_dir,
        plugin_import::k_method_import_files,
        plugin_open::k_method_open_url,
        plugin_open::k_method_open_path,
        plugin_open::k_method_reveal_path,
        plugin_preset::k_method_begin,
        plugin_preset::k_method_commit,
        plugin_files::k_method_open,
        plugin_files::k_method_folder,
        plugin_files::k_method_rename,
        plugin_files::k_method_remove,
        plugin_files::k_method_stat,
        plugin_files::k_method_slice_list,
        plugin_files::k_method_slice_open,
        plugin_files::k_method_project,
        plugin_files::k_method_copied,
        k_method_capability_config,
        k_method_request_permissions,
        k_method_localhost_http,
        k_method_localhost_stage,
    };
    return k;
}

HostResult deny(std::string message)
{
    HostResult r;
    r.ok    = false;
    r.error = std::move(message);
    return r;
}

bool trust_allows(const std::string& plugin_key, std::string& error)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(plugin_key, descriptor)) {
        error = "plugin is not registered";
        return false;
    }
    const auto state = plugin_trust::evaluate(descriptor);
    if (!state.allowed()) {
        error = plugin_trust::refuse_untrusted_message();
        return false;
    }
    return true;
}

} // namespace

namespace {
// Local paths in a snapshot reach the plugin only where its grants reach (as the project path).
void filter_paths(nlohmann::json& snapshot, const std::string& plugin_key)
{
    host_snapshot::apply_path_filter(snapshot, [&plugin_key](const std::string& path) {
        return PluginHostUi::path_visible_to_plugin(plugin_key, path);
    });
}
} // namespace

std::vector<std::string> host_rpc_methods_for_testing()
{
    std::vector<std::string> out(allowed_methods().begin(), allowed_methods().end());
    for (const std::string& m : PluginHostUi::bridge_methods())
        out.push_back(m);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

namespace {
// The call as run_import takes it, for import_files and for a model file given to open_path. Where the
// files may come from is decided here, from the plugin's saved grants or its mode.
plugin_import::ImportCall import_call(const HostCall& call, const PluginDescriptor& descriptor, const nlohmann::json& args)
{
    plugin_import::ImportCall ic;
    ic.plugin_key      = call.plugin_key;
    ic.plugin_name     = descriptor.name;
    ic.plugin_version  = descriptor.version;
    ic.storage_dir     = boost::filesystem::path(PluginManager::instance().get_storage_dir(call.plugin_key));
    ic.args            = args;
    ic.may_block_on_ui = call.may_block_on_ui;
    ic.during_load     = call.during_load;
    ic.cancelled       = call.cancelled;
    ic.unconfined      = call.unconfined;
    // Without the sandbox: what the plugin can open itself anyway, except EdgeSlicer's secret stores.
    if (call.unconfined)
        ic.may_read = [](const boost::filesystem::path& p) { return !PluginAuditManager::instance().is_denied_path(p); };
    else
        ic.may_read = [key = call.plugin_key](const boost::filesystem::path& p) {
            return PluginAuditManager::instance().saved_grant_covers_path(p) || plugin_files::saved_by_plugin(key, p);
        };
    return ic;
}

// A plugin that was switched off adds nothing more, also when its helper still has a file under way.
bool import_allowed_now(const HostCall& call, std::string& error)
{
    if (call.during_load || PluginManager::instance().is_plugin_loaded(call.plugin_key))
        return true;
    error = std::string(plugin_import::k_refused_prefix) + "the plugin is switched off";
    return false;
}
} // namespace

HostResult handle_host_call(const HostCall& call)
{
    if (call.plugin_key.empty())
        return deny("host_call missing plugin_key");
    if (call.method.empty())
        return deny("host_call missing method");
    const bool bridge = PluginHostUi::is_bridge_method(call.method);
    if (!bridge && allowed_methods().count(call.method) == 0)
        return deny("unknown host method: " + call.method);

    const std::string current = PluginAuditManager::instance().current_plugin();
    if (current.empty() || current != call.plugin_key)
        return deny("host_call plugin_key does not match the active Edge audit context");

    std::string trust_error;
    if (!trust_allows(call.plugin_key, trust_error))
        return deny(trust_error);

    // UI bridge: windows, panels, progress, notifications and plater state, performed here.
    if (bridge)
        return PluginHostUi::handle_bridge_call(call);

    // Localhost relay (owner 2026-12-01): HTTP to granted services on this computer, which the
    // sandboxed helper cannot reach itself on Windows. Checked again in full there.
    if (call.method == k_method_localhost_http || call.method == k_method_localhost_stage) {
        try {
            return handle_localhost_relay(call);
        } catch (const std::exception& ex) {
            return deny(ex.what());
        }
    }

    try {
        HostResult ok;
        ok.ok = true;
        // Read-only snapshots of the app, built on EdgeSlicer's GUI thread (PluginHostSnapshot.hpp).
        // Nothing here changes the model; preset writes go through PluginPresetWriteApi below.
        if (call.method == "host.model") {
            ok.value = host_bindings::snapshot_model_json();
            filter_paths(ok.value, call.plugin_key);
            return ok;
        }
        if (call.method == "host.model.mesh") {
            ok.value = host_bindings::snapshot_model_mesh_json(call.args);
            return ok;
        }
        if (call.method == "host.preset_bundle") {
            ok.value = host_bindings::snapshot_preset_bundle_json();
            filter_paths(ok.value, call.plugin_key);
            return ok;
        }
        if (call.method == "host.preset_bundle.preset") {
            ok.value = host_bindings::snapshot_preset_json(call.args);
            filter_paths(ok.value, call.plugin_key);
            return ok;
        }
        if (call.method == "host.app_info") {
            ok.value = host_bindings::snapshot_app_info_json();
            return ok;
        }
        if (call.method == "host.gl_info") {
            ok.value = host_bindings::snapshot_gl_info_json();
            return ok;
        }
        if (call.method == "host.plugin.storage") {
            const std::string path = PluginManager::instance().get_storage_dir(call.plugin_key);
            if (PluginAuditManager::instance().is_ultranet_plugins_path(boost::filesystem::path(path)))
                return deny("plugin storage must not be the UltraNet plugins folder");
            ok.value = nlohmann::json{{"path", path}};
            return ok;
        }
        if (call.method == plugin_import::k_method_downloads_dir) {
            // <storage>/downloads, created: where a plugin is expected to save what it fetches.
            const boost::filesystem::path dir = boost::filesystem::path(PluginManager::instance().get_storage_dir(call.plugin_key)) / "downloads";
            boost::filesystem::create_directories(dir);
            ok.value = nlohmann::json{{"path", dir.string()}};
            return ok;
        }
        if (call.method == plugin_import::k_method_import_files) {
            // Files the plugin may read onto the plate (tests/design_plugin_downloads.md): checked,
            // copied out, asked about and loaded here; the helper only names them. Also where a file
            // sent to the helper's window or given to "orca-slicer" ends (PluginHandoffWindow.hpp).
            PluginDescriptor descriptor;
            if (!PluginManager::instance().try_get_plugin_descriptor(call.plugin_key, descriptor))
                return deny("plugin is not registered");
            if (std::string off; !import_allowed_now(call, off))
                return deny(off);
            const plugin_import::ImportOutcome outcome = plugin_import::run_import(import_call(call, descriptor, call.args));
            if (!outcome.ok)
                return deny(outcome.error);
            ok.value = outcome.value;
            return ok;
        }
        if (call.method == plugin_open::k_method_open_url || call.method == plugin_open::k_method_open_path ||
            call.method == plugin_open::k_method_reveal_path) {
            // The open shim (PluginOpenApi.hpp): links after the user's yes, files in the plugin's
            // storage or granted folders, never a program. Checked and done here.
            PluginDescriptor descriptor;
            if (!PluginManager::instance().try_get_plugin_descriptor(call.plugin_key, descriptor))
                return deny("plugin is not registered");
            plugin_open::OpenCall oc;
            oc.method          = call.method;
            oc.plugin_key      = call.plugin_key;
            oc.plugin_name     = descriptor.name;
            oc.plugin_version  = descriptor.version;
            oc.storage_dir     = boost::filesystem::path(PluginManager::instance().get_storage_dir(call.plugin_key));
            oc.args            = call.args;
            oc.may_block_on_ui = call.may_block_on_ui;
            oc.during_load     = call.during_load;
            oc.unconfined      = call.unconfined;
            // Unconfined: any path but a secret store (the plugin could open it itself anyway).
            if (call.unconfined)
                oc.grant_covers = [](const boost::filesystem::path& p) { return !PluginAuditManager::instance().is_denied_path(p); };
            else
                oc.grant_covers = [key = call.plugin_key](const boost::filesystem::path& p) {
                    return PluginAuditManager::instance().saved_grant_covers_path(p) || plugin_files::saved_by_plugin(key, p);
                };
            oc.import_files    = [&call, &descriptor](const nlohmann::json& args, nlohmann::json& value, std::string& error) {
                if (!import_allowed_now(call, error))
                    return false;
                const plugin_import::ImportOutcome outcome = plugin_import::run_import(import_call(call, descriptor, args));
                value = outcome.value;
                error = outcome.error;
                return outcome.ok;
            };
            const plugin_open::OpenOutcome outcome = plugin_open::run_open(oc);
            if (!outcome.ok)
                return deny(outcome.error);
            ok.value = outcome.value;
            return ok;
        }
        if (plugin_files::is_files_method(call.method)) {
            // Files in the user's folders and the sliced files (PluginUserFiles.hpp): checked, asked
            // about and opened here; the helper gets a handle that reaches that one file.
            PluginDescriptor descriptor;
            if (!PluginManager::instance().try_get_plugin_descriptor(call.plugin_key, descriptor))
                return deny("plugin is not registered");
            if (std::string off; !import_allowed_now(call, off))
                return deny(off);
            plugin_files::FilesCall fc;
            fc.method          = call.method;
            fc.plugin_key      = call.plugin_key;
            fc.plugin_name     = descriptor.name;
            fc.args            = call.args;
            fc.may_block_on_ui = call.may_block_on_ui;
            fc.during_load     = call.during_load;
            fc.unconfined      = call.unconfined;
            fc.helper_process  = call.helper_process;
            fc.left_out        = call.left_out;
            const plugin_files::FilesOutcome outcome = plugin_files::run_files_call(fc);
            if (!outcome.ok)
                return deny(outcome.error);
            ok.value = outcome.value;
            return ok;
        }
        if (call.method == plugin_preset::k_method_begin || call.method == plugin_preset::k_method_commit) {
            // Preset writes (PluginPresetWriteApi.hpp): consent, key/value checks and the normal
            // selection and edit path, all here; the helper only stages the values.
            PluginDescriptor descriptor;
            if (!PluginManager::instance().try_get_plugin_descriptor(call.plugin_key, descriptor))
                return deny("plugin is not registered");
            plugin_preset::PresetCall pc;
            pc.method          = call.method;
            pc.plugin_key      = call.plugin_key;
            pc.plugin_name     = descriptor.name;
            pc.plugin_version  = descriptor.version;
            pc.args            = call.args;
            pc.may_block_on_ui = call.may_block_on_ui;
            pc.during_load     = call.during_load;
            pc.unconfined      = call.unconfined;
            const plugin_preset::PresetOutcome outcome = plugin_preset::run_preset_call(pc);
            if (!outcome.ok)
                return deny(outcome.error);
            ok.value = outcome.value;
            return ok;
        }
        if (call.method == k_method_capability_config) {
            // get_config()/save_config() of a hosted capability: the global store and the edited
            // preset's override live here (PluginConfig.hpp), for the caller's own capabilities.
            ok.value = handle_capability_config_call(call.plugin_key, call.args);
            return ok;
        }
        if (call.method == k_method_request_permissions) {
            // D3: the plugin asked for permissions while the helper imported it. EdgeSlicer owns
            // the sidecar and the prompt; the helper only relays the request. Honoured only while
            // EdgeSlicer is waiting for that import, never during a run.
            if (!call.during_load)
                return deny("permission requests are only accepted while the plugin is being loaded");
            PluginPermissions requested;
            std::string       parse_error;
            if (!permissions_from_json(call.args, requested, parse_error))
                return deny("bad permission request: " + parse_error);
            // Unconfined (the user's choice, D3 a): nothing to grant and nothing asked; nothing is
            // stored, and no field of the request (full_access included) can change the mode.
            if (call.unconfined) {
                ok.value = nlohmann::json{{"granted", true}};
                return ok;
            }
            ok.value = nlohmann::json{{"granted", PluginAuditManager::instance().request_permissions(call.plugin_key, requested)}};
            return ok;
        }
        return deny("unknown host method: " + call.method);
    } catch (const std::exception& ex) {
        return deny(ex.what());
    }
}

} // namespace Slic3r::plugin_ipc
