#include <catch2/catch.hpp>

#include "slic3r/Utils/HomePluginsLogic.hpp"

using namespace Slic3r;
using namespace Slic3r::HomeTab;
using json = nlohmann::json;

// wx-free rules for Home > Plugins: the page draws cards the host built, and may only name
// plugin_keys the host itself listed. GUI/HomePlugins.cpp follows these; the page is
// resources/web/home.

static PluginView sample_view()
{
    PluginView v;
    v.plugin_key   = "hello_script";
    v.name         = "Hello";
    v.version      = "1.2.0";
    v.author       = "Edge";
    v.description  = "A short description.";
    v.types        = { "script" };
    v.capabilities = { { "hello", "script", true } };
    v.source       = "local";
    v.loaded       = true;
    v.enabled      = true;
    return v;
}

TEST_CASE("home plugins: trust labels pass through to the card", "[HomePlugins]")
{
    PluginView signed_view = sample_view();
    signed_view.trust      = "Signed by Edge Test";
    CHECK(plugin_card(signed_view)["trust"] == "Signed by Edge Test");

    PluginView local = sample_view();
    local.trust      = "Approved locally";
    CHECK(plugin_card(local)["trust"] == "Approved locally");

    PluginView untrusted = sample_view();
    untrusted.trust      = "Untrusted";
    CHECK(plugin_card(untrusted)["trust"] == "Untrusted");
}

TEST_CASE("home plugins: enabled-not-loaded is distinct from loaded", "[HomePlugins]")
{
    PluginView v = sample_view();
    v.loaded     = false;
    v.enabled    = true;
    v.error      = "";
    const json card = plugin_card(v);
    CHECK(card["loaded"] == false);
    CHECK(card["enabled"] == true);
    CHECK(card["error"] == "");
    CHECK(card["loading"] == false);

    PluginView err = v;
    err.error      = "This plugin is untrusted.";
    const json err_card = plugin_card(err);
    CHECK(err_card["loaded"] == false);
    CHECK(err_card["enabled"] == true);
    CHECK(err_card["error"] == "This plugin is untrusted.");
}

TEST_CASE("home plugins: import access and the storage sizes reach the card", "[HomePlugins][PluginImport]")
{
    PluginView v = sample_view();
    json       card = plugin_card(v);
    CHECK(card["import_access"] == "");
    CHECK(card["storage_bytes"].is_null()); // not measured yet
    CHECK(card["imports_bytes"].is_null());

    v.import_access = "allowed";
    v.storage_bytes = 12345;
    v.imports_bytes = 0;
    card            = plugin_card(v);
    CHECK(card["import_access"] == "allowed");
    CHECK(card["storage_bytes"] == 12345);
    CHECK(card["imports_bytes"] == 0);
    v.import_access = "maybe";
    CHECK(plugin_card(v)["import_access"] == "");
}

TEST_CASE("home plugins: link access (open shim) reaches the card", "[HomePlugins][PluginOpenShim]")
{
    PluginView v = sample_view();
    CHECK(plugin_card(v)["link_access"] == "");
    v.link_access = "allowed";
    CHECK(plugin_card(v)["link_access"] == "allowed");
    v.link_access = "denied";
    CHECK(plugin_card(v)["link_access"] == "denied");
    v.link_access = "sometimes";
    CHECK(plugin_card(v)["link_access"] == "");
}

TEST_CASE("home plugins: preset access (preset writes) reaches the card", "[HomePlugins][PluginPresetWrites]")
{
    PluginView v = sample_view();
    CHECK(plugin_card(v)["preset_access"] == "");
    v.preset_access = "allowed";
    CHECK(plugin_card(v)["preset_access"] == "allowed");
    v.preset_access = "denied";
    CHECK(plugin_card(v)["preset_access"] == "denied");
    v.preset_access = "always";
    CHECK(plugin_card(v)["preset_access"] == "");
}

