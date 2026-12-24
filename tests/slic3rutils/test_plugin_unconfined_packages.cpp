// A plugin that runs without the sandbox has its own Python packages folder (owner 2026-12-23, option a
// of the shared-packages finding; PluginPrivatePackages.hpp), and what the security review of the same
// day added: other plugins' folders out of reach of any grant, helpers stopped by every switch that
// should stop them, and nothing imported that the tree hash skips.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDependencyLock.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginLoader.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginPrivatePackages.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>
#include "slic3r/plugin/EdgePythonInclude.hpp"

#include <pybind11/embed.h>
#include <pybind11/gil.h>

#include <boost/filesystem.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace py = pybind11;
using json   = nlohmann::json;
using plugin_ipc::PluginHostClient;

namespace {

void pk_write(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    boost::nowide::ofstream out(path.string().c_str(), std::ios::binary | std::ios::trunc);
    out << text;
}

bool wait_until(const std::function<bool()>& done, std::chrono::milliseconds limit)
{
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (done())
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return done();
}

struct Allow
{
    explicit Allow(int value) { set(value); }
    void set(int value)
    {
        plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, value);
        std::string error;
        if (value > 0)
            plugin_trust::set_unconfined_allowed(true, error);
    }
    ~Allow() { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, -1); }
};

struct Plugins
{
    ScopedDataDir python_data_dir{"upk-python"};
    bool          initialized = false;
    Plugins() { initialized = PluginManager::instance().initialize(); }
    ~Plugins() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

// Stands in for uv: writes one module per requirement name into the target folder.
struct FakeUv
{
    std::mutex               mutex;
    std::vector<std::string> targets; // "" = the shared folder
    bool                     fail{false};
    bool                     fail_own{false}; // only an install into a folder of the plugin's own

