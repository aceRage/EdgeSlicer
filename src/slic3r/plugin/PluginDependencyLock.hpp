#pragma once

#include <boost/filesystem/path.hpp>

#include <functional>
#include <string>
#include <vector>

namespace Slic3r {
struct PluginDescriptor;
}

// Python dependencies of a plugin that are not pinned and hashed (owner decision 2026-12-01, (b)).
//
// Pinned + hashed requirements (name==1.2.3 --hash=sha256:...) install as before, with no prompt.
// Anything looser ("numpy", "numpy>=2") is never installed as written. Instead, when the plugin is
// installed or enabled, the bundled uv resolves the whole list once (pip compile
// --generate-hashes, wheels only, PyPI only, the bundled Python) to exact versions and wheel
// SHA-256 hashes. The user sees one dialog naming the plugin and every package==version it would
// install (and the index). On OK a per-plugin lock file is written and the packages are installed
// from that lock only, hash-checked (uv --require-hashes). Later loads use the lock with no
// prompt; a new prompt comes only when the plugin's requirements (or the Python ABI/platform)
// change. Cancel leaves the plugin unloaded with a clear message, and start-up does not ask again
// until the person enables the plugin again (forget_declined).
//
// The lock lives in <data_dir>/orca_plugins/dependency_locks/<plugin_key>.json, not in the
// plugin's plugin_data folder: that folder is the sandboxed helper's read-write grant, and a lock
// the plugin could edit would get other wheels installed outside the sandbox with no prompt. The
// lock folder is listed as a secret store, so no OS grant or audited open reaches it.
namespace Slic3r::plugin_deps {

struct LockedPackage
{
    std::string              name;    // as uv printed it
    std::string              version; // exact
    std::vector<std::string> hashes;  // "sha256:<64 hex>"
    std::string              line;    // the requirements-file line uv installs from
};

struct DependencyLock
{
    int                        version{1};
    std::string                plugin_key;
    std::string                fingerprint; // requirements_fingerprint() it was resolved for
    std::string                index_url;
    std::vector<LockedPackage> packages;
};

// PEP 503 normalised project name of a requirement ("Foo_Bar[x]>=1" -> "foo-bar"); empty when the
// requirement does not start with a name.
std::string normalized_requirement_name(const std::string& requirement);

// True when every requirement is already "name==version --hash=sha256:..." (today's path).
bool requirements_are_locked(const std::vector<std::string>& requirements);

// Python ABI, platform, index and lock format: a change in any of them means a new resolve.
std::string environment_tag();

// What a lock is bound to: the plugin's requirements (trimmed, sorted) plus environment_tag().
// The plugin's file hash is not part of it, so a plugin update with the same requirements does
// not ask again.
std::string requirements_fingerprint(const std::vector<std::string>& requirements, const std::string& environment);

// Parses `uv pip compile --generate-hashes --no-header --no-annotate` output. Every package must
// pass plugin_loader::validate_locked_requirements (exact pin, sha256 hashes, plain PEP 508).
bool parse_uv_compile_output(const std::string& text, std::vector<LockedPackage>& out, std::string& error);

// Every requirement the plugin declared is in the lock (by normalised name).
bool lock_covers_requirements(const DependencyLock& lock, const std::vector<std::string>& requirements, std::string& error);

std::string lock_to_json(const DependencyLock& lock);
bool        lock_from_json(const std::string& text, DependencyLock& out, std::string& error);

boost::filesystem::path lock_dir();
boost::filesystem::path lock_path(const std::string& plugin_key);

// A lock is trusted only when it parses, names this plugin, matches `fingerprint`, covers every
// declared requirement and every line passes validate_locked_requirements again.
bool load_trusted_lock(const std::string&              plugin_key,
                       const std::vector<std::string>& requirements,
                       const std::string&              fingerprint,
                       DependencyLock&                 out,
                       std::string&                    error);

// Start-up does not ask again for requirements the person declined; enabling the plugin from
// Home > Plugins (or Reload) calls forget_declined first.
void forget_declined(const std::string& plugin_key);
bool was_declined(const std::string& plugin_key, const std::string& fingerprint);

// Installs a plugin's dependencies: today's path for pinned + hashed lists; otherwise an existing
// trusted lock, or resolve + consent + lock. Blocks (the consent dialog runs on the UI thread).
// target_dir: where to install; empty = the shared packages folder.
bool install_plugin_dependencies(const PluginDescriptor& descriptor, std::string& error, const std::string& target_dir = {});

// Tests (no network, no GUI). Resolver: requirements in, uv compile output out. Consent: true =
// OK. Installer: the locked requirement lines and the target folder ("" = shared). Empty functions
// restore the real ones.
using Resolver  = std::function<bool(const std::vector<std::string>& requirements, std::string& compiled, std::string& error)>;
using Consent   = std::function<bool(const std::string& plugin_name, const DependencyLock& lock)>;
using Installer = std::function<bool(const std::vector<std::string>& lines, const std::string& target_dir, std::string& error)>;
void set_resolver_for_testing(Resolver resolver);
void set_consent_for_testing(Consent consent);
void set_installer_for_testing(Installer installer);

} // namespace Slic3r::plugin_deps
