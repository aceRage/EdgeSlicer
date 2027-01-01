// orca.host.Plater.import_files (tests/design_plugin_downloads.md, PR 2): argument checks, the
// refused contexts (D10), consent and "always allow" (D5, D6), how a 3MF lands (D7), the trust
// store round trip and the host RPC route. The GUI is replaced by a fake ImportUi; no window opens.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <libslic3r/Model.hpp>
#include <libslic3r/PrintConfig.hpp>
#include <libslic3r/UntrustedInput.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginImportApi.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/PythonPluginBridge.hpp>
#include <slic3r/plugin/host/PluginHostBindings.hpp>
#include <slic3r/plugin/host/PluginHostUi.hpp>
#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>

#include "slic3r/plugin/EdgePythonInclude.hpp"
#include <pybind11/embed.h>
#include <pybind11/gil.h>
#include <pybind11/pybind11.h>

#include <boost/filesystem.hpp>

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
using json   = nlohmann::json;
namespace fs = boost::filesystem;
namespace pi = Slic3r::plugin_import;
namespace py = pybind11;
using plugin_trust::LanAccess;

namespace {

struct ScopedImportsRoot
{
    ScopedTemporaryDir tmp;
    explicit ScopedImportsRoot(const std::string& tag) : tmp("imports-api-" + tag) { pi::set_imports_root_for_testing(tmp.path() / "PluginImports"); }
    ~ScopedImportsRoot() { pi::set_imports_root_for_testing({}); }
    fs::path root() const { return tmp.path() / "PluginImports"; }
};

void write_bytes(const fs::path& p, const std::string& bytes)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string binary_stl(uint32_t n)
{
    std::string s(80, 'h');
    for (int i = 0; i < 4; ++i)
        s.push_back(char((n >> (8 * i)) & 0xFF));
    s.append(size_t(50) * n, 'a');
    return s;
}

std::string zip_bytes() { return std::string("PK\x03\x04", 4) + std::string(60, 'z'); }

std::size_t regular_files_below(const fs::path& dir)
{
    std::size_t               n = 0;
    boost::system::error_code ec;
    if (!fs::exists(dir, ec))
        return 0;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (fs::is_regular_file(it->symlink_status()))
            ++n;
    return n;
}

// Stands in for the dialog, the window checks and the Plater load.
struct FakeUi : pi::ImportUi
{
    pi::UiState       st;
    pi::DialogAnswer  answer; // default: Cancel
    bool              has_settings = false;
    bool              load_ok      = true;
    int               asks         = 0;
    int               loads        = 0;
    pi::DialogRequest last_request;
    pi::LoadRequest   last_load;

    FakeUi()
    {
        st.has_plater   = true;
        st.window_shown = true;
    }
    pi::UiState      state() override { return st; }
    pi::DialogAnswer ask(const pi::DialogRequest& r) override
    {
        ++asks;
        last_request = r;
        return answer;
    }
    bool load(const pi::LoadRequest& r, std::string& error) override
    {
        ++loads;
        last_load = r;
        if (!load_ok)
            error = "fake load failed";
        return load_ok;
    }
    bool project_has_object_settings(const fs::path&) override { return has_settings; }
};

// The fake UI, a data dir (trust.json lives there), a scratch imports root and one plugin's storage.
struct Fixture
{
    ScopedDataDir     data{"plugin-import-api"};
    ScopedImportsRoot imports{"run"};
    fs::path          storage = data.plugin_scratch_dir("Import_Api");
    FakeUi            ui;

    Fixture()
    {
        pi::set_import_ui_for_testing(&ui);
        pi::set_modal_wait_for_testing(std::chrono::milliseconds(0));
        pi::ImportGate::instance().reset_for_testing();
    }
    ~Fixture()
    {
        pi::set_import_ui_for_testing(nullptr);
        pi::set_modal_wait_for_testing(std::chrono::milliseconds(60000));
        pi::ImportGate::instance().reset_for_testing();
    }

    fs::path file(const std::string& name, const std::string& bytes)
    {
        const fs::path p = storage / "downloads" / name;
        write_bytes(p, bytes);
        return p;
    }
    fs::path stl(const std::string& name) { return file(name, binary_stl(2)); }

