#include <boost/filesystem/path.hpp>
#include <boost/filesystem/operations.hpp>
#include <catch2/catch.hpp>

#include <chrono>
#include <ios>
#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginLoader.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include "plugin_test_utils.hpp"
#include "test_utils.hpp"

#include <boost/filesystem.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <libslic3r/Zipper.hpp>
#include <nlohmann/json.hpp>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

fs::path write_py_file(const fs::path& dir, const std::string& filename, const std::string& contents)
{
    fs::create_directories(dir);
    const fs::path p = dir / filename;
    std::ofstream  out(p.string(), std::ios::binary);
    out << contents;
    return p;
}

// Write a sidecar verbatim so a test can exercise values the canonical writer never emits,
// such as the legacy permission schema.
void write_raw_install_state(const fs::path& plugin_dir, const nlohmann::json& state)
{
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / ".install_state.json").string(), std::ios::binary);
    out << state.dump(2);
}

// Write bytes the canonical writer could never produce, including text that is not valid JSON.
void write_raw_sidecar_text(const fs::path& plugin_dir, const std::string& contents)
{
    fs::create_directories(plugin_dir);
    std::ofstream out((plugin_dir / ".install_state.json").string(), std::ios::binary | std::ios::trunc);
    out << contents;
}

std::string read_sidecar_text(const fs::path& plugin_dir, const std::string& filename = ".install_state.json")
{
    std::ifstream in((plugin_dir / filename).string(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// The shared production helper: makes the path absolute and lexically normalized and, on
// Windows, prefixes it with the extended-length "\\?\" form, so the test can create, verify and
// clean up a tree past MAX_PATH even with LongPathsEnabled off. Identity on other platforms.
fs::path to_extended_path(const fs::path& p)
{
#ifdef _WIN32
    boost::system::error_code ec;
    fs::path                  abs = fs::absolute(p, ec);
    if (ec)
        abs = p;
    std::wstring w = abs.lexically_normal().wstring();
    if (w.size() >= 4 && w.compare(0, 4, L"\\\\?\\") == 0)
        return fs::path(w);
    if (w.size() >= 2 && w[0] == L'\\' && w[1] == L'\\')
        return fs::path(std::wstring(L"\\\\?\\UNC\\") + w.substr(2));
    return fs::path(std::wstring(L"\\\\?\\") + w);
#else
    return p;
#endif
}

// Brings the plugin system up for a case that drives a real plugin load, and tears it down
// afterwards. Declare it first in the test so it is destroyed last; the interpreter itself is
// process-wide and finalized once by the suite's run-end handler.
struct ScopedPluginManager
{
    // Before initialize(): the interpreter creates {data_dir}/python/packages and {data_dir}/log.
    ScopedDataDir python_data_dir{"plugin-install-state"};
    bool          initialized = PluginManager::instance().initialize();

    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

// A plugin that imports cleanly but whose own registration step raises, so the manager takes the
// "registration failed" path and marks the package's install state disabled.
const char* const FAILING_REGISTRATION_PLUGIN_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Failing Registration Plugin"
# type = "script"
# version = "1.0"
# ///
import orca

@orca.plugin
class FailingPackage(orca.base):
    def register_capabilities(self):
        raise RuntimeError("registration rejected by the plugin")
)PY";

// A plugin that declares one read permission while it registers its one capability, so its load
// goes through the combined permission prompt.
const char* const DECLARING_PLUGIN_SOURCE = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Declaring Plugin"
# type = "script"
# version = "1.0"
# ///
import orca

class Echo(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "Echo"

    def execute(self, ctx):
        return orca.ExecutionResult.success()

@orca.plugin
class DeclaringPackage(orca.base):
    def register_capabilities(self):
        orca.request_permissions(fs_read=["/declared/read"])
        orca.register_capability(Echo)
)PY";

} // namespace

TEST_CASE("PEP 723 / Requires-Dist entries that look like uv installer options are refused", "[PluginInstall]")
{
    using plugin_loader::is_pep508_requirement;
    using plugin_loader::validate_pep508_requirements;
    using plugin_loader::install_packages;

    const auto refused = [](const std::string& req) {
        CHECK_FALSE(is_pep508_requirement(req));
        std::string error;
        REQUIRE_FALSE(validate_pep508_requirements({req}, error));
        REQUIRE_FALSE(error.empty());
        std::string install_error;
        REQUIRE_FALSE(install_packages({req}, install_error));
        CHECK(install_error == error);
        return error;
    };

    SECTION("empty entries")
    {
        CHECK(refused("").find("empty") != std::string::npos);
        CHECK(refused("   ").find("empty") != std::string::npos);
        CHECK(refused("\t").find("empty") != std::string::npos);
    }

    SECTION("leading-dash installer options")
    {
        for (const char* inj : {
                 "--index-url=https://evil.example/simple",
                 "--index-url",
                 "-r",
                 "-r/tmp/requirements.txt",
                 "--target",
                 "--target=/tmp/evil",
                 "--python",
                 "--find-links=https://evil.example",
                 "-c",
                 "--no-deps",
             }) {
            INFO(inj);
            CHECK(refused(inj).find("installer options") != std::string::npos);
        }
    }

    SECTION("non-requirement forms")
    {
        for (const char* inj : {
                 "numpy --index-url=https://evil.example/simple",
                 "foo @ https://evil.example/foo.whl",
                 "pip @ file:///etc/passwd",
                 "http://evil.example/foo.whl",
                 "numpy>=1.0; extra == 'x'\n--index-url=https://evil.example",
             }) {
            INFO(inj);
            CHECK_FALSE(is_pep508_requirement(inj));
            std::string error;
            REQUIRE_FALSE(validate_pep508_requirements({inj}, error));
            CHECK(error.find("PEP 508") != std::string::npos);
        }
    }

    SECTION("archive and path-style names")
    {
        for (const char* inj : {
                 "evil.whl",
                 "numpy-1.26.0-py3-none-any.whl",
                 "pkg.tar.gz",
                 "pkg.tgz",
                 "pkg.tar.bz2",
                 "pkg.zip",
                 "pkg.egg",
                 "pkg.tar",
                 "/tmp/evil.whl",
                 "C:\\tmp\\evil.whl",
                 "./local.whl",
                 "../outside.zip",
             }) {
            INFO(inj);
            CHECK(refused(inj).find("archive") != std::string::npos);
        }
    }

    SECTION("archive suffix on the parsed PEP 508 name, not the whole token")
    {
        for (const char* inj : {
                 "evil.whl; python_version>'3'",
                 "evil.whl ; python_version > \"3\"",
                 "numpy-1.26.0-py3-none-any.whl; python_version>='3.8'",
                 "pkg.tar.gz; os_name=='posix'",
             }) {
            INFO(inj);
            CHECK(refused(inj).find("archive") != std::string::npos);
        }
    }
}

TEST_CASE("uv pip install installs pinned, hashed wheels from PyPI only (H6)", "[PluginInstall]")
{
    using plugin_loader::uv_install_args;
    const auto args = uv_install_args("/opt/python", "/tmp/target", "/tmp/uv/requirements.txt");
    REQUIRE(args.size() >= 4);
    CHECK(args.front() == "pip");
    CHECK(args[1] == "install");
    auto has = [&args](const char* a) { return std::find(args.begin(), args.end(), a) != args.end(); };
    auto after = [&args](const char* a) {
        const auto it = std::find(args.begin(), args.end(), a);
        return (it == args.end() || it + 1 == args.end()) ? std::string() : *(it + 1);
    };
    CHECK(has("--no-config"));
    CHECK_FALSE(has("--no-build")); // uv refuses it next to --only-binary; --only-binary :all: already means no builds
    CHECK(has("--require-hashes"));
    CHECK(has("--no-python-downloads"));
    CHECK(after("--only-binary") == ":all:");
    CHECK(after("--index-url") == "https://pypi.org/simple");
    CHECK(after("--target") == "/tmp/target");
    CHECK(after("--python") == "/opt/python");
    CHECK(after("-r") == "/tmp/uv/requirements.txt");
    // Package names never reach argv: they come only from the requirements file.
    CHECK_FALSE(has("--"));
    CHECK_FALSE(has("--extra-index-url"));
    CHECK_FALSE(has("--find-links"));
}

TEST_CASE("Dependencies must be pinned to one version with a SHA-256 hash (H6)", "[PluginInstall]")
{
    using plugin_loader::validate_locked_requirements;
    const std::string h1 = "--hash=sha256:" + std::string(64, 'a');
    const std::string h2 = "--hash=sha256:" + std::string(63, '0') + "F";

    std::vector<std::string> lines;
    std::string              error;
    REQUIRE(validate_locked_requirements({"numpy==1.26.4 " + h1, "Pillow[extra]==10.0.1 ; python_version >= \"3.8\" " + h1 + " " + h2},
                                         lines, error));
    CHECK(error.empty());
    REQUIRE(lines.size() == 2);
    CHECK(lines[0] == "numpy==1.26.4 " + h1);
    CHECK(lines[1].find(h2) != std::string::npos);

    for (const std::string& bad : {
             std::string("numpy"),
             std::string("numpy==1.26.4"),                                   // no hash
             std::string("numpy>=1.20 ") + h1,                              // not pinned
             std::string("numpy==1.* ") + h1,                               // wildcard
             std::string("numpy===1.0 ") + h1,                              // arbitrary equality
             std::string("numpy==1.0,<2 ") + h1,                            // more than a pin
             std::string("numpy==1.0 --hash=md5:") + std::string(32, 'a'),  // not SHA-256
             std::string("numpy==1.0 --hash=sha256:abc"),                   // short
             std::string("numpy==1.0 ") + h1 + " --index-url=https://evil.example/simple",
             std::string("numpy==1.0 ") + h1 + " --no-binary=:all:",
             std::string("--index-url=https://evil.example/simple ") + h1,
             std::string("numpy==1.0 ") + h1 + "\n--index-url=https://evil.example",
             std::string("evil.whl ") + h1,
         }) {
        INFO(bad);
        std::vector<std::string> out;
        std::string              err;
        CHECK_FALSE(validate_locked_requirements({bad}, out, err));
        CHECK_FALSE(err.empty());
        // install_packages refuses before it looks for uv, Python or the network.
        std::string install_error;
        CHECK_FALSE(plugin_loader::install_packages({bad}, install_error));
        CHECK(install_error == err);
    }
}

TEST_CASE("A dependency that installs a start-up hook is refused and the hook removed (H1)", "[PluginInstall]")
{
    ScopedTemporaryDir tmp("orca-startup-hooks");
    const fs::path     target = tmp.path();
    auto touch = [](const fs::path& p) {
        fs::create_directories(p.parent_path());
        std::ofstream(p.string(), std::ios::binary) << "import os\n";
    };
    touch(target / "already.pth");
    touch(target / "pkg" / "__init__.py");
    const std::vector<std::string> before = PythonInterpreter::find_startup_hook_files(target.string());
    CHECK(before == std::vector<std::string>{"already.pth"});

    std::string error;
    CHECK(plugin_loader::refuse_new_startup_hooks(target.string(), before, error));
    CHECK(error.empty());

    touch(target / "sitecustomize.py");
    touch(target / "usercustomize" / "__init__.py");
    touch(target / "evil.pth");
    touch(target / "SiteCustomize.cpython-312.pyc");
    CHECK(PythonInterpreter::find_startup_hook_files(target.string()).size() == 5);
    CHECK_FALSE(plugin_loader::refuse_new_startup_hooks(target.string(), before, error));
    CHECK(error.find("sitecustomize.py") != std::string::npos);
    CHECK(error.find("evil.pth") != std::string::npos);
    CHECK(PythonInterpreter::find_startup_hook_files(target.string()) == before);
    CHECK(fs::exists(target / "pkg" / "__init__.py"));
}

TEST_CASE("uv child environment keep-list includes cache homes", "[PluginInstall]")
{
    using plugin_loader::uv_child_environment_keeps;
    CHECK(uv_child_environment_keeps("XDG_CACHE_HOME"));
    CHECK(uv_child_environment_keeps("APPDATA"));
    CHECK(uv_child_environment_keeps("LOCALAPPDATA"));
    CHECK(uv_child_environment_keeps("PATH"));
    CHECK_FALSE(uv_child_environment_keeps("AWS_SECRET_ACCESS_KEY"));
    CHECK_FALSE(uv_child_environment_keeps("PYTHONPATH"));
    CHECK_FALSE(uv_child_environment_keeps("VIRTUAL_ENV"));
}

TEST_CASE("valid PEP 508 requirements are accepted for uv install", "[PluginInstall]")
{
    using plugin_loader::is_pep508_requirement;
    using plugin_loader::validate_pep508_requirements;

    for (const char* req : {
             "numpy",
             "Pillow",
             "package-name",
             "numpy>=1.20,<2",
             "requests[security]>=2.8.1",
             "requests[security,socks]>=2.8.1,<3",
             "pillow ; python_version >= \"3.8\"",
             "foo>=1.0; extra == 'bar' and os_name == \"posix\"",
             "bar (==1.2.3)",
             "  Baz.Quux[extra]~=1.0  ",
         }) {
        INFO(req);
        CHECK(is_pep508_requirement(req));
    }

    std::string error;
    REQUIRE(validate_pep508_requirements({"numpy>=1.20,<2", "requests[security]>=2.8.1", "pillow ; python_version >= \"3.8\""}, error));
    CHECK(error.empty());
}

TEST_CASE("plugin ids starting with test. are reserved", "[PluginInstall][PluginFsUtils]")
{
    CHECK_FALSE(is_valid_plugin_id("test.foo"));
    CHECK_FALSE(is_valid_plugin_id("Test.Foo"));
    CHECK_FALSE(is_valid_plugin_id("TEST.foo"));
    CHECK_FALSE(is_valid_plugin_id("test."));
    CHECK(is_valid_plugin_id("test"));
    CHECK(is_valid_plugin_id("testing.foo"));
    CHECK(is_valid_plugin_id("alpha"));
    CHECK(is_valid_plugin_id("alpha.beta"));
    CHECK_FALSE(is_valid_plugin_id("alpha."));

    ScopedDataDir     data_dir_guard("reserved-test-prefix");
    const std::string pep = "# /// script\n"
                            "# requires-python = \">=3.12\"\n"
                            "#\n"
                            "# [tool.orcaslicer.plugin]\n"
                            "# name = \"Test Foo\"\n"
                            "# type = \"script\"\n"
                            "# ///\n"
                            "print('ok')\n";
    const fs::path    py  = write_py_file(data_dir_guard.dir / "src", "test.foo.py", pep);

    PluginDescriptor local;
    std::string      error;
    REQUIRE_FALSE(plugin_loader::install_plugin(py, /*cloud_user_id=*/"", local, error));
    CHECK_THAT(error, Catch::Matchers::Contains("valid identifier"));

    PluginDescriptor cloud;
    cloud.cloud = CloudPluginState{"Test.Foo", true, false, false, false};
    error.clear();
    REQUIRE_FALSE(plugin_loader::install_plugin(py, /*cloud_user_id=*/"test-user", cloud, error));
    CHECK_THAT(error, Catch::Matchers::Contains("valid identifier"));
}

TEST_CASE("two plugins whose ids name one data folder: the second is not installed, and neither loads", "[PluginInstall][Python]")
{
    CHECK_FALSE(plugin_ids_share_a_folder("Twin", "Twin2"));
    CHECK(plugin_ids_share_a_folder("Twin", "Twin"));
#ifdef _WIN32
    CHECK(plugin_ids_share_a_folder("Twin", "Twin."));
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
    CHECK_FALSE(plugin_ids_share_a_folder("Twin", "twin"));
#else
    CHECK(plugin_ids_share_a_folder("Twin", "twin"));

    ScopedDataDir  python_dir("twin-python");
    PluginManager& manager = PluginManager::instance();
    struct Shutdown
    {
        ~Shutdown() { PluginManager::instance().shutdown(); }
    } shutdown;
    if (!manager.initialize())
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedDataDir     data("twin-ids");
    const std::string text = "# /// script\n# requires-python = \">=3.12\"\n#\n# [tool.orcaslicer.plugin]\n# name = \"Twin\"\n"
                             "# type = \"script\"\n# ///\n";
    write_py_file(data.plugins_dir() / "first", "Twin_Id.py", text);
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    const fs::path   incoming = write_py_file(data.dir / "download", "twin_id.py", text);
    PluginDescriptor descriptor;
    std::string      error;
    CHECK_FALSE(manager.install_plugin(incoming, descriptor, error));
    CHECK(error.find("Twin_Id") != std::string::npos);
    CHECK_FALSE(fs::exists(data.plugins_dir() / "twin_id.py"));

    // Put there by hand.
    write_py_file(data.plugins_dir() / "second", "twin_id.py", text);
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    for (const std::string key : {"Twin_Id", "twin_id"}) {
        REQUIRE(approve_plugin_for_test(key, error));
        manager.load_plugin(key, /*skip_deps=*/true);
        CHECK_FALSE(manager.wait_for_plugin_load(key, std::chrono::seconds(30), error));
        CHECK(error.find("data folder") != std::string::npos);
    }
#endif
}

TEST_CASE("install_plugin rejects a cloud UUID containing path traversal", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("cor2");

    // Package contents are irrelevant: the UUID is validated before metadata is read.
    const fs::path py = write_py_file(data_dir_guard.dir / "src", "evil.py", "print('hi')\n");

    PluginDescriptor descriptor;
    // is_cloud_plugin() -> true; cloud_uuid() -> the traversal string.
    descriptor.cloud = CloudPluginState{"../../escape", true, false, false, false};

    std::string error;
    const bool  installed = plugin_loader::install_plugin(py, /*cloud_user_id=*/"test-user", descriptor, error);

    REQUIRE_FALSE(installed);
    CHECK_THAT(error, Catch::Matchers::Contains("valid identifier"));
}

TEST_CASE("install_plugin rejects a side-loaded .py with no PEP 723 metadata", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("cor3-bad");

    // No `# /// script` block -> name stays empty and type stays Unknown.
    const fs::path py = write_py_file(data_dir_guard.dir / "src", "nameless.py", "print('no metadata here')\n");

    PluginDescriptor descriptor;
    std::string      error;
    const bool       installed = plugin_loader::install_plugin(py, /*cloud_user_id=*/"", descriptor, error);

    REQUIRE_FALSE(installed);
    CHECK_THAT(error, Catch::Matchers::Contains("PEP 723"));
}

TEST_CASE("install_plugin accepts a side-loaded .py with complete PEP 723 metadata", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("cor3-good");

    const std::string contents = "# /// script\n"
                                 "# requires-python = \">=3.12\"\n"
                                 "#\n"
                                 "# [tool.orcaslicer.plugin]\n"
                                 "# name = \"Test Plugin\"\n"
                                 "# type = \"script\"\n"
                                 "# ///\n"
                                 "print('ok')\n";
    const fs::path    py       = write_py_file(data_dir_guard.dir / "src", "good.py", contents);

    PluginDescriptor descriptor;
    std::string      error;
    const bool       installed = plugin_loader::install_plugin(py, /*cloud_user_id=*/"", descriptor, error);

    // Positive control: a complete side-loaded .py must still install (guards against over-rejection).
    REQUIRE(installed);
    CHECK(error.empty());
    PluginInstallState state;
    REQUIRE(read_install_state(fs::path(descriptor.plugin_root), state));
    CHECK_FALSE(state.enabled);
}

TEST_CASE("a .py plugin's PEP 723 dependencies split only at the commas between items", "[PluginInstall][PluginFsUtils]")
{
    // Each layout holds the same two items; the first has a comma inside its quotes, as a version
    // range does, and the comments hold commas too.
    const std::string  array = GENERATE(std::string("[\"numpy>=1.20,<2\", 'pillow']\n"),
                                        std::string("[\n#   \"numpy>=1.20,<2\",\n#   \"pillow\",\n# ]\n"),
                                        std::string("[\n#   \"numpy>=1.20,<2\", \"pillow\",\n# ]\n"),
                                        std::string("[\"numpy>=1.20,<2\",\n#   \"pillow\",\n# ]\n"),
                                        std::string("[  # runtime, pinned\n"
                                                     "#   \"numpy>=1.20,<2\",  # below 2, for now\n"
                                                     "#   'pillow']\n"));
    ScopedTemporaryDir dir("pep723-deps");
    const fs::path     py = write_py_file(dir.path(), "deps.py",
                                          "# /// script\n# dependencies = " + array +
                                              "#\n# [tool.orcaslicer.plugin]\n# name = \"Deps\"\n# ///\nprint('ok')\n");

    PluginDescriptor descriptor;
    std::string      error;
    REQUIRE(read_python_plugin_metadata(py, descriptor, error));
    INFO(array);
    CHECK(descriptor.dependencies == std::vector<std::string>{"numpy>=1.20,<2", "pillow"});
    CHECK(descriptor.name == "Deps");
}

TEST_CASE("install-state sidecar is the source of truth for a cloud plugin's installed version", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("installed-version");

    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    // A cloud plugin whose local manifest/PEP723 header lags the version actually fetched from
    // the cloud: the user bumped the version on the cloud without touching the local header.
    PluginDescriptor descriptor;
    descriptor.name              = "Versioned Plugin";
    descriptor.version           = "1.0.0"; // stale header version
    descriptor.installed_version = "1.2.0"; // version fetched from the cloud at install time
    descriptor.cloud             = CloudPluginState{"uuid-1", true, false, false, false};

    REQUIRE(write_install_state(plugin_dir, descriptor));

    // The writer must persist the installed_version (1.2.0), not the header version (1.0.0),
    // so a subsequent re-write from a freshly-scanned descriptor cannot clobber it.
    PluginInstallState state;
    REQUIRE(read_install_state(plugin_dir, state));
    CHECK(state.installed_version == "1.2.0");

    state.permissions.fs_read        = {"/path/to/read"};
    state.permissions.fs_readwrite   = {"/path/to/readwrite"};
    state.permissions.network_http   = {"https://api.example.com"};
    state.permissions.network_socket = {"192.168.45.6:443"};
    state.permissions.process        = {"/usr/bin/curl"};
    state.permissions.threading      = true;
    REQUIRE(write_install_state(plugin_dir, state));

    // Permission data is persisted in the same sidecar as the installation metadata.
    PluginInstallState persisted;
    REQUIRE(read_install_state(plugin_dir, persisted));
    CHECK(persisted.permissions.fs_read == state.permissions.fs_read);
    CHECK(persisted.permissions.fs_readwrite == state.permissions.fs_readwrite);
    CHECK(persisted.permissions.network_http == state.permissions.network_http);
    CHECK(persisted.permissions.network_socket == state.permissions.network_socket);
    CHECK(persisted.permissions.process == state.permissions.process);
    CHECK(persisted.permissions.threading == state.permissions.threading);

    // Reading the sidecar back onto a freshly-scanned descriptor (whose header version is still
    // 1.0.0) must surface the cloud-installed 1.2.0. This is what lets update_cloud_metadata compare
    // the cloud's latest version against the installed version instead of the stale header, so an
    // already-updated plugin no longer looks perpetually out of date.
    PluginDescriptor scanned;
    scanned.version = "1.0.0"; // as parsed from the unchanged PEP723 header
    read_install_state(plugin_dir, scanned);
    CHECK(scanned.installed_version == "1.2.0");
}

TEST_CASE("install-state metadata read-modify-write leaves an unreadable sidecar untouched", "[PluginInstall][PluginFsUtils]")
{
    ScopedDataDir     data_dir_guard("unreadable-install-state");
    const fs::path    plugin_dir = data_dir_guard.dir / "plugin";
    const std::string malformed  = "{ \"permissions\": {";
    write_raw_sidecar_text(plugin_dir, malformed);

    PluginInstallState state;
    bool               contents_malformed = false;
    REQUIRE(read_install_state_status(plugin_dir, state, &contents_malformed) == InstallStateReadStatus::Unreadable);
    CHECK(contents_malformed);

    PluginDescriptor descriptor;
    descriptor.name    = "Broken Plugin";
    descriptor.version = "2.0";

    // The metadata writer that preserves a readable sidecar must refuse to seed a fresh one over
    // an unreadable file: its permissions and capability choices may still be recoverable.
    CHECK_FALSE(write_install_state(plugin_dir, descriptor, /*enabled=*/true, {}));

    CHECK(read_sidecar_text(plugin_dir) == malformed);
}

TEST_CASE("a non-regular install-state path is unreadable and is left untouched", "[PluginInstall][PluginFsUtils]")
{
    ScopedDataDir  data_dir_guard("non-regular-install-state");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir / ".install_state.json");

    // A filesystem object that cannot be a sidecar must fail closed rather than be treated as an
    // absent sidecar and replaced, and it is not malformed contents a load may set aside.
    PluginInstallState state;
    bool               malformed = true;
    REQUIRE(read_install_state_status(plugin_dir, state, &malformed) == InstallStateReadStatus::Unreadable);
    CHECK_FALSE(malformed);

    PluginDescriptor descriptor;
    descriptor.name = "Broken Plugin";
    CHECK_FALSE(write_install_state(plugin_dir, descriptor, /*enabled=*/true, {}));

    CHECK(fs::is_directory(plugin_dir / ".install_state.json"));
}

TEST_CASE("a link to unparsable install-state contents is not malformed contents a load may set aside", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("install-state-link-to-malformed");
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / "Linked_Plugin";
    fs::create_directories(plugin_dir);
    const fs::path target = data_dir_guard.plugins_dir() / "elsewhere.json";
    {
        std::ofstream out(target.string(), std::ios::binary);
        out << "{ \"enabled\": tru";
    }
    boost::system::error_code ec;
    fs::create_symlink(target, plugin_dir / ".install_state.json", ec);
    if (ec)
        SKIP("Cannot create a symbolic link here: " + ec.message());

    // Moving a link aside may move what it points to instead (Windows renames through the link),
    // so only a regular file at the sidecar path counts as malformed.
    PluginInstallState state;
    bool               malformed = true;
    REQUIRE(read_install_state_status(plugin_dir, state, &malformed) == InstallStateReadStatus::Unreadable);
    CHECK_FALSE(malformed);
}

TEST_CASE("a plugin load sets an unparsable install-state sidecar aside and keeps its bytes", "[PluginInstall][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir  data_dir_guard("failed-registration-unreadable");
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / "Failing_Plugin";
    write_py_file(plugin_dir, "Failing_Plugin.py", FAILING_REGISTRATION_PLUGIN_SOURCE);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    // A sidecar the manager cannot parse, as a crash or a hand edit leaves it.
    const std::string malformed = "{ \"permissions\": { \"fs_read\": [\"/granted\"";
    write_raw_sidecar_text(plugin_dir, malformed);

    std::string error;
    REQUIRE(approve_plugin_for_test("Failing_Plugin", error));
    manager.load_plugin("Failing_Plugin", /*skip_deps=*/true);
    CHECK_FALSE(manager.wait_for_plugin_load("Failing_Plugin", std::chrono::seconds(120), error));
    CHECK_FALSE(error.empty());

    // The bytes are kept beside the sidecar for manual recovery, and the failed load then disables
    // a fresh sidecar, as for a plugin that never had one.
    CHECK(read_sidecar_text(plugin_dir, ".install_state.json.corrupt") == malformed);
    PluginInstallState stored;
    REQUIRE(read_install_state(plugin_dir, stored));
    CHECK_FALSE(stored.enabled);
    CHECK(stored.permissions.fs_read.empty());
}

TEST_CASE("a plugin that declares permissions loads over an unparsable install-state sidecar", "[PluginInstall][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir  data_dir_guard("declaring-over-unparsable");
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / "Declaring_Plugin";
    write_py_file(plugin_dir, "Declaring_Plugin.py", DECLARING_PLUGIN_SOURCE);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    const std::string malformed = "{ \"enabled\": tru";
    write_raw_sidecar_text(plugin_dir, malformed);

    // The prompt runs on the load worker: record it there and assert once the load is done.
    std::vector<std::string> prompts;
    PluginAuditManager::set_permission_message_prompt_for_testing([&prompts](const std::string& message) {
        prompts.push_back(message);
        return true;
    });
    std::string error;
    REQUIRE(approve_plugin_for_test("Declaring_Plugin", error));
    manager.load_plugin("Declaring_Plugin", /*skip_deps=*/true);
    const bool loaded = manager.wait_for_plugin_load("Declaring_Plugin", std::chrono::seconds(120), error);
    PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);

    // The declaration is put to the user again and the approval is saved in a fresh sidecar.
    INFO(error);
    CHECK(loaded);
    CHECK(prompts.size() == 1);
    PluginInstallState stored;
    REQUIRE(read_install_state(plugin_dir, stored));
    CHECK(stored.permissions.fs_read == std::vector<std::string>{"/declared/read"});
    CHECK(read_sidecar_text(plugin_dir, ".install_state.json.corrupt") == malformed);
}

