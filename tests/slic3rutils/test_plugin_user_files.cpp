// Files outside its own storage a sandboxed plugin may use (plugin/PluginUserFiles.hpp): saving into the
// user's folders after a question, the temp folder, and the sliced files of the open project. The places
// that are never asked for, the answers, what the handle the plugin gets can do, links and names that
// mean another file, and everything once more end to end through a real edge-plugin-host. The user's
// folders are folders made here; the question is a fake; the plugins are written for these tests.

#include <catch2/catch.hpp>

#include "plugin_test_utils.hpp"

#include <slic3r/plugin/HostedPluginImport.hpp>
#include <slic3r/plugin/PluginAuditManager.hpp>
#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/PluginImportStaging.hpp>
#include <slic3r/plugin/PluginManager.hpp>
#include <slic3r/plugin/PluginPreferences.hpp>
#include <slic3r/plugin/PluginTrust.hpp>
#include <slic3r/plugin/PluginUserFiles.hpp>
#include <slic3r/plugin/PythonInterpreter.hpp>
#include <slic3r/plugin/host/PluginHostBindings.hpp>
#include <slic3r/plugin/ipc/PluginHostClient.hpp>
#include <slic3r/plugin/ipc/PluginHostProcess.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/filesystem.hpp>
#include <boost/nowide/convert.hpp>
#include <boost/nowide/fstream.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace Slic3r;
namespace fs = boost::filesystem;
namespace pf = Slic3r::plugin_files;
using json    = nlohmann::json;
using Strings = std::vector<std::string>;

#ifndef _WIN32

TEST_CASE("Plugin user files: refused where the mode is not built", "[PluginUserFiles]")
{
    pf::FilesCall call;
    call.method = pf::k_method_open;
    call.args   = {{"path", "/tmp/x"}, {"mode", "w"}};
    CHECK_FALSE(pf::run_files_call(call).ok);
    CHECK(pf::user_folders().folders.empty());
    call.method = pf::k_method_project;
    call.args   = nlohmann::json::object();
    CHECK(pf::run_files_call(call).error.find("on Windows only") != std::string::npos);
}

#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sddl.h>

namespace {

void write_bytes(const fs::path& p, const std::string& bytes)
{
    fs::create_directories(p.parent_path());
    boost::nowide::ofstream out(p.string(), std::ios::binary | std::ios::trunc);
    out << bytes;
}

std::string read_bytes(const fs::path& p)
{
    boost::nowide::ifstream in(p.string(), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct FakeUi : pf::FilesUi
{
    std::mutex                                 mutex;
    bool                                       window = true;
    pf::FolderAnswer                           answer = pf::FolderAnswer::Deny;
    std::vector<pf::FolderQuestion>            asked, later;
    std::function<void()>                      while_open;
    std::function<void(pf::FolderAnswer)>      later_done;
    std::string                                slices;
    Strings                                    left_out;
    std::vector<pf::ProjectQuestion>           project_asked;
    std::string                                project_bytes = "PK a made up 3mf", project_error;
    int                                        written = 0;

    bool             can_ask() override { return window; }
    pf::FolderAnswer ask(const pf::FolderQuestion& q) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        asked.push_back(q);
        if (while_open)
            while_open();
        return answer;
    }
    void ask_later(const pf::FolderQuestion& q, std::function<void(pf::FolderAnswer)> done) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        later.push_back(q);
        later_done = std::move(done);
    }
    std::string slice_folder() override { return slices; }
    void        report_left_out(const std::string&, const Strings& folders) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        left_out = folders;
    }
    pf::FolderAnswer ask_project(const pf::ProjectQuestion& q) override
    {
        std::lock_guard<std::mutex> lock(mutex);
        project_asked.push_back(q);
        return answer;
    }
    bool write_project_copy(const std::string& path, const std::string&, std::string& error) override
    {
        write_bytes(path, project_error.empty() ? project_bytes : "half a file");
        error = project_error;
        ++written;
        return error.empty();
    }
};

// <tmp>/home/{Downloads,Documents} stand in for the user's folders.
struct UserFolders
{
    ScopedTemporaryDir tmp;
    fs::path           home, downloads, documents;
    FakeUi             ui;

    explicit UserFolders(const std::string& tag) : tmp("userfiles-" + tag)
    {
        home      = fs::canonical(tmp.path()) / "home";
        downloads = home / "Downloads";
        documents = home / "Documents";
        fs::create_directories(downloads);
        fs::create_directories(documents);
        pf::set_user_folders_for_testing({downloads.string(), documents.string()});
        pf::set_files_ui_for_testing(&ui);
    }
    ~UserFolders()
    {
        pf::set_files_ui_for_testing(nullptr);
        pf::set_user_folders_for_testing({});
    }
};

// One plugin's calls, as its helper would make them; the "helper" is this process.
struct Caller
{
    std::string   key;
    pf::FilesCall call;

    explicit Caller(std::string plugin) : key(std::move(plugin))
    {
        call.plugin_key     = key;
        call.plugin_name    = "Probe " + key;
        call.helper_process = ::GetCurrentProcess();
        pf::forget(key);
    }
    ~Caller() { pf::forget(key); }

    pf::FilesOutcome run(const char* method, json args)
    {
        call.method = method;
        call.args   = std::move(args);
        return pf::run_files_call(call);
    }
    pf::FilesOutcome open(const fs::path& p, const std::string& mode, bool update = false)
    {
        return run(pf::k_method_open, {{"path", p.string()}, {"mode", mode}, {"update", update}});
    }
    // "" when saved, else why not.
    std::string save(const fs::path& p, const std::string& text, const std::string& mode = "w")
    {
        const pf::FilesOutcome o = open(p, mode);
        if (!o.ok)
            return o.error;
        if (o.value.contains("failed"))
            return o.value["failed"].get<std::string>();
        const HANDLE h       = reinterpret_cast<HANDLE>(std::uintptr_t(o.value["handle"].get<std::uint64_t>()));
        DWORD        written = 0;
        const bool   ok      = ::WriteFile(h, text.data(), DWORD(text.size()), &written, nullptr) != 0;
        ::CloseHandle(h);
        return ok ? "" : "write failed";
    }
};

HANDLE handle_of(const pf::FilesOutcome& o)
{
    return o.ok && o.value.contains("handle") ? reinterpret_cast<HANDLE>(std::uintptr_t(o.value["handle"].get<std::uint64_t>())) : nullptr;
}

bool make_junction(const fs::path& target, const fs::path& link)
{
    const std::string cmd = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    return std::system(cmd.c_str()) == 0 && fs::exists(link);
}

bool refused(const std::string& error) { return error.rfind(pf::k_refused_prefix, 0) == 0; }

} // namespace

