#include <catch2/catch.hpp>

// Edge, the MCP port: the copies project_open makes under <datadir>/mcp/in are removed, and nothing else is
// (McpInbox.hpp). Each case has its own data folder in the temp folder.

#include "automation_test_utils.hpp"
#include "slic3r/GUI/Mcp/McpInbox.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

#include <cstdlib>
#include <string>

using namespace Slic3r::GUI::Mcp;
namespace fs = boost::filesystem;

namespace {

void write(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    fs::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

// A copy as project_open makes it: <data>/mcp/in/<folder>/<name>.
fs::path copy_in(const fs::path& data, const char* folder, const char* name = "cube.3mf")
{
    const fs::path file = data / "mcp" / "in" / folder / name;
    write(file, "a project");
    return file;
}

// A link to a folder that needs no privilege: a junction on Windows, a symbolic link elsewhere.
bool link_folder(const fs::path& link, const fs::path& target)
{
#ifdef _WIN32
    const std::string command = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>&1";
    return std::system(command.c_str()) == 0;
#else
    boost::system::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}

} // namespace

TEST_CASE("a copy this process made is removed with its folder, and only that", "[McpInbox]")
{
    ScopedTemporaryDir data("edge-inbox");
    const fs::path     first  = copy_in(data.path(), "20261209-100000-1");
    const fs::path     second = copy_in(data.path(), "20261209-100000-2");
    const fs::path     others = copy_in(data.path(), "20261209-090000-7"); // another window's: never noted
    InboxCopies        copies;
    copies.add(first);
    copies.add(second);
    REQUIRE(copies.size() == 2);

    // The project on screen stays.
    CHECK(copies.remove(data.path(), second) == 1);
    CHECK_FALSE(fs::exists(first.parent_path()));
    CHECK(fs::exists(second));
    CHECK(fs::exists(others));
    CHECK(copies.size() == 1);

    CHECK(copies.remove(data.path()) == 1);
    CHECK_FALSE(fs::exists(second.parent_path()));
    CHECK(fs::exists(others));
    CHECK(fs::exists(data.path() / "mcp" / "in"));
    CHECK(copies.size() == 0);
    CHECK(copies.remove(data.path()) == 0);
}

TEST_CASE("a copy the app saved into stays, and so does a folder that holds something else", "[McpInbox]")
{
    ScopedTemporaryDir data("edge-inbox");
    const fs::path     saved = copy_in(data.path(), "a");
    const fs::path     plain = copy_in(data.path(), "b");
    InboxCopies        copies;
    copies.add(saved);
    copies.add(plain);
    write(saved, "a project, with the user's work in it");
    write(plain.parent_path() / "notes.txt", "not ours");

    CHECK(copies.remove(data.path()) == 1);
    CHECK(fs::exists(saved));
    CHECK_FALSE(fs::exists(plain));
    CHECK(fs::exists(plain.parent_path() / "notes.txt"));
    // Forgotten all the same: it is the user's file now.
    CHECK(copies.size() == 0);
}

TEST_CASE("nothing outside the inbox is removed", "[McpInbox]")
{
    ScopedTemporaryDir data("edge-inbox");
    ScopedTemporaryDir outside("edge-outside");
    fs::create_directories(data.path() / "mcp" / "in");
    InboxCopies copies;

    // A file noted from somewhere else.
    const fs::path elsewhere = outside.path() / "x" / "cube.3mf";
    write(elsewhere, "a project");
    copies.add(elsewhere);
    // A file directly in the inbox, and one a folder too deep.
    const fs::path flat = data.path() / "mcp" / "in" / "cube.3mf";
    write(flat, "a project");
    copies.add(flat);
    const fs::path deep = data.path() / "mcp" / "in" / "a" / "b" / "cube.3mf";
    write(deep, "a project");
    copies.add(deep);
    // A folder where the copy was.
    const fs::path folder = copy_in(data.path(), "c");
    copies.add(folder);
    fs::remove(folder);
    fs::create_directories(folder);

    CHECK(copies.remove(data.path()) == 0);
    CHECK(fs::exists(elsewhere));
    CHECK(fs::exists(flat));
    CHECK(fs::exists(deep));
    CHECK(fs::is_directory(folder));
}

TEST_CASE("a link put where a copy's folder was leads nowhere: what it points to stays", "[McpInbox]")
{
    ScopedTemporaryDir data("edge-inbox");
    ScopedTemporaryDir outside("edge-outside");
    const fs::path     copy = copy_in(data.path(), "a");
    InboxCopies        copies;
    copies.add(copy);

    // The folder goes and a link to a folder outside takes its name; the file there looks like the copy.
    const fs::path treasure = outside.path() / "cube.3mf";
    fs::create_directories(outside.path());
    fs::rename(copy, treasure);
    fs::remove(copy.parent_path());
    if (!link_folder(copy.parent_path(), outside.path())) {
        WARN("no folder link could be made here: the case did not run");
        return;
    }
    REQUIRE(fs::exists(copy)); // through the link
    CHECK(copies.remove(data.path()) == 0);
    CHECK(fs::exists(treasure));
    boost::system::error_code ec;
    fs::remove(copy.parent_path(), ec);
}

TEST_CASE("an inbox that is itself a link is not cleaned", "[McpInbox]")
{
    ScopedTemporaryDir data("edge-inbox");
    ScopedTemporaryDir outside("edge-outside");
    fs::create_directories(data.path() / "mcp");
    const fs::path inbox = data.path() / "mcp" / "in";
    if (!link_folder(inbox, outside.path())) {
        WARN("no folder link could be made here: the case did not run");
        return;
    }
    const fs::path copy = inbox / "a" / "cube.3mf";
    write(copy, "a project");
    InboxCopies copies;
    copies.add(copy);
    CHECK(copies.remove(data.path()) == 0);
    CHECK(fs::exists(outside.path() / "a" / "cube.3mf"));
    boost::system::error_code ec;
    fs::remove(inbox, ec);
}
