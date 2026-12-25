#pragma once

#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>

namespace Slic3r {
struct PluginDescriptor;
}

// The Python packages of a plugin that does not run in the sandbox (owner decision 2026-12-23).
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
// EdgeSlicer's own process never imports from the shared folder either. A plugin it imports itself (one
// signed by a shipped publisher key, with the early slicing steps allowed; HostedPluginImport.hpp) has a
// folder of the same shape, named <key>-<hash16>.app, with one more file:
//
//       source               the plugin's tree hash and its folder, for sweep()
//
// The two are separate because such a plugin can have both: its scripts and post-process steps run in a
// helper all the same.
//
// The whole of packages_private is a secret store (PluginAuditManager::secret_store_paths): no grant
// reaches it, it is in no SandboxSpec path list, and the shared runtime capability has no entry on it.
// The folder belongs to one version of the plugin's files: an update has another hash and starts with
// an empty one. EdgeSlicer creates, fills and deletes it; the helper is told the path in the hello.
namespace Slic3r::plugin_private {

enum class Use {
    Helper, // a helper without the sandbox
    App,    // EdgeSlicer's own process
};

boost::filesystem::path root();
// <root>/<key>-<hash16>[.app]; empty for an empty key or a malformed hash.
boost::filesystem::path folder(const std::string& plugin_key, const std::string& sha256, Use use = Use::Helper);
// <folder>/<abi>: what goes on sys.path.
boost::filesystem::path packages_dir(const std::string& plugin_key, const std::string& sha256, Use use = Use::Helper);

// Its packages are installed for exactly these files and this Python version.
bool ready(const std::string& plugin_key, const std::string& sha256, Use use = Use::Helper);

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

// For a plugin EdgeSlicer imports itself: its Use::App folder exists, and with `install` holds its
// packages (installed once per version of its files). `plugin_root` is the folder `sha256` was taken
// of. This process keeps the folder until it ends: a loaded library cannot be replaced.
bool prepare_for_app(const PluginDescriptor&        descriptor,
                     const boost::filesystem::path& plugin_root,
                     const std::string&             sha256,
                     bool                           install,
                     std::string&                   error);

// `path` is in a folder prepare_for_app() gave this process. The audit hook lets plugins in this
// process read there (their imports), never write.
bool in_app_folder(const boost::filesystem::path& path);

// Deletes every folder that belongs to nothing: a helper's without a stored choice for exactly its
// plugin and files, the app's when the plugin is gone or its files have changed. Not those of running
// helpers, of this process and of installs in progress. What cannot be deleted now (a file still open)
// is tried again at the next call; start-up calls it too. Keeps everything while trust.json is
// unreadable.
void sweep();

} // namespace Slic3r::plugin_private
