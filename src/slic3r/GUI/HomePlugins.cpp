#include "HomePlugins.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MsgDialog.hpp"
#include "PluginImportCleanup.hpp"
#include "PluginSandboxDialog.hpp"
#include "PluginsInspectorDialog.hpp"
#include "PluginsInspectorLogic.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/ZipOpen.hpp"
#include "libslic3r/ZipWorkCleaner.hpp"
#include "slic3r/Utils/HomePluginsLogic.hpp"
#include "slic3r/plugin/HostedPluginImport.hpp"
#include "slic3r/plugin/PluginDependencyLock.hpp"
#include "slic3r/plugin/PluginDescriptor.hpp"
#include "slic3r/plugin/PluginFsUtils.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginTrust.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include "slic3r/plugin/ipc/PluginHostClient.hpp"
#include "slic3r/plugin/ipc/PluginSandbox.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <utility>

#include <wx/filedlg.h>

namespace Slic3r {
namespace GUI {

namespace fs = boost::filesystem;
using json   = nlohmann::json;

static const char* plugin_file_filter()
{
    return "Python plugins (*.py;*.whl)|*.py;*.whl|Python files (*.py)|*.py|Python wheels (*.whl)|*.whl";
}

static bool is_plugin_package_file(const fs::path& path)
{
    std::string ext = path.extension().string();
    boost::algorithm::to_lower(ext);
    return ext == ".py" || ext == ".whl";
}

static HomeTab::PluginView view_of(PluginManager& mgr, const PluginDescriptor& d)
{
    HomeTab::PluginView v;
    v.plugin_key       = d.plugin_key;
    v.name             = d.name;
    v.version          = d.installed_version.empty() ? d.version : d.installed_version;
    v.author           = d.author;
    v.description      = d.description;
    v.source           = "local";
    v.loaded           = mgr.is_plugin_loaded(d.plugin_key);
    v.enabled          = d.enabled;
    v.loading          = mgr.is_plugin_load_in_progress(d.plugin_key);
    v.error            = d.normalized_error();
    if (v.error.empty())
        v.error = mgr.get_plugin_load_error(d.plugin_key);
    v.update_available = false; // catalog updates are Phase 11
    v.trust            = plugin_trust::evaluate(d).label;
    v.running_unsandboxed = plugin_trust::is_unsandboxed(d.plugin_key);
    HomeTab::apply_sandbox_view(v, plugin_sandbox_view(d.plugin_key));
    switch (plugin_trust::lan_access(d.plugin_key, d.version)) {
    case plugin_trust::LanAccess::Allowed: v.lan_access = "allowed"; break;
    case plugin_trust::LanAccess::Denied: v.lan_access = "denied"; break;
    case plugin_trust::LanAccess::Unknown: break;
    }
    switch (plugin_trust::localhost_access(d.plugin_key, d.version)) {
    case plugin_trust::LanAccess::Allowed: v.localhost_access = "allowed"; break;
    case plugin_trust::LanAccess::Denied: v.localhost_access = "denied"; break;
    case plugin_trust::LanAccess::Unknown: break;
    }
    switch (plugin_trust::import_access(d.plugin_key, d.version)) {
    case plugin_trust::LanAccess::Allowed: v.import_access = "allowed"; break;
    case plugin_trust::LanAccess::Denied: v.import_access = "denied"; break;
    case plugin_trust::LanAccess::Unknown: break;
    }
    switch (plugin_trust::network_access(plugin_trust::NetworkScope::Links, d.plugin_key, d.version)) {
    case plugin_trust::LanAccess::Allowed: v.link_access = "allowed"; break;
    case plugin_trust::LanAccess::Denied: v.link_access = "denied"; break;
    case plugin_trust::LanAccess::Unknown: break;
    }
    switch (plugin_trust::network_access(plugin_trust::NetworkScope::Presets, d.plugin_key, d.version)) {
    case plugin_trust::LanAccess::Allowed: v.preset_access = "allowed"; break;
    case plugin_trust::LanAccess::Denied: v.preset_access = "denied"; break;
    case plugin_trust::LanAccess::Unknown: break;
    }
    v.types            = d.display_types;

    if (v.loaded) {
        for (const auto& cap : mgr.get_plugin_capabilities(d.plugin_key, PluginCapabilityType::Unknown, false)) {
            if (!cap)
                continue;
            HomeTab::PluginCapabilityView cv;
            cv.name    = cap->name();
            cv.type    = plugin_capability_type_to_string(cap->type());
            cv.enabled = cap->is_enabled();
            v.capabilities.push_back(std::move(cv));
            // D3: a hosted plugin (imported in the helper) never runs on the in-process steps.
            if (cap->type() == PluginCapabilityType::SlicingPipeline && plugin_import::as_hosted(cap.get()) == nullptr)
                v.in_process_pipeline = true;
        }
    } else {
        PluginInstallState state;
        if (mgr.get_install_state(d.plugin_key, state))
            for (const auto& [name, on] : state.capabilities) {
                HomeTab::PluginCapabilityView cv;
                cv.name    = name;
                cv.enabled = on;
                v.capabilities.push_back(std::move(cv));
            }
        for (const std::string& t : v.types)
            if (t == "slicing-pipeline")
                v.in_process_pipeline = true;
    }
    return v;
}

HomePlugins::HomePlugins(wxWindow* parent, SendFn send)
    : m_parent(parent)
    , m_send(std::move(send))
{
    auto refresh = [this, alive = m_alive](const std::string&) {
        // At quit the plugins are unloaded by ~GUI_App, when there is no app to post to any more.
        if (wxTheApp == nullptr)
            return;
        wxGetApp().CallAfter([this, alive]() {
            if (!*alive)
                return;
            if (wxTheApp == nullptr || wxGetApp().is_closing())
                return;
            send_state();
        });
    };
    PluginManager& mgr = PluginManager::instance();
    mgr.subscribe_on_load_callback(refresh);
    mgr.subscribe_on_unload_callback(refresh);
    mgr.subscribe_on_capability_load_callback([refresh](const PluginCapabilityId&) { refresh(std::string()); });
    mgr.subscribe_on_capability_unload_callback([refresh](const PluginCapabilityId&) { refresh(std::string()); });

    // Sizes for "Clear plugin data": measured on the clean-up worker, shown when they change.
    m_size_listener = PluginImportCleanup::add_listener([this, alive = m_alive](const PluginImportCleanup::Usage& usage,
                                                                                const plugin_import::CleanResult*) {
        if (!*alive || usage.per_plugin == m_sizes)
            return;
        m_sizes = usage.per_plugin;
        send_state();
    });
}

HomePlugins::~HomePlugins()
{
    *m_alive = false;
    PluginImportCleanup::remove_listener(m_size_listener);
}

bool HomePlugins::listed(const std::string& key) const { return HomeTab::is_listed_plugin_key(key, m_keys); }

bool HomePlugins::listed_capability(const std::string& key, const std::string& name, const std::string& type) const
{
    auto it = m_listed_caps.find(key);
    if (it == m_listed_caps.end())
        return false;
    return HomeTab::is_listed_capability(name, type, it->second);
}

void HomePlugins::notice(const std::string& text, bool error)
{
    m_send({ { "type", "plugin_notice" }, { "text", text }, { "error", error } });
}

void HomePlugins::stub(const std::string& text) { notice(text); }

void HomePlugins::send_state()
{
    PluginManager& mgr = PluginManager::instance();
    m_keys.clear();
    m_listed_caps.clear();
    std::vector<HomeTab::PluginView> items;
    const bool host_fallback = Slic3r::plugin_ipc::PluginHostClient::host_fallback_active();
    if (mgr.is_discovery_in_progress()) {
        m_send(HomeTab::plugins_message({}, true, mgr.get_discovery_error(), host_fallback));
        return;
    }
    for (const PluginDescriptor& d : mgr.get_plugin_descriptors(true)) {
        if (d.plugin_key.empty() || !HomeTab::is_listed_plugin_key(d.plugin_key, { d.plugin_key }))
            continue;
        m_keys.push_back(d.plugin_key);
        HomeTab::PluginView view = view_of(mgr, d);
        m_listed_caps[d.plugin_key] = view.capabilities;
        auto it = m_run.find(d.plugin_key);
        if (it != m_run.end()) {
            view.run_state   = it->second.state;
            view.run_message = it->second.message;
        }
        if (auto size = m_sizes.find(d.plugin_key); size != m_sizes.end()) {
            view.storage_bytes = static_cast<long long>(size->second.first);
            view.imports_bytes = static_cast<long long>(size->second.second);
        }
        items.push_back(std::move(view));
    }
    m_send(HomeTab::plugins_message(items, false, mgr.get_discovery_error(), host_fallback));
}

bool HomePlugins::handle(const json& msg)
{
    const std::string command = msg.value("command", std::string());
    if (command.rfind("plugin_", 0) != 0)
        return false;
    const std::string key  = msg.value("key", std::string());
    const std::string name = msg.value("name", std::string());
    const std::string type = msg.value("type", std::string());

    if (command == "plugin_state") {
        PluginManager::instance().rescan_plugins();
        PluginSandboxUi::announce_updated_plugins();
        send_state();
        PluginImportCleanup::start(PluginImportCleanup::Mode::UsageOnly); // the sizes follow
    } else if (command == "plugin_install")
        install();
    else if (command == "plugin_toggle") {
        if (listed(key))
            toggle(key, msg.value("enabled", false));
    } else if (command == "plugin_capability_toggle") {
        if (listed(key) && listed_capability(key, name, type))
            capability_toggle(key, name, type, msg.value("enabled", false));
    } else if (command == "plugin_reload") {
        if (listed(key))
            reload(key, msg.value("clear", false));
    } else if (command == "plugin_delete") {
        if (listed(key))
            remove(key);
    } else if (command == "plugin_reveal") {
        if (listed(key))
            reveal(key);
    } else if (command == "plugin_run") {
        if (listed(key))
            run(key);
    } else if (command == "plugin_clear_unsandboxed") {
        if (listed(key))
            clear_unsandboxed(key);
    } else if (command == "plugin_no_sandbox" || command == "plugin_use_sandbox") {
        // The page only asks: EdgeSlicer's own dialog is what turns the sandbox off.
        if (listed(key))
            set_sandbox(key, command == "plugin_use_sandbox");
    } else if (command == "plugin_lan_allow" || command == "plugin_lan_revoke") {
        if (listed(key))
            set_lan_access(key, command == "plugin_lan_allow");
    } else if (command == "plugin_localhost_allow" || command == "plugin_localhost_revoke") {
        if (listed(key))
            set_localhost_access(key, command == "plugin_localhost_allow");
    } else if (command == "plugin_import_revoke" || command == "plugin_import_ask") {
        if (listed(key))
            set_import_access(key, command == "plugin_import_revoke");
    } else if (command == "plugin_links_off" || command == "plugin_links_ask") {
        if (listed(key))
            set_link_access(key, command == "plugin_links_off");
    } else if (command == "plugin_presets_off" || command == "plugin_presets_ask") {
        if (listed(key))
            set_preset_access(key, command == "plugin_presets_off");
    } else if (command == "plugin_open_imports") {
        if (listed(key))
            open_imports(key);
    } else if (command == "plugin_clear_data") {
        if (listed(key))
            clear_data(key);
    }
    else if (is_inspector_home_command(command)) {
        if (!listed(key))
            return true;
        // A capability's Config button (Orca 2.5 Plugins > Config > <capability>) names it.
        const bool one_capability = command == "plugin_configure" && !name.empty() && listed_capability(key, name, type);
        PluginsInspectorDialog::show_for(m_parent, key, inspector_tab_from_command(command), one_capability ? name : std::string(),
                                         one_capability ? type : std::string());
    }
    else if (command == "plugin_update" || command == "plugin_catalog")
        stub(_u8L("The Edge catalog lands in a later phase."));
    else
        BOOST_LOG_TRIVIAL(warning) << "HomePlugins: unknown command \"" << command << "\"";
    return true;
}

void HomePlugins::install()
{
    // Native picker; PluginManager copies into {data_dir}/orca_plugins, never {data_dir}/plugins.
    wxFileDialog dlg(m_parent, _L("Install a Python plugin"), from_u8(wxGetApp().app_config->get_last_dir()), wxEmptyString,
                     plugin_file_filter(), wxFD_OPEN | wxFD_FILE_MUST_EXIST);
    if (dlg.ShowModal() != wxID_OK)
        return;
    const fs::path path = into_path(dlg.GetPath());
    if (!is_plugin_package_file(path)) {
        notice(_u8L("Only a .py or .whl file can be installed as a plugin."), true);
        return;
    }
    PluginManager&   mgr = PluginManager::instance();
    PluginDescriptor descriptor;
    bool             existing = false;
    std::string      error;
    if (!mgr.inspect_local_plugin_package(path, descriptor, existing, error)) {
        notice(error.empty() ? _u8L("The plugin could not be installed.") : error, true);
        return;
    }

    std::string       hash_error;
    const std::string hash = plugin_trust::sha256_plugin_tree(path, hash_error);
    if (hash.empty()) {
        notice(hash_error.empty() ? _u8L("The plugin file could not be hashed.") : hash_error, true);
        return;
    }

    if (plugin_trust::local_install_needs_prompt(descriptor.plugin_key, hash)) {
        const wxString name = wxString::FromUTF8(
            (descriptor.name.empty() ? descriptor.plugin_key : descriptor.name).c_str());
        const bool replacing = plugin_trust::plugin_key_has_different_pin(plugin_trust::load_trust_store(),
                                                                          descriptor.plugin_key, hash);
        const wxString body  = replacing ?
            wxString::Format(_L("\"%s\" is already installed with a different file. Approve the new package?\n\n"
                                "Yes pins this file's SHA-256 so it can run. No is the default."),
                             name) :
            wxString::Format(_L("Install \"%s\"?\n\n"
                                "This plugin is a local file, not a catalog package. Yes pins this file's SHA-256 "
                                "so it can run on this computer. Only approve a package you trust. Plugins "
                                "installed before signing must be re-approved."),
                             name);
        MessageDialog trust_dlg(m_parent, body, _L("Trust this plugin?"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        trust_dlg.SetButtonLabel(wxID_NO, _L("No"), /*set_focus=*/true);
        if (trust_dlg.ShowModal() != wxID_YES)
            return;
    }

    if (!mgr.install_plugin(path, descriptor, error)) {
        notice(error.empty() ? _u8L("The plugin could not be installed.") : error, true);
        return;
    }
    std::string pin_error;
    const fs::path    pin_root       = descriptor.plugin_root.empty() ? path : fs::path(descriptor.plugin_root);
    const std::string installed_hash = plugin_trust::sha256_plugin_tree(pin_root, hash_error);
    if (installed_hash.empty() || !plugin_trust::pin_hash(descriptor.plugin_key, installed_hash, pin_error)) {
        notice(pin_error.empty() ? (hash_error.empty() ? _u8L("The plugin was copied but could not be pinned as trusted.") : hash_error) :
                                   pin_error,
               true);
        mgr.rescan_plugins();
        send_state();
        return;
    }
    mgr.rescan_plugins();
    PluginSandboxUi::announce_updated_plugins();
    send_state();
}

void HomePlugins::toggle(const std::string& key, bool enable)
{
    PluginManager& mgr = PluginManager::instance();
    if (enable) {
#ifdef EDGE_PYTHON_PLUGINS
        // Enabling again reviews Python packages the person declined before.
        plugin_deps::forget_declined(key);
#endif
        mgr.load_plugin(key);
        send_state();
        return;
    }
    if (mgr.is_plugin_loaded(key) || mgr.is_plugin_load_in_progress(key)) {
        mgr.unload_plugin(key);
        send_state();
        return;
    }
    mgr.mark_plugin_install_state_disabled(key);
    mgr.rescan_plugins();
    send_state();
}

void HomePlugins::capability_toggle(const std::string& key, const std::string& name, const std::string& type, bool enable)
{
    if (name.empty())
        return;
    PluginManager& mgr = PluginManager::instance();
    if (!mgr.is_plugin_loaded(key)) {
        notice(_u8L("Enable the plugin before changing a capability."), true);
        send_state();
        return;
    }
    mgr.set_capability_enabled({ plugin_capability_type_from_string(type), name, key }, enable);
    send_state();
}

void HomePlugins::reload(const std::string& key, bool clear)
{
    PluginManager& mgr = PluginManager::instance();
    if (mgr.is_plugin_loaded(key) || mgr.is_plugin_load_in_progress(key))
        mgr.unload_plugin(key);
#ifdef EDGE_PYTHON_PLUGINS
    if (clear)
        plugin_deps::forget_declined(key);
#endif
    mgr.load_plugin(key, /*skip_deps=*/!clear);
    send_state();
}

void HomePlugins::remove(const std::string& key)
{
    MessageDialog dlg(m_parent, _L("Delete this plugin? The package is removed from disk."), _L("Plugins"),
                      wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    if (dlg.ShowModal() != wxID_YES)
        return;
    // Known only while the plugin is registered: its storage folder and whether it kept anything.
    fs::path storage;
    try {
        storage = fs::path(PluginManager::instance().get_storage_dir(key));
    } catch (...) {}
    std::string error;
    if (!PluginManager::instance().delete_plugin(key, error)) {
        notice(error.empty() ? _u8L("The plugin could not be deleted.") : error, true);
        return;
    }
    // A reinstall asks about imports, links and preset changes again.
    plugin_trust::clear_import_access(key, error);
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, key, error);
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Presets, key, error);
    PluginManager::instance().rescan_plugins();
    send_state();

    boost::system::error_code ec;
    const fs::path            imports      = plugin_import::plugin_imports_dir(key);
    const bool                has_storage  = !storage.empty() && fs::is_directory(storage, ec) && !fs::is_empty(storage, ec);
    const bool                has_imports  = !imports.empty() && fs::exists(fs::symlink_status(imports, ec));
    if (!has_storage && !has_imports)
        return;
    MessageDialog ask(m_parent,
                      _L("Also delete the data this plugin stored and the files it added to the plate? "
                         "Objects already on the plate and saved projects are not affected."),
                      _L("Plugins"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
    if (ask.ShowModal() != wxID_YES)
        return;
    PluginImportCleanup::remove_plugin_files(key, storage, [this, alive = m_alive](bool ok, const std::string& why) {
        if (*alive && !ok)
            notice(why.empty() ? _u8L("Some of the plugin's files could not be deleted.") : why, true);
    });
}

void HomePlugins::set_lan_access(const std::string& key, bool allowed) { set_network_access(false, key, allowed); }

void HomePlugins::set_localhost_access(const std::string& key, bool allowed) { set_network_access(true, key, allowed); }

void HomePlugins::set_network_access(bool localhost, const std::string& key, bool allowed)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor)) {
        send_state();
        return;
    }
    if (allowed) {
        // Same question as at first use, so Allow is never a single stray click.
        const std::string name = descriptor.name.empty() ? key : descriptor.name;
        MessageDialog     dlg(nullptr,
                              from_u8(localhost ? plugin_ipc::localhost_consent_message(name, plugin_ipc::localhost_consent_targets(key)) :
                                                  plugin_ipc::lan_consent_message(name)),
                              localhost ? _L("Localhost access") : _L("Local network access"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
        dlg.SetButtonLabel(wxID_NO, _L("Don't allow"), /*set_focus=*/true);
        dlg.SetButtonLabel(wxID_YES, _L("Allow"));
        if (dlg.ShowModal() != wxID_YES) {
            send_state();
            return;
        }
    }
    std::string error;
    // Revoke stores Denied (not "forget"), so the plugin is not asked about again until it is
    // updated or allowed here.
    const auto scope = localhost ? plugin_trust::NetworkScope::Localhost : plugin_trust::NetworkScope::Lan;
    if (!plugin_trust::set_network_access(scope, key, descriptor.version, allowed, error)) {
        notice(error.empty() ? (localhost ? _u8L("The localhost setting could not be saved.") : _u8L("The local-network setting could not be saved.")) :
                               error,
               true);
        send_state();
        return;
    }
    // The helper's network capabilities are fixed when it starts: stop it (live or parked) so
    // the next use starts one with the new setting, and a revoked plugin keeps nothing.
    plugin_ipc::PluginHostClient::instance().drop_helper(key);
    if (localhost)
        notice(allowed ? _u8L("The plugin may now talk to services on this computer.")
                       : _u8L("Localhost access was revoked. The plugin's helper was stopped."));
    else
        notice(allowed ? _u8L("The plugin may now talk to devices on your local network.")
                       : _u8L("Local network access was revoked. The plugin's helper was stopped."));
    send_state();
}

void HomePlugins::set_import_access(const std::string& key, bool revoke)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor)) {
        send_state();
        return;
    }
    // Revoke stores Denied: import_files is refused without a question until "Ask before
    // imports" clears it (no single click turns "always allow" back on).
    std::string error;
    const bool  saved = revoke ? plugin_trust::set_import_access(key, descriptor.version, false, error) :
                                 plugin_trust::clear_import_access(key, error);
    if (!saved)
        notice(error.empty() ? _u8L("The import setting could not be saved.") : error, true);
    else
        notice(revoke ? _u8L("Imports from this plugin are turned off.") :
                        _u8L("EdgeSlicer will ask before each import from this plugin."));
    send_state();
}

void HomePlugins::set_link_access(const std::string& key, bool off)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor)) {
        send_state();
        return;
    }
    // Off stores Denied: links are refused without a question until "Ask before opening links"
    // clears it (as for imports, no single click turns "always" back on).
    std::string error;
    const bool  saved = off ? plugin_trust::set_network_access(plugin_trust::NetworkScope::Links, key, descriptor.version, false, error) :
                              plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, key, error);
    if (!saved)
        notice(error.empty() ? _u8L("The link setting could not be saved.") : error, true);
    else
        notice(off ? _u8L("This plugin can no longer open links.") : _u8L("EdgeSlicer will ask before this plugin opens a link."));
    send_state();
}

