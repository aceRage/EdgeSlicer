#pragma once
#include <string>
#define calib_pressure_advance_dd

#include "GCode.hpp"
#include "GCodeWriter.hpp"
#include "PrintConfig.hpp"
#include "BoundingBox.hpp"
#include "TriangleMesh.hpp"

namespace Slic3r {

class GCode;
class Model;

enum class CalibMode : int {
    Calib_None = 0,
    Calib_PA_Line,
    Calib_PA_Pattern,
    Calib_PA_Tower,
    Calib_Flow_Rate,
    Calib_Temp_Tower,
    Calib_Vol_speed_Tower,
    Calib_VFA_Tower,
    Calib_Retraction_tower,
    Calib_Input_shaping_freq,
    Calib_Input_shaping_damp,
    Calib_Cornering,
    Calib_Ironing_Flow,
    // Combined temperature × retraction stringing grid. Appended after Calib_Cornering so
    // #819's ironing-flow mode (ironing flow takes the slot before it).
    Calib_Temp_Retract_Grid,
    // Edge: a Z offset per row and a bottom flow per column of one-layer squares (FirstLayerTest.hpp).
    Calib_First_Layer
};

enum class CalibState { Start = 0, Preset, Calibration, CoarseSave, FineCalibration, Save, Finish };

struct Calib_Params
{
    Calib_Params() : mode(CalibMode::Calib_None){};
    int extruder_id = 0;
    double    start = 0.0, end = 1.0, step = 0.1;
    bool      print_numbers = false;
    double freqStartX = 0.0, freqEndX = 1.0, freqStartY = 0.0, freqEndY = 1.0;
    int test_model = 0;
    std::string shaper_type;
    std::vector<double> accelerations;
    std::vector<double> speeds;
    // Orca #14759: resolved layer height for the VFA tower (0 = auto: nozzle_diameter / 2). Each speed block is a
    // fixed number of layers tall, so this also sets the physical block height / tower height.
    double vfa_layer_height = 0.0;
    // Orca #14759: scale the VFA model to the nozzle diameter and set the layer height to match. When false the
    // 0.4 mm / 0.2 mm reference model is printed as-is. (Edge: our temperature tower has no nozzle scaling.)
    bool nozzle_based_resize = true;

    // Calib_Temp_Retract_Grid: one retraction per column (object named SG_col_NN). Empty means
    // build the schedule from retract_start / retract_end / retract_step.
    std::vector<double> retract_lengths;
    double              retract_start = 0.2;
    double              retract_end   = 1.6;
    double              retract_step  = 0.2;
    // Temperature band height in mm. start / end / step are the temperature schedule.
    double band_height = 8.0;
    // 0 = derive from (start, end, step).
    int  band_count            = 0;
    bool wait_for_temperature  = true;  // M109 at each band change. Lance: default ON.
    bool print_labels          = false; // Raised value labels. PR A core support; dialog is PR B.
    // Concave fillet where each pillar meets its base plate (owner: the towers snapped at the joint).
    // Radius is clamped to stringing_grid_max_fillet_radius() so the foot stays on the plate.
    bool   fillet_base         = true;
    double fillet_radius       = 3.0;
    // Owner: keep the user's z-hop by default (no z-hop can itself reduce stringing, and a hop-free
    // nozzle knocks tall towers over more easily). True sets z_hop and filament_z_hop to 0 for the test.
    bool   disable_z_hop       = false;

    // Edge: the max flowrate test's layer height (0 = its default, 0.8 x nozzle).
    double max_flow_layer_height = 0.0;

    // Calib_First_Layer: the first layer height the test was planned for, and the Z offset of each row (FL_rNN_cNN).
    double              first_layer_test_height = 0.0;
    std::vector<double> first_layer_test_z_offsets;

