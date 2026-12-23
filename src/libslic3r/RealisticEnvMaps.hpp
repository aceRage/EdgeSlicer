#ifndef slic3r_RealisticEnvMaps_hpp_
#define slic3r_RealisticEnvMaps_hpp_

// Realistic view environment maps (OrcaSlicer #18534), listed without OpenGL or wxWidgets.
// Shipped maps live in <resources>/env_maps; the user's own live in <data>/env_maps.
// A user's file with the same name as a shipped one replaces it.

#include <boost/filesystem/path.hpp>

#include <string>
#include <vector>

namespace Slic3r {

inline constexpr const char *REALISTIC_ENV_MAPS_DIR = "env_maps";

// PNG and JPEG files (.png, .jpg, .jpeg, any case) directly in `dir`, sorted by file name.
// A missing folder, or an entry that cannot be read, yields nothing from that entry.
std::vector<boost::filesystem::path> realistic_env_map_files_in(const boost::filesystem::path &dir);

// Shipped maps first, then the user's. Same file name: the user's path wins, in the shipped slot.
std::vector<boost::filesystem::path> realistic_env_map_files(const boost::filesystem::path &resources,
                                                            const boost::filesystem::path &data);

// The file `setting` names, or the first map when that name is gone. Empty when `setting` is
// "disable" (or empty) or when there are no maps.
boost::filesystem::path resolve_realistic_env_map(const std::string &setting,
                                                 const std::vector<boost::filesystem::path> &files);

} // namespace Slic3r

#endif // slic3r_RealisticEnvMaps_hpp_
