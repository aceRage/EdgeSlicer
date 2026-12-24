#ifndef slic3r_AdaptiveFlowTable_hpp_
#define slic3r_AdaptiveFlowTable_hpp_

#include <cstddef>
#include <string>
#include <vector>

namespace Slic3r {

class DynamicPrintConfig;

// Edge: the user's table of adaptive volumetric speed (filament_adaptive_flow_table): the most a filament flows (mm3/s)
// at a layer height (mm). Stored per flow variant as "0.08=4.5 0.12=6 0.2=9". Empty text is no table; so is any text that
// is not exactly such rows (a repeated height, a value of 0 or less, anything else).
struct AdaptiveFlowTable
{
    struct Row
    {
        double layer_height;
        double max_flow;
        bool   operator==(const Row &rhs) const { return layer_height == rhs.layer_height && max_flow == rhs.max_flow; }
    };
    // Ascending layer heights, no two the same.
    std::vector<Row> rows;

    static constexpr double MAX_LAYER_HEIGHT = 10.;
    static constexpr double MAX_FLOW         = 1000.;

    bool empty() const { return rows.empty(); }
    // Linear between the two rows around layer_height, the nearest row outside them. 0 without rows.
    double max_flow_at(double layer_height) const;
    // The row of this layer height, or -1.
    int find(double layer_height) const;
    // Sets the flow at layer_height: replaces that height's row or adds one in its place. False, and no change, for values
    // that cannot be a row.
    bool set_row(double layer_height, double max_flow);

    std::string              serialize() const;
    static AdaptiveFlowTable parse(const std::string &text);
};

// The cross-section (mm2, so mm3 per mm) of a line: what turns a flow into a speed.
double extrusion_line_area(double line_width, double layer_height);

// The rows shown for a filament without a table, the same limit it is sliced with: the values of its formula
// (volumetric_speed_coefficients) at that line width and at the usual layer heights of the nozzle, else one row with its
// max volumetric speed, which holds at every layer height.
AdaptiveFlowTable default_adaptive_flow_rows(const std::string &coefficients, double max_volumetric_speed, double layer_height,
                                             double line_width, double nozzle_diameter);

// The entry point for a flow calibration: writes "at layer_height this filament flows max_flow mm3/s" into the filament's
// table for one flow variant (the index of filament_flow_support) and turns adaptive volumetric speed on for it. Other rows
// stay; a table started this way holds the new row only. False, and no change, for values that cannot be a row.
bool set_adaptive_flow_row(DynamicPrintConfig &filament_config, size_t variant_index, double layer_height, double max_flow);

// Reads the layer height tag of the G-code (";HEIGHT:0.2", "; LAYER_HEIGHT: 0.2"). False for any other line.
bool read_layer_height_tag(const std::string &line, float &layer_height);

} // namespace Slic3r

#endif // slic3r_AdaptiveFlowTable_hpp_