TEST_CASE("Plugin user files: one question per folder, and what an answer covers", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-answers");
    UserFolders   user("answers");
    Caller        plugin("UserFiles_Answers");
    fs::create_directories(user.downloads / "Prints" / "Deep");

    user.ui.answer = pf::FolderAnswer::Once;
    CHECK(plugin.save(user.downloads / "Prints" / "a.stl", "one") == "");
    REQUIRE(user.ui.asked.size() == 1);
    CHECK(user.ui.asked[0].plugin_name == "Probe UserFiles_Answers");
    CHECK(fs::equivalent(user.ui.asked[0].folder, user.downloads / "Prints"));
    CHECK(user.ui.asked[0].file == "a.stl");
    CHECK_FALSE(user.ui.asked[0].replaces);
    CHECK_FALSE(user.ui.asked[0].new_folder);

    // The folder and what is below it, not the one above it.
    CHECK(plugin.save(user.downloads / "Prints" / "b.stl", "two") == "");
    CHECK(plugin.save(user.downloads / "Prints" / "Deep" / "c.stl", "three") == "");
    CHECK(user.ui.asked.size() == 1);
    CHECK(read_bytes(user.downloads / "Prints" / "Deep" / "c.stl") == "three");
    CHECK(plugin.save(user.downloads / "up.stl", "x") == "");
    CHECK(user.ui.asked.size() == 2);

    // Another plugin asks for itself.
    {
        Caller other("UserFiles_Other");
        user.ui.answer = pf::FolderAnswer::Deny;
        CHECK(refused(other.save(user.downloads / "Prints" / "a.stl", "no")));
        CHECK(user.ui.asked.size() == 3);
        CHECK(user.ui.asked[2].replaces);
        CHECK(read_bytes(user.downloads / "Prints" / "a.stl") == "one");
    }

    // "Once" ends with the run; a No holds for the run, also for the folders below.
    pf::begin_run(plugin.key);
    CHECK(refused(plugin.save(user.downloads / "Prints" / "d.stl", "x")));
    CHECK(user.ui.asked.size() == 4);
    CHECK(refused(plugin.save(user.downloads / "Prints" / "d.stl", "x")));
    CHECK(refused(plugin.save(user.downloads / "Prints" / "Deep" / "d.stl", "x")));
    CHECK(user.ui.asked.size() == 4);
    CHECK_FALSE(fs::exists(user.downloads / "Prints" / "d.stl"));
}

TEST_CASE("Plugin user files: no nagging", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-nagging");
    UserFolders   user("nagging");
    static int    section = 0; // the questions of the last minute are counted per plugin
    Caller        plugin("UserFiles_Nagging" + std::to_string(++section));
    for (int i = 0; i < 10; ++i)
        fs::create_directories(user.downloads / std::to_string(i));

    SECTION("three refusals end the questions of a run")
    {
        for (int i = 0; i < 6; ++i)
            CHECK(refused(plugin.save(user.downloads / std::to_string(i) / "a.stl", "x")));
        CHECK(user.ui.asked.size() == 3);
    }
    SECTION("only so many questions in a minute, also over runs and a new helper")
    {
        user.ui.answer = pf::FolderAnswer::Once;
        for (int i = 0; i < 10; ++i) {
            plugin.save(user.downloads / std::to_string(i) / "a.stl", "x");
            pf::begin_run(plugin.key);
            pf::forget(plugin.key);
        }
        CHECK(user.ui.asked.size() == 6);
    }
    SECTION("no question while loading, without a window, or from inside a slicing step")
    {
        user.ui.answer            = pf::FolderAnswer::Once;
        plugin.call.during_load   = true;
        CHECK(refused(plugin.save(user.downloads / "a.stl", "x")));
        plugin.call.during_load   = false;
        user.ui.window            = false;
        CHECK(refused(plugin.save(user.downloads / "a.stl", "x")));
        user.ui.window            = true;
        CHECK(user.ui.asked.empty());

        plugin.call.may_block_on_ui = false;
        CHECK(refused(plugin.save(user.downloads / "a.stl", "x")));
        CHECK(user.ui.asked.empty());
        REQUIRE(user.ui.later.size() == 1);
        CHECK_FALSE(user.ui.later[0].once);
        CHECK(refused(plugin.save(user.downloads / "b.stl", "x"))); // one is open
        CHECK(user.ui.later.size() == 1);
        user.ui.later_done(pf::FolderAnswer::Deny);
        CHECK(refused(plugin.save(user.downloads / "b.stl", "x")));
        CHECK(user.ui.later.size() == 1);
    }
}

TEST_CASE("Plugin user files: places and names that are never asked for", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-never");
    UserFolders   user("never");
    Caller        plugin("UserFiles_Never");
    user.ui.answer = pf::FolderAnswer::Once;

    ScopedTemporaryDir elsewhere("userfiles-elsewhere");
    fs::create_directories(user.downloads / "hidden");
    REQUIRE(::SetFileAttributesW((user.downloads / "hidden").c_str(), FILE_ATTRIBUTE_HIDDEN));
    fs::create_directories(user.documents / "WindowsPowerShell");
    fs::create_directories(user.documents / "PowerShell" / "Modules");
    REQUIRE(make_junction(elsewhere.path(), user.downloads / "link"));
    fs::create_directories(elsewhere.path() / "below");

    const std::string d = user.downloads.string() + "\\";
    Strings           paths = {
        // other places
        user.home.string() + "\\a.stl", user.tmp.path().string() + "\\a.stl", "C:\\a.stl", "C:\\Windows\\a.stl",
        "C:\\Program Files\\a.stl", "C:\\ProgramData\\a.stl", data.dir.string() + "\\a.stl", d + "..\\a.stl", d + "..\\..\\a.stl",
        // ways to spell another place
        "\\\\localhost\\C$\\a.stl", "\\\\?\\C:\\a.stl", "\\\\.\\C:\\a.stl", "//server/share/a.stl", "a.stl", "C:a.stl", "",
        // links, hidden folders, PowerShell's own
        d + "link\\a.stl", d + "link\\below\\a.stl", d + "hidden\\a.stl", user.documents.string() + "\\WindowsPowerShell\\profile.txt",
        user.documents.string() + "\\PowerShell\\Modules\\a.txt", d + "missing\\a.stl",
        // names
        d + "a.exe", d + "a.exe.txt.lnk", d + "a.BAT", d + "a.ps1", d + "a.url", d + "a.scr", d + "a.docm", d + "a.iso", d + "a.theme",
        d + "desktop.ini", d + "autorun.inf", d + "a.stl:stream", d + "a.stl::$DATA", d + "NUL", d + "con.stl", d + "a.stl.", d + "a.stl ",
        d + "a?.stl", d + "a\nb.stl", d + "a\xE2\x80\xAE" "lts.stl", d + std::string(300, 'n') + ".stl"};
    for (const std::string& path : paths) {
        for (const char* mode : {"w", "x", "a", "c", "r"}) {
            INFO(mode << " " << path);
            const pf::FilesOutcome o = plugin.run(pf::k_method_open, {{"path", path}, {"mode", mode}});
            CHECK_FALSE(o.ok);
            CHECK(handle_of(o) == nullptr);
        }
    }
    CHECK_FALSE(plugin.run(pf::k_method_folder, {{"path", d + "link\\new"}}).ok);
    CHECK_FALSE(plugin.run(pf::k_method_folder, {{"path", user.documents.string() + "\\PowerShell"}}).ok);
    CHECK_FALSE(plugin.run(pf::k_method_folder, {{"path", d + "hidden"}}).ok);
    CHECK_FALSE(plugin.run("host.files.list", {{"path", d}}).ok);
    CHECK(user.ui.asked.empty());
    CHECK(fs::is_empty(elsewhere.path() / "below"));

    // The same text whether a folder is there or not.
    CHECK(plugin.open(user.downloads / "missing" / "a.stl", "w").error == plugin.open(user.downloads / "hidden" / "a.stl", "w").error);

    // EdgeSlicer's data folder inside one of the user's folders (a portable copy).
    const std::string before = data_dir();
    set_data_dir((user.downloads / "portable").string());
    fs::create_directories(user.downloads / "portable" / "sub");
    CHECK(refused(plugin.save(user.downloads / "portable" / "a.stl", "x")));
    CHECK(refused(plugin.save(user.downloads / "portable" / "sub" / "a.stl", "x")));
    set_data_dir(before);
    CHECK(user.ui.asked.empty());

    std::string stored;
    CHECK(pf::save_folder_refusal(plugin.key, user.downloads.string() + "/*", stored).empty());
    CHECK(fs::equivalent(stored, user.downloads));
    for (const std::string& folder : {user.home.string(), std::string("C:\\"), d + "link", d + "hidden", d + "missing", std::string("C:\\Windows")}) {
        INFO(folder);
        CHECK_FALSE(pf::save_folder_refusal(plugin.key, folder, stored).empty());
    }
}