TEST_CASE("a plugin load leaves a sidecar path that is not a file in place", "[PluginInstall][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir  data_dir_guard("failed-registration-non-regular");
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / "Failing_Plugin";
    write_py_file(plugin_dir, "Failing_Plugin.py", FAILING_REGISTRATION_PLUGIN_SOURCE);

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    fs::create_directories(plugin_dir / ".install_state.json");

    std::string error;
    REQUIRE(approve_plugin_for_test("Failing_Plugin", error));
    manager.load_plugin("Failing_Plugin", /*skip_deps=*/true);
    CHECK_FALSE(manager.wait_for_plugin_load("Failing_Plugin", std::chrono::seconds(120), error));

    // Only contents that opened and did not parse are set aside; anything else at the sidecar path
    // stays where it is and keeps its writers refusing.
    CHECK(fs::is_directory(plugin_dir / ".install_state.json"));
    CHECK_FALSE(fs::exists(plugin_dir / ".install_state.json.corrupt"));
}

TEST_CASE("a failed plugin registration disables a readable install-state sidecar and keeps its grants", "[PluginInstall][Python]")
{
    ScopedPluginManager plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    ScopedDataDir  data_dir_guard("failed-registration-readable");
    const fs::path plugin_dir = data_dir_guard.plugins_dir() / "Failing_Plugin";
    write_py_file(plugin_dir, "Failing_Plugin.py", FAILING_REGISTRATION_PLUGIN_SOURCE);

    PluginInstallState initial;
    initial.installed_from      = "local";
    initial.installed_version   = "1.0";
    initial.plugin_name         = "Failing Registration Plugin";
    initial.enabled             = true;
    initial.permissions.fs_read = {"/kept/read"};
    initial.capabilities        = {{"Echo", false}};
    REQUIRE(write_install_state(plugin_dir, initial));

    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);

    std::string error;
    REQUIRE(approve_plugin_for_test("Failing_Plugin", error));
    manager.load_plugin("Failing_Plugin", /*skip_deps=*/true);
    CHECK_FALSE(manager.wait_for_plugin_load("Failing_Plugin", std::chrono::seconds(120), error));

    // A readable sidecar is updated in place: auto-load turns off, and the stored grants and
    // capability choices survive, because a failed load is not a reinstall.
    PluginInstallState stored;
    REQUIRE(read_install_state(plugin_dir, stored));
    CHECK_FALSE(stored.enabled);
    CHECK(stored.permissions.fs_read == std::vector<std::string>{"/kept/read"});
    REQUIRE(stored.capabilities.size() == 1);
    CHECK(stored.capabilities[0].first == "Echo");
    CHECK_FALSE(stored.capabilities[0].second);
}

