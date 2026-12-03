#pragma once

// Plugin page tabs (orca.pages) for hosted plugins, owner 2026-12-03. wx-free so it can be tested;
// the tabs themselves are GUI/PluginPageTabs.
//
// How a page works here:
//  - The helper calls the page's get_ui() when it imports the plugin; the HTML comes back with
//    the capability list (HostedCapabilityInfo::page_ui) and stays with the capability proxy.
//  - A tab exists for every enabled page of a loaded hosted plugin that came with HTML. It needs
//    no helper: the page is built from that copy the first time the tab is shown, under the same
//    rules as a hosted plugin window (CSP, grant-scoped images, no navigation, no new windows).
//  - The page's window.orca.postMessage goes to the plugin's helper as a "page_message" ui event
//    (send_message). It is not tied to a helper generation: if the plugin's helper has stopped, a
//    new one is started and imports the plugin, as for a lifecycle event.
//  - The plugin's post_message comes back as the host call host.ui.page_post (deliver_post) and
//    reaches the tab's live view, if the tab has been shown; otherwise it is dropped (as in Orca,
//    where a page that was never shown has no message sender).
//  - A built page parks its plugin's helper like an open dock panel (view_count), so a slice or
//    another plugin's run does not stop it. When the helper stops anyway (reset, eviction, a grant
//    taken back), the page is reloaded so it starts over with the new helper.
//  - The tab goes when the page is disabled or the plugin is unloaded (PluginManager callbacks).

#include <slic3r/plugin/PythonPluginInterface.hpp>

#include <nlohmann/json.hpp>

#include <cstddef>
#include <functional>
#include <string>
#include <vector>

namespace Slic3r::plugin_pages {

struct HostedPage
{
    PluginCapabilityId id;
    std::string        html;
};

// Enabled Pages capabilities of loaded hosted plugins that came with HTML, in a stable order
// (plugin key, then page name).
std::vector<HostedPage> list_hosted_pages();
// id is a Pages capability of a loaded hosted plugin (enabled or not).
bool is_hosted_page(const PluginCapabilityId& id);
// id is a page list_hosted_pages() returns (enabled, with HTML).
bool is_live_page(const PluginCapabilityId& id);
// plugin_key has at least one live page.
bool plugin_has_live_page(const std::string& plugin_key);

// The live web view of a page tab (registered when the tab is first shown). Every callback may be
// called on any thread; the view moves the work to the UI thread itself.
struct PageViewCallbacks
{
    std::function<void(const nlohmann::json&)> post;           // the plugin's post_message
    std::function<void()>                      helper_stopped; // the plugin's helper stopped
    std::function<void()>                      grants_changed; // the plugin's network grants changed
};
// Returns a token for unregister_view (never 0).
int         register_view(const PluginCapabilityId& id, PageViewCallbacks callbacks);
void        unregister_view(int token);
// Live views of plugin_key's pages (they park its helper).
std::size_t view_count(const std::string& plugin_key);

// host.ui.page_post: hands data to every live view of page id. False when none is open (dropped).
bool deliver_post(const PluginCapabilityId& id, const nlohmann::json& data);
// The page's window.orca.postMessage, for the plugin's on_message. Queued for the plugin's helper
// (fire-and-forget). False, and nothing is sent, when id is not a live page or data is larger
// than plugin_ipc::k_max_ui_payload_bytes.
bool send_message(const PluginCapabilityId& id, const nlohmann::json& data);

void notify_helper_stopped(const std::string& plugin_key);
void notify_grants_changed(const std::string& plugin_key);

// The label of a page's tab: the page name, cut to k_max_tab_label_chars characters with "...".
inline constexpr std::size_t k_max_tab_label_chars = 24;
std::string tab_label(const std::string& page_name);

} // namespace Slic3r::plugin_pages
