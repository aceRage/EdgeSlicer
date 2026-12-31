#ifndef slic3r_GUI_ExtruderSync_hpp_
#define slic3r_GUI_ExtruderSync_hpp_

// Adapted port of OrcaSlicer PR #18427: copy differing extruder / nozzle-variant
// settings. The planner has no wx dependency so the column rules can be tested.

#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"

namespace Slic3r {

class DynamicPrintConfig;

namespace GUI {

enum class ExtruderSyncScope {
    None,
    PrinterExtruder, // printer Extruder N page: copy to the other tools
    FilamentFlow,    // filament Standard / High flow slots of the selected preset
    ProcessFlow,     // unsplit process flow-mode slots
    ProcessNozzle,   // process split per nozzle, selected flow mode
    ProcessSize      // process split per nozzle size, selected flow mode
};

struct ExtruderSyncColumn {
    int         id { 0 };
    std::string title;
};

struct ExtruderSyncRow {
    std::string              key;
    int                      source_index { -1 };
    std::vector<int>         target_indexes; // parallel to plan.columns; -1 = no copy
    std::vector<std::string> values;         // serialized value of each column
    bool                     modified { false };
    bool                     initially_ticked { false };
};

struct ExtruderSyncPlan {
    ExtruderSyncScope              scope { ExtruderSyncScope::None };
    int                            source_column { 0 };
    std::vector<ExtruderSyncColumn> columns;
    std::vector<ExtruderSyncRow>    rows;
};

struct ExtruderSyncRequest {
    Preset::Type                    type { Preset::TYPE_INVALID };
    const DynamicPrintConfig *      edited { nullptr };
    const DynamicPrintConfig *      saved { nullptr };
    const DynamicPrintConfig *      printer { nullptr }; // volume types and drives
    std::vector<std::string>        keys;
    std::set<std::string>           open_page_keys;
    int                             source_extruder { 0 };
    std::string                     source_flow_mode { FLOW_MODE_STANDARD };
    size_t                          source_nozzle { 0 };
    double                          source_size { 0. };
    bool                            process_split_nozzle { false };
    bool                            process_split_size { false };
    std::vector<double>             sizes;
    std::vector<std::string>        flow_modes;
};

// Hardware keys never appear in a plan, even when their values differ.
bool is_extruder_sync_hardware_key(const std::string &key);

ExtruderSyncPlan plan_extruder_sync(const ExtruderSyncRequest &request);

// (key, target slot) pairs that start ticked.
std::vector<std::pair<std::string, int>> initially_ticked_selection(const ExtruderSyncPlan &plan);

// Write the selected target slots from the source slot. Returns true when a value changed.
bool apply_extruder_sync(DynamicPrintConfig &config, const ExtruderSyncPlan &plan,
                         const std::vector<std::pair<std::string, int>> &selection);

} // namespace GUI
} // namespace Slic3r

#endif
