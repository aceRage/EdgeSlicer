#include "PluginsInspectorLogic.hpp"

#include "I18N.hpp"
#include "PluginPermissionValidation.hpp"
#include "PluginSandboxDialog.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include <boost/filesystem/path.hpp>

#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginConfig.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/PythonPluginInterface.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

namespace Slic3r { namespace GUI {
namespace {

std::string string_field(const nlohmann::json& payload, const char* key)
{
    return payload.contains(key) && payload.at(key).is_string() ? payload.at(key).get<std::string>() : std::string{};
}

bool is_valid_bridge_request_id(const std::string& request_id)
{
    return !request_id.empty() && request_id.size() < 128;
}

PluginPermissionCategory category_from_name(const std::string& category, const std::vector<std::string>*& entries,
                                            const PluginPermissions& stored)
{
    if (category == "fs_read") {
        entries = &stored.fs_read;
        return PluginPermissionCategory::FsRead;
    }
    if (category == "fs_readwrite") {
        entries = &stored.fs_readwrite;
        return PluginPermissionCategory::FsReadWrite;
    }
    if (category == "network_http") {
        entries = &stored.network_http;
        return PluginPermissionCategory::NetworkHttp;
    }
    if (category == "network_socket") {
        entries = &stored.network_socket;
        return PluginPermissionCategory::NetworkSocket;
    }
    if (category == "process") {
        entries = &stored.process;
        return PluginPermissionCategory::Process;
    }
    if (category == "events") {
        entries = &stored.events;
        return PluginPermissionCategory::Events;
    }
    if (category == "fs_save") {
        entries = &stored.fs_save;
        return PluginPermissionCategory::FsSave;
    }
    entries = nullptr;
    return PluginPermissionCategory::FsRead;
}

bool filesystem_grant_is_ultranet(const std::string& value)
{
    return PluginAuditManager::instance().is_ultranet_plugins_path(boost::filesystem::path(value));
}

} // namespace

HomeTab::PluginSandboxView plugin_sandbox_view(const std::string& plugin_key)
{
    using Seen = HomeTab::PluginSandboxView::Seen;
    HomeTab::PluginSandboxView view;
    const auto status   = plugin_ipc::PluginHostClient::instance().helper_sandbox_status(plugin_key);
    view.running        = status.running;
    view.by_choice      = status.unconfined_spec;
    view.seen           = status.confinement == plugin_ipc::HostConfinement::Confined   ? Seen::Confined :
                          status.confinement == plugin_ipc::HostConfinement::Unconfined ? Seen::Unconfined :
                                                                                          Seen::Unknown;
    view.report_applied = status.report.applied;
    view.switch_offered = plugin_ipc::unconfined_switch_available(plugin_key);
    view.choice_counts  = view.switch_offered && plugin_ipc::unconfined_effective(plugin_key);
    view.preparing      = PluginSandboxUi::preparing(plugin_key);
    return view;
}

nlohmann::json build_permissions_payload(const PluginPermissions& permissions)
{
    nlohmann::json payload;
    payload["fs_read"]        = permissions.fs_read;
    payload["fs_readwrite"]   = permissions.fs_readwrite;
    payload["network_http"]   = permissions.network_http;
    payload["network_socket"] = permissions.network_socket;
    payload["process"]        = permissions.process;
    payload["threading"]      = permissions.threading;
    payload["events"]         = permissions.events;
    payload["full_access"]    = permissions.full_access;
    payload["network_public_https"] = permissions.network_public_https;
#ifdef _WIN32 // what they allow is not built elsewhere (PluginUserFiles.hpp); without the key the dialog has no row
    payload["fs_save"]      = permissions.fs_save;
    payload["slice_files"]  = permissions.slice_files;
    payload["project_copy"] = permissions.project_copy;
#endif
    return payload;
}

nlohmann::json build_inspector_plugin_payload(const PluginDescriptor& descriptor)
{
    nlohmann::json payload;
    payload["plugin_key"]  = descriptor.plugin_key;
    payload["name"]        = descriptor.name.empty() ? descriptor.plugin_key : descriptor.name;
    payload["description"] = descriptor.description;
    payload["author"]      = descriptor.author;
    payload["version"]     = descriptor.installed_version.empty() ? descriptor.version : descriptor.installed_version;
    payload["types"]       = descriptor.display_types;
    payload["installed"]   = descriptor.has_local_package();

    PluginInstallState state;
    if (PluginManager::instance().get_install_state(descriptor.plugin_key, state))
        payload["permissions"] = build_permissions_payload(state.permissions);
    else
        payload["permissions"] = build_permissions_payload(PluginPermissions{});

    // The page has no string table of its own: the texts come with the state, translated.
    HomeTab::PluginView view;
    HomeTab::apply_sandbox_view(view, plugin_sandbox_view(descriptor.plugin_key));
    payload["sandbox"] = {
        {"no_sandbox", view.no_sandbox},
        {"unavailable", view.sandbox_unavailable},
        {"choice", view.sandbox_choice},
        {"text",
         {{"title", _u8L("Sandbox")},
          {"badge", _u8L("No sandbox")},
          {"badge_unavailable", _u8L("Sandbox unavailable (Run anyway)")},
          {"run", _u8L("Run without the sandbox...")},
          {"back", _u8L("Use the sandbox again")},
          {"preparing", _u8L("Installing its Python packages...")},
          {"help_offer", _u8L("This plugin runs in the sandbox: it reaches only its own folder and what you allow here.")},
          {"help_chosen", _u8L("This plugin runs without the sandbox. It can read and change any of your files and use the network, like any "
                               "program you run. The permissions below do not limit it.")}}},
    };

    std::vector<PluginCapabilityId> ids;
    for (const auto& cap : PluginManager::instance().get_plugin_capabilities(descriptor.plugin_key,
                                                                             PluginCapabilityType::Unknown, false)) {
        if (!cap)
            continue;
        ids.push_back(cap->identity());
    }
    payload["config_capabilities"] = PluginConfig::capabilities_payload(ids);
    payload["capabilities"]        = payload["config_capabilities"];
    return payload;
}

PermissionMutationParse parse_permission_mutation(const nlohmann::json& payload, const PluginPermissions& stored)
{
    PermissionMutationParse result;
    result.plugin_key = string_field(payload, "plugin_key");
    result.request_id = string_field(payload, "request_id");
    const std::string operation = string_field(payload, "operation");
    const std::string category  = string_field(payload, "category");
    if (result.plugin_key.empty() || !is_valid_bridge_request_id(result.request_id)) {
        result.error = _L("Invalid permission save request.");
        return result;
    }

    const std::vector<std::string>* entries = nullptr;
    const PluginPermissionCategory  bucket  = category_from_name(category, entries, stored);

    if (category == "full_access" || category == "threading" || category == "network_public_https" || category == "slice_files" ||
        category == "project_copy") {
        if (operation != "set" || !payload.contains("value") || !payload.at("value").is_boolean()) {
            result.error = _L("Invalid permission save request.");
            return result;
        }
        const bool enabled = payload.at("value").get<bool>();
        if (category == "full_access") {
            result.needs_full_access_confirm = enabled;
            result.mutation.full_access      = enabled;
        } else if (category == "threading") {
            result.mutation.threading = enabled;
        } else if (category == "slice_files") {
            result.mutation.slice_files = enabled;
        } else if (category == "project_copy") {
            result.mutation.project_copy = enabled;
        } else {
            result.mutation.network_public_https = enabled;
        }
        result.ok = true;
        return result;
    }

    if (entries == nullptr || (operation != "add" && operation != "remove" && operation != "replace") ||
        (operation != "add" && (!payload.contains("old_value") || !payload.at("old_value").is_string())) ||
        (operation != "remove" && (!payload.contains("value") || !payload.at("value").is_string()))) {
        result.error = _L("Invalid permission save request.");
        return result;
    }
    if (operation != "add") {
        const std::string old_value = string_field(payload, "old_value");
        if (std::find(entries->begin(), entries->end(), old_value) == entries->end()) {
            result.error = _L("Invalid permission save request.");
            return result;
        }
        result.mutation.remove.push_back({bucket, old_value});
    }
    if (operation != "remove") {
        const std::string raw   = string_field(payload, "value");
        const std::string value = trim_permission_target(raw);
        std::string       normalized = value;
        wxString          reason;
        bool              valid = !value.empty() && value.find('\0') == std::string::npos;
        if (valid && (category == "fs_read" || category == "fs_readwrite"))
            valid = normalize_filesystem_permission(value, normalized, reason);
        else if (valid && category == "network_http")
            valid = normalize_network_permission(value, normalized, reason);
        else if (valid && category == "network_socket")
            valid = normalize_socket_permission(value, normalized, reason);
        else if (valid && category == "fs_save") {
            valid = plugin_files::save_folder_refusal(result.plugin_key, value, normalized).empty();
            if (!valid)
                reason = _L("Plugins can save only in folders like Downloads, Documents, Desktop, Pictures, Music or Videos and the folders "
                            "inside them. The folder must exist and must not be hidden or a link.");
        }
        if (valid && (category == "fs_read" || category == "fs_readwrite") && filesystem_grant_is_ultranet(normalized)) {
            valid  = false;
            reason = _L("Python plugins cannot be granted access to EdgeSlicer's network plug-in folder.");
        }
        if (!valid) {
            result.error = reason.empty() ? _L("Invalid permission save request.") : reason;
            return result;
        }
        result.mutation.add.push_back({bucket, normalized});
    }
    result.ok = true;
    return result;
}

bool is_inspector_home_command(const std::string& command)
{
    return command == "plugin_permissions" || command == "plugin_configure" || command == "plugin_config_get" ||
           command == "plugin_config_save" || command == "plugin_config_restore" || command == "plugin_permissions_mutate";
}

}} // namespace Slic3r::GUI
