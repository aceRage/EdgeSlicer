#ifndef slic3r_GCodeProcessor_hpp_
#define slic3r_GCodeProcessor_hpp_

#include "libslic3r/GCodeReader.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/ExtrusionEntity.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/CustomGCode.hpp"
#include "LayerTimeSpread.hpp"

#include <cstdint>
#include <array>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <string>
#include <string_view>
#include <optional>
#include <utility>

namespace Slic3r {

class Print;

// For a filament whose density is not set, in g/cm³.
inline constexpr float DEFAULT_FILAMENT_DENSITY = 1.245f;
namespace PreCooling { struct Plan; }

// Ultra: Bambu machine start/end/change gcode emits reserved T<n> markers (n > 254) that are NOT tool
// changes and cost no print time: T255, T1000/T1001 (mech-sweep / hotend-type detection), T1100, and the
// AMS pull-back sentinels T65279 (0xFEFF) / T65535 (0xFFFF). The time estimator, the M104 post-processor,
// and the cooling buffer must treat these as no-ops instead of flagging "invalid toolchange".
inline bool is_bbl_special_tool_command(int tool_number)
{
    switch (tool_number) {
    case 255: case 1000: case 1001: case 1100: case 65279: case 65535: return true;
    default: return false;
    }
}

// slice warnings enum strings
#define NOZZLE_HRC_CHECKER                                          "the_actual_nozzle_hrc_smaller_than_the_required_nozzle_hrc"
#define BED_TEMP_TOO_HIGH_THAN_FILAMENT                             "bed_temperature_too_high_than_filament"
#define NOT_SUPPORT_TRADITIONAL_TIMELAPSE                           "not_support_traditional_timelapse"
#define NOT_GENERATE_TIMELAPSE                                      "not_generate_timelapse"
#define LONG_RETRACTION_WHEN_CUT                                    "activate_long_retraction_when_cut"

    enum class EMoveType : unsigned char
    {
        Noop,
        Retract,
        Unretract,
        Seam,
        Tool_change,
        Color_change,
        Pause_Print,
        Custom_GCode,
        Travel,
        Wipe,
        Extrude,
        Count
    };

    struct PrintEstimatedStatistics
    {
        enum class ETimeMode : unsigned char
        {
            Normal,
            Stealth,
            Count
        };

        struct Mode
        {
            float time;
            float prepare_time;
            std::vector<std::pair<CustomGCode::Type, std::pair<float, float>>> custom_gcode_times;
            // EDGE (libvgcode stage 1): the time machine no longer accumulates these tables (OrcaSlicer #10735
            // removed them). GCodeProcessor::finalize() recomputes them from the per-move times
            // (MoveVertex::time) with the old semantics, for the legend, the layer slider and slice_info.
            std::vector<std::pair<EMoveType, float>> moves_times;
            std::vector<std::pair<ExtrusionRole, float>> roles_times;
            std::vector<float> layers_times;

            void reset() {
                time = 0.0f;
                prepare_time = 0.0f;
                custom_gcode_times.clear();
                custom_gcode_times.shrink_to_fit();
                moves_times.clear();
                moves_times.shrink_to_fit();
                roles_times.clear();
                roles_times.shrink_to_fit();
                layers_times.clear();
                layers_times.shrink_to_fit();
            }
        };

        std::vector<double>                                 volumes_per_color_change;
        std::map<size_t, double>                            model_volumes_per_extruder;
        std::map<size_t, double>                            wipe_tower_volumes_per_extruder;
        std::map<size_t, double>                            support_volumes_per_extruder;
        std::map<size_t, double>                            total_volumes_per_extruder;
        //BBS: the flush amount of every filament
        std::map<size_t, double>                            flush_per_filament;
        std::map<ExtrusionRole, std::pair<double, double>>  used_filaments_per_role;

        std::array<Mode, static_cast<size_t>(ETimeMode::Count)> modes;
        unsigned int                                        total_filamentchanges;

        PrintEstimatedStatistics() { reset(); }

        void reset() {
            for (auto m : modes) {
                m.reset();
            }
            volumes_per_color_change.clear();
            volumes_per_color_change.shrink_to_fit();
            wipe_tower_volumes_per_extruder.clear();
            model_volumes_per_extruder.clear();
            support_volumes_per_extruder.clear();
            total_volumes_per_extruder.clear();
            flush_per_filament.clear();
            used_filaments_per_role.clear();
            total_filamentchanges = 0;
        }
    };

    struct ConflictResult
    {
        std::string        _objName1;
        std::string        _objName2;
        double             _height;
        const void *_obj1; // nullptr means wipe tower
        const void *_obj2;
        int                layer = -1;
        ConflictResult(const std::string &objName1, const std::string &objName2, double height, const void *obj1, const void *obj2)
            : _objName1(objName1), _objName2(objName2), _height(height), _obj1(obj1), _obj2(obj2)
        {}
        ConflictResult() = default;
    };

    struct BedMatchResult
    {
        bool match;
        std::string bed_type_name;
        int extruder_id;
        BedMatchResult():match(true),bed_type_name(""),extruder_id(-1) {}
        BedMatchResult(bool _match,const std::string& _bed_type_name="",int _extruder_id=-1)
            :match(_match),bed_type_name(_bed_type_name),extruder_id(_extruder_id)
        {}
    };

    using ConflictResultOpt = std::optional<ConflictResult>;

    struct GCodeProcessorResult
    {
        ConflictResultOpt conflict_result;
        BedMatchResult  bed_match_result;

        struct SettingsIds
        {
            std::string print;
            std::vector<std::string> filament;
            std::string printer;

            void reset() {
                print.clear();
                filament.clear();
                printer.clear();
            }
        };

        struct MoveVertex
        {
            unsigned int gcode_id{ 0 };
            EMoveType type{ EMoveType::Noop };
            ExtrusionRole extrusion_role{ erNone };
            unsigned char extruder_id{ 0 };
            unsigned char cp_color_id{ 0 };
            Vec3f position{ Vec3f::Zero() }; // mm
            float delta_extruder{ 0.0f }; // mm
            float feedrate{ 0.0f }; // mm/s
            // Planner (actual) speed at the end of this move, from the Normal time machine. OrcaSlicer #10735.
            float actual_feedrate{ 0.0f }; // mm/s
            float width{ 0.0f }; // mm
            float height{ 0.0f }; // mm
            float mm3_per_mm{ 0.0f };
            float travel_dist{ 0.0f }; // mm
            float fan_speed{ 0.0f }; // percentage
            float temperature{ 0.0f }; // Celsius degrees
            // EDGE (libvgcode stage 3, OrcaSlicer #11673 / #13169): preview-only values for the Pressure
            // advance, Acceleration and Jerk views. The last M900 K / M572 S / SET_PRESSURE_ADVANCE
            // ADVANCE= value, and the Normal-mode acceleration (mm/s^2) and axis jerk (mm/s) the time
            // machine applies to this move. Nothing in the G-code output reads them.
            float pressure_advance{ 0.0f };
            float acceleration{ 0.0f };
            float jerk{ 0.0f };
            // This move's own duration per time estimate mode (s), including any synchronising wait
            // (G4, M400 S, tool change, ...) the time machine booked on it. OrcaSlicer #10735.
            std::array<float, static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Count)> time{ 0.0f, 0.0f };
            // 0-based layer index from the layer change tag (upstream semantics: max(1, layer counter) - 1).
            unsigned int layer_id{ 0 };
            // A vertex with no G-code line of its own: a segment of a G2/G3 arc, or (when enabled) an
            // actual-speed profile point. OrcaSlicer #10735.
            bool internal_only{ false };
            // Inside the machine start G-code (TimeBlock::Flags::prepare_stage); its travel time is kept
            // out of the per-move-type table, as the time machine did before.
            bool prepare_stage{ false };
            // EDGE: an actual-speed profile point (internal_only, no time, its extruder delta interpolated
            // for the preview). Not a piece of a G-code move: code that sums moves must skip it.
            bool actual_speed_point{ false };
            // EDGE: inside a filament change's custom G-code ("; custom gcode start" / "end") or a flush block
            // (Flush_Start_Tag). Such a move keeps the role of whatever was printed before it.
            bool custom_gcode{ false };

