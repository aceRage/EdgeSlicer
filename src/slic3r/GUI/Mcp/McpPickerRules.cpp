#include "McpPickerRules.hpp"

#include "McpPaths.hpp"
#include "McpSettingRules.hpp"

#include "libslic3r/AsciiCtype.hpp"

#include <boost/filesystem/operations.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace Slic3r { namespace GUI { namespace Mcp {

namespace fs = boost::filesystem;

namespace {

std::string lowered(std::string s)
{
    for (char& c : s)
        c = Slic3r::ascii_tolower(c);
    return s;
}

PickedFile refused_pick(const char* code, std::string message)
{
    PickedFile out;
    out.refusal = FileRefusal{code, std::move(message)};
    return out;
}

std::string list_of(const std::vector<PickerFilter>& filters, int only)
{
    std::string out;
    for (std::size_t i = 0; i < filters.size(); ++i)
        if (only < 0 || int(i) == only)
            for (const std::string& pattern : filters[i].patterns)
                out += (out.empty() ? "" : ", ") + pattern;
    return out;
}

// The rules of check_save_name for a file name of any type.
FileRefusal check_plain_name(const std::string& name)
{
    if (name.empty())
        return {"empty_name", "Give a name"};
    if (name.size() > 80)
        return {"invalid_name", "The name is longer than 80 characters"};
    for (unsigned char c : name)
        if (!Slic3r::is_ascii_alnum(c) && c != ' ' && c != '-' && c != '_' && c != '.')
            return {"invalid_name", "A name holds letters, digits, spaces, '-', '_' and '.' only"};
    if (name.front() == '.' || name.front() == ' ' || name.back() == '.' || name.back() == ' ' || name.find("..") != std::string::npos)
        return {"invalid_name", "A name does not start or end with a dot or a space, nor hold two dots in a row"};
    if (is_device_name(name))
        return {"invalid_name", "That is a device's name"};
    return {};
}

// The name `given` stands for in `out_dir`: itself, or the last part of a path whose folder is `out_dir`.
FileRefusal name_in(const std::string& given, const fs::path& out_dir, std::string& name)
{
    name = given;
    if (given.find_first_of("/\\:") == std::string::npos)
        return {};
    const fs::path path = path_from_utf8(given);
    if (!path.is_absolute() || path_compare_key(path.parent_path()) != path_compare_key(out_dir))
        return {"outside_output_folder", "A picker saves only in " + path_to_utf8(out_dir) + ": give a name, or a path directly in it"};
    name = path_to_utf8(path.filename());
    return {};
}

} // namespace

std::vector<std::string> split_patterns(const std::string& text)
{
    std::vector<std::string> out;
    std::size_t              start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find(';', start);
        if (end == std::string::npos)
            end = text.size();
        std::string part = text.substr(start, end - start);
        part.erase(0, std::min(part.size(), part.find_first_not_of(" \t")));
        part.erase(part.find_last_not_of(" \t") + 1);
        if (!part.empty())
            out.push_back(std::move(part));
        start = end + 1;
    }
    return out;
}

bool matches_pattern(const std::string& name, const std::string& pattern)
{
    if (pattern == "*.*" || pattern == "*")
        return true;
    std::size_t n = 0, p = 0, star = std::string::npos, mark = 0;
    while (n < name.size()) {
        if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            mark = n;
        } else if (p < pattern.size() && (pattern[p] == '?' || Slic3r::ascii_tolower(pattern[p]) == Slic3r::ascii_tolower(name[n]))) {
            ++p;
            ++n;
        } else if (star != std::string::npos) {
            p = star + 1;
            n = ++mark;
        } else
            return false;
    }
    while (p < pattern.size() && pattern[p] == '*')
        ++p;
    return p == pattern.size();
}

int filter_of(const std::string& name, const std::vector<PickerFilter>& filters, int only)
{
    if (filters.empty())
        return 0;
    for (std::size_t i = 0; i < filters.size(); ++i) {
        if (only >= 0 && int(i) != only)
            continue;
        for (const std::string& pattern : filters[i].patterns)
            if (matches_pattern(name, pattern))
                return int(i);
    }
    return -1;
}

