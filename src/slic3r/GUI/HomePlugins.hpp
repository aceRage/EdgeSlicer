#ifndef slic3r_GUI_HomePlugins_hpp_
#define slic3r_GUI_HomePlugins_hpp_

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "slic3r/Utils/HomePluginsLogic.hpp"

#include <nlohmann/json.hpp>

class wxWindow;

namespace Slic3r {
namespace GUI {

// The Home tab's Plugins section. The page (resources/web/home) only draws; this owns every
// package path, every install, and every enable/disable, and talks to Phase 1 PluginManager.
// The page gets display fields and opaque plugin_keys; it never sees entry_path or plugin_root.
// Compiled only when EDGE_PYTHON_PLUGINS is ON.
class HomePlugins
{
public:
    using SendFn = std::function<void(const nlohmann::json&)>;
    HomePlugins(wxWindow* parent, SendFn send);
    ~HomePlugins();

    // True when `msg` was a Plugins command (handled or refused).
    bool handle(const nlohmann::json& msg);
    void send_state();

private:
    bool listed(const std::string& key) const;
    bool listed_capability(const std::string& key, const std::string& name, const std::string& type) const;
    void notice(const std::string& text, bool error = false);
    void install();
    void toggle(const std::string& key, bool enable);
    void capability_toggle(const std::string& key, const std::string& name, const std::string& type, bool enable);
    void reload(const std::string& key, bool clear);
    void remove(const std::string& key);
    void reveal(const std::string& key);
    void run(const std::string& key);
    void clear_unsandboxed(const std::string& key);
    void set_sandbox(const std::string& key, bool sandboxed);
    void set_lan_access(const std::string& key, bool allowed);
    void set_localhost_access(const std::string& key, bool allowed);
    void set_network_access(bool localhost, const std::string& key, bool allowed);
    void set_import_access(const std::string& key, bool revoke);
    void set_link_access(const std::string& key, bool off);
    void set_preset_access(const std::string& key, bool off);
    void open_imports(const std::string& key);
    void clear_data(const std::string& key);
    void stub(const std::string& text);

    struct RunState
    {
        std::string state;   // running / success / failure
        std::string message;
    };

    wxWindow*                                  m_parent;
    SendFn                                     m_send;
    std::vector<std::string>                   m_keys;
    std::map<std::string, std::vector<HomeTab::PluginCapabilityView>> m_listed_caps;
    std::unordered_map<std::string, RunState>  m_run;
    std::shared_ptr<bool>                      m_alive { std::make_shared<bool>(true) };
    // PR 3: storage / kept-imports sizes from the clean-up worker, by plugin key.
    std::map<std::string, std::pair<std::uint64_t, std::uint64_t>> m_sizes;
    int                                        m_size_listener = 0;
};

} // namespace GUI
} // namespace Slic3r

#endif
