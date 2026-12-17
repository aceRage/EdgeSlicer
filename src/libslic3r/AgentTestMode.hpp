#pragma once

#include <string>

namespace Slic3r { namespace AgentTestMode {

// Agent test mode: the process mode of a test copy that an agent drives through the MCP endpoint (--mcp with a
// scratch --datadir). It is set once at startup, before the app object exists, and never cleared. While it is on,
// the copy reaches nothing but this computer: no printer, no cloud, no LAN discovery, no downloads, no update
// check, no phone hub, no browser and no other program. The cuts sit at the chokepoints themselves (the functions
// that open the connection or start the send), so a click on a Send button fails safely whatever led to it.
// See tests/design_orca_mcp_port.md, sections 4.2 and 11.2.
//
// Off in every normal start: each check below is then one atomic read that returns false.

// Any thread.
bool enabled();
// Startup only (GUI_Run), before any thread that could ask.
void enable();

// The text a refused operation reports, so a caller, a log reader and a test can tell a refusal from a failure:
// "Refused in agent test mode: <what>".
std::string refusal(const std::string& what);

// False when the mode is off. When it is on: logs the refusal of `what` and returns true; the caller then returns
// its own failure without touching the network. Any thread.
bool refuse(const char* what);
// As refuse(), but lets a loopback destination through: `host` is a host name or address without port, `url` a
// URL or a bare "host[:port][/path]". Nothing is resolved: a name other than "localhost" is refused, since the
// DNS lookup would itself leave the computer.
bool refuse_host(const std::string& host, const char* what);
bool refuse_url(const std::string& url, const char* what);

// Whether `host` is this computer by its spelling alone: "localhost", 127.0.0.0/8 as four decimal numbers, or
// "::1" (with or without brackets). Case-insensitive for the name.
bool loopback_host(const std::string& host);
// The host of `url` ("scheme://[user[:pass]@]host[:port][/...]", or the same without a scheme) is a loopback host.
// A URL whose host cannot be read is not loopback.
bool loopback_url(const std::string& url);

// How many operations were refused since the process started, for app_state and the checks. Any thread.
unsigned long refused_count();

// Tests only: turns the mode on for a scope and puts back what was there.
class ScopedForTests
{
public:
    explicit ScopedForTests(bool on = true);
    ~ScopedForTests();
    ScopedForTests(const ScopedForTests&)            = delete;
    ScopedForTests& operator=(const ScopedForTests&) = delete;

private:
    bool m_before;
};

}} // namespace Slic3r::AgentTestMode
