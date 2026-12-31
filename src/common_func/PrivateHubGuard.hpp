#pragma once

// The private phone hub of an agent's test copy: when it may exist and which ports it may use. Header-only and free
// of wx, Boost and libslic3r, like McpLaunchGuard.hpp: the start is judged before anything reads a data folder, the
// same rules are asked again where the hub starts and where it listens (GUI/RemoteHub.cpp), and the tests run them.
//
// The phone hub belongs to the main install. A test copy never takes it (--no-hub, the edgeslicer_no_hub marker), so
// what only the hub's owner may do - change the Work List - answers read_only there. With --private-hub, and only with
// it, a copy in agent test mode runs a hub of its own INSIDE its own process: on 127.0.0.1, on ports the system picks,
// with everything it stores in the scratch data folder. It never asks another hub anything.

#include "McpLaunchGuard.hpp"

#include <filesystem>
#include <fstream>
#include <string>

namespace Slic3r { namespace PrivateHubGuard {

// What `edge_mcp.py start --private-hub` leaves in a data folder it made itself: MARKER_FIRST_LINE, then the folder's
// own path. The path is what makes a copied folder not count.
inline constexpr const char* MARKER_NAME       = "edge_mcp_private_hub.txt";
inline constexpr const char* MARKER_FIRST_LINE = "made by edge_mcp.py start --private-hub";

inline bool made_by_launcher(const std::filesystem::path& datadir)
{
    if (datadir.empty())
        return false;
    std::ifstream in(datadir / MARKER_NAME, std::ios::binary);
    std::string   first, path;
    if (!in || !std::getline(in, first) || !std::getline(in, path))
        return false;
    for (std::string* line : {&first, &path})
        while (!line->empty() && (line->back() == '\r' || line->back() == ' '))
            line->pop_back();
    if (first != MARKER_FIRST_LINE || path.empty())
        return false;
    const std::filesystem::path named = std::filesystem::u8path(path);
    return named.is_absolute() && McpLaunchGuard::same_folder(named, datadir);
}

struct Facts
{
    bool option    = false; // --private-hub
    bool test_mode = false; // agent test mode (at the start of the process: --mcp)
    bool hub       = false; // --hub: the process of the main install's kind of hub
    bool windows   = false; // checked on Windows only so far
    bool scratch   = false; // made_by_launcher(the data folder)
};

// "" when the private hub may run, else why not. Without the option there is nothing to refuse.
inline std::string refusal(const Facts& f)
{
    if (!f.option)
        return {};
    if (!f.test_mode)
        return "--private-hub works only in agent test mode: it needs --mcp";
    if (f.hub)
        return "--private-hub cannot be combined with --hub";
    if (!f.windows)
        return "--private-hub works on Windows only";
    if (!f.scratch)
        return std::string("--private-hub needs a scratch data folder made by edge_mcp.py start --private-hub (") + MARKER_NAME +
               " in it must name that folder)";
    return {};
}

inline bool allowed(const Facts& f) { return f.option && refusal(f).empty(); }

// Whether the private hub may listen on `port`: never one EdgeSlicer uses for something else, which includes the phone
// hub's whole range (13640 to 13659), and never one of go2rtc's WebRTC ports (8555 to 8574).
inline bool port_allowed(int port)
{
    return port > 0 && port <= 65535 && !McpLaunchGuard::port_reserved(port) && !(port >= 8555 && port <= 8574);
}

}} // namespace Slic3r::PrivateHubGuard
