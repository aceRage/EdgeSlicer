#pragma once

#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>

namespace Slic3r {
struct PluginDescriptor;
}

// The Python packages of a plugin that runs without the sandbox (owner decision 2026-12-23).
//
// Every sandboxed plugin imports from one shared folder ({data_dir}/python/packages/<abi>). A package
// one plugin brings is importable by all of them, which is harmless while they are all confined. A
// helper without the sandbox must not import from there: any other plugin could put code of its own
// into it, for modules the standard library looks for and does not find on this system (pwd, grp,
// termios, tzdata) as well as for named packages. So such a plugin gets a folder of its own:
//
//   {data_dir}/python/packages_private/<plugin key>-<first 16 hex of the plugin's tree hash>/
//       <abi>/               its packages, installed by uv from its own requirements or lock
//       __whl_extracted__/   its wheels, unpacked by its helper
//       <abi>.ready          written last; holds the full tree hash the packages were installed for
//
// The whole of packages_private is a secret store (PluginAuditManager::secret_store_paths): no grant
// reaches it, it is in no SandboxSpec path list, and the shared runtime capability has no entry on it.
// The folder belongs to one version of the plugin's files: an update has another hash and starts with
// an empty one. EdgeSlicer creates, fills and deletes it; the helper is told the path in the hello.
namespace Slic3r::plugin_private {

boost::filesystem::path root();
// <root>/<key>-<hash16>; empty for an empty key or a malformed hash.
boost::filesystem::path folder(const std::string& plugin_key, const std::string& sha256);
// <folder>/<abi>: what goes on the helper's sys.path.
boost::filesystem::path packages_dir(const std::string& plugin_key, const std::string& sha256);

// Its packages are installed for exactly these files and this Python version.
bool ready(const std::string& plugin_key, const std::string& sha256);

// Wipes the folder and installs the plugin's packages into it (uv, up to two minutes; may ask about
// unpinned packages, so never on the UI thread). `when_ready` runs before the folder counts as
// unclaimed, for storing the user's choice; false from it undoes the install. On failure nothing is
// left behind.
bool prepare(const PluginDescriptor&      descriptor,
             const std::string&           sha256,
             std::string&                 error,
             const std::function<bool()>& when_ready = {});

// Before the helper starts: the folder exists (empty when the plugin has no packages).
bool ensure_folder(const std::string& plugin_key, const std::string& sha256, std::string& error);

// Deletes every folder without a stored choice for exactly its plugin and files, except those of
// running helpers and installs in progress. What cannot be deleted now (a file still open) is tried
// again at the next call; start-up calls it too. Keeps everything while trust.json is unreadable.
void sweep();

} // namespace Slic3r::plugin_private
