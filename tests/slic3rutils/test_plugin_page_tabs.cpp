// Plugin page tabs for hosted plugins (orca.pages), owner go 2026-12-03 (feat/plugins-hosted-tabs).
// The wx tabs are not built here; these cases cover the rules under them (plugin/host/PluginPages):
// the page HTML in the helper's capability list, the tab label, the view registry and message
// routing, the host.ui.page_post bridge call, and a full round trip through a real helper (page
// message -> plugin on_message -> post_message -> the registered view), including a killed helper
// and parking while another plugin runs. Only the fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/host/PluginPages.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
using json   = nlohmann::json;
using plugin_ipc::HostedCapabilityInfo;
using plugin_ipc::PluginHostClient;

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-page-tabs-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

fs::path write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
    return plugin_dir;
}

bool load_and_wait(PluginManager& manager, const std::string& plugin_key, std::string& error)
{
    if (!approve_plugin_for_test(plugin_key, error))
        return false;
    manager.load_plugin(plugin_key, /*skip_deps=*/true);
    return manager.wait_for_plugin_load(plugin_key, std::chrono::seconds(150), error);
}

ScriptCompletion run_script(PluginManager& manager, const std::string& plugin_key, const std::string& cap)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, cap, [&](const ScriptCompletion& c) {
        std::lock_guard<std::mutex> lock(mutex);
        completion = c;
        done       = true;
        cv.notify_all();
    });
    REQUIRE(launch.launched_async);
    std::unique_lock<std::mutex> lock(mutex);
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(90), [&] { return done; }));
    return completion;
}

json load_ok_with(json capabilities) { return json{{"type", "load_ok"}, {"id", 7}, {"capabilities", std::move(capabilities)}}; }

// A page that answers every message with what it got and the helper's process id.
const char* const ECHO_PAGE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Page Tab Fixture"
# type = "pages"
# ///
import os, orca

class Board(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "Fixture Board"
    def get_icon(self):
        return ""
    def get_ui(self):
        return "<html><body><h1>board</h1></body></html>"
    def on_message(self, data):
        self.post_message({"echo": data, "pid": os.getpid()})

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Board)
)PY";

const char* const OTHER_SCRIPT_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Page Tab Other"
# type = "script"
# ///
import os, orca

class Other(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Other"
    def execute(self):
        return orca.ExecutionResult.success(str(os.getpid()))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Other)
)PY";

// A registered page view that records what reaches it.
struct RecordingView
{
    std::mutex              mutex;
    std::condition_variable cv;
    std::vector<json>       posts;
    int                     stopped{0};
    int                     grants{0};
    int                     token{0};

    explicit RecordingView(const PluginCapabilityId& id)
    {
        plugin_pages::PageViewCallbacks cb;
        cb.post = [this](const json& data) {
            std::lock_guard<std::mutex> lock(mutex);
            posts.push_back(data);
            cv.notify_all();
        };
        cb.helper_stopped = [this] {
            std::lock_guard<std::mutex> lock(mutex);
            ++stopped;
        };
        cb.grants_changed = [this] {
            std::lock_guard<std::mutex> lock(mutex);
            ++grants;
        };
        token = plugin_pages::register_view(id, std::move(cb));
    }
    ~RecordingView() { plugin_pages::unregister_view(token); }

    // The next post after `seen` posts, or null after the timeout.
    json wait_post(std::size_t seen, std::chrono::seconds timeout = std::chrono::seconds(60))
    {
        std::unique_lock<std::mutex> lock(mutex);
        if (!cv.wait_for(lock, timeout, [&] { return posts.size() > seen; }))
            return json();
        return posts[seen];
    }
    std::size_t post_count()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return posts.size();
    }
    int stopped_count()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return stopped;
    }
};

} // namespace

// ---- Protocol ----------------------------------------------------------------------------------

