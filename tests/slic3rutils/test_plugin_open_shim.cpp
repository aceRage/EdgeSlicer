// The open shim (owner go 2026-12-03, feat/plugins-open-shim): plugin/PluginOpenApi (URL filter,
// path containment, executable types, consent per plugin and version, rate limit) with a fake UI,
// and the helper-side Python shim end to end (webbrowser / os.startfile / subprocess / os.system)
// through a real edge-plugin-host. No browser, file manager or program is ever started here: the
// fake UI only records what EdgeSlicer would have done. Only the fixture plugins written here run.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginOpenApi.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginPages.hpp>
#include <slic3r/plugin/ipc/PluginHostChild.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace po = plugin_open;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

// Records what EdgeSlicer would have done; never launches anything.
struct FakeOpenUi : po::OpenUi
{
    std::mutex               mutex;
    bool                     shown = true;
    po::UrlAnswer            answer{true, false};
    int                      ask_delay_ms = 0;
    int                      asked        = 0;
    std::vector<std::string> urls, folders, files, revealed;

    po::UiState state() override
    {
        po::UiState s;
        s.window_shown = shown;
        return s;
    }
    po::UrlAnswer ask_url(const po::UrlQuestion&) override
    {
        if (ask_delay_ms > 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(ask_delay_ms));
        std::lock_guard<std::mutex> lock(mutex);
        ++asked;
        return answer;
    }
    bool launch_url(const std::string& url, std::string&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        urls.push_back(url);
        return true;
    }
    bool open_folder(const fs::path& dir, std::string&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        folders.push_back(dir.filename().string());
        return true;
    }
    bool open_file(const fs::path& file, std::string&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        files.push_back(file.filename().string());
        return true;
    }
    bool reveal(const fs::path& item, std::string&) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        revealed.push_back(item.filename().string());
        return true;
    }
};

struct ScopedFakeUi
{
    FakeOpenUi ui;
    ScopedFakeUi()
    {
        po::set_open_ui_for_testing(&ui);
        po::reset_rate_limit_for_testing();
    }
    ~ScopedFakeUi()
    {
        po::set_open_ui_for_testing(nullptr);
        po::set_rate_limit_for_testing(0);
        po::reset_rate_limit_for_testing();
    }
};

void touch(const fs::path& p, const std::string& text = "x")
{
    fs::create_directories(p.parent_path());
    boost::nowide::ofstream out(p.string(), std::ios::binary);
    out << text;
}

po::OpenCall url_call(const std::string& url, const std::string& version = "1.0")
{
    po::OpenCall c;
    c.method         = po::k_method_open_url;
    c.plugin_key     = "OpenShim_Unit";
    c.plugin_name    = "Open Shim Unit";
    c.plugin_version = version;
    c.args           = json{{"url", url}};
    return c;
}

po::OpenCall path_call(const std::string& method, const fs::path& storage, const fs::path& p)
{
    po::OpenCall c;
    c.method         = method;
    c.plugin_key     = "OpenShim_Unit";
    c.plugin_version = "1.0";
    c.storage_dir    = storage;
    c.args           = json{{"path", p.string()}};
    return c;
}

bool refused(const po::OpenOutcome& o) { return !o.ok && o.error.rfind(po::k_refused_prefix, 0) == 0; }

} // namespace

// ---- URL rules ----------------------------------------------------------------------------------

