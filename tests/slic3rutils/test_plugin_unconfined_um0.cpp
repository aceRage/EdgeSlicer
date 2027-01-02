// UM-0 of the "run without the sandbox" design (tests/design_plugins_unsandboxed_mode.md, owner
// accepted D1-D18 on 2026-12-05). Nothing here adds the mode. These cases pin what UM-1 builds on
// and record what a plain (non-AppContainer) edge-plugin-host spawn gets today:
//   - the host RPC method set, so a sandboxed plugin has no host call that changes trust or settings;
//   - what the first-start data-folder migration carries over (every key of the .conf, trust.json);
//   - that the plugin tree hash is content-only, so a hash-bound choice survives that migration;
//   - Windows: a plain helper spawn (test-only EDGE_PLUGIN_SANDBOX=0) gets a normal user token, no
//     ACE or AppContainer profile, and several can live together; and what a plain spawn does to a
//     live sandboxed helper's grant session today (UM-1 must change it).
// The spawn cases print WARN lines with the measured facts; the PR body quotes them.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <common_func/common_func.hpp>
#include <libslic3r/DataDirMigration.hpp>
#include <libslic3r/Utils.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginHostRpc.hpp>
#include <slic3r/plugin/ipc/PluginIpcProtocol.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/cstdlib.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <psapi.h>
#include <sddl.h>
#include <aclapi.h>
#include <boost/nowide/convert.hpp>
#endif

using namespace Slic3r;
namespace fs = boost::filesystem;

namespace {

void write_file(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    boost::nowide::ofstream out(path.string().c_str(), std::ios::binary | std::ios::trunc);
    out << text;
}

std::string read_file(const fs::path& path)
{
    boost::nowide::ifstream in(path.string().c_str(), std::ios::binary);
    std::ostringstream      buf;
    buf << in.rdbuf();
    return buf.str();
}

} // namespace

// ---- Invariant: a sandboxed plugin has no host call that changes trust, grants or settings -------

TEST_CASE("UM-0: the host RPC method set is pinned and none of it changes trust or settings", "[PluginUnconfined][um0]")
{
    // Adding a method here is a security review: it must not reach trust.json, the app config,
    // the sandbox spec or the "run without the sandbox" choice (design 6.3).
    const std::vector<std::string> expected = {
        "host.app_info",
        "host.capability.config",     // the caller's own capability config only
        "host.files.make_folder",     // the user's folders: a question first, checked again (PluginUserFiles)
        "host.files.open",
        "host.files.project_copied",  // where the plugin wrote it, so that a copy in its storage is removed after it
        "host.files.project_copy",    // a copy of the open project, without logins, after a question
        "host.files.remove",
        "host.files.rename",
        "host.files.slice_list",      // the open project's sliced files, read only, with the permission
        "host.files.slice_open",
        "host.files.stat",
        "host.gl_info",
        "host.model",
        "host.model.mesh",
        "host.net.localhost_http",    // relay, checked again in full
        "host.net.localhost_stage",
        "host.open.path",
        "host.open.reveal",
        "host.open.url",
        "host.plater.import_files",
        "host.plater.state",
        "host.plugin.downloads_dir",
        "host.plugin.storage",
        "host.preset.begin_update",   // user presets only, consent-gated, secrets refused
        "host.preset.commit",
        "host.preset_bundle",
        "host.preset_bundle.preset",
        "host.ui.close",
        "host.ui.create_dock_panel",
        "host.ui.create_window",
        "host.ui.hide",
        "host.ui.is_open",
        "host.ui.message",
        "host.ui.notify",
        "host.ui.page_post",
        "host.ui.post",
        "host.ui.progress",
        "host.ui.show",
        "plugin.request_permissions", // during import only; audit grants, never the OS sandbox
    };
    const std::vector<std::string> actual = plugin_ipc::host_rpc_methods_for_testing();
    CHECK(actual == expected);

    for (const std::string& m : actual) {
        INFO("method " << m);
        CHECK(m.find("trust") == std::string::npos);
        CHECK(m.find("sandbox") == std::string::npos);
        CHECK(m.find("pref") == std::string::npos);
        CHECK(m.find("app_config") == std::string::npos);
        CHECK(m.find("grant") == std::string::npos);
    }

    // Names a plugin might try are refused before any handler runs.
    const std::vector<std::string> forged = {"host.trust.set_unconfined", "host.sandbox.disable", "host.preferences.set",
                                             "host.app_config.set",       "plugin.set_unconfined", "host.ui.unconfined"};
    for (size_t i = 0; i < forged.size(); ++i) {
        DYNAMIC_SECTION("forged method " << i << " " << forged[i])
        {
            plugin_ipc::HostCall call;
            call.plugin_key                   = "um0.probe";
            call.method                       = forged[i];
            const plugin_ipc::HostResult res = plugin_ipc::handle_host_call(call);
            CHECK_FALSE(res.ok);
            CHECK(res.error.find("unknown host method") != std::string::npos);
        }
    }
}