    FakeUv()
    {
        plugin_deps::set_installer_for_testing([this](const std::vector<std::string>& lines, const std::string& target, std::string& error) {
            std::lock_guard<std::mutex> lock(mutex);
            targets.push_back(target);
            if (fail || (fail_own && !target.empty())) {
                error = "no network";
                return false;
            }
            const fs::path dir = target.empty() ? fs::path(PythonInterpreter::shared_packages_dir()) : fs::path(target);
            for (const std::string& line : lines) {
                const std::string name = line.substr(0, line.find("=="));
                pk_write(dir / (name + ".py"), "WHERE = " + std::string(target.empty() ? "'shared'" : "'own'") + "\n");
            }
            return true;
        });
    }
    ~FakeUv() { plugin_deps::set_installer_for_testing({}); }
    std::vector<std::string> seen()
    {
        std::lock_guard<std::mutex> lock(mutex);
        return targets;
    }
};

const std::string k_requirement = "upk_own==1.0 --hash=sha256:" + std::string(64, 'a');

// `body` is execute(), indented by 8. `requirement` goes into the PEP 723 header.
std::string source(const std::string& name, const std::string& body, const std::string& requirement = std::string(), const std::string& tail = std::string())
{
    return "# /// script\n# requires-python = \">=3.12\"\n" +
           (requirement.empty() ? std::string() : "# dependencies = [\"" + requirement + "\"]\n") +
           "#\n# [tool.orcaslicer.plugin]\n# name = \"" + name +
           "\"\n# type = \"script\"\n# ///\nimport json, os, sys\nimport orca\n\n"
           "class Probe(orca.script.ScriptPluginCapabilityBase):\n    def get_name(self):\n        return \"" +
           name + "\"\n    def execute(self):\n        out = {'pid': os.getpid()}\n" + body +
           "        return orca.ExecutionResult.success(json.dumps(out))\n"
           "\n@orca.plugin\nclass Pkg(orca.base):\n    def register_capabilities(self):\n        orca.register_capability(Probe)\n" +
           tail;
}

ScriptCompletion run(PluginManager& manager, const std::string& key)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto                    launch = manager.launch_script_capability(key, key, [&](const ScriptCompletion& c) {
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

json run_json(PluginManager& manager, const std::string& key)
{
    const ScriptCompletion c = run(manager, key);
    INFO(c.error);
    REQUIRE(c.error.empty());
    INFO(c.result.message);
    return json::parse(c.result.message);
}

void install_and_load(PluginManager& manager, const ScopedDataDir& data, const std::string& key, const std::string& text, bool skip_deps = true)
{
    pk_write(data.plugins_dir() / key / (key + ".py"), text);
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, skip_deps);
    const bool loaded = manager.wait_for_plugin_load(key, std::chrono::seconds(150), error);
    INFO(error);
    REQUIRE(loaded);
}

std::string spawn_skip_reason(const Plugins& plugins)
{
    if (!plugin_ipc::helper_exists())
        return "edge-plugin-host is not next to the test binary";
    if (!plugin_ipc::unconfined_platform_supported())
        return "the mode is not offered on this platform yet (UM-4)";
    if (!test_os_sandbox_will_apply())
        return "the OS sandbox does not apply here, so there is nothing to compare";
    if (!plugins.initialized)
        return "Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error();
    return {};
}

} // namespace

// ---- the folder ----------------------------------------------------------------------------------

TEST_CASE("Own packages: installed once per version of the files, deleted with the choice, never used half done", "[PluginUnconfined][UnconfinedPackages][Python]")
{
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet (UM-4)");
    Plugins plugins;
    if (!plugins.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("upk-folder");
    Allow             allow(1);
    FakeUv            uv;
    const std::string key  = "Upk_Folder";
    const fs::path    file = data.plugins_dir() / key / (key + ".py");
    pk_write(file, source(key, "", k_requirement));
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    REQUIRE(descriptor.dependencies.size() == 1);
    const std::string hash = plugin_ipc::unconfined_choice_hash(key);
    const fs::path    dir  = plugin_private::folder(key, hash);
    CHECK(dir == data.dir / "python" / "packages_private" / (key + "-" + hash.substr(0, 16)));
    CHECK(plugin_private::packages_dir(key, hash) == dir / PythonInterpreter::python_abi_tag());
    CHECK(plugin_private::folder(key, "").empty());
    CHECK(plugin_private::folder(key, std::string(64, '/')).empty());

    // The choice without the packages: it is stored, but the plugin stays sandboxed.
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    CHECK(plugin_ipc::unconfined_chosen(key));
    CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);

    SECTION("an install that fails leaves nothing, and the plugin sandboxed")
    {
        uv.fail = true;
        CHECK_FALSE(plugin_private::prepare(descriptor, hash, error));
        CHECK(error == "no network");
        CHECK_FALSE(fs::exists(dir));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
    }
    SECTION("a leftover is wiped first; the marker makes it count; the spec names it")
    {
        pk_write(dir / PythonInterpreter::python_abi_tag() / "planted.py", "x = 1\n");
        CHECK_FALSE(plugin_private::ready(key, hash));
        REQUIRE(plugin_private::prepare(descriptor, hash, error));
        CHECK(uv.seen() == std::vector<std::string>{plugin_private::packages_dir(key, hash).string()});
        CHECK_FALSE(fs::exists(plugin_private::packages_dir(key, hash) / "planted.py"));
        CHECK(fs::exists(plugin_private::packages_dir(key, hash) / "upk_own.py"));
        CHECK(plugin_private::ready(key, hash));
        CHECK(plugin_ipc::unconfined_effective(key));
        const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(key);
        CHECK(spec.unconfined);
        CHECK(spec.private_packages == plugin_private::packages_dir(key, hash).string());
        for (const plugin_ipc::SandboxPath& p : spec.extra_paths)
            CHECK(p.path.find("packages_private") == std::string::npos);
        for (const std::string& p : spec.shared_runtime_paths)
            CHECK(p.find("packages_private") == std::string::npos);

        // The mode off: kept, not used.
        allow.set(0);
        plugin_private::sweep();
        CHECK(fs::exists(dir));
        CHECK_FALSE(plugin_ipc::make_sandbox_spec(key).unconfined);
        CHECK(plugin_ipc::make_sandbox_spec(key).private_packages.empty());
        allow.set(1);

        // An unreadable trust.json deletes nothing.
        const fs::path sidecar = plugin_trust::trust_sidecar_path();
        fs::rename(sidecar, sidecar.string() + ".keep");
        pk_write(sidecar, "{ not json");
        plugin_private::sweep();
        CHECK(fs::exists(dir));
        fs::remove(sidecar);
        fs::rename(sidecar.string() + ".keep", sidecar);

        SECTION("back in the sandbox")
        {
            REQUIRE(plugin_ipc::choose_sandboxed(key, error));
            CHECK_FALSE(fs::exists(dir));
        }
        SECTION("the plugin removed")
        {
            REQUIRE(manager.delete_plugin(key, error));
            CHECK_FALSE(fs::exists(dir));
        }
        SECTION("an update: another folder, empty until its own install")
        {
            pk_write(file, source(key, "", k_requirement, "# 1.1\n"));
            REQUIRE(approve_plugin_for_test(key, error));
            const std::string next = plugin_ipc::unconfined_choice_hash(key);
            REQUIRE(next != hash);
            CHECK(plugin_private::folder(key, next) != dir);
            CHECK_FALSE(plugin_private::ready(key, next));
            CHECK_FALSE(plugin_ipc::unconfined_effective(key));
            REQUIRE(plugin_private::ensure_folder(key, next, error));
            CHECK(fs::is_empty(plugin_private::packages_dir(key, next)));
        }
        SECTION("a file still open: deleted at the next sweep")
        {
#ifdef _WIN32
            const fs::path held   = plugin_private::packages_dir(key, hash) / "upk_own.py";
            HANDLE         handle = ::CreateFileW(held.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            REQUIRE(handle != INVALID_HANDLE_VALUE);
            REQUIRE(plugin_ipc::choose_sandboxed(key, error));
            CHECK(fs::exists(held));
            CHECK_FALSE(plugin_private::ready(key, hash)); // half deleted never counts
            ::CloseHandle(handle);
            plugin_private::sweep();
            CHECK_FALSE(fs::exists(dir));
#endif
        }
        SECTION("an orphan goes at the next sweep; an install going on elsewhere is left alone")
        {
            pk_write(plugin_private::root() / "Gone-0123456789abcdef" / "cp312.ready", "x");
            pk_write(plugin_private::root() / "Busy-0123456789abcdef" / "installing", "");
            plugin_private::sweep();
            CHECK_FALSE(fs::exists(plugin_private::root() / "Gone-0123456789abcdef"));
            CHECK(fs::exists(plugin_private::root() / "Busy-0123456789abcdef"));
            CHECK(fs::exists(dir));
            fs::last_write_time(plugin_private::root() / "Busy-0123456789abcdef" / "installing", std::time(nullptr) - 3600);
            plugin_private::sweep();
            CHECK_FALSE(fs::exists(plugin_private::root() / "Busy-0123456789abcdef"));
        }
    }
}

TEST_CASE("Own packages: uv gives the folder its own copies", "[PluginUnconfined][UnconfinedPackages][Python][slow]")
{
    const std::vector<std::string> args = plugin_loader::uv_install_args("py", "target", "req.txt", /*own_copies=*/true);
    const auto                     link = std::find(args.begin(), args.end(), "--link-mode");
    REQUIRE(link != args.end());
    CHECK(*(link + 1) == "copy");
    CHECK(std::find(args.begin(), args.end(), "--compile-bytecode") == args.end());

    Plugins plugins;
    if (!plugins.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    const std::string python = PythonInterpreter::bundled_python_executable();
    if (PythonInterpreter::bundled_uv_path().empty() || python.empty())
        SKIP("bundled uv or Python not found next to the test binary");

    // A wheel of our own, no network: uv's real installer with a local folder for the index.
    ScopedTemporaryDir dir("upk-uv");
    std::string        line;
    {
        py::gil_scoped_acquire gil;
        py::dict               scope;
        scope["__builtins__"] = py::module_::import("builtins");
        scope["d"]            = dir.path().generic_string();
        py::exec(R"PY(
import base64, hashlib, zipfile
files = {"upk_wheel.py": b"X = 1\n",
         "upk_wheel-1.0.dist-info/METADATA": b"Metadata-Version: 2.1\nName: upk-wheel\nVersion: 1.0\n",
         "upk_wheel-1.0.dist-info/WHEEL": b"Wheel-Version: 1.0\nGenerator: test\nRoot-Is-Purelib: true\nTag: py3-none-any\n"}
record = "".join("%s,sha256=%s,%d\n" % (n, base64.urlsafe_b64encode(hashlib.sha256(b).digest()).decode().rstrip("="), len(b)) for n, b in files.items())
files["upk_wheel-1.0.dist-info/RECORD"] = (record + "upk_wheel-1.0.dist-info/RECORD,,\n").encode()
name = d + "/upk_wheel-1.0-py3-none-any.whl"
with zipfile.ZipFile(name, "w") as z:
    for n, b in files.items():
        z.writestr(n, b)
line = "upk-wheel==1.0 --hash=sha256:" + hashlib.sha256(open(name, "rb").read()).hexdigest()
)PY",
                 scope);
        line = scope["line"].cast<std::string>();
    }
    pk_write(dir.path() / "req.txt", line + "\n");
    const auto install = [&](const std::string& target, bool own) {
        std::vector<std::string> a  = plugin_loader::uv_install_args(python, (dir.path() / target).string(), (dir.path() / "req.txt").string(), own);
        const auto               at = std::find(a.begin(), a.end(), "--index-url");
        a.erase(at, at + 2);
        a.insert(a.end(), {"--no-index", "--find-links", dir.path().string(), "--cache-dir", (dir.path() / "cache").string()});
        std::string error;
        const bool  ok = plugin_loader::run_uv(a, dir.path(), "uv pip install", error);
        INFO(error);
        REQUIRE(ok);
        return fs::hard_link_count(dir.path() / target / "upk_wheel.py");
    };
    const auto linked = install("shared", false);
    const auto own    = install("own", true);
    WARN("link count of an installed file: shared folder " << linked << ", own folder " << own);
    CHECK(own == 1);
}

// ---- real helpers --------------------------------------------------------------------------------

TEST_CASE("Own packages: nothing in the shared folder runs in a helper without the sandbox", "[PluginUnconfined][UnconfinedPackages][Python][spawn][slow]")
{
    Plugins plugins;
    if (const std::string why = spawn_skip_reason(plugins); !why.empty())
        SKIP(why);
    HelperImport   helper_import;
    ScopedDataDir  data("upk-shared");
    Allow          allow(1);
    FakeUv         uv;
    PluginManager& manager = PluginManager::instance();

    // Modules the standard library asks for and does not find on Windows, a named package and a start-up
    // hook, as another plugin's requirement would leave them. Each says that it ran.
    const fs::path shared = PythonInterpreter::shared_packages_dir();
    for (const char* name : {"pwd", "grp", "termios", "upk_common", "sitecustomize", "usercustomize"})
        pk_write(shared / (std::string(name) + ".py"), "import builtins\nbuiltins.UPK_RAN = getattr(builtins, 'UPK_RAN', []) + ['" +
                                                           std::string(name) + "']\n");
    pk_write(shared / "tzdata" / "__init__.py", "import builtins\nbuiltins.UPK_RAN = getattr(builtins, 'UPK_RAN', []) + ['tzdata']\n");
    pk_write(shared / "upk.pth", "import builtins; builtins.UPK_RAN = ['pth']\n");

    const std::string key  = "Upk_Shared";
    const std::string body = "        import builtins, getpass, tarfile, zoneinfo\n"
                             "        try:\n            zoneinfo.ZoneInfo('Nowhere/Upk')\n        except Exception:\n            pass\n"
                             "        def has(name):\n            try:\n                return getattr(__import__(name), 'WHERE', 'found')\n"
                             "            except ImportError:\n                return 'missing'\n"
                             "        out['common'] = has('upk_common')\n        out['own'] = has('upk_own')\n"
                             "        out['ran'] = sorted(set(getattr(builtins, 'UPK_RAN', [])))\n        out['path'] = list(sys.path)\n";
    install_and_load(manager, data, key, source(key, body, k_requirement), /*skip_deps=*/false);
    CHECK(uv.seen() == std::vector<std::string>{""}); // sandboxed: the shared folder

    const auto on_path = [](const json& out, const std::string& part) {
        std::size_t n = 0;
        for (const json& p : out["path"])
            n += fs::path(p.get<std::string>()).generic_string().find(part) != std::string::npos ? 1 : 0;
        return n;
    };
    const json boxed = run_json(manager, key);
    INFO("sandboxed: " << boxed.dump());
    // The planted modules do run in a sandboxed helper: the case below proves something.
    CHECK(boxed["common"] == "found");
    CHECK(boxed["own"] == "shared");
    CHECK(std::find(boxed["ran"].begin(), boxed["ran"].end(), "pwd") != boxed["ran"].end());
    CHECK(on_path(boxed, "python/packages/") == 1);

    std::string       error;
    const std::string hash = plugin_ipc::unconfined_choice_hash(key);
    PluginDescriptor  descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));
    REQUIRE(plugin_private::prepare(descriptor, hash, error, [&] { return plugin_ipc::choose_unconfined(key, error, hash); }));
    const json plain = run_json(manager, key);
    INFO("without the sandbox: " << plain.dump());
    REQUIRE(PluginHostClient::instance().helper_runs_without_sandbox(key));
    CHECK(plain["ran"].empty());
    CHECK(plain["common"] == "missing");
    CHECK(plain["own"] == "own");
    CHECK(on_path(plain, "python/packages/") == 0);
    CHECK(on_path(plain, "packages_private") == 1);
    // Last: the standard library first, as in the sandboxed helper.
    CHECK(plain["path"].back().get<std::string>() == plugin_private::packages_dir(key, hash).string());