TEST_CASE("home plugins: the sandbox badges follow the running helper, not the stored choice", "[HomePlugins][PluginUnconfined]")
{
    using Seen = PluginSandboxView::Seen;
    PluginView v = sample_view();
    CHECK(plugin_card(v)["no_sandbox"] == false);
    CHECK(plugin_card(v)["sandbox_unavailable"] == false);
    CHECK(plugin_card(v)["sandbox_choice"] == "");

    PluginSandboxView s;
    s.switch_offered = true;
    apply_sandbox_view(v, s);
    CHECK(plugin_card(v)["sandbox_choice"] == "offer");
    CHECK(plugins_without_sandbox({v}) == 0);

    // Chosen, no helper yet: the menu and the line know, the badge does not claim it.
    s.choice_counts = true;
    apply_sandbox_view(v, s);
    CHECK(plugin_card(v)["sandbox_choice"] == "chosen");
    CHECK(plugin_card(v)["no_sandbox"] == false);
    CHECK(plugins_without_sandbox({v}) == 1);

    // Chosen, but the helper that runs is still the sandboxed one.
    s.running = true;
    s.seen    = Seen::Confined;
    apply_sandbox_view(v, s);
    CHECK_FALSE(v.no_sandbox);
    CHECK_FALSE(v.sandbox_unavailable);

    s.by_choice = true;
    s.seen      = Seen::Unconfined;
    apply_sandbox_view(v, s);
    CHECK(plugin_card(v)["no_sandbox"] == true);
    CHECK(plugin_card(v)["sandbox_unavailable"] == false);

    // Option turned off or files changed while it still runs: the badge stays until the helper is gone.
    s.switch_offered = false;
    s.choice_counts  = false;
    apply_sandbox_view(v, s);
    CHECK(v.no_sandbox);
    CHECK(v.sandbox_choice.empty());
    CHECK(plugins_without_sandbox({v}) == 1);
    s.running = false;
    apply_sandbox_view(v, s);
    CHECK_FALSE(v.no_sandbox);
    CHECK(plugins_without_sandbox({v}) == 0);

    // "Run anyway": its own badge, never "No sandbox"; the stored override alone shows none.
    PluginSandboxView anyway;
    anyway.running = true;
    anyway.seen    = Seen::Unconfined;
    apply_sandbox_view(v, anyway);
    CHECK(v.sandbox_unavailable);
    CHECK_FALSE(v.no_sandbox);
    anyway.seen           = Seen::Unknown; // macOS: EdgeSlicer cannot look, the helper's report counts
    anyway.report_applied = true;
    apply_sandbox_view(v, anyway);
    CHECK_FALSE(v.sandbox_unavailable);
    anyway.report_applied = false;
    apply_sandbox_view(v, anyway);
    CHECK(v.sandbox_unavailable);
    v                     = sample_view();
    v.running_unsandboxed = true;
    CHECK(plugin_card(v)["sandbox_unavailable"] == false);

    PluginSandboxView waiting;
    waiting.switch_offered = waiting.preparing = true;
    apply_sandbox_view(v, waiting);
    CHECK(plugin_card(v)["sandbox_choice"] == "preparing");
    CHECK(plugins_without_sandbox({v}) == 0); // sandboxed until its packages are in place

    v.sandbox_choice = "always";
    CHECK(plugin_card(v)["sandbox_choice"] == "");
}

TEST_CASE("home plugins: \"No sandbox\" comes first in a title, and a plugin's own title never says it", "[HomePlugins][PluginUnconfined]")
{
    const std::string mark = "Kein Sandkasten";
    CHECK(plugin_title("Model Search", false, mark) == "Model Search");
    CHECK(plugin_title("Model Search", true, mark) == mark + " - Model Search");
    CHECK(plugin_title(std::string(300, 'x'), true, mark).rfind(mark + " - ", 0) == 0);
    for (const char* fake : {"No sandbox - Model Search", "NO  SANDBOX: Model Search", "No\tsandbox | Model Search", "kein sandkasten - Model Search",
                             "No sNo sandboxandbox - Model Search", "no-sandbox Model Search"}) {
        INFO(fake);
        CHECK(plugin_title(fake, false, mark) == "Model Search");
    }
    CHECK(plugin_title("Model Search - no sandbox", false, mark).find("sandbox") == std::string::npos);
    CHECK(plugin_title("No sandbox", false, mark).empty());
    CHECK(plugin_title("", true, mark) == mark);
}

