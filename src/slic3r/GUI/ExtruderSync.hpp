#ifndef slic3r_GUI_ExtruderSync_hpp_
#define slic3r_GUI_ExtruderSync_hpp_

// Copies an extruder's settings to the printer's other extruders, from its page in the printer settings (the Extruder page
// part of OrcaSlicer #18427). No wx here, so the rules can be tested.

#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;

namespace GUI {

// A setting whose value differs on another extruder.
struct ExtruderSyncRow
{
    std::string      key;
    int              from{ -1 };        // the source extruder's position in the setting's values
    std::vector<int> to;                // per extruder: the position to write, -1 = nothing to copy there
    bool             modified{ false }; // the source value has an unsaved change
};

struct ExtruderSyncPlan
{
    std::vector<ExtruderSyncRow> rows; // in the order of the keys
    // A value differs but is not offered: the two extruders have another drive or nozzle flow type.
    bool                         withheld{ false };
};

// `keys`: the settings of the extruder page. `variant_sources`: printer_extruder_variant_sources(), the values the extruder
// pages edit. `flow_types`: the project's NozzleVolumeType per extruder.
ExtruderSyncPlan plan_extruder_sync(const DynamicPrintConfig &edited, const DynamicPrintConfig &saved,
                                    const std::vector<size_t> &variant_sources, const std::vector<int> &flow_types,
                                    size_t source_extruder, const std::vector<std::string> &keys);

struct ExtruderSyncCopy
{
    std::string key;
    int         from{ -1 };
    int         to{ -1 };
};

void apply_extruder_sync(DynamicPrintConfig &config, const std::vector<ExtruderSyncCopy> &copies);

} // namespace GUI
} // namespace Slic3r

#endif
