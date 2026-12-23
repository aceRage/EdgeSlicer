#pragma once

#include "PluginDescriptor.hpp"

#include <boost/filesystem/path.hpp>

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r { namespace plugin_trust {

// Allow-list sidecar under {data_dir}/orca_plugins. Never {data_dir}/plugins (UltraNet).
inline constexpr const char* k_sidecar_name     = "trust.json";
inline constexpr const char* k_sig_suffix       = ".sig";
inline constexpr const char* k_payload_version  = "edge-plugin-sig-v1";
inline constexpr const char* k_shipped_keys_rel = "python_plugins/trust_keys.json";

// Existing installs from before phase 5 have no pin and no signature, so they come up Untrusted
// until the user re-approves (local pin) or installs a package signed by a trusted publisher.

struct Publisher
{
    std::string name;
    std::string public_key; // 32-byte Ed25519 public key, 64 lowercase hex chars
    std::string source;     // "shipped" or "user"
};

struct Pin
{
    std::string sha256;     // SHA-256 of the plugin tree (sorted relative paths + content)
    std::string plugin_key; // required; local sideload of a named package
};

// Run anyway is bound to this tree hash so an update does not keep the override.
struct UnsandboxedOverride
{
    std::string plugin_key;
    std::string sha256;
};

// Plugins unsandboxed mode (tests/design_plugins_unsandboxed_mode.md, owner 2026-12-05): the user
// chose "Run without the sandbox" for this plugin's files. A separate list from `unsandboxed`
// ("sandbox unavailable, run anyway"); neither implies the other. Bound to the tree hash (D5): any
// change to the plugin's files drops it. Only the parent writes it (the helper cannot read
// trust.json); nothing a plugin, manifest, project or signature carries can add one.
inline constexpr int k_unconfined_mode = 1;
struct UnconfinedChoice
{
    std::string plugin_key;
    std::string sha256;
    std::string version;
    std::string chosen; // UTC, ISO 8601
    // What the mode meant when the user chose it. A later release that changes the meaning bumps
    // k_unconfined_mode, and an entry with another number no longer matches (asks again).
    int         mode{k_unconfined_mode};
};

// Owner 2026-12-01: a plugin may talk to devices on the local network only when the user allowed
// it. One decision per plugin, bound to the plugin version it was made for: an update asks again.
// Kept in trust.json (the helper cannot read it), never on the plugin's own sidecar.
struct LanDecision
{
    std::string plugin_key;
    std::string version;
    bool        allowed{false};
};

enum class LanAccess { Unknown, Allowed, Denied };

struct TrustStore
{
    std::vector<Publisher>           shipped_publishers;
    std::vector<Publisher>           user_publishers;
    std::vector<Pin>                 pins;
    std::vector<UnsandboxedOverride> unsandboxed;
    std::vector<UnconfinedChoice>    unconfined;
    // The preference python_plugins_allow_unconfined once more, in the one file every EdgeSlicer on
    // this data folder reads afresh: the app config is read at start only, so without this a second
    // instance would go on after the first turned the mode off. Both must say yes.
    bool                             allow_unconfined{false};
    std::vector<LanDecision>         lan;
    // Owner 2026-12-01 (localhost relay): services on this computer, same shape as lan.
    std::vector<LanDecision>         localhost;
    // Plugin imports (tests/design_plugin_downloads.md D5): "Always allow imports from this
    // plugin", per plugin and version, same shape as lan ("imports" in trust.json).
    std::vector<LanDecision>         imports;
    // Owner 2026-12-03 (open shim): "Always open links from this plugin", per plugin and version,
    // same shape ("links" in trust.json).
    std::vector<LanDecision>         links;
    // Owner 2026-12-03 (preset writes): "Always for this plugin version" for changes to the edited
    // process / filament / printer presets, same shape ("presets" in trust.json).
    std::vector<LanDecision>         presets;
    bool                             user_file_corrupt{false};
};

struct SignedMetadata
{
    std::string              name;
    std::string              version;
    std::vector<std::string> types;
    std::string              min_orca_version;
    std::string              plugin_key;
    std::vector<std::string> dependencies;
};

struct Signature
{
    std::string    public_key;
    std::string    signature; // 64-byte Ed25519 signature, 128 lowercase hex chars
    std::string    hash;
    std::string    publisher;
    SignedMetadata metadata;
};

enum class TrustKind { Untrusted, ApprovedLocally, Signed };

struct TrustState
{
    TrustKind   kind{TrustKind::Untrusted};
    std::string publisher;
    // D2: Signed by a key shipped with EdgeSlicer (resources/python_plugins/trust_keys.json), not
    // a user-added publisher. Only these may be imported in-process / run on the early steps.
    bool        shipped_publisher{false};
    std::string sha256;
    std::string label;
    std::string error;

    bool allowed() const { return kind != TrustKind::Untrusted; }
};

boost::filesystem::path trust_sidecar_path();
boost::filesystem::path shipped_keys_path();
boost::filesystem::path signature_path(const boost::filesystem::path& package);

// True when `path` is UltraNet's {data_dir}/plugins or a file inside it (case-insensitive,
// NFC/NFD, dangling-symlink, and equivalent() rules from PluginAuditManager).
bool path_is_ultranet(const boost::filesystem::path& path);

std::string sha256_hex(const unsigned char* data, size_t len);
std::string sha256_file(const boost::filesystem::path& path, std::string& error);
// Canonical tree hash of a plugin file or plugin root: sorted relative paths plus content.
// Skips .sig files, __pycache__, __whl_extracted__, and .install_state.json. Does not follow
// symlinks out of the root (an escaping symlink fails the hash). uv-installed deps are not
// part of this tree.
std::string sha256_plugin_tree(const boost::filesystem::path& root, std::string& error);

// Binds name, version, types, min_orca_version, plugin_key, and declared deps. Requested
// permissions are not on the descriptor at sign/evaluate time (they come from
// request_permissions() at first load), so they are not part of this payload.
std::string    canonical_payload(const std::string& sha256, const SignedMetadata& metadata);
SignedMetadata metadata_from_descriptor(const PluginDescriptor& descriptor);
bool           metadata_matches(const SignedMetadata& signed_meta, const PluginDescriptor& descriptor);

// Ed25519 via OpenSSL EVP. seed_hex is a 32-byte private scalar (64 hex chars). Used by tests
// and by an offline signer; the application never ships a private key.
bool public_key_from_seed(const std::string& seed_hex, std::string& public_hex, std::string& error);
bool sign(const std::string& seed_hex, const std::string& message, std::string& signature_hex, std::string& error);
bool verify(const std::string& public_hex, const std::string& message, const std::string& signature_hex);

bool write_signature_file(const boost::filesystem::path& package, const Signature& sig, std::string& error);
bool read_signature_file(const boost::filesystem::path& package, Signature& sig, std::string& error);

// Never throws. A missing sidecar is empty-trust. A corrupt or unparseable file, a missing
// version, or any version other than 1 is empty-trust (no user pins, no user publishers) and
// never crashes; shipped keys still apply.
TrustStore load_trust_store();
// Atomic replace. Refuses to write if the sidecar path resolves into UltraNet {data_dir}/plugins
// or if store.user_file_corrupt is set (would wipe existing pins). Call reset_corrupt_trust_store
// for an explicit empty rewrite.
bool save_trust_store(const TrustStore& store, std::string& error);
bool reset_corrupt_trust_store(std::string& error);

bool add_user_publisher(const Publisher& publisher, std::string& error);
bool pin_hash(const std::string& plugin_key, const std::string& sha256, std::string& error);
bool unpin_plugin(const std::string& plugin_key, std::string& error);

// Phase 8: plugins the user explicitly allowed to run when the OS sandbox cannot be applied.
// Stored on the same trust.json sidecar as the pin allow-list. Never implied by a pin.
// Bound to sha256 so an updated package does not keep Run anyway. A legacy string-only
// trust.json entry is ignored (fail closed). Empty sha256 never matches.
bool is_unsandboxed(const std::string& plugin_key, const std::string& sha256);
bool is_unsandboxed(const std::string& plugin_key); // hashes the installed tree; false if missing
bool allow_unsandboxed(const std::string& plugin_key, const std::string& sha256, std::string& error);
bool clear_unsandboxed(const std::string& plugin_key, std::string& error);

// Unconfined mode choices ("unconfined" in trust.json). is_unconfined is true only for an entry of
// this plugin_key with exactly this 64-hex tree hash and the current k_unconfined_mode; an empty or
// malformed hash, a corrupt trust.json or a legacy `unsandboxed` entry never matches. The global key
// (plugin_prefs::k_allow_unconfined) is checked by the caller (plugin_ipc::unconfined_effective),
// not here: with it off the list is kept but ignored.
bool is_unconfined(const std::string& plugin_key, const std::string& sha256);
bool set_unconfined(const std::string& plugin_key, const std::string& sha256, const std::string& version, std::string& error);
bool clear_unconfined(const std::string& plugin_key, std::string& error);
// TrustStore::allow_unconfined, read from disk. False on a corrupt or missing trust.json.
bool unconfined_allowed();
bool set_unconfined_allowed(bool allowed, std::string& error);
// The plugin keys with an entry (any hash), for the global-off path and the Home line.
std::vector<std::string> unconfined_plugin_keys();
bool has_unconfined_entry(const std::string& plugin_key);

// Local-network access (Windows: the helper also gets privateNetworkClientServer). Unknown when
// no decision exists for this exact version (never asked, or the plugin was updated since), and
// on a corrupt trust.json (fail closed: never Allowed). Default deny.
LanAccess lan_access(const std::string& plugin_key, const std::string& version);
bool      set_lan_access(const std::string& plugin_key, const std::string& version, bool allowed, std::string& error);
// Forget the decision: the next first use asks again.
bool      clear_lan_access(const std::string& plugin_key, std::string& error);

// Localhost (owner 2026-12-01, option 2): services on this computer, reached through EdgeSlicer's
// relay because Windows AppContainer blocks loopback even with the LAN capability. Same rules as
// the LAN decision: per plugin and version, Unknown on a corrupt file, default deny. Stored in
// trust.json next to the LAN list ("localhost").
LanAccess localhost_access(const std::string& plugin_key, const std::string& version);
bool      set_localhost_access(const std::string& plugin_key, const std::string& version, bool allowed, std::string& error);
bool      clear_localhost_access(const std::string& plugin_key, std::string& error);

// Plugin imports (D5): Allowed after "Always allow imports from this plugin", Denied after
// "Revoke import access" on the card (refused without a dialog until allowed again there),
// Unknown otherwise (a dialog every time). Per plugin and version, like the LAN decision.
LanAccess import_access(const std::string& plugin_key, const std::string& version);
bool      set_import_access(const std::string& plugin_key, const std::string& version, bool allowed, std::string& error);
bool      clear_import_access(const std::string& plugin_key, std::string& error);

// The per-plugin decisions share one implementation (Imports is not a network scope; it only
// shares the storage shape; nor is Links, the http/https links a hosted plugin may open: Allowed
// after "Always for this plugin", Denied after "Turn off link opening" on its card, Unknown asks;
// nor is Presets, changes to the edited presets: Allowed after "Always for this plugin version",
// Denied after "Turn off preset changes" on its card, Unknown asks).
enum class NetworkScope { Lan, Localhost, Imports, Links, Presets };
LanAccess network_access(NetworkScope scope, const std::string& plugin_key, const std::string& version);
bool      set_network_access(NetworkScope scope, const std::string& plugin_key, const std::string& version, bool allowed, std::string& error);
bool      clear_network_access(NetworkScope scope, const std::string& plugin_key, std::string& error);

bool is_hash_pinned(const TrustStore& store, const std::string& plugin_key, const std::string& sha256);
bool plugin_key_has_different_pin(const TrustStore& store, const std::string& plugin_key, const std::string& sha256);

// A local file install prompts unless this plugin_key is already pinned to this exact hash.
bool local_install_needs_prompt(const std::string& plugin_key, const std::string& sha256);

TrustState evaluate(const PluginDescriptor& descriptor);

// H5, helper only: the plugin tree hash EdgeSlicer verified (signature or pin) before it sent the
// load. The helper cannot read trust.json (it is a secret store), so evaluate() in the helper
// accepts a plugin whose tree still hashes to this value, and otherwise only a valid signature
// from a shipped publisher key.
void set_parent_verified_hash(const std::string& plugin_key, const std::string& sha256);
TrustState evaluate_package(const boost::filesystem::path& package, const PluginDescriptor& descriptor);

std::string refuse_untrusted_message();
std::string trust_label(const TrustState& state);

}} // namespace Slic3r::plugin_trust
