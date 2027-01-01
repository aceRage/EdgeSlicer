#ifndef slic3r_FirstLayerTest_hpp_
#define slic3r_FirstLayerTest_hpp_

#include "ExPolygon.hpp"
#include "Point.hpp"
#include "PrintConfig.hpp"
#include "TriangleMesh.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace Slic3r {

class Model;
class ModelObject;
struct Calib_Params;

// Edge: Calibration > First layer. A grid of one-layer squares: each row has its own Z offset, each column its own bottom
// surface flow. The numbers of one test, shared by the dialog, the plate, the G-code export and "Save result".

// How far the test may go. The slicer cannot measure the gap between nozzle and plate, so the limit is on how far below
// today's height a square is commanded, and on the commanded Z itself.
struct FirstLayerTestLimits
{
    // The rule that sets dz_min.
    enum class Rule { LayerShare, Depth, CommandedZ, OverFill };

    double dz_min = 0.; // mm, the most negative Z offset of a square; above 0 when the presets already print very low
    double dz_max = 0.; // mm
    Rule   rule   = Rule::LayerShare;

    // Nothing can be tested: the lowest offset allowed is above the highest.
    bool   impossible() const;
    bool   allows(double dz) const;
    // The two ends in whole hundredths of a millimeter (what the test and its labels use), inside the limits.
    double lowest() const;
    double highest() const;
};

inline constexpr double first_layer_test_max_drop_share = 0.40; // of the first layer height
inline constexpr double first_layer_test_max_drop       = 0.10; // mm
inline constexpr double first_layer_test_min_z          = 0.08; // mm, commanded, offsets included
inline constexpr double first_layer_test_max_over_fill  = 1.50; // flow x height / (height + dz)
inline constexpr double first_layer_test_max_rise_share = 0.50;
inline constexpr double first_layer_test_max_rise       = 0.15; // mm
inline constexpr double first_layer_test_min_flow       = 0.80;
inline constexpr double first_layer_test_max_flow       = 1.25;
inline constexpr int    first_layer_test_max_count      = 7;    // rows, and columns

// layer_height: the first layer's. z_sum: the printer's Z offset plus the filament's. flow_max: the highest flow of the test.
FirstLayerTestLimits first_layer_test_limits(double layer_height, double z_sum, double flow_max);

// The Z the nozzle travels at between two squares (offsets included).
double first_layer_test_safe_z(double layer_height, double z_sum, double highest_dz, double z_hop);

// What the test takes from the presets.
struct FirstLayerTestSetup
{
    double layer_height      = 0.2; // initial_layer_print_height
    double nozzle_diameter   = 0.4;
    double z_offset          = 0.;  // the printer's
    double filament_z_offset = 0.;
    double flow              = 1.;  // bottom_solid_infill_flow_ratio

    double z_sum() const { return z_offset + filament_z_offset; }
};

// From the presets' configs. The first nozzle's diameter (the nozzles of one machine print the test alike).
FirstLayerTestSetup first_layer_test_setup(const ConfigBase &printer, const ConfigBase &process, const ConfigBase &filament);
// The part of the bed every nozzle of the printer reaches: which one prints a filament is decided at slicing.
Pointfs             first_layer_test_printable(const ConfigBase &printer);
// Whether a start G-code moves the printer's Z zero (G29.1 Z, SET_GCODE_OFFSET Z) by something else than 0. A text search.
bool                start_gcode_moves_z(const std::string &start_gcode);

// From, to and step, as typed.
struct FirstLayerTestRange
{
    double from = 0., to = 0., step = 0.;
};

struct FirstLayerTest
{
    double              layer_height    = 0.;
    double              nozzle_diameter = 0.4;
    std::vector<double> z_offsets; // one per row, mm, highest first (the order they print in)
    std::vector<double> flows;     // one per column, lowest first
    InfillPattern       pattern  = ipMonotonic;
    int                 filament = 1; // 1-based

    bool valid() const { return layer_height > 0. && !z_offsets.empty() && !flows.empty(); }
    int  rows() const { return int(z_offsets.size()); }
    int  columns() const { return int(flows.size()); }
};

// The values of a range in whole hundredths, lowest first. Empty when the range is not a range, or has more values than the
// test has rows.
std::vector<double> first_layer_test_values(const FirstLayerTestRange &range);

// What the dialog opens with: Z -0.04 to +0.04 by 0.02 and the current flow +-0.10 by 0.05, inside the limits.
FirstLayerTestRange first_layer_test_default_flows(const FirstLayerTestSetup &setup);
FirstLayerTestRange first_layer_test_default_z_offsets(const FirstLayerTestSetup &setup, double flow_max);