TEST_CASE("Open shim: only http and https links with a host pass the URL filter", "[PluginOpenShim]")
{
    CHECK(po::url_refusal("https://example.com").empty());
    CHECK(po::url_refusal("http://example.com/a?b=1#c").empty());
    CHECK(po::url_refusal("HTTPS://Example.com/").empty());
    CHECK(po::url_refusal("https://[::1]:8080/x").empty());

    CHECK_FALSE(po::url_refusal("").empty());
    CHECK_FALSE(po::url_refusal("javascript:alert(1)").empty());
    CHECK_FALSE(po::url_refusal("file:///C:/Windows/notepad.exe").empty());
    CHECK_FALSE(po::url_refusal("mailto:a@b.c").empty());
    CHECK_FALSE(po::url_refusal("ftp://example.com").empty());
    CHECK_FALSE(po::url_refusal("ms-settings:privacy").empty());
    CHECK_FALSE(po::url_refusal("https://").empty());
    CHECK_FALSE(po::url_refusal("https:///path").empty());
    CHECK_FALSE(po::url_refusal("https://exa mple.com").empty());
    CHECK_FALSE(po::url_refusal("https://example.com/\n").empty());
    CHECK_FALSE(po::url_refusal("https://example.com\\..\\x").empty());
    CHECK_FALSE(po::url_refusal("https://example.com/\"onload").empty());
    CHECK_FALSE(po::url_refusal("https://example.com/" + std::string(po::k_max_url_bytes, 'a')).empty());

    CHECK(po::url_host("https://User:pw@Example.COM:8443/x") == "example.com");
    CHECK(po::url_host("http://example.com?x=@evil") == "example.com");
    CHECK(po::url_has_userinfo("https://bank.com@evil.example/"));
    CHECK(po::url_host("https://bank.com@evil.example/") == "evil.example");
    CHECK_FALSE(po::url_has_userinfo("https://example.com/a@b"));
}

// ---- file types ---------------------------------------------------------------------------------

TEST_CASE("Open shim: programs, scripts and shortcuts are never opened, only revealed", "[PluginOpenShim]")
{
    for (const char* name : {"tool.exe", "TOOL.EXE", "run.bat", "run.cmd", "x.ps1", "x.vbs", "x.js", "x.lnk", "setup.msi", "x.com",
                             "x.scr", "x.hta", "x.jar", "x.reg", "x.url", "x.app", "x.command", "x.sh", "x.py", "x.pyw", "x.desktop",
                             "x.AppImage", "tool.exe.", "tool.exe ", "report.exe.txt", "a.b.cmd"}) {
        INFO(name);
        CHECK(po::is_executable_name(name));
        CHECK(po::action_for_file_name(name) == po::PathAction::Reveal);
    }
    CHECK_FALSE(po::is_executable_name("notes.txt"));
    CHECK_FALSE(po::is_executable_name("exe"));
    CHECK(po::action_for_file_name("notes.txt") == po::PathAction::OpenFile);
    CHECK(po::action_for_file_name("Report.PDF") == po::PathAction::OpenFile);
    CHECK(po::action_for_file_name("shot.png") == po::PathAction::OpenFile);
    CHECK(po::action_for_file_name("part.stl") == po::PathAction::Import);
    CHECK(po::action_for_file_name("plate.3mf") == po::PathAction::Import);
    CHECK(po::action_for_file_name("page.html") == po::PathAction::Reveal);
    CHECK(po::action_for_file_name("image.svg") == po::PathAction::Reveal);
    CHECK(po::action_for_file_name("noext") == po::PathAction::Reveal);
}

// ---- path containment ---------------------------------------------------------------------------

