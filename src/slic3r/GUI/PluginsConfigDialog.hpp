#ifndef slic3r_GUI_PluginsConfigDialog_hpp_
#define slic3r_GUI_PluginsConfigDialog_hpp_

#include <atomic>
#include <memory>
#include <string>

#include <nlohmann/json.hpp>

#include "GUI_Utils.hpp"

#include <libslic3r/Preset.hpp>
#include <slic3r/plugin/PluginConfig.hpp>

class wxWebView;
class wxWebViewEvent;
class wxWindow;

namespace Slic3r { namespace GUI {

// A preset's Plugin Configuration (Orca 2.5 PluginsConfigDialog, behind the Configure... button of
// *_plugin_config_overrides): lists the plugin capabilities the edited preset of `type` uses
// (capabilities_in_use) and edits each one's preset override, showing the global configuration
// where the preset has none.
//
// A pure editor over a JSON document: it never writes to the preset nor to orca_plugins/config.json.
// The caller seeds it with the preset's raw override text and reads the edited text back from
// overrides_json(); PluginConfigField owns the value and feeds it through the normal field / dirty
// pipeline, so saving the preset saves the overrides. Compiled only with EDGE_PYTHON_PLUGINS.
class PluginsConfigDialog : public DPIDialog
{
public:
    // select_name / select_type (optional): the capability to show first.
    PluginsConfigDialog(wxWindow* parent, Preset::Type type, const std::string& overrides_json,
                        const std::string& select_name = std::string(), const std::string& select_type = std::string());
    ~PluginsConfigDialog() override;

    // The edited overrides as compact JSON text; "" once no override remains.
    std::string overrides_json() const { return serialize_plugin_overrides(m_overrides); }

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void on_message(wxWebViewEvent& evt);
    void handle_web_command(const nlohmann::json& payload);
    void send_json(const nlohmann::json& payload);
    const Preset* current_preset() const;
    void send_capabilities();
    void send_capability_config(const PluginCapabilityId& id);
    void send_save_error(const PluginCapabilityId& id, const std::string& error);
    void show_status(const wxString& message, const char* level);

    Preset::Type              m_type = Preset::TYPE_INVALID;
    PresetPluginConfigService m_service;
    CapabilityConfigDocument  m_overrides;
    // Set when the preset's stored text could not be parsed: the rows are shown read-only rather
    // than silently replacing data we did not understand.
    std::string               m_parse_error;
    nlohmann::json            m_select;
    wxWebView*                m_browser { nullptr };
    // Guards the deferred command handlers against the dialog being destroyed while one is queued.
    std::shared_ptr<std::atomic<bool>> m_alive = std::make_shared<std::atomic<bool>>(true);
};

}} // namespace Slic3r::GUI

#endif
