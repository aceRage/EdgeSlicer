#pragma once

#include <boost/filesystem/path.hpp>
#include <nlohmann/json.hpp>

#include <string>

namespace Slic3r { namespace GUI { namespace Mcp {

// <datadir>/mcp, created if missing and made private to the user this process runs as: mode 0700 on POSIX; on
// Windows an access list with that user alone, inherited by what is inside and inheriting nothing from above. The
// data folder is wherever --datadir points, so nothing above it can be relied on for that.
boost::filesystem::path mcp_dir(const boost::filesystem::path& datadir);
// Why <datadir>/mcp could not be made private, or "" when it is: a drive without access lists gives an error.
std::string mcp_dir_private_error(const boost::filesystem::path& datadir);
// Makes the folder `dir` private as mcp_dir() describes. False with `err` set when the system refuses.
bool restrict_to_owner(const boost::filesystem::path& dir, std::string& err);

// The install's bearer token from <datadir>/mcp/token, created on first use as 64 hex characters in
// an owner-only file (0600 on POSIX; on Windows through the folder's access list, see mcp_dir()). Kept out of AppConfig, whose atomic writes and backups use default
// permissions. Empty with `err` set when the file cannot be read or created.
std::string load_or_create_token(const boost::filesystem::path& datadir, std::string& err);

// Replaces the token file with a fresh token and returns it.
std::string regenerate_token(const boost::filesystem::path& datadir, std::string& err);

// Writes `content` to `path` through a temporary file renamed over the target. On POSIX the file is created
// owner-only and exclusively, so it is never readable by others, even briefly. On Windows it has the access list
// its folder gives it: private inside mcp_dir(), not elsewhere.
bool write_private_file(const boost::filesystem::path& path, const std::string& content, std::string& err);

// <datadir>/mcp/server.json: {url, port, pid, version, token} with the effective token, for the
// stdio bridge and the developer harness. OrcaSlicer windows that share a configuration folder share
// the file: the one that wrote it last owns it. Edge: a copy started with --mcp-instance has a file of its own,
// <datadir>/mcp/instance-<instance>/server.json, which edge_mcp.py finds by the same name. `instance` is a name that
// passed McpLaunchGuard::instance_name_ok(), or "" for the copy without one.
boost::filesystem::path discovery_path(const boost::filesystem::path& datadir, const std::string& instance = {});
bool write_discovery(const boost::filesystem::path& datadir, const nlohmann::json& info, std::string& err, const std::string& instance = {});
// The parsed file, or null when it is missing or not a JSON object.
nlohmann::json load_discovery(const boost::filesystem::path& datadir, const std::string& instance = {});
// Removes the file only when this process wrote it, so a window that stops never hides another
// window's server from the stdio bridge.
void remove_discovery(const boost::filesystem::path& datadir, const std::string& instance = {});
// Whether the file names `port` and a running process other than this one: another window that
// shares the configuration folder serves agents there.
bool discovery_held_by_other(const boost::filesystem::path& datadir, int port);

// 32 random bytes as lowercase hex.
std::string random_token();

}}} // namespace Slic3r::GUI::Mcp