TEST_CASE("Open shim: paths must stay inside the plugin's storage folder or a granted one", "[PluginOpenShim]")
{
    ScopedTemporaryDir tmp("orca-open-shim-paths");
    const fs::path     storage = tmp.path() / "plugin_data" / "OpenShim_Unit";
    const fs::path     outside = tmp.path() / "elsewhere";
    touch(storage / "notes.txt");
    touch(storage / "sub" / "deep.txt");
    touch(outside / "secret.txt");
    fs::create_directories(storage / "folder");

    auto none = std::function<bool(const fs::path&)>();
    CHECK(po::check_path(storage, (storage / "notes.txt").string(), none).ok);
    CHECK(po::check_path(storage, (storage / "sub" / "deep.txt").string(), none).ok);
    const po::PathCheck folder = po::check_path(storage, (storage / "folder").string(), none);
    CHECK(folder.ok);
    CHECK(folder.is_directory);

    CHECK_FALSE(po::check_path(storage, (outside / "secret.txt").string(), none).ok);
    CHECK_FALSE(po::check_path(storage, (storage / ".." / "notes.txt").string(), none).ok);
    CHECK_FALSE(po::check_path(storage, (storage / "sub" / ".." / ".." / ".." / "elsewhere" / "secret.txt").string(), none).ok);
    CHECK_FALSE(po::check_path(storage, "notes.txt", none).ok);                         // relative
    CHECK_FALSE(po::check_path(storage, (storage / "missing.txt").string(), none).ok); // must exist
    CHECK_FALSE(po::check_path(storage, std::string("\0", 1), none).ok);
    // The storage folder's parent (plugin_data) is not inside it.
    CHECK_FALSE(po::check_path(storage, storage.parent_path().string(), none).ok);

    // A grant reaches outside; it must cover the path itself.
    auto grant = [&outside](const fs::path& p) { return p.string().rfind(outside.string(), 0) == 0; };
    CHECK(po::check_path(storage, (outside / "secret.txt").string(), grant).ok);

#ifdef _WIN32
    CHECK_FALSE(po::check_path(storage, "\\\\server\\share\\notes.txt", grant).ok);
    CHECK_FALSE(po::check_path(storage, "\\\\?\\" + (storage / "notes.txt").string(), none).ok);
    CHECK_FALSE(po::check_path(storage, "\\\\.\\C:\\Windows", none).ok);
    CHECK_FALSE(po::check_path(storage, (storage / "notes.txt").string() + ":hidden", none).ok); // alternate data stream
    CHECK_FALSE(po::check_path(storage, (storage / "notes.txt.").string(), none).ok);           // trailing dot
    CHECK_FALSE(po::check_path(storage, (storage / "notes.txt ").string(), none).ok);           // trailing space
    CHECK_FALSE(po::check_path(storage, (storage / "CON").string(), none).ok);                  // a device name
    // Case does not matter on Windows: the same folder spelled differently is still inside.
    std::string upper = (storage / "notes.txt").string();
    for (char& ch : upper)
        ch = char(std::toupper(static_cast<unsigned char>(ch)));
    CHECK(po::check_path(storage, upper, none).ok);
#endif

    // A link inside the storage folder that leads out is refused even though it sits inside.
    boost::system::error_code ec;
    fs::create_directory_symlink(outside, storage / "link_out", ec);
    if (!ec) {
        CHECK_FALSE(po::check_path(storage, (storage / "link_out" / "secret.txt").string(), none).ok);
        // ...and one that stays inside is refused too (no links below the storage folder).
        fs::create_directory_symlink(storage / "sub", storage / "link_in", ec);
        if (!ec)
            CHECK_FALSE(po::check_path(storage, (storage / "link_in" / "deep.txt").string(), none).ok);
    } else {
        WARN("directory symlinks are not available here (" << ec.message() << "); link cases not checked");
    }
}

// ---- the call with a fake UI ----------------------------------------------------------------------

TEST_CASE("Open shim: a link is asked about, and Always is remembered per plugin and version", "[PluginOpenShim]")
{
    ScopedDataDir data_dir_guard("open-shim-consent");
    ScopedFakeUi  fake;
    std::string   error;
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", error);

    // Don't open (the default answer of the dialog): nothing launched, not an error.
    fake.ui.answer          = {false, false};
    po::OpenOutcome outcome = po::run_open(url_call("https://example.com/a"));
    REQUIRE(outcome.ok);
    CHECK(outcome.value.value("opened", true) == false);
    CHECK(fake.ui.asked == 1);
    CHECK(fake.ui.urls.empty());

    // Open once: launched, nothing remembered.
    fake.ui.answer = {true, false};
    outcome        = po::run_open(url_call("https://example.com/b"));
    REQUIRE(outcome.ok);
    CHECK(outcome.value.value("opened", false));
    CHECK(fake.ui.asked == 2);
    REQUIRE(fake.ui.urls.size() == 1);
    CHECK(fake.ui.urls[0] == "https://example.com/b");
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", "1.0") == plugin_trust::LanAccess::Unknown);

    // Always: remembered for this version; the next link opens without a question.
    fake.ui.answer = {true, true};
    REQUIRE(po::run_open(url_call("https://example.com/c")).ok);
    CHECK(fake.ui.asked == 3);
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", "1.0") == plugin_trust::LanAccess::Allowed);
    REQUIRE(po::run_open(url_call("https://example.com/d")).ok);
    CHECK(fake.ui.asked == 3);
    CHECK(fake.ui.urls.size() == 3);

    // A new version of the plugin asks again.
    po::reset_rate_limit_for_testing();
    REQUIRE(po::run_open(url_call("https://example.com/e", "2.0")).ok);
    CHECK(fake.ui.asked == 4);

    // Turned off on the card: refused without a question.
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", "2.0", false, error));
    CHECK(refused(po::run_open(url_call("https://example.com/f", "2.0"))));
    CHECK(fake.ui.asked == 4);
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", error);

    // Bad links never reach the question.
    CHECK(refused(po::run_open(url_call("javascript:alert(1)"))));
    CHECK(refused(po::run_open(url_call("file:///C:/x.exe"))));
    CHECK(fake.ui.asked == 4);
}