std::string filter_extension(const PickerFilter& filter)
{
    for (const std::string& pattern : filter.patterns)
        if (pattern.size() > 2 && pattern.compare(0, 2, "*.") == 0 && pattern.find_first_of("*?", 2) == std::string::npos)
            return pattern.substr(1);
    return {};
}

bool is_inside_any(const fs::path& file, const std::vector<fs::path>& folders)
{
    for (fs::path at = file; !at.empty(); at = at.parent_path()) {
        for (const fs::path& folder : folders) {
            if (folder.empty())
                continue;
            boost::system::error_code ec;
            if (path_compare_key(at) == path_compare_key(folder) || (fs::equivalent(at, folder, ec) && !ec))
                return true;
        }
        if (at == at.parent_path())
            break;
    }
    return false;
}

PickedFile picked_open_file(const std::string& given, const std::vector<PickerFilter>& filters, int filter,
                            const std::vector<fs::path>& protected_folders, const RemoteProbe& probe, bool windows)
{
    LocalFile file = resolve_local_file(given, FileUse::PickedFile, probe, windows);
    if (file.refusal)
        return refused_pick(file.refusal.code.c_str(), file.refusal.message);
    // The file the path ends at decides the type, not a link's name.
    const int fits = filter_of(path_to_utf8(file.path.filename()), filters, filter);
    if (fits < 0)
        return refused_pick("unsupported_type", "This picker takes " + list_of(filters, filter));
    if (is_inside_any(file.path, protected_folders))
        return refused_pick("protected_folder", "A file in the data folder of the slicer in daily use is not read: copy it elsewhere first");
    PickedFile out;
    out.path   = std::move(file.path);
    out.filter = fits;
    return out;
}

PickedFile picked_save_file(const std::string& given, const std::vector<PickerFilter>& filters, int filter, const fs::path& out_dir)
{
    std::string name;
    FileRefusal refusal = name_in(given, out_dir, name);
    if (!refusal)
        refusal = check_plain_name(name);
    if (refusal)
        return refused_pick(refusal.code.c_str(), refusal.message);
    int fits = filter_of(name, filters, filter);
    if (fits < 0) {
        // No type of the picker's: the chosen one's is added, as the system's dialog does.
        fits = std::max(0, filter);
        name += filter_extension(filters[std::size_t(fits)]);
        if (filter_of(name, filters, fits) < 0)
            return refused_pick("unsupported_type", "This picker saves " + list_of(filters, filter));
        if (name.size() > 80)
            return refused_pick("invalid_name", "The name is longer than 80 characters");
    }
    if (is_program_name(name))
        return refused_pick("unsupported_type", "A file of a type the system runs is not written");
    PickedFile out;
    out.path   = out_dir / path_from_utf8(name);
    out.filter = fits;
    return out;
}

PickedFile picked_folder(const std::string& given, const fs::path& out_dir)
{
    PickedFile out;
    out.filter = 0;
    if (given == "." || (!given.empty() && path_compare_key(path_from_utf8(given)) == path_compare_key(out_dir))) {
        out.path = out_dir;
        return out;
    }
    std::string name;
    FileRefusal refusal = name_in(given, out_dir, name);
    if (!refusal)
        refusal = check_plain_name(name);
    if (refusal)
        return refused_pick(refusal.code.c_str(), refusal.message);
    const fs::path            folder = out_dir / path_from_utf8(name);
    boost::system::error_code ec;
    fs::create_directory(folder, ec);
    // Not followed: a link in the output folder leads out of it.
    const fs::file_status status = fs::symlink_status(folder, ec);
    if (status.type() != fs::directory_file)
        return refused_pick("not_a_folder", "Something other than a plain folder has that name in mcp/out");
    out.path = folder;
    return out;
}

FileRefusal check_preset_text(const std::string& text)
{
    const nlohmann::json preset = nlohmann::json::parse(text, nullptr, false);
    if (!preset.is_object())
        return {"invalid_preset", "That file is no preset (a JSON object)"};
    for (auto it = preset.begin(); it != preset.end(); ++it)
        if (const std::string cls = refused_write_class(it.key()); !cls.empty())
            return {"refused_key", "That preset holds the setting " + it.key() + ", which no command sets: " + refused_class_reason(cls)};
    return {};
}

}}} // namespace Slic3r::GUI::Mcp