TEST_CASE("Plugin user files: the handle reaches one file and only as far as the mode says", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-handle");
    UserFolders   user("handle");
    Caller        plugin("UserFiles_Handle");
    user.ui.answer = pf::FolderAnswer::Once;
    const fs::path theirs = user.downloads / "theirs.txt";
    write_bytes(theirs, "private");

    // Not readable, not with any mode that would show what is in it; adding to the end and replacing are writing.
    CHECK(refused(plugin.open(theirs, "r").error));
    CHECK(refused(plugin.open(theirs, "r", true).error));
    CHECK(refused(plugin.open(theirs, "c").error));
    CHECK(refused(plugin.open(theirs, "a", true).error));
    CHECK(plugin.open(theirs, "x").value.value("failed", "") == "exists");
    CHECK(read_bytes(theirs) == "private");
    {
        const HANDLE h = handle_of(plugin.open(theirs, "a"));
        REQUIRE(h != nullptr);
        char  c    = 0;
        DWORD done = 0;
        ::SetFilePointer(h, 0, nullptr, FILE_BEGIN);
        CHECK_FALSE(::ReadFile(h, &c, 1, &done, nullptr));
        CHECK(::WriteFile(h, "+", 1, &done, nullptr)); // at the end, whatever the position
        FILE_END_OF_FILE_INFO eof{};
        CHECK_FALSE(::SetFileInformationByHandle(h, FileEndOfFileInfo, &eof, sizeof(eof)));
        ::CloseHandle(h);
        CHECK(read_bytes(theirs) == "private+");
    }
    // Replaced: what was in it is gone before the handle is given away, and it is the plugin's own now.
    {
        const HANDLE h = handle_of(plugin.open(theirs, "w"));
        REQUIRE(h != nullptr);
        CHECK(fs::file_size(theirs) == 0);
        FILE_DISPOSITION_INFO gone{TRUE};
        CHECK_FALSE(::SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof(gone)));
        FILE_BASIC_INFO basic{};
        basic.FileAttributes = FILE_ATTRIBUTE_HIDDEN;
        CHECK_FALSE(::SetFileInformationByHandle(h, FileBasicInfo, &basic, sizeof(basic)));
        DWORD flags = HANDLE_FLAG_INHERIT;
        CHECK(::GetHandleInformation(h, &flags));
        CHECK((flags & HANDLE_FLAG_INHERIT) == 0);
        ::CloseHandle(h);
    }
    CHECK(plugin.open(theirs, "a", true).ok);

    // A second name of a file elsewhere, and a read-only file.
    const fs::path secret = user.tmp.path() / "secret.txt";
    write_bytes(secret, "secret");
    REQUIRE(::CreateHardLinkW((user.downloads / "hard.txt").c_str(), secret.c_str(), nullptr));
    CHECK(refused(plugin.save(user.downloads / "hard.txt", "x")));
    CHECK(refused(plugin.save(user.downloads / "hard.txt", "x", "a")));
    CHECK(read_bytes(secret) == "secret");
    write_bytes(user.downloads / "ro.txt", "ro");
    REQUIRE(::SetFileAttributesW((user.downloads / "ro.txt").c_str(), FILE_ATTRIBUTE_READONLY));
    CHECK(plugin.save(user.downloads / "ro.txt", "x") != "");
    CHECK(read_bytes(user.downloads / "ro.txt") == "ro");
    ::SetFileAttributesW((user.downloads / "ro.txt").c_str(), FILE_ATTRIBUTE_NORMAL);

    // A short 8.3 name of another file (where the drive makes them).
    write_bytes(user.downloads / "a long name of a file.txt", "long");
    wchar_t short_name[MAX_PATH] = {};
    ::GetShortPathNameW((user.downloads / "a long name of a file.txt").c_str(), short_name, MAX_PATH);
    if (const fs::path p(short_name); p.filename() != "a long name of a file.txt") {
        CHECK(refused(plugin.save(user.downloads / p.filename(), "x")));
        CHECK(read_bytes(user.downloads / "a long name of a file.txt") == "long");
    }
    CHECK(user.ui.asked.size() == 1);
}

TEST_CASE("Plugin user files: a folder exchanged while the question is open", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-race");
    UserFolders   user("race");
    Caller        plugin("UserFiles_Race");
    const fs::path aim = user.tmp.path() / "aim";
    fs::create_directories(aim);
    fs::create_directories(user.downloads / "sub");
    user.ui.answer     = pf::FolderAnswer::Once;
    bool exchanged     = false;
    user.ui.while_open = [&] {
        boost::system::error_code ec;
        fs::rename(user.downloads / "sub", user.downloads / "sub2", ec); // the open folder cannot be renamed
        if (!ec)
            exchanged = make_junction(aim, user.downloads / "sub");
    };
    const std::string result = plugin.save(user.downloads / "sub" / "a.stl", "x");
    INFO(result << " exchanged " << exchanged);
    CHECK(user.ui.asked.size() == 1);
    CHECK(fs::is_empty(aim));
    if (exchanged)
        CHECK(refused(result));
}