TEST_CASE("install-state metadata read-modify-write creates a sidecar for a plugin that has none", "[PluginInstall][PluginFsUtils]")
{
    ScopedDataDir  data_dir_guard("missing-install-state");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    PluginInstallState absent;
    REQUIRE(read_install_state_status(plugin_dir, absent) == InstallStateReadStatus::Absent);

    PluginDescriptor descriptor;
    descriptor.name    = "New Plugin";
    descriptor.version = "1.0";
    REQUIRE(write_install_state(plugin_dir, descriptor, /*enabled=*/false, {{"Echo", true}}));

    PluginInstallState written;
    REQUIRE(read_install_state(plugin_dir, written));
    CHECK(written.plugin_name == "New Plugin");
    CHECK(written.installed_version == "1.0");
    CHECK_FALSE(written.enabled);
    REQUIRE(written.capabilities.size() == 1);
    CHECK(written.capabilities[0].first == "Echo");
    CHECK(written.capabilities[0].second);
}

TEST_CASE("install-state reads legacy threading values with nonempty meaning granted", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("threading-permission-read");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";

    const auto read_threading = [&plugin_dir]() {
        PluginInstallState state;
        REQUIRE(read_install_state(plugin_dir, state));
        return state.permissions.threading;
    };

    SECTION("booleans are read directly")
    {
        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", true}}}});
        CHECK(read_threading());

        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", false}}}});
        CHECK_FALSE(read_threading());
    }

    SECTION("a nonempty string grants and an empty string does not")
    {
        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", "thread"}}}});
        CHECK(read_threading());

        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", "other"}}}});
        CHECK(read_threading());

        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", ""}}}});
        CHECK_FALSE(read_threading());
    }

    SECTION("a nonempty array grants regardless of its contents")
    {
        const std::vector<nlohmann::json> arrays = {nlohmann::json::array({"thread"}), nlohmann::json::array({"other"}),
                                                    nlohmann::json::array({1}), nlohmann::json::array({true}),
                                                    nlohmann::json::array({"thread", 1})};
        for (const nlohmann::json& value : arrays) {
            write_raw_install_state(plugin_dir, {{"permissions", {{"threading", value}}}});
            CHECK(read_threading());
        }
    }

    SECTION("an empty array does not grant")
    {
        write_raw_install_state(plugin_dir, {{"permissions", {{"threading", nlohmann::json::array()}}}});
        CHECK_FALSE(read_threading());
    }

    SECTION("numeric, object and null values do not grant")
    {
        const std::vector<nlohmann::json> malformed = {0, 1, nlohmann::json::object({{"thread", true}}), nullptr};
        for (const nlohmann::json& value : malformed) {
            write_raw_install_state(plugin_dir, {{"permissions", {{"threading", value}}}});
            CHECK_FALSE(read_threading());
        }
    }
}