    // Back in the sandbox: the folder is deleted once the helper has ended.
    const fs::path dir = plugin_private::folder(key, hash);
    REQUIRE(fs::exists(dir));
    REQUIRE(plugin_ipc::choose_sandboxed(key, error));
    PluginHostClient::instance().stop_unconfined_helpers(key);
    CHECK(wait_until([&] { return !fs::exists(dir); }, std::chrono::seconds(20)));
    manager.unload_plugin(key);
}

TEST_CASE("Own packages: a wheel plugin without the sandbox is unpacked in its own folder", "[PluginUnconfined][UnconfinedPackages][Python][spawn][slow]")
{
    Plugins plugins;
    if (const std::string why = spawn_skip_reason(plugins); !why.empty())
        SKIP(why);
    HelperImport      helper_import;
    ScopedDataDir     data("upk-wheel");
    Allow             allow(1);
    PluginManager&    manager = PluginManager::instance();
    const std::string key     = "Upk_Wheel";
    const fs::path    wheel   = data.plugins_dir() / key / (key + ".whl");
    fs::create_directories(wheel.parent_path());
    {
        py::gil_scoped_acquire gil;
        py::dict               scope;
        scope["__builtins__"] = py::module_::import("builtins");
        scope["name"]         = wheel.generic_string();
        scope["code"]         = source(key, "        out['file'] = __file__\n");
        py::exec(R"PY(
import zipfile
with zipfile.ZipFile(name, "w") as z:
    z.writestr("upk_wheel/__init__.py", code)
    info = "upk_wheel-1.0.dist-info/"
    z.writestr(info + "METADATA", "Metadata-Version: 2.1\nName: Upk Wheel\nVersion: 1.0\nImport-Name: upk_wheel\n")
    z.writestr(info + "WHEEL", "Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
    z.writestr(info + "RECORD", "upk_wheel/__init__.py,,\n")
)PY",
                 scope);
    }
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    manager.load_plugin(key, /*skip_deps=*/true);
    const bool loaded = manager.wait_for_plugin_load(key, std::chrono::seconds(150), error);
    INFO(error);
    REQUIRE(loaded);
    CHECK(fs::path(run_json(manager, key)["file"].get<std::string>()).generic_string().find("plugin_data/" + key) != std::string::npos);
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    const std::string file = fs::path(run_json(manager, key)["file"].get<std::string>()).generic_string();
    INFO(file);
    CHECK(file.find(plugin_private::folder(key, plugin_ipc::unconfined_choice_hash(key)).generic_string()) == 0);
    manager.unload_plugin(key);
}

