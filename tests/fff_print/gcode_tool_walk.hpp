#pragma once

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <vector>

// Walks a finished G-code file as the printer does and lists every extrusion with the tool that makes it, so a test can
// compare that tool with the filament the feature was given, and the tool's temperature with the filament's. Reads both the ";TYPE:" / ";Z:" and the "; FEATURE: " /
// "; Z_HEIGHT: " (Bambu Lab) tags. T numbers past the filaments (T255, T1000, ...) are printer commands, not tools.
namespace Slic3r { namespace Test {

struct ToolWalkExtrusion
{
    size_t      line    = 0;  // 1-based line of the file
    int         tool    = -1; // -1: no T command so far
    std::string role;         // as named in the file
    double      layer_z = 0.; // the layer's print Z
    double      z       = 0.; // the nozzle's Z
    double      x       = 0.;
    double      y       = 0.;
    double      e       = 0.;    // less than 0: a retraction
    bool        travels = false; // false: an unretraction or a purge in place
    bool        priming = false; // between "; CP PRIMING START" and "; CP PRIMING END"
    // The temperature the tool is known to have reached: that of its last M109, or less after an M104 below it. -1: no
    // M104 / M109 has named it. Their T is read as the tool, so not for Bambu Lab printers (a hotend there).
    int         reached = -1;
};

inline bool tool_walk_word(const std::string &command, char letter, double &value)
{
    for (size_t i = 1; i < command.size(); ++ i)
        if (command[i] == letter && command[i - 1] == ' ') {
            const char *begin = command.c_str() + i + 1;
            char       *end   = nullptr;
            const double v    = std::strtod(begin, &end);
            if (end == begin)
                return false;
            value = v;
            return true;
        }
    return false;
}

// Extrusion distances must be relative (every preset here is).
inline std::vector<ToolWalkExtrusion> walk_tools(const std::string &gcode, size_t filaments)
{
    std::vector<ToolWalkExtrusion> out;
    ToolWalkExtrusion              now;
    std::map<int, int>             reached;
    std::istringstream             stream(gcode);
    auto tag = [](const std::string &line, const char *a, const char *b, std::string &value) {
        for (const std::string &prefix : { std::string(a), std::string(b) })
            if (line.rfind(prefix, 0) == 0) {
                value = line.substr(prefix.size());
                while (! value.empty() && (value.back() == ' ' || value.back() == '\r'))
                    value.pop_back();
                return true;
            }
        return false;
    };
    for (std::string line; std::getline(stream, line);) {
        ++ now.line;
        std::string value;
        if (tag(line, ";TYPE:", "; FEATURE: ", value)) {
            now.role = value;
            continue;
        }
        if (tag(line, ";Z:", "; Z_HEIGHT: ", value)) {
            now.layer_z = std::strtod(value.c_str(), nullptr);
            continue;
        }
        if (line.rfind("; CP PRIMING START", 0) == 0 || line.rfind("; CP PRIMING END", 0) == 0)
            now.priming = line.find("START") != std::string::npos;
        const std::string command = line.substr(0, line.find(';'));
        if (command.size() > 1 && command[0] == 'T' && command[1] >= '0' && command[1] <= '9') {
            const int tool = std::atoi(command.c_str() + 1);
            if (tool < int(filaments))
                now.tool = tool;
        } else if (command.rfind("M104 ", 0) == 0 || command.rfind("M109 ", 0) == 0) {
            double     temperature = 0., tool = now.tool;
            const bool set = tool_walk_word(command, 'S', temperature) || tool_walk_word(command, 'R', temperature);
            tool_walk_word(command, 'T', tool);
            if (set) {
                const auto   it     = reached.find(int(tool));
                // A start G-code's macro heated the tool that printed first: an M104 for the next layer keeps it hot.
                const bool   macro  = ! out.empty() && out.front().tool == int(tool) && now.tool == int(tool);
                const int    before = it != reached.end() ? it->second : macro ? int(temperature) : 0;
                reached[int(tool)]  = command[3] == '9' ? int(temperature) : std::min(before, int(temperature));
            }
        } else if (command.rfind("G1 ", 0) == 0 || command.rfind("G0 ", 0) == 0 || command.rfind("G2 ", 0) == 0 ||
                   command.rfind("G3 ", 0) == 0) {
            const bool has_x = tool_walk_word(command, 'X', now.x);
            const bool has_y = tool_walk_word(command, 'Y', now.y);
            tool_walk_word(command, 'Z', now.z);
            now.e = 0.;
            if (tool_walk_word(command, 'E', now.e) && now.e != 0.) {
                const auto it = reached.find(now.tool);
                now.reached   = it == reached.end() ? -1 : it->second;
                now.travels   = has_x || has_y;
                out.push_back(now);
            }
        }
    }
    return out;
}

// The extrusions made with another tool than expected(extrusion) names; -1 there means "any". One line of text for each
// role and tool, so a failing test says what went wrong and where it starts.
inline std::string wrong_tool_report(const std::vector<ToolWalkExtrusion> &walk, const std::function<int(const ToolWalkExtrusion &)> &expected)
{
    std::ostringstream report;
    std::string        last;
    for (const ToolWalkExtrusion &e : walk) {
        const int want = expected(e);
        // An unretraction still carries the role of what was printed before the tool change.
        if (want < 0 || want == e.tool || ! e.travels || e.e < 0.)
            continue;
        const std::string what = e.role + " with T" + std::to_string(e.tool) + " instead of T" + std::to_string(want);
        if (what != last)
            report << what << " from line " << e.line << ", Z " << e.layer_z << "\n";
        last = what;
    }
    return report.str();
}

// The extrusions and retractions of a tool that has not been waited for at needed(extrusion) degrees. Allowed: the first
// tool of the file while no line has named its temperature, because some start G-codes heat it in a macro (PRINT_START
// TOOL_TEMP=...).
inline std::string cold_tool_report(const std::vector<ToolWalkExtrusion> &walk, const std::function<int(const ToolWalkExtrusion &)> &needed)
{
    std::ostringstream report;
    std::string        last;
    int                first_tool = -1;
    for (const ToolWalkExtrusion &e : walk) {
        if (first_tool < 0)
            first_tool = e.tool;
        if (e.tool < 0 || e.reached >= needed(e) || (e.reached < 0 && e.tool == first_tool))
            continue;
        const std::string what = "T" + std::to_string(e.tool) + " reached " + (e.reached < 0 ? std::string("nothing") : std::to_string(e.reached)) +
                                 " of " + std::to_string(needed(e)) + (e.priming ? " while priming" : "");
        if (what != last)
            report << what << " at line " << e.line << ", Z " << e.layer_z << "\n";
        last = what;
    }
    return report.str();
}

}} // namespace Slic3r::Test