    pi::ImportCall call(const std::vector<fs::path>& paths, const std::string& version = "1.0") const
    {
        pi::ImportCall c;
        c.plugin_key     = "Import_Api";
        c.plugin_name    = "Import API";
        c.plugin_version = version;
        c.storage_dir    = storage;
        c.args           = json{{"paths", json::array()}};
        for (const fs::path& p : paths)
            c.args["paths"].push_back(p.string());
        return c;
    }

    pi::ImportOutcome run(const pi::ImportCall& c)
    {
        pi::ImportGate::instance().reset_for_testing(); // the rate limit has its own tests (PR 1)
        return pi::run_import(c);
    }

    std::size_t kept_files() const { return regular_files_below(imports.root() / "Import_Api"); }
    std::size_t staged_files() const { return regular_files_below(pi::staging_root()); }
};

bool refused(const pi::ImportOutcome& o, const std::string& fragment)
{
    return !o.ok && o.error.rfind(pi::k_refused_prefix, 0) == 0 && o.error.find(fragment) != std::string::npos;
}

} // namespace

TEST_CASE("plugin import API: arguments are checked before anything else", "[PluginImport]")
{
    pi::ImportRequest req;
    std::string       error;

    CHECK(pi::parse_import_args(json{{"paths", {"a.stl"}}}, req, error));
    CHECK(req.paths == std::vector<std::string>{"a.stl"});
    CHECK(req.title.empty());

    CHECK_FALSE(pi::parse_import_args(json::array(), req, error));
    CHECK_FALSE(pi::parse_import_args(json{{"paths", "a.stl"}}, req, error));
    CHECK(error.find("list") != std::string::npos);
    CHECK_FALSE(pi::parse_import_args(json{{"paths", json::array()}}, req, error));
    CHECK_FALSE(pi::parse_import_args(json{{"paths", {1}}}, req, error));
    CHECK_FALSE(pi::parse_import_args(json{{"paths", {""}}}, req, error));
    CHECK_FALSE(pi::parse_import_args(json{{"paths", {std::string(5000, 'a')}}}, req, error));

    json many = json{{"paths", json::array()}};
    for (std::size_t i = 0; i <= pi::limits().max_files; ++i)
        many["paths"].push_back("f" + std::to_string(i) + ".stl");
    CHECK_FALSE(pi::parse_import_args(many, req, error));
    CHECK(error.find(std::to_string(pi::limits().max_files)) != std::string::npos);

    SECTION("title: a string up to the cap, control characters blanked")
    {
        CHECK(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"title", "Benchy\nv2"}}, req, error));
        CHECK(req.title == "Benchy v2");
        CHECK_FALSE(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"title", 3}}, req, error));
        CHECK_FALSE(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"title", std::string(pi::limits().max_title_bytes + 1, 't')}}, req, error));
        CHECK(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"title", nullptr}}, req, error));
    }
    SECTION("source: shown only, so anything but a plain http(s) page address is dropped")
    {
        CHECK(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"source", "https://example.com/model/1"}}, req, error));
        CHECK(req.source == "https://example.com/model/1");
        for (const char* bad : {"file:///C:/x.stl", "javascript:alert(1)", "https://user:pw@example.com/", "not a url"}) {
            CHECK(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"source", bad}}, req, error));
            CHECK(req.source.empty());
        }
        CHECK_FALSE(pi::parse_import_args(json{{"paths", {"a.stl"}}, {"source", 1}}, req, error));
    }
}

TEST_CASE("plugin import API: window state refusals and when the dialog is needed", "[PluginImport]")
{
    pi::UiState s;
    CHECK(pi::ui_state_refusal(s).find("no plate") != std::string::npos);
    s.has_plater = true;
    CHECK(pi::ui_state_refusal(s).find("window") != std::string::npos);
    s.window_shown = true;
    CHECK(pi::ui_state_refusal(s).empty());
    s.preview_only = true;
    CHECK(pi::ui_state_refusal(s).find("preview") != std::string::npos);
    s.preview_only = false;
    s.modal_open   = true;
    CHECK(pi::ui_state_refusal(s).find("dialog") != std::string::npos);

    auto staged = [](pi::FileKind k) {
        pi::StagedFile f;
        f.kind = k;
        return f;
    };
    CHECK(pi::needs_dialog(false, {staged(pi::FileKind::Stl)}));
    CHECK_FALSE(pi::needs_dialog(true, {staged(pi::FileKind::Stl), staged(pi::FileKind::Step), staged(pi::FileKind::Obj)}));
    CHECK(pi::needs_dialog(true, {staged(pi::FileKind::Stl), staged(pi::FileKind::ThreeMf)}));
    CHECK(pi::needs_dialog(true, {staged(pi::FileKind::Zip)}));
}

