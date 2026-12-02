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

#include <slic3r/plugin/ipc/PluginLocalhostRelay.hpp>
#include <slic3r/plugin/ipc/PluginSandbox.hpp>

#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cctype>
#include <cstring>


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
    while (b < e && std::isspace(static_cast<unsigned char>(value[b])))
        ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(value[e - 1])))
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

}} // namespace Slic3r::plugin_net