TEST_CASE("Page tabs: a page's HTML crosses the wire with the capability list", "[PluginPageTabs][protocol]")
{
    std::vector<HostedCapabilityInfo> sent(2);
    sent[0].name    = "Board";
    sent[0].type    = PluginCapabilityType::Pages;
    sent[0].page_ui = "<p>board</p>";
    sent[1].name    = "Hello";
    sent[1].type    = PluginCapabilityType::Script;
    sent[1].page_ui = "<p>never sent for a script</p>";
    const json caps = plugin_ipc::hosted_capabilities_to_json(sent);
    CHECK(caps[0].value("page_ui", std::string()) == "<p>board</p>");
    CHECK_FALSE(caps[1].contains("page_ui"));

    std::string                       why;
    std::vector<HostedCapabilityInfo> got;
    REQUIRE(plugin_ipc::parse_hosted_capabilities(load_ok_with(caps), got, why));
    REQUIRE(got.size() == 2);
    CHECK(got[0].page_ui == "<p>board</p>");
    CHECK(got[1].page_ui.empty());
}

TEST_CASE("Page tabs: page HTML on a non-page capability, of the wrong type or too large refuses the reply",
          "[PluginPageTabs][protocol]")
{
    std::string                       why;
    std::vector<HostedCapabilityInfo> got;

    const json on_script = json::array({json{{"name", "Hello"}, {"type", "script"}, {"page_ui", "<p/>"}}});
    CHECK_FALSE(plugin_ipc::parse_hosted_capabilities(load_ok_with(on_script), got, why));

    json page = plugin_ipc::hosted_capabilities_to_json({HostedCapabilityInfo{"Board", PluginCapabilityType::Pages}});
    page[0]["page_ui"] = 42;
    CHECK_FALSE(plugin_ipc::parse_hosted_capabilities(load_ok_with(page), got, why));

    page[0]["page_ui"] = std::string(plugin_ipc::k_max_page_ui_bytes + 1, 'x');
    CHECK_FALSE(plugin_ipc::parse_hosted_capabilities(load_ok_with(page), got, why));

    page[0]["page_ui"] = std::string(1000, 'x');
    CHECK(plugin_ipc::parse_hosted_capabilities(load_ok_with(page), got, why));
}

// ---- Labels and the view registry --------------------------------------------------------------

TEST_CASE("Page tabs: the tab label is the page name, cut to 24 characters without splitting one", "[PluginPageTabs]")
{
    CHECK(plugin_pages::tab_label("Dashboard") == "Dashboard");
    CHECK(plugin_pages::tab_label(std::string(24, 'a')) == std::string(24, 'a'));
    CHECK(plugin_pages::tab_label(std::string(30, 'a')) == std::string(24, 'a') + "...");
    // 30 two-byte characters (e with acute accent): cut after 24 characters, i.e. 48 bytes.
    std::string accented;
    for (int i = 0; i < 30; ++i)
        accented += "\xC3\xA9";
    CHECK(plugin_pages::tab_label(accented) == accented.substr(0, 48) + "...");
    CHECK(plugin_pages::tab_label("") == "");
}