// ---- Open check: which keys the first-start data-folder migration copies -------------------------

TEST_CASE("UM-0: the data-folder migration copies the whole .conf and trust.json verbatim", "[PluginUnconfined][um0][migration]")
{
    if (const char* legacy = std::getenv("EDGESLICER_LEGACY_DATA_PARENT"); legacy && *legacy)
        SKIP("EDGESLICER_LEGACY_DATA_PARENT is set in this environment");

    ScopedTemporaryDir parent_dir("um0-migrate");
    const fs::path     parent  = parent_dir.path();
    const std::string  legacy  = legacy_data_dir_names().front();
    const fs::path     old_dir = parent / legacy;
    const fs::path     new_dir = parent / "EdgeSlicerNew";

    // Plugin preferences as AppConfig stores them, plus a would-be global key for the mode.
    const std::string conf = "{\n    \"app\": {\n        \"enable_python_plugins\": \"1\",\n"
                             "        \"python_plugins_allow_unsigned\": \"0\",\n"
                             "        \"python_plugins_allow_unconfined\": \"1\"\n    }\n}\n# MD5 checksum 00\n";
    const std::string trust = "{\"pins\":[],\"unsandboxed\":[{\"plugin_key\":\"a\",\"sha256\":\"ab\"}]}";
    write_file(old_dir / (legacy + ".conf"), conf);
    write_file(old_dir / "orca_plugins" / "trust.json", trust);
    write_file(old_dir / "log" / "old.log", "x");
    write_file(old_dir / "hub" / "hub.json", "{}");

    const DataDirMigrationResult res = migrate_data_dir(parent.string(), new_dir.string());
    INFO("error: " << res.error);
    REQUIRE(res.error.empty());
    REQUIRE(res.ran);
    CHECK(res.legacy_key == legacy);

    // The .conf is renamed to the app key and copied whole: no key filter, so every plugin
    // preference (and a future global "allow without the sandbox" key) keeps its old value.
    const fs::path new_conf = new_dir / (std::string(SLIC3R_APP_KEY) + ".conf");
    REQUIRE(fs::exists(new_conf));
    CHECK(read_file(new_conf) == conf);
    CHECK(read_file(new_dir / "orca_plugins" / "trust.json") == trust);
    // The only things left behind.
    CHECK_FALSE(fs::exists(new_dir / "log" / "old.log"));
    CHECK_FALSE(fs::exists(new_dir / "hub" / "hub.json"));
    // The old folder is left as it was.
    CHECK(read_file(old_dir / (legacy + ".conf")) == conf);

    // It never runs twice: the new folder is in use now.
    const DataDirMigrationResult again = migrate_data_dir(parent.string(), new_dir.string());
    CHECK_FALSE(again.ran);
    CHECK(again.skipped_new_exists);
}

TEST_CASE("UM-0: the plugin tree hash is content-only, so a copied plugin keeps its hash", "[PluginUnconfined][um0][PluginTrust]")
{
    ScopedTemporaryDir tmp("um0-treehash");
    const fs::path     a = tmp.path() / "old" / "orca_plugins" / "Probe";
    const fs::path     b = tmp.path() / "new" / "orca_plugins" / "Probe";
    write_file(a / "Probe.py", "import orca\n");
    write_file(a / "pkg" / "data.txt", "data");
    write_file(b / "Probe.py", "import orca\n");
    write_file(b / "pkg" / "data.txt", "data");

    std::string       error;
    const std::string ha = plugin_trust::sha256_plugin_tree(a, error);
    INFO("hash error: " << error);
    REQUIRE_FALSE(ha.empty());
    CHECK(plugin_trust::sha256_plugin_tree(b, error) == ha);

    // Any file change gives another hash (a hash-bound choice drops back to sandboxed).
    write_file(b / "pkg" / "data.txt", "data2");
    CHECK(plugin_trust::sha256_plugin_tree(b, error) != ha);
}