TEST_CASE("Open shim: an unconfined plugin's link is not asked about, but a turned-off card and the URL rules stay",
          "[PluginOpenShim][PluginUnconfined]")
{
    // Unsandboxed mode (design 2.5): consent is treated as given; content checks stay.
    ScopedDataDir data_dir_guard("open-shim-unconfined");
    ScopedFakeUi  fake;
    std::string   error;
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", error);

    fake.ui.answer       = {false, false}; // would not open, if it were asked
    po::OpenCall call    = url_call("https://example.com/u");
    call.unconfined      = true;
    po::OpenOutcome done = po::run_open(call);
    REQUIRE(done.ok);
    CHECK(done.value.value("opened", false));
    CHECK(fake.ui.asked == 0);
    CHECK(fake.ui.urls == std::vector<std::string>{"https://example.com/u"});
    // Nothing is stored.
    CHECK(plugin_trust::network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", "1.0") == plugin_trust::LanAccess::Unknown);

    // The URL rules stay.
    po::OpenCall bad = url_call("javascript:alert(1)");
    bad.unconfined   = true;
    CHECK(refused(po::run_open(bad)));
    po::OpenCall file = url_call("file:///C:/x.exe");
    file.unconfined   = true;
    CHECK(refused(po::run_open(file)));

    // Turned off on the card: refused without a question.
    REQUIRE(plugin_trust::set_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", "1.0", false, error));
    CHECK(refused(po::run_open(call)));
    CHECK(fake.ui.asked == 0);
    plugin_trust::clear_network_access(plugin_trust::NetworkScope::Links, "OpenShim_Unit", error);

    // The same plugin in the sandbox is asked.
    po::reset_rate_limit_for_testing();
    REQUIRE(po::run_open(url_call("https://example.com/s")).ok);
    CHECK(fake.ui.asked == 1);
}

TEST_CASE("Open shim: refused while loading, in a slicing step, without a window, and when flooding", "[PluginOpenShim]")
{
    ScopedDataDir data_dir_guard("open-shim-contexts");
    ScopedFakeUi  fake;

    po::OpenCall c = url_call("https://example.com");
    c.during_load  = true;
    CHECK(refused(po::run_open(c)));
    c.during_load     = false;
    c.may_block_on_ui = false;
    CHECK(refused(po::run_open(c)));
    c.may_block_on_ui = true;
    fake.ui.shown     = false;
    CHECK(refused(po::run_open(c)));
    fake.ui.shown = true;
    CHECK(fake.ui.asked == 0);

    // A bad call is not a refusal.
    po::OpenCall bad = c;
    bad.args         = json{{"url", 5}};
    CHECK_FALSE(po::run_open(bad).ok);
    CHECK_FALSE(refused(po::run_open(bad)));

    // Rate limit: k_rate_limit opens in the window, then refused (also when always allowed).
    for (int i = 0; i < po::k_rate_limit; ++i)
        CHECK(po::run_open(c).ok);
    CHECK(refused(po::run_open(c)));
    CHECK(int(fake.ui.urls.size()) == po::k_rate_limit);
}

TEST_CASE("Open shim: open_path opens documents and folders, reveals programs, imports models", "[PluginOpenShim]")
{
    ScopedDataDir      data_dir_guard("open-shim-paths-call");
    ScopedFakeUi       fake;
    ScopedTemporaryDir tmp("orca-open-shim-call");
    const fs::path     storage = tmp.path() / "plugin_data" / "OpenShim_Unit";
    touch(storage / "notes.txt");
    touch(storage / "tool.exe");
    touch(storage / "run.bat");
    touch(storage / "page.html");
    touch(storage / "part.stl", "solid x\nendsolid x\n");
    fs::create_directories(storage / "reports");
    fs::create_directories(storage / "Bundle.app");

    auto open = [&](const fs::path& p) { return po::run_open(path_call(po::k_method_open_path, storage, p)); };

    po::OpenOutcome o = open(storage / "notes.txt");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "file");
    o = open(storage / "reports");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "folder");
    o = open(storage / "tool.exe");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "reveal");
    o = open(storage / "run.bat");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "reveal");
    po::reset_rate_limit_for_testing();
    o = open(storage / "page.html");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "reveal");
    o = open(storage / "Bundle.app");
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "reveal");

    CHECK(fake.ui.files == std::vector<std::string>{"notes.txt"});
    CHECK(fake.ui.folders == std::vector<std::string>{"reports"});
    CHECK(fake.ui.revealed == std::vector<std::string>{"tool.exe", "run.bat", "page.html", "Bundle.app"});
    CHECK(fake.ui.asked == 0); // paths are not asked about

    // A model file goes to import_files (its own dialog); without that hook it is refused.
    po::reset_rate_limit_for_testing();
    po::OpenCall model = path_call(po::k_method_open_path, storage, storage / "part.stl");
    CHECK(refused(po::run_open(model)));
    json seen;
    model.import_files = [&seen](const json& args, json& value, std::string&) {
        seen  = args;
        value = json{{"imported", json::array({"part.stl"})}};
        return true;
    };
    o = po::run_open(model);
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "import");
    REQUIRE(seen.contains("paths"));
    CHECK(seen["paths"].size() == 1);

    // reveal_path reveals anything accepted, programs included; never opens.
    o = po::run_open(path_call(po::k_method_reveal_path, storage, storage / "notes.txt"));
    REQUIRE(o.ok);
    CHECK(o.value.value("action", "") == "reveal");
    CHECK(fake.ui.files.size() == 1);

    // Outside the storage folder: refused.
    CHECK(refused(po::run_open(path_call(po::k_method_open_path, storage, tmp.path()))));
}

