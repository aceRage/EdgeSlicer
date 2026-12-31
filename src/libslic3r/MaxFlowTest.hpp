#ifndef slic3r_MaxFlowTest_hpp_
#define slic3r_MaxFlowTest_hpp_

#include "AdaptiveFlowTable.hpp"
#include "PrintConfig.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace Slic3r {

// Edge: Calibration > Max flowrate. A one-wall tower in spiral mode whose flow rises with the height: `start` at the bed,
// `step` mm3/s more per mm. The numbers of one test, shared by the dialog, the G-code and the "Save result" step, so all
// three name the same flow.
struct MaxFlowTest
{
    double nozzle_diameter = 0.4;
    double layer_height    = 0.32;
    double line_width      = 0.7;
    double mm3_per_mm      = 0.;  // the wall's cross-section with the flow ratios, what turns a flow into a speed
    double start = 0., end = 0., step = 0.; // as asked for, mm3/s (step: per mm of height)
    double reachable       = 0.;  // the most this printer reaches with this wall, mm3/s; 0 = not known
    double height          = 0.;  // mm, of the tower
    bool   capped          = false; // the tower ends where the printer reaches its limit, before `end`

    // The outer wall speed the G-code sets at a height: whole mm/s (GCode::process_layer).
    double speed_at(double z) const;
    double flow_at(double z) const { return speed_at(z) * mm3_per_mm; }
    // Of the last full layer: spiral mode fades the flow of the very last one out (spiral_finishing_flow_ratio).
    double top_flow() const { return flow_at(std::max(0., height - layer_height)); }
    bool   valid() const { return mm3_per_mm > 0. && start > 0. && step > 0. && height > 0.; }
};

// What the printer allows the test's wall: the slowest of the axes' top speed, the speed half of a straight is printed at
// with the process's outer wall acceleration, and the extruder motor's top speed. 0 = no such limit known.
struct MaxFlowTestLimits
{
    double speed          = 0.; // mm/s
    double acceleration   = 0.; // mm/s2
    double extruder_speed = 0.; // mm of filament per second
    double filament_area  = 0.; // mm2
};
MaxFlowTestLimits max_flow_test_limits(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament, FilamentVolumeType type);
// The speed (mm/s) the wall reaches on straights of straight_length mm, 0 = not known.
double max_flow_test_speed(const MaxFlowTestLimits &limits, double straight_length, double mm3_per_mm);

// Today's height, and the range the dialog offers: from the printer's smallest layer height up to it.
double max_flow_test_default_layer_height(double nozzle_diameter);
double max_flow_test_min_layer_height(const ConfigBase &printer, double nozzle_diameter);
// 1.75 x nozzle at every layer height: rows measured at different heights stay comparable, and a wide wall is what lets a
// thin layer reach a high flow before the printer's top speed.
double max_flow_test_line_width(double nozzle_diameter);

// The width of the outer wall this process prints with a nozzle, mm: what the table's speeds are shown for.
double process_outer_wall_line_width(const ConfigBase &process, double nozzle_diameter);

// Shipped model (resources/calib/volumetric_speed): its width, its straights (along the width) and its height, mm.
constexpr double MAX_FLOW_TEST_MODEL_WIDTH = 180.;
constexpr double MAX_FLOW_TEST_STRAIGHT = 140.;
constexpr double MAX_FLOW_TEST_MODEL_HEIGHT = 280.;

// layer_height 0 = the default.
MaxFlowTest plan_max_flow_test(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament, FilamentVolumeType type,
                               double start, double end, double step, double layer_height = 0.);

// The settings the test needs. `object` receives the object's own settings.
void apply_max_flow_test_config(const MaxFlowTest &test, DynamicPrintConfig &process, DynamicPrintConfig &filament, DynamicPrintConfig &printer,
                                DynamicPrintConfig &object, FilamentVolumeType type);

// ---- The result ------------------------------------------------------------------------------------------------------

// 10 %: the first bad millimetre is easy to miss (it is `step` mm3/s wide), and spools, temperature and long prints vary.
constexpr double MAX_FLOW_DEFAULT_MARGIN = 10.; // percent

struct MaxFlowResult
{
    bool   valid    = false;
    bool   at_least = false; // the wall was good to the top: the filament may take more
    double failed_flow = 0.; // mm3/s where the wall starts to fail, or at the top of a good one
    double saved_flow  = 0.; // mm3/s with the margin off; a wall that never failed needs none
};
// failure_height: mm from the bed. good_to_top: it never failed.
MaxFlowResult max_flow_result(const MaxFlowTest &test, double failure_height, bool good_to_top, double margin_percent);

// The flow of the filament's row at this layer height, 0 = none. Only a table of its own counts.
double filament_flow_row(const ConfigBase &filament, FilamentVolumeType type, double layer_height);
// The filament's max volumetric speed for the flow type.
double filament_max_flow(const ConfigBase &filament, FilamentVolumeType type);
// Writes the row (set_adaptive_flow_row) for the flow type, adding the High Flow values to a filament that has none. A
// filament that was following Bambu's formula starts from the formula's rows, so other layer heights keep their limit.
// set_max: also make it the max volumetric speed.
bool save_filament_flow_row(DynamicPrintConfig &filament, FilamentVolumeType type, double layer_height, double flow, bool set_max,
                            double nozzle_diameter, double line_width);

// ---- The tests that were made ------------------------------------------------------------------------------------------

// Kept in the data folder, so a result can be saved after the print, also after a restart.
struct MaxFlowTestRecord
{
    MaxFlowTest        test;
    std::int64_t       time = 0; // UTC seconds
    std::string        filament_preset;
    std::string        printer_preset;
    FilamentVolumeType flow_type = fvtStandard;
};
constexpr size_t MAX_FLOW_TEST_RECORDS = 20;
std::string                    max_flow_test_records_file(); // <data dir>/max_flow_tests.json
// Newest first. Unreadable entries are left out.
std::vector<MaxFlowTestRecord> parse_max_flow_test_records(const std::string &json);
std::string                    serialize_max_flow_test_records(const std::vector<MaxFlowTestRecord> &records);
std::vector<MaxFlowTestRecord> load_max_flow_test_records(const std::string &file);
bool                           add_max_flow_test_record(const std::string &file, const MaxFlowTestRecord &record);

} // namespace Slic3r

#endif // slic3r_MaxFlowTest_hpp_