    CalibMode mode { CalibMode::Calib_None }; // Review F8
};

// Geometry constants for the temperature × retraction stringing grid.
static constexpr double      stringing_grid_pillar_xy        = 4.0;
static constexpr double      stringing_grid_pillar_gap       = 20.0; // centre-to-centre of a pair, along Y
static constexpr double      stringing_grid_column_pitch     = 12.0;
static constexpr double      stringing_grid_base_x           = 10.0;
static constexpr double      stringing_grid_base_y           = 30.0;
static constexpr double      stringing_grid_base_height      = 1.0;
static constexpr double      stringing_grid_notch_depth      = 0.4;
static constexpr double      stringing_grid_label_height     = 0.6;  // emboss height above the host face (3 layers at 0.2)
static constexpr double      stringing_grid_label_embed      = 0.2;  // how far a label reaches into its host, so it fuses
static constexpr double      stringing_grid_label_glyph_height = 5.0; // 7-segment digit height
static constexpr double      stringing_grid_label_glyph_width  = 3.0; // 7-segment digit width
static constexpr double      stringing_grid_label_stroke     = 1.0;  // segment width: about two 0.45 mm lines
// Label tower (temperature per band, digits upright on its front face, y = 0).
static constexpr double      stringing_grid_label_tower_x    = 10.5;
static constexpr double      stringing_grid_label_tower_y    = 6.0;
static constexpr double      stringing_grid_bed_margin       = 15.0;
static constexpr double      stringing_grid_prime_tower_size = 35.0;
static constexpr const char *stringing_grid_column_prefix    = "SG_col_";
static constexpr const char *calib_first_layer_mode_name     = "first_layer_calib_mode";
static constexpr const char *stringing_grid_label_name       = "SG_label";

int                  stringing_grid_band_count(const Calib_Params &params);
std::vector<double>  stringing_grid_retract_schedule(const Calib_Params &params);
int                  stringing_grid_column_count(const Calib_Params &params);
int                  stringing_grid_max_columns(double bed_width);
bool                 stringing_grid_columns_fit(int columns, double bed_width);
double               stringing_grid_bed_width(const ConfigBase &printer_config);
bool                 stringing_grid_params_valid(const Calib_Params &params, double bed_width, std::string *error = nullptr);
std::string          stringing_grid_column_name(int column);
int                  stringing_grid_column_from_name(const std::string &name);
int                  temp_retract_band_index(const Calib_Params &params, double z);
// F11: band Z is measured from the object's first printed layer bottom (after raft).
// first_printed_layer_bottom is object.layers().front()->bottom_z() after slicing.
// Stringing-grid dialog defaults (Lance 2026-11-01): bands built outward from the filament's
// other-layers temperature within its range, at most 10 bands; 230/205 when the inputs are invalid.
// Also sets 8 mm bands, retraction 0.2-1.6 mm by 0.2, labels off, wait on.
// F14 (Lance): no band above min(range_high, printer_max_nozzle_temp, 350); printer max <= 0 means unknown.
// F17 (Lance): no band below range_low. When fewer than 2 bands fit, start = end = the clipped center
// (or the cap when the cap is below range_low) and the function returns true: the dialog shows a note asking
// for a temperature range, and stringing_grid_params_valid blocks OK until the range is valid.
// Returns false otherwise, including the 230/205 fallback for missing or invalid values.
bool                 stringing_grid_default_params(Calib_Params &params, double center, double range_low, double range_high,
                                                   double step = 5., double printer_max_nozzle_temp = 0.);
// Same, reading nozzle_temperature / nozzle_temperature_range_low / _high (first value) from a filament
// preset's config. The dialog passes the preset of filament slot 1, which the grid prints with.
bool                 stringing_grid_default_params_from_filament(Calib_Params &params, const ConfigBase &filament_config,
                                                                 double step = 5., double printer_max_nozzle_temp = 0.);
double               temp_retract_relative_z(double print_z, double first_printed_layer_bottom);
double               temp_for_z(const Calib_Params &params, double z);
double               retract_for_column(const Calib_Params &params, int column);
TriangleMesh         make_stringing_grid_column_mesh(const Calib_Params &params, int column);
TriangleMesh         make_stringing_grid_label_tower_mesh(const Calib_Params &params);
// The raised labels on their own, in the coordinates of their host mesh (column base / label tower).
// Column: retraction value on the base top between the two pillars. Band: that band's temperature,
// upright on the label tower's front face (y = 0), centred in the band.
TriangleMesh         make_stringing_grid_column_label_mesh(const Calib_Params &params, int column);
TriangleMesh         make_stringing_grid_band_label_mesh(const Calib_Params &params, int band);
// Label text: "0.2" ... "9.8", whole lengths of 10 mm and more without the ".0" so they fit the base.
std::string          stringing_grid_retract_label(double length);
// Largest pillar fillet that keeps the foot on the base plate (the pillar is 3 mm from the plate's edges).
double               stringing_grid_max_fillet_radius();
// The fillet radius make_stringing_grid_column_mesh uses: 0 when off, else clamped to (0, max].
double               stringing_grid_fillet_radius(const Calib_Params &params);
// One watertight concave fillet ("foot") around a pillar centred at (cx, cy): a square loft from the
// pillar size plus radius at the base top (reaching stringing_grid_label_embed into the plate) up to the
// pillar size at radius above the plate, following a quarter circle. It overlaps the pillar and the plate,
// so the three slice as one solid. Empty for radius <= 0.
TriangleMesh         make_stringing_grid_pillar_fillet_mesh(double cx, double cy, double radius);
void                 make_stringing_grid(Model &model, const Calib_Params &params);

// Persisted name for Calib_Temp_Retract_Grid. Never serialize CalibMode as an int (F12).
static constexpr const char *calib_temp_retract_grid_mode_name = "temp_retract_grid_calib_mode";

// The slicer settings the stringing grid needs, and nothing else (owner: keep the user's retraction setup):
//   print_sequence = by layer        columns in a fixed order every layer
//   enable_prime_tower = false       single toolhead v1, and the bed fit leaves no room for it
//   wipe_inward = false              no inward wipe hiding the strings (the G-code also forces it)
//   raft_layers = 0                  band Z is relative to the object's first printed layer (F11)
//   enable_support = false           nothing to support; support would add travels between pillars
//   reduce_crossing_wall = false     the travel must cross the gap between the pillars, not detour
//   use_firmware_retraction = false  each column's length is written as G1 E (G10 has no length)
// With disable_z_hop also z_hop and filament_z_hop = 0. z_hop_types, retract_lift_above/below, wipe,
// retract_when_changing_layer, retraction_minimum_travel, restart extra and resonance avoidance are left
// as the user has them. Wipe still retracts each column's length: the wipe reads the extruder's
// retraction_length, which the per-column hook sets.
void apply_stringing_grid_slicer_config(DynamicPrintConfig &print_config,
                                        DynamicPrintConfig &filament_config,
                                        DynamicPrintConfig &printer_config,
                                        int                 filament_idx,
                                        bool                disable_z_hop = false);

// Orca #17699: the max volumetric speed tower prints in spiral mode. Default spiral_starting_flow_ratio
// is 0, so the first spiral loop ramps from 0 flow and the base of the test is not at the starting mm³/s.
// Full flow (1) from the first loop keeps the test readable. Calibration projects only; regular prints
// never call this.
void apply_max_vol_speed_spiral_starting_flow(DynamicPrintConfig &print_config);

// Orca #14759: number of printed layers per speed block in the VFA tower. The base model has 5 mm blocks designed
// for a 0.2 mm layer height (0.4 mm nozzle), i.e. 25 layers per block.
static constexpr int    vfa_layers_per_block     = 25;
static constexpr double vfa_base_block_height    = 5.0;
static constexpr double vfa_base_nozzle_diameter = 0.4;

// Orca #14759: the value of a stepped calibration (PA tower, VFA tower) at a layer. The range start..end (both
// inclusive) is split into equal-width bands of `step`, spread evenly over the layers; layers 0 and 1 print the
// start value. layer_index counts from 0 (the first layer).
float calib_stepped_layer_value(int layer_index, unsigned int layer_count, float start_value, float end_value, float step);

// Orca #14759: the fastest outer wall speed (mm/s) the filament's max volumetric speed allows at a layer height.
double calib_vfa_speed_limit(double max_volumetric_speed, double line_width, double layer_height, double nozzle_diameter);

// Orca #14759: when the VFA end speed is over the filament's volumetric limit at the default layer height, the
// dialog lowers the layer height to one the printer's process profiles use (the largest that still reaches the end
// speed), or else lowers the end speed. Edge: the decision is here so it can be tested; the dialog shows it.
struct CalibVfaPlan
{
    enum class Result {
        Fits,               // the end speed is reachable at the default layer height
        LayerHeightReduced, // layer_height reaches the end speed
        EndSpeedLowered,    // even the smallest layer height is too thick: end_speed is lowered (snapped to a step)
        NoCandidates,       // no usable process layer heights
    };
    Result result       = Result::Fits;
    double layer_height = 0.;
    double end_speed    = 0.;
};
CalibVfaPlan calib_vfa_plan(double start, double end, double step, double default_layer_height, std::vector<double> candidate_layer_heights,
                            double machine_min_layer_height, double machine_max_layer_height, double max_volumetric_speed,
                            double line_width, double nozzle_diameter);

enum FlowRatioCalibrationType {
    COMPLETE_CALIBRATION = 0,
    FINE_CALIBRATION,
};

class X1CCalibInfos
{
public:
    struct X1CCalibInfo
    {
        int         extruder_id = -1;
        int         tray_id;
        int         ams_id = 0;
        int         slot_id = 0;
        int         bed_temp;
        NozzleVolumeType    nozzle_volume_type = NozzleVolumeType::nvtStandard;
        int         nozzle_temp;
        float       nozzle_diameter;
        std::string filament_id;
        std::string setting_id;
        float       max_volumetric_speed;
        float       flow_rate = 0.98f; // for flow ratio
    };

