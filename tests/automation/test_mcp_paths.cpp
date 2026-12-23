#include <catch2/catch.hpp>

#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "automation_test_utils.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>

#include <boost/nowide/fstream.hpp>

#include <cstdlib>
#include <ctime>
#include <iterator>
#include <string>

using namespace Slic3r::GUI::Mcp;
namespace fs = boost::filesystem;

TEST_CASE("files saved without a path go to the run's folder when the command line gave one", "[Mcp]")
{
    ScopedTemporaryDir datadir("orca-mcp");
    // The data folder and the run's folder are process-wide: both go back however the case ends.
    struct Restore
    {
        std::string data_dir = Slic3r::data_dir();
        ~Restore()
        {
            set_run_output_dir({});
            Slic3r::set_data_dir(data_dir);
        }
    } restore;
    Slic3r::set_data_dir(datadir.string());

    const fs::path default_dir = output_dir();
    CHECK(default_dir.filename() == "out");
    CHECK(default_dir.parent_path().filename() == "automation");
    CHECK(default_dir.parent_path().parent_path() == datadir.path());
    CHECK(fs::is_directory(default_dir));

    const fs::path run_dir = datadir.path() / "x";
    REQUIRE_FALSE(fs::exists(run_dir));
    set_run_output_dir(run_dir);
    CHECK(output_dir() == run_dir);
    CHECK(fs::is_directory(run_dir));

    set_run_output_dir({});
    CHECK(output_dir() == default_dir);
}

TEST_CASE("a replay with no out_dir writes into a new folder of the temp folder, or of the run's folder", "[Mcp]")
{
    ScopedTemporaryDir temp("orca-mcp");
    // The temporary folder and the run's folder are process-wide: both go back however the case ends.
    struct Restore
    {
        std::string temporary_dir = Slic3r::temporary_dir();
        ~Restore()
        {
            set_run_output_dir({});
            Slic3r::set_temporary_dir(temporary_dir);
        }
    } restore;
    Slic3r::set_temporary_dir(temp.string());

    std::tm local{};
    local.tm_year      = 2026 - 1900;
    local.tm_mon       = 10;
    local.tm_mday      = 21;
    local.tm_hour      = 9;
    local.tm_min       = 5;
    local.tm_sec       = 7;
    local.tm_isdst     = -1;
    const std::time_t when = std::mktime(&local);

    const fs::path first = replay_output_dir(when);
    CHECK(first == temp.path() / "orca_action_replay" / "replay-20261121-090507");
    CHECK_FALSE(fs::exists(first));

    // A run creates its folder; one started in the same second, as a replay that the first runs as a step, gets another.
    fs::create_directories(first);
    CHECK(replay_output_dir(when).filename() == "replay-20261121-090507-2");
    fs::create_directories(first.parent_path() / "replay-20261121-090507-2");
    CHECK(replay_output_dir(when).filename() == "replay-20261121-090507-3");

    const fs::path run_dir = temp.path() / "run";
    set_run_output_dir(run_dir);
    CHECK(replay_output_dir(when) == run_dir / "replay-20261121-090507");
}

