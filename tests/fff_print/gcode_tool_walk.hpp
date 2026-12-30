#pragma once

#include <cstdlib>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

// Walks a finished G-code file as the printer does and lists every extrusion with the tool that makes it, so a test can
// compare that tool with the filament the feature was given. Reads both the ";TYPE:" / ";Z:" and the "; FEATURE: " /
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

// Only moves in the plane that push filament are listed. Extrusion distances must be relative (every preset here is).
inline std::vector<ToolWalkExtrusion> walk_tools(const std::string &gcode, size_t filaments)
{
    std::vector<ToolWalkExtrusion> out;
    ToolWalkExtrusion              now;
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
        const std::string command = line.substr(0, line.find(';'));
        if (command.size() > 1 && command[0] == 'T' && command[1] >= '0' && command[1] <= '9') {
            const int tool = std::atoi(command.c_str() + 1);
            if (tool < int(filaments))
                now.tool = tool;
        } else if (command.rfind("G1 ", 0) == 0 || command.rfind("G0 ", 0) == 0 || command.rfind("G2 ", 0) == 0 ||
                   command.rfind("G3 ", 0) == 0) {
            const bool has_x = tool_walk_word(command, 'X', now.x);
            const bool has_y = tool_walk_word(command, 'Y', now.y);
            tool_walk_word(command, 'Z', now.z);
            double e = 0.;
            if ((has_x || has_y) && tool_walk_word(command, 'E', e) && e > 0.)
                out.push_back(now);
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
        if (want < 0 || want == e.tool)
            continue;
        const std::string what = e.role + " with T" + std::to_string(e.tool) + " instead of T" + std::to_string(want);
        if (what != last)
            report << what << " from line " << e.line << ", Z " << e.layer_z << "\n";
        last = what;
    }
    return report.str();
}

}} // namespace Slic3r::Test