TEST_CASE("home plugins: the line above the cards counts plugins without the sandbox", "[HomePlugins][PluginUnconfined]")
{
    PluginView running = sample_view(), chosen = sample_view(), boxed = sample_view(), nameless = sample_view();
    running.no_sandbox      = true;
    chosen.sandbox_choice   = "chosen";
    boxed.sandbox_choice    = "offer";
    nameless.plugin_key     = "";
    nameless.no_sandbox     = true;
    CHECK(plugins_message({running, chosen, boxed, nameless}, false, "")["no_sandbox_count"] == 2);
    CHECK(plugins_message({boxed}, false, "")["no_sandbox_count"] == 0);
}

TEST_CASE("home plugins: the sandbox question only comes up in a visible window, on the UI thread", "[HomePlugins][PluginUnconfined]")
{
    SandboxQuestionContext ok;
    ok.ui_thread    = true;
    ok.window_shown = true;
    CHECK(may_ask_about_sandbox(ok));
    CHECK_FALSE(may_ask_about_sandbox({}));

    SandboxQuestionContext worker = ok;
    worker.ui_thread              = false;
    CHECK_FALSE(may_ask_about_sandbox(worker));
    SandboxQuestionContext hidden = ok;
    hidden.window_shown           = false;
    CHECK_FALSE(may_ask_about_sandbox(hidden));
    SandboxQuestionContext hub = ok;
    hub.hub_managed            = true;
    CHECK_FALSE(may_ask_about_sandbox(hub));
    SandboxQuestionContext closing = ok;
    closing.closing                = true;
    CHECK_FALSE(may_ask_about_sandbox(closing));
}

TEST_CASE("home plugins: a card carries display fields only", "[HomePlugins]")
{
    const json card = plugin_card(sample_view());

    CHECK(card["plugin_key"] == "hello_script");
    CHECK(card["name"] == "Hello");
    CHECK(card["version"] == "1.2.0");
    CHECK(card["author"] == "Edge");
    CHECK(card["description"] == "A short description.");
    CHECK(card["source"] == "local");
    CHECK(card["loaded"] == true);
    CHECK(card["enabled"] == true);
    CHECK(card["loading"] == false);
    CHECK(card["can_run"] == true);
    CHECK(card["update_available"] == false);
    CHECK(card["trust"] == "");
    CHECK(card["in_process_pipeline"] == false);
    CHECK(card["running_unsandboxed"] == false);
    REQUIRE(card["types"].size() == 1);
    CHECK(card["types"][0] == "script");
    REQUIRE(card["capabilities"].size() == 1);
    CHECK(card["capabilities"][0]["name"] == "hello");
    CHECK(card["capabilities"][0]["type"] == "script");
    CHECK(card["capabilities"][0]["enabled"] == true);

    CHECK_FALSE(plugin_card_leaks_path(card));
    CHECK_FALSE(card.contains("entry_path"));
    CHECK_FALSE(card.contains("plugin_root"));
    CHECK_FALSE(card.contains("path"));
    CHECK_FALSE(card.contains("thumbnail_url"));
    CHECK_FALSE(card.contains("sharing_token"));
    CHECK(card["run_state"] == "");
    CHECK(card["run_message"] == "");
}