TEST_CASE("plugin import API: refused contexts never stage, ask or load", "[PluginImport]")
{
    Fixture        fx;
    const fs::path a = fx.stl("a.stl");

    SECTION("a bad call is a ValueError, not a refusal")
    {
        pi::ImportCall c = fx.call({a});
        c.args           = json{{"paths", "a.stl"}};
        const auto o     = fx.run(c);
        CHECK_FALSE(o.ok);
        CHECK(o.error.rfind("bad import_files call:", 0) == 0);
    }
    SECTION("while the plugin is loading")
    {
        pi::ImportCall c = fx.call({a});
        c.during_load    = true;
        CHECK(refused(fx.run(c), "loaded"));
    }
    SECTION("in a slicing step (D10)")
    {
        pi::ImportCall c  = fx.call({a});
        c.may_block_on_ui = false;
        CHECK(refused(fx.run(c), "slicing step"));
    }
    SECTION("imports revoked on the card: no dialog")
    {
        std::string error;
        REQUIRE(plugin_trust::set_import_access("Import_Api", "1.0", false, error));
        CHECK(refused(fx.run(fx.call({a})), "turned off"));
    }
    SECTION("no plater")
    {
        fx.ui.st.has_plater = false;
        CHECK(refused(fx.run(fx.call({a})), "no plate"));
    }
    SECTION("preview mode")
    {
        fx.ui.st.preview_only = true;
        CHECK(refused(fx.run(fx.call({a})), "preview"));
    }
    SECTION("hidden window (hub or phone-driven instance)")
    {
        fx.ui.st.window_shown = false;
        CHECK(refused(fx.run(fx.call({a})), "window"));
    }
    SECTION("another dialog stays open past the wait")
    {
        fx.ui.st.modal_open = true;
        CHECK(refused(fx.run(fx.call({a})), "dialog"));
    }
    SECTION("a file outside the plugin's storage folder is skipped, never asked about")
    {
        const fs::path outside = fx.data.dir / "model_downloads" / "x.stl";
        write_bytes(outside, binary_stl(2));
        const auto o = fx.run(fx.call({outside}));
        REQUIRE(o.ok);
        CHECK(o.value["imported"].empty());
        CHECK(o.value["skipped"].size() == 1);
    }
    CHECK(fx.ui.asks == 0);
    CHECK(fx.ui.loads == 0);
    CHECK(fx.kept_files() == 0);
}

TEST_CASE("plugin import API: in-process slicing steps are marked per thread", "[PluginImport]")
{
    CHECK_FALSE(pi::ScopedSlicingStep::active());
    {
        pi::ScopedSlicingStep outer;
        CHECK(pi::ScopedSlicingStep::active());
        {
            pi::ScopedSlicingStep inner;
            CHECK(pi::ScopedSlicingStep::active());
        }
        CHECK(pi::ScopedSlicingStep::active());
        bool other_thread = true;
        std::thread([&] { other_thread = pi::ScopedSlicingStep::active(); }).join();
        CHECK_FALSE(other_thread);
    }
    CHECK_FALSE(pi::ScopedSlicingStep::active());
}