TEST_CASE("Page tabs: posts reach only the views of that page; stop and grant notices go by plugin", "[PluginPageTabs]")
{
    const PluginCapabilityId a{PluginCapabilityType::Pages, "Board", "Tabs_A"};
    const PluginCapabilityId a2{PluginCapabilityType::Pages, "Other Board", "Tabs_A"};
    const PluginCapabilityId b{PluginCapabilityType::Pages, "Board", "Tabs_B"};
    CHECK(plugin_pages::view_count("Tabs_A") == 0);
    {
        RecordingView va(a), va2(a2), vb(b);
        CHECK(va.token != 0);
        CHECK(va.token != vb.token);
        CHECK(plugin_pages::view_count("Tabs_A") == 2);
        CHECK(plugin_pages::view_count("Tabs_B") == 1);

        CHECK(plugin_pages::deliver_post(a, json{{"n", 1}}));
        CHECK(va.post_count() == 1);
        CHECK(va2.post_count() == 0);
        CHECK(vb.post_count() == 0);
        CHECK(va.wait_post(0, std::chrono::seconds(1)) == json{{"n", 1}});
        CHECK_FALSE(plugin_pages::deliver_post({PluginCapabilityType::Pages, "Nobody", "Tabs_A"}, json(1)));

        plugin_pages::notify_helper_stopped("Tabs_A");
        CHECK(va.stopped_count() == 1);
        CHECK(va2.stopped_count() == 1);
        CHECK(vb.stopped_count() == 0);
        plugin_pages::notify_grants_changed("Tabs_B");
        CHECK(vb.grants == 1);
        CHECK(va.grants == 0);
    }
    CHECK(plugin_pages::view_count("Tabs_A") == 0);
    CHECK(plugin_pages::view_count("Tabs_B") == 0);
    // After unregistering nothing is delivered.
    CHECK_FALSE(plugin_pages::deliver_post(a, json(1)));
}

TEST_CASE("Page tabs: a page message for a page that is not loaded is not sent", "[PluginPageTabs]")
{
    const PluginCapabilityId id{PluginCapabilityType::Pages, "Board", "Tabs_NotLoaded"};
    CHECK_FALSE(plugin_pages::is_hosted_page(id));
    CHECK_FALSE(plugin_pages::is_live_page(id));
    CHECK_FALSE(plugin_pages::plugin_has_live_page("Tabs_NotLoaded"));
    CHECK_FALSE(plugin_pages::send_message(id, json{{"x", 1}}));
    // Not a page at all.
    CHECK_FALSE(plugin_pages::is_hosted_page({PluginCapabilityType::Script, "Board", "Tabs_NotLoaded"}));
}

// ---- host.ui.page_post -------------------------------------------------------------------------

TEST_CASE("Page tabs: host.ui.page_post checks its arguments and the page's owner", "[PluginPageTabs][PluginUiBridge]")
{
    CHECK(PluginHostUi::is_bridge_method("host.ui.page_post"));

    plugin_ipc::HostCall call;
    call.plugin_key = "Tabs_Bridge";
    call.method     = "host.ui.page_post";

    // No page name.
    call.args = json{{"data", json{{"x", 1}}}};
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);

    // Larger than a UI payload may be.
    call.args = json{{"page", "Board"}, {"data", std::string(plugin_ipc::k_max_ui_payload_bytes + 16, 'x')}};
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);

    // During the plugin's load no tab exists: accepted and dropped.
    call.args        = json{{"page", "Board"}, {"data", json{{"x", 1}}}};
    call.during_load = true;
    plugin_ipc::HostResult during_load = PluginHostUi::handle_bridge_call(call);
    REQUIRE(during_load.ok);
    CHECK(during_load.value.value("delivered", true) == false);

    // Otherwise only a page of the calling plugin: a view registered under another plugin's key
    // with the same page name never sees it.
    call.during_load = false;
    RecordingView other({PluginCapabilityType::Pages, "Board", "Tabs_Someone_Else"});
    CHECK_FALSE(PluginHostUi::handle_bridge_call(call).ok);
    CHECK(other.post_count() == 0);
}

// ---- Through a real helper ---------------------------------------------------------------------