TEST_CASE("home plugins: run_state is only running, success, or failure", "[HomePlugins]")
{
    PluginView running = sample_view();
    running.run_state  = "running";
    json card          = plugin_card(running);
    CHECK(card["run_state"] == "running");
    CHECK(card["run_message"] == "");

    PluginView ok     = sample_view();
    ok.run_state      = "success";
    ok.run_message    = "sync-ok";
    card              = plugin_card(ok);
    CHECK(card["run_state"] == "success");
    CHECK(card["run_message"] == "sync-ok");

    PluginView fail  = sample_view();
    fail.run_state   = "failure";
    fail.run_message = "boom";
    card             = plugin_card(fail);
    CHECK(card["run_state"] == "failure");
    CHECK(card["run_message"] == "boom");

    PluginView junk = sample_view();
    junk.run_state  = "queued";
    junk.run_message = std::string(500, 'x');
    card            = plugin_card(junk);
    CHECK(card["run_state"] == "");
    CHECK(card["run_message"].get<std::string>().size() == 400);

    CHECK_FALSE(plugin_card_leaks_path(card));
}

TEST_CASE("home plugins: sanitize strips host paths", "[HomePlugins]")
{
    json dirty = plugin_card(sample_view());
    dirty["entry_path"]     = "/home/me/orca_plugins/hello/hello.py";
    dirty["plugin_root"]    = "C:\\Users\\me\\orca_plugins\\hello";
    dirty["path"]           = "/etc/passwd";
    dirty["thumbnail_url"]  = "https://example.invalid/x.png";
    dirty["sharing_token"]  = "tok";
    REQUIRE(plugin_card_leaks_path(dirty));

    const json clean = sanitize_plugin_card(dirty);
    CHECK_FALSE(plugin_card_leaks_path(clean));
    CHECK(clean["plugin_key"] == "hello_script");
    CHECK_FALSE(clean.contains("entry_path"));
    CHECK_FALSE(clean.contains("plugin_root"));
    CHECK_FALSE(clean.contains("path"));
    CHECK_FALSE(clean.contains("thumbnail_url"));
    CHECK_FALSE(clean.contains("sharing_token"));
}

TEST_CASE("home plugins: host envelope shape", "[HomePlugins]")
{
    PluginView err = sample_view();
    err.plugin_key = "broken";
    err.error      = "manifest is invalid";
    err.loaded     = false;
    err.enabled    = false;
    err.types      = { "slicing-pipeline" };
    err.in_process_pipeline = true;

    const json msg = plugins_message({ sample_view(), err }, false, "scan failed");
    CHECK(msg["type"] == "plugins");
    CHECK(msg["loading"] == false);
    CHECK(msg["error"] == "scan failed");
    CHECK(msg["catalog"] == false); // Phase 11 placeholder
    CHECK(msg["host_fallback"] == false);
    REQUIRE(msg["items"].size() == 2);
    CHECK_FALSE(plugin_card_leaks_path(msg["items"][0]));
    CHECK_FALSE(plugin_card_leaks_path(msg["items"][1]));
    CHECK(msg["items"][1]["in_process_pipeline"] == true);
    CHECK(msg["items"][1]["running_unsandboxed"] == false);

    PluginView unsandboxed = sample_view();
    unsandboxed.running_unsandboxed = true;
    CHECK(plugin_card(unsandboxed)["running_unsandboxed"] == true);
    CHECK(msg["items"][1]["error"] == "manifest is invalid");

    const json loading = plugins_message({}, true, "");
    CHECK(loading["loading"] == true);
    CHECK(loading["items"].empty());
    CHECK(loading["catalog"] == false);

    PluginView nameless;
    nameless.plugin_key.clear();
    const json skipped = plugins_message({ nameless }, false, "");
    CHECK(skipped["items"].empty());

    PluginView script_only;
    script_only.plugin_key = "script_only";
    script_only.types      = { "script" };
    const json run = plugin_card(script_only);
    CHECK(run["can_run"] == true);
    CHECK(run["trust"] == "");
    CHECK_FALSE(run.contains("catalog"));

    const json fallback = plugins_message({}, false, "", true);
    CHECK(fallback["host_fallback"] == true);
}