// ---- Open check: a plain (non-AppContainer) helper spawn on Windows ------------------------------

#ifdef _WIN32
namespace {

std::string unique_key(const char* stem)
{
    plugin_ipc::set_test_only_plugin_keys_for_testing(true);
    static std::atomic<unsigned> seq{0};
    return std::string("test.um0.") + stem + "." + std::to_string(::GetCurrentProcessId()) + "." +
           std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + "." +
           std::to_string(static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
}

struct TestKeysOff
{
    ~TestKeysOff() { plugin_ipc::set_test_only_plugin_keys_for_testing(false); }
};

// The test-only override that makes spawn_host skip the AppContainer (EDGE_PLUGIN_SANDBOX=0).
struct PlainSpawnOverride
{
    std::unique_ptr<ScopedEnvVar> env;
    PlainSpawnOverride()
    {
        plugin_ipc::set_allow_helper_env_overrides_for_testing(true);
        env = std::make_unique<ScopedEnvVar>(plugin_ipc::k_env_sandbox_disable, "0");
    }
    ~PlainSpawnOverride()
    {
        env.reset();
        plugin_ipc::set_allow_helper_env_overrides_for_testing(false);
    }
};

plugin_ipc::SandboxSpec probe_spec(const ScopedDataDir& data, const std::string& key)
{
    fs::create_directories(data.plugins_dir());
    plugin_ipc::SandboxSpec spec = plugin_ipc::make_sandbox_spec(key, {});
    spec.plugin_key              = key;
    spec.python_home             = PythonInterpreter::bundled_python_home();
    spec.plugin_root             = data.plugins_dir().string();
    spec.data_dir                = data.dir.string();
    return spec;
}

bool spawn_and_handshake(plugin_ipc::SpawnedHost& host, const plugin_ipc::SandboxSpec& spec, plugin_ipc::SandboxReport& report,
                         std::string& error)
{
    if (!plugin_ipc::spawn_host(host, spec, error))
        return false;
    nlohmann::json hello = {
        {"type", plugin_ipc::k_type_hello},     {"protocol_version", plugin_ipc::k_protocol_version},
        {"data_dir", data_dir()},               {"resources_dir", resources_dir()},
        {"sandbox", plugin_ipc::sandbox_spec_to_json(spec)},
    };
    nlohmann::json reply;
    if (!host.channel.write_json(hello, plugin_ipc::k_handshake_timeout_ms, error) ||
        !host.channel.read_json(reply, plugin_ipc::k_handshake_timeout_ms, error)) {
        plugin_ipc::enrich_host_error(host, error);
        return false;
    }
    if (reply.value("type", std::string()) != plugin_ipc::k_type_hello_ok || !reply.contains("sandbox")) {
        error = "unexpected handshake reply: " + reply.dump();
        return false;
    }
    report = plugin_ipc::sandbox_report_from_json(reply["sandbox"]);
    return true;
}

bool token_is_appcontainer(HANDLE process)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(process, TOKEN_QUERY, &token))
        return true; // cannot tell: treat as the unexpected answer
    DWORD      is_ac = 0;
    DWORD      len   = 0;
    const BOOL ok    = ::GetTokenInformation(token, TokenIsAppContainer, &is_ac, sizeof(is_ac), &len);
    ::CloseHandle(token);
    return !ok || is_ac != 0;
}

DWORD token_integrity_rid(HANDLE process)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(process, TOKEN_QUERY, &token))
        return 0;
    DWORD len = 0;
    ::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &len);
    DWORD rid = 0;
    if (len > 0) {
        std::vector<unsigned char> buf(len);
        if (::GetTokenInformation(token, TokenIntegrityLevel, buf.data(), len, &len)) {
            const auto* label = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(buf.data());
            rid = *::GetSidSubAuthority(label->Label.Sid, static_cast<DWORD>(*::GetSidSubAuthorityCount(label->Label.Sid) - 1));
        }
    }
    ::CloseHandle(token);
    return rid;
}

bool window_station_is_visible()
{
    USEROBJECTFLAGS flags{};
    if (!::GetUserObjectInformationW(::GetProcessWindowStation(), UOI_FLAGS, &flags, sizeof(flags), nullptr))
        return true;
    return (flags.dwFlags & WSF_VISIBLE) != 0;
}