    std::vector<X1CCalibInfo> calib_datas;
};

class CaliPresetInfo
{
public:
    int         tray_id;
    float       nozzle_diameter;
    std::string filament_id;
    std::string setting_id;
    std::string name;

    CaliPresetInfo &operator=(const CaliPresetInfo &other)
    {
        this->tray_id         = other.tray_id;
        this->nozzle_diameter = other.nozzle_diameter;
        this->filament_id     = other.filament_id;
        this->setting_id      = other.setting_id;
        this->name            = other.name;
        return *this;
    }
};

struct PrinterCaliInfo
{
    std::string                 dev_id;
    bool                        cali_finished = true;
    float                       cache_flow_ratio;
    std::vector<CaliPresetInfo> selected_presets;
    FlowRatioCalibrationType    cache_flow_rate_calibration_type = FlowRatioCalibrationType::COMPLETE_CALIBRATION;
};

class PACalibResult
{
public:
    enum CalibResult {
        CALI_RESULT_SUCCESS = 0,
        CALI_RESULT_PROBLEM = 1,
        CALI_RESULT_FAILED  = 2,
    };
    int         extruder_id = -1;
    NozzleVolumeType nozzle_volume_type = NozzleVolumeType::nvtStandard;
    int         tray_id = 0;
    int         ams_id = 0;
    int         slot_id = 0;
    int         cali_idx = -1;
    float       nozzle_diameter;
    std::string filament_id;
    std::string setting_id;
    std::string name;
    float       k_value    = 0.0;
    float       n_coef     = 0.0;
    int         confidence = -1; // 0: success  1: uncertain  2: failed
};

struct PACalibIndexInfo
{
    int         extruder_id = -1;
    NozzleVolumeType nozzle_volume_type = NozzleVolumeType::nvtStandard;
    int         tray_id = 0;
    int         ams_id = 0;
    int         slot_id = 0;
    int         cali_idx;
    float       nozzle_diameter;
    std::string filament_id;
};

// History Delete builds the printer command from this index. nozzle_volume_type has to
// come from the saved result: command_delete_pa_calibration turns it into nozzle_id.
inline PACalibIndexInfo pa_calib_index_for_delete(const PACalibResult &result)
{
    PACalibIndexInfo cali_info;
    cali_info.tray_id            = result.tray_id;
    cali_info.cali_idx           = result.cali_idx;
    cali_info.nozzle_volume_type = result.nozzle_volume_type;
    cali_info.nozzle_diameter    = result.nozzle_diameter;
    cali_info.filament_id        = result.filament_id;
    return cali_info;
}

struct PACalibExtruderInfo
{
    int              extruder_id = -1;
    NozzleVolumeType nozzle_volume_type;
    float            nozzle_diameter;
    std::string      filament_id = "";
    bool             use_extruder_id{true};
    bool             use_nozzle_volume_type{true};
};

struct PACalibTabInfo
{
    float pa_calib_tab_nozzle_dia;
    int   extruder_id;
    NozzleVolumeType nozzle_volume_type;
};

class FlowRatioCalibResult
{
public:
    int         tray_id;
    float       nozzle_diameter;
    std::string filament_id;
    std::string setting_id;
    float       flow_ratio;
    int         confidence; // 0: success  1: uncertain  2: failed
};

struct DrawBoxOptArgs
{
    DrawBoxOptArgs(int num_perimeters, double height, double line_width, double speed)
        : num_perimeters{num_perimeters}, height{height}, line_width{line_width}, speed{speed} {};
    DrawBoxOptArgs() = default;