// Edge (export_gcode review fix): the confinement of <datadir>/mcp/out.
namespace {

void write_text(const fs::path& file, const std::string& text)
{
    boost::nowide::ofstream out(file.string(), std::ios::binary);
    out << text;
}

std::string read_text(const fs::path& file)
{
    boost::nowide::ifstream in(file.string(), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// A link to a folder as a user without admin rights can make one: a junction on Windows, a symbolic link elsewhere.
bool make_folder_link(const fs::path& link, const fs::path& target)
{
#ifdef _WIN32
    const std::string command = "cmd /c mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>nul";
    return std::system(command.c_str()) == 0 && fs::exists(link);
#else
    boost::system::error_code ec;
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}

} // namespace

TEST_CASE("mcp/out is accepted only as the data folder's own folder", "[Mcp]")
{
    ScopedTemporaryDir temp("orca-mcp-out");
    const fs::path     datadir = temp.path() / "dd";
    const fs::path     out     = datadir / "mcp" / "out";
    fs::create_directories(out);
    CHECK(is_own_mcp_folder(out, datadir, "out"));
    CHECK(is_own_mcp_folder(datadir / "mcp" / "." / "out", datadir, "out"));
    CHECK_FALSE(is_own_mcp_folder(datadir / "mcp", datadir, "out"));
    CHECK_FALSE(is_own_mcp_folder(datadir / "mcp" / "missing", datadir, "out"));
    CHECK_FALSE(is_own_mcp_folder(temp.path(), datadir, "out"));

    // A second data folder whose mcp/out, then whose mcp, is a link to a folder elsewhere (inside this temp folder).
    const fs::path elsewhere = temp.path() / "elsewhere";
    fs::create_directories(elsewhere / "out");
    const fs::path dd2 = temp.path() / "dd2";
    fs::create_directories(dd2 / "mcp");
    const fs::path dd3 = temp.path() / "dd3";
    fs::create_directories(dd3);
    if (make_folder_link(dd2 / "mcp" / "out", elsewhere / "out") && make_folder_link(dd3 / "mcp", elsewhere)) {
        CHECK(fs::exists(dd2 / "mcp" / "out"));
        CHECK_FALSE(is_own_mcp_folder(dd2 / "mcp" / "out", dd2, "out"));
        CHECK_FALSE(is_own_mcp_folder(dd3 / "mcp" / "out", dd3, "out"));
        // A link at the name of the file is not a plain file: refused even with overwrite, and left as it is.
        fs::create_directories(out);
        if (make_folder_link(out / "linked.gcode", elsewhere / "out")) {
            CHECK(prepare_output_file(out / "linked.gcode", true) == "not_a_file");
            CHECK(fs::exists(elsewhere / "out"));
            fs::remove(out / "linked.gcode");
        }
        // Take the links away first, so the temp folder's clean-up never walks through one.
        boost::system::error_code ec;
        fs::remove(dd2 / "mcp" / "out", ec);
        fs::remove(dd3 / "mcp", ec);
    } else {
        WARN("could not make a folder link here: the link cases of is_own_mcp_folder were not run");
    }
}

TEST_CASE("an export never writes through a file that is already at its name", "[Mcp]")
{
    ScopedTemporaryDir temp("orca-mcp-out");
    const fs::path     out = temp.path() / "dd" / "mcp" / "out";
    fs::create_directories(out);
    const fs::path elsewhere = temp.path() / "elsewhere";
    fs::create_directories(elsewhere);

    CHECK(prepare_output_file(out / "new.gcode", false) == "");
    CHECK(prepare_output_file(out / "new.gcode", true) == "");

    write_text(out / "old.gcode", "old");
    CHECK(prepare_output_file(out / "old.gcode", false) == "exists");
    CHECK(fs::exists(out / "old.gcode"));
    CHECK(prepare_output_file(out / "old.gcode", true) == "");
    CHECK_FALSE(fs::exists(out / "old.gcode"));

    fs::create_directories(out / "folder.gcode");
    CHECK(prepare_output_file(out / "folder.gcode", true) == "not_a_file");
    CHECK(fs::is_directory(out / "folder.gcode"));

    // A hard link (no admin rights needed on NTFS): overwriting breaks the link; the other name keeps its bytes.
    const fs::path victim = elsewhere / "victim.txt";
    write_text(victim, "keep me");
    boost::system::error_code ec;
    fs::create_hard_link(victim, out / "hard.gcode", ec);
    if (!ec) {
        CHECK(prepare_output_file(out / "hard.gcode", false) == "exists");
        CHECK(prepare_output_file(out / "hard.gcode", true) == "");
        CHECK_FALSE(fs::exists(out / "hard.gcode"));
        write_text(out / "hard.gcode", "new bytes");
        CHECK(read_text(victim) == "keep me");
    } else {
        WARN("could not make a hard link here: the hard link case was not run");
    }

    // A symbolic link to a file (needs a privilege or developer mode on Windows): refused and left alone.
    fs::create_symlink(victim, out / "soft.gcode", ec);
    if (!ec) {
        CHECK(prepare_output_file(out / "soft.gcode", true) == "not_a_file");
        CHECK(read_text(victim) == "keep me");
        fs::remove(out / "soft.gcode", ec);
    } else {
        WARN("could not make a symbolic link here: the symbolic link case was not run");
    }
}