TEST_CASE("plugin import API: consent, always allow and a new version", "[PluginImport]")
{
    Fixture        fx;
    const fs::path a = fx.stl("a.stl");

    // First call: the dialog, Cancel. Nothing is kept, nothing is loaded, the reply says so.
    auto o = fx.run(fx.call({a}));
    REQUIRE(o.ok);
    CHECK(o.value["cancelled"] == true);
    CHECK(o.value["imported"].empty());
    CHECK(fx.ui.asks == 1);
    CHECK(fx.ui.last_request.offer_always_allow);
    CHECK(fx.ui.last_request.plugin_name == "Import API");
    CHECK(fx.ui.loads == 0);
    CHECK(fx.kept_files() == 0);
    CHECK(fx.staged_files() == 0);
    CHECK(fs::exists(a)); // the plugin's own file is left alone

    // Import, without "always allow": loaded after the question, still asked next time.
    fx.ui.answer.import = true;
    o                   = fx.run(fx.call({a}));
    REQUIRE(o.ok);
    CHECK(o.value["imported"] == json::array({"a.stl"}));
    CHECK(o.value["cancelled"] == false);
    CHECK(fx.ui.asks == 2);
    REQUIRE(fx.ui.loads == 1);
    CHECK(fx.ui.last_load.asked);
    REQUIRE(fx.ui.last_load.files.size() == 1);
    CHECK(fx.ui.last_load.files[0].string().find((fx.imports.root() / "Import_Api").string()) == 0);
    CHECK(fs::exists(fx.ui.last_load.files[0]));
    CHECK(plugin_trust::import_access("Import_Api", "1.0") == LanAccess::Unknown);

    // "Always allow": stored for this version.
    fx.ui.answer.always_allow = true;
    o                         = fx.run(fx.call({a}));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 3);
    CHECK(plugin_trust::import_access("Import_Api", "1.0") == LanAccess::Allowed);

    // Now an STL / STEP / OBJ batch loads without the dialog, and the load carries the Undo.
    const fs::path step = fx.file("b.step", "ISO-10303-21;\nHEADER;\nENDSEC;\n");
    const fs::path obj  = fx.file("c.obj", "v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n");
    o                   = fx.run(fx.call({a, step, obj}));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 3);
    CHECK_FALSE(fx.ui.last_load.asked);
    CHECK(o.value["imported"].size() == 3);

    // A 3MF or a ZIP is still asked about, without the "always allow" box.
    const fs::path tmf = fx.file("d.3mf", zip_bytes());
    o                  = fx.run(fx.call({tmf}));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 4);
    CHECK_FALSE(fx.ui.last_request.offer_always_allow);
    const fs::path zip = fx.file("e.zip", zip_bytes());
    o                  = fx.run(fx.call({a, zip}));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 5);

    // An update asks again.
    o = fx.run(fx.call({a}, "1.1"));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 6);
    CHECK(fx.ui.last_request.offer_always_allow);

    // Revoke on the card: refused without a dialog; "Ask before imports" brings the question back.
    std::string error;
    REQUIRE(plugin_trust::set_import_access("Import_Api", "1.0", false, error));
    CHECK(refused(fx.run(fx.call({a})), "turned off"));
    CHECK(fx.ui.asks == 6);
    REQUIRE(plugin_trust::clear_import_access("Import_Api", error));
    fx.ui.answer.always_allow = false;
    REQUIRE(fx.run(fx.call({a})).ok);
    CHECK(fx.ui.asks == 7);
}

TEST_CASE("plugin import API: how a single 3MF lands is EdgeSlicer's choice (D7)", "[PluginImport]")
{
    Fixture        fx;
    const fs::path tmf = fx.file("model.3mf", zip_bytes());
    const fs::path a   = fx.stl("a.stl");
    fx.ui.answer.import = true;

    SECTION("one 3MF: the project choices are offered")
    {
        fx.ui.has_settings = true;
        fx.ui.answer.mode  = pi::ProjectMode::GeometryWithObjectSettings;
        REQUIRE(fx.run(fx.call({tmf})).ok);
        CHECK(fx.ui.last_request.offer_open_project);
        CHECK(fx.ui.last_request.project_has_settings);
        CHECK(fx.ui.last_load.mode == pi::ProjectMode::GeometryWithObjectSettings);
    }
    SECTION("object settings cannot be picked when the 3MF has none")
    {
        fx.ui.answer.mode = pi::ProjectMode::GeometryWithObjectSettings;
        REQUIRE(fx.run(fx.call({tmf})).ok);
        CHECK_FALSE(fx.ui.last_request.project_has_settings);
        CHECK(fx.ui.last_load.mode == pi::ProjectMode::GeometryOnly);
    }
    SECTION("open as project only for exactly one 3MF")
    {
        fx.ui.answer.mode = pi::ProjectMode::OpenAsProject;
        REQUIRE(fx.run(fx.call({tmf, a})).ok);
        CHECK_FALSE(fx.ui.last_request.offer_open_project);
        CHECK(fx.ui.last_load.mode == pi::ProjectMode::GeometryOnly);
        REQUIRE(fx.ui.last_load.kinds.size() == 2);
        CHECK(fx.ui.last_load.kinds[0] == pi::FileKind::ThreeMf);
        CHECK(fx.ui.last_load.kinds[1] == pi::FileKind::Stl);
    }
    SECTION("open as project for one 3MF")
    {
        fx.ui.answer.mode = pi::ProjectMode::OpenAsProject;
        REQUIRE(fx.run(fx.call({tmf})).ok);
        CHECK(fx.ui.last_load.mode == pi::ProjectMode::OpenAsProject);
    }
}

