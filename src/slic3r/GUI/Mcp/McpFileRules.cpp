#include "libslic3r/AsciiCtype.hpp"
#include "McpFileRules.hpp"

#include <algorithm>
#include <cctype>
#include <iterator>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace {

bool is_sep(char c) { return c == '/' || c == '\\'; }

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](char c) { return Slic3r::ascii_tolower(c); });
    return s;
}

bool ends_with(const std::string& s, const std::string& tail)
{
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// "scheme:" at the start, with a scheme of two or more characters (one letter is a Windows drive).
bool has_scheme(const std::string& path)
{
    if (path.empty() || !Slic3r::is_ascii_alpha(static_cast<unsigned char>(path[0])))
        return false;
    size_t i = 1;
    while (i < path.size() && (Slic3r::is_ascii_alnum(static_cast<unsigned char>(path[i])) || path[i] == '+' || path[i] == '-' || path[i] == '.'))
        ++i;
    return i >= 2 && i < path.size() && path[i] == ':';
}

FileRefusal refuse(const char* code, std::string message) { return FileRefusal{code, std::move(message)}; }

// The path's last component.
std::string leaf(const std::string& path)
{
    const size_t at = path.find_last_of("/\\");
    return at == std::string::npos ? path : path.substr(at + 1);
}

} // namespace

const std::vector<std::string>& read_extensions(FileUse use)
{
    static const std::vector<std::string> project{".3mf"};
    // .obj / .gltf / .glb / .fbx read files next to themselves (an .mtl and its image, .bin buffers and images, an
    // external texture). The readers take only a file inside the model's own folder (OBJ mtllib and FBX textures:
    // ResourcePathUtils; OBJ images and glTF sidecars: uri_is_safe_relative), never another machine.
    static const std::vector<std::string> model{".stl", ".3mf", ".amf", ".step", ".stp", ".obj", ".gltf", ".glb"
#ifdef SLIC3R_TEXTURE_IMPORT
                                                , ".fbx"
#endif
    };
    static const std::vector<std::string> gcode{".gcode"};
    static const std::vector<std::string> sliced{".gcode.3mf"};
    return use == FileUse::OpenProject ? project : use == FileUse::ViewGcode ? gcode : use == FileUse::ViewSliced ? sliced : model;
}

bool is_device_name(const std::string& name)
{
    // The name up to its first dot, without trailing spaces: "NUL.txt" and "nul " are the device too.
    std::string stem = lower(name.substr(0, name.find('.')));
    while (!stem.empty() && stem.back() == ' ')
        stem.pop_back();
    static const char* const fixed[] = {"con", "prn", "aux", "nul", "conin$", "conout$"};
    for (const char* f : fixed)
        if (stem == f)
            return true;
    return stem.size() == 4 && (stem.compare(0, 3, "com") == 0 || stem.compare(0, 3, "lpt") == 0) && stem[3] >= '0' && stem[3] <= '9';
}

FileRefusal check_read_path(const std::string& path, FileUse use, bool windows)
{
    if (path.empty())
        return refuse("empty_path", "Give the file's full path");
    if (path.size() > 1024)
        return refuse("invalid_path", "The path is too long");
    for (unsigned char c : path)
        if (c < 0x20 || c == 0x7f)
            return refuse("invalid_path", "The path holds a control character");
    // Before anything else looks at it: a UNC or device path, in either kind of slash. Windows takes "//server/share"
    // too, and a path given to a POSIX build may be passed on to a Windows one.
    if (path.size() >= 2 && is_sep(path[0]) && is_sep(path[1]))
        return refuse("network_path", "A path on another machine or a device path is not opened: copy the file to a local folder first");
    if (path.compare(0, 4, "\\??\\") == 0)
        return refuse("network_path", "A device path is not opened");
    if (has_scheme(path))
        return refuse("url", "An address is not opened, only a local file: nothing is downloaded");

    if (windows) {
        const bool drive = path.size() >= 3 && Slic3r::is_ascii_alpha(static_cast<unsigned char>(path[0])) && path[1] == ':' && is_sep(path[2]);
        if (!drive)
            return refuse("relative_path", "Give the full path, drive letter included");
        // A colon past the drive's names an alternate data stream.
        if (path.find(':', 2) != std::string::npos)
            return refuse("invalid_path", "The path names a data stream, not a file");
        size_t start = 3;
        while (start <= path.size()) {
            size_t end = path.find_first_of("/\\", start);
            if (end == std::string::npos)
                end = path.size();
            const std::string part = path.substr(start, end - start);
            if (!part.empty()) {
                if (is_device_name(part))
                    return refuse("invalid_path", "The path names a device, not a file");
                if (part != "." && part != ".." && (part.back() == '.' || part.back() == ' '))
                    return refuse("invalid_path", "A name in the path ends in a dot or a space");
            }
            start = end + 1;
        }
    } else if (path[0] != '/') {
        return refuse("relative_path", "Give the full path");
    }

    const std::string name = lower(leaf(path));
    if (use == FileUse::PickedFile)
        return is_program_name(name) ? refuse("unsupported_type", "A file of a type the system runs is not opened") : FileRefusal{};
    // A sliced file carries G-code, and the app opens it in its G-code viewer mode.
    if ((ends_with(name, ".gcode.3mf") && use != FileUse::ViewSliced) || (ends_with(name, ".gcode") && use != FileUse::ViewGcode))
        return refuse("unsupported_type", "A sliced file is not opened");
    if (ends_with(name, ".zip.amf"))
        return refuse("unsupported_type", "A zipped model file is not read");
    for (const std::string& ext : read_extensions(use))
        if (name.size() > ext.size() && ends_with(name, ext))
            return {};
    std::string list;
    for (const std::string& ext : read_extensions(use))
        list += (list.empty() ? "" : ", ") + ext;
    return refuse("unsupported_type", use == FileUse::OpenProject ? "A project is a .3mf file; project_import reads model files" :
                                      use == FileUse::ViewGcode   ? "The G-code viewer opens a .gcode file" :
                                      use == FileUse::ViewSliced  ? "A sliced project is a .gcode.3mf file" :
                                                                      "Model files read: " + list);
}