    bool   is_filled{false};
    int    num_perimeters;
    double height;
    double line_width;
    double speed;
    double e_per_mm{0.}; // 0: extrude with the first filament's settings
};
class CalibPressureAdvance
{
public:
    static float find_optimal_PA_speed(const DynamicPrintConfig &config, double line_width, double layer_height, int filament_idx = 0);

protected:
    CalibPressureAdvance()  = default;
    CalibPressureAdvance(const DynamicPrintConfig& config) : m_config(config){};
    CalibPressureAdvance(const FullPrintConfig &config) { m_config.apply(config); };
    ~CalibPressureAdvance() = default;

    enum class DrawDigitMode { Left_To_Right, Bottom_To_Top };

    void delta_scale_bed_ext(BoundingBoxf &bed_ext) const { bed_ext.scale(1.0f / 1.41421f); }

    std::string move_to(Vec2d pt, GCodeWriter &writer, std::string comment = std::string(), double z = 0, double layer_height = -1);
    double e_per_mm(double line_width, double layer_height, float nozzle_diameter, float filament_diameter, float print_flow_ratio) const;
    double speed_adjust(int speed) const { return speed * 60; };

    std::string convert_number_to_string(double num, unsigned precision = 0) const;
    double      number_spacing() const { return m_digit_segment_len + m_digit_gap_len; };
    std::string draw_digit(double                              startx,
                           double                              starty,
                           char                                c,
                           CalibPressureAdvance::DrawDigitMode mode,
                           double                              line_width,
                           double                              e_per_mm,
                           GCodeWriter                        &writer);
    std::string draw_number(double                              startx,
                            double                              starty,
                            double                              value,
                            CalibPressureAdvance::DrawDigitMode mode,
                            double                              line_width,
                            double                              e_per_mm,
                            double                              speed,
                            GCodeWriter                        &writer);

