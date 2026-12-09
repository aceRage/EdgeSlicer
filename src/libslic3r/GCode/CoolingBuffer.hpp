#ifndef slic3r_CoolingBuffer_hpp_
#define slic3r_CoolingBuffer_hpp_

#include "../libslic3r.h"
#include "../PrintConfig.hpp"
#include "GCodeProcessor.hpp"
#include <map>
#include <set>
#include <utility>
#include <vector>
#include <string>
#include <cfloat>

namespace Slic3r {

class GCode;
class Layer;
struct PerExtruderAdjustments;

// A standalone G-code filter, to control cooling of the print.
// The G-code is processed per layer. Once a layer is collected, fan start / stop commands are edited
// and the print is modified to stretch over a minimum layer time.
//
// The simple it sounds, the actual implementation is significantly more complex.
// Namely, for a multi-extruder print, each material may require a different cooling logic.
// For example, some materials may not like to print too slowly, while with some materials 
// we may slow down significantly.
//
class CoolingBuffer {
public:
    CoolingBuffer(GCode &gcodegen);
    void        reset(const Vec3d &position);
    void        set_current_extruder(unsigned int extruder_id) { m_current_extruder = extruder_id; }
    // Per-nozzle process P4: the filament each G-code tool prints when the G-code names assigned tools
    // (output_tool_filaments); a T<n> is read back as that filament.
    void        set_output_tool_filaments(std::vector<int> tool_filaments) { m_output_tool_filaments = std::move(tool_filaments); }
    // Mixed first slab (review S7): per filament (0-based), the layer ids above the first on which its bed slab is
    // extruded; its fans count those as layer 0. Set before the layers are processed; empty without a bed slab.
    void        set_first_layer_phase_layer_ids(std::map<unsigned int, std::set<size_t>> layer_ids) { m_first_layer_phase_layer_ids = std::move(layer_ids); }
    std::string process_layer(std::string &&gcode, size_t layer_id, bool flush);
    // Orca #17540: remembers the motion limits that G-code outside the layers sets, such as the start G-code,
    // to time the layers.
    void        remember_motion_settings(const std::string &gcode);
    // True when the layer flushed by the last process_layer() call had at least one extrusion
    // slowed down to reach slow_down_layer_time, i.e. the F words in the returned G-code carry
    // the cooling speeds rather than the profile speeds. A downstream stage that retunes
    // speeds (layer-time speed smoothing) reads this to leave such a layer alone.
    bool        last_layer_slowed_down() const { return m_last_layer_slowed_down; }

private:
	CoolingBuffer& operator=(const CoolingBuffer&) = delete;
    std::vector<PerExtruderAdjustments> parse_layer_gcode(const std::string &gcode, std::vector<float> &current_pos);
    // The slowdown aims at time_scale times each minimum layer time, in the time at the feed rates.
    float       calculate_layer_slowdown(std::vector<PerExtruderAdjustments> &per_extruder_adjustments, float time_scale);
    // Orca #17540: slows the layer down to the minimum layer time as the time estimate gives it, and returns that time.
    float       slow_down_layer(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments);
    // The time of the layer's timed part, with acceleration, as the preview estimates it.
    float       estimate_layer_time(const std::string &gcode, const std::vector<PerExtruderAdjustments> &per_extruder_adjustments);
    void        remember_motion_setting(const std::string &line);
    // The G-code that puts the layer timer in the machine state with this filament at this position.
    std::string timer_setup(unsigned int extruder, const std::vector<float> &position) const;
    // Apply slow down over G-code lines stored in per_extruder_adjustments, enable fan if needed.
    // Returns the adjusted G-code.
    std::string apply_layer_cooldown(const std::string &gcode, size_t layer_id, float layer_time, std::vector<PerExtruderAdjustments> &per_extruder_adjustments);
    // EdgeSlicer, part fan per tool: the SET_FAN_SPEED lines written after the T line of `tool` (a G-code tool),
    // its fan at fan_speed (percent), the others at 0. Empty when that tool names no fan.
    std::string tool_part_fan_gcode(unsigned int tool, int fan_speed, unsigned int part_cooling_fan_min_pwm) const;

    // EdgeSlicer, part fan per tool: tool_part_fan_name per G-code tool, and the distinct names in the order they are
    // written. Both empty (the feature off) unless the flavor is Klipper and two or more different names are set.
    std::vector<std::string>    m_tool_part_fan_names;
    std::vector<std::string>    m_tool_part_fan_order;
    // G-code snippet cached for the support layers preceding an object layer.
    std::string                 m_gcode;
    // Internal data.
    // BBS: X,Y,Z,E,F,I,J
    std::vector<char>           m_axis;
    std::vector<float>          m_current_pos;
    // Current known fan speed or -1 if not known yet.
    int                         m_fan_speed;
    // Bambu Studio 02.09.01.70: the machine's auxiliary fans (P2, and P10 on the H3C) and the speed last
    // written to each, -1 if not known yet.
    std::vector<AuxFanSlot>     m_aux_fan_slots;
    std::vector<int>            m_aux_fan_speeds;
    // Cached from GCodeWriter.
    // Printing extruder IDs, zero based.
    std::vector<unsigned int>   m_extruder_ids;
    // Highest of m_extruder_ids plus 1.
    unsigned int                m_num_extruders { 0 };
    const std::string           m_toolchange_prefix;
    std::vector<int>            m_output_tool_filaments;
    unsigned int filament_of_output_tool(unsigned int tool) const
    {
        return tool < m_output_tool_filaments.size() && m_output_tool_filaments[tool] >= 0 ? unsigned(m_output_tool_filaments[tool]) : tool;
    }
    std::map<unsigned int, std::set<size_t>> m_first_layer_phase_layer_ids;
    // The layer the current filament's fans are set for: 0 while its bed slab is extruded, else the layer itself.
    size_t fan_layer_id(size_t layer_id) const
    {
        auto it = m_first_layer_phase_layer_ids.find(m_current_extruder);
        return it != m_first_layer_phase_layer_ids.end() && it->second.count(layer_id) != 0 ? 0 : layer_id;
    }
    // Referencs GCode::m_config, which is FullPrintConfig. While the PrintObjectConfig slice of FullPrintConfig is being modified,
    // the PrintConfig slice of FullPrintConfig is constant, thus no thread synchronization is required.
    const PrintConfig          &m_config;
    unsigned int                m_current_extruder;
    //BBS: current fan speed
    int                         m_current_fan_speed;
    // EDGE: tool change G-code (followed by ";_FORCE_RESUME_FAN_SPEED") may have set the fan since
    // m_current_fan_speed was written, so the next fan command is written even if it repeats it.
    bool                        m_fan_speed_unknown { false };
    // See last_layer_slowed_down().
    bool                        m_last_layer_slowed_down { false };
    // Edge (min_layer_time_pause): the layer flushed last kept its pause.
    bool                        m_last_layer_paused { false };

    // Orca #17540: times the layers. Its config leaves out filament changes, which the layer time does not count.
    GCodeProcessor              m_layer_timer;
    PrintConfig                 m_layer_timer_config;
    // The last line of each kind that sets an acceleration or another motion limit, and its order.
    std::map<std::string, std::pair<size_t, std::string>> m_motion_settings;
    size_t                      m_motion_settings_count { 0 };
    // Where the layer's timed part starts in its G-code, and the G-code that sets the timer up for it. The whole
    // layer is timed, unless a filament change comes before its first extrusion: then it is timed from that extrusion.
    size_t                      m_timed_from { std::string::npos };
    std::string                 m_timer_setup;
};

}

#endif
