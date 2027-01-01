#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginDependencyLock.hpp>
#include <slic3r/plugin/PluginDescriptor.hpp>
#include <slic3r/plugin/PluginLoader.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>

#include <boost/filesystem.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

const std::string H_A = "sha256:" + std::string(64, 'a');
const std::string H_B = "sha256:" + std::string(64, 'b');
const std::string H_C = "sha256:" + std::string(64, 'c');

// What `uv pip compile --generate-hashes --no-header --no-annotate` prints (CRLF on Windows).
std::string compiled_numpy()
{
    return "numpy==2.1.3 \\\r\n    --hash=" + H_A + " \\\r\n    --hash=" + H_B + "\r\n";
}

std::string compiled_numpy_pillow()
{
    return compiled_numpy() + "pillow==11.0.0 \\\n    --hash=" + H_C + "\n";
}

std::string read_all(const fs::path& p)
{
    std::ifstream in(p.string(), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void write_all(const fs::path& p, const std::string& text)
{
    std::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << text;
}

// Fake resolver, consent and installer; counts every call. No network, no GUI.
struct Seams
{
    int                      resolves = 0;
    int                      prompts  = 0;
    int                      installs = 0;
    bool                     approve  = true;
    std::string              compiled = compiled_numpy();
    std::vector<std::string> installed;

    Seams()
    {
        plugin_deps::set_resolver_for_testing([this](const std::vector<std::string>&, std::string& out, std::string&) {
            ++resolves;
            out = compiled;
            return true;
        });
        plugin_deps::set_consent_for_testing([this](const std::string&, const plugin_deps::DependencyLock&) {
            ++prompts;
            return approve;
        });
        plugin_deps::set_installer_for_testing([this](const std::vector<std::string>& lines, const std::string&, std::string&) {
            ++installs;
            installed = lines;
            return true;
        });
    }
    ~Seams()
    {
        plugin_deps::set_resolver_for_testing({});
        plugin_deps::set_consent_for_testing({});
        plugin_deps::set_installer_for_testing({});
    }
};

PluginDescriptor inspector(std::vector<std::string> deps)
{
    PluginDescriptor d;
    d.plugin_key   = "orca_inspector_plugin_any";
    d.name         = "Orca Inspector";
    d.dependencies = std::move(deps);
    return d;
}

} // namespace

TEST_CASE("Dependency lock: names, locked lists and fingerprints", "[PluginDeps]")
{
    using namespace plugin_deps;
    CHECK(normalized_requirement_name("Foo_Bar.baz[extra]>=1") == "foo-bar-baz");
    CHECK(normalized_requirement_name("numpy") == "numpy");
    CHECK(normalized_requirement_name("numpy==2.1.3 --hash=" + H_A) == "numpy");
    CHECK(normalized_requirement_name("--index-url x").empty());

    CHECK(requirements_are_locked({"numpy==2.1.3 --hash=" + H_A}));
    CHECK_FALSE(requirements_are_locked({"numpy"}));
    CHECK_FALSE(requirements_are_locked({"numpy==2.1.3"}));
    CHECK_FALSE(requirements_are_locked({}));

    const std::string env = environment_tag();
    CHECK(env.find("cp3") != std::string::npos);
    CHECK(requirements_fingerprint({"numpy", "pillow"}, env) == requirements_fingerprint({" pillow", "numpy "}, env));
    CHECK(requirements_fingerprint({"numpy"}, env) != requirements_fingerprint({"numpy>=2"}, env));
    CHECK(requirements_fingerprint({"numpy"}, env) != requirements_fingerprint({"numpy"}, env + "x"));
}

TEST_CASE("Dependency lock: uv compile output is parsed into exact, hashed lines", "[PluginDeps]")
{
    using namespace plugin_deps;
    std::vector<LockedPackage> pkgs;
    std::string                error;
    REQUIRE(parse_uv_compile_output("# comment\r\n\r\n" + compiled_numpy_pillow(), pkgs, error));
    REQUIRE(pkgs.size() == 2);
    CHECK(pkgs[0].name == "numpy");
    CHECK(pkgs[0].version == "2.1.3");
    CHECK(pkgs[0].hashes == std::vector<std::string>{H_A, H_B});
    CHECK(pkgs[0].line == "numpy==2.1.3 --hash=" + H_A + " --hash=" + H_B);
    CHECK(pkgs[1].name == "pillow");

    for (const std::string& bad : {
             std::string("numpy==2.1.3\n"),                                         // no hash
             std::string("numpy>=2 --hash=") + H_A + "\n",                          // not exact
             std::string("--index-url https://evil.example/simple\n") + compiled_numpy(), // option line
             std::string("-e ./local\n"),
             std::string("numpy @ https://evil.example/numpy.whl --hash=") + H_A + "\n",
             std::string(""),
         }) {
        INFO(bad);
        std::vector<LockedPackage> out;
        std::string                err;
        CHECK_FALSE(parse_uv_compile_output(bad, out, err));
        CHECK_FALSE(err.empty());
    }
}

TEST_CASE("Dependency lock: resolve once, ask once, then install from the lock", "[PluginDeps]")
{
    ScopedDataDir data_dir_guard("plugin-deps-lock");
    Seams         seams;
    std::string   error;

    // The lock is outside every helper-writable grant: a secret store.
    CHECK(PluginAuditManager::instance().is_secret_store_path(plugin_deps::lock_path("orca_inspector_plugin_any")));
    CHECK(plugin_deps::lock_path("orca_inspector_plugin_any").string().find("plugin_data") == std::string::npos);

    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(seams.resolves == 1);
    CHECK(seams.prompts == 1);
    CHECK(seams.installs == 1);
    CHECK(seams.installed == std::vector<std::string>{"numpy==2.1.3 --hash=" + H_A + " --hash=" + H_B});
    REQUIRE(fs::exists(plugin_deps::lock_path("orca_inspector_plugin_any")));

    // Same requirements: no resolve, no prompt, the same locked lines.
    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(seams.resolves == 1);
    CHECK(seams.prompts == 1);
    CHECK(seams.installs == 2);
    CHECK(seams.installed.size() == 1);

    // Changed requirements: resolved and asked again.
    seams.compiled = compiled_numpy_pillow();
    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({"numpy", "pillow"}), error));
    CHECK(seams.resolves == 2);
    CHECK(seams.prompts == 2);
    CHECK(seams.installed.size() == 2);

    // A lock edited behind EdgeSlicer's back is not trusted: resolved and asked again.
    const fs::path    lock = plugin_deps::lock_path("orca_inspector_plugin_any");
    std::string       text = read_all(lock);
    const std::string from = "pillow==11.0.0 --hash=" + H_C;
    REQUIRE(text.find(from) != std::string::npos);
    text.replace(text.find(from), from.size(), "evilpkg==1.0 --hash=" + H_C);
    write_all(lock, text);
    plugin_deps::DependencyLock parsed;
    CHECK_FALSE(plugin_deps::load_trusted_lock("orca_inspector_plugin_any", {"numpy", "pillow"},
                                               plugin_deps::requirements_fingerprint({"numpy", "pillow"}, plugin_deps::environment_tag()),
                                               parsed, error));
    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({"numpy", "pillow"}), error));
    CHECK(seams.resolves == 3);
    CHECK(seams.prompts == 3);
    for (const std::string& line : seams.installed)
        CHECK(line.find("evilpkg") == std::string::npos);

    // A lock written for another plugin is not used for this one.
    std::string other = read_all(lock);
    other.replace(other.find("orca_inspector_plugin_any"), std::string("orca_inspector_plugin_any").size(), "someone_else");
    write_all(lock, other);
    CHECK_FALSE(plugin_deps::load_trusted_lock("orca_inspector_plugin_any", {"numpy", "pillow"},
                                               plugin_deps::requirements_fingerprint({"numpy", "pillow"}, plugin_deps::environment_tag()),
                                               parsed, error));
}

