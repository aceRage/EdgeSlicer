#pragma once

// Network permission keying by host name (owner hand test 2026-12-02, 3D Model Search).
//
// requests/urllib3 resolve a host name (socket.getaddrinfo, which names the host) and then
// connect to an address (socket.connect, which names only the IP). Asking about the IP showed one
// question per address ("('104.18.26.143', 443)"), and an Allow saved the IP, not the site. The
// audit hook now resolves an allowed name itself, remembers which addresses belong to which name
// for each plugin, and judges a connect to such an address as the name. Only public (internet)
// addresses are translated: a connect to a local-network, loopback or own address keeps its
// address target, so the LAN consent and the localhost rules apply whatever name led there.
//
// PromptGate: one question per plugin, category and target at a time. A caller that arrives while
// the same question is open waits for that answer instead of opening a second dialog, and a No
// is remembered for a short while, so library retries do not ask again.
//
// No wx, no Python: unit-tested directly (tests/slic3rutils/test_plugin_network_hosts.cpp).

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace Slic3r {
struct PluginPermissions;
namespace plugin_net {

// Splits a socket address target as the audit hook prints it: "('1.2.3.4', 443)",
// "('2606:4700::1', 443, 0, 0)", "1.2.3.4:443", "[::1]:443" or a bare address. `host` is
// lowercased and unbracketed; `port` is -1 when there is none. False when no host can be read.
bool parse_socket_address(const std::string& target, std::string& host, int& port);

// True for a numeric IPv4 or IPv6 address (no name).
bool is_ip_literal(const std::string& host);

// Addresses `host` resolves to (numeric strings), or empty. The default uses the OS resolver.
using Resolver = std::function<std::vector<std::string>(const std::string& host)>;
std::vector<std::string> resolve_host(const std::string& host);
void                     set_resolver_for_testing(Resolver resolver);

// Which names each plugin resolved to which addresses. Thread-safe, bounded per plugin.
class HostMap
{
public:
    static HostMap& instance();

    void                     record(const std::string& plugin_key, const std::string& host, const std::vector<std::string>& addresses);
    std::vector<std::string> hosts_for(const std::string& plugin_key, const std::string& address) const;
    void                     forget(const std::string& plugin_key);
    void                     clear();

    static constexpr std::size_t k_max_addresses_per_plugin = 4096;

private:
    mutable std::mutex                                                              m_mutex;
    std::map<std::string, std::map<std::string, std::vector<std::string>>> m_by_plugin; // plugin -> address -> hosts
};

// The names a socket.connect / socket.sendto target may be judged as, best first, for this
// plugin. Empty when the target is not an address literal, when the address is not a public one
// (local network, loopback, invalid: the address rules apply), or when no name the plugin
// resolved maps to it. `last_resolved_host` is the name the same thread resolved last: when the
// address is not mapped yet (the OS answered differently a moment later), that name is resolved
// again and accepted only if the address is among its answers.
std::vector<std::string> connect_host_candidates(const std::string& plugin_key,
                                                 const std::string& target,
                                                 const std::string& last_resolved_host);

// Called after a name lookup event (socket.getaddrinfo / gethostbyname) was allowed: resolves
// `host` (a name, not an address) and records its addresses for the plugin. Returns the count.
std::size_t record_resolution(const std::string& plugin_key, const std::string& host);

// One question per key at a time; a No is remembered for deny_ttl.
class PromptGate
{
public:
    static PromptGate& instance();

    // Key for a plugin's question: plugin, category and the targets it asks about.
    static std::string key(const std::string& plugin_key, int category, const std::vector<std::string>& targets);

    // Runs `ask` unless a No for `key` is still remembered (then false, without asking). A caller
    // that arrives while the same question is open waits for its answer (`still_waiting` returns
    // false to give up, e.g. when EdgeSlicer closes; the caller then gets false). With
    // wait_if_open false (the UI thread, which must not block under an open modal) such a caller
    // gets false at once.
    bool ask(const std::string&           key,
             const std::function<bool()>& ask,
             const std::function<bool()>& still_waiting = {},
             bool                         wait_if_open  = true);

    // For a question that is posted, not waited for: true when the caller should post it (no
    // question for key is open and no No is remembered). Pair with finish_posted().
    bool begin_posted(const std::string& key);
    void finish_posted(const std::string& key, bool yes);

    bool recently_denied(const std::string& key) const;
    // Forgets the remembered answers for one plugin (a new helper) or, with an empty key, all.
    void forget(const std::string& plugin_key);

    void set_deny_ttl_for_testing(std::chrono::milliseconds ttl);
    std::size_t asks_for_testing() const;

private:
    struct Pending
    {
        bool done   = false;
        bool answer = false;
    };

    bool denied_locked(const std::string& key, std::chrono::steady_clock::time_point now) const;

    mutable std::mutex                                           m_mutex;
    std::condition_variable                                      m_cv;
    std::map<std::string, std::shared_ptr<Pending>>              m_open;
    std::map<std::string, std::chrono::steady_clock::time_point> m_denied_until;
    std::chrono::milliseconds                                    m_deny_ttl{std::chrono::minutes(2)};
    std::size_t                                                  m_asks = 0;
};

// --- "Allow all public HTTPS requests" (owner 2026-12-03, PluginPermissions::network_public_https) ---

// True for a numeric address on the public internet: IPv4 outside 0/8, 10/8, 100.64/10, 127/8,
// 169.254/16, 172.16/12, 192.168/16, multicast 224/4 and reserved 240/4 (broadcast included);
// IPv6 only in global unicast 2000::/3 (so not ::, ::1, fc00::/7, fe80::/10, ff00::/8), with an
// IPv4-mapped address (::ffff:a.b.c.d) judged as its IPv4 address. A scope id ("%eth0") is
// ignored. False for a name or anything that does not parse (fail closed).
bool is_public_address(const std::string& address);

// True when `host` is public: an address literal by is_public_address(); a name only when it is
// not local-looking (no dot, localhost, .local, .lan, .home, .internal ...), at least one address
// was resolved for it, and every resolved address is public (a name with any private answer is
// not public). Pure: the caller passes what the name resolved to.
bool is_public_host(const std::string& host, const std::vector<std::string>& resolved);

// The destination of one audited network event, as the public-HTTPS grant judges it.
struct HttpsDestination
{
    std::string host;          // name or address literal, lowercase, no brackets; empty = none
    int         port  = -1;    // -1 when the event does not say
    bool        https = false; // an https:// URL, an HTTPS connection, or a connect/lookup on 443
};

// True when the public-HTTPS grant covers `destination`: https, port 443, and a public host. A
// name is resolved (resolve_host, so tests can inject answers); an address of this computer is
// never covered. Never plain http, another port, or a local-network or loopback destination.
bool public_https_allows(const HttpsDestination& destination);

// --- Images in a hosted plugin's pages (owner 2026-12-02, Model Search thumbnails) ---

// The registrable domain (eTLD+1) of a public host name: "api.printables.com" -> "printables.com",
// "img.example.co.uk" -> "example.co.uk". A built-in list of multi-part public suffixes (co.uk,
// com.au, co.jp, github.io ...) is used, not the full Public Suffix List. Empty for an IP literal,
// a single-label or local-network name (.local, .lan ...), localhost, or a name that is itself a
// public suffix.
std::string registrable_domain(const std::string& host);

// The https image sources a plugin's pages may load from: for each network grant (declared or
// allowed, URL, bare host or legacy address) on a public host name, "https://<domain>" and
// "https://*.<domain>" of its registrable domain. Never http, IP literals, LAN, loopback or this
// computer. Sorted, no duplicates.
std::vector<std::string> image_sources_for_grants(const PluginPermissions& permissions);

// The Content-Security-Policy of a hosted plugin's page: nothing from anywhere except inline
// script/style and data:/blob: images, fonts and media, plus `image_sources` for img-src.
std::string hosted_page_csp(const std::vector<std::string>& image_sources);

// hosted_page_csp(image_sources_for_grants(permissions)): the rule an open page is compared with
// when the plugin's grants change. Only the network grants matter (full access and the file and
// process grants do not change it).
std::string hosted_page_csp_for_grants(const PluginPermissions& permissions);

}} // namespace Slic3r::plugin_net