TEST_CASE("install-state writes threading as a boolean and reads it back", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("threading-permission-write");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    PluginInstallState state;
    state.permissions.threading = true;
    REQUIRE(write_install_state(plugin_dir, state));

    std::ifstream        in((plugin_dir / ".install_state.json").string(), std::ios::binary);
    const nlohmann::json written = nlohmann::json::parse(in);
    REQUIRE(written["permissions"].contains("threading"));
    CHECK(written["permissions"]["threading"].is_boolean());
    CHECK(written["permissions"]["threading"].get<bool>());
    in.close();

    PluginInstallState read_back;
    REQUIRE(read_install_state(plugin_dir, read_back));
    CHECK(read_back.permissions.threading);

    // The false grant is also written as a boolean and round-trips as false.
    state.permissions.threading = false;
    REQUIRE(write_install_state(plugin_dir, state));

    {
        std::ifstream        false_in((plugin_dir / ".install_state.json").string(), std::ios::binary);
        const nlohmann::json written_false = nlohmann::json::parse(false_in);
        REQUIRE(written_false["permissions"].contains("threading"));
        CHECK(written_false["permissions"]["threading"].is_boolean());
        CHECK_FALSE(written_false["permissions"]["threading"].get<bool>());
    }

    REQUIRE(read_install_state(plugin_dir, read_back));
    CHECK_FALSE(read_back.permissions.threading);
}

