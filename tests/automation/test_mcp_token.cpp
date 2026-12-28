#include <catch2/catch.hpp>

#include "slic3r/GUI/Mcp/McpToken.hpp"
#include "automation_test_utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/nowide/fstream.hpp>
#include <nlohmann/json.hpp>

#include <string>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <tlhelp32.h>
#else
#include <unistd.h>
#endif

using namespace Slic3r::GUI::Mcp;
namespace fs = boost::filesystem;

namespace {

// Above every platform's pid range, so no process has it.
constexpr int kNoSuchPid = 0x7FFFFFF0;

int this_pid()
{
#ifdef _WIN32
    return int(GetCurrentProcessId());
#else
    return int(getpid());
#endif
}

// A running process other than this one: the one that started the test run.
int other_running_pid()
{
#ifdef _WIN32
    const DWORD     self     = GetCurrentProcessId();
    HANDLE          snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD parent = 0;
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry))
        if (entry.th32ProcessID == self) {
            parent = entry.th32ParentProcessID;
            break;
        }
    CloseHandle(snapshot);
    return int(parent);
#else
    return int(getppid());
#endif
}

#ifdef _WIN32
// What the access list of `path` holds: how many entries, whether each is for this process's user, whether any is
// inherited, and whether the list takes nothing from the folder above.
struct AccessList
{
    bool read      = false;
    int  entries   = 0;
    bool all_mine  = true;
    bool inherited = false;
    bool protects  = false;
};

AccessList access_list(const fs::path& path)
{
    AccessList           out;
    PACL                 dacl       = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    std::wstring         name       = path.wstring();
    if (GetNamedSecurityInfoW(&name[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &descriptor) != ERROR_SUCCESS)
        return out;
    HANDLE token = nullptr;
    DWORD  size  = 0;
    OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token);
    GetTokenInformation(token, TokenUser, nullptr, 0, &size);
    std::string buffer(size, '\0');
    const bool  got = size != 0 && GetTokenInformation(token, TokenUser, &buffer[0], size, &size);
    CloseHandle(token);
    SECURITY_DESCRIPTOR_CONTROL control  = 0;
    DWORD                       revision = 0;
    if (got && dacl != nullptr && GetSecurityDescriptorControl(descriptor, &control, &revision)) {
        out.read     = true;
        out.protects = (control & SE_DACL_PROTECTED) != 0;
        out.entries  = int(dacl->AceCount);
        for (DWORD i = 0; i < dacl->AceCount; ++i) {
            void* ace = nullptr;
            if (!GetAce(dacl, i, &ace))
                continue;
            const auto* header = static_cast<ACE_HEADER*>(ace);
            out.inherited      = out.inherited || (header->AceFlags & INHERITED_ACE) != 0;
            const bool allow   = header->AceType == ACCESS_ALLOWED_ACE_TYPE;
            out.all_mine = out.all_mine && allow &&
                           EqualSid(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart, reinterpret_cast<TOKEN_USER*>(&buffer[0])->User.Sid) != 0;
        }
    }
    LocalFree(descriptor);
    return out;
}
#endif

void write_server(const fs::path& datadir, int port, int pid)
{
    std::string err;
    REQUIRE(write_discovery(datadir, {{"port", port}, {"pid", pid}}, err));
}

} // namespace

// Edge (mcp gaps 20): copies that share a data folder each publish their own port.
TEST_CASE("a named copy has a discovery file of its own beside the one without a name", "[Mcp]")
{
    ScopedTemporaryDir datadir("orca-mcp-instance");
    std::string        err;
    write_server(datadir.path(), 1111, this_pid());
    REQUIRE(write_discovery(datadir.path(), {{"port", 2222}, {"pid", this_pid()}}, err, "b"));
    CHECK(discovery_path(datadir.path()) == datadir.path() / "mcp" / "server.json");
    CHECK(discovery_path(datadir.path(), "b") == datadir.path() / "mcp" / "instance-b" / "server.json"); // as edge_mcp.py looks for it
    CHECK(load_discovery(datadir.path()).value("port", 0) == 1111);
    CHECK(load_discovery(datadir.path(), "b").value("port", 0) == 2222);
    CHECK(load_discovery(datadir.path(), "c").is_null());
#ifdef _WIN32
    const AccessList one = access_list(discovery_path(datadir.path(), "b"));
    REQUIRE(one.read);
    CHECK(one.entries == 1);
    CHECK(one.all_mine);
#endif
    // Each goes with its own copy.
    remove_discovery(datadir.path(), "b");
    CHECK(load_discovery(datadir.path(), "b").is_null());
    CHECK(load_discovery(datadir.path()).value("port", 0) == 1111);
    remove_discovery(datadir.path());
    CHECK(load_discovery(datadir.path()).is_null());
}