    std::string draw_line(GCodeWriter       &writer,
                          Vec2d              to_pt,
                          double             line_width,
                          double             layer_height,
                          double             speed,
                          const std::string &comment  = std::string(),
                          double             e_per_mm = 0.);
    std::string draw_box(GCodeWriter &writer, double min_x, double min_y, double size_x, double size_y, DrawBoxOptArgs opt_args);

    double to_radians(double degrees) const { return degrees * M_PI / 180; };
    double get_distance(Vec2d from, Vec2d to) const;

    Vec3d m_last_pos;
    DynamicPrintConfig m_config;

    const double m_encroachment{1. / 3.};
    DrawDigitMode                m_draw_digit_mode{DrawDigitMode::Left_To_Right};
    const double                 m_digit_segment_len{2};
    const double                 m_digit_gap_len{1};
    const std::string::size_type m_max_number_len{5};
    std::string::size_type       m_number_len{m_max_number_len}; /* Current length of number labels */
};

class CalibPressureAdvanceLine : public CalibPressureAdvance
{
public:
    CalibPressureAdvanceLine(GCode* gcodegen);
    ~CalibPressureAdvanceLine(){};

    // Orca #14440: the X bounds of the pattern on the given bed (Y spans the bed).
    BoundingBoxf print_extents(const BoundingBoxf &bed_ext) const;

