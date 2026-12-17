// Winsock before anything that may pull in <windows.h>.
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

#include "PluginNetworkHosts.hpp"
#include "libslic3r/AsciiCtype.hpp"

#include <slic3r/plugin/PluginFsUtils.hpp>
#include <slic3r/plugin/ipc/PluginLocalhostRelay.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <set>


namespace Slic3r { namespace plugin_net {

namespace {

std::string lower_ascii(std::string value)
{
    for (char& c : value)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return value;
}

std::string trim(const std::string& value)
{
    size_t b = 0, e = value.size();
    while (b < e && Slic3r::is_ascii_space(static_cast<unsigned char>(value[b])))
        ++b;
    while (e > b && Slic3r::is_ascii_space(static_cast<unsigned char>(value[e - 1])))
        --e;
    return value.substr(b, e - b);
}

bool parse_port(const std::string& text, int& port)
{
    const std::string t = trim(text);
    if (t.empty() || t.size() > 5 || t.find_first_not_of("0123456789") != std::string::npos)
        return false;
    port = std::stoi(t);
    return port >= 0 && port <= 65535;
}

std::mutex& resolver_mutex()
{
    static std::mutex m;
    return m;
}

Resolver& test_resolver()
{
    static Resolver r;
    return r;
}

std::vector<std::string> os_resolve(const std::string& host)
{
    std::vector<std::string> out;
#ifdef _WIN32
    // Python's socket module has started Winsock in this process already; a second, counted
    // start is harmless and keeps this usable on its own (tests).
    static const bool wsa_ok = [] {
        WSADATA data;
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    if (!wsa_ok)
        return out;
#endif
    addrinfo hints{};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result  = nullptr;
    if (::getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr)
        return out;
    for (const addrinfo* it = result; it != nullptr; it = it->ai_next) {
        char text[INET6_ADDRSTRLEN] = {};
        if (it->ai_family == AF_INET) {
            const auto* sa = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
            if (::inet_ntop(AF_INET, &sa->sin_addr, text, sizeof(text)) == nullptr)
                continue;
        } else if (it->ai_family == AF_INET6) {
            const auto* sa = reinterpret_cast<const sockaddr_in6*>(it->ai_addr);
            if (::inet_ntop(AF_INET6, &sa->sin6_addr, text, sizeof(text)) == nullptr)
                continue;
        } else {
            continue;
        }
        const std::string address = lower_ascii(text);
        if (std::find(out.begin(), out.end(), address) == out.end())
            out.push_back(address);
    }
    ::freeaddrinfo(result);
    return out;
}

// IPv6 text forms differ (zero compression, case): compare in canonical inet_ntop form.
std::string canonical_address(const std::string& address)
{
    const std::string a = lower_ascii(address);
    if (a.find(':') == std::string::npos)
        return a;
    std::string bare = a.substr(0, a.find('%')); // scope id
    in6_addr    v6{};
    if (::inet_pton(AF_INET6, bare.c_str(), &v6) != 1)
        return a;
    char text[INET6_ADDRSTRLEN] = {};
    if (::inet_ntop(AF_INET6, &v6, text, sizeof(text)) == nullptr)
        return a;
    return lower_ascii(text);
}

} // namespace

bool parse_socket_address(const std::string& target, std::string& host, int& port)
{
    host.clear();
    port              = -1;
    std::string value = trim(target);
    if (value.empty())
        return false;
    if (value.front() == '(') {
        // ('host', 443) or ('host', 443, 0, 0)
        const size_t quote = value.find_first_of("'\"");
        if (quote == std::string::npos)
            return false;
        const size_t end = value.find(value[quote], quote + 1);
        if (end == std::string::npos)
            return false;
        host              = value.substr(quote + 1, end - quote - 1);
        const size_t comma = value.find(',', end + 1);
        if (comma != std::string::npos) {
            const size_t stop = value.find_first_of(",)", comma + 1);
            int          p    = -1;
            if (parse_port(value.substr(comma + 1, stop == std::string::npos ? std::string::npos : stop - comma - 1), p))
                port = p;
        }
    } else if (value.front() == '[') {
        const size_t close = value.find(']');
        if (close == std::string::npos)
            return false;
        host = value.substr(1, close - 1);
        if (close + 1 < value.size() && value[close + 1] == ':') {
            int p = -1;
            if (parse_port(value.substr(close + 2), p))
                port = p;
        }
    } else if (std::count(value.begin(), value.end(), ':') == 1) {
        const size_t colon = value.find(':');
        host               = value.substr(0, colon);
        int p              = -1;
        if (parse_port(value.substr(colon + 1), p))
            port = p;
    } else {
        host = value;
    }
    host = lower_ascii(trim(host));
    while (!host.empty() && host.back() == '.')
        host.pop_back();
    return !host.empty() && host.find_first_of(" \t\r\n/?#@'\"") == std::string::npos;
}

bool is_ip_literal(const std::string& host)
{
    if (host.empty())
        return false;
    in_addr  v4{};
    in6_addr v6{};
    const std::string bare = host.substr(0, host.find('%'));
    return ::inet_pton(AF_INET, bare.c_str(), &v4) == 1 || ::inet_pton(AF_INET6, bare.c_str(), &v6) == 1;
}

std::vector<std::string> resolve_host(const std::string& host)
{
    Resolver resolver;
    {
        std::lock_guard<std::mutex> lock(resolver_mutex());
        resolver = test_resolver();
    }
    std::vector<std::string> addresses = resolver ? resolver(host) : os_resolve(host);
    for (std::string& a : addresses)
        a = canonical_address(a);
    return addresses;
}

void set_resolver_for_testing(Resolver resolver)
{
    std::lock_guard<std::mutex> lock(resolver_mutex());
    test_resolver() = std::move(resolver);
}

HostMap& HostMap::instance()
{
    static HostMap map;
    return map;
}

void HostMap::record(const std::string& plugin_key, const std::string& host, const std::vector<std::string>& addresses)
{
    if (plugin_key.empty() || host.empty())
        return;
    const std::string           name = lower_ascii(host);
    std::lock_guard<std::mutex> lock(m_mutex);
    auto&                       by_address = m_by_plugin[plugin_key];
    for (const std::string& raw : addresses) {
        const std::string address = canonical_address(raw);
        if (address.empty())
            continue;
        if (by_address.size() >= k_max_addresses_per_plugin && by_address.find(address) == by_address.end())
            by_address.clear(); // bounded: start over rather than grow without limit
        auto& hosts = by_address[address];
        if (std::find(hosts.begin(), hosts.end(), name) == hosts.end())
            hosts.push_back(name);
    }
}

std::vector<std::string> HostMap::hosts_for(const std::string& plugin_key, const std::string& address) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto                  plugin = m_by_plugin.find(plugin_key);
    if (plugin == m_by_plugin.end())
        return {};
    const auto it = plugin->second.find(canonical_address(address));
    return it == plugin->second.end() ? std::vector<std::string>{} : it->second;
}

void HostMap::forget(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_by_plugin.erase(plugin_key);
}

void HostMap::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_by_plugin.clear();
}

std::vector<std::string> connect_host_candidates(const std::string& plugin_key,
                                                 const std::string& target,
                                                 const std::string& last_resolved_host)
{
    std::string address;
    int         port = -1;
    if (plugin_key.empty() || !parse_socket_address(target, address, port) || !is_ip_literal(address))
        return {};
    // Local network, loopback and invalid addresses keep their own rules (LAN consent, the
    // localhost relay, hub ports), whatever name a plugin resolved to them (DNS rebinding).
    if (plugin_ipc::sandbox_network_target_kind(address) != plugin_ipc::NetworkTargetKind::Internet ||
        plugin_ipc::relay_is_loopback_host(address) || plugin_ipc::relay_is_this_computer(address))
        return {}; // this computer (any of its addresses): the localhost relay's rules, by address and port
    std::vector<std::string> hosts = HostMap::instance().hosts_for(plugin_key, address);
    if (hosts.empty() && !last_resolved_host.empty() && !is_ip_literal(last_resolved_host)) {
        const std::vector<std::string> answers = resolve_host(last_resolved_host);
        const std::string              wanted  = canonical_address(address);
        if (std::find(answers.begin(), answers.end(), wanted) != answers.end()) {
            HostMap::instance().record(plugin_key, last_resolved_host, answers);
            hosts.push_back(lower_ascii(last_resolved_host));
        }
    }
    return hosts;
}

std::size_t record_resolution(const std::string& plugin_key, const std::string& host)
{
    std::string name;
    int         port = -1;
    if (plugin_key.empty() || !parse_socket_address(host, name, port) || is_ip_literal(name))
        return 0;
    const std::vector<std::string> addresses = resolve_host(name);
    HostMap::instance().record(plugin_key, name, addresses);
    return addresses.size();
}

namespace {

bool is_public_ipv4(const unsigned char b[4])
{
    if (b[0] == 0 || b[0] == 10 || b[0] == 127)
        return false; // "this network", RFC 1918, loopback
    if (b[0] == 100 && b[1] >= 64 && b[1] <= 127)
        return false; // CGNAT 100.64/10
    if (b[0] == 169 && b[1] == 254)
        return false; // link-local
    if (b[0] == 172 && b[1] >= 16 && b[1] <= 31)
        return false; // RFC 1918
    if (b[0] == 192 && b[1] == 168)
        return false; // RFC 1918
    if (b[0] >= 224)
        return false; // multicast 224/4, reserved 240/4, broadcast
    return true;
}

} // namespace

bool is_public_address(const std::string& address)
{
    const std::string text = lower_ascii(trim(address));
    const std::string bare = text.substr(0, text.find('%'));
    if (bare.empty())
        return false;
    unsigned char v4[4] = {};
    if (::inet_pton(AF_INET, bare.c_str(), v4) == 1)
        return is_public_ipv4(v4);
    unsigned char v6[16] = {};
    if (::inet_pton(AF_INET6, bare.c_str(), v6) != 1)
        return false;
    // ::ffff:a.b.c.d is that IPv4 address.
    static const unsigned char mapped_prefix[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
    if (std::memcmp(v6, mapped_prefix, sizeof(mapped_prefix)) == 0)
        return is_public_ipv4(v6 + 12);
    // Only global unicast 2000::/3 is routed on the internet; ::, ::1, ULA fc00::/7, link-local
    // fe80::/10 and multicast ff00::/8 all fall outside it.
    return (v6[0] & 0xe0) == 0x20;
}

bool is_public_host(const std::string& raw_host, const std::vector<std::string>& resolved)
{
    std::string host = lower_ascii(trim(raw_host));
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    while (!host.empty() && host.back() == '.')
        host.pop_back();
    if (host.empty())
        return false;
    if (is_ip_literal(host))
        return is_public_address(host);
    // A name that only a local resolver knows (single label, .local, .lan, localhost ...).
    if (plugin_ipc::sandbox_network_target_kind(host) != plugin_ipc::NetworkTargetKind::Internet)
        return false;
    if (resolved.empty())
        return false;
    return std::all_of(resolved.begin(), resolved.end(), [](const std::string& address) { return is_public_address(address); });
}

bool public_https_allows(const HttpsDestination& destination)
{
    if (!destination.https || destination.port != 443 || destination.host.empty())
        return false;
    const std::string host = lower_ascii(trim(destination.host));
    if (is_ip_literal(host))
        return is_public_address(host) && !plugin_ipc::relay_is_this_computer(host);
    if (plugin_ipc::sandbox_network_target_kind(host) != plugin_ipc::NetworkTargetKind::Internet)
        return false; // before resolving: a local-looking name never needs the lookup
    const std::vector<std::string> addresses = resolve_host(host);
    if (!is_public_host(host, addresses))
        return false;
    return std::none_of(addresses.begin(), addresses.end(),
                        [](const std::string& address) { return plugin_ipc::relay_is_this_computer(address); });
}

PromptGate& PromptGate::instance()
{
    static PromptGate gate;
    return gate;
}

std::string PromptGate::key(const std::string& plugin_key, int category, const std::vector<std::string>& targets)
{
    std::string k = plugin_key + '\n' + std::to_string(category);
    for (const std::string& t : targets)
        k += '\n' + t;
    return k;
}

bool PromptGate::denied_locked(const std::string& key, std::chrono::steady_clock::time_point now) const
{
    const auto it = m_denied_until.find(key);
    return it != m_denied_until.end() && now < it->second;
}

bool PromptGate::ask(const std::string&           key,
                     const std::function<bool()>& ask,
                     const std::function<bool()>& still_waiting,
                     bool                         wait_if_open)
{
    std::shared_ptr<Pending> pending;
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (denied_locked(key, std::chrono::steady_clock::now()))
            return false;
        const auto open = m_open.find(key);
        if (open != m_open.end()) {
            // The same question is on screen: wait for its answer.
            if (!wait_if_open)
                return false;
            std::shared_ptr<Pending> shared = open->second;
            while (!shared->done) {
                m_cv.wait_for(lock, std::chrono::milliseconds(50));
                if (!shared->done && still_waiting && !still_waiting())
                    return false;
            }
            return shared->answer;
        }
        pending     = std::make_shared<Pending>();
        m_open[key] = pending;
        ++m_asks;
    }
    bool yes = false;
    try {
        yes = ask();
    } catch (...) {
        yes = false;
    }
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        pending->answer = yes;
        pending->done   = true;
        m_open.erase(key);
        if (!yes)
            m_denied_until[key] = std::chrono::steady_clock::now() + m_deny_ttl;
        else
            m_denied_until.erase(key);
    }
    m_cv.notify_all();
    return yes;
}