bool path_has_ace_for(const std::string& path, PSID sid)
{
    const std::wstring   wide = boost::nowide::widen(path);
    PACL                 dacl = nullptr;
    PSECURITY_DESCRIPTOR sd   = nullptr;
    if (::GetNamedSecurityInfoW(const_cast<LPWSTR>(wide.c_str()), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl,
                                nullptr, &sd) != ERROR_SUCCESS)
        return false;
    bool                 found = false;
    ACL_SIZE_INFORMATION info{};
    if (dacl != nullptr && ::GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
        for (DWORD i = 0; i < info.AceCount && !found; ++i) {
            LPVOID ace = nullptr;
            if (!::GetAce(dacl, i, &ace) || ace == nullptr)
                continue;
            if (static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE)
                continue;
            found = ::EqualSid(reinterpret_cast<PSID>(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart), sid) != FALSE;
        }
    }
    if (sd)
        ::LocalFree(sd);
    return found;
}

bool still_running(const plugin_ipc::SpawnedHost& host)
{
    return host.process != nullptr && ::WaitForSingleObject(static_cast<HANDLE>(host.process), 0) == WAIT_TIMEOUT;
}

} // namespace

TEST_CASE("UM-0: a plain helper spawn gets a normal user token and no grant session", "[PluginUnconfined][um0][windows][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (PythonInterpreter::bundled_python_home().empty())
        SKIP("bundled Python not found");

    TestKeysOff        keys_off;
    ScopedDataDir      data("um0-plain");
    const std::string  key  = unique_key("Plain");
    auto               spec = probe_spec(data, key);
    PlainSpawnOverride plain;

    DWORD session = 0;
    ::ProcessIdToSessionId(::GetCurrentProcessId(), &session);
    WARN("UM-0 context: session " << session << ", visible window station " << (window_station_is_visible() ? "yes" : "no"));

    ScopedSpawnedHost         spawned;
    plugin_ipc::SandboxReport report;
    std::string               error;
    const auto                t0 = std::chrono::steady_clock::now();
    const bool                ok = spawn_and_handshake(spawned.host, spec, report, error);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    INFO("spawn error: " << error);
    REQUIRE(ok);
    WARN("UM-0 plain spawn+handshake " << ms << " ms; child report kind=" << report.kind << " applied=" << report.applied
                                       << " detail=" << report.detail);

    // The child says no sandbox, and EdgeSlicer's own look at the token agrees.
    CHECK_FALSE(report.applied);
    CHECK(report.kind == plugin_ipc::k_sandbox_kind_none);
    const HANDLE process = static_cast<HANDLE>(spawned.host.process);
    CHECK_FALSE(token_is_appcontainer(process));
    const DWORD child_il  = token_integrity_rid(process);
    const DWORD parent_il = token_integrity_rid(::GetCurrentProcess());
    WARN("UM-0 integrity RID: helper 0x" << std::hex << child_il << ", EdgeSlicer side 0x" << parent_il << std::dec);
    CHECK(child_il == parent_il);
    CHECK(child_il >= static_cast<DWORD>(SECURITY_MANDATORY_MEDIUM_RID));
    // verify_child_sandbox only checks a claimed sandbox; with applied=false it accepts anything
    // (UM-1: the "No sandbox" badge must come from this token check, not from the report alone).
    std::string why;
    CHECK(plugin_ipc::verify_child_sandbox(spawned.host, report, why));

    // No grant session, no AppContainer profile for this plugin.
    CHECK(plugin_ipc::win_granted_paths_for_testing().empty());
    CHECK_FALSE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));

    // The job today (D7 changes it in UM-1): record what the plain helper still runs under.
    BOOL in_job = FALSE;
    ::IsProcessInJob(process, static_cast<HANDLE>(spawned.host.job), &in_job);
    CHECK(in_job);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    JOBOBJECT_BASIC_UI_RESTRICTIONS      ui{};
    ::QueryInformationJobObject(static_cast<HANDLE>(spawned.host.job), JobObjectExtendedLimitInformation, &jeli, sizeof(jeli), nullptr);
    ::QueryInformationJobObject(static_cast<HANDLE>(spawned.host.job), JobObjectBasicUIRestrictions, &ui, sizeof(ui), nullptr);
    WARN("UM-0 plain helper job: limit flags 0x" << std::hex << jeli.BasicLimitInformation.LimitFlags << ", UI restrictions 0x"
                                                 << ui.UIRestrictionsClass << std::dec << ", process memory cap "
                                                 << (jeli.ProcessMemoryLimit >> 20) << " MiB, active-process limit "
                                                 << jeli.BasicLimitInformation.ActiveProcessLimit);
    CHECK((jeli.BasicLimitInformation.LimitFlags & JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) != 0);

    plugin_ipc::kill_host(spawned.host);
    plugin_ipc::close_host(spawned.host);
    CHECK(plugin_ipc::win_granted_paths_for_testing().empty());
    CHECK_FALSE(plugin_ipc::win_appcontainer_profile_exists_for_testing(key));
}

