#include <catch2/catch.hpp>

// Edge, phase 5 of the MCP port: which files project_open / project_import may read and what project_save may be
// told (McpFileRules.hpp). These are the checks on the text. The tool repeats them on the path the file system
// resolves (links, mapped drives), which needs a running copy.

#include "slic3r/GUI/Mcp/McpFileRules.hpp"

#include <string>

using namespace Slic3r::GUI::Mcp;

namespace {

std::string read_code(const std::string& path, FileUse use = FileUse::OpenProject, bool windows = true)
{
    return check_read_path(path, use, windows).code;
}

std::string save_code(const std::string& name)
{
    std::string file;
    return check_save_name(name, file).code;
}

} // namespace

// Edge (mcp gaps PR-01 review fix): preset_add_system's vendor is a file and folder name; only an enumerated id passes.
TEST_CASE("a vendor id is one vendor_list gives, never a path", "[McpFileRules]")
{
    const std::vector<std::string> known{"BBL", "Elegoo", "Co Print", "Wanhao France", "Z-Bolt", "iQ"};
    auto code = [&known](const std::string& vendor) { return check_vendor_id(vendor, known).code; };

    for (const char* ok : {"BBL", "Elegoo", "Co Print", "Wanhao France", "Z-Bolt", "iQ"})
        CHECK(code(ok) == "");

    CHECK(code("") == "empty_name");
    // Case variants, near misses and file names: exact match only.
    for (const char* bad : {"bbl", "Bbl", "BBL ", " BBL", "BBL.json", "BBL.", "elegoo", "IQ", "Custom", "blacklist", "OrcaFilamentLibrary"})
        CHECK(code(bad) == "no_such_vendor");
    // Traversal, separators, absolute and drive paths, UNC, streams, devices.
    for (const char* bad : {"..", ".", "../BBL", "..\\BBL", "BBL/..", "BBL\\..", "BBL/../BBL", "../../resources/profiles/BBL",
                            "..\\..\\resources\\profiles\\BBL", "/BBL", "\\BBL", "/etc/passwd", "C:BBL", "C:\\BBL", "C:/BBL",
                            "\\\\server\\share\\BBL", "//server/share/BBL", "\\\\?\\C:\\BBL", "BBL:stream", "nul", "NUL", "com1", "con.json"})
        CHECK(code(bad) == "no_such_vendor");
    CHECK(code(std::string("BBL\0x", 5)) == "no_such_vendor");
    CHECK(code(std::string(81, 'a')) == "no_such_vendor");

    // A hostile id that somehow got into the list is still refused by the plain-name rule.
    const std::vector<std::string> poisoned{"../../x", "a/b", "C:x", "..", "nul"};
    for (const std::string& bad : poisoned)
        CHECK(check_vendor_id(bad, poisoned).code == "no_such_vendor");
}

TEST_CASE("a local project file is read on Windows and elsewhere", "[McpFileRules]")
{
    CHECK(read_code("C:\\models\\cube.3mf") == "");
    CHECK(read_code("c:/models/Cube.3MF") == "");
    CHECK(read_code("D:\\a b\\..\\c\\x.3mf") == "");
    CHECK(read_code("/home/me/cube.3mf", FileUse::OpenProject, false) == "");
}