bool PromptGate::begin_posted(const std::string& key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (denied_locked(key, std::chrono::steady_clock::now()) || m_open.count(key))
        return false;
    m_open[key] = std::make_shared<Pending>();
    ++m_asks;
    return true;
}

void PromptGate::finish_posted(const std::string& key, bool yes)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto                  it = m_open.find(key);
        if (it != m_open.end()) {
            it->second->answer = yes;
            it->second->done   = true;
            m_open.erase(it);
        }
        if (!yes)
            m_denied_until[key] = std::chrono::steady_clock::now() + m_deny_ttl;
        else
            m_denied_until.erase(key);
    }
    m_cv.notify_all();
}

bool PromptGate::recently_denied(const std::string& key) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return denied_locked(key, std::chrono::steady_clock::now());
}

void PromptGate::forget(const std::string& plugin_key)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (plugin_key.empty()) {
        m_denied_until.clear();
        return;
    }
    const std::string prefix = plugin_key + '\n';
    for (auto it = m_denied_until.begin(); it != m_denied_until.end();) {
        if (it->first.compare(0, prefix.size(), prefix) == 0)
            it = m_denied_until.erase(it);
        else
            ++it;
    }
}

void PromptGate::set_deny_ttl_for_testing(std::chrono::milliseconds ttl)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_deny_ttl = ttl;
}