void HomePlugins::set_preset_access(const std::string& key, bool off)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor)) {
        send_state();
        return;
    }
    // Off stores Denied: preset changes are refused without a question until "Ask before changing
    // presets" clears it (as for links, no single click turns "always" back on).
    std::string error;
    const bool  saved = off ? plugin_trust::set_network_access(plugin_trust::NetworkScope::Presets, key, descriptor.version, false, error) :
                              plugin_trust::clear_network_access(plugin_trust::NetworkScope::Presets, key, error);
    if (!saved)
        notice(error.empty() ? _u8L("The preset setting could not be saved.") : error, true);
    else
        notice(off ? _u8L("This plugin can no longer change your presets.") : _u8L("EdgeSlicer will ask before this plugin changes your presets."));
    send_state();
}

void HomePlugins::open_imports(const std::string& key)
{
    // EdgeSlicer's own copies (the plugin cannot write there), so opening it is safe.
    const fs::path dir = plugin_import::plugin_imports_dir(key);
    boost::system::error_code ec;
    if (dir.empty() || !fs::is_directory(fs::symlink_status(dir, ec)) || ZipWorkCleaner::is_link_or_reparse(dir)) {
        notice(_u8L("This plugin has not added any files yet."));
        return;
    }
    desktop_open_folder(into_u8(from_path(dir)));
}