// ---- the Python shim in a real helper -------------------------------------------------------------

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-open-shim-python"};
    bool          initialized = false;

    ScopedPluginManager() { initialized = PluginManager::instance().initialize(); }
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct ScopedEventTimeout
{
    explicit ScopedEventTimeout(int ms) { PluginHostClient::set_event_timeout_for_testing(ms); }
    ~ScopedEventTimeout() { PluginHostClient::set_event_timeout_for_testing(0); }
};

void write_plugin(const ScopedDataDir& data_dir_guard, const std::string& stem, const std::string& source)
{
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / stem;
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / (stem + ".py")).string(), std::ios::binary);
    out << source;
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
    REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
    return completion;
}

// Every way the shim covers, plus one it must leave alone. The results come back as JSON.
const char* const SHIM_PROBE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Open Shim Probe"
# type = "script"
# ///
import json, os, subprocess, webbrowser, orca

class OpenProbe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "OpenProbe"
    def execute(self):
        st = orca.host.plugin.storage()
        txt = os.path.join(st, "notes.txt")
        exe = os.path.join(st, "tool.exe")
        for p in (txt, exe):
            with open(p, "w", encoding="utf-8") as f:
                f.write("x")
        os.makedirs(os.path.join(st, "reports"), exist_ok=True)
        out = {}
        def t(name, fn):
            try:
                out[name] = repr(fn())
            except Exception as e:
                out[name] = type(e).__name__ + ": " + str(e)
        t("wb", lambda: webbrowser.open("https://example.com/wb"))
        t("wb_get", lambda: webbrowser.get().open_new_tab("https://example.com/get"))
        t("wb_js", lambda: webbrowser.open("javascript:alert(1)"))
        t("txt", lambda: subprocess.run(["xdg-open", txt]).returncode)
        t("exe", lambda: subprocess.call(["explorer", exe]))
        t("reveal", lambda: subprocess.run(["explorer", "/select," + txt]).returncode)
        t("system", lambda: os.system('start "" "https://example.com/system"'))
        t("folder", lambda: subprocess.Popen(["open", os.path.join(st, "reports")]).wait())
        t("outside", lambda: subprocess.run(["xdg-open", os.path.dirname(st)]).returncode)
        t("other", lambda: subprocess.run(["edge-shim-no-such-program-xyz"], capture_output=True).returncode)
        t("isinstance", lambda: isinstance(subprocess.Popen(["xdg-open", txt]), subprocess.Popen))
        if hasattr(os, "startfile"):
            t("startfile", lambda: os.startfile("https://example.com/startfile"))
        return orca.ExecutionResult.success(json.dumps(out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(OpenProbe)
)PY";

// A page whose button opens a link: the owner's hand-test path (page -> on_message -> webbrowser).
const char* const SHIM_PAGE_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Open Shim Page"
# type = "pages"
# ///
import os, webbrowser, orca

class Links(orca.pages.PagesPluginCapabilityBase):
    def get_name(self):
        return "Links"
    def get_ui(self):
        return "<html><body><button>open</button></body></html>"
    def on_message(self, data):
        opened = webbrowser.open(data["url"]) if isinstance(data, dict) and "url" in data else None
        self.post_message({"opened": opened, "pid": os.getpid()})

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Links)
)PY";

} // namespace

