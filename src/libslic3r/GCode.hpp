#ifndef slic3r_GCode_hpp_
#define slic3r_GCode_hpp_

#include "libslic3r.h"
#include "BrimSkirtReach.hpp"
#include "ExPolygon.hpp"
#include "GCodeWriter.hpp"
#include "InfillVibration.hpp"
#include "Layer.hpp"
#include "Point.hpp"
#include "PlaceholderParser.hpp"
#include "PrintConfig.hpp"
#include "PrintMode.hpp"
#include "GCode/AvoidCrossingPerimeters.hpp"
#include "GCode/CoolingBuffer.hpp"
#include "GCode/FanMover.hpp"
#include "GCode/LayerTimeSpeedSmoothingFilter.hpp"
#include "GCode/MinLayerTimePause.hpp"
#include "GCode/MultiAcePurge.hpp"
#include "GCode/ObjectFilamentOverrides.hpp"
#include "GCode/RetractWhenCrossingPerimeters.hpp"
#include "GCode/SpiralVase.hpp"
#include "GCode/ToolOrdering.hpp"
#include "GCode/WipeTower.hpp"
#include "GCode/SeamPlacer.hpp"
#include "GCode/TimelapsePosPicker.hpp"
#include "GCode/GCodeProcessor.hpp"
#include "EdgeGrid.hpp"
#include "GCode/ThumbnailData.hpp"
#include "libslic3r/ObjectID.hpp"
#include "GCode/ExtrusionProcessor.hpp"

#include "GCode/PressureEqualizer.hpp"
#include "GCode/SmallAreaInfillFlowCompensator.hpp"
// ORCA: post processor below used for Dynamic Pressure advance
#include "GCode/AdaptivePAProcessor.hpp"

#include <memory>
#include <map>
#include <limits>
#include <optional>
#include <unordered_map>
#include <set>
#include <string>
#include <cfloat>

namespace Slic3r {

// EDGE: printing by object, the head rises at least this far above the tallest object before the end G-code when the
// last object is lower (the Z hop when it is larger). Matches the A2L filament change's max_layer_z + 3.
static constexpr double BY_OBJECT_END_LIFT_MARGIN = 3.;

// Forward declarations.
class GCode;
struct WipeInwardSupport;
struct WipeTowerData;

namespace { struct Item; }
struct PrintInstance;
class ConstPrintObjectPtrsAdaptor;

class OozePrevention {
public:
    bool enable;

    OozePrevention() : enable(false) {}
    // print_z is the print-wide Z of the layer currently being processed (as passed to
    // GCode::set_extruder), used to look the extruder up in ToolOrdering::tools_for_layer()
    // so the "last use" check stays print-wide-index-correct regardless of which object or
    // support layer we are on.
    std::string pre_toolchange(GCode &gcodegen, double print_z);
    // Heats the new tool to its print temperature and waits for it (tool_change_temprature_wait). change_gcode is the
    // printer's own change G-code as written into the file: with standby_temperature_delta 0 nothing more is written when
    // that already waited for the temperature. priming: the tool pushes filament right after the change, so it is waited
    // for whatever tool_change_temprature_wait says, unless change_gcode waited.
    // first_layer: the next extrusion is on the first layer, whatever layer was printed last (the change to the next
    // object of a print by object).
    std::string post_toolchange(GCode &gcodegen, const std::string &change_gcode, bool priming, bool first_layer = false);
    // Edge (U1 tower pre-cool): what fills the Type 2 tower's [tower_precool_gcode] for the current (outgoing) tool:
    // "M400" and "M104 S<max(precool target, standby)> T<tool> ;cooldown tower pre-cool" (no trailing newline), or
    // nothing. Call before the tool change, with the print_z pre_toolchange() will get.
    std::string tower_precool(GCode &gcodegen, double print_z) const;

private:
    // The temperature pre_toolchange() parks the current tool at: 0 on its last use, its idle_temperature, or its print
    // temperature + standby_temperature_delta; std::nullopt when it writes no line.
    std::optional<int> standby_temperature(GCode &gcodegen, double print_z) const;
    int _get_temp(const GCode &gcodegen, bool first_layer = false) const;
};

class Wipe {
public:
    bool enable;
    Polyline path;
    // Orca:
    struct RetractionValues{
        double retraction_length_before_wipe = 0.;
        double retraction_length_during_wipe = 0.;
        double retraction_length_after_wipe  = 0.;
    };

    // ZAA (Z contouring): the height of each point of `path`, where the line it goes back along was contoured in
    // height; empty where the line was laid flat. The wipe keeps to these heights, as the line was laid, rather
    // than ploughing back through it at the height it ended at.
    std::vector<double> heights;
    // EdgeSlicer, curved tops: the stored path is a curved-tops line. The wipe back along it is held to
    // the curved paths' speed cap (CURVED_TOPS_MAX_SPEED_MM_S), like the line itself. False otherwise.
    bool curved_top { false };
    // Curved tops P3: the wipe's cap, mm/s (CURVED_TOPS_MAX_SPEED_MM_S unless a developer override set one).
    double curved_wipe_speed_cap { 40.0 };

    Wipe() : enable(false) {}
    bool has_path() const { return !this->path.points.empty(); }
    void reset_path() { this->path = Polyline(); this->heights.clear(); this->curved_top = false; this->curved_wipe_speed_cap = 40.0; }
    std::string wipe(GCode &gcodegen, double length, bool toolchange = false, bool is_last = false);
    RetractionValues calculateWipeRetractionLengths(GCode& gcodegen, bool toolchange);
    // Orca: rebuild the stored path while deduplicating shared path boundaries.
    // `base_z` is the nominal Z the paths were laid at, for the heights of contoured paths.
    void update_path(const ExtrusionPaths &paths, bool reverse = false, double base_z = 0.);
};

class WipeTowerIntegration {
public:
    WipeTowerIntegration(
        const PrintConfig                                           &print_config,
        // BBS: add partplate logic
        const int                                                    plate_idx,
        const Vec3d                                                  plate_origin,
        const std::vector<WipeTower::ToolChangeResult>              &priming,
        const std::vector<std::vector<WipeTower::ToolChangeResult>> &tool_changes,
        const std::vector<std::vector<WipeTower::ToolChangeResult>> &local_z_tool_changes,
        const std::vector<std::vector<WipeTower::box_coordinates>>  &local_z_reserve_boxes,
        const WipeTower::ToolChangeResult                           &final_purge,
        bool                                                         final_purge_drop = false,
        // Per-object prime towers: the copy's tower position (front left corner, plate coordinates). Null: the plate
        // tower's wipe_tower_x / wipe_tower_y.
        const Vec2d                                                 *position = nullptr) :
        m_left(/*float(print_config.wipe_tower_x.value)*/ 0.f),
        m_right(float(/*print_config.wipe_tower_x.value +*/ print_config.prime_tower_width.value)),
        m_wipe_tower_pos(position != nullptr ? Vec2f(float(position->x()), float(position->y())) :
                                               Vec2f(float(print_config.wipe_tower_x.get_at(plate_idx)), float(print_config.wipe_tower_y.get_at(plate_idx)))),
        m_wipe_tower_rotation(float(print_config.wipe_tower_rotation_angle)),
        m_extruder_offsets(print_config.extruder_offset.values),
        m_priming(priming),
        m_tool_changes(tool_changes),
        m_local_z_tool_changes(local_z_tool_changes),
        m_local_z_reserve_boxes(local_z_reserve_boxes),
        m_final_purge(final_purge),
        m_final_purge_drop(final_purge_drop),
        m_layer_idx(-1),
        m_tool_change_idx(0),
        m_layer_joined(false),
        m_local_z_tool_change_idx(local_z_tool_changes.size(), 0),
        m_local_z_reserve_slot_idx(local_z_reserve_boxes.size(), 0),
        m_plate_origin(plate_origin),
        m_single_extruder_multi_material(print_config.single_extruder_multi_material),
        m_enable_timelapse_print(print_config.timelapse_type.value == TimelapseType::tlSmooth),
        m_is_first_print(true),
        m_last_wipe_tower_print_z(print_config.z_offset.value),
        m_z_offset(print_config.z_offset.value),
        m_sparse_layers_skipped(wipe_tower_sparse_layers_skipped(print_config, position != nullptr)),
        m_sparse_layers_combined(wipe_tower_sparse_layers_combined(print_config, position != nullptr))
    {
        // Precomputed rather than accumulated while emitting, so that the clearance validator and
        // the emitter cannot disagree about where the compacted tower sits on any given layer.
        if (m_sparse_layers_skipped)
            m_compacted_tower_z = compute_compacted_wipe_tower_z(tool_changes, float(print_config.z_offset.value));
    }

    std::string prime(GCode &gcodegen);
    void next_layer() {
        ++ m_layer_idx;
        m_tool_change_idx = 0;
        m_layer_joined = false;
        if (m_layer_idx >= 0 && size_t(m_layer_idx) < m_local_z_tool_change_idx.size())
            m_local_z_tool_change_idx[size_t(m_layer_idx)] = 0;
        if (m_layer_idx >= 0 && size_t(m_layer_idx) < m_local_z_reserve_slot_idx.size())
            m_local_z_reserve_slot_idx[size_t(m_layer_idx)] = 0;
    }
    // The next object layer joined the current tower layer, so its purges print down at that layer's z.
    // Do not increment m_layer_idx: generate() merges same-z plan entries, including local_z_tool_changes.
    void join_layer() { m_layer_joined = true; }
    std::string tool_change(GCode &gcodegen, int extruder_id, bool finish_layer,
                            bool local_z_unplanned = false,
                            double local_z_nominal_layer_z = -1.);
    bool is_empty_wipe_tower_gcode(GCode &gcodegen, int extruder_id, bool finish_layer);
    // Whether this layer needs a change to extruder_id that tool_change() would leave out without a word: the tower has
    // ended, it prints nothing on this layer, or it planned to finish the layer with extruder_id already loaded.
    // The caller then changes the tool itself. Any other disagreement with the plan still throws.
    bool misses_tool_change(const GCode &gcodegen, int extruder_id) const;
    // The filament the next planned tool change of this layer starts from, or -1 when none is left.
    int planned_current_tool() const
    {
        if (m_layer_idx < 0 || size_t(m_layer_idx) >= m_tool_changes.size())
            return -1;
        const std::vector<WipeTower::ToolChangeResult> &layer = m_tool_changes[size_t(m_layer_idx)];
        return size_t(m_tool_change_idx) < layer.size() ? int(layer[size_t(m_tool_change_idx)].initial_tool) : -1;
    }
    std::string finalize(GCode &gcodegen);
    std::vector<float> used_filament_length() const;