TEST_CASE("Page tabs: a page message reaches the plugin in its helper and the answer reaches the tab",
          "[PluginPageTabs][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-page-tabs-hosted");
    write_plugin(data_dir_guard, "PageTab_Echo", ECHO_PAGE_SOURCE);
    write_plugin(data_dir_guard, "PageTab_Other", OTHER_SCRIPT_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "PageTab_Echo", error));
    REQUIRE(load_and_wait(manager, "PageTab_Other", error));

    const PluginCapabilityId id{PluginCapabilityType::Pages, "Fixture Board", "PageTab_Echo"};

    // The HTML came back with the import; the page is live and listed.
    REQUIRE(plugin_pages::is_hosted_page(id));
    CHECK(plugin_pages::is_live_page(id));
    CHECK(plugin_pages::plugin_has_live_page("PageTab_Echo"));
    CHECK_FALSE(plugin_pages::plugin_has_live_page("PageTab_Other"));
    bool listed = false;
    for (const plugin_pages::HostedPage& page : plugin_pages::list_hosted_pages())
        if (page.id == id) {
            listed = true;
            CHECK(page.html == "<html><body><h1>board</h1></body></html>");
        }
    CHECK(listed);

    // Another plugin's page_post naming this page is refused.
    {
        plugin_ipc::HostCall forged;
        forged.plugin_key = "PageTab_Other";
        forged.method     = "host.ui.page_post";
        forged.args       = json{{"page", "Fixture Board"}, {"data", 1}};
        CHECK_FALSE(PluginHostUi::handle_bridge_call(forged).ok);
    }

    RecordingView view(id);

    // 1. Round trip: tab -> helper on_message -> post_message -> tab.
    REQUIRE(plugin_pages::send_message(id, json{{"hello", "world"}}));
    const json first = view.wait_post(0);
    INFO(first.dump());
    REQUIRE(first.is_object());
    CHECK(first["echo"] == json{{"hello", "world"}});
    const long long pid1 = first.value("pid", 0LL);
    CHECK(pid1 > 0);

    // A string is a message too (Orca's on_message gets whatever the page sent).
    REQUIRE(plugin_pages::send_message(id, json("plain")));
    const json second = view.wait_post(1);
    REQUIRE(second.is_object());
    CHECK(second["echo"] == "plain");

    // Too large for a UI payload: not sent.
    CHECK_FALSE(plugin_pages::send_message(id, json(std::string(plugin_ipc::k_max_ui_payload_bytes + 16, 'x'))));

    // 2. The helper dies: the next message starts a new one (the view hears that the old one
    // stopped, so the tab reloads its page).
    REQUIRE(PluginHostClient::instance().kill_child_for_testing());
    REQUIRE(plugin_pages::send_message(id, json{{"after", "kill"}}));
    const json third = view.wait_post(2);
    INFO(third.dump());
    REQUIRE(third.is_object());
    CHECK(third["echo"] == json{{"after", "kill"}});
    const long long pid2 = third.value("pid", 0LL);
    CHECK(pid2 > 0);
    CHECK(pid2 != pid1);
    CHECK(view.stopped_count() >= 1);

    // 3. A shown page parks its helper: another plugin's run does not stop it.
    const ScriptCompletion other = run_script(manager, "PageTab_Other", "Other");
    INFO(other.error);
    REQUIRE(other.error.empty());
    CHECK(other.result.message != std::to_string(pid2));
    REQUIRE(plugin_pages::send_message(id, json{{"after", "other"}}));
    const json fourth = view.wait_post(3);
    REQUIRE(fourth.is_object());
    CHECK(fourth.value("pid", 0LL) == pid2);

    // 4. Disabled page: no tab, nothing sent; enabled again it is back.
    manager.set_capability_enabled(id, false);
    CHECK_FALSE(plugin_pages::is_live_page(id));
    CHECK(plugin_pages::is_hosted_page(id));
    CHECK_FALSE(plugin_pages::send_message(id, json(1)));
    for (const plugin_pages::HostedPage& page : plugin_pages::list_hosted_pages())
        CHECK_FALSE(page.id == id);
    manager.set_capability_enabled(id, true);
    CHECK(plugin_pages::is_live_page(id));

    // 5. Unloaded: gone.
    manager.unload_plugin("PageTab_Echo");
    CHECK_FALSE(plugin_pages::is_hosted_page(id));
    CHECK_FALSE(plugin_pages::send_message(id, json(1)));
    manager.unload_plugin("PageTab_Other");
}