TEST_CASE("plugin import API: skipped files and nothing usable", "[PluginImport]")
{
    Fixture        fx;
    const fs::path a       = fx.stl("a.stl");
    const fs::path script  = fx.file("run.py", "print(1)\n");
    const fs::path fake3mf = fx.file("fake.3mf", "not a zip at all");
    fx.ui.answer.import    = true;

    auto o = fx.run(fx.call({script, fake3mf}));
    REQUIRE(o.ok);
    CHECK(o.value["imported"].empty());
    CHECK(o.value["skipped"].size() == 2);
    CHECK(o.value["cancelled"] == false);
    CHECK(fx.ui.asks == 0); // nothing to ask about
    CHECK(fx.ui.loads == 0);

    o = fx.run(fx.call({a, script}));
    REQUIRE(o.ok);
    CHECK(o.value["imported"] == json::array({"a.stl"}));
    REQUIRE(o.value["skipped"].size() == 1);
    CHECK(o.value["skipped"][0]["name"] == "run.py");
    CHECK_FALSE(o.value["skipped"][0]["reason"].get<std::string>().empty());
    CHECK(fx.ui.last_request.skipped.size() == 1); // the dialog lists them too

    SECTION("a failed load is reported, not swallowed")
    {
        fx.ui.load_ok = false;
        o             = fx.run(fx.call({a}));
        CHECK_FALSE(o.ok);
        CHECK(o.error.find("fake load failed") != std::string::npos);
    }
}

TEST_CASE("plugin import API: import decisions live next to the network ones and leave them alone", "[PluginImport]")
{
    ScopedDataDir data("plugin-import-trust");
    std::string   error;
    REQUIRE(plugin_trust::set_lan_access("P", "1.0", true, error));
    REQUIRE(plugin_trust::set_localhost_access("P", "1.0", false, error));
    CHECK(plugin_trust::import_access("P", "1.0") == LanAccess::Unknown);

    REQUIRE(plugin_trust::set_import_access("P", "1.0", true, error));
    CHECK(plugin_trust::import_access("P", "1.0") == LanAccess::Allowed);
    CHECK(plugin_trust::import_access("P", "1.1") == LanAccess::Unknown);
    CHECK(plugin_trust::import_access("Q", "1.0") == LanAccess::Unknown);
    CHECK(plugin_trust::lan_access("P", "1.0") == LanAccess::Allowed);
    CHECK(plugin_trust::localhost_access("P", "1.0") == LanAccess::Denied);

    REQUIRE(plugin_trust::set_import_access("P", "1.0", false, error));
    CHECK(plugin_trust::import_access("P", "1.0") == LanAccess::Denied);
    REQUIRE(plugin_trust::clear_import_access("P", error));
    CHECK(plugin_trust::import_access("P", "1.0") == LanAccess::Unknown);
    CHECK(plugin_trust::lan_access("P", "1.0") == LanAccess::Allowed);
    CHECK(plugin_trust::localhost_access("P", "1.0") == LanAccess::Denied);

    // Clearing the network decisions leaves the import one.
    REQUIRE(plugin_trust::set_import_access("P", "1.0", true, error));
    REQUIRE(plugin_trust::clear_lan_access("P", error));
    CHECK(plugin_trust::import_access("P", "1.0") == LanAccess::Allowed);
}

TEST_CASE("plugin import API: kept imports are hidden from plugins, even with full access", "[PluginImport]")
{
    ScopedDataDir     data("plugin-import-hidden");
    ScopedImportsRoot imports("hidden");
    const fs::path    kept = imports.root() / "Import_Api" / "model_20261202" / "a.stl";
    write_bytes(kept, binary_stl(2));
    CHECK(PluginAuditManager::instance().is_denied_path(kept));
    CHECK(PluginHostUi::path_visible_to_plugin("Import_Api", kept.string()).empty());
    CHECK(PluginAuditManager::instance().is_denied_path(pi::staging_root() / "batch" / "a.stl"));
}