    bool is_first_print() const { return m_is_first_print;}
    void set_is_first_print(bool is) { m_is_first_print = is; }

    bool enable_timelapse_print() const { return m_enable_timelapse_print; }

    // Orca #15035: the WipeTower2 tower's first-layer envelope (brim included) in tower-local
    // coordinates, which the skip-point entry routing goes around.
    void set_wipe_tower_bbx(const BoundingBoxf &bbx) { m_wipe_tower_bbx = bbx; }
    // BBS (H2C wipe_tower_center_pos_*): the tower's first-layer box on the plate and the bed every
    // nozzle reaches, for the per-toolchange "point for nozzle heating" (M620.14 X Y).
    void set_heating_stop_area(const BoundingBoxf &tower_bbx, const BoundingBoxf &printer_bbx)
    {
        m_heating_tower_bbx   = tower_bbx;
        m_heating_printer_bbx = printer_bbx;
    }

private:
    WipeTowerIntegration& operator=(const WipeTowerIntegration&);
    std::string append_tcr(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z = -1.) const;
    std::string append_tcr2(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, int new_extruder_id, double z = -1.) const;
    std::string tower_height_tag(GCode &gcodegen, const WipeTower::ToolChangeResult &tcr, const std::string &tcr_gcode) const;

    // Postprocesses gcode: rotates and moves G1 extrusions and returns result
    std::string post_process_wipe_tower_moves(const WipeTower::ToolChangeResult& tcr, const Vec2f& translation, float angle) const;
    // Left / right edges of the wipe tower, for the planning of wipe moves.

    Vec2d extruder_offset_at(size_t extruder_id) const;
    // Orca #15035: the skip-point entry routing of WipeTower2 towers (BBS append_tcr parity).
    Polyline    generate_path_to_wipe_tower(const Point &start_pos, const Point &end_pos, const BoundingBox &avoid_polygon, const BoundingBox &printer_bbx,
                                            const Vec2f &outward) const;
    BoundingBox printer_travel_bounds(GCode &gcodegen) const;
    std::string travel_to_tower_gap(GCode &gcodegen, const Point &route_start, const Point &start_wipe_pos, const Point &gap_entry_pos) const;
    // The current tower layer's z in the G-code frame, where a joined layer prints its purges.
    double joined_tower_z() const { return m_tool_changes[m_layer_idx].front().print_z + m_z_offset; }

private:
    const float                                                  m_left;
    const float                                                  m_right;
    const Vec2f                                                  m_wipe_tower_pos;
    const float                                                  m_wipe_tower_rotation;
    const std::vector<Vec2d>                                     m_extruder_offsets;

    // Reference to cached values at the Printer class.
    const std::vector<WipeTower::ToolChangeResult>              &m_priming;
    const std::vector<std::vector<WipeTower::ToolChangeResult>> &m_tool_changes;
    const std::vector<std::vector<WipeTower::ToolChangeResult>> &m_local_z_tool_changes;
    const std::vector<std::vector<WipeTower::box_coordinates>>  &m_local_z_reserve_boxes;
    const WipeTower::ToolChangeResult                           &m_final_purge;
    const bool                                                   m_final_purge_drop { false };
    // Current layer index.
    int                                                          m_layer_idx;
    int                                                          m_tool_change_idx;
    bool                                                         m_layer_joined;
    std::vector<size_t>                                          m_local_z_tool_change_idx;
    std::vector<size_t>                                          m_local_z_reserve_slot_idx;

    // BBS
    Vec3d                                                        m_plate_origin;
    bool                                                         m_single_extruder_multi_material;
    bool                                                         m_enable_timelapse_print;
    bool                                                         m_is_first_print;
    double                                                       m_last_wipe_tower_print_z = 0.f;
    const double                                                 m_z_offset;
    // wipe_tower_no_sparse_layers, as answered by the shared compaction rule rather than by the raw
    // option: smooth timelapse keeps a tower on every layer regardless.
    const bool                                                   m_sparse_layers_skipped;
    // Orca #15841: combined tower layers are thicker than the object layer they sit on, the only case
    // where the tower's height is not the one process_layer already declared.
    const bool                                                   m_sparse_layers_combined;
    BoundingBoxf                                                 m_wipe_tower_bbx;
    // See set_heating_stop_area(). Undefined: no heating stop point is published per toolchange.
    BoundingBoxf                                                 m_heating_tower_bbx;
    BoundingBoxf                                                 m_heating_printer_bbx;
    // Print z of the compacted tower per planned layer. Empty when the tower is not compacted.
    std::vector<float>                                           m_compacted_tower_z;
};

class ColorPrintColors
{
    static const std::vector<std::string> Colors;
public:
    static const std::vector<std::string>& get() { return Colors; }
};

struct LayerResult {
    std::string gcode;
    size_t      layer_id;
    // Is spiral vase post processing enabled for this layer?
    bool        spiral_vase_enable { false };
    // Should the cooling buffer content be flushed at the end of this layer?
    bool        cooling_buffer_flush { false };
	// Is indicating if this LayerResult should be processed, or it is just inserted artificial LayerResult.
    // It is used for the pressure equalizer because it needs to buffer one layer back.
    bool        nop_layer_result { false };
    // True for the last layer of a process_layers() run. Layer-time speed smoothing
    // uses this to drain its all-layer buffer and rewrite F.
    bool        last_layer { false };
    // Set by the cooling stage: CoolingBuffer slowed this layer down to slow_down_layer_time,
    // so its F words already carry the cooling speeds. Layer-time speed smoothing then never
    // slows it further (see LayerTimeSpeedSmoothingFilter).
    bool        cooling_slowed_down { false };

    static LayerResult make_nop_layer_result() { return {"", std::numeric_limits<coord_t>::max(), false, false, true, false, false}; }
};

namespace MultiNozzleUtils { class NozzleGroupResultBase; }

// Ultra (H2C rack): the per-logical-nozzle arrays the H2C change_filament template indexes
// with current_nozzle_id / next_nozzle_id, and the pure formatter for the in-extruder
// nozzle-change block. Ports of BambuStudio GCode.cpp:119-155 and WipeTower.cpp:3388-3568
// (with nozzle_change_line_count == 0). Free functions so libslic3r_tests can reach them -
// see tests/libslic3r/test_h2c_rack_nozzle_change.cpp.
std::vector<double>      get_nozzle_diameters_by_nozzle_id(const MultiNozzleUtils::NozzleGroupResultBase *group_result);
std::vector<std::string> get_nozzle_volume_types_by_nozzle_id(const MultiNozzleUtils::NozzleGroupResultBase *group_result);
std::string              format_nozzle_change_block(int  old_filament_id,
                                                    int  new_filament_id,
                                                    int  old_nozzle_id,
                                                    int  new_nozzle_id,
                                                    bool extruder_change,
                                                    bool dynamic_nozzle_map,
                                                    int  precool_temp,
                                                    int  physical_extruder);

// EdgeSlicer Bed leveling tool: the start G-code placeholder bed_leveling_extruder (zero-based tool) from the printer
// setting bed_leveling_tool (0 = Auto, N = tool N, one-based) on a printer with num_tools tools. Auto, and a setting
// above num_tools (out_of_range set), give initial_tool unchanged. Free function so libslic3r_tests can reach it
// (tests/libslic3r/test_bed_leveling_tool.cpp).
int resolve_bed_leveling_extruder(int setting, int num_tools, int initial_tool, bool *out_of_range = nullptr);
// The nozzle temperature for that tool from the list the start G-code indexes, which is by tool where the filaments are on
// other tools (GCodeWriter::output_tools()): the tool's own entry,
// else (no filament for that tool) initial_tool's, read as the placeholder parser reads nozzle_temperature[initial_tool]
// (an index past the list reads entry 0). 0 for an empty list.
int bed_leveling_nozzle_temperature(const std::vector<int> &nozzle_temperatures, int leveling_tool, int initial_tool);

// Bambu Studio 02.09.01.70 height slowdown (GCode::slowDownByHeight, GCode.cpp:7513-7563). Free functions so
// libslic3r_tests can reach them (tests/fff_print/test_height_slowdown.cpp).
struct HeightSlowdown
{
    bool   active    = false;  // the limits apply to this path (and to the travel to its first point)
    double max_speed = 1000.;  // mm/s: print speed, travel speed and travel_speed_z cap; also the (non-BBL) jerk cap
    double max_acc   = 100000.; // mm/s^2: print and travel acceleration cap
};
// The roles Bambu Studio slows down: everything from walls to gap fill (Bambu tests "role > erNone && role <= erGapFill").
// Skirt, brim, support, wipe tower and custom moves are never slowed down.
bool height_slowdown_role(ExtrusionRole role);
// Active from start_height up (strictly below it, or when start_height >= end_height, nothing is capped); the
// limits go linearly from the start to the end values between the two heights and stay at the end values above.
HeightSlowdown height_slowdown_limits(bool enabled, double start_height, double end_height, double start_speed, double end_speed,
                                      double start_acc, double end_acc, double print_z);

// The exclude-object label for one instance, with the characters Klipper cannot parse replaced.
// GCode::instance_name() caches the result per instance.
std::string get_instance_name(const PrintObject *object, size_t inst_id);

class GCode {

public:
    GCode() :
    	m_origin(Vec2d::Zero()),
        m_enable_loop_clipping(true),
        m_resonance_avoidance(true),
        m_enable_cooling_markers(false),
        m_enable_extrusion_role_markers(false),
        m_last_processor_extrusion_role(erNone),
        m_layer_count(0),
        m_layer_index(-1),
        m_layer(nullptr),
        m_object_layer_over_raft(false),
        //m_volumetric_speed(0),
        m_last_pos_defined(false),
        m_last_extrusion_role(erNone),
        // Orca #17949: the first travel comes before any fill, so this must start empty; it decides
        // whether a lift enforced on top or bottom surfaces only applies.
        m_last_notgapfill_extrusion_role(erNone),
        m_last_width(0.0f),
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
        m_last_mm3_per_mm(0.0),
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING
        m_brim_done(false),
        m_second_layer_things_done(false),
        m_silent_time_estimator_enabled(false),
        m_last_obj_copy(nullptr, Point(std::numeric_limits<coord_t>::max(), std::numeric_limits<coord_t>::max())),
        // BBS
        m_toolchange_count(0),
        m_nominal_z(0.)
        {}
    ~GCode() = default;