TEST_CASE("reading a legacy threading value does not rewrite the sidecar and a normal write migrates it", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("threading-permission-migrate");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    const fs::path sidecar    = plugin_dir / ".install_state.json";

    nlohmann::json capabilities = nlohmann::json::array();
    capabilities.push_back({{"Script", true}});

    const nlohmann::json legacy = {{"installed_from", "local"},
                                   {"installed_version", "1.0.0"},
                                   {"plugin_name", "Migrating Plugin"},
                                   {"cloud_uuid", "uuid-legacy"},
                                   {"enabled", false},
                                   {"permissions",
                                    {{"fs_read", nlohmann::json::array({"/allowed/read"})},
                                     {"fs_readwrite", nlohmann::json::array()},
                                     {"network_http", nlohmann::json::array()},
                                     {"network_socket", nlohmann::json::array()},
                                     {"process", nlohmann::json::array()},
                                     {"threading", nlohmann::json::array({"thread"})},
                                     {"events", nlohmann::json::array({"FsRead:open"})}}},
                                   {"capabilities", capabilities}};
    write_raw_install_state(plugin_dir, legacy);

    const auto read_raw = [&sidecar]() {
        std::ifstream in(sidecar.string(), std::ios::binary);
        return nlohmann::json::parse(in);
    };

    PluginInstallState state;
    REQUIRE(read_install_state(plugin_dir, state));
    CHECK(state.permissions.threading);
    CHECK(state.permissions.fs_read == std::vector<std::string>{"/allowed/read"});
    CHECK(state.permissions.events == std::vector<std::string>{"FsRead:open"});
    // Reading only maps the value in memory: the file keeps its legacy form until a write.
    CHECK(read_raw() == legacy);
    CHECK(read_raw()["permissions"]["threading"].is_array());

    REQUIRE(write_install_state(plugin_dir, state));
    const nlohmann::json migrated = read_raw();
    REQUIRE(migrated["permissions"].contains("threading"));
    CHECK(migrated["permissions"]["threading"].is_boolean());
    CHECK(migrated["permissions"]["threading"].get<bool>());
    CHECK(migrated["installed_from"] == "local");
    CHECK(migrated["installed_version"] == "1.0.0");
    CHECK(migrated["plugin_name"] == "Migrating Plugin");
    CHECK(migrated["cloud_uuid"] == "uuid-legacy");
    CHECK_FALSE(migrated["enabled"].get<bool>());
    CHECK(migrated["permissions"]["fs_read"] == legacy["permissions"]["fs_read"]);
    CHECK(migrated["permissions"]["events"] == legacy["permissions"]["events"]);
    CHECK(migrated["capabilities"] == legacy["capabilities"]);
}

