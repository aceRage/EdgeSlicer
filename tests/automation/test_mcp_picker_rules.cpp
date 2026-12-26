#include <catch2/catch.hpp>

// Edge, the MCP port: what a command may answer a file or folder picker with (McpPickerRules.hpp). No test names a real
// share or a real data folder.

#include "automation_test_utils.hpp"
#include "slic3r/GUI/Mcp/McpInbox.hpp"
#include "slic3r/GUI/Mcp/McpPaths.hpp"
#include "slic3r/GUI/Mcp/McpPickerRules.hpp"

#include <boost/filesystem.hpp>
#include <boost/filesystem/fstream.hpp>

#include <string>
#include <vector>

using namespace Slic3r::GUI::Mcp;
namespace fs = boost::filesystem;

namespace {

const std::vector<PickerFilter> kModels{{"Models", {"*.stl", "*.3mf"}}, {"G-code", {"*.gcode.3mf", "*.gcode"}}};
const std::vector<PickerFilter> kAnything{{"All files", {"*.*"}}};

void write(const fs::path& file, const std::string& text)
{
    fs::create_directories(file.parent_path());
    fs::ofstream(file, std::ios::binary) << text;
}

RemoteProbe nothing_remote()
{
    RemoteProbe probe;
    probe.by_name = [](const fs::path&) { return false; };
    probe.by_file = [](const fs::path&) { return false; };
    return probe;
}

std::string utf8(const fs::path& path) { return path_to_utf8(path); }

} // namespace

TEST_CASE("a picker's file types are read as the system's dialog reads them", "[McpPickerRules][Edge]")
{
    CHECK(split_patterns("*.stl; *.3mf ;;*.STEP") == std::vector<std::string>{"*.stl", "*.3mf", "*.STEP"});
    CHECK(split_patterns("").empty());
    CHECK(split_patterns(" ; ").empty());

    CHECK(matches_pattern("Cube.STL", "*.stl"));
    CHECK(matches_pattern("plate.gcode.3mf", "*.gcode.3mf"));
    CHECK(matches_pattern("noextension", "*.*"));
    CHECK(matches_pattern("a.b.c", "*.?"));
    CHECK_FALSE(matches_pattern("cube.stl.exe", "*.stl"));
    CHECK_FALSE(matches_pattern("stl", "*.stl"));

    CHECK(filter_of("cube.stl", kModels) == 0);
    CHECK(filter_of("cube.gcode", kModels) == 1);
    CHECK(filter_of("cube.gcode", kModels, 0) == -1);
    CHECK(filter_of("cube.txt", kModels) == -1);
    CHECK(filter_of("cube.txt", {}) == 0);
    CHECK(filter_extension(kModels[1]) == ".gcode.3mf");
    CHECK(filter_extension(kAnything[0]).empty());
}

TEST_CASE("an open picker takes a local file of its own types, and nothing of the daily slicer's data", "[McpPickerRules][Edge]")
{
    ScopedTemporaryDir   dir("mcp-picker");
    const fs::path       cube  = dir.path() / "files" / "cube.stl";
    const fs::path       daily = dir.path() / "daily";
    const fs::path       kept  = daily / "user" / "kept.stl";
    const RemoteProbe    probe = nothing_remote();
    write(cube, "solid");
    write(kept, "solid");
    write(dir.path() / "files" / "notes.txt", "x");
    write(dir.path() / "files" / "tool.exe", "x");

    const PickedFile ok = picked_open_file(utf8(cube), kModels, -1, {daily}, probe);
    CHECK_FALSE(ok.refusal);
    CHECK(ok.filter == 0);
    CHECK(fs::equivalent(ok.path, cube));

    const auto code = [&](const std::string& path, const std::vector<PickerFilter>& filters, int filter = -1) {
        return picked_open_file(path, filters, filter, {daily}, probe).refusal.code;
    };
    CHECK(code(utf8(dir.path() / "files" / "notes.txt"), kModels) == "unsupported_type");
    CHECK(code(utf8(cube), kModels, 1) == "unsupported_type");
    CHECK_FALSE(code(utf8(dir.path() / "files" / "tool.exe"), kAnything).empty()); // a program, whatever the filter shows
    CHECK(code(utf8(kept), kModels) == "protected_folder");
    CHECK_FALSE(code("cube.stl", kModels).empty());                       // not absolute
    CHECK_FALSE(code("//192.0.2.1/share/cube.stl", kModels).empty());     // another machine
    CHECK_FALSE(code("https://example.com/cube.stl", kModels).empty());
    CHECK_FALSE(code(utf8(dir.path() / "files" / "missing.stl"), kModels).empty());

    // A link to the daily folder does not hide it. Making one may need a right the test does not have.
    boost::system::error_code ec;
    fs::create_directory_symlink(daily, dir.path() / "link", ec);
    if (!ec) {
        CHECK(code(utf8(dir.path() / "link" / "user" / "kept.stl"), kModels) == "protected_folder");
        fs::remove(dir.path() / "link", ec); // the link alone
    }
    // A folder that is not there protects nothing and breaks nothing.
    CHECK_FALSE(is_inside_any(cube, {dir.path() / "nowhere", fs::path()}));
}