TEST_CASE("UM-0: a plain spawn after a sandboxed run of the same plugin leaves no package-SID ACE", "[PluginUnconfined][um0][windows][slow]")
{
    const auto probe = plugin_ipc::probe_os_sandbox();
    if (!probe.appcontainer)
        SKIP("AppContainer unavailable: " + probe.reason);
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");

    TestKeysOff       keys_off;
    ScopedDataDir     data("um0-switch");
    const std::string key  = unique_key("Switch");
    auto              spec = probe_spec(data, key);

    // The plugin's own storage folder, with a file in it, as make_sandbox_spec gives an installed plugin.
    const fs::path own_dir = data.dir / "plugin_data" / key;
    write_file(own_dir / "state.json", "{}");
    plugin_ipc::SandboxPath own;
    own.path        = own_dir.string();
    own.write       = true;
    own.low_label   = true;
    own.own_storage = true;
    spec.extra_paths.push_back(own);
    const std::string own_storage = own.path;
    WARN("UM-0 own storage Low label before any run: " << (plugin_ipc::win_path_has_low_integrity_label(own_storage) ? "yes" : "no"));

    std::wstring             sid_text;
    std::vector<std::string> granted; // the paths the sandboxed run's grant session touched
    {
        ScopedSpawnedHost sandboxed;
        sandboxed.sandbox_plugin_key = key;
        plugin_ipc::SandboxReport report;
        std::string               error;
        const bool                ok = spawn_and_handshake(sandboxed.host, spec, report, error);
        INFO("sandboxed spawn error: " << error);
        REQUIRE(ok);
        CHECK(report.applied);
        CHECK(report.kind == plugin_ipc::k_sandbox_kind_appcontainer);
        sid_text = plugin_ipc::win_current_package_sid_string_for_testing();
        REQUIRE_FALSE(sid_text.empty());
        granted = plugin_ipc::win_granted_paths_for_testing();
        REQUIRE_FALSE(granted.empty());
        PSID live = nullptr;
        REQUIRE(::ConvertStringSidToSidW(sid_text.c_str(), &live));
        size_t with_ace = 0;
        for (const std::string& g : granted)
            if (path_has_ace_for(g, live))
                ++with_ace;
        ::LocalFree(live);
        WARN("UM-0 sandboxed run: " << granted.size() << " granted paths, " << with_ace << " carry the package-SID ACE; own storage Low label "
                                    << (plugin_ipc::win_path_has_low_integrity_label(own_storage) ? "yes" : "no"));
        REQUIRE(with_ace > 0); // the check below is not vacuous
        // ScopedSpawnedHost does not delete the profile here: the key is reused below.
        sandboxed.sandbox_plugin_key.clear();
        plugin_ipc::kill_host(sandboxed.host);
        plugin_ipc::close_host(sandboxed.host);
    }
    PSID package = nullptr;
    REQUIRE(::ConvertStringSidToSidW(sid_text.c_str(), &package));
    struct FreeSid
    {
        PSID sid;
        ~FreeSid() { ::LocalFree(sid); }
    } free_sid{package};

    {
        PlainSpawnOverride        plain;
        ScopedSpawnedHost         spawned;
        spawned.sandbox_plugin_key = key; // deletes the test profile at the end
        plugin_ipc::SandboxReport report;
        std::string               error;
        const bool                ok = spawn_and_handshake(spawned.host, spec, report, error);
        INFO("plain spawn error: " << error);
        REQUIRE(ok);
        CHECK_FALSE(report.applied);
        CHECK_FALSE(token_is_appcontainer(static_cast<HANDLE>(spawned.host.process)));
        CHECK(plugin_ipc::win_granted_paths_for_testing().empty());
        for (const std::string& g : granted) {
            INFO("path " << g);
            CHECK_FALSE(path_has_ace_for(g, package));
        }
        // Recorded only: the folder's Low label is removed when the sandboxed grant session closes
        // (files already inside keep theirs, SandboxPath::own_storage).
        WARN("UM-0 own storage Low label during the plain run: "
             << (plugin_ipc::win_path_has_low_integrity_label(own_storage) ? "kept" : "none"));
    }
}

