#pragma once

// Whether a start with --mcp may go ahead. Header-only and free of wx, Boost and libslic3r: both entry points run it
// before initSentry(), which is the first thing to read a data folder, and tests/automation runs it directly.
//
// --mcp starts the MCP endpoint and with it agent test mode. An agent drives that copy, so it must never run on a
// person's own profile: the start is refused unless --datadir names a folder outside every protected root (the
// per-user application data folder and the portable data_dir beside the executable), and unless the port is one
// EdgeSlicer does not use for something else. See tests/design_orca_mcp_port.md, section 4.2.

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace Slic3r { namespace McpLaunchGuard {

// Ports EdgeSlicer already uses on the loopback: the OAuth callback (13618), the page server (13619, upstream's MCP
// default) and the hub with the Bambu login callback (13640 to 13659).
inline bool port_reserved(int port) { return port == 13618 || port == 13619 || (port >= 13640 && port <= 13659); }

// A key two spellings of one folder share where the file system can tell: the path made absolute and normal,
// with '/' separators, no trailing separator, and ASCII letters folded where the platform ignores case. Links
// and non-ASCII case are left to same_folder().
inline std::string compare_key(const std::filesystem::path& path)
{
    std::error_code       ec;
    std::filesystem::path full = std::filesystem::weakly_canonical(path, ec);
    if (ec || full.empty())
        full = path.lexically_normal();
    std::string key = full.generic_u8string();
    while (key.size() > 1 && key.back() == '/')
        key.pop_back();
#if defined(_WIN32) || defined(__APPLE__)
    for (char& c : key)
        if (c >= 'A' && c <= 'Z') // ASCII only, whatever the locale: this file is built without libslic3r
            c = char(c - 'A' + 'a');
#endif
    return key;
}

// Both exist and are the same folder to the file system, whatever the spelling (case, short names, links).
inline bool same_folder(const std::filesystem::path& a, const std::filesystem::path& b)
{
    std::error_code ec;
    const bool      same = std::filesystem::equivalent(a, b, ec);
    return !ec && same;
}

// `path` is `root` or lies inside it. `path` need not exist: each of its ancestors that does is compared too.
inline bool at_or_under(const std::filesystem::path& path, const std::filesystem::path& root)
{
    if (root.empty())
        return false;
    const std::string p = compare_key(path);
    const std::string r = compare_key(root);
    if (!r.empty() && (p == r || (p.size() > r.size() && p.compare(0, r.size(), r) == 0 && (r.back() == '/' || p[r.size()] == '/'))))
        return true;
    std::filesystem::path at = path.lexically_normal();
    for (int depth = 0; depth < 256 && !at.empty(); ++depth) {
        if (same_folder(at, root))
            return true;
        const std::filesystem::path up = at.parent_path();
        if (up == at)
            break;
        at = up;
    }
    return false;
}

// What the command line asked for, as common::set_datadir_from_command_line() read it.
struct Request
{
    bool        mcp      = false; // --mcp or --mcp-port was given
    bool        has_port = false; // --mcp-port was given
    bool        port_ok  = true;  // its value is a whole number
    int         port     = 0;     // 0 lets the system pick
    std::string datadir;          // --datadir, UTF-8; empty when not given
    bool        has_instance = false; // --mcp-instance was given
    std::string instance;             // its value
};

// A name for one of several copies that share a data folder (--mcp-instance): 1 to 32 ASCII letters, digits, '-' and
// '_', starting with a letter or a digit. It becomes part of a folder name (Mcp/McpToken.hpp), so nothing else passes.
inline bool instance_name_ok(const std::string& name)
{
    if (name.empty() || name.size() > 32)
        return false;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c     = name[i];
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && (i == 0 || (c != '-' && c != '_')))
            return false;
    }
    return true;
}

// "" when the start may go ahead, else the reason to print before the process exits. `datadir` is the request's
// folder as a path (the caller converts from UTF-8 the way its platform needs).
inline std::string refusal(const Request& request, const std::filesystem::path& datadir,
                           const std::vector<std::filesystem::path>& protected_roots)
{
    if (!request.mcp)
        return request.has_instance ? "--mcp-instance names a copy of an automated test: it needs --mcp" : std::string();
    if (request.has_instance && !instance_name_ok(request.instance))
        return "--mcp-instance needs a name of 1 to 32 letters, digits, '-' and '_' that starts with a letter or a digit";
    if (request.datadir.empty() || datadir.empty())
        return "--mcp needs --datadir <scratch folder>: the MCP endpoint never runs on the default data folder";
    if (!datadir.is_absolute())
        return "--mcp needs an absolute --datadir";
    for (const std::filesystem::path& root : protected_roots)
        if (at_or_under(datadir, root))
            return "--mcp refuses this --datadir: it is inside a folder that holds real profiles (" + root.generic_u8string() +
                   "); use a scratch folder elsewhere";
    if (request.has_port) {
        if (!request.port_ok || request.port < 0 || request.port > 65535)
            return "--mcp-port needs a port from 0 to 65535 (0 lets the system pick one)";
        if (port_reserved(request.port))
            return "--mcp-port " + std::to_string(request.port) + " is a port EdgeSlicer uses for something else; leave it out to "
                   "let the system pick one";
    }
    return {};
}

}} // namespace Slic3r::McpLaunchGuard