TEST_CASE("Plugin user files: folders, renaming, removing, looking", "[PluginUserFiles]")
{
    ScopedDataDir data("userfiles-names");
    UserFolders   user("names");
    Caller        plugin("UserFiles_Names");
    write_bytes(user.downloads / "theirs.txt", "private");
    const auto stat = [&](const fs::path& p) { return plugin.run(pf::k_method_stat, {{"path", p.string()}}).value; };
    const auto two  = [&](const fs::path& from, const fs::path& to, bool replace) {
        return plugin.run(pf::k_method_rename, {{"path", from.string()}, {"to", to.string()}, {"replace", replace}});
    };
    const auto remove = [&](const fs::path& p) { return plugin.run(pf::k_method_remove, {{"path", p.string()}}); };

    // Before a yes: that Downloads is there, and nothing about what is in it.
    CHECK(stat(user.downloads).value("dir", false));
    CHECK(stat(user.downloads / "theirs.txt") == stat(user.downloads / "nothing.txt"));
    CHECK(user.ui.asked.empty());

    user.ui.answer = pf::FolderAnswer::Once;
    CHECK(plugin.run(pf::k_method_folder, {{"path", (user.downloads / "New").string()}}).value.value("created", false));
    REQUIRE(user.ui.asked.size() == 1);
    CHECK(user.ui.asked[0].new_folder);
    CHECK(fs::path(user.ui.asked[0].folder).filename() == "New");
    CHECK(plugin.run(pf::k_method_folder, {{"path", (user.downloads / "New").string()}}).value.value("failed", "") == "exists");
    CHECK(plugin.run(pf::k_method_folder, {{"path", (user.downloads / "New" / "a" / "b").string()}}).value.value("failed", "") == "not_found");
    CHECK(plugin.save(user.downloads / "New" / "a.stl", "abc") == "");
    CHECK(user.ui.asked.size() == 1);
    CHECK(stat(user.downloads / "New" / "a.stl").value("size", 0) == 3);

    // Its own files only, and only to where it may save.
    CHECK(two(user.downloads / "New" / "a.stl", user.downloads / "New" / "b.stl", false).value.value("renamed", false));
    CHECK(read_bytes(user.downloads / "New" / "b.stl") == "abc");
    write_bytes(user.downloads / "New" / "theirs.stl", "t");
    CHECK(two(user.downloads / "New" / "b.stl", user.downloads / "New" / "theirs.stl", false).value.value("failed", "") == "exists");
    CHECK(refused(two(user.downloads / "New" / "theirs.stl", user.downloads / "New" / "c.stl", false).error));
    CHECK(refused(two(user.downloads / "New" / "b.stl", user.downloads / "New" / "b.exe", false).error));
    CHECK(refused(two(user.downloads / "New" / "b.stl", user.home / "b.stl", false).error));
    CHECK(refused(remove(user.downloads / "New" / "theirs.stl").error));
    CHECK(two(user.downloads / "New" / "b.stl", user.downloads / "New" / "theirs.stl", true).value.value("renamed", false));
    CHECK(read_bytes(user.downloads / "New" / "theirs.stl") == "abc");

    // Saved by the plugin until somebody else puts another file there.
    const fs::path mine = user.downloads / "New" / "theirs.stl";
    CHECK(pf::saved_by_plugin(plugin.key, mine));
    CHECK_FALSE(pf::saved_by_plugin("UserFiles_Other", mine));
    CHECK_FALSE(pf::saved_by_plugin(plugin.key, user.downloads / "theirs.txt"));
    write_bytes(mine.string() + ".new", "other");
    fs::remove(mine);
    fs::rename(mine.string() + ".new", mine);
    CHECK_FALSE(pf::saved_by_plugin(plugin.key, mine));
    CHECK(refused(remove(mine).error));
    CHECK(plugin.save(user.downloads / "New" / "z.stl", "z") == "");
    CHECK(remove(user.downloads / "New" / "z.stl").value.value("removed", false));
    CHECK_FALSE(fs::exists(user.downloads / "New" / "z.stl"));
}

TEST_CASE("Plugin user files: only this session's sliced files, read only", "[PluginUserFiles]")
{
    ScopedDataDir     data("userfiles-slices");
    UserFolders       user("slices");
    Caller            plugin("UserFiles_Slices");
    const fs::path    folder = user.tmp.path() / "session" / "Metadata";
    const std::string pid    = std::to_string(::GetCurrentProcessId());
    write_bytes(folder / ("." + pid + ".0.gcode"), "G1");
    write_bytes(folder / ("." + pid + ".1.3mf"), "PK");
    write_bytes(folder / ".1.0.gcode", "other process");
    write_bytes(folder / "project_settings.config", "secret");
    write_bytes(folder / ("." + pid + ".0.gcode.txt"), "no");
    user.ui.slices = folder.string();

    CHECK(plugin.run(pf::k_method_slice_list, json::object()).value["files"].empty()); // not allowed by the user
    CHECK(refused(plugin.run(pf::k_method_slice_open, {{"name", "." + pid + ".0.gcode"}}).error));

    plugin.call.unconfined = true; // as with the permission
    const json files       = plugin.run(pf::k_method_slice_list, json::object()).value["files"];
    Strings    names;
    for (const json& f : files)
        names.push_back(f["name"].get<std::string>());
    std::sort(names.begin(), names.end());
    CHECK(names == Strings{"." + pid + ".0.gcode", "." + pid + ".1.3mf"});
    for (const std::string& name : {std::string(".1.0.gcode"), std::string("project_settings.config"), "..\\Metadata\\." + pid + ".0.gcode",
                                    "." + pid + ".9.gcode"}) {
        INFO(name);
        CHECK(handle_of(plugin.run(pf::k_method_slice_open, {{"name", name}})) == nullptr);
    }
    const HANDLE h = handle_of(plugin.run(pf::k_method_slice_open, {{"name", "." + pid + ".0.gcode"}}));
    REQUIRE(h != nullptr);
    char  buf[4] = {};
    DWORD done   = 0;
    CHECK(::ReadFile(h, buf, 2, &done, nullptr));
    CHECK(std::string(buf) == "G1");
    CHECK_FALSE(::WriteFile(h, "x", 1, &done, nullptr));
    ::CloseHandle(h);

    plugin.call.may_block_on_ui = false;
    CHECK(plugin.run(pf::k_method_slice_list, json::object()).value["files"].empty());

    // In a permission list: the folder's name below the temp folder or the plugin's storage, nothing else.
    const fs::path storage = data.dir / "orca_plugins" / "plugin_data" / "p";
    const fs::path temp    = fs::temp_directory_path();
    Strings targets = {(temp / "orcaslicer_model" / "*").string(), (temp / "orcaslicer_u" / "orcaslicer_model" / "*").string(),
                       (storage / ".edge-tmp" / "x" / "orcaslicer_model" / "*").string(), (temp / "snapmaker_orca_model").string()};
    CHECK(pf::take_slice_targets(storage, targets));
    CHECK(targets.empty());
    targets = {"C:\\orcaslicer_model\\*", (temp / "orcaslicer_model" / ".." / "x").string(), (temp / "other" / "*").string()};
    CHECK_FALSE(pf::take_slice_targets(storage, targets));
    CHECK(targets.size() == 3);
}

// ---- end to end -----------------------------------------------------------------------------------

namespace {

struct ScopedPluginManager
{
    ScopedDataDir python_data_dir{"plugin-userfiles-python"};
    bool          initialized = PluginManager::instance().initialize();
    ~ScopedPluginManager() { PluginManager::instance().shutdown(); }
};

struct HelperImport
{
    HelperImport() { plugin_import::set_in_process_import_for_testing(false); }
    ~HelperImport() { plugin_import::set_in_process_import_for_testing(true); }
};

struct ScopedAllowUnconfined
{
    ScopedAllowUnconfined()
    {
        plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, 1);
        std::string error;
        plugin_trust::set_unconfined_allowed(true, error);
    }
    ~ScopedAllowUnconfined() { plugin_prefs::set_override_for_testing(plugin_prefs::k_allow_unconfined, -1); }
};

// Runs each step of <storage>/steps.json as Python and answers with what it left in r.
const char* const k_probe_source = R"PY(# /// script
# requires-python = ">=3.12"
#
# [tool.orcaslicer.plugin]
# name = "Files Probe"
# version = "1.0"
# type = "script"
# ///
import glob, io, json, os, pathlib, shutil, tempfile, orca

