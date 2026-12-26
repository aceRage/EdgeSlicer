#pragma once

#include "McpFileRules.hpp"
#include "McpLocalFile.hpp"

#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>
#include <vector>

namespace Slic3r { namespace GUI { namespace Mcp {

// Edge, the MCP port: what a command may answer a file or folder picker with (dialog_answer {path}). The rules of the
// project commands (McpFileRules, McpLocalFile), applied to a picker:
//  - open: an absolute local file, every link judged before it is followed, of a type the picker's own filters show;
//    never a program, and never a file of the owner's own slicer data folders.
//  - save: a name, or a path directly in <datadir>/mcp/out; nothing else is a place to save.
//  - folder: <datadir>/mcp/out or a folder directly in it.
// Outside this list the picker stays open and nothing is touched.

// One row of a picker's file type list: "Models (*.stl;*.3mf)" with its patterns.
struct PickerFilter
{
    std::string              label;
    std::vector<std::string> patterns;
};

// The patterns of one wx filter text: "*.stl;*.3mf" (blanks around a pattern are left out).
std::vector<std::string> split_patterns(const std::string& text);
// Whether a file name fits a pattern with '*' and '?', without regard to ASCII case. "*.*" fits every name, as it does
// in the system's dialog.
bool matches_pattern(const std::string& name, const std::string& pattern);
// The first filter a file name fits, or -1. `only` limits the question to one filter; -1 asks all of them. No filters at
// all fit every name.
int filter_of(const std::string& name, const std::vector<PickerFilter>& filters, int only = -1);
// The extension a save under this filter gets when the name has none of the filter's: ".gcode.3mf" for "*.gcode.3mf",
// "" for "*.*".
std::string filter_extension(const PickerFilter& filter);

// Whether `file` (an existing file, links followed) lies in one of `folders` or below: each folder above it is compared
// with them by the file system itself, so another spelling or a link to the folder does not hide it. A folder of
// `folders` that is not there is left out.
bool is_inside_any(const boost::filesystem::path& file, const std::vector<boost::filesystem::path>& folders);

struct PickedFile
{
    boost::filesystem::path path;
    int                     filter = -1; // the picker's filter it fits
    FileRefusal             refusal;
};

// The file an open picker is answered with. Codes: resolve_local_file's, unsupported_type, protected_folder.
PickedFile picked_open_file(const std::string& given, const std::vector<PickerFilter>& filters, int filter,
                            const std::vector<boost::filesystem::path>& protected_folders, const RemoteProbe& probe,
                            bool windows = kWindowsPaths);

// Where a save picker is answered: `given` is a name or a path directly in `out_dir` (<datadir>/mcp/out). Judged as text
// only; the caller makes the folder and readies the file (is_own_mcp_folder, prepare_output_file). Codes: empty_name,
// invalid_name, outside_output_folder, unsupported_type.
PickedFile picked_save_file(const std::string& given, const std::vector<PickerFilter>& filters, int filter,
                            const boost::filesystem::path& out_dir);

// The folder a folder picker is answered with, made when it is not there: `given` is "." for `out_dir` itself, a name,
// or a path of either. `out_dir` must have passed is_own_mcp_folder. Codes: invalid_name, outside_output_folder,
// not_a_folder.
PickedFile picked_folder(const std::string& given, const boost::filesystem::path& out_dir);

// The preset settings in `text`, a preset file to import: the first key settings_set refuses, or "". Codes: refused_key,
// invalid_preset (no JSON object).
FileRefusal check_preset_text(const std::string& text);

}}} // namespace Slic3r::GUI::Mcp
