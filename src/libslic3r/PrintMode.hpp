#pragma once

// EdgeSlicer, print modes of a printer with two nozzles on one X axis (Sovol M1D): Multi (every filament, the normal
// print), Single (one tool prints everything), Copy and Mirror (the left nozzle prints with filament 1 and the firmware
// makes the right nozzle print a copy, mirrored for Mirror). Only a printer with print_mode_support uses them; on
// every other printer the mode resolves to Multi and nothing here changes the slice.

#include <string>

#include "PrintConfig.hpp"

namespace Slic3r {

class ConfigBase;
class DynamicPrintConfig;

struct PrintModeState
{
    PrintModeType mode     = pmMulti;
    // 0-based tool: Single, the tool that prints; Copy and Mirror, the right-nozzle slot heated for the copy (1 and up).
    int           tool     = 0;
    // 0-based filament every object, part, paint, support and feature prints with; -1 in Multi (nothing forced).
    int           filament = -1;

    bool forced() const { return filament >= 0; }
    bool copy_or_mirror() const { return mode == pmCopy || mode == pmMirror; }
    bool operator==(const PrintModeState &rhs) const { return mode == rhs.mode && tool == rhs.tool && filament == rhs.filament; }
    bool operator!=(const PrintModeState &rhs) const { return !(*this == rhs); }
};

// The effective mode of a full print config: Multi unless print_mode_support is on. Single clamps print_mode_tool to
// the nozzle count; Copy and Mirror print with filament 1 and heat slot max(1, print_mode_tool).
PrintModeState resolve_print_mode(const ConfigBase &config);

// The word the G-code uses for a mode: MULTI, SINGLE, COPY, MIRROR.
const char *print_mode_gcode_name(PrintModeType mode);

// The bed area Copy / Mirror keep free (print_mode_copy_exclude_area / print_mode_mirror_exclude_area), nullptr in the
// other modes or when the printer gives none (fewer than 4 points). The plate (CLI arrange, GUI) uses it as bed_exclude_area.
const ConfigOptionPoints *print_mode_exclude_area(const PrintModeState &state, const ConfigBase &config);

// Whether the bed's excluded area differs from the one a project of the same bed size was made with, so that its objects
// have to move off it (command line). The area Copy / Mirror keep free never moves a project: its objects stay where they
// were put, and one that stands in it is refused.
bool bed_exclude_area_moves_project(const ConfigBase &config, const Pointfs &project_exclude_area);

// The slicing copy of the config in a forced mode: no prime tower, and in Copy / Mirror the mode's exclusion area as
// bed_exclude_area (so the bed checks and the exported config see the area the copy needs). No-op in Multi.
void apply_print_mode_to_config(const PrintModeState &state, DynamicPrintConfig &config);

// Copy / Mirror part fan: the right nozzle's fan follows every M106. For a line "M106 S<x>..." returns
// "SET_FAN_SPEED FAN=<fan_name> SPEED=<x/255>\n" (two decimals, trailing zeros dropped: 127 -> 0.5, 255 -> 1, 0 -> 0),
// otherwise an empty string. The line is given without its newline.
std::string print_mode_fan_repeat_line(const std::string &line, const std::string &fan_name);

// The fan name the Copy / Mirror repeat uses: tool_part_fan_name of the state's tool on Klipper, otherwise empty.
std::string print_mode_repeat_fan_name(const PrintModeState &state, const ConfigBase &config);

// The 1-based filament every config built on this thread collapses to while a PrintModeForcedFilamentScope is alive,
// 0 when nothing is forced. Print::apply() holds the scope while it builds object and region configs.
int print_mode_forced_filament();

class PrintModeForcedFilamentScope
{
public:
    explicit PrintModeForcedFilamentScope(int filament_1based);
    ~PrintModeForcedFilamentScope();
    PrintModeForcedFilamentScope(const PrintModeForcedFilamentScope &) = delete;
    PrintModeForcedFilamentScope &operator=(const PrintModeForcedFilamentScope &) = delete;

private:
    int m_previous;
};

// Every feature filament of a region / object config to the forced filament (no-op when nothing is forced).
void force_print_mode_filaments(PrintRegionConfig &config);
void force_print_mode_filaments(PrintObjectConfig &config);

} // namespace Slic3r
