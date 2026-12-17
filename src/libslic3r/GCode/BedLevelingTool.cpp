#include "BedLevelingTool.hpp"

#include <utility>
#include <vector>

namespace Slic3r {
namespace BedLevelingTool {

namespace {

size_t count_of(const std::string &text, const std::string &what)
{
    size_t n = 0;
    for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size()))
        ++n;
    return n;
}

// The line groups #1273 changed in the Snapmaker U1 start G-code: before, after.
const std::vector<std::pair<std::string, std::string>> &block_edits()
{
    static const std::vector<std::pair<std::string, std::string>> edits = {
        // Rough home picks the leveling tool.
        { ";===== \xE7\xB2\x97\xE5\x9B\x9E\xE9\x9B\xB6 =================\nT{initial_extruder}\n",
          ";===== \xE7\xB2\x97\xE5\x9B\x9E\xE9\x9B\xB6 =================\nT{bed_leveling_extruder}\n" },
        // ... and heats it for the clean with discard.
        { "M109 T{initial_extruder} S{nozzle_temperature[initial_extruder] - 90}\nROUGHLY_CLEAN_NOZZLE_WITH_DISCARD",
          "M109 T{bed_leveling_extruder} S{bed_leveling_nozzle_temperature - 90}\nROUGHLY_CLEAN_NOZZLE_WITH_DISCARD" },
        // Deep clean.
        { "M109 S{nozzle_temperature[initial_extruder] - 50}\nROUGHLY_CLEAN_NOZZLE\n",
          "M109 S{bed_leveling_nozzle_temperature - 50}\nROUGHLY_CLEAN_NOZZLE\n" },
        { "M104 S{nozzle_temperature[initial_extruder] - 90}\nG0 Z5 F10000",
          "M104 S{bed_leveling_nozzle_temperature - 90}\nG0 Z5 F10000" },
        // Fine home (G28 Z) and the bed mesh follow at this temperature.
        { "M106 S255\nM109 S{nozzle_temperature[initial_extruder] - 90}\nM190 ",
          "M106 S255\nM109 S{bed_leveling_nozzle_temperature - 90}\nM190 " },
        // Back to the first tool before the purge line (nothing with Auto).
        { ";===== \xE7\x94\xBB\xE8\xB5\xB7\xE5\xA7\x8B\xE7\xBA\xBF =================",
          "{if bed_leveling_extruder != initial_extruder};===== bed leveling tool -> first print tool =================\n"
          "M104 T{initial_extruder} S{nozzle_temperature_initial_layer[initial_extruder]}\n"
          "T{initial_extruder}\n"
          "M104 T{bed_leveling_extruder} S0\n"
          "M109 T{initial_extruder} S{nozzle_temperature_initial_layer[initial_extruder]}\n"
          "\n"
          "{endif};===== \xE7\x94\xBB\xE8\xB5\xB7\xE5\xA7\x8B\xE7\xBA\xBF =================" },
    };
    return edits;
}

} // namespace

bool start_gcode_uses_placeholder(const std::string &start_gcode)
{
    return start_gcode.find("bed_leveling_extruder") != std::string::npos;
}

bool setting_ignored(int bed_leveling_tool, const std::string &start_gcode)
{
    return bed_leveling_tool != 0 && !start_gcode_uses_placeholder(start_gcode);
}

std::optional<std::string> update_start_gcode_blocks(const std::string &start_gcode, const std::string &parent_start_gcode)
{
    if (start_gcode_uses_placeholder(start_gcode) || !start_gcode_uses_placeholder(parent_start_gcode))
        return std::nullopt;
    std::string out = start_gcode;
    for (const auto &[before, after] : block_edits()) {
        if (count_of(out, before) != 1 || count_of(parent_start_gcode, after) != 1)
            return std::nullopt;
        out.replace(out.find(before), before.size(), after);
    }
    return out;
}

} // namespace BedLevelingTool
} // namespace Slic3r