    std::string generate_test(double start_pa = 0, double step_pa = 0.002, int count = 50);

    void set_speed(double fast = 100.0, double slow = 20.0)
    {
        m_slow_speed = slow;
        m_fast_speed = fast;
    }

    const double &line_width() { return m_line_width; };
    const double &height_layer() { return m_height_layer; };
    bool          is_delta() const;
    bool         &draw_numbers() { return m_draw_numbers; }

private:
    std::string print_pa_lines(double start_x, double start_y, double start_pa, double step_pa, int num);

    void delta_modify_start(double &startx, double &starty, int count);

    GCode *mp_gcodegen;

    double m_nozzle_diameter;
    double m_slow_speed, m_fast_speed;

    double m_height_layer{0.2};
    double m_line_width{0.6};
    double m_thin_line_width{0.44};
    double m_number_line_width{0.48};
    const double m_space_y{3.5};

    double m_length_short{20.0}, m_length_long{40.0};
    bool   m_draw_numbers{true};
};

// Orca #11493: the PA calibration's batch accelerations and speeds look swapped when an acceleration is
// not above every speed. Empty lists are fine.
bool calib_pa_batch_values_plausible(const std::vector<double> &accelerations, const std::vector<double> &speeds);

// Orca #13658: the speed and acceleration the input shaping and cornering towers print at, the machine's
// limits (the slower of the X/Y max speeds, the max extruding acceleration) so a calibration is never slowed
// below what the printer can do. Edge: a limit that is not set (missing or 0) falls back to the given value.
struct CalibMotionLimits
{
    double speed;
    double acceleration;
};
CalibMotionLimits calib_machine_motion_limits(const ConfigBase &printer_config, double fallback_speed, double fallback_acceleration);

struct SuggestedConfigCalibPAPattern
{
    // Orca #11835: the pattern keeps the process layer heights.
    const std::vector<std::pair<std::string, double>> float_pairs{{"initial_layer_speed", 30}};

    const std::vector<std::pair<std::string, double>> nozzle_ratio_pairs{{"line_width", 112.5}, {"initial_layer_line_width", 140}};

    const std::vector<std::pair<std::string, int>> int_pairs{{"skirt_loops", 0}, {"wall_loops", 3}};