std::size_t PromptGate::asks_for_testing() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_asks;
}

namespace {

// Public suffixes of more than one label that matter in practice. Not the full Public Suffix
// List: an unknown multi-part suffix falls back to the last two labels, which for a second-level
// registry (e.g. "foo.example" under an unlisted "xx.yy") is wider than the real eTLD+1, so the
// list carries the common country registries and shared hosting platforms.
const std::set<std::string>& multi_part_suffixes()
{
    static const std::set<std::string> suffixes{
        // United Kingdom
        "co.uk", "org.uk", "me.uk", "ltd.uk", "plc.uk", "net.uk", "sch.uk", "ac.uk", "gov.uk", "nhs.uk", "police.uk",
        // Australia, New Zealand
        "com.au", "net.au", "org.au", "edu.au", "gov.au", "asn.au", "id.au", "co.nz", "net.nz", "org.nz", "govt.nz", "ac.nz",
        // Asia
        "co.jp", "ne.jp", "or.jp", "ac.jp", "go.jp", "gr.jp", "ad.jp", "com.cn", "net.cn", "org.cn", "gov.cn", "edu.cn",
        "com.hk", "net.hk", "org.hk", "com.tw", "net.tw", "org.tw", "co.kr", "or.kr", "ne.kr", "co.in", "net.in", "org.in",
        "firm.in", "gen.in", "ind.in", "com.sg", "net.sg", "org.sg", "com.my", "net.my", "org.my", "co.id", "or.id",
        "web.id", "co.th", "in.th", "com.vn", "net.vn", "com.ph", "net.ph", "com.pk", "co.il", "org.il", "ac.il",
        "com.tr", "net.tr", "org.tr", "com.sa", "com.ae",
        // Europe
        "com.pl", "net.pl", "org.pl", "com.ua", "org.ua", "co.at", "or.at", "com.es", "org.es", "com.pt", "com.gr",
        "co.hu", "com.ru", "net.ru", "org.ru",
        // Americas, Africa
        "com.br", "net.br", "org.br", "com.mx", "org.mx", "com.ar", "com.co", "com.pe", "com.ve", "com.ec", "com.uy",
        "co.za", "org.za", "com.ng", "co.ke", "com.eg",
        // Shared hosting: every customer is its own site
        "github.io", "gitlab.io", "pages.dev", "workers.dev", "netlify.app", "vercel.app", "herokuapp.com",
        "appspot.com", "web.app", "firebaseapp.com", "blogspot.com", "azurewebsites.net", "cloudfront.net",
        "s3.amazonaws.com", "onrender.com", "fly.dev", "glitch.me", "repl.co", "ngrok.io", "ngrok-free.app",
    };
    return suffixes;
}

std::vector<std::string> split_labels(const std::string& host)
{
    std::vector<std::string> labels;
    size_t                   start = 0;
    for (;;) {
        const size_t dot = host.find('.', start);
        labels.push_back(host.substr(start, dot == std::string::npos ? std::string::npos : dot - start));
        if (dot == std::string::npos)
            break;
        start = dot + 1;
    }
    return labels;
}

std::string join_tail(const std::vector<std::string>& labels, size_t count)
{
    std::string out;
    for (size_t i = labels.size() - count; i < labels.size(); ++i)
        out += (out.empty() ? "" : ".") + labels[i];
    return out;
}

// Host name of a grant entry: a URL (http/https), a bare host, host:port or a legacy address tuple.
std::string grant_host(const std::string& grant)
{
    std::string rest = grant;
    const auto  scheme = rest.find("://");
    if (scheme != std::string::npos) {
        rest = rest.substr(scheme + 3);
        rest = rest.substr(0, rest.find_first_of("/?#"));
        const auto at = rest.rfind('@');
        if (at != std::string::npos)
            rest = rest.substr(at + 1);
    }
    std::string host;
    int         port = -1;
    if (!parse_socket_address(rest, host, port))
        return {};
    return host;
}

} // namespace