AT_LOAD = {}
try:
    with open(r"@DOWNLOADS@\at_load.txt", "w") as f:
        f.write("x")
    AT_LOAD["save"] = "saved"
except Exception as e:
    AT_LOAD["save"] = type(e).__name__

try:
    orca.host.plater().export_3mf_copy(os.path.join(orca.host.plugin.storage(), "at_load.3mf"))
    AT_LOAD["copy"] = "saved"
except Exception as e:
    AT_LOAD["copy"] = type(e).__name__

orca.request_permissions(fs_read=[os.path.join(tempfile.gettempdir(), "orcaslicer_model", "*")])

class FilesProbe(orca.script.ScriptPluginCapabilityBase):
    def get_name(self):
        return "FilesProbe"
    def execute(self):
        st = orca.host.plugin.storage()
        with open(os.path.join(st, "steps.json"), encoding="utf-8") as f:
            steps = json.load(f)
        out = []
        for step in steps:
            env = {"D": r"@DOWNLOADS@", "ST": st, "AT_LOAD": AT_LOAD, "r": None}
            env.update(glob=glob, io=io, json=json, os=os, pathlib=pathlib, shutil=shutil, tempfile=tempfile, orca=orca)
            try:
                exec(step, env)
                out.append(env["r"])
            except Exception as e:
                out.append(type(e).__name__)
        return orca.ExecutionResult.success(json.dumps(out))

@orca.plugin
class Pkg(orca.base):
    def register_capabilities(self):
        orca.register_capability(FilesProbe)
)PY";

const char* const k_plugin = "Files_Probe";

struct HostedFixture
{
    ScopedPluginManager plugin_system;
    HelperImport        helper_import;
    ScopedDataDir       data;
    UserFolders         user;
    Strings             permission_questions;
    std::string         error;

    explicit HostedFixture(const std::string& tag) : data("userfiles-" + tag), user(tag)
    {
        PluginAuditManager::set_permission_message_prompt_for_testing([this](const std::string& message) {
            permission_questions.push_back(message);
            return true;
        });
    }
    ~HostedFixture()
    {
        PluginManager::instance().unload_plugin(k_plugin);
        PluginAuditManager::set_permission_message_prompt_for_testing(nullptr);
    }

    bool load()
    {
        std::string       source = k_probe_source;
        const std::string tag    = "@DOWNLOADS@";
        for (std::size_t at = source.find(tag); at != std::string::npos; at = source.find(tag))
            source.replace(at, tag.size(), user.downloads.string());
        write_bytes(data.plugins_dir() / k_plugin / (std::string(k_plugin) + ".py"), source);
        PluginAuditManager::instance().add_global_allowed_root(data_dir()); // as install_hook does in the app
        PluginManager& manager = PluginManager::instance();
        manager.discover_plugins(/*async=*/false, /*clear=*/true);
        if (!approve_plugin_for_test(k_plugin, error))
            return false;
        manager.load_plugin(k_plugin, /*skip_deps=*/true);
        return manager.wait_for_plugin_load(k_plugin, std::chrono::seconds(150), error);
    }

    fs::path storage() const { return fs::path(PluginManager::instance().get_storage_dir(k_plugin)); }

    json run(const Strings& steps)
    {
        PluginManager& manager = PluginManager::instance();
        write_bytes(storage() / "steps.json", json(steps).dump());
        std::mutex              mutex;
        std::condition_variable cv;
        bool                    done = false;
        ScriptCompletion        completion;
        auto launch = manager.launch_script_capability(k_plugin, "FilesProbe", [&](const ScriptCompletion& c) {
            std::lock_guard<std::mutex> lock(mutex);
            completion = c;
            done       = true;
            cv.notify_all();
        });
        REQUIRE(launch.launched_async);
        std::unique_lock<std::mutex> lock(mutex);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(120), [&] { return done; }));
        INFO(completion.error);
        REQUIRE(completion.error.empty());
        return json::parse(completion.result.message);
    }

    PluginPermissions permissions() const
    {
        PluginInstallState state;
        PluginManager::instance().get_install_state(k_plugin, state);
        return state.permissions;
    }
};

} // namespace