TEST_CASE("Open shim: webbrowser, os.startfile, subprocess and os.system in the helper reach EdgeSlicer's rules",
          "[PluginOpenShim][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-open-shim-hosted");
    ScopedFakeUi  fake;
    po::set_rate_limit_for_testing(100);
    write_plugin(data_dir_guard, "OpenShim_Probe", SHIM_PROBE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "OpenShim_Probe", error));

    fake.ui.answer             = {true, false}; // Open once, every time
    const ScriptCompletion run = run_script(manager, "OpenShim_Probe", "OpenProbe");
    INFO(run.error);
    REQUIRE(run.error.empty());
    INFO(run.result.message);
    const json out = json::parse(run.result.message);

    CHECK(out.value("wb", "") == "True");
    CHECK(out.value("wb_get", "") == "True");
    CHECK(out.value("wb_js", "") == "False");
    CHECK(out.value("txt", "") == "0");
    CHECK(out.value("exe", "") == "0");
    CHECK(out.value("reveal", "") == "0");
    CHECK(out.value("system", "") == "0");
    CHECK(out.value("folder", "") == "0");
    CHECK(out.value("outside", "").rfind("PermissionError", 0) == 0);
    CHECK(out.value("isinstance", "") == "True");
    // Not an open command: the shim leaves it to the sandbox exactly as before (not run here).
    CHECK(out.value("other", "") != "0");

    std::vector<std::string> expect_urls = {"https://example.com/wb", "https://example.com/get", "https://example.com/system"};
#ifdef _WIN32
    CHECK(out.value("startfile", "") == "None");
    expect_urls.push_back("https://example.com/startfile");
#endif
    CHECK(fake.ui.urls == expect_urls);
    CHECK(fake.ui.asked == int(expect_urls.size()));
    CHECK(fake.ui.files == std::vector<std::string>{"notes.txt", "notes.txt"});
    CHECK(fake.ui.revealed == std::vector<std::string>{"tool.exe", "notes.txt"});
    CHECK(fake.ui.folders == std::vector<std::string>{"reports"});

    manager.unload_plugin("OpenShim_Probe");
}