            float volumetric_rate() const { return feedrate * mm3_per_mm; }
            float actual_volumetric_rate() const { return actual_feedrate * mm3_per_mm; }
        };

        struct SliceWarning {
            int         level;                  // 0: normal tips, 1: warning; 2: error
            std::string msg;                    // enum string
            std::string error_code;             // error code for studio
            std::vector<std::string> params;    // extra msg info
        };

        // Orca #16291: material extruded for the plate, one object instance or one connected body of it, for their
        // centers of mass.
        struct ObjectMass
        {
            struct Sum
            {
                double mass{ 0. };
                double volume{ 0. };
                Vec3d  moment{ Vec3d::Zero() };
                // Of the mass about the origin along each axis, the sums of m x^2, m y^2 and m z^2.
                Vec3d second{ Vec3d::Zero() };

                void add(const Sum &other)
                {
                    mass += other.mass;
                    volume += other.volume;
                    moment += other.moment;
                    second += other.second;
                }
            };
            // Everything printed up to each layer id, the plate's with brim, raft and supports, and the box it fills.
            std::vector<Sum> printed_up_to_layer;
            BoundingBoxf3    box;
            // Of an object, whether it is an assembly.
            bool assembly{ false };

            Sum  total() const { return printed_up_to_layer.empty() ? Sum{} : printed_up_to_layer.back(); }
            void add(const Sum &sum, const BoundingBoxf3 &extent, size_t layer);
        };

        std::string filename;
        unsigned int id;
        std::vector<MoveVertex> moves;
        ObjectMass plate_mass;
        // One per object instance, and one per connected body of the instances of several, when the sliced objects were at hand.
        std::vector<ObjectMass> object_masses;
        std::vector<ObjectMass> body_masses;
        // One per object instance, of its supports and raft.
        std::vector<ObjectMass> support_masses;
        // Positions of ends of lines of the final G-code this->filename after TimeProcessor::post_process() finalizes the G-code.
        std::vector<size_t> lines_ends;
        // Low RAM mode (tests/design_low_memory_slicing.md, T2): true while moves and lines_ends were dropped to save
        // memory on a plate that is not shown. The rest of the result (statistics, warnings, conflicts) is kept, and
        // Print::reload_gcode_moves() reads the two back from this->filename. Code that takes empty moves to mean
        // "not sliced" must check has_slice_moves() instead.
        bool moves_released{ false };
        bool has_slice_moves() const { return !moves.empty() || moves_released; }
        // Drops moves and lines_ends and sets moves_released, when there are moves to drop. True if it dropped them.
        bool release_moves();
        Pointfs printable_area;
        //BBS: add bed exclude area
        Pointfs bed_exclude_area;
        //BBS: add toolpath_outside
        bool toolpath_outside;
        //BBS: add object_label_enabled
        bool label_object_enabled;
        //BBS : extra retraction when change filament,experiment func
        bool long_retraction_when_cut {0};
        int timelapse_warning_code {0};
        bool support_traditional_timelapse{true};
        float printable_height;
        // Ultra (H2C 3MF schema): first-layer print time, and the order in which filaments /
        // logical nozzles were entered during the print. Ported from BambuStudio
        // GCodeProcessorResult (initial_layer_time, filament_change_sequence,
        // nozzle_change_sequence); consumed by the sliced-3MF writer.
        float initial_layer_time{0.f};
        std::vector<unsigned int> filament_change_sequence;
        std::vector<unsigned int> nozzle_change_sequence;
        // Ultra (H2C nozzle rack): per-filament physical group assignment for
        // Metadata/filament_sequence.json ("optimal_assignment"); BambuStudio
        // GCodeProcessorResult::optimal_assignment.
        std::vector<int> optimal_assignment;
        // Per-nozzle process P5: the filament (0-based) each G-code tool prints when the G-code names the tools the
        // filaments were assigned to (output_tool_filaments of filament_output_tools), empty when it names each
        // filament's own tool. The send dialog's rows follow it, so they always match the file.
        std::vector<int> output_tool_filaments;
        SettingsIds settings_ids;
        size_t extruders_count;
        bool backtrace_enabled;
        std::vector<std::string> extruder_colors;
        std::vector<float> filament_diameters;
        std::vector<int>   required_nozzle_HRC;
        std::vector<float> filament_densities;
        std::vector<float> filament_costs;
        // filament_costs are real prices: from the slicing config, or from a G-code whose CONFIG_BLOCK
        // has filament_cost. False for a G-code exported without filament prices or by another slicer;
        // filament_costs then hold no price (0) and the cost views say so instead of guessing.
        bool has_filament_costs{ false };
        // Printer preset time_cost (money per hour of print time), for the machine part of the cost.
        double time_cost{ 0. };
        bool has_time_cost{ false };
        std::vector<int> filament_vitrification_temperature;
        PrintEstimatedStatistics print_statistics;
        std::vector<CustomGCode::Item> custom_gcode_per_print_z;
        bool spiral_vase_mode{ false };
        float z_offset{ 0.0f };
        // EDGE (consistent layer time PR 6): the "; CONSISTENT_LAYER_TIME" records, one per layer (index = the moves'
        // layer_id; state None where the layer has no record), empty when the G-code has none (mode off). The
        // tolerance comes from the config (consistent_layer_time_tolerance), -1 when the G-code does not carry it.
        std::vector<ConsistentLayerTimeRecord> consistent_layer_time_records;
        float consistent_layer_time_tolerance{ -1.f };
        // EDGE (consistent layer time PR 7): the summary line after the layers (time added against the mode off).
        ConsistentLayerTimeExportSummary consistent_layer_time_summary;
        //BBS
        std::vector<SliceWarning> warnings;
        int nozzle_hrc;
        NozzleType nozzle_type;
        BedType bed_type = BedType::btCount;
#if ENABLE_GCODE_VIEWER_STATISTICS
        int64_t time{ 0 };
#endif // ENABLE_GCODE_VIEWER_STATISTICS
        void reset();