TEST_CASE("Plugin user files: a sandboxed plugin saves in Downloads with plain Python after one question",
          "[PluginUserFiles][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    HostedFixture fx("hosted");
    if (!fx.plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    write_bytes(fx.user.downloads / "theirs.txt", "private");
    REQUIRE(fx.load());

    // The answer is No: a PermissionError, one question, nothing there.
    json out = fx.run({"r = AT_LOAD", "open(D + r'\\a.txt', 'w')", "pathlib.Path(D, 'a.txt').write_text('x')",
                       "r = [os.path.isdir(D), os.path.exists(D + r'\\theirs.txt'), pathlib.Path(D).is_dir()]",
                       "r = os.path.expanduser('~')"});
    INFO(out.dump());
    CHECK(out[0]["save"] == "PermissionError");
    CHECK(out[1] == "PermissionError");
    CHECK(out[2] == "PermissionError");
    CHECK(out[3] == json::array({true, false, true}));
    CHECK(out[4] == fx.user.home.string());
    CHECK(fx.user.ui.asked.size() == 1);
    CHECK_FALSE(fs::exists(fx.user.downloads / "a.txt"));

    // Once: the usual ways to write a file, one question.
    fx.user.ui.asked.clear();
    fx.user.ui.answer = pf::FolderAnswer::Once;
    out               = fx.run({
        "with open(D + r'\\a.txt', 'w', encoding='utf-8', newline='') as f:\n    f.write('gr\\u00fc\\u00df')\n    r = f.name == D + r'\\a.txt'",
        "r = open(D + r'\\a.txt', encoding='utf-8').read()",
        "pathlib.Path(D, 'sub', 'deep').mkdir(parents=True, exist_ok=True); r = pathlib.Path(D, 'sub', 'deep').write_bytes(b'12345')",
        "r = pathlib.Path(D, 'sub', 'deep', 'b.dat').write_bytes(b'12345')",
        "open(ST + r'\\s.txt', 'w').write('from storage'); r = shutil.copy(ST + r'\\s.txt', D + r'\\copy.txt')",
        "r = shutil.copy2(ST + r'\\s.txt', D)",
        "os.replace(ST + r'\\s.txt', D + r'\\moved.txt'); r = os.path.exists(ST + r'\\s.txt')",
        "os.rename(D + r'\\moved.txt', D + r'\\renamed.txt'); r = [os.path.exists(D + r'\\moved.txt'), os.stat(D + r'\\renamed.txt').st_size]",
        "with open(D + r'\\a.txt', 'a') as f: f.write('!')\nr = os.path.getsize(D + r'\\a.txt')",
        "open(D + r'\\a.txt', 'x')",
        "r = open(D + r'\\theirs.txt').read()",
        "r = os.listdir(D)",
        "os.remove(D + r'\\theirs.txt')",
        "os.remove(D + r'\\copy.txt'); r = os.path.exists(D + r'\\copy.txt')",
        "open(D + r'\\run.bat', 'w')",
        "fd = os.open(D + r'\\low.dat', os.O_CREAT | os.O_WRONLY | os.O_TRUNC | os.O_BINARY); r = os.write(fd, b'abc'); os.close(fd)",
        "open(os.path.dirname(D) + r'\\home.txt', 'w')",
        "with open(D + r'\\plus.dat', 'w+b') as f:\n    f.write(b'abc'); f.seek(1); r = f.read().decode()"});
    INFO(out.dump());
    CHECK(out[0] == true);
    CHECK(out[1] == "gr\xC3\xBC\xC3\x9F");
    CHECK(out[2] == "PermissionError"); // a folder is not a file
    CHECK(out[3] == 5);
    CHECK(out[4] == fx.user.downloads.string() + "\\copy.txt");
    CHECK(out[5].is_string());
    CHECK(out[6] == false);
    CHECK(out[7] == json::array({false, 12}));
    CHECK(out[8] == 7);
    CHECK(out[9] == "FileExistsError");
    CHECK(out[10] == "PermissionError");
    CHECK(out[11] == "PermissionError");
    CHECK(out[12] == "PermissionError");
    CHECK(out[13] == false);
    CHECK(out[14] == "PermissionError");
    CHECK(out[15] == 3);
    CHECK(out[16] == "PermissionError");
    CHECK(out[17] == "bc");
    CHECK(fx.user.ui.asked.size() == 1);
    CHECK(read_bytes(fx.user.downloads / "a.txt") == "gr\xC3\xBC\xC3\x9F!");
    CHECK(read_bytes(fx.user.downloads / "sub" / "deep" / "b.dat") == "12345");
    CHECK(read_bytes(fx.user.downloads / "s.txt") == "from storage");
    CHECK(read_bytes(fx.user.downloads / "renamed.txt") == "from storage");
    CHECK(read_bytes(fx.user.downloads / "low.dat") == "abc");
    CHECK(read_bytes(fx.user.downloads / "theirs.txt") == "private");
    CHECK(fx.permissions().fs_save.empty());

    // Always: kept with the plugin's permissions, no more questions, also in a new helper.
    fx.user.ui.asked.clear();
    fx.user.ui.answer = pf::FolderAnswer::Always;
    out               = fx.run({"r = open(D + r'\\n1.txt', 'w').write('1')"});
    CHECK(out[0] == 1);
    CHECK(fx.user.ui.asked.size() == 1);
    REQUIRE(fx.permissions().fs_save.size() == 1);
    CHECK(fs::equivalent(fx.permissions().fs_save[0], fx.user.downloads));
    PluginManager::instance().unload_plugin(k_plugin);
    REQUIRE(fx.load());
    out = fx.run({"r = open(D + r'\\n2.txt', 'w').write('2')", "r = open(D + r'\\n1.txt').read()"});
    CHECK(out[0] == 1);
    CHECK(out[1] == "PermissionError"); // saved by an earlier helper: a yes to saving is no yes to reading
    CHECK(fx.user.ui.asked.size() == 1);

    // Taken back in the Plugins inspector.
    PluginPermissionMutation take;
    take.remove.push_back({PluginPermissionCategory::FsSave, fx.permissions().fs_save[0]});
    REQUIRE(PluginManager::instance().mutate_plugin_permissions(k_plugin, take));
    fx.user.ui.answer = pf::FolderAnswer::Deny;
    out               = fx.run({"open(D + r'\\n3.txt', 'w')"});
    CHECK(out[0] == "PermissionError");
    CHECK(fx.user.ui.asked.size() == 2);
}

TEST_CASE("Plugin user files: temp files and the sliced files of the open project in a sandboxed plugin",
          "[PluginUserFiles][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    HostedFixture fx("temp");
    if (!fx.plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    const std::string pid = std::to_string(::GetCurrentProcessId());
    const fs::path    folder = fx.user.tmp.path() / "session" / "Metadata";
    write_bytes(folder / ("." + pid + ".0.gcode"), "G1 X1");
    write_bytes(folder / ".1.0.gcode", "another process");
    fx.user.ui.slices = folder.string();
    // Left by a helper that did not end cleanly.
    write_bytes(data_dir() + "/orca_plugins/plugin_data/" + k_plugin + "/.edge-tmp/dead/x.txt", "old");
    REQUIRE(fx.load());
    REQUIRE(fx.permission_questions.size() == 1);
    CHECK(fx.permission_questions[0].find("sliced files") != std::string::npos);
    CHECK(fx.permission_questions[0].find("orcaslicer_model") == std::string::npos);
    CHECK(fx.permissions().slice_files);
    CHECK(fx.permissions().fs_read.empty());

    const std::string find = "r = [open(p).read() for p in glob.glob(os.path.join(tempfile.gettempdir(), 'orcaslicer_model', '*', "
                             "'*#%d#*' % os.getpid(), 'Metadata', '.%d.*.gcode' % os.getpid()))]";
    json out = fx.run({"d = tempfile.mkdtemp(); open(d + r'\\x', 'w').write('abc'); r = open(d + r'\\x').read()",
                       "f = tempfile.NamedTemporaryFile(suffix='.stl', delete=False); f.write(b'1'); f.close(); r = os.path.getsize(f.name)",
                       "with tempfile.TemporaryDirectory() as d: open(d + r'\\y', 'w').write('1')\nr = os.path.exists(d)",
                       "r = os.path.realpath(tempfile.gettempdir()).lower().startswith(os.path.realpath(ST).lower())",
                       "r = os.environ['TEMP'] == os.environ['TMP'] == tempfile.gettempdir()", "r = os.listdir(os.path.dirname(tempfile.gettempdir()))",
                       find, "r = os.getpid()",
                       "fd, p = tempfile.mkstemp(); f = os.fdopen(fd, 'w'); f.write('ab'); f.close(); r = os.path.getsize(p)"});
    INFO(out.dump());
    CHECK(out[0] == "abc");
    CHECK(out[1] == 1);
    CHECK(out[2] == false);
    CHECK(out[3] == true);
    CHECK(out[4] == true);
    CHECK(out[5].size() == 1); // the old one is gone
    CHECK(out[6] == json::array({"G1 X1"}));
    CHECK(out[7] != ::GetCurrentProcessId());
    CHECK(out[8] == 2);
    CHECK(fx.user.ui.asked.empty());

    // Sliced again, then another project: the copies follow.
    write_bytes(folder / ("." + pid + ".0.gcode"), "G1 X2 Y2");
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(fx.run({find})[0] == json::array({"G1 X2 Y2"}));
    fx.user.ui.slices = (fx.user.tmp.path() / "empty").string();
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(fx.run({find})[0] == json::array());

    const fs::path temp = fx.storage() / ".edge-tmp";
    CHECK(fs::exists(temp));
    PluginManager::instance().unload_plugin(k_plugin);
    plugin_ipc::PluginHostClient::instance().shutdown();
    for (int i = 0; i < 100 && fs::exists(temp); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_FALSE(fs::exists(temp));
}

TEST_CASE("Plugin user files: a folder Windows keeps the sandbox out of is saved into by EdgeSlicer",
          "[PluginUserFiles][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    HostedFixture fx("leftout");
    if (!fx.plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    REQUIRE(fx.load());

    // The user may change what is in the folder, but not who else may (a drive root, a shared folder).
    const fs::path shared = fx.user.tmp.path() / "shared";
    fs::create_directories(shared);
    HANDLE token = nullptr;
    REQUIRE(::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token));
    std::vector<BYTE> buf(512);
    DWORD             used = 0;
    REQUIRE(::GetTokenInformation(token, TokenUser, buf.data(), DWORD(buf.size()), &used));
    ::CloseHandle(token);
    LPWSTR sid = nullptr;
    REQUIRE(::ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &sid));
    const std::wstring sddl = L"D:P(A;OICI;0x1301bf;;;" + std::wstring(sid) + L")(A;OICI;RC;;;OW)";
    ::LocalFree(sid);
    PSECURITY_DESCRIPTOR sd = nullptr;
    REQUIRE(::ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr));
    const BOOL set = ::SetFileSecurityW(shared.c_str(), DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, sd);
    ::LocalFree(sd);
    REQUIRE(set);

    PluginPermissionMutation grant;
    grant.add.push_back({PluginPermissionCategory::FsReadWrite, shared.string() + "/*"});
    REQUIRE(PluginManager::instance().mutate_plugin_permissions(k_plugin, grant));
    const std::string s = "S = r'" + shared.string() + "'; ";
    const json        out = fx.run({s + "r = open(S + r'\\a.txt', 'w').write('abc')", s + "r = open(S + r'\\a.txt').read()",
                                    s + "r = os.path.isdir(S)"});
    INFO(out.dump());
    CHECK(out[0] == 3);
    CHECK(out[1] == "abc");
    CHECK(out[2] == true);
    CHECK(read_bytes(shared / "a.txt") == "abc");
    CHECK(fx.user.ui.asked.empty());
    CHECK(fx.user.ui.left_out.size() == 1);
}

TEST_CASE("Plugin user files: without the sandbox nothing is asked, and orcaslicer_model is there when a plugin looks",
          "[PluginUserFiles][PluginUnconfined][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    if (!plugin_ipc::unconfined_platform_supported())
        SKIP("the mode is not offered on this platform yet");
    HostedFixture fx("free");
    if (!fx.plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    ScopedAllowUnconfined allow;
    const std::string     pid    = std::to_string(::GetCurrentProcessId());
    const fs::path        folder = fx.user.tmp.path() / "session" / "Metadata";
    write_bytes(folder / ("." + pid + ".0.gcode"), "G1 X1");
    fx.user.ui.slices = folder.string();
    REQUIRE(fx.load());
    REQUIRE(plugin_ipc::choose_unconfined(k_plugin, fx.error));

    const json out = fx.run({"r = open(D + r'\\free.txt', 'w').write('abc')",
                             "r = glob.glob(os.path.join(tempfile.gettempdir(), 'orcaslicer_model', '*', '*#%d#*' % os.getpid(), 'Metadata', "
                             "'.%d.*.gcode' % os.getpid()))"});
    INFO(out.dump());
    CHECK(out[0] == 3);
    CHECK(fx.user.ui.asked.empty());
    REQUIRE(out[1].size() == 1);
    const fs::path copy = out[1][0].get<std::string>();
    CHECK(read_bytes(copy) == "G1 X1");
    PluginManager::instance().unload_plugin(k_plugin);
    plugin_ipc::PluginHostClient::instance().shutdown();
    for (int i = 0; i < 100 && fs::exists(copy.parent_path().parent_path()); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_FALSE(fs::exists(copy.parent_path().parent_path()));
}

// ---- copies of the open project --------------------------------------------------------------------

TEST_CASE("Plugin project copy: a question, a handle that only reads, and nothing left behind", "[PluginUserFiles][PluginProjectCopy]")
{
    ScopedDataDir data("projectcopy-answers");
    UserFolders   user("projectcopy-answers");
    static int    section = 0; // questions and copies of the last minute are counted per plugin
    Caller        plugin("ProjectCopy_" + std::to_string(++section));
    const auto    copy = [&] { return plugin.run(pf::k_method_project, json::object()); };
    const auto    left = [&] {
        std::size_t n = 0;
        if (fs::exists(plugin_import::staging_root()))
            for (const auto& e : fs::directory_iterator(plugin_import::staging_root()))
                n += e.path().filename().string().rfind("copy-", 0) == 0;
        return n;
    };

    SECTION("once holds for the run, and the file goes with the handle")
    {
        user.ui.answer             = pf::FolderAnswer::Once;
        const pf::FilesOutcome one = copy();
        INFO(one.error);
        REQUIRE(one.ok);
        REQUIRE(user.ui.project_asked.size() == 1);
        CHECK(user.ui.project_asked[0].plugin_name == "Probe " + plugin.key);
        CHECK(one.value["size"] == user.ui.project_bytes.size());
        const HANDLE h = handle_of(one);
        REQUIRE(h != nullptr);
        std::string text(64, '\0');
        DWORD       got = 0;
        CHECK(::ReadFile(h, text.data(), DWORD(text.size()), &got, nullptr));
        CHECK(text.substr(0, got) == user.ui.project_bytes);
        CHECK_FALSE(::WriteFile(h, "x", 1, &got, nullptr));
        ::CloseHandle(h);
        CHECK(left() == 0);

        const pf::FilesOutcome two = copy();
        CHECK(two.ok);
        ::CloseHandle(handle_of(two));
        CHECK(user.ui.project_asked.size() == 1);

        pf::begin_run(plugin.key);
        user.ui.answer = pf::FolderAnswer::Deny;
        CHECK(refused(copy().error));
        CHECK(user.ui.project_asked.size() == 2);
        CHECK(refused(copy().error)); // the No holds for the run
        CHECK(user.ui.project_asked.size() == 2);
        CHECK(user.ui.written == 2);
    }
    SECTION("no question while loading, in a slicing step, without a window, or while another is open")
    {
        user.ui.answer          = pf::FolderAnswer::Once;
        plugin.call.during_load = true;
        CHECK(refused(copy().error));
        plugin.call.during_load     = false;
        plugin.call.may_block_on_ui = false;
        const std::string why       = copy().error;
        CHECK(refused(why));
        CHECK(why.find("slicing step") != std::string::npos);
        plugin.call.may_block_on_ui = true;
        user.ui.window              = false;
        CHECK(refused(copy().error));
        user.ui.window = true;
        CHECK(user.ui.project_asked.empty());

        // From the folder question of the same plugin.
        std::string inner;
        user.ui.while_open = [&] { inner = copy().error; };
        CHECK(plugin.save(user.downloads / "a.stl", "x") == "");
        CHECK(refused(inner));
        CHECK(user.ui.project_asked.empty());
        CHECK(user.ui.written == 0);
    }
    SECTION("the questions count together with the ones about folders")
    {
        for (int i = 0; i < 3; ++i) {
            fs::create_directories(user.downloads / std::to_string(i));
            CHECK(refused(plugin.save(user.downloads / std::to_string(i) / "a.stl", "x")));
        }
        CHECK(refused(copy().error));
        CHECK(user.ui.project_asked.empty());
    }
    SECTION("without the sandbox there is no question, and the other refusals stay")
    {
        plugin.call.unconfined     = true;
        const pf::FilesOutcome one = copy();
        CHECK(one.ok);
        ::CloseHandle(handle_of(one));
        plugin.call.may_block_on_ui = false;
        CHECK(refused(copy().error));
        CHECK(user.ui.project_asked.empty());
    }
    SECTION("a copy that could not be made is an error with its reason, and leaves no file")
    {
        user.ui.answer        = pf::FolderAnswer::Once;
        user.ui.project_error = "a G-code file is open, not a project";
        const pf::FilesOutcome o = copy();
        CHECK_FALSE(o.ok);
        CHECK(o.error == user.ui.project_error);
        CHECK(left() == 0);
        user.ui.project_error.clear();
        pf::set_project_copy_limit_for_testing(4);
        const pf::FilesOutcome big = copy();
        pf::set_project_copy_limit_for_testing(0);
        CHECK_FALSE(big.ok);
        CHECK(big.error == "the project is too large to hand over");
        CHECK(left() == 0);
    }
    SECTION("so many copies in a minute, also over runs and a new helper")
    {
        plugin.call.unconfined = true;
        int made               = 0;
        for (int i = 0; i < 25; ++i) {
            const pf::FilesOutcome o = copy();
            made += o.ok;
            if (o.ok)
                ::CloseHandle(handle_of(o));
            pf::begin_run(plugin.key);
            pf::forget(plugin.key);
        }
        CHECK(made == 20);
        CHECK(refused(copy().error));
    }
}

TEST_CASE("Plugin project copy: a sandboxed plugin exports and reads the 3MF with the calls of published plugins",
          "[PluginUserFiles][PluginProjectCopy][PluginIpc][Python][spawn][slow]")
{
    if (!plugin_ipc::helper_exists())
        SKIP("edge-plugin-host is not next to the test binary");
    HostedFixture fx("projectcopy");
    if (!fx.plugin_system.initialized)
        SKIP("Bundled Python interpreter unavailable: " + PythonInterpreter::instance().last_error());
    fx.user.ui.project_bytes = std::string(3 * 1024 * 1024 + 7, 'm') + "end"; // more than one piece
    const std::string size   = std::to_string(fx.user.ui.project_bytes.size());
    REQUIRE(fx.load());
    // orca.host.plater() answers without a wx application.
    struct ScopedPlater
    {
        ScopedPlater() { host_bindings::set_plater_for_testing(true); }
        ~ScopedPlater() { host_bindings::set_plater_for_testing(false); }
    } plater;

    const std::string ask = "orca.host.plater().export_3mf_copy(ST + r'\\p.3mf')";
    json              out = fx.run({"r = AT_LOAD['copy']", ask, "r = os.path.exists(ST + r'\\p.3mf')", ask});
    INFO(out.dump());
    CHECK(out[0] == "RuntimeError");    // while it loads there is no orca.host.plater()
    CHECK(out[1] == "PermissionError"); // the answer is No
    CHECK(out[2] == false);
    CHECK(out[3] == "PermissionError");
    CHECK(fx.user.ui.project_asked.size() == 1);

    fx.user.ui.answer = pf::FolderAnswer::Once;
    out               = fx.run({
        "r = orca.host.plater().export_3mf_copy(ST + r'\\p.3mf') is None and os.path.getsize(ST + r'\\p.3mf')",
        "r = open(ST + r'\\p.3mf', 'rb').read()[-3:].decode()",
        "orca.host.plater().export_3mf_copy(path=os.path.join(tempfile.mkdtemp(), 'T.3MF')); r = 'temp'",
        "orca.host.plater().export_3mf_copy(ST + r'\\p.zip')",
        "orca.host.plater().export_3mf_copy('')",
        "orca.host.plater().export_3mf_copy(ST + r'\\missing\\p.3mf')",
        "orca.host.plater().export_3mf_copy(r'C:\\Windows\\p.3mf')",
        "orca.host.plater().export_3mf_copy(ST + r'\\kept.3mf'); os.rename(ST + r'\\kept.3mf', ST + r'\\mine.3mf'); r = 1",
        "orca.host.plater().export_3mf_copy(ST + r'\\edited.3mf'); r = open(ST + r'\\edited.3mf', 'ab').write(b'x')",
        "r = orca.host.plater().export_3mf_copy(D + r'\\down.3mf')",
        "try:\n    orca.host.plater().export_3mf_copy(ST + r'\\p.zip')\nexcept ValueError as e:\n    r = str(e)"});
    INFO(out.dump());
    CHECK(out[0].dump() == size);
    CHECK(out[1] == "end");
    CHECK(out[2] == "temp");
    CHECK(out[3] == "ValueError");
    CHECK(out[4] == "ValueError");
    CHECK(out[5] == "RuntimeError");
    CHECK(out[6] == "PermissionError");
    CHECK(out[7] == 1);
    CHECK(out[8] == 1);
    CHECK(out[9].is_null());
    CHECK(out[10] == "export_3mf_copy() needs a path ending in .3mf");
    CHECK(fx.user.ui.project_asked.size() == 2);
    CHECK(fx.user.ui.asked.size() == 1); // Downloads, by the rules for any file
    CHECK(fs::file_size(fx.user.downloads / "down.3mf") == fx.user.ui.project_bytes.size());
    CHECK_FALSE(fx.permissions().project_copy);

    // A reason from EdgeSlicer arrives as OrcaSlicer's kind of error; its own text about the 3D view as it is.
    fx.user.ui.answer        = pf::FolderAnswer::Always;
    fx.user.ui.project_error = "export_3mf_copy() needs the 3D view, which is not ready yet";
    const std::string catches = "try:\n    " + ask + "\nexcept RuntimeError as e:\n    r = str(e)";
    out                       = fx.run({catches});
    CHECK(out[0] == fx.user.ui.project_error);
    fx.user.ui.project_error = "a G-code file is open, not a project";
    out                      = fx.run({catches});
    CHECK(out[0].get<std::string>().rfind("Failed to write ", 0) == 0);
    CHECK(out[0].get<std::string>().find(fx.user.ui.project_error) != std::string::npos);
    fx.user.ui.project_error.clear();
    CHECK(fx.permissions().project_copy);
    CHECK(fx.user.ui.project_asked.size() == 3); // Always: not asked again

    // The helper stops: its copies go, what the plugin made of them stays, and it cannot name other files.
    const fs::path storage = fx.storage();
    fx.run({"import _edge_files\n_edge_files.call('host.files.project_copied', {'path': D + r'\\down.3mf'})",
            // In its storage, but named so that opening it could lead to a device or another computer.
            "import _edge_files\n_edge_files.call('host.files.project_copied', {'path': '\\\\\\\\?\\\\' + ST + r'\\mine.3mf'})"});
    CHECK(fx.run({"r = " + ask})[0].is_null());
    CHECK(fx.user.ui.project_asked.size() == 3);
    CHECK(fs::exists(storage / "p.3mf"));
    PluginManager::instance().unload_plugin(k_plugin);
    plugin_ipc::PluginHostClient::instance().shutdown();
    for (int i = 0; i < 100 && fs::exists(storage / "p.3mf"); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK_FALSE(fs::exists(storage / "p.3mf"));
    CHECK(fs::exists(storage / "mine.3mf"));
    CHECK(fs::exists(storage / "edited.3mf"));
    CHECK(fs::exists(fx.user.downloads / "down.3mf"));

    // Taken back on the Permissions page.
    PluginPermissionMutation take;
    take.project_copy = false;
    REQUIRE(PluginManager::instance().mutate_plugin_permissions(k_plugin, take));
    CHECK_FALSE(fx.permissions().project_copy);
}

#endif // _WIN32
