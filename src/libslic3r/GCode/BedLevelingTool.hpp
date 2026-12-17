#pragma once

// EdgeSlicer Bed leveling tool (printer setting bed_leveling_tool): helpers for a printer whose start G-code was
// customised before the bed_leveling_extruder placeholder existed (PR #1273). The slicer warns when the setting
// picks a tool the start G-code never reads, and Printer settings can rewrite the leveling blocks of a custom
// start G-code from its system parent.

#include <optional>
#include <string>

namespace Slic3r {
namespace BedLevelingTool {

// The start G-code reads the leveling tool (the bed_leveling_extruder placeholder).
bool start_gcode_uses_placeholder(const std::string &start_gcode);

// The setting picks a tool (not Auto) but the start G-code never reads it, so leveling stays on the first tool.
bool setting_ignored(int bed_leveling_tool, const std::string &start_gcode);

// Rewrites, in a start G-code written before #1273 (a Snapmaker U1 one or a user copy of it), only the lines #1273
// changed: the rough-home tool and heat, the deep-clean and fine-home temperatures, and the switch back to the first
// tool before the purge line. Every other line is kept. Each old line group has to be found exactly once in
// start_gcode, and each new one exactly once in parent_start_gcode (the system preset it inherits, which already
// uses the placeholder); otherwise nothing is rewritten (nullopt) and the caller can only offer the parent's text.
std::optional<std::string> update_start_gcode_blocks(const std::string &start_gcode, const std::string &parent_start_gcode);

} // namespace BedLevelingTool
} // namespace Slic3r
