#include "PluginsConfigDialog.hpp"

#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "format.hpp"

#include "slic3r/GUI/Widgets/WebView.hpp"
#include "slic3r/plugin/PluginManager.hpp"
#include "slic3r/plugin/PluginResolver.hpp"
#include "slic3r/plugin/PythonInterpreter.hpp"
#include "slic3r/plugin/PythonPluginInterface.hpp"
#include "slic3r/plugin/host/PluginHostUi.hpp"

#include <libslic3r/PresetBundle.hpp>

#include <boost/log/trivial.hpp>

#include <stdexcept>

#include <wx/msgdlg.h>
#include <wx/sizer.h>
#include <wx/utils.h>
#include <wx/webview.h>

namespace Slic3r { namespace GUI {

namespace {

wxString preset_type_title(Preset::Type type)
{
    switch (type) {
    case Preset::TYPE_PRINT: return _L("Process plugins");
    case Preset::TYPE_FILAMENT: return _L("Filament plugins");
    case Preset::TYPE_PRINTER: return _L("Printer plugins");
    default: return _L("Plugins");
    }
}

PluginCapabilityId identifier_from(const nlohmann::json& payload)
{
    PluginCapabilityId id;
    id.type       = plugin_capability_type_from_string(payload.value("capability_type", std::string()));
    id.name       = payload.value("capability_name", std::string());
    id.plugin_key = payload.value("plugin_key", std::string());
    return id;
}

} // namespace

PluginsConfigDialog::PluginsConfigDialog(wxWindow* parent, Preset::Type type, const std::string& overrides_json,
                                         const std::string& select_name, const std::string& select_type)
    : DPIDialog(parent, wxID_ANY, preset_type_title(type), wxDefaultPosition, wxDefaultSize,
                wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER | wxMAXIMIZE_BOX)
    , m_type(type)
{
    // On failure the document stays empty and every row goes read-only (see m_parse_error), so a
    // preset we cannot understand is never silently overwritten.
    if (!parse_plugin_overrides(overrides_json, m_overrides, m_parse_error))
        BOOST_LOG_TRIVIAL(error) << "Plugin Configuration dialog: " << m_parse_error;
    if (!select_name.empty())
        m_select = {{"name", select_name}, {"type", select_type}};

    SetMinSize(FromDIP(wxSize(640, 520)));
    SetSize(FromDIP(wxSize(820, 660)));
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    m_browser   = WebView::CreateWebView(this, wxString::FromUTF8(wxGetApp().page_url("/web/dialog/PluginsConfig/index.html")));
    if (m_browser == nullptr)
        throw std::runtime_error("Failed to create a WebView for the Plugin Configuration dialog");
    sizer->Add(m_browser, 1, wxEXPAND);
    SetSizer(sizer);
    m_browser->Bind(wxEVT_WEBVIEW_SCRIPT_MESSAGE_RECEIVED, &PluginsConfigDialog::on_message, this);
    wxGetApp().UpdateDlgDarkUI(this);
    CentreOnParent();
}

PluginsConfigDialog::~PluginsConfigDialog() { m_alive->store(false, std::memory_order_release); }

void PluginsConfigDialog::on_dpi_changed(const wxRect&)
{
    const int em = em_unit();
    SetMinSize(wxSize(64 * em, 52 * em));
    Fit();
}

void PluginsConfigDialog::send_json(const nlohmann::json& payload)
{
    if (m_browser == nullptr)
        return;
    WebView::RunScript(m_browser, "HandleStudio(" + wxString::FromUTF8(payload.dump(-1, ' ', true)) + ")");
}

void PluginsConfigDialog::show_status(const wxString& message, const char* level)
{
    send_json({{"command", "status_message"}, {"level", level}, {"message", into_u8(message)}});
}

const Preset* PluginsConfigDialog::current_preset() const
{
    const PresetBundle* bundle = wxGetApp().preset_bundle;
    if (bundle == nullptr)
        return nullptr;
    switch (m_type) {
    case Preset::TYPE_PRINT: return &bundle->prints.get_edited_preset();
    case Preset::TYPE_PRINTER: return &bundle->printers.get_edited_preset();
    case Preset::TYPE_FILAMENT: return &bundle->filaments.get_edited_preset();
    default: return nullptr;
    }
}

void PluginsConfigDialog::on_message(wxWebViewEvent& evt)
{
    nlohmann::json payload;
    try {
        payload = nlohmann::json::parse(into_u8(evt.GetString()));
    } catch (...) {
        BOOST_LOG_TRIVIAL(warning) << "Plugin Configuration dialog received a non-JSON script message";
        return;
    }
    if (!payload.is_object())
        return;
    // Off the web view's callback stack (Orca b779a7bfed): remove_preset_override opens a message box.
    wxGetApp().CallAfter([this, alive = m_alive, payload]() {
        if (alive->load(std::memory_order_acquire))
            handle_web_command(payload);
    });
}

void PluginsConfigDialog::handle_web_command(const nlohmann::json& payload)
{
    const std::string command = payload.value("command", std::string());
    if (command == "request_capabilities") {
        send_capabilities();
        return;
    }

    const PluginCapabilityId id = identifier_from(payload);
    if (id.empty())
        return;

    if (command == "get_capability_config") {
        send_capability_config(id);
    } else if (command == "save_capability_config") {
        if (!m_parse_error.empty()) {
            send_save_error(id, m_parse_error);
            return;
        }
        nlohmann::json value = payload.contains("config") ? payload.at("config") : nlohmann::json::object();
        if (value.is_string()) {
            value = nlohmann::json::parse(value.get<std::string>(), nullptr, /* allow_exceptions */ false);
            if (value.is_discarded()) {
                send_save_error(id, into_u8(_L("The configuration is not valid JSON. Your changes were not saved.")));
                return;
            }
        }
        const MutationResult result = m_service.set_preset_override(m_overrides, id, value);
        if (!result.ok) {
            send_save_error(id, result.error);
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "Plugin Configuration: preset override set for " << id.plugin_key << " / " << id.name;
        send_capability_config(id);
        show_status(_L("Configuration updated. Save the preset to keep it."), "success");
    } else if (command == "remove_preset_override") {
        // "Restore defaults" for a preset means holding no override: the capability falls back to
        // the global configuration, not to the plugin's own get_default_config().
        if (!m_parse_error.empty()) {
            send_save_error(id, m_parse_error);
            return;
        }
        const int rc = wxMessageBox(wxString::Format(_L("Restore the default configuration for \"%s\"?\n\n"
                                                        "This discards the preset's override and uses the global configuration."),
                                                     from_u8(id.name)),
                                    _L("Restore defaults"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING, this);
        if (rc != wxYES)
            return;
        const MutationResult result = m_service.remove_preset_override(m_overrides, id);
        if (!result.ok) {
            send_save_error(id, result.error);
            return;
        }
        send_capability_config(id);
        show_status(_L("Using the global configuration. Save the preset to keep it."), "success");
    }
}

void PluginsConfigDialog::send_capabilities()
{
    const Preset* preset = current_preset();
    if (preset == nullptr)
        return;
    nlohmann::json response;
    response["command"]     = "list_capabilities";
    response["preset_type"] = static_cast<int>(m_type);
    response["preset_name"] = preset->name;
    response["data"]        = PluginConfig::capabilities_payload(capabilities_in_use(m_type, *preset));
    if (!m_select.is_null()) {
        response["select"] = m_select;
        m_select           = nlohmann::json();
    }
    send_json(response);
}

void PluginsConfigDialog::send_capability_config(const PluginCapabilityId& id)
{
    nlohmann::json response;
    response["command"]         = "capability_config";
    response["plugin_key"]      = id.plugin_key;
    response["capability_name"] = id.name;
    response["capability_type"] = plugin_capability_type_to_string(id.type);
    response["config"]          = nlohmann::json::object();
    response["custom_html"]     = "";
    response["error"]           = "";
    response["theme"]           = PluginHostUi::config_page_theme();

    const auto cap = PluginManager::instance().get_plugin_capability(id, false);
    if (!cap || current_preset() == nullptr) {
        response["error"] = into_u8(_L("This capability is no longer available."));
        send_json(response);
        return;
    }

    const EffectiveCapabilityConfig effective = m_service.get_effective_config(m_overrides, id);
    response["config"]                 = effective.config;
    response["has_preset_override"]    = effective.has_preset_override;
    response["has_base_config"]        = effective.has_base_config;
    response["stored_plugin_version"]  = effective.stored_plugin_version;
    response["running_plugin_version"] = effective.running_plugin_version;
    response["read_only"]              = !m_parse_error.empty();
    if (!m_parse_error.empty())
        response["error"] = m_parse_error;

    if (cap->config_ui_available()) {
        try {
            wxBusyCursor   busy;
            PythonGILState gil;
            response["custom_html"] = cap->get_config_ui();
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "Plugin capability get_config_ui() failed. plugin_key=" << id.plugin_key
                                     << " capability_name=" << id.name << " error=" << ex.what();
            response["error"] = into_u8(format_wxstr(_L("The plugin's configuration UI failed to load (%1%). Showing the default editor."),
                                                     from_u8(ex.what())));
        }
    }
    send_json(response);
}

void PluginsConfigDialog::send_save_error(const PluginCapabilityId& id, const std::string& error)
{
    BOOST_LOG_TRIVIAL(warning) << "Plugin Configuration: not saved for " << id.plugin_key << " / " << id.name << ": " << error;
    send_json({{"command", "capability_config_saved"},
               {"plugin_key", id.plugin_key},
               {"capability_name", id.name},
               {"capability_type", plugin_capability_type_to_string(id.type)},
               {"ok", false},
               {"error", error}});
}

}} // namespace Slic3r::GUI