TEST_CASE("Open shim: a slow answer to the link question does not count against a page message's time limit",
          "[PluginOpenShim][PluginPageTabs][PluginIpc][Python][spawn]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    HelperImport  helper_import;
    ScopedDataDir data_dir_guard("plugin-open-shim-page");
    ScopedFakeUi  fake;
    write_plugin(data_dir_guard, "OpenShim_Page", SHIM_PAGE_SOURCE);
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(load_and_wait(manager, "OpenShim_Page", error));

    const PluginCapabilityId id{PluginCapabilityType::Pages, "Links", "OpenShim_Page"};
    REQUIRE(plugin_pages::is_live_page(id));

    std::mutex              mutex;
    std::condition_variable cv;
    std::vector<json>       posts;
    plugin_pages::PageViewCallbacks cb;
    cb.post = [&](const json& data) {
        std::lock_guard<std::mutex> lock(mutex);
        posts.push_back(data);
        cv.notify_all();
    };
    const int token = plugin_pages::register_view(id, cb);
    auto      wait  = [&](std::size_t n) {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, std::chrono::seconds(60), [&] { return posts.size() >= n; });
        return posts.size() >= n ? posts[n - 1] : json();
    };

    // A first message (no link) starts the helper.
    REQUIRE(plugin_pages::send_message(id, json{{"hello", 1}}));
    const json first = wait(1);
    REQUIRE(first.is_object());
    const long long pid = first.value("pid", 0LL);

    {
        // The person takes longer than the event limit to answer.
        ScopedEventTimeout short_limit(1500);
        fake.ui.answer       = {true, false};
        fake.ui.ask_delay_ms = 2500;
        REQUIRE(plugin_pages::send_message(id, json{{"url", "https://example.com/page"}}));
        const json second = wait(2);
        INFO(second.dump());
        REQUIRE(second.is_object());
        CHECK(second.value("opened", false));
        CHECK(second.value("pid", 0LL) == pid);
    }
    CHECK(fake.ui.urls == std::vector<std::string>{"https://example.com/page"});

    plugin_pages::unregister_view(token);
    manager.unload_plugin("OpenShim_Page");
}

TEST_CASE("Open shim: in an unconfined helper only the slicer is routed", "[PluginOpenShim][PluginUnconfined][Python]")
{
    // Design 2.5: everything else goes to the OS directly. The plan comes from a scratch copy of the
    // shim that patches nothing in this process.
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    struct Case
    {
        std::vector<std::string> argv;
        const char*              sandboxed;
        const char*              unconfined;
    };
    const std::vector<Case> cases = {
        {{"explorer", "C:/x/notes.txt"}, "open", "none"},
        {{"explorer", "/select,C:/x/notes.txt"}, "reveal", "none"},
        {{"xdg-open", "https://example.com"}, "open", "none"},
        {{"cmd", "/c", "start", "", "https://example.com"}, "open", "none"},
        {{"open", "-R", "/tmp/x"}, "reveal", "none"},
        {{"orca-slicer", "/tmp/a.stl", "/tmp/b.3mf"}, "import", "import"},
        {{"EdgeSlicer.exe", "C:/x/a.stl"}, "import", "import"},
        {{"open", "-a", "OrcaSlicer.app", "/tmp/a.stl"}, "import", "import"},
        {{"orca-slicer", "--help"}, "none", "none"},
        {{"blender", "/tmp/a.blend"}, "none", "none"},
    };
    for (size_t i = 0; i < cases.size(); ++i) {
        DYNAMIC_SECTION("command " << i << " " << cases[i].argv.front())
        {
            std::string              kind_sandboxed, kind_unconfined, error;
            std::vector<std::string> patched_sandboxed, patched_unconfined;
            const bool ok_sandboxed = plugin_ipc::open_shim_plan_for_testing(cases[i].argv, false, kind_sandboxed, patched_sandboxed, error);
            INFO(error);
            REQUIRE(ok_sandboxed);
            const bool ok_unconfined = plugin_ipc::open_shim_plan_for_testing(cases[i].argv, true, kind_unconfined, patched_unconfined, error);
            INFO(error);
            REQUIRE(ok_unconfined);
            CHECK(kind_sandboxed == cases[i].sandboxed);
            CHECK(kind_unconfined == cases[i].unconfined);
        }
    }

    std::string              kind, error;
    std::vector<std::string> patched;
    REQUIRE(plugin_ipc::open_shim_plan_for_testing({"x"}, true, kind, patched, error));
#ifdef _WIN32
    CHECK(patched == std::vector<std::string>{"os.startfile", "subprocess.Popen", "os.system", "shutil.which"});
#else
    CHECK(patched == std::vector<std::string>{"subprocess.Popen", "os.system", "shutil.which"});
#endif
    REQUIRE(plugin_ipc::open_shim_plan_for_testing({"x"}, false, kind, patched, error));
    CHECK(std::find(patched.begin(), patched.end(), "webbrowser.open") != patched.end());
    CHECK(std::find(patched.begin(), patched.end(), "subprocess.Popen") != patched.end());
#ifdef _WIN32
    CHECK(std::find(patched.begin(), patched.end(), "os.startfile") != patched.end());
#endif
}