        //BBS: add mutex for protection of gcode result
        mutable std::mutex result_mutex;
        GCodeProcessorResult& operator=(const GCodeProcessorResult &other) { assign(other); return *this; }
        // Declared because the user-declared copy assignment suppresses the implicit move.
        GCodeProcessorResult& operator=(GCodeProcessorResult &&other) { assign(std::move(other)); return *this; }
        // Add a new member here, or neither assignment transfers it.
        template<class Other> void assign(Other &&other)
        {
            conflict_result = std::forward<Other>(other).conflict_result;
            bed_match_result = std::forward<Other>(other).bed_match_result;
            filename = std::forward<Other>(other).filename;
            id = std::forward<Other>(other).id;
            moves = std::forward<Other>(other).moves;
            plate_mass = std::forward<Other>(other).plate_mass;
            object_masses = std::forward<Other>(other).object_masses;
            body_masses = std::forward<Other>(other).body_masses;
            support_masses = std::forward<Other>(other).support_masses;
            lines_ends = std::forward<Other>(other).lines_ends;
            moves_released = other.moves_released;
            printable_area = std::forward<Other>(other).printable_area;
            bed_exclude_area = std::forward<Other>(other).bed_exclude_area;
            toolpath_outside = std::forward<Other>(other).toolpath_outside;
            label_object_enabled = std::forward<Other>(other).label_object_enabled;
            long_retraction_when_cut = std::forward<Other>(other).long_retraction_when_cut;
            timelapse_warning_code = std::forward<Other>(other).timelapse_warning_code;
            support_traditional_timelapse = std::forward<Other>(other).support_traditional_timelapse;
            printable_height = std::forward<Other>(other).printable_height;
            initial_layer_time = std::forward<Other>(other).initial_layer_time;
            filament_change_sequence = std::forward<Other>(other).filament_change_sequence;
            nozzle_change_sequence = std::forward<Other>(other).nozzle_change_sequence;
            optimal_assignment = std::forward<Other>(other).optimal_assignment;
            output_tool_filaments = std::forward<Other>(other).output_tool_filaments;
            settings_ids = std::forward<Other>(other).settings_ids;
            extruders_count = std::forward<Other>(other).extruders_count;
            backtrace_enabled = std::forward<Other>(other).backtrace_enabled;
            extruder_colors = std::forward<Other>(other).extruder_colors;
            filament_diameters = std::forward<Other>(other).filament_diameters;
            required_nozzle_HRC = std::forward<Other>(other).required_nozzle_HRC;
            filament_densities = std::forward<Other>(other).filament_densities;
            filament_costs = std::forward<Other>(other).filament_costs;
            has_filament_costs = other.has_filament_costs;
            time_cost = other.time_cost;
            has_time_cost = other.has_time_cost;
            filament_vitrification_temperature = std::forward<Other>(other).filament_vitrification_temperature;
            print_statistics = std::forward<Other>(other).print_statistics;
            custom_gcode_per_print_z = std::forward<Other>(other).custom_gcode_per_print_z;
            spiral_vase_mode = other.spiral_vase_mode;
            z_offset = other.z_offset;
            consistent_layer_time_records = std::forward<Other>(other).consistent_layer_time_records;
            consistent_layer_time_tolerance = other.consistent_layer_time_tolerance;
            consistent_layer_time_summary = std::forward<Other>(other).consistent_layer_time_summary;
            warnings = std::forward<Other>(other).warnings;
            nozzle_hrc = std::forward<Other>(other).nozzle_hrc;
            nozzle_type = std::forward<Other>(other).nozzle_type;
            bed_type = std::forward<Other>(other).bed_type;
#if ENABLE_GCODE_VIEWER_STATISTICS
            time = std::forward<Other>(other).time;
#endif
        }
        void  lock() const { result_mutex.lock(); }
        void  unlock() const { result_mutex.unlock(); }
    };


    class GCodeProcessor
    {
        static const std::vector<std::string> Reserved_Tags;
        static const std::vector<std::string> Reserved_Tags_compatible;
        static const std::string Flush_Start_Tag;
        static const std::string Flush_End_Tag;
        // The flush a Bambu printer's firmware does by itself (change_filament_gcode of the H2D, H2C, X2D, H2S, P2S, A2L,
        // H3C): "; VFLUSH_START", virtual moves ";VG1 E<mm> F<mm/min>" and waits "SYNC T<s>", "; VFLUSH_END".
        static const std::string VFlush_Start_Tag;
        static const std::string VFlush_End_Tag;
        static const std::string External_Purge_Tag;
    public:
        enum class ETags : unsigned char
        {
            Role,
            Wipe_Start,
            Wipe_End,
            Height,
            Width,
            Layer_Change,
            Color_Change,
            Pause_Print,
            Custom_Code,
            First_Line_M73_Placeholder,
            Last_Line_M73_Placeholder,
            Estimated_Printing_Time_Placeholder,
            Total_Layer_Number_Placeholder,
            Manual_Tool_Change,
            During_Print_Exhaust_Fan,
            Wipe_Tower_Start,
            Wipe_Tower_End,
            PA_Change,
            Print_Time_Total_Sec_Placeholder,
            Print_Time_Day_Placeholder,
            Print_Time_Hour_Placeholder,
            Print_Time_Minute_Placeholder,
            Print_Time_Sec_Placeholder,
            Used_Filament_Length_Placeholder,
            Normal_Print_Time_Placeholder,
            Silent_Print_Time_Placeholder,
            Total_Weight_Placeholder,
            Total_Cost_Placeholder,
            Total_Wipe_Tower_Cost_Placeholder,
            Total_Wipe_Tower_Filament_Placeholder,
            // EDGE (consistent layer time PR 1): the "; layer time spread:" summary line, filled by run_post_process().
            Layer_Time_Spread_Placeholder,
        };

        static const std::string& reserved_tag(ETags tag) { return s_IsBBLPrinter ? Reserved_Tags[static_cast<unsigned char>(tag)] : Reserved_Tags_compatible[static_cast<unsigned char>(tag)]; }
        // checks the given gcode for reserved tags and returns true when finding the 1st (which is returned into found_tag) 
        static bool contains_reserved_tag(const std::string& gcode, std::string& found_tag);
        // checks the given gcode for reserved tags and returns true when finding any
        // (the first max_count found tags are returned into found_tag)
        static bool contains_reserved_tags(const std::string& gcode, unsigned int max_count, std::vector<std::string>& found_tag, bool is_bbl_printer);

        static int get_gcode_last_filament(const std::string &gcode_str);
        // Returns the Z position after the given custom G-code, starting from start_z.
        // Tracks G90 (absolute) / G91 (relative) positioning: a relative Z move is a
        // delta added to the running Z, not an absolute position (Snapmaker #1083 / #1191).
        static bool get_last_z_from_gcode(const std::string& gcode_str, double& z, double start_z);
        // True when the block commands a toolhead move. Inert custom g-code (comments, M-codes,
        // E-only G1) cannot invalidate the writer position; G28, Bambu M9711 and macro calls can.
        static bool gcode_moves_toolhead(const std::string &gcode_str);

        static const float Wipe_Width;
        static const float Wipe_Height;

        // Size of the blocks the post-processing passes write the G-code in
        static constexpr size_t Output_Block_Size = 65536;

        static bool s_IsBBLPrinter;
        // Tests only: false skips the Bambu firmware flush (VFLUSH) accounting, to compare the G-code with and without it.
        static bool s_EstimateVirtualFlush;

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
        static const std::string Mm3_Per_Mm_Tag;
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

    private:
        using AxisCoords = std::array<double, 4>;
        using ExtruderColors = std::vector<unsigned char>;
        using ExtruderTemps = std::vector<float>;

        enum class EUnits : unsigned char
        {
            Millimeters,
            Inches
        };

        enum class EPositioningType : unsigned char
        {
            Absolute,
            Relative
        };

        struct CachedPosition
        {
            AxisCoords position; // mm
            float feedrate; // mm/s

            void reset();
        };

        // Klipper SAVE_GCODE_STATE: what RESTORE_GCODE_STATE puts back.
        // Edge has no m_axis_origin_known / m_axis_position_known (Orca #18006 dropped those fields).
        struct KlipperGCodeState
        {
            AxisCoords origin;                     // G92 offsets, mm
            AxisCoords position;                   // mm, used by RESTORE_GCODE_STATE MOVE=1
            float e_position;                      // E in G-code coordinates at save time, mm
            EPositioningType global_positioning_type;
            EPositioningType e_local_positioning_type;
            float feedrate;                        // mm/s
        };

        struct CpColor
        {
            unsigned char counter;
            unsigned char current;

            void reset();
        };

    public:
        struct FeedrateProfile
        {
            float entry{ 0.0f }; // mm/s
            float cruise{ 0.0f }; // mm/s
            float exit{ 0.0f }; // mm/s
        };

        struct Trapezoid
        {
            float accelerate_until{ 0.0f }; // mm
            float decelerate_after{ 0.0f }; // mm
            float cruise_feedrate{ 0.0f }; // mm/sec

            float acceleration_time(float entry_feedrate, float acceleration) const;
            float cruise_time() const { return (cruise_feedrate != 0.0f) ? cruise_distance() / cruise_feedrate : 0.0f; }
            float deceleration_time(float distance, float acceleration) const;
            float acceleration_distance() const { return accelerate_until; }
            float cruise_distance() const { return decelerate_after - accelerate_until; }
            float deceleration_distance(float distance) const { return distance - decelerate_after; }
            bool is_cruise_only(float distance) const { return std::abs(cruise_distance() - distance) < EPSILON; }
        };

        struct TimeBlock
        {
            struct Flags
            {
                bool recalculate{ false };
                bool nominal_length{ false };
                bool prepare_stage{ false };
            };

            EMoveType move_type{ EMoveType::Noop };
            ExtrusionRole role{ erNone };
            // Index into GCodeProcessorResult::moves of the move this block times.
            unsigned int move_id{ 0 };
            unsigned int g1_line_id{ 0 };
            unsigned int remaining_internal_g1_lines{ 0 };
            unsigned int layer_id{ 0 };
            float distance{ 0.0f }; // mm
            float acceleration{ 0.0f }; // mm/s^2
            float max_entry_speed{ 0.0f }; // mm/s
            float safe_feedrate{ 0.0f }; // mm/s
            Flags flags;
            FeedrateProfile feedrate_profile;
            Trapezoid trapezoid;

            // Calculates this block's trapezoid
            void calculate_trapezoid();

            float time() const {
                return trapezoid.acceleration_time(feedrate_profile.entry, acceleration) +
                       trapezoid.cruise_time() + trapezoid.deceleration_time(distance, acceleration);
            }
        };


    private:
        struct TimeMachine
        {
            struct State
            {
                float feedrate; // mm/s
                float safe_feedrate; // mm/s
                //BBS: feedrate of X-Y-Z-E axis. But when the move is G2 and G3, X-Y will be
                //same value which means feedrate in X-Y plane.
                AxisCoords axis_feedrate; // mm/s
                AxisCoords abs_axis_feedrate; // mm/s

                //BBS: unit vector of enter speed and exit speed in x-y-z space. 
                //For line move, there are same. For arc move, there are different.
                Vec3f enter_direction;
                Vec3f exit_direction;
                // Orca: move direction over all four axes, unit length. Used by
                // calc_vmax_junction_deviation(); see there for why E is normalized in.
                Vec4f jd_unit_vec;

                void reset();
            };

            struct CustomGCodeTime
            {
                bool needed;
                float cache;
                std::vector<std::pair<CustomGCode::Type, float>> times;

                void reset();
            };

            struct G1LinesCacheItem
            {
                unsigned int id;
                unsigned int remaining_internal_g1_lines{ 0 };
                float elapsed_time;
                // elapsed_time without the estimate-only time (add_estimate_only_time): what the passes that place
                // G-code lines by time read (the pre-cooling planner, the tool change preheat backtrace).
                float planning_time;
            };

            // A point of the planner's speed profile (end of acceleration / start of deceleration) inside
            // a move, or (position unset) the move's own end speed. OrcaSlicer #10735.
            struct ActualSpeedMove
            {
                unsigned int move_id{ 0 };
                std::optional<Vec3f> position;
                float actual_feedrate{ 0.0f };
                std::optional<float> delta_extruder;
                std::optional<float> feedrate;
                std::optional<float> width;
                std::optional<float> height;
                std::optional<float> mm3_per_mm;
                std::optional<float> fan_speed;
                std::optional<float> temperature;
            };

            bool enabled;
            float acceleration; // mm/s^2
            // hard limit for the acceleration, to which the firmware will clamp.
            float max_acceleration; // mm/s^2
            float retract_acceleration; // mm/s^2
            // hard limit for the acceleration, to which the firmware will clamp.
            float max_retract_acceleration; // mm/s^2
            float travel_acceleration; // mm/s^2
            // hard limit for the travel acceleration, to which the firmware will clamp.
            float max_travel_acceleration; // mm/s^2
            float extrude_factor_override_percentage;
            // We accumulate total print time in doubles to reduce the loss of precision
            // while adding big floating numbers with small float numbers.
            double time; // s
            struct StopTime
            {
                unsigned int g1_line_id;
                float elapsed_time;
            };
            std::vector<StopTime> stop_times;
            std::string line_m73_main_mask;
            std::string line_m73_stop_mask;
            State curr;
            State prev;
            CustomGCodeTime gcode_time;
            std::vector<TimeBlock> blocks;
            std::vector<G1LinesCacheItem> g1_times_cache;
            std::vector<ActualSpeedMove> actual_speed_moves;
            //BBS: prepare stage time before print model, including start gcode time and mostly same with start gcode time
            float prepare_time;
            // EDGE: `time` without the estimate-only time, summed exactly as `time` is without it.
            double planning_time;
            // EDGE: estimate-only time (a Bambu firmware flush) not yet put on a block; the next processed block carries it.
            float estimate_only_pending{ 0.0f };

            // Orca (#14573): extra time (e.g. a filament-change delay) that can't be attributed to a
            // matching block on this pass is buffered here and retried on a later pass, so it
            // is never folded into an unrelated move. On the final pass no later pass remains,
            // so any still-unmatched remainder is added to the machine total (never to a move
            // vertex) instead of being dropped, keeping get_time() consistent with the
            // filament-change statistics. Orca-only EOF hardening; BambuStudio drops it.
            struct AdditionalTime
            {
                EMoveType type{ EMoveType::Noop };
                float     time{ 0.0f };
                // EDGE: the pre-cooling bookings (GCodeProcessor::m_booked_times) whose time this entry carries.
                std::vector<size_t> bookings;
            };
            using AdditionalBuffer = std::vector<AdditionalTime>;
            AdditionalBuffer m_additional_time_buffer;
            // EDGE: where the booked times landed since the last read: (booking, g1 line id from which a
            // move's elapsed time includes it). Read and cleared by GCodeProcessor::calculate_time().
            std::vector<std::pair<size_t, unsigned int>> landed_bookings;

            void reset();

            // Merge adjacent buffer entries that target the same move type.
            static AdditionalBuffer merge_adjacent_additional_time_blocks(const AdditionalBuffer& buffer);

            // Plans the queued blocks, writes each processed block's time onto its move
            // (result.moves[block.move_id].time[mode]) and, for the Normal machine, collects the actual
            // speed profile. keep_last_n_blocks stay queued.
            // additional_time is attributed to the first block matching target_move_type
            // (EMoveType::Noop matches any block, i.e. the first processed block).
            void calculate_time(GCodeProcessorResult& result, PrintEstimatedStatistics::ETimeMode mode, bool collect_actual_speed_points,
                                size_t keep_last_n_blocks = 0, float additional_time = 0.0f,
                                EMoveType target_move_type = EMoveType::Noop, bool is_final = false,
                                size_t booking = static_cast<size_t>(-1));
        };

        struct TimeProcessor
        {
            struct Planner
            {
                // Size of the firmware planner queue. The old 8-bit Marlins usually just managed 16 trapezoidal blocks.
                // Let's be conservative and plan for newer boards with more memory.
                static constexpr size_t queue_size = 64;
                // The firmware recalculates last planner_queue_size trapezoidal blocks each time a new block is added.
                // We are not simulating the firmware exactly, we calculate a sequence of blocks once a reasonable number of blocks accumulate.
                static constexpr size_t refresh_threshold = queue_size * 4;
            };

            // extruder_id is currently used to correctly calculate filament load / unload times into the total print time.
            // This is currently only really used by the MK3 MMU2:
            // extruder_unloaded = true means no filament is loaded yet, all the filaments are parked in the MK3 MMU2 unit.
            bool extruder_unloaded;
            // allow to skip the lines M201/M203/M204/M205 generated by GCode::print_machine_envelope() for non-Normal time estimate mode
            bool machine_envelope_processing_enabled;
            MachineEnvelopeConfig machine_limits;
            // Additional load / unload times for a filament exchange sequence.
            float filament_load_times;
            float filament_unload_times;
            //Orca:  time for tool change
            float machine_tool_change_time;
            // Bambu Studio 2.9.1 handle_hotend_as_extruder (H3C): a change to a rack hotend that already
            // holds the next filament costs machine_switch_extruder_time instead of unload + load.
            bool  hotend_as_extruder { false };
            float extruder_change_time { 0.f };
            // Ultra: fixed prepare seconds added to the total estimate
            float machine_prepare_time { 0.f };

            std::array<TimeMachine, static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Count)> machines;

            void reset();
        };

        struct UsedFilaments  // filaments per ColorChange
        {
            double color_change_cache;
            std::vector<double> volumes_per_color_change;

            double model_extrude_cache;
            std::map<size_t, double> model_volumes_per_extruder;

            double wipe_tower_cache;
            std::map<size_t, double>wipe_tower_volumes_per_extruder;

            double support_volume_cache;
            std::map<size_t, double>support_volumes_per_extruder;

            //BBS: the flush amount of every filament
            std::map<size_t, double> flush_per_filament;

            double total_volume_cache;
            std::map<size_t, double>total_volumes_per_extruder;

            double role_cache;
            std::map<ExtrusionRole, std::pair<double, double>> filaments_per_role;

            // Tracks how far each filament is retracted behind the nozzle tip (in mm^3),
            // used on SEMM printers with filament ramming (e.g. Prusa MMU) so cooling,
            // stamping, and loading moves inside the cooling tube are not counted as extrusion.
            std::vector<double> filament_retracted_volume;
            bool recent_toolchange{ false };

            void reset();

            void on_toolchange() { recent_toolchange = true; }
            double apply_retraction_tracking(double extruded_volume, size_t filament_id, double parking_volume, double extra_loading_volume);

            void increase_support_caches(double extruded_volume);
            void increase_model_caches(double extruded_volume);
            void increase_wipe_tower_caches(double extruded_volume);

            void process_color_change_cache();
            void process_model_cache(GCodeProcessor* processor);
            void process_wipe_tower_cache(GCodeProcessor* processor);
            void process_support_cache(GCodeProcessor* processor);
            void process_total_volume_cache(GCodeProcessor* processor);

            void update_flush_per_filament(size_t extrude_id, float flush_length);
            void process_role_cache(GCodeProcessor* processor);
            void process_caches(GCodeProcessor* processor);

            friend class GCodeProcessor;
        };

    public:
        class SeamsDetector
        {
            bool m_active{ false };
            std::optional<Vec3f> m_first_vertex;

        public:
            void activate(bool active) {
                if (m_active != active) {
                    m_active = active;
                    if (m_active)
                        m_first_vertex.reset();
                }
            }

            std::optional<Vec3f> get_first_vertex() const { return m_first_vertex; }
            void set_first_vertex(const Vec3f& vertex) { m_first_vertex = vertex; }

            bool is_active() const { return m_active; }
            bool has_first_vertex() const { return m_first_vertex.has_value(); }
        };

        // Helper class used to fix the z for color change, pause print and
        // custom gcode markes
        class OptionsZCorrector
        {
            GCodeProcessorResult& m_result;
            std::optional<size_t> m_move_id;
            std::optional<size_t> m_custom_gcode_per_print_z_id;

        public:
            explicit OptionsZCorrector(GCodeProcessorResult& result) : m_result(result) {
            }

            void set() {
                m_move_id = m_result.moves.size() - 1;
                m_custom_gcode_per_print_z_id = m_result.custom_gcode_per_print_z.size() - 1;
            }

            // Returns the index the marker move was taken from: every move after it shifted down by one
            // and the marker is now the last move.
            std::optional<size_t> update(float height) {
                if (!m_move_id.has_value() || !m_custom_gcode_per_print_z_id.has_value())
                    return std::nullopt;

                const Vec3f position = m_result.moves.back().position;

                GCodeProcessorResult::MoveVertex& move = m_result.moves.emplace_back(m_result.moves[*m_move_id]);
                move.position = position;
                move.height = height;
                m_result.moves.erase(m_result.moves.begin() + *m_move_id);
                m_result.custom_gcode_per_print_z[*m_custom_gcode_per_print_z_id].print_z = position.z();
                const size_t moved_from = *m_move_id;
                reset();
                return moved_from;
            }

            // Moves were inserted at index pos (actual-speed points): keep the stored id on its move.
            void on_moves_inserted(size_t pos, size_t count) {
                if (m_move_id.has_value() && *m_move_id >= pos)
                    *m_move_id += count;
            }

            void reset() {
                m_move_id.reset();
                m_custom_gcode_per_print_z_id.reset();
            }
        };

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
        struct DataChecker
        {
            struct Error
            {
                float value;
                float tag_value;
                ExtrusionRole role;
            };

            std::string type;
            float threshold{ 0.01f };
            float last_tag_value{ 0.0f };
            unsigned int count{ 0 };
            std::vector<Error> errors;

            DataChecker(const std::string& type, float threshold)
                : type(type), threshold(threshold)
            {}

            void update(float value, ExtrusionRole role) {
                if (role != erCustom) {
                    ++count;
                    if (last_tag_value != 0.0f) {
                        if (std::abs(value - last_tag_value) / last_tag_value > threshold)
                            errors.push_back({ value, last_tag_value, role });
                    }
                }
            }

            void reset() { last_tag_value = 0.0f; errors.clear(); count = 0; }

            std::pair<float, float> get_min() const {
                float delta_min = FLT_MAX;
                float perc_min = 0.0f;
                for (const Error& e : errors) {
                    if (delta_min > e.value - e.tag_value) {
                        delta_min = e.value - e.tag_value;
                        perc_min = 100.0f * delta_min / e.tag_value;
                    }
                }
                return { delta_min, perc_min };
            }

            std::pair<float, float> get_max() const {
                float delta_max = -FLT_MAX;
                float perc_max = 0.0f;
                for (const Error& e : errors) {
                    if (delta_max < e.value - e.tag_value) {
                        delta_max = e.value - e.tag_value;
                        perc_max = 100.0f * delta_max / e.tag_value;
                    }
                }
                return { delta_max, perc_max };
            }

            void output() const {
                if (!errors.empty()) {
                    std::cout << type << ":\n";
                    std::cout << "Errors: " << errors.size() << " (" << 100.0f * float(errors.size()) / float(count) << "%)\n";
                    auto [min, perc_min] = get_min();
                    auto [max, perc_max] = get_max();
                    std::cout << "min: " << min << "(" << perc_min << "%) - max: " << max << "(" << perc_max << "%)\n";
                }
            }
        };
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

        // Orca #16291: the object instance and the connected body of an instance of several that a point lies in, -1 for none.
        struct MassLocation
        {
            int object{ -1 };
            int body{ -1 };
        };
        // For a support, the object instance only.
        using MassLocator = std::function<MassLocation(const Vec3d &point, bool support)>;

    private:
        GCodeReader m_parser;
        MassLocator m_mass_locator;
        EUnits m_units;
        EPositioningType m_global_positioning_type;
        EPositioningType m_e_local_positioning_type;
        std::vector<Vec3f> m_extruder_offsets;
        GCodeFlavor m_flavor;
        float       m_nozzle_volume;
        AxisCoords m_start_position; // mm
        AxisCoords m_end_position; // mm
        AxisCoords m_origin; // mm
        CachedPosition m_cached_position;
        // Klipper SAVE_GCODE_STATE states by NAME.
        std::unordered_map<std::string, KlipperGCodeState> m_klipper_gcode_states;
        bool m_wiping;
        bool m_flushing;
        // EDGE: between "; custom gcode start" and "; custom gcode end" (MoveVertex::custom_gcode).
        bool m_custom_gcode_span{ false };
        // Between "; VFLUSH_START" and "; VFLUSH_END" (VFlush_Start_Tag).
        bool m_virtual_flushing;
        bool m_wipe_tower;
        bool m_track_retracted_filament{ false };
        float m_parking_position{ 0.0f };
        float m_extra_loading_move{ 0.0f };
        float m_remaining_volume;
        bool m_manual_filament_change{ false };
        // BBS pre-cooling: where the time estimator booked each synchronising wait (a tool change, G4,
        // ...). calculate_time() adds that time to the OLDEST block still in the planner queue, which
        // can be a few hundred moves before the command; plan_pre_cooling() moves it back onto its line.
        // Recording only: the estimate and the G-code are not changed.
        struct BookedTime
        {
            unsigned int line_id;      // the command's line
            // From this g1 line id on a move's elapsed time includes the time, (unsigned)-1 when it is not
            // part of any move's time (not applied yet, or only added to the machine total at the end of the file).
            unsigned int first_g1_id;
            float        time;
            bool         tool_change;
        };
        std::vector<BookedTime> m_booked_times;
        bool                    m_booking_tool_change{ false };
        // hotend_as_extruder: the hotend the next T line goes to (from "; NOZZLE_CHANGE_START ... NN<n>",
        // -1 = none seen: the filament id is used) and the filament each hotend holds.
        int                     m_next_hotend_id{ -1 };
        int                     m_current_hotend_id{ -1 };
        std::map<int, int>      m_hotend_filament;
        // Orca (403292cb63): the machine end G-code's timed M400 waits (air filtration, timelapse picture,
        // sound) are post-print operations, not part of the print time. Set when the
        // MACHINE_END_GCODE_START marker is parsed; process_M400() then skips the S / P delays.
        bool                    m_skip_end_gcode_delays{ false };
        // EDGE (Bambu Studio "M73 E"): between the machine start and end G-code of a Bambu printer's export,
        // and the <line id, filament> of every filament selection seen there (see end_machine_start_gcode()).
        bool                    m_filament_change_window{ false };
        std::vector<std::pair<unsigned int, int>> m_filament_selections;
        void record_filament_selection(const GCodeReader::GCodeLine &line);

        //BBS: x, y offset for gcode generated
        double          m_x_offset{ 0 };
        double          m_y_offset{ 0 };
        // Insert the planner's acceleration / deceleration points as internal moves (for libvgcode's
        // Actual speed view; OrcaSlicer #10735 always does). On since libvgcode stage 3. The points are
        // flagged MoveVertex::actual_speed_point; MoveVertex::actual_feedrate is filled either way.
        bool m_actual_speed_moves_enabled{ true };

        unsigned int m_line_id;
        unsigned int m_last_line_id;
        float m_feedrate; // mm/s
        float m_width; // mm
        float m_height; // mm
        float m_forced_width; // mm
        float m_forced_height; // mm
        float m_mm3_per_mm;
        float m_travel_dist; // mm
        float m_fan_speed; // percentage
        float m_pressure_advance; // EDGE (OrcaSlicer #11673): preview only
        float m_z_offset; // mm
        ExtrusionRole m_extrusion_role;
        unsigned char m_extruder_id;
        unsigned char m_last_extruder_id;
        // Number of the last T command, even one naming a tool with no filament; -1 before any.
        int m_selected_tool{-1};
        // False until the G-code selects its first filament. m_extruder_id starts at 0 only as a placeholder
        // (BambuStudio / OrcaSlicer start at -1): the first selection is a load, not a change away from filament 0.
        bool m_filament_selected;
        int  m_locked_filament = -1; // see set_locked_filament()
        std::vector<int> m_output_tool_filaments; // Per-nozzle process P4: see set_output_tool_filaments()
        std::map<unsigned int, std::set<unsigned int>> m_first_layer_phase_layers; // see set_first_layer_phase_layers()
        ExtruderColors m_extruder_colors;
        ExtruderTemps m_extruder_temps;
        // The physical extruder each filament prints with. Empty when the printer has one extruder or the config does not say it
        // for every filament. See set_filament_physical_extruders().
        std::vector<int> m_filament_physical_extruders;
        std::set<int>    m_physical_extruders; // the printer's physical extruder numbers, empty as above
        ExtruderTemps m_extruder_temps_config;
        ExtruderTemps m_extruder_temps_first_layer_config;
        bool  m_is_XL_printer = false;
        int m_highest_bed_temp;
        float m_extruded_last_z;
        float m_first_layer_height; // mm
        float m_zero_layer_height; // mm
        bool m_processing_start_custom_gcode;
        unsigned int m_g1_line_id;
        unsigned int m_layer_id;
        // EDGE (consistent layer time PR 6): a "; CONSISTENT_LAYER_TIME" record read but not yet bound to a layer. The
        // comment is written either just ahead of its layer's change tag or after it, so it belongs to the next layer
        // change or to the layer of the next extruding move, whichever comes first.
        std::optional<ConsistentLayerTimeRecord> m_clt_pending;
        void bind_consistent_layer_time_record(size_t layer);
        CpColor m_cp_color;
        SeamsDetector m_seams_detector;
        OptionsZCorrector m_options_z_corrector;
        size_t m_last_default_color_id;
        bool m_detect_layer_based_on_tag {false};
        int m_seams_count;
        bool m_g29_time_added {false};
        bool m_single_extruder_multi_material;
        float m_preheat_time;
        int m_delta_temperature;
        int m_preheat_steps;
        bool m_disable_m73;
        // Orca #14663: printer_model, which picks the M6211 time model.
        std::string m_printer_model;