FileUse project_open_use(const std::string& path, bool agent_test_mode)
{
    const std::string name = lower(leaf(path));
    if (!agent_test_mode)
        return FileUse::OpenProject;
    return ends_with(name, ".gcode") ? FileUse::ViewGcode : ends_with(name, ".gcode.3mf") ? FileUse::ViewSliced : FileUse::OpenProject;
}

bool is_program_name(const std::string& name)
{
    static const char* const types[] = {".exe",  ".dll", ".com", ".scr", ".bat", ".cmd", ".ps1", ".psm1", ".vbs", ".vbe",     ".js",   ".jse",
                                        ".wsf",  ".wsh", ".hta", ".msi", ".msp", ".cpl", ".reg", ".lnk",  ".url", ".scf",     ".jar",  ".sys",
                                        ".pif",  ".inf", ".ocx", ".so",  ".sh",  ".app", ".dmg", ".pkg",  ".run", ".command", ".dylib", ".desktop",
                                        ".appimage"};
    const std::string lowered = lower(name);
    return std::any_of(std::begin(types), std::end(types), [&lowered](const char* type) { return ends_with(lowered, type); });
}

FileRefusal check_vendor_id(const std::string& vendor, const std::vector<std::string>& known)
{
    if (vendor.empty())
        return refuse("empty_name", "vendor is required: see vendor_list");
    const FileRefusal unknown = refuse("no_such_vendor", "No system vendor of that id: vendor_list gives the ids (exact spelling)");
    if (vendor.size() > 80)
        return unknown;
    for (unsigned char c : vendor)
        if (!Slic3r::is_ascii_alnum(c) && c != ' ' && c != '-' && c != '_' && c != '.' && c != '+')
            return unknown;
    if (vendor.front() == '.' || vendor.front() == ' ' || vendor.back() == '.' || vendor.back() == ' ' ||
        vendor.find("..") != std::string::npos || is_device_name(vendor))
        return unknown;
    if (std::find(known.begin(), known.end(), vendor) == known.end())
        return unknown;
    return {};
}

FileRefusal check_save_name(const std::string& name, std::string& file_name)
{
    file_name.clear();
    if (name.empty())
        return refuse("empty_name", "Give the project a name");
    if (name.size() > 80)
        return refuse("invalid_name", "The name is longer than 80 characters");
    for (unsigned char c : name)
        if (!Slic3r::is_ascii_alnum(c) && c != ' ' && c != '-' && c != '_' && c != '.')
            return refuse("invalid_name", "A name holds letters, digits, spaces, '-', '_' and '.' only: it is a name, not a path");
    std::string stem = name;
    if (ends_with(lower(stem), ".3mf"))
        stem.resize(stem.size() - 4);
    if (stem.empty() || stem.front() == '.' || stem.front() == ' ' || stem.back() == '.' || stem.back() == ' ')
        return refuse("invalid_name", "A name does not start with a dot or a space, nor end in one");
    if (stem.find("..") != std::string::npos)
        return refuse("invalid_name", "A name does not hold two dots in a row");
    if (is_device_name(stem))
        return refuse("invalid_name", "That is a device's name");
    if (ends_with(lower(stem), ".gcode"))
        return refuse("invalid_name", "A project is not saved under a sliced file's name");
    file_name = stem + ".3mf";
    return {};
}

FileRefusal check_export_gcode_name(const std::string& name, std::string& file_name)
{
    file_name.clear();
    if (name.empty())
        return refuse("empty_name", "Give the export a name");
    if (name.size() > 80)
        return refuse("invalid_name", "The name is longer than 80 characters");
    for (unsigned char c : name)
        if (!Slic3r::is_ascii_alnum(c) && c != ' ' && c != '-' && c != '_' && c != '.')
            return refuse("invalid_name", "A name holds letters, digits, spaces, '-', '_' and '.' only: it is a name, not a path");
    const std::string lowered = lower(name);
    std::string       stem    = name;
    bool              as_3mf  = false;
    if (ends_with(lowered, ".gcode.3mf")) {
        stem.resize(stem.size() - 10);
        as_3mf = true;
    } else if (ends_with(lowered, ".gcode")) {
        stem.resize(stem.size() - 6);
    } else if (ends_with(lowered, ".3mf")) {
        return refuse("invalid_name", "Use project_save for a .3mf project; export_gcode writes .gcode or .gcode.3mf");
    }
    if (stem.empty() || stem.front() == '.' || stem.front() == ' ' || stem.back() == '.' || stem.back() == ' ')
        return refuse("invalid_name", "A name does not start with a dot or a space, nor end in one");
    if (stem.find("..") != std::string::npos)
        return refuse("invalid_name", "A name does not hold two dots in a row");
    if (is_device_name(stem))
        return refuse("invalid_name", "That is a device's name");
    file_name = stem + (as_3mf ? ".gcode.3mf" : ".gcode");
    return {};
}

}}} // namespace Slic3r::GUI::Mcp
