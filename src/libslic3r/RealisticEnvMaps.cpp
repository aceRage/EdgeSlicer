#include "RealisticEnvMaps.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/filesystem/directory.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/system/error_code.hpp>

#include <algorithm>

namespace Slic3r {

namespace {

bool is_env_map_extension(const std::string &ext)
{
    return boost::iequals(ext, ".png") || boost::iequals(ext, ".jpg") || boost::iequals(ext, ".jpeg");
}

} // namespace

std::vector<boost::filesystem::path> realistic_env_map_files_in(const boost::filesystem::path &dir)
{
    namespace fs = boost::filesystem;
    std::vector<fs::path> found;
    boost::system::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string         ext = it->path().extension().string();
        boost::system::error_code status_ec; // an entry that cannot be read, such as a looping link, is left out
        if (is_env_map_extension(ext) && fs::is_regular_file(it->status(status_ec)))
            found.push_back(it->path());
    }
    std::sort(found.begin(), found.end());
    return found;
}

std::vector<boost::filesystem::path> realistic_env_map_files(const boost::filesystem::path &resources,
                                                            const boost::filesystem::path &data)
{
    namespace fs = boost::filesystem;
    std::vector<fs::path> files = realistic_env_map_files_in(resources / REALISTIC_ENV_MAPS_DIR);
    for (const fs::path &file : realistic_env_map_files_in(data / REALISTIC_ENV_MAPS_DIR)) {
        const auto same_name = std::find_if(files.begin(), files.end(),
                                            [&file](const fs::path &other) { return other.filename() == file.filename(); });
        if (same_name != files.end())
            *same_name = file;
        else
            files.push_back(file);
    }
    return files;
}

boost::filesystem::path resolve_realistic_env_map(const std::string &setting,
                                                 const std::vector<boost::filesystem::path> &files)
{
    if (setting.empty() || setting == "disable" || files.empty())
        return {};
    const auto found = std::find_if(files.begin(), files.end(),
                                    [&setting](const boost::filesystem::path &f) { return f.filename().string() == setting; });
    if (found != files.end())
        return *found;
    return files.front();
}

} // namespace Slic3r
