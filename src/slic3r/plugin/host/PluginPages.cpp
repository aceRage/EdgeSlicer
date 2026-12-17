#include "PluginPages.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <map>
#include <mutex>
#include <utility>

namespace Slic3r::plugin_pages {
namespace {

// The HTML of a hosted page capability, or nullptr when cap is not one.
const std::string* hosted_page_html(const std::shared_ptr<PluginCapabilityInterface>& cap)
{
    if (!cap || cap->type() != PluginCapabilityType::Pages)
        return nullptr;
    const plugin_import::HostedCapability* hosted = plugin_import::as_hosted(cap.get());
    return hosted == nullptr ? nullptr : &hosted->hosted_info().page_ui;
}

struct View
{
    PluginCapabilityId id;
    PageViewCallbacks  callbacks;
};

std::mutex           g_views_mutex;
std::map<int, View>  g_views;
int                  g_next_token = 1;

std::vector<PageViewCallbacks> views_where(const std::function<bool(const PluginCapabilityId&)>& match)
{
    std::vector<PageViewCallbacks> out;
    std::lock_guard<std::mutex>    lock(g_views_mutex);
    for (const auto& [token, view] : g_views)
        if (match(view.id))
            out.push_back(view.callbacks);
    return out;
}

} // namespace

std::vector<HostedPage> list_hosted_pages()
{
    std::vector<HostedPage> out;
    for (const auto& cap : PluginManager::instance().get_plugin_capabilities("", PluginCapabilityType::Pages, /*only_enabled=*/true)) {
        const std::string* html = hosted_page_html(cap);
        if (html == nullptr || html->empty())
            continue;
        out.push_back(HostedPage{cap->identity(), *html});
    }
    std::sort(out.begin(), out.end(), [](const HostedPage& a, const HostedPage& b) { return a.id < b.id; });
    return out;
}

bool is_hosted_page(const PluginCapabilityId& id)
{
    if (id.type != PluginCapabilityType::Pages || id.empty())
        return false;
    return hosted_page_html(PluginManager::instance().get_plugin_capability(id, /*only_enabled=*/false)) != nullptr;
}

bool is_live_page(const PluginCapabilityId& id)
{
    if (id.type != PluginCapabilityType::Pages || id.empty())
        return false;
    const std::string* html = hosted_page_html(PluginManager::instance().get_plugin_capability(id, /*only_enabled=*/true));
    return html != nullptr && !html->empty();
}

bool plugin_has_live_page(const std::string& plugin_key)
{
    if (plugin_key.empty())
        return false;
    for (const auto& cap : PluginManager::instance().get_plugin_capabilities(plugin_key, PluginCapabilityType::Pages, /*only_enabled=*/true)) {
        const std::string* html = hosted_page_html(cap);
        if (html != nullptr && !html->empty())
            return true;
    }
    return false;
}

int register_view(const PluginCapabilityId& id, PageViewCallbacks callbacks)
{
    std::lock_guard<std::mutex> lock(g_views_mutex);
    const int                   token = g_next_token++;
    g_views[token]                    = View{id, std::move(callbacks)};
    return token;
}

void unregister_view(int token)
{
    std::lock_guard<std::mutex> lock(g_views_mutex);
    g_views.erase(token);
}

std::size_t view_count(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(g_views_mutex);
    return static_cast<std::size_t>(
        std::count_if(g_views.begin(), g_views.end(), [&](const auto& entry) { return entry.second.id.plugin_key == plugin_key; }));
}

bool deliver_post(const PluginCapabilityId& id, const nlohmann::json& data)
{
    const std::vector<PageViewCallbacks> views = views_where([&](const PluginCapabilityId& v) { return v == id; });
    bool                                 delivered = false;
    for (const PageViewCallbacks& view : views) {
        if (!view.post)
            continue;
        try {
            view.post(data);
            delivered = true;
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(warning) << "plugin page '" << id.name << "' of " << id.plugin_key << ": a post failed: " << ex.what();
        }
    }
    return delivered;
}

bool send_message(const PluginCapabilityId& id, const nlohmann::json& data)
{
    if (!is_live_page(id))
        return false;
    if (data.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size() > plugin_ipc::k_max_ui_payload_bytes) {
        BOOST_LOG_TRIVIAL(warning) << "plugin page '" << id.name << "' of " << id.plugin_key << ": dropped a page message over 1 MiB";
        return false;
    }
    plugin_ipc::PluginHostClient::UiEvent e;
    e.generation = 0; // any helper of the plugin: each import registers the page again
    e.window     = 0;
    e.kind       = plugin_ipc::k_ui_kind_page;
    e.data       = nlohmann::json{{"page", id.name}, {"data", data}};
    plugin_ipc::PluginHostClient::instance().post_ui_event(id.plugin_key, std::move(e));
    return true;
}

void notify_helper_stopped(const std::string& plugin_key)
{
    for (const PageViewCallbacks& view : views_where([&](const PluginCapabilityId& v) { return v.plugin_key == plugin_key; }))
        if (view.helper_stopped)
            view.helper_stopped();
}

void notify_grants_changed(const std::string& plugin_key)
{
    for (const PageViewCallbacks& view : views_where([&](const PluginCapabilityId& v) { return v.plugin_key == plugin_key; }))
        if (view.grants_changed)
            view.grants_changed();
}

std::string tab_label(const std::string& page_name)
{
    // Count UTF-8 code points, never cutting one in half.
    std::size_t chars = 0;
    for (std::size_t i = 0; i < page_name.size(); ++i) {
        if ((static_cast<unsigned char>(page_name[i]) & 0xC0) != 0x80) {
            if (chars == k_max_tab_label_chars)
                return page_name.substr(0, i) + "...";
            ++chars;
        }
    }
    return page_name;
}

} // namespace Slic3r::plugin_pages