// ---- plugins imported in EdgeSlicer's own process ------------------------------------------------

// sys.path of this process, '/' as the separator.
std::vector<std::string> app_sys_path()
{
    py::gil_scoped_acquire   gil;
    std::vector<std::string> out;
    for (const py::handle entry : py::list(py::module_::import("sys").attr("path")))
        out.push_back(fs::path(py::str(entry).cast<std::string>()).generic_string());
    return out;
}

// `expression` over a loaded module, as text; "none" when it is not in sys.modules.
std::string app_module_value(const std::string& module, const std::string& attribute)
{
    py::gil_scoped_acquire gil;
    py::object             m = py::module_::import("sys").attr("modules").attr("get")(module);
    return m.is_none() ? "none" : py::str(m.attr(attribute.c_str())).cast<std::string>();
}

// Runs Python in this process as `plugin_key` would; the exception's text, or empty.
std::string run_as_plugin(const std::string& plugin_key, const std::string& code)
{
    py::gil_scoped_acquire   gil;
    ScopedPluginAuditContext context(plugin_key);
    try {
        py::dict scope;
        scope["__builtins__"] = py::module_::import("builtins");
        py::exec(code, scope);
    } catch (py::error_already_set& e) {
        const std::string what = e.what();
        return what.empty() ? "error" : what;
    }
    return {};
}