TEST_CASE("plugin import API: opening a 3MF as the project still meets the untrusted-settings guard", "[PluginImport]")
{
    // OpenAsProject goes through Plater::load_project, whose LoadConfig path runs
    // guard_untrusted_settings: post-processing from a downloaded 3MF is listed there.
    DynamicPrintConfig cfg;
    // A downloaded project must not switch on a pipeline plugin either (SettingRisk::RunsPlugins).
    cfg.set_key_value("post_process", new ConfigOptionStrings({"C:/evil/run.exe"}));
    cfg.set_key_value("slicing_pipeline_plugin", new ConfigOptionStrings({"Import_Api:Step"}));
    const auto found = untrusted::find_untrusted_settings(cfg, "model.3mf", untrusted::TrustedValues{});
    bool       post = false, plugin = false;
    for (const auto& f : found) {
        post   = post || f.key == "post_process";
        plugin = plugin || (f.key == "slicing_pipeline_plugin" && f.risk == untrusted::SettingRisk::RunsPlugins);
    }
    CHECK(post);
    CHECK(plugin);
}

TEST_CASE("plugin import API: the host RPC route serves a registered plugin", "[PluginImport][PluginIpc][Python]")
{
    struct ScopedPluginManager
    {
        ScopedDataDir python_data_dir{"plugin-import-api-python"};
        bool          initialized = PluginManager::instance().initialize();
        ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
    } plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());

    Fixture        fx;
    const fs::path plugin_dir = fx.data.plugins_dir() / "Import_Api";
    write_bytes(plugin_dir / "Import_Api.py", "# /// script\n# requires-python = \">=3.12\"\n# requires-orca-api = \"1.0.0\"\n#\n"
                                              "# [tool.orcaslicer.plugin]\n# name = \"Import API\"\n# version = \"1.0\"\n"
                                              "# type = \"script\"\n# ///\nimport orca\n"
                                              "class Cap(orca.script.ScriptPluginCapabilityBase):\n    def get_name(self):\n        return 'Cap'\n"
                                              "    def execute(self):\n        return orca.ExecutionResult.success('')\n"
                                              "@orca.plugin\nclass Pkg(orca.base):\n    def register_capabilities(self):\n"
                                              "        orca.register_capability(Cap)\n");
    PluginManager::instance().discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test("Import_Api", error));
    // Only a plugin that is switched on may add files.
    PluginManager::instance().load_plugin("Import_Api", /*skip_deps=*/true);
    REQUIRE(PluginManager::instance().wait_for_plugin_load("Import_Api", std::chrono::seconds(150), error));

    plugin_ipc::HostCall call;
    call.plugin_key = "Import_Api";
    call.method     = pi::k_method_downloads_dir;
    {
        // Outside the plugin's own run: refused.
        CHECK_FALSE(plugin_ipc::handle_host_call(call).ok);
    }
    ScopedPluginAuditContext audit("Import_Api");
    auto downloads = plugin_ipc::handle_host_call(call);
    REQUIRE(downloads.ok);
    const fs::path dir = fs::path(downloads.value.at("path").get<std::string>());
    CHECK(fs::is_directory(dir));
    CHECK(dir.filename() == "downloads");
    CHECK(dir.parent_path() == fs::path(PluginManager::instance().get_storage_dir("Import_Api")));

    const fs::path a = dir / "a.stl";
    write_bytes(a, binary_stl(2));
    call.method         = pi::k_method_import_files;
    call.args           = json{{"paths", {a.string()}}, {"title", "Test"}};
    fx.ui.answer.import = true;
    pi::ImportGate::instance().reset_for_testing();
    auto imported = plugin_ipc::handle_host_call(call);
    REQUIRE(imported.ok);
    CHECK(imported.value["imported"] == json::array({"a.stl"}));
    CHECK(fx.ui.last_request.title == "Test");
    CHECK(fx.ui.loads == 1);

    // The job's "may block on the UI" flag reaches the refusal (a slicing step).
    call.may_block_on_ui = false;
    pi::ImportGate::instance().reset_for_testing();
    const auto refused_step = plugin_ipc::handle_host_call(call);
    CHECK_FALSE(refused_step.ok);
    // The prefix survives the reply, so the helper raises PermissionError, not RuntimeError.
    CHECK(refused_step.error.rfind(pi::k_refused_prefix, 0) == 0);
    CHECK(refused_step.error.find("slicing step") != std::string::npos);
    call.may_block_on_ui = true;

    // The in-process binding: orca.host.plater().import_files, its errors and its reply.
    // orca.host.plater() and host.plater.state without a wx application.
    host_bindings::set_plater_for_testing(true);
    struct ResetSeam
    {
        ~ResetSeam() { host_bindings::set_plater_for_testing(false); }
    } reset_seam;
    py::gil_scoped_acquire gil;
    (void) PythonPluginBridge::instance();
    py::dict scope;
    scope["orca"]   = py::module_::import("orca");
    scope["a_path"] = a.string();
    pi::ImportGate::instance().reset_for_testing();
    py::exec(R"PY(
import pathlib
assert hasattr(orca.host.Plater, "import_files")
p = orca.host.plater()
r = p.import_files([pathlib.Path(a_path)], title="From Python", source="https://example.com/m/1")
assert r == {"imported": ["a.stl"], "skipped": [], "cancelled": False}, r

def raises(exc, fn):
    try:
        fn()
    except exc as e:
        return str(e)
    raise AssertionError("no " + exc.__name__)

raises(TypeError, lambda: p.import_files(a_path))        # a bare str is not a list of paths
raises(TypeError, lambda: p.import_files([b"a.stl"]))    # bytes paths are refused
raises(TypeError, lambda: p.import_files([a_path], title=3))
assert "empty" in raises(ValueError, lambda: p.import_files([]))
)PY",
             scope);
    CHECK(fx.ui.last_request.title == "From Python");
    CHECK(fx.ui.last_request.source == "https://example.com/m/1");

    // Revoked on the card: PermissionError with the reason, no dialog.
    PluginDescriptor descriptor;
    REQUIRE(PluginManager::instance().try_get_plugin_descriptor("Import_Api", descriptor));
    REQUIRE(plugin_trust::set_import_access("Import_Api", descriptor.version, false, error));
    const int asks = fx.ui.asks;
    pi::ImportGate::instance().reset_for_testing();
    py::exec(R"PY(
try:
    orca.host.plater().import_files([a_path])
    raise AssertionError("no PermissionError")
except PermissionError as e:
    assert "turned off" in str(e), str(e)
)PY",
             scope);
    CHECK(fx.ui.asks == asks);
}