TEST_CASE("UM-0: several plain helpers live together; a plain spawn leaves a live sandboxed grant session", "[PluginUnconfined][um0][windows][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (PythonInterpreter::bundled_python_home().empty())
        SKIP("bundled Python not found");

    TestKeysOff   keys_off;
    ScopedDataDir data("um0-many");

    SECTION("four plain helpers at once")
    {
        PlainSpawnOverride                              plain;
        constexpr int                                   k_count = 4;
        std::vector<std::unique_ptr<ScopedSpawnedHost>> hosts;
        const auto                                      t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < k_count; ++i) {
            auto                      host = std::make_unique<ScopedSpawnedHost>();
            plugin_ipc::SandboxReport report;
            std::string               error;
            const auto                spec = probe_spec(data, unique_key("Many"));
            const bool                ok   = spawn_and_handshake(host->host, spec, report, error);
            INFO("helper " << i << " spawn error: " << error);
            REQUIRE(ok);
            CHECK_FALSE(report.applied);
            hosts.push_back(std::move(host));
        }
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        SIZE_T     total_ws = 0;
        int        alive    = 0;
        for (const auto& h : hosts) {
            if (still_running(h->host))
                ++alive;
            PROCESS_MEMORY_COUNTERS pmc{};
            if (::GetProcessMemoryInfo(static_cast<HANDLE>(h->host.process), &pmc, sizeof(pmc)))
                total_ws += pmc.WorkingSetSize;
        }
        WARN("UM-0 " << k_count << " plain helpers: " << alive << " alive together, spawned in " << ms << " ms, working set "
                     << (total_ws >> 20) << " MiB in all");
        CHECK(alive == k_count);
    }

    SECTION("a plain spawn next to a live sandboxed helper")
    {
        const auto probe = plugin_ipc::probe_os_sandbox();
        if (!probe.appcontainer)
            SKIP("AppContainer unavailable: " + probe.reason);
        ScopedSpawnedHost sandboxed;
        const auto        sandboxed_spec = probe_spec(data, unique_key("Live"));
        sandboxed.sandbox_plugin_key     = sandboxed_spec.plugin_key;
        plugin_ipc::SandboxReport report;
        std::string               error;
        const bool                ok = spawn_and_handshake(sandboxed.host, sandboxed_spec, report, error);
        INFO("sandboxed spawn error: " << error);
        REQUIRE(ok);
        REQUIRE(report.applied);
        const size_t grants_before = plugin_ipc::win_granted_paths_for_testing().size();
        REQUIRE(grants_before > 0);

        size_t grants_with_plain = 0;
        {
            PlainSpawnOverride        plain;
            ScopedSpawnedHost         spawned;
            plugin_ipc::SandboxReport plain_report;
            std::string               plain_error;
            const bool                ok = spawn_and_handshake(spawned.host, probe_spec(data, unique_key("Beside")), plain_report, plain_error);
            INFO("plain spawn error: " << plain_error);
            REQUIRE(ok);
            grants_with_plain = plugin_ipc::win_granted_paths_for_testing().size();
        }
        const size_t grants_after = plugin_ipc::win_granted_paths_for_testing().size();
        WARN("UM-0 sandboxed helper's grant paths: " << grants_before << " before, " << grants_with_plain << " while a plain helper runs, "
                                                     << grants_after << " after it closes; sandboxed helper still running: "
                                                     << (still_running(sandboxed.host) ? "yes" : "no"));
        // UM-0 found that a plain spawn and close ended the one global grant session whatever the
        // spec. Since UM-1 only the helper that opened the session (SpawnedHost::holds_grants)
        // revokes it, so this is enforced now.
        CHECK(grants_with_plain == grants_before);
        CHECK(grants_after == grants_before);
    }
}
#endif // _WIN32