    // throws std::runtime_exception on error,
    // throws CanceledException through print->throw_if_canceled().
    void            do_export(Print* print, const char* path, GCodeProcessorResult* result = nullptr, ThumbnailsGeneratorCallback thumbnail_cb = nullptr);

    //BBS: set offset for gcode writer
    void set_gcode_offset(double x, double y) { m_writer.set_xy_offset(x, y); m_processor.set_xy_offset(x, y);}

    // Exported for the helper classes (OozePrevention, Wipe) and for the Perl binding for unit tests.
    const Vec2d&    origin() const { return m_origin; }
    void            set_origin(const Vec2d &pointf);
    void            set_origin(const coordf_t x, const coordf_t y) { this->set_origin(Vec2d(x, y)); }
    const Point&    last_pos() const { return m_last_pos; }
    Vec2d           point_to_gcode(const Point &point) const;
    Point           gcode_to_point(const Vec2d &point) const;
    Vec2d point_to_gcode_quantized(const Point& point) const;
    const FullPrintConfig &config() const { return m_config; }
    // Edge (consistent layer time): the target of this export in seconds (consistent_layer_time_effective_target() of
    // the export's filaments), 0 when the mode is off or does nothing here (more than one filament included).
    float consistent_layer_time_target() const { return m_consistent_layer_time_target; }
    // PR 7: the automatic target (consistent_layer_time_auto()): the target is decided by the CoolingBuffer at the last
    // layer, so consistent_layer_time_target() is 0 while the mode still acts.
    bool  consistent_layer_time_auto() const { return m_consistent_layer_time_auto; }
    // The mode acts in this export: a target above 0, or the automatic target.
    bool  consistent_layer_time_acts() const { return m_consistent_layer_time_target > 0.f || m_consistent_layer_time_auto; }
    // The filaments' cooling floor (consistent_layer_time_cooling_floor()).
    float consistent_layer_time_floor() const { return m_consistent_layer_time_floor; }
    const Layer*    layer() const { return m_layer; }
    GCodeWriter&    writer() { return m_writer; }
    const GCodeWriter& writer() const { return m_writer; }
    PlaceholderParser& placeholder_parser() { return m_placeholder_parser_integration.parser; }
    const PlaceholderParser& placeholder_parser() const { return m_placeholder_parser_integration.parser; }
    // Process a template through the placeholder parser, collect error messages to be reported
    // inside the generated string and after the G-code export finishes.
    std::string     placeholder_parser_process(const std::string &name, const std::string &templ, unsigned int current_extruder_id, const DynamicConfig *config_override = nullptr);
    // Tag custom G-code inside a layer for the layer time speed smoothing, which leaves its speeds alone and removes the
    // tags. Unchanged when that stage does not rewrite the layers.
    std::string     tag_custom_gcode(std::string gcode) const;
    bool            enable_cooling_markers() const { return m_enable_cooling_markers; }
    std::string     extrusion_role_to_string_for_parser(const ExtrusionRole &);

    // Calculate the interpolated value for the current layer between start_value and end_value
    float interpolate_value_across_layers(float start_value, float end_value) const;
    // Orca #14759: in equal bands of `step` (PA and VFA towers)
    float interpolate_value_across_layers(float start_value, float end_value, float step) const;

    // For Perl bindings, to be used exclusively by unit tests.
    unsigned int    layer_count() const { return m_layer_count; }
    void            set_layer_count(unsigned int value) { m_layer_count = value; }
    void            apply_print_config(const PrintConfig &print_config);

    std::string     travel_to(const Point& point, ExtrusionRole role, std::string comment, double z = DBL_MAX);
    // EdgeSlicer, curved tops: retract (and wipe) where the nozzle is, lift straight up to
    // safe_z, travel level at safe_z. The caller descends. See GCode.cpp.
    std::string     curved_tops_travel_to(const Point& point, ExtrusionRole role, const std::string& comment, double safe_z);
    // EdgeSlicer, curved tops: after the last path of a curved block, retract (and wipe) where the
    // nozzle is and lift straight up to safe_z before anything else can move the head (design R5).
    std::string     curved_tops_exit_lift(ExtrusionRole role, double safe_z);
    // Shared tool pass (S2, tests/spike_shared_tool_pass.md section 4): in a layer that prints several member Zs, every
    // move between two visits (two instances, an instance and the tower, the skirt) goes straight up to the group top,
    // level in XY, then straight down, so the nozzle never travels below a top already printed in the layer.
    // shared_pass_visit(): the next visit prints at member_print_z; the first travel of the visit does the up, level
    // and down, inside the visit's own object label block (shared_pass_travel_to).
    // shared_pass_lift(): retract, close the label block and go straight up to the group top (before the tower, the
    // skirt, a photo or the layer end); the moves that follow stay at that Z until the next visit.
    void            shared_pass_visit(double member_print_z);
    std::string     shared_pass_lift(ExtrusionRole role = erNone);
    std::string     shared_pass_travel_to(const Point& point, ExtrusionRole role, const std::string& comment, double target_z);
    // Retract where the nozzle is, before a visit's or the layer end's way up.
    std::string     shared_pass_retract(ExtrusionRole role);
    // The travel acceleration and jerk of the first layer (0: leave them).
    void            first_layer_travel_limits(unsigned int &acceleration, double &jerk) const;
    bool            needs_retraction(const Polyline& travel, ExtrusionRole role, LiftType& lift_type);
    std::string     retract(bool toolchange = false, bool is_last_retraction = false, LiftType lift_type = LiftType::NormalLift, ExtrusionRole role = erNone);
    // extra: Bambu Studio's extra_retract, filament pushed on top of the unretract (nothing when nothing is retracted).
    std::string     unretract(double extra = 0., double speed = 0.) { return m_writer.unlift() + m_writer.unretract(extra, speed); }
    // Orca #15144: defer_temp_wait (wait_for_temp_on_wipe_tower) raises the new filament's target ahead
    // of the tool change and leaves the blocking wait to the wipe tower.
    // priming: a change of the prime tower's priming lines (see OozePrevention::post_toolchange()).
    std::string     set_extruder(unsigned int extruder_id, double print_z, bool by_object=false, bool defer_temp_wait = false,
                                 bool priming = false);
    // Print by object, after the start G-code: M104 S0 for the tools that only later objects print with.
    std::string     switch_off_later_objects_tools(const std::vector<unsigned int> &printed, const std::vector<unsigned int> &first_object);
    // set_extruder() without the count of primed tool changes (PrimeIntoModel.hpp).
    std::string     set_extruder_with_baselines(unsigned int extruder_id, double print_z, bool by_object, bool defer_temp_wait, bool priming);
    // set_extruder() without the object pressure advance restore (object filament overrides PR 2).
    std::string     set_extruder_impl(unsigned int extruder_id, double print_z, bool by_object, bool defer_temp_wait, bool priming);
    // Emit PA for this filament's active flow variant (Standard / High-Flow), not raw column = id.
    // reset_adaptive=false keeps the two set_extruder sites that historically skipped the reset.
    std::string     set_filament_pressure_advance(unsigned filament_id, bool reset_adaptive = true);
    // Orca: Adaptive PA. Tell the adaptive PA processor a tool change has just set the PA to `pa`.
    // Returns G-code to append right after that PA command (empty outside the layer pipeline).
    std::string     reset_adaptive_pa(double pa);
    // Object filament overrides PR 2: the filament's own pressure advance again when an object's is in force (before
    // the wipe tower, a tool change and the end G-code); empty otherwise.
    std::string     object_override_pa_baseline();
    // Object filament overrides PR 3: the filament's own fans again (a fan tag for CoolingBuffer) when an object's are
    // in force (before the wipe tower and a tool change); empty otherwise, and outside the cooling pipeline.
    std::string     object_override_fan_baseline();
    // Object filament overrides PR 5: the filament's own nozzle temperature again (M104, no wait) when an object's
    // in-layer temperature (case C, the opt-in) is in force: before the wipe tower, a tool change, the layer 1 -> 2
    // switch and the end G-code. Empty otherwise.
    std::string     object_override_temperature_baseline();
    bool is_BBL_Printer();
    // Orca #12781: Print::wipe_tower_type(), Type2 without a print.
    WipeTowerType wipe_tower_type() const;

    // SoftFever
    static void assign_object_and_instance_ids(Print& print);
    std::string set_object_info(Print* print);

    // append full config to the given string
    static void append_full_config(const Print& print, std::string& str);

    // Object and support extrusions of the same PrintObject at the same print_z.
    // public, so that it could be accessed by free helper functions from GCode.cpp
    struct LayerToPrint
    {
        LayerToPrint() : object_layer(nullptr), support_layer(nullptr), original_object(nullptr) {}
        const Layer* 		object_layer;
        const SupportLayer* support_layer;
        const PrintObject*  original_object; //BBS: used for shared object logic
        const Layer* 		layer()   const
        {
            if (object_layer != nullptr)
                return object_layer;

            if (support_layer != nullptr)
                return support_layer;

            return nullptr;
        }

        const PrintObject* 	object()   const
        {
            return (this->layer() != nullptr) ? this->layer()->object() : nullptr;
        }
        coordf_t            print_z() const
        {
            coordf_t sum_z = 0.;
            size_t count = 0;
            if (object_layer != nullptr) {
                sum_z += object_layer->print_z;
                count++;
            }

            if (support_layer != nullptr) {
                sum_z += support_layer->print_z;
                count++;
            }

            return sum_z / count;
        }
    };

private:
    class GCodeOutputStream {
    public:
        GCodeOutputStream(FILE *f, GCodeProcessor &processor) : f(f), m_processor(processor) {}
        ~GCodeOutputStream() { this->close(); }