std::string registrable_domain(const std::string& raw_host)
{
    std::string host = lower_ascii(trim(raw_host));
    while (!host.empty() && host.back() == '.')
        host.pop_back();
    if (host.empty() || is_ip_literal(host) || host.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789.-") != std::string::npos)
        return {};
    if (plugin_ipc::sandbox_network_target_kind(host) != plugin_ipc::NetworkTargetKind::Internet)
        return {}; // single label, .local/.lan/..., localhost
    const std::vector<std::string> labels = split_labels(host);
    for (const std::string& label : labels)
        if (label.empty() || label.front() == '-' || label.back() == '-')
            return {};
    if (labels.size() < 2)
        return {};
    // The longest listed suffix that ends the name (s3.amazonaws.com before amazonaws.com).
    size_t suffix_labels = 1;
    for (size_t n = (std::min)(labels.size(), size_t(3)); n >= 2; --n) {
        if (multi_part_suffixes().count(join_tail(labels, n))) {
            suffix_labels = n;
            break;
        }
    }
    if (labels.size() <= suffix_labels)
        return {}; // the name is itself a public suffix
    return join_tail(labels, suffix_labels + 1);
}

std::vector<std::string> image_sources_for_grants(const PluginPermissions& permissions)
{
    std::set<std::string> sources;
    for (const auto* bucket : {&permissions.network_http, &permissions.network_socket}) {
        for (const std::string& grant : *bucket) {
            const std::string host = grant_host(grant);
            if (host.empty() || is_ip_literal(host) || plugin_ipc::relay_is_this_computer(host))
                continue;
            const std::string domain = registrable_domain(host);
            if (domain.empty())
                continue;
            sources.insert("https://" + domain);
            sources.insert("https://*." + domain);
        }
    }
    return {sources.begin(), sources.end()};
}

std::string hosted_page_csp(const std::vector<std::string>& image_sources)
{
    std::string img = "img-src data: blob:";
    for (const std::string& source : image_sources) {
        // Only what image_sources_for_grants makes: https://[*.]domain, no quotes, spaces or ';'.
        if (source.rfind("https://", 0) != 0 || source.find_first_of(" ;,'\"\t\r\n") != std::string::npos)
            continue;
        img += " " + source;
    }
    return "default-src 'none'; script-src 'unsafe-inline' 'unsafe-eval'; style-src 'unsafe-inline'; " + img +
           "; font-src data:; media-src data: blob:; connect-src 'none'; frame-src 'none'; child-src 'none'; worker-src 'none'; "
           "form-action 'none'; base-uri 'none'";
}

std::string hosted_page_csp_for_grants(const PluginPermissions& permissions)
{
    return hosted_page_csp(image_sources_for_grants(permissions));
}

}} // namespace Slic3r::plugin_net