namespace {

const char* const k_hosted_probe = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Import Hosted"
# type = "script"
# ///
import os
import orca

def attempt(fn):
    try:
        return "ok:" + str(fn())
    except Exception as e:
        return type(e).__name__ + ":" + str(e)

class Probe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "ImportProbe"
    def execute(self):
        d = orca.host.plugin.downloads_dir()
        stl = os.path.join(d, "a.stl")
        with open(stl, "wb") as f:
            f.write(b"h" * 80 + (2).to_bytes(4, "little") + b"a" * 100)
        data = os.path.dirname(os.path.dirname(os.path.dirname(orca.host.plugin.storage())))
        parts = [
            "dl=" + os.path.basename(d),
            "feature=" + str(hasattr(orca.host.Plater, "import_files")),
            "import=" + attempt(lambda: orca.host.plater().import_files([stl], title="Hosted")["imported"]),
            "d9=" + attempt(lambda: open(os.path.join(data, "model_downloads", "x.stl"), "wb")),
        ]
        return orca.ExecutionResult.success("|".join(parts))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(Probe)
)PY";

ScriptCompletion run_hosted_probe(PluginManager& manager, const std::string& plugin_key)
{
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    done = false;
    ScriptCompletion        completion;
    auto launch = manager.launch_script_capability(plugin_key, "ImportProbe", [&](const ScriptCompletion& c) {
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

std::string probe_field(const std::string& message, const std::string& key)
{
    const std::string text = "|" + message;
    const std::string tag  = "|" + key + "=";
    const auto        at   = text.find(tag);
    if (at == std::string::npos)
        return "<missing>";
    const auto end = text.find('|', at + 1);
    return text.substr(at + tag.size(), end == std::string::npos ? std::string::npos : end - at - tag.size());
}

} // namespace

TEST_CASE("plugin import API: a hosted plugin downloads into its storage and imports from there", "[PluginImport][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    struct ScopedPluginManager
    {
        ScopedDataDir python_data_dir{"plugin-import-hosted-python"};
        bool          initialized = PluginManager::instance().initialize();
        ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
    } plugin_system;
    if (!plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    struct HelperImport
    {
        HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
        ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
    } helper_import;

    Fixture        fx;
    const fs::path plugin_dir = fx.data.plugins_dir() / "Import_Hosted";
    write_bytes(plugin_dir / "Import_Hosted.py", k_hosted_probe);
    fs::create_directories(fx.data.dir / "model_downloads");
    PluginAuditManager::instance().add_global_allowed_root(data_dir()); // as install_hook does in the app
    PluginManager& manager = PluginManager::instance();
    manager.discover_plugins(/*async=*/false, /*clear=*/true);
    std::string error;
    REQUIRE(approve_plugin_for_test("Import_Hosted", error));
    manager.load_plugin("Import_Hosted", /*skip_deps=*/true);
    REQUIRE(manager.wait_for_plugin_load("Import_Hosted", std::chrono::seconds(150), error));

    // orca.host.plater() and host.plater.state without a wx application.
    host_bindings::set_plater_for_testing(true);
    struct ResetSeam
    {
        ~ResetSeam() { host_bindings::set_plater_for_testing(false); }
    } reset_seam;

    fx.ui.answer.import = true;
    ScriptCompletion probe = run_hosted_probe(manager, "Import_Hosted");
    INFO(probe.error);
    INFO(probe.result.message);
    REQUIRE(probe.error.empty());
    CHECK(probe_field(probe.result.message, "dl") == "downloads");
    CHECK(probe_field(probe.result.message, "feature") == "True");
    CHECK(probe_field(probe.result.message, "import") == "ok:['a.stl']");
    CHECK(fx.ui.last_request.title == "Hosted");
    CHECK(fx.ui.loads == 1);
    // D9: the write outside the storage folder is refused with the hint that names it.
    const std::string d9 = probe_field(probe.result.message, "d9");
    CHECK(d9.rfind("PermissionError:", 0) == 0);
    CHECK(d9.find("orca.host.plugin.storage()") != std::string::npos);
    CHECK_FALSE(fs::exists(fx.data.dir / "model_downloads" / "x.stl"));

    // Revoked: the helper gets PermissionError (not RuntimeError), and no dialog opens.
    PluginDescriptor descriptor;
    REQUIRE(manager.try_get_plugin_descriptor("Import_Hosted", descriptor));
    REQUIRE(plugin_trust::set_import_access("Import_Hosted", descriptor.version, false, error));
    pi::ImportGate::instance().reset_for_testing();
    const int asks = fx.ui.asks;
    probe          = run_hosted_probe(manager, "Import_Hosted");
    INFO(probe.result.message);
    CHECK(probe_field(probe.result.message, "import").rfind("PermissionError:", 0) == 0);
    CHECK(fx.ui.asks == asks);
}

TEST_CASE("plugin import API: an unconfined plugin is not asked, but a turned-off card and 3MF checks stay", "[PluginImport][PluginUnconfined]")
{
    // Unsandboxed mode (design 2.5): consent is treated as given; content checks stay.
    Fixture        fx;
    const fs::path a = fx.stl("a.stl");

    pi::ImportCall unconfined = fx.call({a});
    unconfined.unconfined     = true;
    auto o                    = fx.run(unconfined);
    REQUIRE(o.ok);
    CHECK(o.value["imported"] == json::array({"a.stl"}));
    CHECK(fx.ui.asks == 0);
    REQUIRE(fx.ui.loads == 1);
    CHECK_FALSE(fx.ui.last_load.asked);
    // Nothing is stored: the same plugin back in the sandbox is asked again.
    CHECK(plugin_trust::import_access("Import_Api", "1.0") == LanAccess::Unknown);
    o = fx.run(fx.call({a}));
    REQUIRE(o.ok);
    CHECK(fx.ui.asks == 1);

    // A 3MF is still asked about (how its settings land is a content check).
    pi::ImportCall tmf = fx.call({fx.file("d.3mf", zip_bytes())});
    tmf.unconfined     = true;
    REQUIRE(fx.run(tmf).ok);
    CHECK(fx.ui.asks == 2);

    // "Turned off" on the card is honoured in the mode too.
    std::string error;
    REQUIRE(plugin_trust::set_import_access("Import_Api", "1.0", false, error));
    CHECK(refused(fx.run(unconfined), "turned off"));
    CHECK(fx.ui.asks == 2);
    REQUIRE(plugin_trust::clear_import_access("Import_Api", error));

    // Refused contexts stay refused.
    pi::ImportCall loading = unconfined;
    loading.during_load    = true;
    CHECK_FALSE(fx.run(loading).ok);
    pi::ImportCall slicing   = unconfined;
    slicing.may_block_on_ui  = false;
    CHECK_FALSE(fx.run(slicing).ok);
}