        bool is_open() const { return f; }
        bool is_error() const;
        // The OS error of the first failed write or flush, empty if none.
        std::string last_error() const;

        void flush();
        void close();

        // Write a string into a file.
        void write(const std::string& what) { this->write(what.c_str()); }
        void write(const char* what);

        // Write a string into a file.
        // Add a newline, if the string does not end with a newline already.
        // Used to export a custom G-code section processed by the PlaceholderParser.
        void writeln(const std::string& what);

        // Formats and write into a file the given data.
        void write_format(const char* format, ...);

        // EdgeSlicer print modes (Copy / Mirror): after every "M106 S<x>" line write "SET_FAN_SPEED FAN=<fan_name> ..."
        // (print_mode_fan_repeat_line()). An empty name (the default) writes everything unchanged.
        void set_part_fan_repeat(std::string fan_name) { m_part_fan_repeat = std::move(fan_name); m_line_tail.clear(); }

    private:
        FILE *f = nullptr;
        GCodeProcessor &m_processor;
        int m_write_errno = 0;
        std::string m_part_fan_repeat;
        // The text after the last newline written so far, while m_part_fan_repeat is set (a line split across writes).
        std::string m_line_tail;
    };
    void            _do_export(Print &print, GCodeOutputStream &file, ThumbnailsGeneratorCallback thumbnail_cb);

    // An object's layers by print_z, its object and support layers paired. warn: report empty layers in between as a
    // print warning (the "empty layer between" check). tower: a per-object prime tower of this copy, whose tower-only
    // layers (WipeTowerData::virtual_support_layers) are merged in as support layers; none for the plate tower, which
    // inserts its own into the first object's support layers.
    static std::vector<LayerToPrint>        		                   collect_layers_to_print(const PrintObject &object, bool warn = true,
                                                                                               const WipeTowerData *tower = nullptr);
    // `ordering` (optional): a plate ordering with shared tool pass groups (ToolOrdering::has_shared_pass_groups()) merges
    // each group's member layers into one entry keyed by the anchor's print_z. Otherwise the layers merge within EPSILON.
    static std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>> collect_layers_to_print(const Print &print,
                                                                                               const ToolOrdering *ordering = nullptr);

    std::string generate_skirt(const Print &print,
        const ExtrusionEntityCollection &skirt,
        const Point& offset,
        const float skirt_start_angle,
        const LayerTools &layer_tools,
        const Layer& layer,
        unsigned int extruder_id,
        std::vector<coordf_t> &skirt_done,
        std::optional<Polygons> &skirt_cut);
    std::string generate_object_skirt_group(const Print &print,
        const PrintObject &object,
        size_t instance_id,
        const LayerTools &layer_tools,
        const Layer& layer,
        unsigned int extruder_id);
    // `brim` as it is, or `cut`: its part within reach of the nozzle that prints extruder_id. `area`: what the lines
    // fill, empty when not known.
    const ExtrusionEntityCollection& brim_within_reach(const Print &print,
        unsigned int extruder_id,
        const ExtrusionEntityCollection &brim,
        const ExPolygons &area,
        const std::vector<ObjectID> &objects,
        ExtrusionEntityCollection &cut);
    // One notice for the plate's cut brims and one for its cut skirts.
    void        warn_cut_to_reach(Print &print) const;
    std::string generate_object_brim(const Print &print,
        const PrintObject &object,
        size_t instance_id,
        bool first_layer,
        bool shared_brims,
        // Orca #17655: the 0-based filament of the current pass. A brim with a chosen filament
        // (brim_filament_id > 0) waits for that filament's pass.
        unsigned int extruder_id);

    LayerResult process_layer(
        const Print                     &print,
        // Set of object & print layers of the same PrintObject and with the same print_z.
        const std::vector<LayerToPrint> &layers,
        const LayerTools  				&layer_tools,
        const bool                       last_layer,
		// Pairs of PrintObject index and its instance index.
		const std::vector<const PrintInstance*> *ordering,
        // If set to size_t(-1), then print all copies of all objects.
        // Otherwise print a single copy of a single object.
        const size_t                     single_object_idx = size_t(-1),
        // BBS
        const bool                       prime_extruder = false);
    // Edge (consistent layer time PR 3): the park-and-return block a layer waits in for the rest of `target` seconds (see
    // GCode/MinLayerTimePause.hpp), or empty when there is nowhere to park. clt_wait is not cltwOff; cltwPrimeTower parks
    // over the prime tower when there is one. extra_retract mm are taken and given back at the park position.
    // Edge (consistent layer time PR 4): builds m_min_layer_pause_sites once; the point over the tower's middle the time
    // tower's wait stands at (none without a reachable tower).
    void                 ensure_min_layer_pause_sites(const Print &print);
    std::optional<Vec2d> time_tower_wait_point(const Print &print);
    // Edge (consistent layer time PR 5, D10): tower_shuttle lets a wait over the time tower travel slowly over it with no
    // extrusion instead of standing (the DWELL tag line carries the span, CoolingBuffer writes the moves).
    // Edge (consistent layer time PR 8): clt_dip lets the wait carry the nozzle temperature dip (the time tower is printed
    // after it); consistent_layer_time_dip() decides whether it does.
    // wait_tolerance >= 0: the wait of a print the mode cannot even out the speeds of (consistent_layer_time_wait_target()).
    std::string min_layer_time_pause_block(const Print &print, const std::vector<LayerToPrint> &layers, size_t single_object_idx, double target,
                                           ConsistentLayerTimeWait clt_wait, double extra_retract, bool tower_shuttle, bool clt_dip,
                                           double wait_tolerance = -1.);
    // The nozzle temperature dip for a consistent layer time wait of this extruder (filament), or none: dip 0, a Bambu
    // Lab printer (design 8.4, v1), a calibration print, a print mode, the filament still at its first layer temperature,
    // a hotend cooling or heating rate that is missing or 0, or no room above the filament's lowest temperature.
    std::optional<MinLayerTimePause::Dip> consistent_layer_time_dip(const Print &print, unsigned int extruder_id) const;
    // Process all layers of all objects (non-sequential mode) with a parallel pipeline:
    // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
    // and export G-code into file.
    void process_layers(
        const Print                                                         &print,
        const ToolOrdering                                                  &tool_ordering,
        const std::vector<const PrintInstance*>                             &print_object_instances_ordering,
        const std::vector<std::pair<coordf_t, std::vector<LayerToPrint>>>   &layers_to_print,
        GCodeOutputStream                                                   &output_stream);
    // Process all layers of a single object instance (sequential mode) with a parallel pipeline:
    // Generate G-code, run the filters (vase mode, cooling buffer), run the G-code analyser
    // and export G-code into file.
    void process_layers(
        const Print                             &print,
        const ToolOrdering                      &tool_ordering,
        std::vector<LayerToPrint>                layers_to_print,
        const size_t                             single_object_idx,
        GCodeOutputStream                       &output_stream,
        // BBS
        const bool                               prime_extruder = false);

    //BBS
    void check_placeholder_parser_failed();

    /*
     * Build scalar process options for custom G-code evaluation.
     * Flow-variant vectors are resolved for current_extruder_id, and explicit overrides take precedence.
    */
    DynamicConfig build_placeholder_process_config(unsigned int current_extruder_id,
                                                   const DynamicConfig *config_override) const;

    void            set_last_pos(const Point &pos) { m_last_pos = pos; m_last_pos_defined = true; }
    bool            last_pos_defined() const { return m_last_pos_defined; }
    void            set_extruders(const std::vector<unsigned int> &extruder_ids);
    std::string     preamble();
    // BBS
    std::string     change_layer(coordf_t print_z);
    using ConstExtrusionEntitiesPtr = std::vector<const ExtrusionEntity*>;
    // Orca: pass the complete collection of region perimeters to the extrude loop to check whether the wipe before external loop
    // should be executed
    // wall_order: where a wall stands in the print order, for its staggered seam. Only extrude_perimeters() knows it; the
    // others pass an empty one, which staggers without looking at the order.
    std::string     extrude_entity(const ExtrusionEntity &entity, std::string description, double speed,
                                   const SeamPlacer::WallOrder& wall_order,
                                   const ConstExtrusionEntitiesPtr& region_perimeters = {},
                                   const WipeInwardSupport* wipe_support = nullptr);
    // Orca: pass the complete collection of region perimeters to the extrude loop to check whether the wipe before external loop
    // should be executed, and which of them the loop is (loop_in_region), so that it is not taken for its own neighbour
    std::string     extrude_loop(ExtrusionLoop loop, std::string description, double speed,
                                 const SeamPlacer::WallOrder& wall_order,
                                 const ConstExtrusionEntitiesPtr& region_perimeters = {},
                                 const Point* start_point = nullptr, const WipeInwardSupport* wipe_support = nullptr,
                                 const ExtrusionEntity* loop_in_region = nullptr);
    std::string     extrude_multi_path(ExtrusionMultiPath multipath, std::string description = "", double speed = -1.);
    std::string     extrude_path(ExtrusionPath path, std::string description = "", double speed = -1.);
    
    // Orca: Adaptive PA variables
    // Used for adaptive PA when extruding paths with multiple, varying flow segments.
    // This contains the sum of the mm3_per_mm values weighted by the length of each path segment.
    // The m_multi_flow_segment_path_pa_set constrains the PA change request to the first extrusion segment.
    // It sets the mm3_mm value for the adaptive PA post processor to be the average of that path
    // as calculated and stored in the m_multi_segment_path_average_mm3_per_mm value
    double          m_multi_flow_segment_path_average_mm3_per_mm = 0;
    bool            m_multi_flow_segment_path_pa_set = false;
    // Bambu Studio 2.9.1 (GCode::_extrude use_seperate_speed): while extrude_loop() prints the walls of a
    // circle under the auto circle compensation, the filament's circle_compensation_speed; else <= 0.
    double          m_circle_compensation_speed = -1.;
    // Adaptive PA last set flow to enable issuing of PA change commands when adaptive PA for overhangs
    // is enabled
    double          m_last_mm3_mm = 0;
    // Orca: Adaptive PA code segment end

