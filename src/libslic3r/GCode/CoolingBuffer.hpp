#ifndef slic3r_CoolingBuffer_hpp_
#define slic3r_CoolingBuffer_hpp_

#include "../libslic3r.h"
#include "../PrintConfig.hpp"
#include "GCodeProcessor.hpp"
#include "../ConsistentLayerTime.hpp"
#include "ObjectFilamentOverrides.hpp"
#include <array>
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
    // Object filament overrides PR 2: leave the object flow-cap tag lines in the output for LayerTimeSpeedSmoothingFilter
    // (it reads and drops them) instead of dropping them here.
    void        set_keep_object_max_volumetric_speed_tags(bool keep) { m_keep_obj_max_vol_tags = keep; }
    // Mixed first slab (review S7): per filament (0-based), the layer ids above the first on which its bed slab is
    // extruded; its fans count those as layer 0. Set before the layers are processed; empty without a bed slab.
    void        set_first_layer_phase_layer_ids(std::map<unsigned int, std::set<size_t>> layer_ids) { m_first_layer_phase_layer_ids = std::move(layer_ids); }
    // last_layer: the last layer of the print (consistent layer time PR 7: with the automatic target every layer is
    // held back and the whole print is returned with the last one).
    std::string process_layer(std::string &&gcode, size_t layer_id, bool flush, bool last_layer = false);
    // Edge (consistent layer time PR 7): the "; CONSISTENT_LAYER_TIME_SUMMARY" comment for after the layers (time added
    // against the same print with the mode off, the target and how it was chosen); empty when the mode does not act.
    std::string consistent_layer_time_summary() const;
    // The automatic target's plan, once the last layer is in; nullptr with a manual target or the mode off.
    const ConsistentLayerTimeAutoPlan *consistent_layer_time_auto_plan() const { return m_clt_auto_done ? &m_clt_plan : nullptr; }
    // Object filament overrides PR 6 (D9): the object visits on which an auxiliary fan override was in force (each start
    // of such a visit: an object fan tag that turns one on or changes its value), and their time in all (s), as the
    // layers were written. Only on a printer with an auxiliary fan; read after the last layer.
    size_t      object_aux_fan_visits() const { return m_obj_aux_visits; }
    double      object_aux_fan_visit_time() const { return m_obj_aux_visit_time; }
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
    // Edge (consistent layer time PR 3): with_pause_moves times the moves of the layer's park-and-return blocks too
    // (without their dwell); by default a block takes no time.
    // Edge (consistent layer time PR 5): with dwell_text, a block's DWELL tag line is timed as that text (the time tower's shuttle).
    float       estimate_layer_time(const std::string &gcode, const std::vector<PerExtruderAdjustments> &per_extruder_adjustments,
                                    bool with_pause_moves = false, const std::string *dwell_text = nullptr);
    void        remember_motion_setting(const std::string &line);
    // The G-code that puts the layer timer in the machine state with this filament at this position.
    std::string timer_setup(unsigned int extruder, const std::vector<float> &position) const;
    // Apply slow down over G-code lines stored in per_extruder_adjustments, enable fan if needed.
    // Returns the adjusted G-code.
    // fan_layer_time >= 0: the fan follows that time instead of layer_time (consistent layer time: the target).
    std::string apply_layer_cooldown(const std::string &gcode, size_t layer_id, float layer_time, std::vector<PerExtruderAdjustments> &per_extruder_adjustments,
                                     float fan_layer_time = -1.f);
    // Edge (consistent layer time, tests/design_consistent_layer_time.md, PR 2): retimes the inner features of a
    // controlled layer towards m_clt_target with the layer timer, instead of the cooling slowdown. Outer walls and
    // every other line keep their speed. Returns the layer time; comment gets the layer's CONSISTENT_LAYER_TIME line.
    // PR 7: with probe, nothing is solved or changed: the probe gets the layer's t_raw, t_min and t_max.
    float       consistent_layer_time(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments, std::string &comment,
                                      ConsistentLayerTimeProbe *probe = nullptr);
    // The layer once parsed: consistent layer time or the cooling slowdown, then the fan. Clears m_gcode. t_off >= 0:
    // the layer's mode-off time, already known (the automatic target's replay).
    std::string cool_layer(size_t layer_id, std::vector<PerExtruderAdjustments> &per_extruder_adjustments, double t_off = -1.);
    // The cooling slowdown of a layer the mode does not control, as with the mode off (resonance avoidance included).
    float       slow_down_layer_as_off(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments);
    // PR 7 (task B): the layer's time as the same print with the mode off would have it: without its CLT_ONLY parts
    // (time tower, the move over it, the wait), with the filament's cooling slowdown, timed from where the mode-off
    // print's previous layer ended. Keeps the parse state of the real layer.
    double      layer_time_off(const std::string &gcode);
    // PR 7: the automatic target, at the last layer: plans it from the probes and cools every held-back layer.
    std::string finish_consistent_layer_time_auto();
    // The layer is one consistent layer time brings to its target.
    bool        consistent_layer_time_controls(size_t layer_id) const { return m_clt_target > 0.f && layer_id + 1 >= m_clt_start_layer; }
    // The layer is at or above the start layer (whatever the target).
    bool        consistent_layer_time_from_start(size_t layer_id) const { return layer_id + 1 >= m_clt_start_layer; }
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

    // Edge (consistent layer time): the target in seconds, already raised to the longest minimum layer time of the
    // filaments in use; 0 = the mode is off (or does nothing: target 0, spiral vase, by object). The first controlled
    // layer, 1-based (layer_id + 1, as the setting counts).
    float                       m_clt_target { 0.f };
    size_t                      m_clt_start_layer { 2 };
    // The extrusion role the G-code is at while it is parsed (role tags are written only when the role changes, so
    // a layer can start without one).
    uint8_t                     m_parse_role { 0 };
    // Edge: and the height of the last height tag (mm), for the filament's adaptive flow table. 0 before the first one.
    float                       m_parse_layer_height { 0.f };
    // Edge (consistent layer time PR 4): the parse is between the time tower's CLT_PACE tags.
    bool                        m_parse_pace { false };
    // Object filament overrides PR 2: the flow cap (mm3/s) of the object the parse is in, from its tag; < 0 = the
    // filament's. GCode writes the tag again on each layer that starts inside such an object, so it resets per parse.
    float                       m_parse_obj_max_vol { -1.f };
    bool                        m_keep_obj_max_vol_tags { false };
    // Object filament overrides PR 3: the fan values of the last object fan tag (ObjectFilamentOverrides::FAN_TAG): part
    // fan min, max, fan-speed layer time, aux fan, optional aux fan; -1 = the filament's own. Kept from layer to layer
    // like the fan speeds themselves (GCode writes a tag only when they change); reset() puts the filament's back.
    // PR 4: also the role fans, the first layers' fan and the slowdown values (ObjectFilamentOverrides::FanValue).
    // The parse starts from these values too: they are the ones in force when the layer starts (the previous layer
    // was written, so every tag of it was read).
    std::array<float, ObjectFilamentOverrides::FAN_VALUES> m_obj_fan {};
    // PR 4: the longest object fan-speed layer time or slowdown layer time in force during the parse; < 0 = none.
    float                       m_parse_obj_threshold { -1.f };
    // A tag set some fan value: M624 (Bambu skippable object) then writes the fans in force again.
    bool                        m_obj_fan_seen { false };
    // PR 6 (D9): an auxiliary fan override is in force (m_obj_fan), and the visits / time counted while one was.
    bool                        m_obj_aux_on { false };
    size_t                      m_obj_aux_visits { 0 };
    double                      m_obj_aux_visit_time { 0. };

    // Edge (consistent layer time PR 7). The mode acts (a manual target above 0, or the automatic target).
    bool                        m_clt_acts { false };
    // The automatic target: every flushed layer is parsed, probed and held back until the last one.
    bool                        m_clt_auto { false };
    bool                        m_clt_auto_done { false };
    float                       m_clt_floor { 0.f };
    struct HeldLayer
    {
        std::string                                           gcode;
        size_t                                                layer_id;
        // The parse state the layer started from, to parse it again at the replay.
        std::vector<float>                                    pos;
        std::map<std::string, std::pair<size_t, std::string>> motion_settings;
        size_t                                                motion_settings_count;
        uint8_t                                               parse_role;
        float                                                 parse_layer_height;
    };
    std::vector<HeldLayer>                m_clt_held;
    std::vector<ConsistentLayerTimeProbe> m_clt_probes;
    ConsistentLayerTimeAutoPlan           m_clt_plan;
    // Task B: the time the mode adds (mode on minus mode off, per layer by the layer timer) and the mode-off time.
    double                      m_clt_time_added { 0. };
    double                      m_clt_time_off { 0. };
    // The mode-off print's parse chain: where its previous layer ended and its motion limits.
    bool                        m_off_init { false };
    std::vector<float>          m_off_pos;
    std::map<std::string, std::pair<size_t, std::string>> m_off_motion_settings;
    size_t                      m_off_motion_settings_count { 0 };
};

}

#endif
