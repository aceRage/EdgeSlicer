#pragma once

#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port: which files the project commands may read and write. Not in OrcaSlicer (#17819),
// whose project_open / project_save take any absolute path (McpPaths.hpp's resolve_input_path / resolve_output_path).
//
// Reading (project_open, project_import): a caller's path is read and never written. Only a plain local file is
// taken: a path that names another machine or a device, or that is an address, is refused before the file system is
// asked about it, since asking alone would make Windows contact the machine a UNC path names. The checks here are on
// the text only; McpLocalFile.hpp walks the path and repeats them on what each link leads to and on the file the
// path ends at (a link, a mapped drive or a mounted share can lead to another machine).
//
// Writing (project_save, export_gcode): the caller gives a name, never a place. project_save writes
// <datadir>/mcp/out/<name>.3mf; export_gcode writes <datadir>/mcp/out/<name>.gcode or .gcode.3mf.

struct FileRefusal
{
    std::string code;    // "" when the path or name is accepted
    std::string message; // what to tell the caller
    explicit operator bool() const { return !code.empty(); }
};

enum class FileUse {
    OpenProject, // project_open: a project file
    ImportModel, // project_import: a model file, read for its geometry
    ViewGcode,   // project_open in agent test mode: a .gcode file, shown in the G-code viewer
    ViewSliced,  // project_open in agent test mode: a .gcode.3mf file, opened as File > Open opens one
    PickedFile,  // dialog_answer: any type but a program; the picker's own filters say which (McpPickerRules.hpp)
};

#ifdef _WIN32
inline constexpr bool kWindowsPaths = true;
#else
inline constexpr bool kWindowsPaths = false;
#endif

// The extensions (lower case, with the dot) each use takes. Models: .stl .3mf .amf .step .stp .obj .gltf .glb, and
// .fbx when the build has Assimp (SLIC3R_TEXTURE_IMPORT). An .obj, .gltf or .fbx names other files (mtl, image,
// buffer, texture); their readers take only files inside the model's own folder, so no named file is looked for on
// another machine. Left out on purpose: .zip and .zip.amf (archives), .gcode and .gcode.3mf (sliced files: ViewGcode
// and ViewSliced take those), .svg.
const std::vector<std::string>& read_extensions(FileUse use);

// Is this UTF-8 text a path the command may hand to the file system? Codes: empty_path, invalid_path (a control
// character, an alternate data stream, a device name, a name ending in a dot or a space, too long), url (any
// scheme, file: included), network_path (\\server\share, //server/share, \\?\..., \\.\...), relative_path,
// unsupported_type (the extension; a sliced file such as x.gcode.3mf is one). `windows` picks the rules of the
// platform, for tests.
FileRefusal check_read_path(const std::string& path, FileUse use, bool windows = kWindowsPaths);

// What project_open reads `path` as: a .gcode file for the G-code viewer or a .gcode.3mf file in agent test mode, else a
// project, for which both are refused.
FileUse project_open_use(const std::string& path, bool agent_test_mode);

// A name for project_save: letters, digits, space, '-', '_' and '.', at most 80 bytes, with or without ".3mf"; no
// separator, no leading dot, no trailing dot or space, no device name, and not a sliced file's name (x.gcode.3mf).
// `file_name` gets the name with ".3mf". Codes: empty_name, invalid_name.
FileRefusal check_save_name(const std::string& name, std::string& file_name);

// A name for export_gcode: same character rules as check_save_name. With or without ".gcode" or ".gcode.3mf";
// a bare stem becomes "<stem>.gcode". Codes: empty_name, invalid_name.
FileRefusal check_export_gcode_name(const std::string& name, std::string& file_name);

// True when `name` (one path component, without its directory) is a Windows device name such as NUL, CON or COM1,
// with or without an extension.
bool is_device_name(const std::string& name);

// True for a file name of a type the system runs or that starts something when opened (.exe, .bat, .ps1, .lnk, .url,
// .sh, .app ...).
bool is_program_name(const std::string& name);

// A vendor id for preset_add_system, which uses it as a file and folder name under the app's resources and the data
// folder's system folder. Taken only when it is, byte for byte, one of `known` (the ids vendor_list enumerates: the
// vendors loaded into the data folder and the stems of resources/profiles/*.json) AND a plain name: letters, digits,
// space, '-', '_', '.' and '+', no leading dot or space, no "..", no device name, at most 80 bytes. The second rule
// keeps a hostile id out even if one ever got into the list. Nothing here asks the file system. Codes: empty_name,
// no_such_vendor.
FileRefusal check_vendor_id(const std::string& vendor, const std::vector<std::string>& known);

}}} // namespace Slic3r::GUI::Mcp