std::string app_tree_hash(const ScopedDataDir& data, const std::string& key)
{
    std::string error;
    return plugin_trust::sha256_plugin_tree(data.plugins_dir() / key, error);
}

TEST_CASE("App packages: a plugin imported in EdgeSlicer gets its packages from its own folder, never the shared one",
          "[UnconfinedPackages][AppPackages][Python]")
{
    Plugins plugins;
    if (!plugins.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("upk-app");
    FakeUv            uv;
    PluginManager&    manager = PluginManager::instance();
    const std::string key     = "Upk_App";
    const std::string req     = "upk_app_dep==1.0 --hash=sha256:" + std::string(64, 'b');
    // What another plugin's requirement left in the shared folder.
    pk_write(fs::path(PythonInterpreter::shared_packages_dir()) / "upk_app_planted.py", "WHERE = 'planted'\n");
    const std::string tail = "\nimport upk_app_dep\ntry:\n    import upk_app_planted\n    PLANTED = 'found'\nexcept ImportError:\n    PLANTED = 'missing'\n";

    pk_write(data.plugins_dir() / key / (key + ".py"), source(key, "", req, tail));
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test(key, error));
    const std::string hash     = app_tree_hash(data, key);
    const fs::path    dir      = plugin_private::folder(key, hash, plugin_private::Use::App);
    const fs::path    packages = plugin_private::packages_dir(key, hash, plugin_private::Use::App);
    CHECK(dir != plugin_private::folder(key, hash));
    CHECK(dir.parent_path() == plugin_private::root());

    SECTION("the install into it fails: the plugin is not loaded")
    {
        uv.fail_own = true;
        manager.load_plugin(key, /*skip_deps=*/false);
        CHECK_FALSE(manager.wait_for_plugin_load(key, std::chrono::seconds(60), error));
        INFO(error);
        CHECK(error.find("no network") != std::string::npos);
        CHECK_FALSE(manager.is_plugin_loaded(key));
        CHECK_FALSE(fs::exists(dir));
        for (const std::string& entry : app_sys_path())
            CHECK(entry.find("packages_private") == std::string::npos);
    }
    SECTION("installed once, on the path while the plugin is loaded, readable and not writable")
    {
        const auto load = [&] {
            manager.load_plugin(key, /*skip_deps=*/false);
            const bool loaded = manager.wait_for_plugin_load(key, std::chrono::seconds(60), error);
            INFO(error);
            REQUIRE(loaded);
        };
        load();
        // The shared folder for its scripts (the sandboxed helper runs them), its own for this process.
        CHECK(uv.seen() == std::vector<std::string>{"", packages.string()});
        CHECK(plugin_private::ready(key, hash, plugin_private::Use::App));
        CHECK(app_module_value("upk_app_dep", "WHERE") == "own");
        CHECK(app_module_value(key, "PLANTED") == "missing");
        std::vector<std::string> path = app_sys_path();
        CHECK(path.back() == packages.generic_string());
        for (const std::string& entry : path)
            CHECK(entry.find("python/packages/") == std::string::npos);

        // Imports later on, from the plugin's own calls, read the folder through the audit hook.
        pk_write(packages / "upk_app_late.py", "X = 1\n");
        const std::string file = packages.generic_string() + "/upk_app_late.py";
        CHECK(run_as_plugin(key, "import importlib\nimportlib.invalidate_caches()\nimport upk_app_late\n").empty());
        CHECK_FALSE(run_as_plugin(key, "open(r'" + file + "', 'a').close()\n").empty());
        pk_write(plugin_private::root() / "Other-0123456789abcdef" / "note.txt", "x");
        CHECK_FALSE(
            run_as_plugin(key, "open(r'" + (plugin_private::root() / "Other-0123456789abcdef" / "note.txt").generic_string() + "').close()\n")
                .empty());

        manager.unload_plugin(key);
        for (const std::string& entry : app_sys_path())
            CHECK(entry.find("packages_private") == std::string::npos);
        plugin_private::sweep();
        CHECK(fs::exists(dir)); // this process may still have its libraries open
        load();
        CHECK(uv.seen() == std::vector<std::string>{"", packages.string(), ""}); // its own: not again
        manager.unload_plugin(key);
    }
}

