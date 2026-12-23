#ifndef slic3r_GUI_PluginsInspectorDialog_hpp_
#define slic3r_GUI_PluginsInspectorDialog_hpp_

#include <string>

#include <nlohmann/json.hpp>

#include "GUI_Utils.hpp"

class wxWebView;
class wxWebViewEvent;
class wxWindow;

namespace Slic3r { namespace GUI {

// Per-plugin inspector: permission editor (#17285 grant model) and capability config.
// Opened from Home > Plugins Permissions / Configure. Compiled only with EDGE_PYTHON_PLUGINS.
class PluginsInspectorDialog : public DPIDialog
{
public:
    enum class Tab { Permissions, Configure };

    PluginsInspectorDialog(wxWindow* parent, std::string plugin_key, Tab tab);
    ~PluginsInspectorDialog() override;

    // capability_name / capability_type (optional): the capability whose config to show first
    // (the Config button of one capability on the plugin card).
    static void show_for(wxWindow* parent, const std::string& plugin_key, Tab tab, const std::string& capability_name = std::string(),
                         const std::string& capability_type = std::string());
    static void notify_permissions_changed(const std::string& plugin_key);

    void reload();

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    void on_loaded(wxWebViewEvent& evt);
    void on_message(wxWebViewEvent& evt);
    void send_json(const nlohmann::json& payload);
    void send_plugin();
    void mutate_permission(const nlohmann::json& payload);
    void change_sandbox(const nlohmann::json& payload);
    void handle_config(const nlohmann::json& payload);
    void show_status(const wxString& message, const std::string& level);

    std::string m_plugin_key;
    Tab         m_tab { Tab::Permissions };
    wxWebView*  m_browser { nullptr };
    bool        m_ready { false };
    // Sent with the next plugin payload only: the capability the Config button asked for.
    nlohmann::json m_select_capability;
    // Goes to the page with each state and must come back with a sandbox command: a capability's own
    // settings page (plugin code in a sandboxed frame of this page) never sees it.
    std::string    m_sandbox_token;
};

PluginsInspectorDialog::Tab inspector_tab_from_command(const std::string& command);

}} // namespace Slic3r::GUI

#endif
