#pragma once


#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>
#include <vector>

namespace Slic3r { struct PluginDescriptor; }

namespace Slic3r {
struct Plugin;
} // namespace Slic3r

namespace Slic3r::plugin_loader {
// registration_failed, when given, is set if the plugin's own registration step rejected the load.
bool load(const PluginDescriptor&                          descriptor,
          bool                                             skip_deps,
          const std::vector<std::string>&                  capabilities_to_enable,
          const std::function<std::string(const Plugin&)>& registry_precheck,
          Plugin&                                          out,
          std::string&                                     error,
          bool*                                            registration_failed = nullptr);

// Run on_unload() on every capability, drop them, and release the module. Safe to call on a
// not-loaded Plugin, and safe after the interpreter has been finalized (in which case the module
// reference is deliberately leaked rather than DECREF'd).
void unload(Plugin& plugin);

// True when `requirement` is a PEP 508 name / extras / version-specifiers / markers requirement.
// Empty entries, leading dashes (uv/pip installer options), URLs, archive names (.whl, .tar.gz,
// .zip, …), paths, and other non-requirement forms are refused so PEP 723 / Requires-Dist strings
// cannot be appended to uv's argv as options or local files.
bool is_pep508_requirement(const std::string& requirement);

// Validates every entry; a refused dependency writes a clear error and returns false.
bool validate_pep508_requirements(const std::vector<std::string>& pkgs, std::string& error);

// H6 (D8 default: wheels only, pinned, hashed). A dependency must read
//   <name>[extras]==<exact version>[; marker] --hash=sha256:<64 hex> [--hash=sha256:<64 hex> ...]
// so uv can install it with --require-hashes. The whole locked set (transitive dependencies too)
// has to be listed: uv refuses anything without a hash. On success `requirement_lines` holds the
// lines of the requirements file uv reads.
bool validate_locked_requirements(const std::vector<std::string>& pkgs,
                                  std::vector<std::string>&       requirement_lines,
                                  std::string&                    error);

// argv after the uv executable:
//   pip install --no-config --python … --no-python-downloads --target … --only-binary :all:
//   --require-hashes [--link-mode copy] --index-url https://pypi.org/simple -r <requirements_file>
// own_copies: uv links files from its cache into the target by default, so a write to one reaches the
// cache and every other folder linked to it; a private folder gets copies.
// Pre-built wheels from PyPI only, never a source build (no setup.py runs) and no other index.
// --only-binary :all: is what rules out source builds: uv refuses it together with --no-build
// (exit 2 before installing anything, owner hand test 2026-12-01).
std::vector<std::string> uv_install_args(const std::string& python_executable,
                                         const std::string& target_dir,
                                         const std::string& requirements_file,
                                         bool               own_copies = false);

// True when `key` is on the keep-list copied into uv's child environment.
bool uv_child_environment_keeps(const char* key);

// argv after the uv executable to resolve loosely pinned requirements to exact versions and wheel
// hashes, with the same limits as uv_install_args (no config, the bundled Python and no Python
// downloads, wheels only, PyPI only; --only-binary :all: already rules out source builds, and uv refuses
// it together with --no-build):
//   pip compile --no-config --python … --no-python-downloads --only-binary :all:
//   --generate-hashes --no-header --no-annotate --index-url https://pypi.org/simple --quiet
//   -o <output_file> <requirements_file>
std::vector<std::string> uv_compile_args(const std::string& python_executable,
                                         const std::string& requirements_file,
                                         const std::string& output_file);

// Runs the bundled uv with `args` in `cwd`, with the kept environment only, no console window and
// a 120 s cap. `what` names the step in errors ("uv pip install").
bool run_uv(const std::vector<std::string>& args, const boost::filesystem::path& cwd, const std::string& what, std::string& error);

// Install Python dependencies into the shared packages directory via the bundled uv. Blocks, with
// a 120 s cap. Each entry must pass validate_locked_requirements(). A dependency that drops an
// interpreter start-up hook (sitecustomize, usercustomize, *.pth) into the shared folder is
// refused and the hook files are removed (H1). target_dir: the private folder of a plugin that runs
// without the sandbox (PluginPrivatePackages.hpp); empty = the shared one.
bool install_packages(const std::vector<std::string>& pkgs, std::string& error, const std::string& target_dir = {});

// Removes the start-up hook files (PythonInterpreter::find_startup_hook_files) in target_dir that are
// not in hooks_before and fails with a message naming them. True when none are new.
bool refuse_new_startup_hooks(const std::string& target_dir, const std::vector<std::string>& hooks_before, std::string& error);

// Read a local .py/.whl package's metadata without installing it, and report whether a package is
// already installed under the same directory.
bool inspect_local_plugin_package(const boost::filesystem::path& filepath,
                                  PluginDescriptor&              plugin_descriptor,
                                  bool&                          existing_installation,
                                  std::string&                   error);

// Copy a .py/.whl package into the plugin directory (the per-user cloud directory when the
// descriptor carries a cloud UUID and cloud_user_id is non-empty) and write its
// .install_state.json sidecar, backing up and restoring any existing installation on failure.
bool install_plugin(const boost::filesystem::path& filepath,
                    const std::string&             cloud_user_id,
                    PluginDescriptor&              plugin_descriptor,
                    std::string&                   error);
bool install_plugin(const boost::filesystem::path& filepath, const std::string& cloud_user_id, std::string& error);

} // namespace Slic3r::plugin_loader