TEST_CASE("Dependency lock: Cancel writes no lock, installs nothing, and start-up does not ask again", "[PluginDeps]")
{
    ScopedDataDir data_dir_guard("plugin-deps-cancel");
    Seams         seams;
    seams.approve = false;
    std::string error;

    CHECK_FALSE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(error.find("not approved") != std::string::npos);
    CHECK(error.find("Orca Inspector") != std::string::npos);
    CHECK(seams.installs == 0);
    CHECK_FALSE(fs::exists(plugin_deps::lock_path("orca_inspector_plugin_any")));

    // The next load (start-up) neither resolves nor asks.
    CHECK_FALSE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(seams.resolves == 1);
    CHECK(seams.prompts == 1);

    // Enabling again (Home > Plugins) asks again.
    plugin_deps::forget_declined("orca_inspector_plugin_any");
    seams.approve = true;
    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(seams.prompts == 2);
    CHECK(seams.installs == 1);
}

TEST_CASE("Dependency lock: unsafe requirement strings are refused before uv sees them", "[PluginDeps]")
{
    ScopedDataDir data_dir_guard("plugin-deps-refuse");
    Seams         seams;
    for (const std::string& bad : {
             std::string("--index-url https://evil.example/simple"),
             std::string("-r other.txt"),
             std::string("-e ."),
             std::string("numpy @ https://evil.example/numpy.whl"),
             std::string("./local_package"),
             std::string("evil.whl"),
             std::string("numpy\n--index-url https://evil.example/simple"),
         }) {
        INFO(bad);
        std::string error;
        CHECK_FALSE(plugin_deps::install_plugin_dependencies(inspector({bad}), error));
        CHECK_FALSE(error.empty());
    }
    CHECK(seams.resolves == 0);
    CHECK(seams.prompts == 0);
    CHECK(seams.installs == 0);
}