    // Extruding multiple objects with soluble / non-soluble / combined supports
    // on a multi-material printer, trying to minimize tool switches.
    // Following structures sort extrusions by the extruder ID, by an order of objects and object islands.
    struct ObjectByExtruder
    {
        ObjectByExtruder() : support(nullptr), support_extrusion_role(erNone) {}
        const ExtrusionEntityCollection  *support;
        // erSupportMaterial / erSupportMaterialInterface / erSupportTransition or erMixed.
        ExtrusionRole                     support_extrusion_role;

        struct Island
        {
            struct Region {
            	// Non-owned references to LayerRegion::perimeters::entities
                ConstExtrusionEntitiesPtr perimeters;
                // One id per entity of perimeters. Entities with the same id come from one island level collection,
                // so they hold one wall sequence and have to stay together in their order.
                std::vector<unsigned int> perimeter_groups;
            	// Non-owned references to LayerRegion::fills::entities
                ConstExtrusionEntitiesPtr infills;

                std::vector<const WipingExtrusions::ExtruderPerCopy*> infills_overrides;
                std::vector<const WipingExtrusions::ExtruderPerCopy*> perimeters_overrides;

	            enum Type {
	            	PERIMETERS,
	            	INFILL,
	            };

                // Appends perimeter/infill entities and writes don't indices of those that are not to be extruder as part of perimeter/infill wiping
                void append(const Type type, const ExtrusionEntityCollection* eec, const WipingExtrusions::ExtruderPerCopy* copy_extruders);
            };


            std::vector<Region> by_region;                                    // all extrusions for this island, grouped by regions

            // Fills in by_region_per_copy_cache and returns its reference.
            const std::vector<Region>& by_region_per_copy(std::vector<Region> &by_region_per_copy_cache, unsigned int copy, unsigned int extruder, bool wiping_entities = false) const;
        };
        std::vector<Island>         islands;
    };

	struct InstanceToPrint
	{
		InstanceToPrint(ObjectByExtruder &object_by_extruder, size_t layer_id, const PrintObject &print_object, size_t instance_id, size_t label_object_id) :
			object_by_extruder(object_by_extruder), layer_id(layer_id), print_object(print_object), instance_id(instance_id), label_object_id(label_object_id) {}

		// Repository
		ObjectByExtruder		&object_by_extruder;
		// Index into std::vector<LayerToPrint>, which contains Object and Support layers for the current print_z, collected for a single object, or for possibly multiple objects with multiple instances.
		const size_t       		 layer_id;
		const PrintObject 		&print_object;
		// Instance idx of the copy of a print object.
		const size_t			 instance_id;
        //BBS: Unique id to label object to support skiping during printing
        const size_t             label_object_id;
	};

	std::vector<InstanceToPrint> sort_print_object_instances(
		std::vector<ObjectByExtruder> 					&objects_by_extruder,
		// Object and Support layers for the current print_z, collected for a single object, or for possibly multiple objects with multiple instances.
		const std::vector<LayerToPrint> 				&layers,
		// Ordering must be defined for normal (non-sequential print).
		const std::vector<const PrintInstance*>     	*ordering,
		// For sequential print, the instance of the object to be printing has to be defined.
		const size_t                     				 single_object_instance_idx);

    std::string     extrude_perimeters(const Print& print, const std::vector<ObjectByExtruder::Island::Region>& by_region, bool is_first_layer, bool is_infill_first, bool unsupported_loops_only = false);
    std::string     extrude_infill(const Print& print, const std::vector<ObjectByExtruder::Island::Region>& by_region, bool ironing, bool waves = false);
    std::string     extrude_support(const ExtrusionEntityCollection& support_fills, const ExtrusionRole support_extrusion_role);

    // BBS
    LiftType to_lift_type(ZHopType z_hop_types);

    std::set<ObjectInstanceID>      m_objsWithBrim; // indicates the object instances with brim
    // Cache for custom seam enforcers/blockers for each layer.
    SeamPlacer                          m_seam_placer;

    ExtrusionQualityEstimator m_extrusion_quality_estimator;


    /* Origin of print coordinates expressed in unscaled G-code coordinates.
       This affects the input arguments supplied to the extrude*() and travel_to()
       methods. */
    Vec2d                               m_origin;
    FullPrintConfig                     m_config;
    // Per-filament flow ratio / max volumetric speed / PA enable that _extrude
    // reads on every path, resolved in apply_print_config (the only place the
    // filament options of m_config change during an export).
    ResolvedFilamentFlow                m_filament_flow;
    // Per filament: the flow (mm3/s) the custom G-codes get for one without a flow limit (filament_max_volumetric_speed
    // 0), which they would write as F0. Set by _do_export.
    std::vector<double>                 m_no_limit_flow;
    DynamicConfig                       m_calib_config;
    // Object filament overrides (PR 1): each object's z-hop / retraction / wipe values, written into the active
    // filament's slot of m_config and m_writer.config while the object prints (one ObjectOverrideVisit per visit).
    ObjectFilamentOverrides             m_obj_filament_overrides;
    // PR 2: the object pressure advance last written (none = the filament's own is in force) and its filament.
    std::optional<double>               m_obj_pa_written;
    unsigned int                        m_obj_pa_filament { 0 };
    // PR 2: the flow-cap marker for the layer-time stages (consistent layer time, layer time speed smoothing) is
    // written only while one of them runs; the last value written (-1 = the filament's own cap).
    bool                                m_obj_cap_marker_on { false };
    double                              m_obj_cap_marker { -1. };
    int                                 m_obj_cap_marker_layer { -1 };
    // PR 3: some object sets a fan value, so the fan tags are written; the values of the last tag written (empty = the
    // filament's own, ObjectFilamentOverrides::fan_tag()). CoolingBuffer keeps the last tag's values in force too.
    bool                                m_obj_fan_tag_on { false };
    std::string                         m_obj_fan_written;
    std::string                         close_role_based_fan_regions();
    // PR 4: the overhang fan threshold of the object being printed (OverhangFanThreshold), or `filament_threshold`.
    int                                 object_overhang_fan_threshold(int filament_threshold) const;
    std::string                         object_override_extrusion_state();
    // Review #1573 (a): the object's pressure advance, written after the travel's label change so that it sits inside
    // the object's own label block; object_override_label_hook() writes the filament's again outside every block.
    std::string                         object_override_visit_state();
    std::string                         object_override_label_hook(bool start);
    std::optional<double>               object_override_wanted_pa(unsigned int filament);
    std::optional<int>                  object_override_wanted_temperature(unsigned int filament);
    std::string                         object_override_pa_baseline_for_other_filament(unsigned int filament);
    // PR 5, case B (print by object): the plate's nozzle temperature vectors (m_config after the export's config is
    // applied: interface temperatures and case A deltas in), and the case B filaments. Empty = no case B on the plate.
    std::set<unsigned int>              m_obj_temp_by_object;
    std::vector<int>                    m_obj_temp_base_other;
    std::vector<int>                    m_obj_temp_base_first;
    // The delta each case B filament had in the last block (missing = 0, the start G-code's temperatures).
    std::map<unsigned int, int>         m_obj_temp_block_delta;
    // Writes `object`'s case B temperatures into m_config for its block (the plate's for every other filament), so every
    // temperature the block writes (the M104 between copies, the layer 1 -> 2 switch, tool changes) is the object's.
    // Returns the wait (estimate tag + M109) for `filament`, the first filament of the block, when its temperature
    // changes from the one the nozzle was left at (the start G-code's for the first copy). Empty otherwise.
    std::string                         begin_object_temperature_block(const PrintObject &object, unsigned int filament,
                                                                       bool first_copy);
    // Case B on a printer whose idle nozzle or tool is cooled and pre-heated by time: the copy's temperatures as tags
    // (ObjectFilamentOverrides::NOZZLE_TEMPERATURE_TAG), written before the copy's first tool change.
    std::string                         object_temperature_tags() const;
    // Case B on a Bambu printer with two nozzles, after a change to `filament` inside a copy: its temperature (M104). Its
    // nozzle may still have the last copy's: the change G-code sets none, and a short idle time has no pre-heat. For every
    // filament of the plate: one without a change of its own may share its nozzle with one that has.
    std::string                         object_temperature_after_change(unsigned int filament);
    // The plate's temperatures back into m_config (after the last copy, before the end G-code).
    void                                end_object_temperature_blocks();
    // What the custom G-codes read as the filaments' nozzle temperatures ({temperature[..]}, [nozzle_temperature], the first
    // layer's), from m_config: the change and filament start G-codes heat to them, so they follow the copy too.
    void                                publish_nozzle_temperatures();
    // PR 5, case C with the opt-in: the filaments whose temperature changes inside layers, and the (filament,
    // temperature) last written for an object (none = the filament's own is in force).
    std::set<unsigned int>              m_obj_temp_in_layers;
    std::optional<std::pair<unsigned int, int>> m_obj_temp_written;
    // The temperature `filament` prints at now, without an object's delta: the first layer's while the filament is in
    // its first layer phase (as OozePrevention::_get_temp()), the other layers' after.
    int                                 filament_nozzle_temperature_now(unsigned int filament) const;
    int                                 filament_nozzle_temperature_now(unsigned int filament, const PrintConfig &config) const;
    // M104 / M109 of `temperature` for `filament`, naming its tool as the layer 1 -> 2 switch does.
    std::string                         write_filament_nozzle_temperature(unsigned int filament, int temperature, bool wait);
    // Tool changes: the filament's own values again (set_extruder()); on a Bambu printer written by set_extruder_impl()
    // after the last object's end label when this is set.
    bool                                m_obj_baselines_at_change { false };
    bool                                object_override_change_pending() const;
    std::string                         object_override_change_baselines();
    // An object visit: the object's filament overrides apply until it goes out of scope. Does nothing on a
    // plate with no override.
    class ObjectOverrideVisit
    {
    public:
        ObjectOverrideVisit(GCode &gcodegen, const PrintObject &object);
        ~ObjectOverrideVisit();
        ObjectOverrideVisit(const ObjectOverrideVisit &)            = delete;
        ObjectOverrideVisit &operator=(const ObjectOverrideVisit &) = delete;