// Invalid (valid() is false) when a value is past the limits.
FirstLayerTest plan_first_layer_test(const FirstLayerTestSetup &setup, const FirstLayerTestRange &z_offsets,
                                     const FirstLayerTestRange &flows, InfillPattern pattern, int filament);

// What the dialog says it takes, without the heating and the printer's start G-code. Rough: the slicer has the real figures.
struct FirstLayerTestEstimate
{
    double minutes = 0.;
    double grams   = 0.;
};

// Where everything goes on the bed. The row of the highest squares is at the back, the lowest flow is on the left; the flow
// strip lies behind the grid and the Z strip left of it.
struct FirstLayerTestLayout
{
    double square     = 0.; // mm, side; 0: the grid does not fit
    double strip_x    = 0.; // width of the Z strip
    double strip_y    = 0.; // depth of the flow strip
    Vec2d  size       = Vec2d::Zero();
    Vec2d  origin     = Vec2d::Zero(); // front left corner on the bed

    bool  fits() const { return square > 0.; }
    Vec2d square_corner(int row, int column, int rows) const;
};

inline constexpr double first_layer_test_gap        = 3.;  // mm, between squares and between a strip and the grid
inline constexpr double first_layer_test_min_square = 12.; // mm

// printable: the part of the bed the filament's nozzle reaches, in mm.
FirstLayerTestLayout first_layer_test_layout(const FirstLayerTest &test, const Pointfs &printable);

FirstLayerTestEstimate first_layer_test_estimate(const FirstLayerTest &test, const FirstLayerTestLayout &layout, double line_width,
                                                 double fill_speed, double acceleration, double density);

// "FL_r00_c00": the row counts from the highest offset, the column from the lowest flow.
std::string         first_layer_test_square_name(int row, int column);
// {-1, -1} for any other name.
std::pair<int, int> first_layer_test_square_from_name(const std::string &name);
inline constexpr const char *first_layer_test_flow_strip_name = "FL_flow";
inline constexpr const char *first_layer_test_z_strip_name    = "FL_z_offset";

// "95" and "-4", "0", "+2".
std::string first_layer_test_flow_label(double flow);
std::string first_layer_test_z_label(double dz);

// The outline of a square, front left corner at 0, 0: row + 1 notches on the left edge, column + 1 on the front edge, the
// back right corner cut off. So a square can be named after it is peeled off.
ExPolygon    first_layer_test_square_outline(const FirstLayerTest &test, const FirstLayerTestLayout &layout, int row, int column);
TriangleMesh make_first_layer_test_square(const FirstLayerTest &test, const FirstLayerTestLayout &layout, int row, int column);
TriangleMesh make_first_layer_test_flow_strip(const FirstLayerTest &test, const FirstLayerTestLayout &layout);
TriangleMesh make_first_layer_test_z_strip(const FirstLayerTest &test, const FirstLayerTestLayout &layout);

// Adds the objects in the order they print: the strips, then the rows from the highest to the lowest.
void make_first_layer_test(Model &model, const FirstLayerTest &test, const FirstLayerTestLayout &layout);
// The process settings the test needs, set on the edited process (they are not object settings).
void apply_first_layer_test_process(DynamicPrintConfig &process);
// The print's calibration parameters: the export reads each square's offset from them.
Calib_Params first_layer_test_calib_params(const FirstLayerTest &test);

// ---- save result ----

// One test, as it was when it was made. The values are saved from these, not from the presets as they are later.
struct FirstLayerTestRecord
{
    std::int64_t        time = 0;
    std::string         printer_preset, process_preset, filament_preset;
    FirstLayerTestSetup setup;
    std::vector<double> z_offsets, flows;
    std::string         pattern; // serialized
    std::string         plate;   // serialized curr_bed_type
};

// The value to save: the base plus the square's offset.
double first_layer_test_saved_z(double base, double dz);

inline constexpr size_t FIRST_LAYER_TEST_RECORDS = 20;
std::string                       first_layer_test_records_file();
std::vector<FirstLayerTestRecord> parse_first_layer_test_records(const std::string &text);
std::string                       serialize_first_layer_test_records(const std::vector<FirstLayerTestRecord> &records);
std::vector<FirstLayerTestRecord> load_first_layer_test_records(const std::string &file);
// Newest first, FIRST_LAYER_TEST_RECORDS of them.
bool                              add_first_layer_test_record(const std::string &file, const FirstLayerTestRecord &record);

} // namespace Slic3r

#endif // slic3r_FirstLayerTest_hpp_