#if ENABLE_GCODE_VIEWER_STATISTICS
        std::chrono::time_point<std::chrono::high_resolution_clock> m_start_time;
#endif // ENABLE_GCODE_VIEWER_STATISTICS

        enum class EProducer
        {
            Unknown,
            Snapmaker_Orca,
            Slic3rPE,
            Slic3r,
            SuperSlicer,
            Cura,
            Simplify3D,
            CraftWare,
            ideaMaker,
            KissSlicer
        };

        static const std::vector<std::pair<GCodeProcessor::EProducer, std::string>> Producers;
        EProducer m_producer;

        DynamicConfig m_current_config;

        TimeProcessor m_time_processor;
        UsedFilaments m_used_filaments;

        Print* m_print{ nullptr };

        GCodeProcessorResult m_result;
        static unsigned int s_result_id;

#if ENABLE_GCODE_VIEWER_DATA_CHECKING
        DataChecker m_mm3_per_mm_compare{ "mm3_per_mm", 0.01f };
        DataChecker m_height_compare{ "height", 0.01f };
        DataChecker m_width_compare{ "width", 0.01f };
#endif // ENABLE_GCODE_VIEWER_DATA_CHECKING

    public:
        GCodeProcessor();

        void apply_config(const PrintConfig& config);
        void set_print(Print* print) { m_print = print; }
        // Per-nozzle process P4: the filament each G-code tool prints (output_tool_filaments), when the G-code names
        // assigned tools rather than filaments; empty otherwise. T<n> is read back as that filament.
        void set_output_tool_filaments(std::vector<int> tool_filaments) { m_output_tool_filaments = std::move(tool_filaments); }
        // EdgeSlicer print modes (Copy / Mirror): the start G-code selects the right nozzle ("T1") for the firmware's
        // copy macro, but every path prints with filament 1 on the left nozzle. Books what follows to that filament,
        // without a filament change, and without writing a T command.
        void select_filament_without_change(unsigned int id)
        {
            if (id >= m_result.extruders_count || id >= m_extruder_colors.size())
                return;
            m_extruder_id       = static_cast<unsigned char>(id);
            m_cp_color.current  = m_extruder_colors[id];
            m_filament_selected = true;
        }
        // EdgeSlicer print modes (Copy / Mirror): every T command of the G-code (the start G-code's "T0" and "T1") selects
        // this filament: no filament change is counted or timed and no tool change move is stored. -1 (the default, and
        // after reset()) reads T commands as usual. Set after reset(), before the start G-code is processed.
        void set_locked_filament(int id) { m_locked_filament = id; }
        // Mixed first slab (review S3): per filament, the G-code layers (1-based, after the first) on which it still
        // prints its first layer because its bed slab is extruded there. A tool change pre-heat on those layers takes
        // the first layer temperature. Empty without a bed slab.
        void set_first_layer_phase_layers(std::map<unsigned int, std::set<unsigned int>> layers) { m_first_layer_phase_layers = std::move(layers); }
        unsigned int filament_of_output_tool(unsigned int tool) const
        {
            return tool < m_output_tool_filaments.size() && m_output_tool_filaments[tool] >= 0 ? unsigned(m_output_tool_filaments[tool]) : tool;
        }
        // Orca #16291: locates extrusions in the objects and bodies it numbers, those objects listed beforehand.
        void set_mass_locator(MassLocator locator, std::vector<GCodeProcessorResult::ObjectMass> objects)
        {
            m_mass_locator = std::move(locator);
            m_result.support_masses.assign(objects.size(), {});
            m_result.object_masses = std::move(objects);
        }
        void enable_stealth_time_estimator(bool enabled);
        bool is_stealth_time_estimator_enabled() const {
            return m_time_processor.machines[static_cast<size_t>(PrintEstimatedStatistics::ETimeMode::Stealth)].enabled;
        }
        void enable_machine_envelope_processing(bool enabled) { m_time_processor.machine_envelope_processing_enabled = enabled; }
        // EDGE: what the MACHINE_END_GCODE_START marker does, without writing it: the machine end G-code starts
        // here and its timed M400 waits are post-print (m_skip_end_gcode_delays). For the streaming export of a
        // Bambu printer that gets no marker (GCode.cpp writes it only with a pre-cooling plan).
        void start_machine_end_gcode() { m_skip_end_gcode_delays = true; m_filament_change_window = false; }
        // EDGE (Bambu Studio "M73 E"): the machine start G-code ends here. GCode.cpp calls it for Bambu printers
        // only; from here to the machine end G-code every filament selection (T<n>, ";VT<n>", M1020 S<n>) is
        // recorded, and run_post_process() writes "M73 E<remaining filament changes>" after each change.
        void end_machine_start_gcode() { m_filament_change_window = true; }
        // The "M73 E<n>" line run_post_process() writes after each recorded line, keyed on its line id: the
        // filament changes still to come after that one (Bambu Studio TimeProcessor::post_process(),
        // GCodeProcessor.cpp:1151-1169). A selection of the filament already in use is not a change.
        static std::map<unsigned int, std::string> remaining_filament_change_lines(
            const std::vector<std::pair<unsigned int, int>> &filament_selections);
        void reset();

        const GCodeProcessorResult& get_result() const { return m_result; }
        GCodeProcessorResult& result() { return m_result; }
        GCodeProcessorResult&& extract_result() { return std::move(m_result); }
        DynamicConfig&              current_dynamic_config() { return m_current_config; }


        GCodeReader& parser() { return m_parser; }
        // Load a G-code into a stand-alone G-code viewer.
        // throws CanceledException through print->throw_if_canceled() (sent by the caller as callback).
        void process_file(const std::string& filename, std::function<void()> cancel_callback = nullptr);

        // Streaming interface, for processing G-codes just generated by PrusaSlicer in a pipelined fashion.
        void initialize(const std::string& filename);
        void process_buffer(const std::string& buffer);
        void finalize(bool post_process);

        float get_time(PrintEstimatedStatistics::ETimeMode mode) const;
        // EDGE: the time without the estimate-only time (add_estimate_only_time, a Bambu firmware flush) and
        // without the machine's prepare time: for what decides G-code, such as the layer cooling (Orca #17540).
        float get_planning_time(PrintEstimatedStatistics::ETimeMode mode) const;
        float get_prepare_time(PrintEstimatedStatistics::ETimeMode mode) const;
        float get_first_layer_time(PrintEstimatedStatistics::ETimeMode mode) const;
        std::string get_time_dhm(PrintEstimatedStatistics::ETimeMode mode) const;
        std::vector<std::pair<CustomGCode::Type, std::pair<float, float>>> get_custom_gcode_times(PrintEstimatedStatistics::ETimeMode mode, bool include_remaining) const;

        // Recomputes the per-move-type / per-role / per-layer time tables of one mode from the moves'
        // own times, with the semantics the time machine used to accumulate them (travel in the start
        // G-code kept out of the move-type table; travel time counted as erNone unless erCustom).
        static void fill_time_tables(const std::vector<GCodeProcessorResult::MoveVertex>& moves, PrintEstimatedStatistics::ETimeMode mode,
                                     PrintEstimatedStatistics::Mode& out);

        void enable_actual_speed_moves(bool enable) { m_actual_speed_moves_enabled = enable; }
        bool actual_speed_moves_enabled() const { return m_actual_speed_moves_enabled; }

        //BBS: set offset for gcode writer
        void set_xy_offset(double x, double y) { m_x_offset = x; m_y_offset = y; }

        // Orca: if true, only change new layer if ETags::Layer_Change occurs
        // otherwise when we got a lift of z during extrusion, a new layer will be added
        void detect_layer_based_on_tag(bool enabled) { m_detect_layer_based_on_tag = enabled; }

    private:
        void apply_config(const DynamicPrintConfig& config);
        void apply_config_simplify3d(const std::string& filename);
        void apply_config_superslicer(const std::string& filename);
        void process_gcode_line(const GCodeReader::GCodeLine& line, bool producers_enabled);

        // Process tags embedded into comments
        void process_tags(const std::string_view comment, bool producers_enabled);
        bool process_producers_tags(const std::string_view comment);
        bool process_bambuslicer_tags(const std::string_view comment);
        bool process_cura_tags(const std::string_view comment);
        bool process_simplify3d_tags(const std::string_view comment);
        bool process_craftware_tags(const std::string_view comment);
        bool process_ideamaker_tags(const std::string_view comment);
        bool process_kissslicer_tags(const std::string_view comment);

        bool detect_producer(const std::string_view comment);

        // Move
        void process_G0(const GCodeReader::GCodeLine& line);
        void process_G1(const GCodeReader::GCodeLine& line, const std::optional<unsigned int>& remaining_internal_g1_lines = std::nullopt);
        enum class G1DiscretizationOrigin {
            G1,
            G2G3,
        };
        void process_G1(const std::array<std::optional<double>, 4>& axes, const std::optional<double>& feedrate,
                        G1DiscretizationOrigin origin, const std::optional<unsigned int>& remaining_internal_g1_lines);

        // Arc move, discretised into internal G1 moves (PrusaSlicer, OrcaSlicer #10735)
        void process_G2_G3(const GCodeReader::GCodeLine& line, bool clockwise);

        // BBS: handle delay command
        void process_G4(const GCodeReader::GCodeLine& line);

        // Retract
        void process_G10(const GCodeReader::GCodeLine& line);

        // Unretract
        void process_G11(const GCodeReader::GCodeLine& line);

        // Set Units to Inches
        void process_G20(const GCodeReader::GCodeLine& line);

        // Set Units to Millimeters
        void process_G21(const GCodeReader::GCodeLine& line);

        // Firmware controlled Retract
        void process_G22(const GCodeReader::GCodeLine& line);

        // Firmware controlled Unretract
        void process_G23(const GCodeReader::GCodeLine& line);

        // Move to origin
        void process_G28(const GCodeReader::GCodeLine& line);

        // BBS
        void process_G29(const GCodeReader::GCodeLine& line);

        // Set to Absolute Positioning
        void process_G90(const GCodeReader::GCodeLine& line);

        // Set to Relative Positioning
        void process_G91(const GCodeReader::GCodeLine& line);

        // Set Position
        void process_G92(const GCodeReader::GCodeLine& line);

        // Sleep or Conditional stop
        void process_M1(const GCodeReader::GCodeLine& line);

        // Set extruder to absolute mode
        void process_M82(const GCodeReader::GCodeLine& line);

        // Set extruder to relative mode
        void process_M83(const GCodeReader::GCodeLine& line);

        // Set extruder temperature
        void process_M104(const GCodeReader::GCodeLine& line);
        // Store the nozzle temperature an M104 or M109 sets for the tool its T names
        void set_nozzle_temperature(const GCodeReader::GCodeLine& line, float temperature);
        // The same on a Bambu printer: T names a physical extruder, I a filament (H3C / P3C rack hotends).
        void set_bambu_nozzle_temperature(const GCodeReader::GCodeLine& line, float temperature);
        void set_bambu_current_nozzle_temperature(float temperature);
        void set_bambu_extruder_temperature(int extruder, float temperature);
        // Fills m_filament_physical_extruders from filament_map (1-based) and physical_extruder_map.
        void set_filament_physical_extruders(const ConfigOptionInts* filament_map, const ConfigOptionInts* physical_extruder_map,
                                             const ConfigOptionFloats* nozzle_diameter, size_t filaments);

        // Set fan speed
        void process_M106(const GCodeReader::GCodeLine& line);

        // Disable fan
        void process_M107(const GCodeReader::GCodeLine& line);

        // Set tool (Sailfish)
        void process_M108(const GCodeReader::GCodeLine& line);

        // Set extruder temperature and wait
        void process_M109(const GCodeReader::GCodeLine& line);

        // Recall stored home offsets
        void process_M132(const GCodeReader::GCodeLine& line);

        // Set tool (MakerWare)
        void process_M135(const GCodeReader::GCodeLine& line);

        //BBS: Set bed temperature
        void process_M140(const GCodeReader::GCodeLine& line);

        //BBS: wait bed temperature
        void process_M190(const GCodeReader::GCodeLine& line);

        //BBS: wait chamber temperature
        void process_M191(const GCodeReader::GCodeLine& line);

        // Set max printing acceleration
        void process_M201(const GCodeReader::GCodeLine& line);

        // Set maximum feedrate
        void process_M203(const GCodeReader::GCodeLine& line);

        // Set default acceleration
        void process_M204(const GCodeReader::GCodeLine& line);

        // Advanced settings
        void process_M205(const GCodeReader::GCodeLine& line);

        // Klipper SET_VELOCITY_LIMIT
        void process_SET_VELOCITY_LIMIT(const GCodeReader::GCodeLine& line);

        // Klipper SAVE_GCODE_STATE / RESTORE_GCODE_STATE
        void process_SAVE_GCODE_STATE(const GCodeReader::GCodeLine& line);
        void process_RESTORE_GCODE_STATE(const GCodeReader::GCodeLine& line);

        // Set extrude factor override percentage
        void process_M221(const GCodeReader::GCodeLine& line);

        // BBS: handle delay command. M400 is defined by BBL only
        void process_M400(const GCodeReader::GCodeLine& line);

        // Repetier: Store x, y and z position
        void process_M401(const GCodeReader::GCodeLine& line);

        // Repetier: Go to stored position
        void process_M402(const GCodeReader::GCodeLine& line);

        // Set allowable instantaneous speed change
        void process_M566(const GCodeReader::GCodeLine& line);
        // EDGE (OrcaSlicer #11673): pressure advance, for the preview only
        void process_M572(const GCodeReader::GCodeLine& line);
        void process_M900(const GCodeReader::GCodeLine& line);
        void process_SET_PRESSURE_ADVANCE(const GCodeReader::GCodeLine& line);

        // Unload the current filament into the MK3 MMU2 unit at the end of print.
        void process_M702(const GCodeReader::GCodeLine& line);

        // Orca #14663: Elegoo Centauri Carbon / Carbon 2 filament change (ElegooGCodeProcessorHelper.cpp).
        void process_M6211(const GCodeReader::GCodeLine& line);
        void process_elegoo_M6211(const GCodeReader::GCodeLine& line);

        // The firmware flush of the Bambu printers that write "; VFLUSH_START" (VFlush_Start_Tag): a ";VG1 E<mm> F<mm/min>"
        // comment is flushed filament and the time to extrude it, a "SYNC T<s>" line a wait of the flush. Outside the block
        // both are ignored, as before.
        void process_virtual_flush_move(const std::string_view comment);
        void process_SYNC(const GCodeReader::GCodeLine& line);
        // Time that counts in the estimate (totals, M73, layer and move times) but not in what places G-code lines by time:
        // it goes on the next block each machine processes, outside the planner queue and the booked waits
        // (m_booked_times), and outside G1LinesCacheItem::planning_time. The G-code itself stays as without it.
        void add_estimate_only_time(float seconds);
        // Books `volume` mm^3 flushed after a filament change: what is left of the previous filament in the nozzle first
        // (m_remaining_volume, nozzle_volume after each change), the rest to the current filament.
        void book_flush_volume(float volume);

        // Processes T line (Select Tool)
        void process_T(const GCodeReader::GCodeLine& line);
        void process_T(const std::string_view command);

        // post process the file with the given filename to:
        // 1) add remaining time lines M73 and update moves' gcode ids accordingly
        // 2) update used filament data
        void run_post_process();
        // BBS: plans the idle-nozzle pre-cooling / pre-heating lines of a Bambu two-extruder print from
        // a scan of the finished G-code (GCode/PreCoolingInjector); keyed on run_post_process()'s input
        // line ids, each entry is written right after its line.
        std::map<unsigned int, std::vector<std::string>> plan_pre_cooling(const PreCooling::Plan &plan) const;

        void store_move_vertex(EMoveType type, bool internal_only = false);
        // Orca #16291: centers of mass. In memory only: nothing is written to the G-code.
        void add_object_mass(int filament_id, float volume);
        void finalize_object_masses();

        void set_extrusion_role(ExtrusionRole role);

        float minimum_feedrate(PrintEstimatedStatistics::ETimeMode mode, float feedrate) const;
        float minimum_travel_feedrate(PrintEstimatedStatistics::ETimeMode mode, float feedrate) const;
        float get_axis_max_feedrate(PrintEstimatedStatistics::ETimeMode mode, Axis axis) const;
        float get_axis_max_acceleration(PrintEstimatedStatistics::ETimeMode mode, Axis axis) const;
        float get_axis_max_jerk_with_jd(PrintEstimatedStatistics::ETimeMode mode, Axis axis, float acceleration) const;
        float get_axis_max_jerk_with_jd(PrintEstimatedStatistics::ETimeMode mode, Axis axis) const;
        // Orca: junction deviation for a block at the given acceleration, 0 for a classic jerk machine.
        float get_junction_deviation(PrintEstimatedStatistics::ETimeMode mode, float acceleration) const;
        // Orca: acceleration along the junction direction, clamped by the per axis limits.
        float calc_junction_acceleration(const TimeBlock& block, const Vec4f& junction_unit_vec,
                                         PrintEstimatedStatistics::ETimeMode mode) const;
        // Orca: entry speed from the junction deviation model, which limits a corner by its angle alone
        // and is therefore isotropic, unlike per axis jerk. Negative means classic jerk applies instead.
        float calc_vmax_junction_deviation(const TimeBlock& block, const TimeMachine::State& prev,
                                           const TimeMachine::State& curr, bool has_prev_move,
                                           PrintEstimatedStatistics::ETimeMode mode) const;
        float get_axis_max_jerk(PrintEstimatedStatistics::ETimeMode mode, Axis axis) const;
        Vec3f get_xyz_max_jerk(PrintEstimatedStatistics::ETimeMode mode) const;
        float get_retract_acceleration(PrintEstimatedStatistics::ETimeMode mode) const;
        void  set_retract_acceleration(PrintEstimatedStatistics::ETimeMode mode, float value);
    float get_acceleration(PrintEstimatedStatistics::ETimeMode mode) const;
        void  set_acceleration(PrintEstimatedStatistics::ETimeMode mode, float value);
        float get_travel_acceleration(PrintEstimatedStatistics::ETimeMode mode) const;
        void  set_travel_acceleration(PrintEstimatedStatistics::ETimeMode mode, float value);
        float get_filament_load_time(size_t extruder_id);
        float get_filament_unload_time(size_t extruder_id);
        int   get_filament_vitrification_temperature(size_t extrude_id);
        void process_custom_gcode_time(CustomGCode::Type code);
        void process_filaments(CustomGCode::Type code);

        // Runs every enabled time machine over its queued blocks (see TimeMachine::calculate_time()) and
        // inserts the collected actual-speed points into the move list.
        void calculate_time(GCodeProcessorResult& result, size_t keep_last_n_blocks = 0, float additional_time = 0.0f,
                            EMoveType target_move_type = EMoveType::Noop, bool is_final = false,
                            size_t booking = static_cast<size_t>(-1));

        // Simulates firmware st_synchronize() call
        void simulate_st_synchronize(float additional_time = 0.0f, EMoveType target_move_type = EMoveType::Noop);

        void update_estimated_times_stats();
        //BBS:
        void update_slice_warnings();
   };

} /* namespace Slic3r */

#endif /* slic3r_GCodeProcessor_hpp_ */