TEST_CASE("a file on another machine is refused to a picker", "[McpPickerRules][Edge]")
{
    ScopedTemporaryDir dir("mcp-picker-remote");
    const fs::path     cube = dir.path() / "cube.stl";
    write(cube, "solid");
    RemoteProbe probe;
    probe.by_name = [](const fs::path&) { return true; };
    probe.by_file = [](const fs::path&) { return true; };
    CHECK(picked_open_file(utf8(cube), kModels, -1, {}, probe).refusal);
}

TEST_CASE("a save picker writes in the output folder only", "[McpPickerRules][Edge]")
{
    ScopedTemporaryDir dir("mcp-picker-save");
    const fs::path     out = dir.path() / "mcp" / "out";

    PickedFile named = picked_save_file("plate", kModels, 1, out);
    CHECK_FALSE(named.refusal);
    CHECK(named.path == out / "plate.gcode.3mf");
    CHECK(named.filter == 1);
    CHECK(picked_save_file("cube.stl", kModels, -1, out).path == out / "cube.stl");
    CHECK(picked_save_file(utf8(out / "cube.stl"), kModels, -1, out).path == out / "cube.stl");
    CHECK_FALSE(fs::exists(out)); // judged as text

    const auto code = [&](const std::string& name) { return picked_save_file(name, kModels, -1, out).refusal.code; };
    CHECK(code(utf8(dir.path() / "cube.stl")) == "outside_output_folder");
    CHECK(code(utf8(out / "deeper" / "cube.stl")) == "outside_output_folder");
    CHECK(code("../cube.stl") == "outside_output_folder");
    CHECK(code("..\\cube.stl") == "outside_output_folder");
    CHECK(code("cube.stl:stream") == "outside_output_folder");
    CHECK(code("//192.0.2.1/share/cube.stl") == "outside_output_folder");
    CHECK(code("") == "empty_name");
    CHECK(code(".hidden.stl") == "invalid_name");
    CHECK(code("con.stl") == "invalid_name");
    CHECK(picked_save_file("tool.exe", kAnything, -1, out).refusal.code == "unsupported_type");
}

TEST_CASE("a folder picker gets the output folder or a plain folder in it", "[McpPickerRules][Edge]")
{
    ScopedTemporaryDir dir("mcp-picker-folder");
    const fs::path     out = dir.path() / "out";
    fs::create_directories(out);

    CHECK(picked_folder(".", out).path == out);
    CHECK(picked_folder(utf8(out), out).path == out);
    const PickedFile made = picked_folder("parts", out);
    CHECK_FALSE(made.refusal);
    CHECK(made.path == out / "parts");
    CHECK(fs::is_directory(out / "parts"));
    CHECK_FALSE(picked_folder("parts", out).refusal);

    CHECK(picked_folder("..", out).refusal);
    CHECK(picked_folder("", out).refusal);
    CHECK(picked_folder(utf8(dir.path()), out).refusal.code == "outside_output_folder");
    write(out / "a_file", "x");
    CHECK(picked_folder("a_file", out).refusal.code == "not_a_folder");
    boost::system::error_code ec;
    fs::create_directory_symlink(dir.path(), out / "way_out", ec);
    if (!ec) {
        CHECK(picked_folder("way_out", out).refusal.code == "not_a_folder");
        fs::remove(out / "way_out", ec); // the link alone
    }
}

TEST_CASE("a preset with a setting no command sets is not imported", "[McpPickerRules][Edge]")
{
    CHECK_FALSE(check_preset_text(R"({"name": "A", "layer_height": "0.2"})"));
    CHECK(check_preset_text(R"({"name": "A", "post_process": ["run.bat"]})").code == "refused_key");
    CHECK(check_preset_text(R"({"name": "A", "print_host": "192.0.2.1"})").code == "refused_key");
    CHECK(check_preset_text("[1, 2]").code == "invalid_preset");
    CHECK(check_preset_text("not json").code == "invalid_preset");
}

TEST_CASE("a picked project is copied into the data folder under its own name", "[McpPickerRules][McpInbox][Edge]")
{
    ScopedTemporaryDir dir("mcp-picker-inbox");
    const fs::path     source = dir.path() / "from" / "part.3mf";
    write(source, "project");
    std::string    error;
    const fs::path one = copy_into_inbox(dir.path() / "data", source, error);
    const fs::path two = copy_into_inbox(dir.path() / "data", source, error);
    CHECK(error.empty());
    REQUIRE(fs::is_regular_file(one));
    REQUIRE(fs::is_regular_file(two));
    CHECK(one != two);
    CHECK(one.filename() == source.filename());
    CHECK(one.parent_path().parent_path() == dir.path() / "data" / "mcp" / "in");
    CHECK(copy_into_inbox(dir.path() / "data", dir.path() / "missing.3mf", error).empty());
    CHECK_FALSE(error.empty());
}