    private:
        GCode *m_gcodegen { nullptr };
    };
    // Calib_Temp_Retract_Grid only: the writer's retraction_length is mutated per column
    // and restored at the end of the print so a later toolchange uses the preset.
    bool                                m_temp_retract_saved_retract { false };
    ConfigOptionFloats                  m_temp_retract_original;
    int                                 m_temp_retract_last_band { -1 };
    std::string                         apply_temp_retract_grid_layer(const Print &print, double print_z);
    std::string                         apply_temp_retract_grid_object(const Print &print, const PrintObject &object);
    std::string                         reset_temp_retract_grid_first_layer(const Print &print);
    std::string                         restore_temp_retract_grid_retraction(const Print &print);
    // scaled G-code resolution
    double                              m_scaled_resolution;
    GCodeWriter                         m_writer;

    struct PlaceholderParserIntegration {
        void reset();
        void init(const GCodeWriter &config);
        void update_from_gcodewriter(const GCodeWriter &writer);
        void validate_output_vector_variables();

        PlaceholderParser                   parser;
        // For random number generator etc.
        PlaceholderParser::ContextData      context;
        // Collection of templates, on which the placeholder substitution failed.
        std::map<std::string, std::string>  failed_templates;
        // Input/output from/to custom G-code block, for returning position, retraction etc.
        DynamicConfig                       output_config;
        ConfigOptionFloats                 *opt_position { nullptr };
        ConfigOptionFloat                  *opt_zhop { nullptr };
        ConfigOptionFloats                 *opt_e_position { nullptr };
        ConfigOptionFloats                 *opt_e_retracted { nullptr };
        ConfigOptionFloats                 *opt_e_restart_extra { nullptr };
        ConfigOptionFloats                 *opt_extruded_volume { nullptr };
        ConfigOptionFloats                 *opt_extruded_weight { nullptr };
        ConfigOptionFloat                  *opt_extruded_volume_total { nullptr };
        ConfigOptionFloat                  *opt_extruded_weight_total { nullptr };
        // Caches of the data passed to the script.
        size_t                              num_extruders;
        std::vector<double>                 position;
        std::vector<double>                 e_position;
        std::vector<double>                 e_retracted;
        std::vector<double>                 e_restart_extra;
    } m_placeholder_parser_integration;

    OozePrevention                      m_ooze_prevention;
    Wipe                                m_wipe;
    AvoidCrossingPerimeters             m_avoid_crossing_perimeters;
    RetractWhenCrossingPerimeters       m_retract_when_crossing_perimeters;
    bool                                m_enable_loop_clipping;
    //resonance avoidance
    bool                                m_resonance_avoidance; 
    // If enabled, the G-code generator will put following comments at the ends
    // of the G-code lines: _EXTRUDE_SET_SPEED, _WIPE, _OVERHANG_FAN_START, _OVERHANG_FAN_END
    // Those comments are received and consumed (removed from the G-code) by the CoolingBuffer.pm Perl module.
    bool                                m_enable_cooling_markers;
    
    bool m_enable_exclude_object;
    std::vector<size_t> m_label_objects_ids;
    // Object label names by instance, built on first use from the ids assign_object_and_instance_ids() assigns.
    std::unordered_map<const PrintInstance*, std::string> m_instance_names;
    const std::string& instance_name(const PrintInstance &instance);
    std::string _encode_label_ids_to_base64(std::vector<size_t> ids);
    // ORCA: Add support for role based fan speed control
    std::array<bool, ExtrusionRole::erCount> m_is_role_based_fan_on;
    std::array<int, ExtrusionRole::erCount>  m_role_based_fan_marker_layer;
    // EDGE: the extruder (filament) each open role fan region was started with; a tool change starts it afresh.
    std::array<int, ExtrusionRole::erCount>  m_role_based_fan_marker_extruder;
    // Markers for the Pressure Equalizer to recognize the extrusion type.
    // The Pressure Equalizer removes the markers from the final G-code.
    bool                                m_enable_extrusion_role_markers;
    // Keeps track of the last extrusion role passed to the processor
    ExtrusionRole                       m_last_processor_extrusion_role;
    // How many times will change_layer() be called?
    // change_layer() will update the progress bar.
    unsigned int                        m_layer_count;
    // Progress bar indicator. Increments from -1 up to layer_count.
    int                                 m_layer_index;
    // Current layer processed. In sequential printing mode, only a single copy will be printed.
    // In non-sequential mode, all its copies will be printed.
    const Layer*                        m_layer;
    // m_layer is an object layer and it is being printed over raft surface.
    bool                                m_object_layer_over_raft;
    //double                              m_volumetric_speed;
    // Support for the extrusion role markers. Which marker is active?
    ExtrusionRole                       m_last_extrusion_role;
    // To ignore gapfill role for retract_lift_enforce
    ExtrusionRole                       m_last_notgapfill_extrusion_role;
    // Support for G-Code Processor
    float                               m_last_height{ 0.0f };
    float                               m_last_layer_z{ 0.0f };
    // ZAA (Z contouring): true while the writer Z is still wherever the last contoured path left
    // it. Nothing acts on the ZAA Z-reset unless contouring actually happened, so a build with
    // zaa_enabled off emits byte-identical G-code.
    bool                                m_zaa_z_dirty{ false };
    float                               m_max_layer_z{ 0.0f };
    // Filament mass (g) printed up to the previous layer change, for curr_layer_mass.
    double                              m_last_layer_accumulated_mass{ 0.0 };
    float                               m_last_width{ 0.0f };

    // SM_Orca
    float                               m_next_wipe_x {0.0f};
    float                               m_next_wipe_y {0.0f};
#if ENABLE_GCODE_VIEWER_DATA_CHECKING
    double                              m_last_mm3_per_mm;
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

    // Always check gcode placeholders when building in debug mode.
#if !defined(NDEBUG)
#define ORCA_CHECK_GCODE_PLACEHOLDERS 1
#endif
    
#if ORCA_CHECK_GCODE_PLACEHOLDERS
    std::map<std::string, std::vector<std::string>> m_placeholder_error_messages;
#endif

    Point                               m_last_pos;
    bool                                m_last_pos_defined;

    std::unique_ptr<CoolingBuffer>                 m_cooling_buffer;
    // Edge (consistent layer time): park candidates' obstacles, built on the first wait of an export.
    std::unique_ptr<MinLayerTimePause::Sites>      m_min_layer_pause_sites;
    // After CoolingBuffer / before FanMover. Null when mode is Off (streaming, no extra buffer).
    std::unique_ptr<LayerTimeSpeedSmoothingFilter> m_layer_time_speed_smoothing;
    // True while a layer pipeline runs: the G-code generated then goes through that stage, the rest straight to the file.
    bool                                           m_in_layer_pipeline { false };
    std::unique_ptr<SpiralVase>                    m_spiral_vase;
    // Edge (consistent layer time): see consistent_layer_time_target(). Set in _do_export before the CoolingBuffer.
    float                                          m_consistent_layer_time_target { 0.f };
    bool                                           m_consistent_layer_time_auto { false };
    float                                          m_consistent_layer_time_floor { 0.f };
    // consistent_layer_time_wait_target(): above 0 only where the mode does not act but short layers still wait.
    float                                          m_consistent_layer_time_wait_target { 0.f };
    // PR 7 (task B): the last layer ended with the mode's own G-code (CLT_ONLY tags), so the next layer change's retract
    // and wipe happen where that G-code left the head (over the time tower or the park spot): the mode's own too.
    bool                                           m_clt_only_tail { false };

    std::unique_ptr<PressureEqualizer>  m_pressure_equalizer;
    
    std::unique_ptr<AdaptivePAProcessor>      m_pa_processor;
    // True while a layer pipeline that ends in the AdaptivePAProcessor filter is running.
    bool                                      m_pa_reset_in_band { false };

    std::unique_ptr<WipeTowerIntegration> m_wipe_tower;
    // Per-object prime towers: the plate asks for them (Print::object_towers_requested()). enable_prime_tower is then on
    // for the whole plate (normalize_fdm_2 kept it), but only the blocks printing beside a tower have one.
    bool                                  m_object_tower_plate { false };
    // What enable_prime_tower means to the tool change code: a tower takes the changes. On a plate with per-object
    // towers, only while a copy's tower is printing (m_wipe_tower set); otherwise the config value, as before.
    bool                                  prime_tower_takes_changes() const
    {
        return m_object_tower_plate ? m_wipe_tower != nullptr : m_config.enable_prime_tower.value;
    }

    std::unique_ptr<SmallAreaInfillFlowCompensator> m_small_area_infill_flow_compensator;
    
    // Heights (print_z) at which each grouped skirt has already been extruded.
    std::vector<std::vector<coordf_t>>   m_skirt_group_done;
    // Dual-nozzle printers (BrimSkirtReach.hpp); empty on every other printer, and then none of this does anything.
    NozzleReach                          m_nozzle_reach;
    // Per skirt group: what the skirt is cut to from the first layer on that its nozzle does not reach. Kept for the
    // layers above, so a skirt of several layers never prints past the end of the layer below.
    std::vector<std::optional<Polygons>> m_skirt_group_cut;
    // Per skirt group: the filament that lays it on the layer being printed when the one whose turn it is does not reach
    // all of it, else -1.
    std::vector<int>                     m_skirt_group_filament;
    // For the notices: the objects whose brims were cut and the nozzles (0-based) that laid them, and the skirts' nozzles.
    std::vector<ObjectID>                m_cut_brim_objects;
    std::set<int>                        m_cut_brim_nozzles;
    std::set<int>                        m_cut_skirt_nozzles;
    // Has the brim been extruded already? Brim is being extruded only for the first object of a multi-object print.
    bool                                m_brim_done;
    // Flag indicating whether the nozzle temperature changes from 1st to 2nd layer were performed.
    bool                                m_second_layer_things_done;
    // EdgeSlicer print modes: the effective mode of the print being exported (Print::print_mode()), Multi otherwise.
    PrintModeState                      m_print_mode;
    // Mixed first slab: per filament (0-based), the print_z of the highest layer its bed slab is extruded on. Empty on
    // every plate without a bed slab, which keeps all of the first layer logic as it was.
    std::map<unsigned int, double>      m_bed_slab_top_z;
    // Filaments whose layer-change temperature switch waits for their bed slab, and the bed's.
    std::set<unsigned int>              m_nozzle_temp_transition_done;
    bool                                m_bed_temp_transition_done { false };
    // Mixed first slab (review S3): per filament, the G-code layers (1-based, counted by the layer change tag as the
    // processor counts them) after the first on which it is still in its first layer phase. The processor's tool
    // change pre-heat reads it. Empty without a bed slab.
    std::map<unsigned int, std::set<unsigned int>> m_first_layer_phase_gcode_layers;
    unsigned int                        m_gcode_layer_count { 0 };
    // Index of a last object copy extruded.
    std::pair<const PrintObject*, Point> m_last_obj_copy;