TEST_CASE("a path on another machine is refused before the file system sees it", "[McpFileRules]")
{
    for (bool windows : {true, false}) {
        CHECK(read_code("\\\\server\\share\\cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("//server/share/cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\/server/share/cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\\\?\\UNC\\server\\share\\cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\\\?\\C:\\models\\cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\\\.\\C:\\models\\cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\??\\C:\\models\\cube.3mf", FileUse::OpenProject, windows) == "network_path");
        CHECK(read_code("\\\\192.0.2.1\\c$\\cube.stl", FileUse::ImportModel, windows) == "network_path");
    }
}

TEST_CASE("an address is refused whatever its scheme", "[McpFileRules]")
{
    for (bool windows : {true, false}) {
        CHECK(read_code("https://example.com/cube.3mf", FileUse::OpenProject, windows) == "url");
        CHECK(read_code("http://127.0.0.1/cube.3mf", FileUse::OpenProject, windows) == "url");
        CHECK(read_code("file:///C:/models/cube.3mf", FileUse::OpenProject, windows) == "url");
        CHECK(read_code("file:C:/models/cube.3mf", FileUse::OpenProject, windows) == "url");
        CHECK(read_code("ftp://example.com/cube.stl", FileUse::ImportModel, windows) == "url");
        CHECK(read_code("orcaslicer://open?file=https://example.com/cube.3mf", FileUse::OpenProject, windows) == "url");
        CHECK(read_code("bambustudio:cube.3mf", FileUse::OpenProject, windows) == "url");
    }
}

TEST_CASE("a path that is not a full path is refused", "[McpFileRules]")
{
    CHECK(read_code("cube.3mf") == "relative_path");
    CHECK(read_code("models\\cube.3mf") == "relative_path");
    CHECK(read_code("..\\cube.3mf") == "relative_path");
    CHECK(read_code("C:cube.3mf") == "relative_path");   // relative to the drive's current folder
    CHECK(read_code("\\models\\cube.3mf") == "relative_path"); // relative to the current drive
    CHECK(read_code("/models/cube.3mf") == "relative_path");
    CHECK(read_code("models/cube.3mf", FileUse::OpenProject, false) == "relative_path");
    CHECK(read_code("") == "empty_path");
}

TEST_CASE("a path that names a stream, a device or a control character is refused", "[McpFileRules]")
{
    CHECK(read_code("C:\\models\\cube.3mf:hidden.3mf") == "invalid_path");
    CHECK(read_code("C:\\models\\cube.txt::$DATA.3mf") == "invalid_path");
    CHECK(read_code("C:\\models\\NUL.3mf") == "invalid_path");
    CHECK(read_code("C:\\con\\cube.3mf") == "invalid_path");
    CHECK(read_code("C:\\models\\COM1.3mf") == "invalid_path");
    CHECK(read_code("C:\\models\\lpt9.stl", FileUse::ImportModel) == "invalid_path");
    CHECK(read_code("C:\\models.\\cube.3mf") == "invalid_path");
    CHECK(read_code("C:\\models \\cube.3mf") == "invalid_path");
    CHECK(read_code(std::string("C:\\models\\cu\nbe.3mf")) == "invalid_path");
    CHECK(read_code(std::string("C:\\models\\cube.3mf") + std::string(1, '\0') + ".exe") == "invalid_path");
    CHECK(read_code("C:\\" + std::string(1100, 'a') + ".3mf") == "invalid_path");
    // Not devices: a longer name that starts like one.
    CHECK(read_code("C:\\models\\console.3mf") == "");
    CHECK(read_code("C:\\models\\com10.3mf") == "");
    CHECK(is_device_name("nul"));
    CHECK(is_device_name("NUL.tar.gz"));
    CHECK(is_device_name("Aux "));
    CHECK_FALSE(is_device_name("null"));
}

TEST_CASE("only project and model files are read", "[McpFileRules]")
{
    CHECK(read_code("C:\\m\\cube.stl") == "unsupported_type");
    CHECK(read_code("C:\\m\\cube.zip") == "unsupported_type");
    CHECK(read_code("C:\\m\\cube") == "unsupported_type");
    CHECK(read_code("C:\\m\\.3mf") == "unsupported_type");
    CHECK(read_code("C:\\m\\plate_1.gcode.3mf") == "unsupported_type");
    CHECK(read_code("C:\\m\\plate_1.GCODE.3MF", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\plate_1.gcode", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\run.exe", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\run.py", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\pack.zip", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\cube.3mf.exe") == "unsupported_type");
    CHECK(read_code("C:\\m\\cube.zip.amf", FileUse::ImportModel) == "unsupported_type");
    CHECK(read_code("C:\\m\\cube.svg", FileUse::ImportModel) == "unsupported_type");
    // OBJ / glTF / GLB (and FBX with Assimp) are read; the files they name are taken only from the model's folder.
    for (const char* ok : {"cube.stl", "cube.STL", "cube.3mf", "cube.amf", "cube.step", "cube.stp", "cube.obj", "cube.OBJ",
                           "cube.gltf", "cube.glb"})
        CHECK(read_code(std::string("C:\\m\\") + ok, FileUse::ImportModel) == "");
    // A project is still only a .3mf.
    CHECK(read_code("C:\\m\\cube.obj", FileUse::OpenProject) == "unsupported_type");
#ifdef SLIC3R_TEXTURE_IMPORT
    CHECK(read_code("C:\\m\\scan.fbx", FileUse::ImportModel) == "");
#else
    CHECK(read_code("C:\\m\\scan.fbx", FileUse::ImportModel) == "unsupported_type");
#endif
    // The platform is named, as in every case here: left out, it is the one the test runs on, where a drive path is
    // not a full path unless that is Windows.
    CHECK(check_read_path("C:\\m\\cube.zip", FileUse::ImportModel, true).message.find(".stl") != std::string::npos);
    CHECK(check_read_path("/m/cube.zip", FileUse::ImportModel, false).message.find(".stl") != std::string::npos);
    CHECK(read_code("/m/cube.zip", FileUse::ImportModel, false) == "unsupported_type");
    CHECK(read_code("C:\\m\\cube.stl", FileUse::ImportModel, false) == "relative_path");
}

TEST_CASE("a project is saved under a name, never a place", "[McpFileRules]")
{
    std::string file;
    CHECK_FALSE(check_save_name("benchy", file));
    CHECK(file == "benchy.3mf");
    CHECK_FALSE(check_save_name("Benchy v2 - test_1.3MF", file));
    CHECK(file == "Benchy v2 - test_1.3mf");
    CHECK_FALSE(check_save_name("a.b", file));
    CHECK(file == "a.b.3mf");

    CHECK(save_code("") == "empty_name");
    CHECK(save_code(".3mf") == "invalid_name");
    for (const char* bad : {"..\\benchy", "../benchy", "out/benchy", "out\\benchy", "C:benchy", "C:\\benchy.3mf", "\\\\server\\share\\benchy",
                            "benchy:stream", "ben*chy", "ben?chy", "\"benchy\"", "<benchy>", "ben|chy", "benchy\n", "..", ".", ".hidden",
                            "benchy.", "benchy ", " benchy", "a..b", "nul", "NUL.3mf", "com1", "plate_1.gcode", "plate_1.gcode.3mf",
                            "caf\xc3\xa9"})
        CHECK(save_code(bad) == "invalid_name");
    CHECK(save_code(std::string(81, 'a')) == "invalid_name");
    CHECK(save_code(std::string(80, 'a')) == "");
    // A refused name leaves no file name behind.
    file = "kept";
    CHECK(check_save_name("../x", file));
    CHECK(file.empty());
}

TEST_CASE("G-code is exported under a name, never a place", "[McpFileRules]")
{
    std::string file;
    CHECK_FALSE(check_export_gcode_name("cube", file));
    CHECK(file == "cube.gcode");
    CHECK_FALSE(check_export_gcode_name("cube.gcode", file));
    CHECK(file == "cube.gcode");
    CHECK_FALSE(check_export_gcode_name("Cube_PLA.GCODE", file));
    CHECK(file == "Cube_PLA.gcode");
    CHECK_FALSE(check_export_gcode_name("plate_1.gcode.3mf", file));
    CHECK(file == "plate_1.gcode.3mf");
    CHECK_FALSE(check_export_gcode_name("plate_1.GCODE.3MF", file));
    CHECK(file == "plate_1.gcode.3mf");

    auto code = [](const std::string& name) {
        std::string out;
        return check_export_gcode_name(name, out).code;
    };
    CHECK(code("") == "empty_name");
    CHECK(code(".gcode") == "invalid_name");
    CHECK(code("project.3mf") == "invalid_name");
    for (const char* bad : {"../cube", "out/cube", "C:\\cube.gcode", "ben*chy", "..", ".", "nul", "cube.", " cube"})
        CHECK(code(bad) == "invalid_name");
    file = "kept";
    CHECK(check_export_gcode_name("../x", file));
    CHECK(file.empty());
}

// Edge (mcp gaps PR-16): a .gcode file goes to the G-code viewer in agent test mode only.
TEST_CASE("project_open takes a .gcode file in agent test mode only, by the same path rules", "[McpFileRules]")
{
    const auto code = [](const std::string& path, bool test_mode) { return check_read_path(path, project_open_use(path, test_mode), true).code; };
    CHECK(code("C:\\m\\plate_1.gcode", true) == "");
    CHECK(code("C:\\m\\plate_1.GCODE", true) == "");
    // Outside it nothing changes.
    CHECK(code("C:\\m\\plate_1.gcode", false) == "unsupported_type");
    CHECK(project_open_use("C:\\m\\plate_1.gcode", false) == FileUse::OpenProject);
    for (bool test_mode : {false, true}) {
        CHECK(code("C:\\m\\cube.3mf", test_mode) == "");
        CHECK(code("C:\\m\\plate_1.gcode.exe", test_mode) == "unsupported_type");
        CHECK(code("\\\\server\\share\\a.gcode", test_mode) == "network_path");
        CHECK(code("//server/share/a.gcode", test_mode) == "network_path");
        CHECK(code("https://example.com/a.gcode", test_mode) == "url");
        CHECK(code("a.gcode", test_mode) == "relative_path");
        CHECK(code("C:\\m\\nul.gcode", test_mode) == "invalid_path");
        CHECK(code("C:\\m\\a.txt:b.gcode", test_mode) == "invalid_path");
        CHECK(code("C:\\m\\.gcode", test_mode) == "unsupported_type");
    }
    // The viewer takes nothing else, whatever a link's name says (resolve_local_file judges the file it leads to).
    for (const char* other : {"C:\\m\\cube.3mf", "C:\\m\\cube.gco", "C:\\m\\plate_1.gcode.3mf", "C:\\m\\cube.stl"})
        CHECK(check_read_path(other, FileUse::ViewGcode, true).code == "unsupported_type");
    CHECK(check_read_path("C:\\m\\plate_1.gcode", FileUse::ImportModel, true).code == "unsupported_type");
}

// Edge (mcp gaps 20): a .gcode.3mf file opens as File > Open Project opens it, in agent test mode only.
TEST_CASE("project_open takes a .gcode.3mf file in agent test mode only, by the same path rules", "[McpFileRules]")
{
    const auto code = [](const std::string& path, bool test_mode) { return check_read_path(path, project_open_use(path, test_mode), true).code; };
    CHECK(code("C:\\m\\plate_1.gcode.3mf", true) == "");
    CHECK(code("C:\\m\\plate_1.GCODE.3MF", true) == "");
    CHECK(code("C:\\m\\plate_1.gcode.3mf", false) == "unsupported_type");
    CHECK(project_open_use("C:\\m\\plate_1.gcode.3mf", false) == FileUse::OpenProject);
    CHECK(project_open_use("C:\\m\\cube.3mf", true) == FileUse::OpenProject);
    for (bool test_mode : {false, true}) {
        CHECK(code("\\\\server\\share\\a.gcode.3mf", test_mode) == "network_path");
        CHECK(code("https://example.com/a.gcode.3mf", test_mode) == "url");
        CHECK(code("a.gcode.3mf", test_mode) == "relative_path");
        CHECK(code("C:\\m\\a.txt:b.gcode.3mf", test_mode) == "invalid_path");
        CHECK(code("C:\\m\\.gcode.3mf", test_mode) == "unsupported_type");
        CHECK(code("C:\\m\\plate_1.gcode.3mf.exe", test_mode) == "unsupported_type");
    }
    for (const char* other : {"C:\\m\\cube.3mf", "C:\\m\\plate_1.gcode", "C:\\m\\cube.stl"})
        CHECK(check_read_path(other, FileUse::ViewSliced, true).code == "unsupported_type");
    CHECK(check_read_path("C:\\m\\plate_1.gcode.3mf", FileUse::ImportModel, true).code == "unsupported_type");
}

// Review fix (#1540): the cases the review found untested. Only .gcode and .gcode.3mf ever come out.
TEST_CASE("an exported G-code name always ends in .gcode or .gcode.3mf", "[McpFileRules]")
{
    auto code = [](const std::string& name) {
        std::string out;
        return check_export_gcode_name(name, out).code;
    };
    auto file_of = [](const std::string& name) {
        std::string out;
        check_export_gcode_name(name, out);
        return out;
    };
    for (const char* bad : {"nul.gcode", "NUL.gcode.3mf", "con.gcode.3mf", "com1", "lpt9.gcode", "x:evil", "x.gcode:evil", "a..b",
                            "a..gcode", "..\\x", "\\\\server\\share\\x", "//x", "\\\\?\\C:\\x", "/etc/x", "C:x", "PROGRA~1", "cube.gcode."})
        CHECK(code(bad) == "invalid_name");
    CHECK(code(std::string(80, 'a')) == "");
    CHECK(code(std::string(81, 'a')) == "invalid_name");
    // Any other ending becomes part of the stem: the file is still a .gcode.
    CHECK(file_of("cube.stl") == "cube.stl.gcode");
    CHECK(file_of("cube.exe") == "cube.exe.gcode");
    CHECK(file_of("cube.gcode.zip") == "cube.gcode.zip.gcode");
    CHECK(code("cube.3MF") == "invalid_name");
}