    const std::pair<std::string, BrimType> brim_pair{"brim_type", BrimType::btNoBrim};
};

class CalibPressureAdvancePattern : public CalibPressureAdvance
{
    friend struct DrawBoxOptArgs;

public:
    CalibPressureAdvancePattern(
        const Calib_Params &params, const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    double handle_xy_size() const { return m_handle_xy_size; };
    double handle_spacing() const { return m_handle_spacing; };
    Vec3d handle_pos_offset() const;
    double print_size_x() const { return object_size_x() + pattern_shift(); };
    double print_size_y() const { return object_size_y(); };
    double max_layer_z() const { return height_first_layer() + ((m_num_layers - 1) * height_layer()); };
    double flow_val() const;

    CustomGCode::Info generate_custom_gcodes(const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    void set_start_offset(const Vec3d &offset);
    Vec3d get_start_offset();

protected:
    double speed_first_layer() const { return get_value_at(m_config, *m_config.option<ConfigOptionFloats>("initial_layer_speed"), ConfigFlowDomain::Process); };
    double speed_perimeter() const { return get_value_at(m_config, *m_config.option<ConfigOptionFloats>("outer_wall_speed"), ConfigFlowDomain::Process); }
    double accel_perimeter() const { return get_value_at(m_config, *m_config.option<ConfigOptionFloats>("outer_wall_acceleration"), ConfigFlowDomain::Process); }
    double line_width_first_layer() const
    {
        // TODO: FIXME: find out current filament/extruder?
        const double nozzle_diameter = m_config.opt_float("nozzle_diameter", 0);
        const double width = m_config.get_abs_value("initial_layer_line_width", nozzle_diameter);
        // 0 means "auto"; a zero width fed zero line spacings into the pattern (crash on a 0 first layer width).
        if (width <= 0.) return Flow::auto_extrusion_width(frExternalPerimeter, nozzle_diameter);
        return width;
    };
    double line_width() const
    {
        // TODO: FIXME: find out current filament/extruder?
        const double nozzle_diameter = m_config.opt_float("nozzle_diameter", 0);
        const double width = m_config.get_abs_value("line_width", nozzle_diameter);
        if (width <= 0.) return Flow::auto_extrusion_width(frExternalPerimeter, nozzle_diameter);
        return width;
    };
    int    wall_count() const { return m_config.option<ConfigOptionInt>("wall_loops")->value; };

private:
    void refresh_setup(const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);
    void _refresh_starting_point(const ModelObject &object);
    void _refresh_writer(bool is_bbl_machine, const ModelObject &object, const Vec3d &origin);

    double    height_first_layer() const { return m_config.option<ConfigOptionFloat>("initial_layer_print_height")->value; };
    double    height_z_offset() const { return m_config.option<ConfigOptionFloat>("z_offset")->value; };
    double    height_layer() const { return m_config.option<ConfigOptionFloat>("layer_height")->value; };
    const int get_num_patterns() const { return std::ceil((m_params.end - m_params.start) / m_params.step + 1); }

    /*
    from slic3r documentation: spacing = extrusion_width - layer_height * (1 - PI/4)
    "spacing" = center-to-center distance of adjacent extrusions, which partially overlap
        https://manual.slic3r.org/advanced/flow-math
        https://ellis3dp.com/Print-Tuning-Guide/articles/misconceptions.html#two-04mm-perimeters--08mm
    */
    double line_spacing() const { return line_width() - height_layer() * (1 - M_PI / 4); };
    double line_spacing_first_layer() const { return line_width_first_layer() - height_first_layer() * (1 - M_PI / 4); };
    double line_spacing_angle() const { return line_spacing() / std::sin(to_radians(m_corner_angle) / 2); };

    double object_size_x() const;
    double object_size_y() const;
    double frame_size_y() const { return std::sin(to_radians(double(m_corner_angle) / 2)) * m_wall_side_length * 2; };

    double glyph_start_x(int pattern_i = 0) const;
    double glyph_length_x() const;
    double glyph_tab_max_x() const;
    double max_numbering_height() const;
    size_t max_numbering_length() const;

    double pattern_shift() const;

    const Calib_Params &m_params;

    GCodeWriter        m_writer;
    Vec3d              m_starting_point;
    bool               m_is_start_point_fixed = false;

    const double m_handle_xy_size{5};
    const double m_handle_spacing{1.2};
    const int    m_num_layers{4};

    const double m_wall_side_length{30.0};
    const int    m_corner_angle{90};
    const int    m_pattern_spacing{2};

    const double m_glyph_padding_horizontal{1};
    const double m_glyph_padding_vertical{1};
};

// Flow step between the ironing flow calibration marks: 1, 2, 5, 10 or 20 %, the first that keeps them at least
// 10 mm apart, or 0 if none does.
double ironing_flow_calib_mark_step(double min_flow, double max_flow, double length);

// Ironing flow calibration plate: two ironed bands (front ramps left-to-right, rear ramps the other
// way so bed tilt can be compared) with the marks and their flows in front, and the filament name
// in front of the marks. Extra solid height is chosen by the caller through base_z / ruler_z / top_z.
indexed_triangle_set ironing_flow_calib_mesh(double min_flow, double max_flow, double length, const std::string &name,
                                             double nozzle_diameter, double base_z, double ruler_z, double top_z);

} // namespace Slic3r