    int m_timelapse_warning_code = 0;
    // The sparse infill of this export that makes the printer vibrate; read-only on the G-code. Fed by _extrude().
    InfillVibrationCheck m_infill_vibration;
    bool m_support_traditional_timelapse = true;
    // BBS: this export gets Bambu's idle-nozzle pre-cooling (GCode/PreCoolingInjector); set in _do_export.
    bool m_pre_cooling_markers = false;
    // BBL timelapse on a dual-nozzle machine: the (logical, 0-based) extruder that takes the
    // per-layer photo, BambuStudio's ToolOrdering::get_most_used_extruder(). Set at the start of
    // every process_layers() run; 0 whenever the plate has no nozzle grouping.
    int m_timelapse_photo_extruder = 0;
    int timelapse_extruder_of_filament(int filament_id) const;
    int timelapse_physical_extruder(int extruder_id) const;

    // BambuStudio's timelapse position picker (GCode/TimelapsePosPicker): the safe spot the
    // time_lapse_gcode hands the firmware (M9711 U/V), so both nozzles of a dual-nozzle machine
    // are photographed the same way. Initialised at the start of every export.
    TimelapsePosPicker m_timelapse_pos_picker;
    // Whether time_lapse_gcode names the picker's results (set once per export).
    bool               m_timelapse_uses_pos{ false };
    bool               m_timelapse_uses_clear_to_x0{ false };
    // Objects printed so far in a print-by-object export, the current one last (BambuStudio's
    // m_printed_objects); the picker keeps clear of the finished ones.
    std::vector<const PrintObject*> m_printed_objects;

    // BambuStudio 2.8 farthest-point timelapse (machine option farthest_point_timelapse, traditional
    // mode, non-i3): take the photo where the layer reaches farthest from the camera.
    struct FarthestPointTimelapseContext {
        // Whether farthest-point timelapse is active for this layer
        bool    enabled{false};
        // The farthest extrusion point from camera (0,0) in global scaled coordinates (includes inst.shift)
        Point   farthest_point{0, 0};
        // farthest_point in mm (the frame of point_to_gcode() without the extruder offset)
        Vec2d   farthest_gcode_pos{0, 0};
        // Extruder index (0-based) that prints the farthest point
        int     farthest_extruder_id{0};
        // Whether the farthest point is printed by the photo head (the most used extruder)
        bool    farthest_is_photo_head{false};
        // Whether the photo has already been inserted on this layer (inline or at a tool change)
        bool    inserted_this_layer{false};
        // The photo head: m_timelapse_photo_extruder
        int     most_used_extruder{0};
    };
    FarthestPointTimelapseContext m_farthest_point_timelapse;
    void compute_farthest_point(const std::vector<LayerToPrint> &layers, const LayerTools &layer_tools,
                                const std::map<std::pair<const SupportLayer *, ExtrusionRole>, unsigned int> &support_filaments);

    struct TimelapseGCodeResult {
        std::string gcode;
        Point       safe_pos{DefaultTimelapsePos};
    };
    // BambuStudio's generate_timelapse_gcode: expands time_lapse_gcode for the active filament, with
    // the picked safe position (none when skip_pos_pick: the inline farthest-point photo). curr_filament >= 0
    // names the filament the photo is taken for when the writer has not switched to it yet (a tool change).
    TimelapseGCodeResult generate_timelapse_gcode(const Print &print, coordf_t print_z, int photo_extruder, bool skip_pos_pick = false,
                                                  int curr_filament = -1);
    // Orca #16680: the time_lapse_gcode placeholders (layer, extruders, safe spot) for every printer.
    // The picker runs when always_pick or when the template names its results. Requires an active filament.
    DynamicConfig timelapse_gcode_config(const Print &print, coordf_t print_z, int photo_extruder, bool skip_pos_pick,
                                         bool always_pick, Point *safe_pos = nullptr, int curr_filament = -1);
    // Inline farthest-point photo: called with the end point of every extrusion move.
    void check_and_insert_inline_timelapse(std::string &gcode, const Point &endpoint_scaled);

    bool m_silent_time_estimator_enabled;

    // Processor
    GCodeProcessor m_processor;

    //some post-processing on the file, with their data class
    std::unique_ptr<FanMover> m_fan_mover;

    // BBS
    Print* m_curr_print = nullptr;
    // OrcaSlicer #17335: the layers of every object below the layer being exported, which needs_retraction() searches for
    // overhangs a travel crosses: collected once per z range rather than once per travel.
    struct OverhangLayersCache
    {
        bool                     valid = false;
        float                    z_min = 0.f;
        float                    z_max = 0.f;
        std::vector<size_t>      idx_of_object_sorted;
        // Of each object, sorted by the area of their overhangs' bounding box, largest first.
        std::vector<LayerPtrs>   layers_of_objects;
        std::vector<BoundingBox> boundingBox_for_objects;
        VecOfPoints              objects_instances_shift;
    } m_overhang_layers_cache;
    unsigned int m_toolchange_count;
    // Neutral object blocks (Bambu label blocks, GCodeWriter::set_neutral_object_blocks()): the tool changes above this
    // print Z are written outside the blocks, the others stay in the block of the object that is printing.
    double m_tool_changes_outside_blocks_above_z { std::numeric_limits<double>::lowest() };
    void plan_sequential_object_blocks(const Print &print, const PrintObject &object, bool has_own_tower, const ToolOrdering &tool_ordering,
                                       const std::vector<LayerToPrint> &layers);
    // BBS (new_extruder_retracted_length): the retraction each extruder was left with when the head last
    // switched away from it, by logical extruder (filament_map - 1), as Bambu Studio's per-extruder retraction
    // state on its (single-extruder-multi-material) H2C / H2D profiles. Tracked here for the change_filament
    // template only; the writer's own retract / unretract bookkeeping is unchanged. Not on the printers of
    // track_retraction_per_path(), where the writer itself knows.
    std::vector<double> m_parked_retracted;
    double incoming_extruder_retracted_length(int previous_filament, unsigned int new_filament);
    void track_retraction_per_path();
    // Ultra (H2C 3MF schema): the order filaments were entered, and the logical nozzle each
    // entry ran on. BambuStudio records these on GCode and copies them to GCodeProcessorResult
    // for Metadata/filament_sequence.json; the H2C reads the nozzle order from there.
    std::vector<unsigned int> m_filament_change_sequence;
    std::vector<unsigned int> m_nozzle_change_sequence;
    // Records one filament entry. -1 nozzle id == "no dynamic nozzle map", as in BBS's
    // NOZZLE_ID_FOR_GCODE macro.
    void record_filament_change(unsigned int filament_id);
    // Ultra (H2C rack): the in-extruder nozzle-change block emitted around a rack change.
    std::string nozzle_change_gcode(int old_filament_id, int new_filament_id, int old_nozzle_id, int new_nozzle_id, bool extruder_change) const;
    coordf_t m_nominal_z;
    bool m_need_change_layer_lift_z = false;
    // Shared tool pass (S2): the grouped layer being printed (see shared_pass_visit()). Inactive on every other layer.
    struct SharedPassLayer {
        bool   active  = false; // the layer prints several member Zs
        bool   pending = false; // the next travel starts a visit: up, level, down to m_nominal_z
        double safe_z  = 0.;    // the group top, z_offset and z hop included
        bool   after_change = false; // S3 review (a): a tool change without a tower ran; the next visit travels higher
    } m_shared_pass_layer;
    // Edge: the first layer calibration (Calib_First_Layer, FirstLayerTest.hpp). Each square of the grid prints its only
    // layer at its own Z offset. The squares are visits of the shared tool pass above: up, level, down. Off (and without any
    // effect) on every other print.
    struct FirstLayerTestPrint {
        bool   on      = false;
        bool   entered = false; // the first object of the first layer was reached, from wherever the start G-code left the head
        double safe_z  = 0.;    // of the travels, offsets included
        std::map<const PrintObject*, double> dz; // of the squares
    } m_first_layer_test;
    // Tools primed in the model instead of on a prime tower (PrimeIntoModel.hpp): what the export measures of it. Off (and
    // without any effect) on every other print.
    struct PrimeIntoModelCount {
        bool                   active    = false;
        double                 need      = 0.;           // mm3 per tool change
        std::set<unsigned int> used;
        size_t                 changes   = 0;            // that need priming
        size_t                 primed    = 0;            // of them, those that got it before the first visible line
        size_t                 lost_to_exclude_object = 0; // of the others, those that "Exclude objects" kept from it
        bool                   pending   = false;        // the tool in use was changed to and printed no visible line yet
        double                 start     = 0.;           // pending: what the tool had extruded at the change, mm3
        double                 planned   = 0.;           // pending: what was marked for it, mm3
        bool                   limited   = false;        // pending: "Exclude objects" kept it from enough
    } m_prime_into_model;
    // A tool change is written (`gcode`): count it, unless the printer primes the tool at it, and wait for its first lines.
    void prime_into_model_tool_change(unsigned int filament, const std::string &gcode);
    // Before a line of `role`. At the first visible one after a tool change: measures what came out of the tool until then.
    // Returns a comment for the G-code, or nothing.
    std::string prime_into_model_measure(ExtrusionRole role);
    // The slicing notice: the plate is refused, or how many changes got too little.
    void prime_into_model_notice(Print &print);
    // Reads the test from the print's calibration parameters. Throws a SlicingError when the plate, the process or an offset
    // is not what the test allows. Called when m_config.z_offset holds the filament's Z offset too.
    void prepare_first_layer_test(Print &print, const std::vector<const PrintInstance*> &ordering, unsigned int first_filament);
    // The object's visit on the test's first two layers.
    void first_layer_test_visit(const PrintObject &object, double print_z);
    // S3 review (a): the least clearance over the group top for the first travel after a tool change without a tower.
    static constexpr double SharedPassChangeClearance = 3.;
    // The group top (z_offset included) of the layer printed last when it was a grouped one, else 0 (S2 review (f): the
    // final purge's no-drop unload).
    double m_shared_pass_last_top = 0.;
    int m_start_gcode_filament = -1;