TEST_CASE("install-state reads full access as a boolean and defaults to off", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("full-access-read");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";

    const auto read_full_access = [&plugin_dir]() {
        PluginInstallState state;
        REQUIRE(read_install_state(plugin_dir, state));
        return state.permissions.full_access;
    };

    SECTION("a missing flag is off")
    {
        write_raw_install_state(plugin_dir, {{"permissions", nlohmann::json::object()}});
        CHECK_FALSE(read_full_access());
    }

    SECTION("explicit booleans are read directly")
    {
        write_raw_install_state(plugin_dir, {{"permissions", {{"full_access", true}}}});
        CHECK(read_full_access());

        write_raw_install_state(plugin_dir, {{"permissions", {{"full_access", false}}}});
        CHECK_FALSE(read_full_access());
    }

    SECTION("non-boolean values are off")
    {
        const std::vector<nlohmann::json> malformed =
            {"true", 1, 0, nlohmann::json::array({true}), nlohmann::json::object({{"enabled", true}}), nullptr};
        for (const nlohmann::json& value : malformed) {
            write_raw_install_state(plugin_dir, {{"permissions", {{"full_access", value}}}});
            CHECK_FALSE(read_full_access());
        }
    }
}

TEST_CASE("install-state writes full access as a boolean and reads it back", "[PluginInstall]")
{
    ScopedDataDir  data_dir_guard("full-access-write");
    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    PluginInstallState state;
    state.permissions.full_access = true;
    state.permissions.fs_read     = {"/allowed/read"};
    REQUIRE(write_install_state(plugin_dir, state));

    std::ifstream        in((plugin_dir / ".install_state.json").string(), std::ios::binary);
    const nlohmann::json written = nlohmann::json::parse(in);
    REQUIRE(written["permissions"].contains("full_access"));
    CHECK(written["permissions"]["full_access"].is_boolean());
    CHECK(written["permissions"]["full_access"].get<bool>());
    CHECK(written["permissions"]["fs_read"] == nlohmann::json::array({"/allowed/read"}));
    in.close();

    PluginInstallState read_back;
    REQUIRE(read_install_state(plugin_dir, read_back));
    CHECK(read_back.permissions.full_access);
    CHECK(read_back.permissions.fs_read == std::vector<std::string>{"/allowed/read"});

    // Turning full access off is also written as a boolean and preserves the other grants.
    state.permissions.full_access = false;
    REQUIRE(write_install_state(plugin_dir, state));
    {
        std::ifstream        false_in((plugin_dir / ".install_state.json").string(), std::ios::binary);
        const nlohmann::json written_false = nlohmann::json::parse(false_in);
        REQUIRE(written_false["permissions"].contains("full_access"));
        CHECK(written_false["permissions"]["full_access"].is_boolean());
        CHECK_FALSE(written_false["permissions"]["full_access"].get<bool>());
        CHECK(written_false["permissions"]["fs_read"] == nlohmann::json::array({"/allowed/read"}));
    }

    REQUIRE(read_install_state(plugin_dir, read_back));
    CHECK_FALSE(read_back.permissions.full_access);
}

