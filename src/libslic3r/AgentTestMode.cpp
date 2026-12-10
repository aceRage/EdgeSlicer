#include "libslic3r/AsciiCtype.hpp"
#include "AgentTestMode.hpp"

#include <boost/log/trivial.hpp>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <string>

namespace Slic3r { namespace AgentTestMode {

namespace {

std::atomic<bool>          g_enabled{false};
std::atomic<unsigned long> g_refused{0};

std::string lower(std::string s)
{
    for (char& c : s)
        c = Slic3r::ascii_tolower(c);
    return s;
}

// "127.a.b.c" with each part 1 to 3 decimal digits, at most 255.
bool loopback_v4(const std::string& host)
{
    int         parts = 0;
    std::size_t pos   = 0;
    while (pos <= host.size()) {
        const std::size_t dot = host.find('.', pos);
        const std::size_t end = dot == std::string::npos ? host.size() : dot;
        const std::size_t len = end - pos;
        if (len == 0 || len > 3)
            return false;
        int value = 0;
        for (std::size_t i = pos; i < end; ++i) {
            if (host[i] < '0' || host[i] > '9')
                return false;
            value = value * 10 + (host[i] - '0');
        }
        if (value > 255 || (parts == 0 && value != 127))
            return false;
        ++parts;
        if (dot == std::string::npos)
            break;
        pos = dot + 1;
    }
    return parts == 4;
}

// The host of an authority "[user[:pass]@]host[:port]", brackets of an IPv6 literal kept off; "" when unreadable.
std::string host_of_authority(std::string authority)
{
    // Whatever stands before the last '@' is user info, however much it looks like a host.
    if (const std::size_t at = authority.rfind('@'); at != std::string::npos)
        authority.erase(0, at + 1);
    if (authority.empty())
        return {};
    if (authority.front() == '[') {
        const std::size_t close = authority.find(']');
        if (close == std::string::npos)
            return {};
        // Only a port may follow the bracket.
        if (close + 1 < authority.size() && authority[close + 1] != ':')
            return {};
        return authority.substr(1, close - 1);
    }
    const std::size_t colon = authority.find(':');
    // More than one colon without brackets is a bare IPv6 address, which has no port.
    if (colon != std::string::npos && authority.find(':', colon + 1) != std::string::npos)
        return authority;
    return authority.substr(0, colon);
}

} // namespace

bool enabled() { return g_enabled.load(std::memory_order_relaxed); }

void enable()
{
    if (!g_enabled.exchange(true))
        BOOST_LOG_TRIVIAL(warning) << "Agent test mode is on: printers, cloud, LAN discovery, downloads, update checks, the "
                                      "phone hub and program launches are refused";
}

std::string refusal(const std::string& what) { return "Refused in agent test mode: " + what; }

bool refuse(const char* what)
{
    if (!enabled())
        return false;
    ++g_refused;
    BOOST_LOG_TRIVIAL(warning) << refusal(what != nullptr ? what : "");
    return true;
}

bool refuse_host(const std::string& host, const char* what)
{
    if (!enabled() || loopback_host(host))
        return false;
    return refuse(what);
}

bool refuse_url(const std::string& url, const char* what)
{
    if (!enabled() || loopback_url(url))
        return false;
    return refuse(what);
}

bool loopback_host(const std::string& host_in)
{
    std::string host = lower(host_in);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']')
        host = host.substr(1, host.size() - 2);
    if (host == "localhost" || host == "::1")
        return true;
    return loopback_v4(host);
}

bool loopback_url(const std::string& url)
{
    std::size_t start = 0;
    if (const std::size_t scheme = url.find("://"); scheme != std::string::npos) {
        // A scheme is letters, digits, '+', '-' and '.'; anything else before "://" is not one.
        for (std::size_t i = 0; i < scheme; ++i) {
            const unsigned char c = static_cast<unsigned char>(url[i]);
            if (!Slic3r::is_ascii_alnum(c) && c != '+' && c != '-' && c != '.')
                return false;
        }
        start = scheme + 3;
    }
    // A backslash is read as a slash by some URL parsers and as part of the host by others: refuse it.
    const std::size_t end = url.find_first_of("/?#\\", start);
    if (end != std::string::npos && url[end] == '\\')
        return false;
    const std::string host = host_of_authority(url.substr(start, end == std::string::npos ? std::string::npos : end - start));
    for (const char c : host)
        if (static_cast<unsigned char>(c) <= ' ' || c == '%')
            return false;
    return !host.empty() && loopback_host(host);
}

unsigned long refused_count() { return g_refused.load(std::memory_order_relaxed); }

ScopedForTests::ScopedForTests(bool on) : m_before(g_enabled.exchange(on)) {}
ScopedForTests::~ScopedForTests() { g_enabled.store(m_before); }

}} // namespace Slic3r::AgentTestMode