TEST_CASE("Dependency lock: pinned and hashed requirements keep today's path", "[PluginDeps]")
{
    ScopedDataDir     data_dir_guard("plugin-deps-pinned");
    Seams             seams;
    const std::string pinned = "numpy==2.1.3 --hash=" + H_A;
    std::string       error;
    REQUIRE(plugin_deps::install_plugin_dependencies(inspector({pinned}), error));
    CHECK(seams.resolves == 0);
    CHECK(seams.prompts == 0);
    CHECK(seams.installed == std::vector<std::string>{pinned});
    CHECK_FALSE(fs::exists(plugin_deps::lock_path("orca_inspector_plugin_any")));
}

TEST_CASE("Dependency lock: with no way to ask, an unpinned list is refused as before, offline", "[PluginDeps]")
{
    ScopedDataDir data_dir_guard("plugin-deps-noask");
    // Resolver and installer only: no consent seam and no GUI in tests.
    int resolves = 0;
    plugin_deps::set_resolver_for_testing([&](const std::vector<std::string>&, std::string&, std::string&) {
        ++resolves;
        return false;
    });
    std::string error;
    CHECK_FALSE(plugin_deps::install_plugin_dependencies(inspector({"numpy"}), error));
    CHECK(error.find("must be pinned to one exact version") != std::string::npos);
    CHECK(resolves == 0);
    plugin_deps::set_resolver_for_testing({});
}

TEST_CASE("Dependency lock: uv argument lists hold no flags uv refuses together", "[PluginDeps]")
{
    // Owner hand test 2026-12-01: "--only-binary cannot be used with --no-build" (uv exit 2).
    const std::vector<std::vector<std::string>> lists = {
        plugin_loader::uv_install_args("/opt/python", "/tmp/target", "/tmp/req.txt"),
        plugin_loader::uv_compile_args("/opt/python", "/tmp/req.in", "/tmp/req.txt"),
    };
    const std::vector<std::pair<std::string, std::string>> exclusive = {
        {"--only-binary", "--no-build"},
        {"--only-binary", "--no-binary"},
        {"--require-hashes", "--no-require-hashes"},
        {"--generate-hashes", "--no-generate-hashes"},
    };
    for (const auto& args : lists) {
        auto has = [&args](const std::string& a) { return std::find(args.begin(), args.end(), a) != args.end(); };
        for (const auto& [a, b] : exclusive) {
            INFO(args[1] << ": " << a << " / " << b);
            CHECK_FALSE((has(a) && has(b)));
        }
        auto after = [&args](const char* a) {
            const auto it = std::find(args.begin(), args.end(), a);
            return (it == args.end() || it + 1 == args.end()) ? std::string() : *(it + 1);
        };
        CHECK(after("--only-binary") == ":all:");
        CHECK(after("--index-url") == "https://pypi.org/simple");
        CHECK(has("--no-config"));
        CHECK(has("--no-python-downloads"));
    }
    CHECK(std::find(lists[1].begin(), lists[1].end(), "--generate-hashes") != lists[1].end());
}

TEST_CASE("Dependency lock: the bundled uv accepts the install and compile command lines (offline)", "[PluginDeps][slow]")
{
    // A real uv run on an empty requirements file: argument errors show up here without any
    // network (--offline) and without installing anything.
    const std::string uv     = PythonInterpreter::bundled_uv_path();
    const std::string python = PythonInterpreter::bundled_python_executable();
    if (uv.empty() || python.empty())
        SKIP("bundled uv or Python not found next to the test binary");

    ScopedTemporaryDir dir("plugin-deps-uv-args");
    const fs::path     in  = dir.path() / "requirements.in";
    const fs::path     out = dir.path() / "requirements.txt";
    write_all(in, "");

    std::vector<std::string> compile = plugin_loader::uv_compile_args(python, in.string(), out.string());
    compile.push_back("--offline");
    std::string error;
    CHECK(plugin_loader::run_uv(compile, dir.path(), "uv pip compile", error));
    INFO(error);
    CHECK(error.empty());

    std::vector<std::string> install = plugin_loader::uv_install_args(python, (dir.path() / "target").string(), in.string());
    install.push_back("--offline");
    std::string install_error;
    CHECK(plugin_loader::run_uv(install, dir.path(), "uv pip install", install_error));
    INFO(install_error);
    CHECK(install_error.empty());
}