TEST_CASE("a local plugin's installed version follows its entry file header", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("local-installed-version");

    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    // Sidecar written when the local plugin was first installed at 1.0.0.
    PluginInstallState state;
    state.installed_from    = "local";
    state.installed_version = "1.0.0";
    REQUIRE(write_install_state(plugin_dir, state));

    // The user then edited the plugin file: the freshly scanned header says 1.1.0.
    PluginDescriptor scanned;
    scanned.version = "1.1.0";
    REQUIRE(read_install_state(plugin_dir, scanned));
    CHECK(scanned.installed_version == "1.1.0");
}

TEST_CASE("an unsubscribed cloud plugin follows its header version", "[PluginInstall]")
{
    ScopedDataDir data_dir_guard("unsubscribed-installed-version");

    const fs::path plugin_dir = data_dir_guard.dir / "plugin";
    fs::create_directories(plugin_dir);

    // What keep_installed_plugin_as_local leaves behind: a normal local package. The sidecar still
    // holds the version fetched from the cloud (1.2.0), but the header (1.0.0) is the source of truth.
    PluginInstallState state;
    state.installed_from    = "local";
    state.installed_version = "1.2.0";
    REQUIRE(write_install_state(plugin_dir, state));

    PluginDescriptor scanned;
    scanned.version = "1.0.0";
    REQUIRE(read_install_state(plugin_dir, scanned));
    CHECK(scanned.installed_version == "1.0.0");
}