TEST_CASE("the mcp folder and the token files in it are this user's alone", "[Mcp]")
{
    ScopedTemporaryDir datadir("orca-mcp");
    std::string        err;
    const std::string  token = load_or_create_token(datadir.path(), err);
    REQUIRE(token.size() == 64);
    write_server(datadir.path(), 13619, this_pid());
    const fs::path dir = mcp_dir(datadir.path());
    CHECK(mcp_dir_private_error(datadir.path()).empty());
#ifdef _WIN32
    // The folder: one entry, this user's, its own and not taken from the temporary folder above.
    const AccessList folder = access_list(dir);
    REQUIRE(folder.read);
    CHECK(folder.entries == 1);
    CHECK(folder.all_mine);
    CHECK(folder.protects);
    CHECK_FALSE(folder.inherited);
    // What is written inside gets that entry by inheritance and no other, a later folder included.
    fs::create_directories(dir / "in");
    for (const fs::path& inside : {dir / "token", discovery_path(datadir.path()), dir / "in"}) {
        INFO(inside.filename().string());
        const AccessList one = access_list(inside);
        REQUIRE(one.read);
        CHECK(one.entries == 1);
        CHECK(one.all_mine);
        CHECK(one.inherited);
    }
    // A folder that was there before, with what its parent gave it, is made private all the same.
    ScopedTemporaryDir older("orca-mcp-older");
    fs::create_directories(older.path() / "mcp");
    {
        boost::nowide::ofstream out((older.path() / "mcp" / "token").string().c_str());
        out << "left by an earlier run\n";
    }
    mcp_dir(older.path());
    CHECK(access_list(older.path() / "mcp").protects);
    const AccessList left = access_list(older.path() / "mcp" / "token");
    CHECK(left.entries == 1);
    CHECK(left.all_mine);
#else
    CHECK((fs::status(dir).permissions() & (fs::group_all | fs::others_all)) == fs::no_perms);
    CHECK((fs::status(dir / "token").permissions() & (fs::group_all | fs::others_all)) == fs::no_perms);
#endif
    // The token survives the next start.
    CHECK(load_or_create_token(datadir.path(), err) == token);
}

TEST_CASE("the discovery file is removed only by the process that wrote it", "[Mcp]")
{
    ScopedTemporaryDir datadir("orca-mcp");

    SECTION("another window's file stays")
    {
        write_server(datadir.path(), 13619, other_running_pid());
        remove_discovery(datadir.path());
        CHECK(fs::exists(discovery_path(datadir.path())));
    }
    SECTION("this window's file goes")
    {
        write_server(datadir.path(), 13619, this_pid());
        remove_discovery(datadir.path());
        CHECK_FALSE(fs::exists(discovery_path(datadir.path())));
    }
    SECTION("a file that names no owner goes")
    {
        std::string err;
        mcp_dir(datadir.path());
        REQUIRE(write_private_file(discovery_path(datadir.path()), "not json", err));
        remove_discovery(datadir.path());
        CHECK_FALSE(fs::exists(discovery_path(datadir.path())));
    }
}

TEST_CASE("a port is held by another window only when the discovery file names it and a running process", "[Mcp]")
{
    ScopedTemporaryDir datadir("orca-mcp");
    const int          port = 13619;

    CHECK_FALSE(discovery_held_by_other(datadir.path(), port));

    write_server(datadir.path(), port, other_running_pid());
    CHECK(discovery_held_by_other(datadir.path(), port));
    CHECK_FALSE(discovery_held_by_other(datadir.path(), port + 1));

    write_server(datadir.path(), port, this_pid());
    CHECK_FALSE(discovery_held_by_other(datadir.path(), port));

    // A window that crashed leaves its file behind.
    write_server(datadir.path(), port, kNoSuchPid);
    CHECK_FALSE(discovery_held_by_other(datadir.path(), port));
}