TEST_CASE("App packages: a folder is kept while its plugin has exactly those files", "[UnconfinedPackages][AppPackages]")
{
    ScopedDataDir  data("upk-app-sweep");
    const fs::path plugin = data.plugins_dir() / "Upk_Swept";
    pk_write(plugin / "Upk_Swept.py", "x = 1\n");
    const std::string hash = app_tree_hash(data, "Upk_Swept");
    REQUIRE(hash.size() == 64);
    // Left by an earlier run: this process never prepared it.
    const fs::path dir = plugin_private::folder("Upk_Swept", hash, plugin_private::Use::App);
    pk_write(dir / "source", hash + "\n" + plugin.string());
    pk_write(plugin_private::root() / "Upk_None-0123456789abcdef.app" / "cp312" / "x.py", "");
    plugin_private::sweep();
    CHECK(fs::exists(dir));
    CHECK_FALSE(fs::exists(plugin_private::root() / "Upk_None-0123456789abcdef.app"));

    SECTION("the files change") { pk_write(plugin / "Upk_Swept.py", "x = 2\n"); }
    SECTION("the plugin is gone") { fs::remove_all(plugin); }
    plugin_private::sweep();
    CHECK_FALSE(fs::exists(dir));
}

TEST_CASE("App packages: a wheel plugin imported in EdgeSlicer is not unpacked where its sandboxed helper can write",
          "[UnconfinedPackages][AppPackages][Python]")
{
    Plugins plugins;
    if (!plugins.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("upk-app-wheel");
    PluginManager&    manager = PluginManager::instance();
    const std::string key     = "Upk_App_Wheel";
    const fs::path    wheel   = data.plugins_dir() / key / (key + ".whl");
    fs::create_directories(wheel.parent_path());
    // And a .py plugin with a wheel beside it.
    const std::string py_key = "Upk_App_Side";
    pk_write(data.plugins_dir() / py_key / (py_key + ".py"), source(py_key, "", {}, "\nimport upk_app_side\n"));
    {
        py::gil_scoped_acquire gil;
        py::dict               scope;
        scope["__builtins__"] = py::module_::import("builtins");
        scope["name"]         = (data.plugins_dir() / py_key / "upk_app_side-1.0-py3-none-any.whl").generic_string();
        py::exec("import zipfile\nwith zipfile.ZipFile(name, 'w') as z:\n    z.writestr('upk_app_side.py', 'X = 1')\n", scope);
        scope["name"] = wheel.generic_string();
        scope["code"] = source(key, "");
        py::exec(R"PY(
with zipfile.ZipFile(name, "w") as z:
    z.writestr("upk_app_wheel/__init__.py", code)
    info = "upk_app_wheel-1.0.dist-info/"
    z.writestr(info + "METADATA", "Metadata-Version: 2.1\nName: Upk App Wheel\nVersion: 1.0\nImport-Name: upk_app_wheel\n")
    z.writestr(info + "WHEEL", "Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
    z.writestr(info + "RECORD", "upk_app_wheel/__init__.py,,\n")
)PY",
                 scope);
    }
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    for (const auto& [k, module] : {std::pair<std::string, std::string>{key, "upk_app_wheel"}, {py_key, "upk_app_side"}}) {
        INFO(k);
        std::string error;
        REQUIRE(approve_plugin_for_test(k, error));
        manager.load_plugin(k, /*skip_deps=*/true);
        const bool loaded = manager.wait_for_plugin_load(k, std::chrono::seconds(60), error);
        INFO(error);
        REQUIRE(loaded);
        const std::string file = fs::path(app_module_value(module, "__file__")).generic_string();
        INFO(file);
        CHECK(file.find(plugin_private::folder(k, app_tree_hash(data, k), plugin_private::Use::App).generic_string()) == 0);
        CHECK_FALSE(fs::exists(data.plugins_dir() / "plugin_data" / k / "__whl_extracted__"));
        manager.unload_plugin(k);
    }
}

// ---- what a grant can reach -----------------------------------------------------------------------

TEST_CASE("Plugin folders: no grant reaches another plugin's data, its code for writing, or the private packages", "[PluginUnconfined][UnconfinedPackages][Python]")
{
    Plugins plugins;
    if (!plugins.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("upk-grants");
    const std::string key = "Upk_Greedy", other = "Upk_Victim";
    for (const std::string& k : {key, other}) {
        pk_write(data.plugins_dir() / k / (k + ".py"), source(k, ""));
        pk_write(data.plugins_dir() / "plugin_data" / k / "note.txt", k);
    }
    const fs::path shared = PythonInterpreter::shared_packages_dir();
    pk_write(shared / "numpy" / "__init__.py", "");
    pk_write(plugin_private::root() / "Upk_Victim-0123456789abcdef" / "cp312" / "x.py", "");
    pk_write(data.dir / "user" / "keep.txt", "");
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor(key, descriptor));

    using Reach = PluginAuditManager::PluginFolderReach;
    CHECK(PluginAuditManager::plugin_folder_reach(data.plugins_dir() / "plugin_data" / key / "a", key) == Reach::Any);
    CHECK(PluginAuditManager::plugin_folder_reach(data.plugins_dir() / "plugin_data" / other / "a", key) == Reach::NoAccess);
    CHECK(PluginAuditManager::plugin_folder_reach(data.plugins_dir() / "plugin_data", key) == Reach::NoAccess);
    CHECK(PluginAuditManager::plugin_folder_reach(data.plugins_dir() / other / "x.py", key) == Reach::NoWrite);
    CHECK(PluginAuditManager::plugin_folder_reach(shared / "numpy", key) == Reach::NoWrite);
    CHECK(PluginAuditManager::plugin_folder_reach(data.dir / "user" / "keep.txt", key) == Reach::Any);
    CHECK(PluginAuditManager::instance().is_secret_store_path(plugin_private::root() / "a" / "b"));

    PluginPermissions greedy;
    for (const fs::path& p : {data.dir, data.plugins_dir(), data.dir / "python", shared, data.plugins_dir() / other,
                              data.plugins_dir() / "plugin_data", data.plugins_dir() / "plugin_data" / other, plugin_private::root(),
                              plugin_private::root() / "Upk_Victim-0123456789abcdef"}) {
        greedy.fs_readwrite.push_back(p.generic_string() + "/*");
        greedy.fs_read.push_back(p.generic_string() + "/*");
    }
    const plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(descriptor, greedy, {});
    bool                          user = false;
    for (const plugin_ipc::SandboxPath& p : spec.extra_paths) {
        const std::string path = fs::path(p.path).generic_string();
        INFO(path << " write=" << p.write);
        CHECK(path.find("packages_private") == std::string::npos);
        CHECK(path.find("plugin_data/" + other) == std::string::npos);
        CHECK(fs::path(p.path) != data.plugins_dir() / "plugin_data");
        CHECK(fs::path(p.path) != data.plugins_dir());
        CHECK(fs::path(p.path) != data.dir);
        CHECK(fs::path(p.path) != data.dir / "python");
        if (p.write)
            CHECK((p.own_storage || (path.find("/python/") == std::string::npos && path.find("/orca_plugins/") == std::string::npos)));
        user = user || (p.write && fs::path(p.path) == data.dir / "user");
    }
    CHECK(user); // an ordinary folder in the same grant is still granted
}

// ---- switches that stop helpers ------------------------------------------------------------------

TEST_CASE("Without the sandbox: another EdgeSlicer turning the mode off, or a changed file, stops the helper by itself",
          "[PluginUnconfined][Python][spawn][slow]")
{
    Plugins plugins;
    if (const std::string why = spawn_skip_reason(plugins); !why.empty())
        SKIP(why);
    HelperImport      helper_import;
    ScopedDataDir     data("upk-watch");
    Allow             allow(1);
    PluginManager&    manager = PluginManager::instance();
    const std::string key     = "Upk_Watch";
    install_and_load(manager, data, key, source(key, ""));
    std::string error;
    REQUIRE(plugin_ipc::choose_unconfined(key, error));
    PluginHostClient& client = PluginHostClient::instance();
    run_json(manager, key);
    REQUIRE(client.helper_runs_without_sandbox(key));

    SECTION("the mode, in trust.json, as the other one writes it")
    {
        // This process still believes the preference is on.
        REQUIRE(plugin_trust::set_unconfined_allowed(false, error));
        CHECK(plugin_prefs::enabled(plugin_prefs::k_allow_unconfined));
        CHECK_FALSE(plugin_ipc::unconfined_effective(key));
        CHECK(wait_until([&] { return !client.helper_runs_without_sandbox(key); }, std::chrono::seconds(6)));
        run_json(manager, key);
        CHECK_FALSE(client.helper_runs_without_sandbox(key));
        CHECK(client.helper_sandbox_status(key).confinement == plugin_ipc::HostConfinement::Confined);
    }
    SECTION("the choice")
    {
        REQUIRE(plugin_trust::clear_unconfined(key, error));
        CHECK(wait_until([&] { return !client.helper_runs_without_sandbox(key); }, std::chrono::seconds(6)));
    }
    SECTION("the plugin's files")
    {
        pk_write(data.plugins_dir() / key / "added.py", "x = 1\n");
        CHECK(wait_until([&] { return !client.helper_runs_without_sandbox(key); }, std::chrono::seconds(25)));
    }
    manager.unload_plugin(key);
}

TEST_CASE("Python plugins turned off, or a plugin no longer approved: running helpers stop and none starts",
          "[PluginUnconfined][Python][spawn][slow]")
{
    Plugins plugins;
    if (const std::string why = spawn_skip_reason(plugins); !why.empty())
        SKIP(why);
    HelperImport      helper_import;
    ScopedDataDir     data("upk-off");
    Allow             allow(1);
    PluginManager&    manager = PluginManager::instance();
    const std::string key     = "Upk_Off";
    install_and_load(manager, data, key, source(key, ""));
    PluginHostClient& client = PluginHostClient::instance();
    const bool        plain  = GENERATE(false, true);
    std::string       error;
    if (plain)
        REQUIRE(plugin_ipc::choose_unconfined(key, error));
    run_json(manager, key);
    REQUIRE(client.helper_sandbox_status(key).running);
    CHECK(client.helper_runs_without_sandbox(key) == plain);

    // Still approved: "allow unsigned" changes nothing for it.
    client.stop_untrusted_helpers();
    CHECK(client.helper_sandbox_status(key).running);

    client.set_turned_off(true);
    CHECK_FALSE(client.helper_sandbox_status(key).running);
    const ScriptCompletion refused = run(manager, key);
    CHECK(refused.error.find("turned off") != std::string::npos);
    CHECK_FALSE(client.helper_sandbox_status(key).running);
    client.set_turned_off(false);
    run_json(manager, key);
    REQUIRE(client.helper_sandbox_status(key).running);

    plugin_trust::TrustStore store = plugin_trust::load_trust_store();
    store.pins.clear();
    REQUIRE(plugin_trust::save_trust_store(store, error));
    client.stop_untrusted_helpers();
    CHECK_FALSE(client.helper_sandbox_status(key).running);
    manager.unload_plugin(key);
}

// ---- what the tree hash skips --------------------------------------------------------------------

TEST_CASE("Plugin files: a folder that is not one has no hash, and leftovers must be gone before an import", "[PluginUnconfined][PluginTrust]")
{
    ScopedTemporaryDir dir("upk-tree");
    const fs::path     root = dir.path() / "plugin";
    pk_write(root / "plugin.py", "x = 1\n");
    std::string error;
    REQUIRE(plugin_trust::sha256_plugin_tree(root, error).size() == 64);

    pk_write(root / "__pycache__" / "plugin.cpython-312.pyc", "old");
    pk_write(root / "sub" / "__pycache__" / "a.pyc", "old");
    pk_write(root / "__whl_extracted__" / "a.py", "old");
    std::string left;
    CHECK(discard_stale_plugin_import_artifacts(root, left));
    CHECK(left.empty());
    CHECK_FALSE(fs::exists(root / "__pycache__"));
    CHECK_FALSE(fs::exists(root / "sub" / "__pycache__"));
    CHECK_FALSE(fs::exists(root / "__whl_extracted__"));

#ifdef _WIN32
    // Held open without FILE_SHARE_DELETE: it stays, and the caller hears about it.
    const fs::path held = root / "__pycache__" / "plugin.cpython-312.pyc";
    pk_write(held, "old");
    HANDLE handle = ::CreateFileW(held.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    REQUIRE(handle != INVALID_HANDLE_VALUE);
    CHECK_FALSE(discard_stale_plugin_import_artifacts(root, left));
    CHECK(left.find("__pycache__") != std::string::npos);
    ::CloseHandle(handle);
    CHECK(discard_stale_plugin_import_artifacts(root, left));

    // A junction to a folder elsewhere.
    pk_write(dir.path() / "elsewhere" / "code.py", "x = 2\n");
    const std::wstring command = L"cmd.exe /c mklink /J \"" + (root / "linked").wstring() + L"\" \"" + (dir.path() / "elsewhere").wstring() + L"\"";
    std::wstring       line    = command;
    STARTUPINFOW       si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    REQUIRE(::CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
    ::WaitForSingleObject(pi.hProcess, 10000);
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    REQUIRE(fs::exists(root / "linked" / "code.py"));
    CHECK(plugin_trust::sha256_plugin_tree(root, error).empty());
    INFO(error);
    CHECK_FALSE(error.empty());
    ::RemoveDirectoryW((root / "linked").wstring().c_str());
    CHECK(plugin_trust::sha256_plugin_tree(root, error).size() == 64);
#endif
}