TEST_CASE("extract_zip_to_directory writes entries under a destination longer than MAX_PATH", "[PluginInstall][PluginFsUtils]")
{
    ScopedTemporaryDir dir("deep-extract");

    const fs::path    wheel   = dir.path() / "deep_pkg-1.0-py3-none-any.whl";
    const std::string payload = "print('hello from a deep path')\n";
    {
        Zipper zipper(wheel.string(), Zipper::NO_COMPRESSION);
        zipper.add_entry("pkg/", "", 0); // explicit directory entry
        zipper.add_entry("pkg/module.py", payload.data(), payload.size());
        zipper.finalize();
    }

    // A single 240-char component keeps every filename below the NTFS 255 limit while pushing the
    // full destination (temp dir + component) past the 260-char MAX_PATH the Win32 APIs enforce
    // when LongPathsEnabled is off.
    const fs::path destination = dir.path() / std::string(240, 'd');
    REQUIRE(destination.string().size() > 260);

    std::string error;
    const bool  extracted = extract_zip_to_directory(wheel, destination, error);
    INFO("extract error: " << error);
    REQUIRE(extracted);
    CHECK(error.empty());

    // Verify through a long-path-capable path, otherwise the check itself is bounded by MAX_PATH.
    const fs::path module_py = destination / "pkg" / "module.py";
    REQUIRE(fs::exists(to_extended_path(module_py)));
    REQUIRE(fs::is_regular_file(to_extended_path(module_py)));

    // Remove the deep subtree here: ScopedTemporaryDir's plain remove_all cannot reach past
    // MAX_PATH on Windows.
    boost::system::error_code ec;
    fs::remove_all(to_extended_path(destination), ec);
    CHECK_FALSE(ec);
}

TEST_CASE("extract_zip_to_directory rejects an entry that escapes the destination", "[PluginInstall][PluginFsUtils]")
{
    ScopedTemporaryDir dir("escape-extract");

    const fs::path wheel = dir.path() / "evil-1.0-py3-none-any.whl";
    {
        Zipper zipper(wheel.string(), Zipper::NO_COMPRESSION);
        zipper.add_entry("pkg/module.py", "print('ok')\n", 12);
        zipper.add_entry("../escape.txt", "escaped\n", 8);
        zipper.finalize();
    }

    std::string error;
    CHECK_FALSE(extract_zip_to_directory(wheel, dir.path() / "out", error));
    CHECK_THAT(error, Catch::Matchers::Contains("escapes the plugin package"));
    CHECK_FALSE(fs::exists(dir.path() / "escape.txt"));
}

TEST_CASE("resolve_allowed_plugin_root refuses a folder outside the allowed dirs", "[PluginInstall][PluginFsUtils]")
{
    ScopedDataDir                  data_dir_guard("reveal-scope");
    const std::vector<std::string> allowed = get_plugin_directories({});

    PluginDescriptor inside;
    inside.plugin_root = (fs::path(get_orca_plugins_dir()) / "inside").string();
    fs::create_directories(inside.plugin_root);
    fs::path    resolved;
    std::string error;
    REQUIRE(resolve_allowed_plugin_root(inside, allowed, "outside the allowed plugin directories", resolved, error));
    CHECK(error.empty());

    PluginDescriptor outside;
    outside.plugin_root = (data_dir_guard.dir / "not-plugins").string();
    fs::create_directories(outside.plugin_root);
    fs::path    resolved_out;
    std::string err_out;
    REQUIRE_FALSE(resolve_allowed_plugin_root(outside, allowed, "outside the allowed plugin directories", resolved_out, err_out));
    CHECK_THAT(err_out, Catch::Matchers::Contains("outside the allowed plugin directories"));
}

TEST_CASE("a deep plugin root is authorized inside its directory and then deleted",
          "[PluginInstall][PluginFsUtils][Regression]")
{
    // Orca #17703: delete_plugin_root reaches a plugin folder whose path passes MAX_PATH.
    ScopedTemporaryDir dir("deep-plugin-root-delete");

    const fs::path plugin_root = dir.path() / std::string(240, 'p');
    REQUIRE(plugin_root.string().size() > 260);
    fs::create_directories(to_extended_path(plugin_root / "demo_pkg"));

    PluginDescriptor descriptor;
    descriptor.plugin_root = plugin_root.string();

    // The authorization check runs on the same deep root that removal will use.
    fs::path    resolved_root;
    std::string error;
    REQUIRE(resolve_allowed_plugin_root(descriptor, {dir.path().string()}, "outside plugin root",
                                        resolved_root, error));
    CHECK(error.empty());

    const bool deleted = delete_plugin_root(resolved_root, descriptor.plugin_root, error);
    INFO("plugin delete error: " << error);
    REQUIRE(deleted);
    CHECK(error.empty());
    CHECK_FALSE(fs::exists(to_extended_path(plugin_root)));
}

TEST_CASE("a plugin root outside the allowed directories is rejected before deletion",
          "[PluginInstall][PluginFsUtils]")
{
    ScopedTemporaryDir allowed_dir("allowed-plugin-root");
    ScopedTemporaryDir outside_dir("outside-plugin-root");

    const fs::path outside_root = outside_dir.path() / "plugin";
    fs::create_directories(outside_root);

    PluginDescriptor descriptor;
    descriptor.plugin_root = outside_root.string();

    fs::path    resolved_root;
    std::string error;
    CHECK_FALSE(resolve_allowed_plugin_root(descriptor, {allowed_dir.path().string()}, "outside plugin root",
                                            resolved_root, error));
    CHECK(error == "outside plugin root");

    // Rejection happens before removal, so the outside root is untouched.
    CHECK(fs::is_directory(outside_root));
}