void HomePlugins::clear_data(const std::string& key)
{
    PluginDescriptor descriptor;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, descriptor))
        return;
    const std::string name = descriptor.name.empty() ? key : descriptor.name;
    wxString          text = wxString::Format(_L("Delete everything the plugin \"%s\" stored (its downloads, caches and settings it saved "
                                                 "itself)? Files it already added to the plate are kept."),
                                              from_u8(name));
    if (auto size = m_sizes.find(key); size != m_sizes.end())
        text += "\n\n" + wxString::Format(_L("Size: %s"), from_u8(format_zip_size(size->second.first)));
    MessageDialog dlg(m_parent, text, _L("Clear plugin data"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
    if (dlg.ShowModal() != wxID_YES)
        return;
    PluginImportCleanup::clear_plugin_data(key, [this, alive = m_alive](bool ok, const std::string& error) {
        if (!*alive)
            return;
        notice(ok ? _u8L("The plugin's data was cleared. Its helper was stopped and starts again on next use.") :
                    (error.empty() ? _u8L("The plugin's data could not be cleared.") : error),
               !ok);
        send_state();
    });
}

void HomePlugins::clear_unsandboxed(const std::string& key)
{
    std::string error;
    if (!plugin_trust::clear_unsandboxed(key, error)) {
        notice(error.empty() ? _u8L("The unsandboxed override could not be revoked.") : error, true);
        send_state();
        return;
    }
    notice(_u8L("Unsandboxed run was revoked. The plugin will not run until the OS sandbox applies or you choose Run anyway again."));
    send_state();
}

void HomePlugins::set_sandbox(const std::string& key, bool sandboxed)
{
    if (!sandboxed) {
        PluginSandboxUi::ask_run_without_sandbox(m_parent, key, [this, alive = m_alive](const std::string& error) {
            if (*alive && !error.empty())
                notice(error, true);
        });
        return;
    }
    std::string error;
    PluginSandboxUi::use_sandbox_again(key, error);
    if (!error.empty())
        notice(error, true);
    send_state();
}

void HomePlugins::reveal(const std::string& key)
{
    PluginDescriptor d;
    if (!PluginManager::instance().try_get_plugin_descriptor(key, d))
        return;
    fs::path    resolved;
    std::string error;
    if (!resolve_allowed_plugin_root(d, get_plugin_directories({}),
                                     _u8L("The plugin folder is outside the allowed plugin directories."),
                                     resolved, error)) {
        notice(error.empty() ? _u8L("The plugin folder could not be found.") : error, true);
        return;
    }
    resolved.make_preferred();
    desktop_open_any_folderEx(resolved.string());
}

void HomePlugins::run(const std::string& key)
{
    PluginManager& mgr = PluginManager::instance();
    auto           running = m_run.find(key);
    if (running != m_run.end() && running->second.state == "running")
        return;

    if (!mgr.is_plugin_loaded(key) && !mgr.is_plugin_load_in_progress(key)) {
        m_run[key] = { "failure", _u8L("Enable the plugin first") };
        notice(m_run[key].message, true);
        send_state();
        return;
    }

    auto caps = mgr.get_plugin_capabilities(key, PluginCapabilityType::Script, true);
    if (caps.empty() || !caps.front()) {
        const auto disabled = mgr.get_plugin_capabilities(key, PluginCapabilityType::Script, false);
        if (!disabled.empty() && disabled.front())
            m_run[key] = { "failure", _u8L("Enable the script capability first.") };
        else
            m_run[key] = { "failure", _u8L("This plugin has no script capability to run.") };
        notice(m_run[key].message, true);
        send_state();
        return;
    }

    m_run[key] = { "running", {} };
    send_state();

    const std::string cap_name = caps.front()->name();
    auto launch = mgr.launch_script_capability(key, cap_name,
        [this, alive = m_alive, key](const ScriptCompletion& completion) {
            wxGetApp().CallAfter([this, alive, key, completion]() {
                if (!*alive)
                    return;
                if (wxTheApp == nullptr || wxGetApp().is_closing())
                    return;
                if (completion.cancelled) {
                    m_run.erase(key);
                } else if (!completion.error.empty() ||
                           (completion.result.status != PluginResult::Success &&
                            completion.result.status != PluginResult::Skipped)) {
                    const std::string msg = HomeTab::sanitize_run_message(
                        !completion.error.empty() ? completion.error : completion.result.message);
                    m_run[key] = { "failure", msg };
                    if (!msg.empty())
                        notice(msg, true);
                } else {
                    m_run[key] = { "success", HomeTab::sanitize_run_message(completion.result.message) };
                }
                send_state();
            });
        });

    if (!launch.launched_async) {
        const std::string msg = launch.outcome.error.empty() ? _u8L("The script could not be started.") :
                                                               launch.outcome.error;
        m_run[key] = { "failure", msg };
        notice(msg, true);
        send_state();
    }
}

} // namespace GUI
} // namespace Slic3r