    // Bambu two-extruder printers (H2D/H2C/X2D). A nozzle keeps the last filament loaded into it while
    // the other extruder prints, so a change back into it has to purge THAT filament, which is what
    // Bambu Studio's switch_to_nozzle() does (GCode.cpp:8180). Key: nozzle_key_for_filament().
    std::map<int, int> m_filament_in_nozzle;
    // U1 multiACE: the tool each head printed last, for the ACE_SET_PURGE flush lengths (GCode/MultiAcePurge.hpp).
    MultiAcePurge::Tracker m_multiace_purge;
    // The nozzle a filament prints from: the logical nozzle id on a rack machine (H2C), else the
    // 1-based extruder from filament_map; -1 on a printer with one extruder.
    int  nozzle_key_for_filament(int filament_id) const;
    // The logical (0-based) extruder a filament is assigned to, -1 when there is only one.
    int  logical_extruder_for_filament(int filament_id) const;
    // M104/M109 T on a Bambu two-extruder printer names the PHYSICAL extruder (the start template's
    // "T{filament_map[..] % 2}", the end G-code's T0/T1, Bambu Studio's pre-cool lines), never a
    // filament slot. Returns filament_id unchanged on every other printer.
    int  temperature_tool_for_filament(int filament_id) const;
    bool is_bbl_multi_extruder() const;
    void note_filament_loaded(int filament_id);
    // Purge volume for a change old -> new onto another nozzle (the other extruder, or another nozzle
    // of the same extruder's rack): the flush from the filament the target nozzle still holds, 0 when
    // it holds nothing or already holds the new filament.
    // Returns false (and leaves volume alone) when old and new share a nozzle.
    bool cross_extruder_flush_volume(int old_filament_id, int new_filament_id, float &volume) const;
    // hotend_as_extruder (H3C): the flush into the next filament's own rack hotend (0 when it is empty or holds it).
    float hotend_flush_volume(int new_filament_id) const;

    std::set<unsigned int>                  m_initial_layer_extruders;
    // BBS
    int get_bed_temperature(const int extruder_id, const bool is_first_layer, const BedType bed_type) const;
    // BBS: max bed temperature over the first layer's filaments (Orca #16770), so that the bed accommodates
    // the highest-temperature filament of a compatible mixed first layer (e.g. PLA + TPU).
    int get_bed_temperature_max(const Print& print, const bool is_first_layer) const;

    struct OverhangRampPath;
    std::string _extrude(const ExtrusionPath &path, const std::string &path_description = "", double speed = -1,
                         const OverhangRampPath *ramp = nullptr);
    // The speeds and the flow a path prints with (path_speed()), as _extrude_moves() writes them.
    struct PathSpeed
    {
        double                      speed { 0. };                 // mm/s, the path's own speed after every cap
        const char                 *setting { nullptr };          // the option it was read from, for the feedrate guard
        bool                        was_invalid { false };        // that option held no usable speed
        double                      mm3_per_mm { 0. };
        double                      e_per_mm { 0. };
        double                      filament_max_volumetric_speed { 0. };
        bool                        variable { false };           // laid point by point, at the speeds of `points`
        bool                        overhang_fan_active { false };
        std::vector<ProcessedPoint> points;                       // a point's speed and overlap are those of the move leaving it
    };
    PathSpeed   path_speed(const ExtrusionPath &path, double speed, const HeightSlowdown &height_slowdown);
    std::string _extrude_moves(std::string gcode, const ExtrusionPath &path, const std::string &description, const PathSpeed &path_speed,
                               unsigned int acceleration_i, const OverhangRampPath *ramp, unsigned int path_acceleration,
                               bool ramp_changed_acceleration);
    // Acceleration near overhangs (overhang_ramp_acceleration): one path of an outer wall, with its speeds decided before
    // the wall is written and the zones of the lower acceleration cut into its moves.
    struct OverhangRampPath
    {
        PathSpeed         speed;
        unsigned int      acceleration { 0 }; // mm/s^2, in the zones; a path with a lower one keeps its own
        std::vector<char> in_zone;            // per move; a single entry is for the whole path
        std::vector<double> cut_off;          // per move, mm from its end to the end of the move it was cut from
        Points            points;             // a constant-speed path the zones cut: laid as straight moves over these
        bool              restate { false };  // write the acceleration even if the writer thinks it is in force
        bool              last { false };     // the wall ends here: back to the path's own acceleration
    };
    // One entry per path, `speeds` as passed to _extrude(); empty when the setting is off or does not apply.
    std::vector<OverhangRampPath> plan_overhang_ramp(const std::vector<const ExtrusionPath *> &paths, const std::vector<double> &speeds,
                                                     bool closed);
    // The Z of a scarf joint's path where it has risen by z_ratio of the layer height.
    double      sloped_path_z(const ExtrusionPathSloped &path, double z_ratio) const;
    bool _needSAFC(const ExtrusionPath &path);

    // The acceleration of first-layer travels: Bambu Studio 2.9.1's initial_layer_travel_acceleration when it is set
    // (> 0), else Orca's first_layer_travel_acceleration (absolute or % of the travel acceleration), else 0 (the caller
    // keeps the initial layer acceleration). Defined after process_flow_value.
    double first_layer_travel_acceleration_override() const;

    // Bambu Studio 02.09.01.70 GCode::slowDownByHeight: the limits for this path at the current layer's print_z,
    // from the process variant of the current filament (Bambu's NOZZLE_CONFIG).
    HeightSlowdown height_slowdown_for(const ExtrusionPath &path);
    // Set by _extrude() around the travel to a slowed-down path's first point; travel_to() caps the travel
    // acceleration (and, off Bambu Lab printers, the travel jerk) by it, as Bambu caps m_travel_accelerations.
    HeightSlowdown m_height_slowdown_travel;

    // Snapmaker: flow variant — read a process-domain vector option
    template<typename VectorOption>
    auto process_flow_value(const VectorOption &opt) const -> decltype(opt.get_at(0))
    {
        // The slot is resolved once per export (m_filament_flow.process_config_idx); the same
        // slot get_value_at(m_config, opt, ConfigFlowDomain::Process, id) picks.
        // Per-nozzle process P1: an option of the extruder-slot layout's length reads the filament's
        // extruder slot when process_extruder_values is set (process_config_idx).
        return opt.get_at(m_filament_flow.process_config_idx_for(m_config, opt.values.size(),
                                                                 m_writer.extruder() != nullptr ? m_writer.extruder()->id() : 0));
    }

    void print_machine_envelope(GCodeOutputStream &file, Print &print);
    void _print_first_layer_bed_temperature(GCodeOutputStream &file, Print &print, const std::string &gcode, bool wait);
    void _print_first_layer_extruder_temperatures(GCodeOutputStream &file, Print &print, const std::string &gcode, unsigned int first_printing_extruder_id, bool wait);
    // On the first printing layer. This flag triggers first layer speeds.
    //BBS
    bool    on_first_layer() const { return m_layer != nullptr && m_layer->id() == 0 && abs(m_layer->bottom_z()) < EPSILON; }
    // Mixed nozzle sizes, first slab (owner go 2026-12-02): a bed slab is extruded on a later layer, but its extrusion reaches
    // down to the bed, so it takes the first layer speed, acceleration and jerk. Only plates that plan a bed slab
    // (m_bed_slab_top_z not empty); a bridge is never one.
    bool    path_touches_bed(const ExtrusionPath &path) const {
        return ! m_bed_slab_top_z.empty() && m_layer != nullptr && m_layer->id() > 0 && ! is_bridge(path.role()) &&
               m_layer->print_z - path.height <= EPSILON;
    }
    bool    first_layer_path(const ExtrusionPath &path) const { return this->on_first_layer() || this->path_touches_bed(path); }
    // Whether a filament still prints its first layer: on layer 0, or up to and including the layer its bed slab is
    // extruded on. Its first layer nozzle temperature holds until then, and the bed's until no filament is in it.
    bool    filament_in_first_layer_phase(unsigned int filament_id) const;
    bool    any_filament_in_first_layer_phase() const;
    int layer_id() const {
        if (m_layer == nullptr)
            return -1;
        return m_layer->id();
    }
    // To control print speed of 1st object layer over raft interface.
    bool                                object_layer_over_raft() const { return m_object_layer_over_raft; }

    friend ObjectByExtruder& object_by_extruder(
        std::map<unsigned int, std::vector<ObjectByExtruder>> &by_extruder,
        unsigned int                                           extruder_id,
        size_t                                                 object_idx,
        size_t                                                 num_objects);
    friend std::vector<ObjectByExtruder::Island>& object_islands_by_extruder(
        std::map<unsigned int, std::vector<ObjectByExtruder>>  &by_extruder,
        unsigned int                                            extruder_id,
        size_t                                                  object_idx,
        size_t                                                  num_objects,
        size_t                                                  num_islands);

    friend class OozePrevention;
    friend class Wipe;
    friend class WipeTowerIntegration;
    friend class PressureEqualizer;
    friend class Print;
    // tests/fff_print/test_wipe_tower_data.cpp: collect_layers_to_print(object, warn, tower).
    friend struct WipeTowerDataTestAccess;
    friend class SmallAreaInfillFlowCompensator;
};

std::vector<const PrintInstance*> sort_object_instances_by_model_order(const Print& print, bool init_order = false);
// Printed by layer: the order in which every tool visits the copies on every layer.
std::vector<const PrintInstance*> print_object_instances_by_layer(const Print& print);

// The overhang data ExtrusionQualityEstimator needs for the object layers in `layers` that process_layer() prepares it
// for, computed ahead of the generator. `overhang_fan`: the overhang fan can switch on (Orca #14788), which
// prepares every layer with extrusions.
std::vector<PrecomputedOverhangLayer> precompute_overhang_layers(const std::vector<GCode::LayerToPrint> &layers, bool overhang_fan = false);

}

#endif