TEST_CASE("home plugins: the page may only name keys the host listed", "[HomePlugins]")
{
    const std::vector<std::string> listed{ "hello_script", "other" };
    CHECK(is_listed_plugin_key("hello_script", listed));
    CHECK(is_listed_plugin_key("other", listed));
    CHECK_FALSE(is_listed_plugin_key("", listed));
    CHECK_FALSE(is_listed_plugin_key("Hello_script", listed));
    CHECK_FALSE(is_listed_plugin_key("missing", listed));
    CHECK_FALSE(is_listed_plugin_key("hello_script", {}));
    CHECK_FALSE(is_listed_plugin_key("/home/me/orca_plugins/hello", listed));
    CHECK_FALSE(is_listed_plugin_key("C:\\Users\\me\\orca_plugins\\hello", listed));
    CHECK_FALSE(is_listed_plugin_key("../plugins/ultranet", listed));
    CHECK_FALSE(is_listed_plugin_key("hello/../../plugins", listed));
    // A path-shaped key is refused even if the host list were wrong.
    CHECK_FALSE(is_listed_plugin_key("a/b", { "a/b" }));
}

TEST_CASE("home plugins: plugin_run only accepts a plugin_key the host listed", "[HomePlugins]")
{
    // GUI/HomePlugins.cpp ignores plugin_run unless listed(key), which is is_listed_plugin_key.
    const std::vector<std::string> listed{ "hello_script" };
    CHECK(is_listed_plugin_key("hello_script", listed));
    CHECK_FALSE(is_listed_plugin_key("not_listed", listed));
    CHECK_FALSE(is_listed_plugin_key("{data_dir}/plugins/hello", listed));
    CHECK_FALSE(is_listed_plugin_key("C:\\Users\\me\\plugins\\hello", listed));
}

TEST_CASE("home plugins: Permissions and Configure only name a listed plugin_key", "[HomePlugins]")
{
    // HomePlugins.cpp opens the inspector for plugin_permissions / plugin_configure only when
    // listed(key). The page posts {command, key}; it never sees plugin_root or {data_dir}/plugins.
    const std::vector<std::string> listed{ "hello_script" };
    CHECK(is_listed_plugin_key("hello_script", listed));
    CHECK_FALSE(is_listed_plugin_key("not_listed", listed));
    CHECK_FALSE(is_listed_plugin_key("{data_dir}/plugins/hello", listed));
    CHECK_FALSE(is_listed_plugin_key("C:\\Users\\me\\plugins\\hello", listed));
    CHECK_FALSE(is_listed_plugin_key("../plugins/ultranet", listed));
}

TEST_CASE("home plugins: capability toggle only names a listed (name, type) triple", "[HomePlugins]")
{
    const std::vector<PluginCapabilityView> listed{ { "hello", "script", true }, { "pipe", "slicing-pipeline", false } };
    CHECK(is_listed_capability("hello", "script", listed));
    CHECK(is_listed_capability("pipe", "slicing-pipeline", listed));
    CHECK_FALSE(is_listed_capability("hello", "slicing-pipeline", listed));
    CHECK_FALSE(is_listed_capability("hello", "", listed));
    CHECK_FALSE(is_listed_capability("", "script", listed));
    CHECK_FALSE(is_listed_capability("missing", "script", listed));
    CHECK_FALSE(is_listed_capability("hello", "script", {}));
}

TEST_CASE("home plugins: run_message keeps a traceback but strips absolute paths", "[HomePlugins]")
{
    const std::string raw =
        "Traceback (most recent call last):\n"
        "  File \"/home/me/.config/EdgeSlicer/orca_plugins/Hello/Hello.py\", line 12, in execute\n"
        "    raise RuntimeError('boom')\n"
        "RuntimeError: boom\n";
    const std::string cleaned = sanitize_run_message(raw);
    CHECK(cleaned.find("/home/me/") == std::string::npos);
    CHECK(cleaned.find("File \"Hello.py\"") != std::string::npos);
    CHECK(cleaned.find("RuntimeError: boom") != std::string::npos);

    CHECK(sanitize_run_message("ok") == "ok");
    CHECK(sanitize_run_message(std::string(500, 'x')).size() == 400);
}
