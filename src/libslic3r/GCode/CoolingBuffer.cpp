#include "../GCode.hpp"
#include "CoolingBuffer.hpp"
#include "../ContourZ.hpp"
#include "../LocalesUtils.hpp"
#include "../ConsistentLayerTime.hpp"
#include "../ExtrusionEntity.hpp"
#include "MinLayerTimePause.hpp"
#include "ObjectFilamentOverrides.hpp"
#include <boost/algorithm/string/predicate.hpp>
#include <boost/algorithm/string/replace.hpp>
#include <boost/algorithm/string/trim.hpp>
#include <boost/log/trivial.hpp>
#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <optional>
#include <cstring>
#include <float.h>
#include <string_view>
#include <system_error>
#include <unordered_map>

#if 0
    #define DEBUG
    #define _DEBUG
    #undef NDEBUG
#endif

#include <assert.h>

namespace Slic3r {

// Edge (consistent layer time): the role a ";TYPE:" (or Bambu's "; FEATURE: ") tag line sets, or erNone.
static ExtrusionRole role_of_tag_line(const std::string &sline)
{
    for (const char *tag : { ";TYPE:", "; FEATURE: " })
        if (boost::starts_with(sline, tag))
            return ExtrusionEntity::string_to_role(boost::trim_copy(sline.substr(strlen(tag))));
    return erNone;
}

// Edge (consistent layer time): the inner features the mode may retime (design 6.2). Everything else keeps its
// speed: outer walls above all, and overhangs, bridges, top and bottom surfaces, gap fill, ironing, support
// interface, skirt, brim and the prime tower.
static bool consistent_layer_time_role(ExtrusionRole role)
{
    return role == erPerimeter || role == erInternalInfill || role == erSolidInfill || role == erSupportMaterial;
}

CoolingBuffer::CoolingBuffer(GCode &gcodegen) : m_config(gcodegen.config()), m_toolchange_prefix(gcodegen.writer().toolchange_prefix()), m_current_extruder(0),
    m_layer_timer_config(static_cast<const PrintConfig &>(gcodegen.config()))
{
    // Orca #17540: the layer time leaves out the printer's own filament change times. Edge: and the prepare
    // time, which Edge's processor adds to every total, and the extruder switch time.
    m_layer_timer_config.machine_load_filament_time.value    = 0.;
    m_layer_timer_config.machine_unload_filament_time.value  = 0.;
    m_layer_timer_config.machine_tool_change_time.value      = 0.;
    m_layer_timer_config.machine_prepare_time.value          = 0.;
    m_layer_timer_config.machine_switch_extruder_time.value  = 0.;
    m_aux_fan_slots = collect_aux_fan_slots(m_config);
    m_aux_fan_speeds.assign(m_aux_fan_slots.size(), -1);
    this->reset(gcodegen.writer().get_position());

    const std::vector<Extruder> &extruders = gcodegen.writer().extruders();
    m_extruder_ids.reserve(extruders.size());
    for (const Extruder &ex : extruders) {
        m_num_extruders = std::max(ex.id() + 1, m_num_extruders);
        m_extruder_ids.emplace_back(ex.id());
    }
    // The generator's value: the same filaments (the writer's), so the generator's per-layer decisions match.
    m_clt_target      = gcodegen.consistent_layer_time_target();
    m_clt_start_layer = size_t(std::max(1, m_config.consistent_layer_time_start_layer.value));
    // PR 7: the automatic target holds every layer back until the last one (m_clt_target stays 0 until then).
    m_clt_auto        = m_clt_target <= 0.f && gcodegen.consistent_layer_time_auto();
    m_clt_acts        = m_clt_target > 0.f || m_clt_auto;
    m_clt_floor       = gcodegen.consistent_layer_time_floor();

    // EdgeSlicer, part fan per tool: on Klipper with at least two different fan names. The fans are written from the
    // highest tool down, each name once (Sovol M1D: fan1 of T1-T6, then fan0 of T0, as SovolSlicer writes them).
    // EdgeSlicer print modes: not in Single / Copy / Mirror, which never change the tool (Copy / Mirror repeat every
    // M106 for the right nozzle's fan instead, GCode::GCodeOutputStream).
    if (m_config.gcode_flavor.value == gcfKlipper && ! resolve_print_mode(m_config).forced()) {
        std::vector<std::string> names = m_config.tool_part_fan_name.values;
        for (std::string &name : names)
            boost::trim(name);
        std::vector<std::string> order;
        for (size_t tool = names.size(); tool-- > 0;)
            if (! names[tool].empty() && std::find(order.begin(), order.end(), names[tool]) == order.end())
                order.push_back(names[tool]);
        if (order.size() >= 2) {
            m_tool_part_fan_names = std::move(names);
            m_tool_part_fan_order = std::move(order);
        }
    }
}

std::string CoolingBuffer::tool_part_fan_gcode(unsigned int tool, int fan_speed, unsigned int part_cooling_fan_min_pwm) const
{
    if (tool >= m_tool_part_fan_names.size() || m_tool_part_fan_names[tool].empty())
        return {};
    // The speed of the M106 in force, as a 0..1 fraction of the percent: 50 -> 0.5, 100 -> 1, 35 -> 0.35.
    int percent = std::clamp(fan_speed, 0, 100);
    if (percent > 0 && percent < int(part_cooling_fan_min_pwm))
        percent = std::min(int(part_cooling_fan_min_pwm), 100);
    std::string speed = std::to_string(percent / 100);
    if (const int hundredths = percent % 100; hundredths != 0) {
        speed += '.';
        speed += char('0' + hundredths / 10);
        if (hundredths % 10 != 0)
            speed += char('0' + hundredths % 10);
    }
    std::string out;
    for (const std::string &fan : m_tool_part_fan_order)
        out += "SET_FAN_SPEED FAN=" + fan + " SPEED=" + (fan == m_tool_part_fan_names[tool] ? speed : std::string("0")) + "\n";
    return out;
}

void CoolingBuffer::reset(const Vec3d &position)
{
    // BBS: add I and J axis to store center of arc
    m_current_pos.assign(7, 0.f);
    m_current_pos[0] = float(position.x());
    m_current_pos[1] = float(position.y());
    m_current_pos[2] = float(position.z());
    m_current_pos[4] = float(get_value_at(m_config, m_config.travel_speed, ConfigFlowDomain::Process));
    m_fan_speed = -1;
    std::fill(m_aux_fan_speeds.begin(), m_aux_fan_speeds.end(), -1);
    m_current_fan_speed = -1;
    m_fan_speed_unknown = false;
    m_last_layer_slowed_down = false;
    // Object filament overrides PR 3: the filament's own fans (GCode forgets its last fan tag at the same reset).
    m_obj_fan.fill(-1.f);
    // PR 6: no auxiliary fan override in force; the counts go on.
    m_obj_aux_on = false;
}

struct CoolingLine
{
    enum Type {
        TYPE_SET_TOOL           = 1 << 0,
        TYPE_EXTRUDE_END        = 1 << 1,
        TYPE_OVERHANG_FAN_START = 1 << 2,
        TYPE_OVERHANG_FAN_END   = 1 << 3,
        TYPE_G0                 = 1 << 4,
        TYPE_G1                 = 1 << 5,
        TYPE_ADJUSTABLE         = 1 << 6,
        TYPE_EXTERNAL_PERIMETER = 1 << 7,
        // The line sets a feedrate.
        TYPE_HAS_F              = 1 << 8,
        TYPE_WIPE               = 1 << 9,
        TYPE_G4                 = 1 << 10,
        TYPE_G92                = 1 << 11,
        //BBS: add G2 G3 type
        TYPE_G2                 = 1 << 12,
        TYPE_G3                 = 1 << 13,
        TYPE_FORCE_RESUME_FAN   = 1 << 14,
        TYPE_SUPPORT_INTERFACE_FAN_START     = 1 << 15,
        TYPE_SUPPORT_INTERFACE_FAN_END       = 1 << 16,
        // ORCA: Add support for separate internal bridge fan speed control
        TYPE_INTERNAL_BRIDGE_FAN_START = 1 << 17,
        TYPE_INTERNAL_BRIDGE_FAN_END   = 1 << 18,
        // ORCA: Add support for ironing fan speed control
        TYPE_IRONING_FAN_START         = 1 << 19,
        TYPE_IRONING_FAN_END           = 1 << 20,
        // ZAA (zaa_speed_scaling): this speed block was emitted by the Z-contouring code and
        // its feed rate encodes the local bead height (F_seg proportional to h_seg). Such a
        // block may only ever be slowed PROPORTIONALLY - see slow_down_to_feedrate().
        TYPE_ZAA_SCALED                = 1 << 21,
        // Edge (min_layer_time_pause): a whole park-and-return block, from its START to its END tag.
        TYPE_MIN_LAYER_PAUSE           = 1 << 22,
        // Bambu Studio 02.09.02.62: M624, the start of an object the printer may skip (pre_start_fan_time).
        TYPE_OBJECT_START              = 1 << 23,
        // Object filament overrides PR 2: an object's flow-cap tag, dropped from the output.
        TYPE_OBJ_MAX_VOL               = 1 << 24,
        // Object filament overrides PR 3: an object's fan tag, dropped from the output.
        TYPE_OBJ_FAN                   = 1 << 25,
    };

    CoolingLine(unsigned int type, size_t  line_start, size_t  line_end) :
        type(type), line_start(line_start), line_end(line_end),
        length(0.f), feedrate(0.f), time(0.f), time_max(0.f), slowdown(false) {}

    bool adjustable(bool slowdown_external_perimeters) const {
        return (this->type & TYPE_ADJUSTABLE) && 
               (! (this->type & TYPE_EXTERNAL_PERIMETER) || slowdown_external_perimeters) &&
               this->time < this->time_max;
    }

    bool adjustable() const {
        return (this->type & TYPE_ADJUSTABLE) && this->time < this->time_max;
    }

    size_t  type;
    // Start of this line at the G-code snippet.
    size_t  line_start;
    // End of this line at the G-code snippet.
    size_t  line_end;
    // XY Euclidian length of this segment.
    float   length;
    // Current feedrate, possibly adjusted.
    float   feedrate;
    // Current duration of this segment.
    float   time;
    // Maximum duration of this segment.
    float   time_max;
    // If marked with the "slowdown" flag, the line has been slowed down.
    bool    slowdown;
    // TYPE_MIN_LAYER_PAUSE: the minimum layer time in seconds.
    float   pause_target { 0.f };
    // Edge (consistent layer time, wait only), TYPE_MIN_LAYER_PAUSE: 0 or more = the mode's own wait on a print it cannot
    // even out the speeds of, up to pause_target with this tolerance (clt_wait_state stays 0); -1 = a pause.
    float   wait_tolerance { -1.f };
    // Edge (consistent layer time PR 3), TYPE_MIN_LAYER_PAUSE: 0 = the minimum layer time pause decides the block
    // from pause_target; 1 = the mode keeps it with a wait of clt_wait seconds; 2 = the mode drops it. PR 5: 3 = it keeps
    // it with its DWELL line's shuttle (MinLayerTimePause::shuttle_wait_gcode()) of clt_wait seconds.
    uint8_t clt_wait_state { 0 };
    float   clt_wait { 0.f };
    // Edge: a speed block's height tag (mm), for the filament's adaptive flow table.
    float   layer_height { 0.f };
    // Edge (consistent layer time): a speed block of an inner feature (inner wall, sparse or internal solid infill,
    // support body) the mode may retime, and the filament the block extrudes (mm of E), for its volumetric cap.
    bool    clt_eligible { false };
    float   extruded { 0.f };
    // Object filament overrides PR 2: the flow cap (mm3/s) of the object this block belongs to; < 0 = the filament's.
    float   obj_max_vol { -1.f };
    // Edge (consistent layer time PR 4): a time tower move between the CLT_PACE tags that sets its own feed rate and
    // extrudes: the mode slows these down (and nothing else of the tower) to spend the time a layer lacks.
    bool    clt_pace { false };
};

// Calculate the required per extruder time stretches.
struct PerExtruderAdjustments 
{
    // Calculate the total elapsed time per this extruder, adjusted for the slowdown.
    float elapsed_time_total() const {
        float time_total = 0.f;
        for (const CoolingLine &line : lines)
            time_total += line.time;
        return time_total;
    }
    // Calculate the total elapsed time when slowing down 
    // to the minimum extrusion feed rate defined for the current material.
    float maximum_time_after_slowdown(bool slowdown_external_perimeters) const {
        float time_total = 0.f;
        for (const CoolingLine &line : lines)
            if (line.adjustable(slowdown_external_perimeters)) {
                if (line.time_max == FLT_MAX)
                    return FLT_MAX;
                else
                    time_total += line.time_max;
            } else
                time_total += line.time;
        return time_total;
    }
    // Calculate the adjustable part of the total time.
    float adjustable_time(bool slowdown_external_perimeters) const {
        float time_total = 0.f;
        for (const CoolingLine &line : lines)
            if (line.adjustable(slowdown_external_perimeters))
                time_total += line.time;
        return time_total;
    }
    // Calculate the non-adjustable part of the total time.
    float non_adjustable_time(bool slowdown_external_perimeters) const {
        float time_total = 0.f;
        for (const CoolingLine &line : lines)
            if (! line.adjustable(slowdown_external_perimeters))
                time_total += line.time;
        return time_total;
    }
    // Slow down the adjustable extrusions to the minimum feedrate allowed for the current extruder material.
    // Used by both proportional and non-proportional slow down.
    //
    // ZAA note: this is the terminal case, reached only when the layer cannot make its cooling
    // target even with everything at slow_down_min_speed. Every adjustable line - ZAA-scaled or
    // not - ends at that same floor, so the constant-flow ratio is necessarily flattened here.
    // That is correct: the material's minimum speed is a hard bound, and a layer this starved for
    // time has no speed range left to express the ratio in. Every other regime preserves it.
    float slowdown_to_minimum_feedrate(bool slowdown_external_perimeters) {
        float time_total = 0.f;
        for (CoolingLine &line : lines) {
            if (line.adjustable(slowdown_external_perimeters)) {
                assert(line.time_max >= 0.f && line.time_max < FLT_MAX);
                line.slowdown = true;
                line.time     = line.time_max;
                // A zero time (zero cooling time) would give an infinite feedrate and "G1 F-2147483648".
                if (line.time > 0.f)
                    line.feedrate = line.length / line.time;
            }
            time_total += line.time;
        }
        this->time_total = time_total;
        return time_total;
    }
    // Slow down each adjustable G-code line proportionally by a factor.
    // Used by the proportional slow down.
    float slow_down_proportional(float factor, bool slowdown_external_perimeters) {
        assert(factor >= 1.f);
        float time_total = 0.f;
        for (CoolingLine &line : lines) {
            if (line.adjustable(slowdown_external_perimeters)) {
                line.slowdown = true;
                line.time     = std::min(line.time_max, line.time * factor);
                if (line.time > 0.f)
                    line.feedrate = line.length / line.time;
            }
            time_total += line.time;
        }
        this->time_total = time_total;
        return time_total;
    }

    // Sort the lines, adjustable first, higher feedrate first.
    // Used by non-proportional slow down.
    void sort_lines_by_decreasing_feedrate() {
        std::sort(lines.begin(), lines.end(), [](const CoolingLine &l1, const CoolingLine &l2) {
            bool adj1 = l1.adjustable();
            bool adj2 = l2.adjustable();
            return (adj1 == adj2) ? l1.feedrate > l2.feedrate : adj1;
        });
        for (n_lines_adjustable = 0; 
            n_lines_adjustable < lines.size() && this->lines[n_lines_adjustable].adjustable();
            ++ n_lines_adjustable);
        time_non_adjustable = 0.f;
        for (size_t i = n_lines_adjustable; i < lines.size(); ++ i)
            time_non_adjustable += lines[i].time;
    }

    // Calculate the maximum time stretch when slowing down to min_feedrate.
    // Slowdown to min_feedrate shall be allowed for this extruder's material.
    // Used by non-proportional slow down.
    float time_stretch_when_slowing_down_to_feedrate(float min_feedrate) const {
        float time_stretch = 0.f;
        assert(this->slow_down_min_speed < min_feedrate + EPSILON);
        // ZAA (zaa_speed_scaling): a contoured block's feed rate encodes its local bead height, so
        // it must be scaled, not capped. The factor a capped line at `reference` would experience
        // is what the ZAA lines are stretched by too, which keeps every F_seg/h_seg ratio intact
        // while contributing the same kind of time to the layer budget. `reference` is the fastest
        // non-ZAA adjustable line, i.e. the speed the cap is really acting on.
        const float zaa_factor = this->zaa_proportional_factor(min_feedrate);
        for (size_t i = 0; i < n_lines_adjustable; ++ i) {
            const CoolingLine &line = lines[i];
            if (line.type & CoolingLine::TYPE_ZAA_SCALED) {
                if (zaa_factor > 1.f)
                    time_stretch += line.time * (zaa_factor - 1.f);
            } else if (line.feedrate > min_feedrate)
                time_stretch += line.time * (line.feedrate / min_feedrate - 1.f);
        }
        return time_stretch;
    }

    // The proportional factor a ZAA-scaled block is slowed by when the non-ZAA adjustable lines are
    // capped at `min_feedrate`. Derived from the fastest non-ZAA adjustable line so that ZAA blocks
    // are slowed by the same relative amount the layer as a whole is being slowed by - never pinned
    // to a common speed, which would destroy the constant-flow ratio this feature exists to create.
    //
    // With no non-ZAA adjustable line to reference (a layer that is nothing but contoured moves)
    // the ZAA blocks fall back to the ratio between their own fastest line and the cap, which is
    // the same rule applied to themselves.
    float zaa_proportional_factor(float min_feedrate) const {
        if (min_feedrate <= 0.f)
            return 1.f;
        float reference = 0.f;
        for (size_t i = 0; i < n_lines_adjustable; ++ i)
            if (!(lines[i].type & CoolingLine::TYPE_ZAA_SCALED))
                reference = std::max(reference, lines[i].feedrate);
        if (reference <= 0.f)
            for (size_t i = 0; i < n_lines_adjustable; ++ i)
                if (lines[i].type & CoolingLine::TYPE_ZAA_SCALED)
                    reference = std::max(reference, lines[i].feedrate);
        return float(contour_z_cooling_factor(reference, min_feedrate));
    }

    // Slow down all adjustable lines down to min_feedrate.
    // Slowdown to min_feedrate shall be allowed for this extruder's material.
    // Used by non-proportional slow down.
    void slow_down_to_feedrate(float min_feedrate) {
        assert(this->slow_down_min_speed < min_feedrate + EPSILON);
        // See time_stretch_when_slowing_down_to_feedrate(): ZAA-scaled blocks are slowed by a
        // common FACTOR (preserving F_seg/h_seg across the segments of a contoured path), every
        // other adjustable line is capped at the common ceiling as before.
        const float zaa_factor = this->zaa_proportional_factor(min_feedrate);
        float time_total = 0.f;
        for (size_t i = 0; i < n_lines_adjustable; ++ i) {
            CoolingLine &line = lines[i];
            if (line.type & CoolingLine::TYPE_ZAA_SCALED) {
                if (zaa_factor > 1.f && line.feedrate > 0.f) {
                    // Respect the material's own floor: a ZAA block is never taken below
                    // slow_down_min_speed, the same bound the capped lines observe.
                    const float target = float(contour_z_cooled_feedrate(line.feedrate, zaa_factor,
                                                                        this->slow_down_min_speed));
                    if (target < line.feedrate) {
                        line.time *= line.feedrate / target;
                        line.feedrate = target;
                        line.slowdown = true;
                    }
                }
            } else if (line.feedrate > min_feedrate) {
                line.time *= std::max(1.f, line.feedrate / min_feedrate);
                line.feedrate = min_feedrate;
                line.slowdown = true;
            }
            time_total += line.time;
        }
        this->time_total = time_total;
    }

    // Extruder, for which the G-code will be adjusted.
    unsigned int                extruder_id         = 0;
    // Is the cooling slow down logic enabled for this extruder's material?
    bool                        cooling_slow_down_enabled = false;
    // Slow down the print down to slow_down_min_speed if the total layer time is below slow_down_layer_time.
    float                       slow_down_layer_time = 0.f;
    // Minimum print speed allowed for this extruder.
    float                       slow_down_min_speed     = 0.f;
    
    bool                        dont_slow_down_outer_wall = false;


    // Parsed lines.
    std::vector<CoolingLine>    lines;
    // The following two values are set by sort_lines_by_decreasing_feedrate():
    // Number of adjustable lines, at the start of lines.
    size_t                      n_lines_adjustable  = 0;
    // Non-adjustable time of lines starting with n_lines_adjustable. 
    float                       time_non_adjustable = 0;
    // Current total time for this extruder.
    float                       time_total          = 0;
    // Maximum time for this extruder, when the maximum slow down is applied.
    float                       time_maximum        = 0;

    // Temporaries for processing the slow down. Both thresholds go from 0 to n_lines_adjustable.
    size_t                      idx_line_begin      = 0;
    size_t                      idx_line_end        = 0;
};

// Calculate a new feedrate when slowing down by time_stretch for segments faster than min_feedrate.
// Used by non-proportional slow down.
float new_feedrate_to_reach_time_stretch(
    std::vector<PerExtruderAdjustments*>::const_iterator it_begin, std::vector<PerExtruderAdjustments*>::const_iterator it_end, 
    float min_feedrate, float time_stretch, size_t max_iter = 20)
{
	float new_feedrate = min_feedrate;
    for (size_t iter = 0; iter < max_iter; ++ iter) {
        double nomin = 0;
        double denom = time_stretch;
        for (auto it = it_begin; it != it_end; ++ it) {
			assert((*it)->slow_down_min_speed < min_feedrate + EPSILON);
			for (size_t i = 0; i < (*it)->n_lines_adjustable; ++i) {
				const CoolingLine &line = (*it)->lines[i];
                if (line.feedrate > min_feedrate) {
                    nomin += (double)line.time * (double)line.feedrate;
                    denom += (double)line.time;
                }
            }
        }
        assert(denom > 0);
        if (denom < 0)
            return min_feedrate;
        new_feedrate = (float)(nomin / denom);
        assert(new_feedrate > min_feedrate - EPSILON);
        if (new_feedrate < min_feedrate + EPSILON)
            goto finished;
        for (auto it = it_begin; it != it_end; ++ it)
			for (size_t i = 0; i < (*it)->n_lines_adjustable; ++i) {
				const CoolingLine &line = (*it)->lines[i];
                if (line.feedrate > min_feedrate && line.feedrate < new_feedrate)
                    // Some of the line segments taken into account in the calculation of nomin / denom are now slower than new_feedrate, 
                    // which makes the new_feedrate lower than it should be.
                    // Re-run the calculation with a new min_feedrate limit, so that the segments with current feedrate lower than new_feedrate
                    // are not taken into account.
                    goto not_finished_yet;
            }
        goto finished;
not_finished_yet:
        min_feedrate = new_feedrate;
    }
    // Failed to find the new feedrate for the time_stretch.

finished:
    // Test whether the time_stretch was achieved.
#ifndef NDEBUG
    {
        float time_stretch_final = 0.f;
        for (auto it = it_begin; it != it_end; ++ it)
            time_stretch_final += (*it)->time_stretch_when_slowing_down_to_feedrate(new_feedrate);
        assert(std::abs(time_stretch - time_stretch_final) < EPSILON);
    }
#endif /* NDEBUG */

	return new_feedrate;
}

// Orca #17534: whether the layer cooling slowdown brought an outer wall of this extruder inside the resonance
// avoidance range. Edge: a Z-contoured wall (TYPE_ZAA_SCALED) is left out, its feed rate follows the bead height.
static bool outer_wall_slowed_into_range(const PerExtruderAdjustments &adj, float min_speed, float max_speed)
{
    return std::any_of(adj.lines.begin(), adj.lines.end(), [min_speed, max_speed](const CoolingLine &line) {
        return line.slowdown && (line.type & CoolingLine::TYPE_EXTERNAL_PERIMETER) && ! (line.type & CoolingLine::TYPE_ZAA_SCALED) &&
               line.feedrate > min_speed + EPSILON && line.feedrate < max_speed - EPSILON;
    });
}

// Fixes the outer walls printed at or above max_speed at speed, for the extruders whose walls the slowdown brought into the range.
static void hold_outer_walls(std::vector<PerExtruderAdjustments>       &unslowed,
                             const std::vector<PerExtruderAdjustments> &slowed,
                             float                                      min_speed,
                             float                                      max_speed,
                             float                                      speed)
{
    for (size_t i = 0; i < unslowed.size(); ++i)
        if (outer_wall_slowed_into_range(slowed[i], min_speed, max_speed))
            for (CoolingLine &line : unslowed[i].lines)
                if ((line.type & CoolingLine::TYPE_ADJUSTABLE) && (line.type & CoolingLine::TYPE_EXTERNAL_PERIMETER) &&
                    ! (line.type & CoolingLine::TYPE_ZAA_SCALED) && line.feedrate > max_speed - EPSILON) {
                    line.type &= ~size_t(CoolingLine::TYPE_ADJUSTABLE);
                    line.feedrate = speed;
                    line.time     = line.length / speed;
                    line.slowdown = true;
                }
}

// The longest minimum layer time among the filaments whose layer may slow down.
static float longest_minimum_layer_time(const std::vector<PerExtruderAdjustments> &per_extruder_adjustments)
{
    float longest = 0.f;
    for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
        if (adj.cooling_slow_down_enabled && ! adj.lines.empty())
            longest = std::max(longest, adj.slow_down_layer_time);
    return longest;
}

std::string CoolingBuffer::process_layer(std::string &&gcode, size_t layer_id, bool flush, bool last_layer)
{
    // Cache the input G-code.
    if (m_gcode.empty())
        m_gcode = std::move(gcode);
    else
        m_gcode += gcode;

    std::string out;
    if (flush) {
        // Edge (consistent layer time PR 7, task B): the mode-off print's parse chain starts where this one does.
        if (m_clt_acts && ! m_off_init) {
            m_off_init                  = true;
            m_off_pos                   = m_current_pos;
            m_off_motion_settings       = m_motion_settings;
            m_off_motion_settings_count = m_motion_settings_count;
        }
        // Edge (consistent layer time PR 7, design 5.2): the automatic target needs every layer's times before any
        // layer is solved. Each layer is parsed and probed as it comes and held back, with the parse state it started
        // from; the last layer plans the target and cools them all, in order.
        if (m_clt_auto && ! m_clt_auto_done) {
            HeldLayer held{ std::string(), layer_id, m_current_pos, m_motion_settings, m_motion_settings_count, m_parse_role, m_parse_layer_height };
            std::vector<PerExtruderAdjustments> per_extruder_adjustments = this->parse_layer_gcode(m_gcode, m_current_pos);
            ConsistentLayerTimeProbe probe;
            probe.controlled = this->consistent_layer_time_from_start(layer_id) && m_timed_from != std::string::npos;
            if (probe.controlled) {
                std::string comment;
                this->consistent_layer_time(m_gcode, per_extruder_adjustments, comment, &probe);
            } else {
                this->slow_down_layer_as_off(m_gcode, per_extruder_adjustments);
                probe.t_on = this->estimate_layer_time(m_gcode, per_extruder_adjustments);
            }
            probe.t_off = this->layer_time_off(m_gcode);
            held.gcode  = std::move(m_gcode);
            m_gcode.clear();
            m_clt_held.emplace_back(std::move(held));
            m_clt_probes.emplace_back(probe);
            m_last_layer_slowed_down = false;
            m_last_layer_paused      = false;
            return last_layer ? this->finish_consistent_layer_time_auto() : std::string();
        }
        // This is either an object layer or the very last print layer. Calculate cool down over the collected support layers
        // and one object layer.
        std::vector<PerExtruderAdjustments> per_extruder_adjustments = this->parse_layer_gcode(m_gcode, m_current_pos);
        out = this->cool_layer(layer_id, per_extruder_adjustments);
    }
    return out;
}

std::string CoolingBuffer::finish_consistent_layer_time_auto()
{
    ConsistentLayerTimeAutoParams params;
    params.share         = std::clamp(m_config.consistent_layer_time_auto_percentile.value, 1., 100.) / 100.;
    params.tolerance     = m_config.consistent_layer_time_tolerance.value;
    params.cooling_floor = m_clt_floor;
    params.max_increase  = std::max(0., m_config.consistent_layer_time_max_time_increase.value) / 100.;
    m_clt_plan           = plan_consistent_layer_time_auto(m_clt_probes, params);
    m_clt_auto_done      = true;

    std::string out;
    for (size_t i = 0; i < m_clt_held.size(); ++ i) {
        HeldLayer &held = m_clt_held[i];
        // The parse state the layer started from: the same parse, the same timer setup, so the same times.
        m_current_pos           = held.pos;
        m_motion_settings       = std::move(held.motion_settings);
        m_motion_settings_count = held.motion_settings_count;
        m_parse_role            = held.parse_role;
        m_parse_layer_height    = held.parse_layer_height;
        m_gcode                 = std::move(held.gcode);
        // A layer the mode does not control keeps the constant target: consistent_layer_time_controls() then
        // leaves it to the start layer as with a manual target.
        m_clt_target = float(m_clt_probes[i].controlled ? m_clt_plan.targets[i] : m_clt_plan.target);
        std::vector<PerExtruderAdjustments> per_extruder_adjustments = this->parse_layer_gcode(m_gcode, m_current_pos);
        out += this->cool_layer(held.layer_id, per_extruder_adjustments, m_clt_probes[i].t_off);
    }
    m_clt_target = float(m_clt_plan.target);
    m_clt_held.clear();
    m_clt_held.shrink_to_fit();
    m_last_layer_slowed_down = false;
    m_last_layer_paused      = false;
    return out;
}

float CoolingBuffer::slow_down_layer_as_off(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments)
{
    // Orca #17534: resonance avoidance moved the outer walls out of its range when the G-code was written;
    // the slowdown below does not know the range and may bring them back into it.
    const float ra_min          = float(m_config.min_resonance_avoidance_speed.value);
    const float ra_max          = float(m_config.max_resonance_avoidance_speed.value);
    const bool  avoid_resonance = m_config.resonance_avoidance.value && ra_min > 0.f && ra_max > ra_min;
    std::vector<PerExtruderAdjustments> unslowed;
    if (avoid_resonance)
        unslowed = per_extruder_adjustments;
    float layer_time_stretched = this->slow_down_layer(gcode, per_extruder_adjustments);
    if (avoid_resonance && std::any_of(per_extruder_adjustments.begin(), per_extruder_adjustments.end(),
                                       [ra_min, ra_max](const PerExtruderAdjustments &adj) {
                                           return outer_wall_slowed_into_range(adj, ra_min, ra_max);
                                       })) {
        // Hold those outer walls at the top of the range and slow the rest of the layer more, or at the
        // bottom of the range when that cannot reach the layer time.
        std::vector<PerExtruderAdjustments> held = unslowed;
        hold_outer_walls(held, per_extruder_adjustments, ra_min, ra_max, ra_max);
        float held_time = this->slow_down_layer(gcode, held);
        // A layer up to 0.2% short of its target is accepted.
        if (held_time < 0.998f * std::min(layer_time_stretched, longest_minimum_layer_time(unslowed))) {
            held = std::move(unslowed);
            hold_outer_walls(held, per_extruder_adjustments, ra_min, ra_max, ra_min);
            held_time = this->slow_down_layer(gcode, held);
        }
        per_extruder_adjustments = std::move(held);
        layer_time_stretched     = held_time;
    }
    return layer_time_stretched;
}

// Edge (consistent layer time PR 7): the layer without the G-code only the mode prints (CLT_ONLY_START .. CLT_ONLY_END
// lines, tags included).
static std::string without_clt_only(const std::string &gcode)
{
    std::string out;
    size_t      from = 0;
    for (size_t start; (start = gcode.find(CLT_ONLY_START_TAG, from)) != std::string::npos;) {
        // Only at a line start.
        if (start > 0 && gcode[start - 1] != '\n') {
            out.append(gcode, from, start + 1 - from);
            from = start + 1;
            continue;
        }
        out.append(gcode, from, start - from);
        const size_t end = gcode.find(CLT_ONLY_END_TAG, start);
        if (end == std::string::npos)
            return out;
        from = gcode.find('\n', end);
        from = from == std::string::npos ? gcode.size() : from + 1;
    }
    out.append(gcode, from, std::string::npos);
    return out;
}

double CoolingBuffer::layer_time_off(const std::string &gcode)
{
    const size_t                                          timed_from = m_timed_from;
    std::string                                           setup      = m_timer_setup;
    const uint8_t                                         role       = m_parse_role;
    const float                                           height     = m_parse_layer_height;
    const bool                                            pace       = m_parse_pace;
    std::map<std::string, std::pair<size_t, std::string>> motion     = std::move(m_motion_settings);
    const size_t                                          count      = m_motion_settings_count;

    const std::string stripped = without_clt_only(gcode);
    m_motion_settings          = m_off_motion_settings;
    m_motion_settings_count    = m_off_motion_settings_count;
    std::vector<float>                  pos = m_off_pos.empty() ? m_current_pos : m_off_pos;
    std::vector<PerExtruderAdjustments> per_extruder_adjustments = this->parse_layer_gcode(stripped, pos);
    double                              time = 0.;
    if (m_timed_from != std::string::npos) {
        this->slow_down_layer_as_off(stripped, per_extruder_adjustments);
        time = this->estimate_layer_time(stripped, per_extruder_adjustments);
    }
    m_off_pos                   = std::move(pos);
    m_off_motion_settings       = std::move(m_motion_settings);
    m_off_motion_settings_count = m_motion_settings_count;

    m_timed_from            = timed_from;
    m_timer_setup           = std::move(setup);
    m_parse_role            = role;
    m_parse_layer_height    = height;
    m_parse_pace            = pace;
    m_motion_settings       = std::move(motion);
    m_motion_settings_count = count;
    return time;
}

std::string CoolingBuffer::consistent_layer_time_summary() const
{
    if (! m_clt_acts)
        return {};
    const char *mode = ! m_clt_auto ? "manual" : m_clt_plan.ramp ? "ramp" : "auto";
    return consistent_layer_time_summary_comment(m_clt_time_added, m_clt_time_off, m_clt_auto ? m_clt_plan.target : m_clt_target, mode,
                                                 m_clt_auto && m_clt_plan.over_budget);
}

std::string CoolingBuffer::cool_layer(size_t layer_id, std::vector<PerExtruderAdjustments> &per_extruder_adjustments, double t_off)
{
    std::string out;
    // Edge (consistent layer time PR 7, task B): the layer's mode-off time, before this layer is changed.
    if (m_clt_acts && t_off < 0.)
        t_off = this->layer_time_off(m_gcode);
    // Edge (consistent layer time): a controlled layer is brought to the target by its inner features instead of
    // being slowed down to the minimum layer time (which also slows the outer walls), and its fan follows the
    // target, so every controlled layer gets the same fan.
    if (this->consistent_layer_time_controls(layer_id) && m_timed_from != std::string::npos) {
        std::string comment;
        const float layer_time   = this->consistent_layer_time(m_gcode, per_extruder_adjustments, comment);
        m_last_layer_slowed_down = std::any_of(per_extruder_adjustments.begin(), per_extruder_adjustments.end(),
                                               [](const PerExtruderAdjustments &adj) {
                                                   return std::any_of(adj.lines.begin(), adj.lines.end(),
                                                                      [](const CoolingLine &line) { return line.slowdown; });
                                               });
        m_last_layer_paused = false;
        out = comment + this->apply_layer_cooldown(m_gcode, layer_id, layer_time, per_extruder_adjustments, m_clt_target);
        m_last_layer_slowed_down = m_last_layer_slowed_down || m_last_layer_paused;
        if (m_clt_acts) {
            m_clt_time_added += double(layer_time) - t_off;
            m_clt_time_off += t_off;
        }
        m_gcode.clear();
        return out;
    }
    float layer_time_stretched = this->slow_down_layer_as_off(m_gcode, per_extruder_adjustments);
    if (m_clt_acts) {
        // A layer the mode does not control (the first, those under the start layer) may still print the time tower.
        m_clt_time_added += double(this->estimate_layer_time(m_gcode, per_extruder_adjustments)) - t_off;
        m_clt_time_off += t_off;
    }
    // Record whether any line's F is about to be rewritten with a cooling speed
    // (CoolingLine::slowdown is the flag apply_layer_cooldown() keys the rewrite on).
    m_last_layer_slowed_down = std::any_of(per_extruder_adjustments.begin(), per_extruder_adjustments.end(),
                                           [](const PerExtruderAdjustments &adj) {
                                               return std::any_of(adj.lines.begin(), adj.lines.end(),
                                                                  [](const CoolingLine &line) { return line.slowdown; });
                                           });
    m_last_layer_paused = false;
    out = this->apply_layer_cooldown(m_gcode, layer_id, layer_time_stretched, per_extruder_adjustments);
    // Edge (min_layer_time_pause): a paused layer is as long as it should be; speed smoothing leaves it alone.
    m_last_layer_slowed_down = m_last_layer_slowed_down || m_last_layer_paused;
    m_gcode.clear();
    return out;
}

// Orca #17540: the kind of a line that sets a limit the time estimate follows, such as "M204 P T" or
// "SET_VELOCITY_LIMIT ACCEL", from its command and parameter names; empty for any other line.
static std::string motion_setting_kind(const std::string &line)
{
    const size_t start = line.empty() || (line.front() != ' ' && line.front() != '\t') ? 0 : line.find_first_not_of(" \t");
    if (start >= line.size() || (line[start] != 'M' && line[start] != 'S'))
        return {};
    static constexpr std::array<std::string_view, 7> commands{ "M201", "M203", "M204", "M205", "M221", "M566", "SET_VELOCITY_LIMIT" };
    const size_t           end     = std::min(line.find(';'), line.size());
    const std::string_view command = std::string_view(line).substr(start, std::min(line.find_first_of(" \t", start), end) - start);
    if (std::find(commands.begin(), commands.end(), command) == commands.end())
        return {};
    std::vector<std::string_view> names;
    for (size_t word = start + command.size(); word < end;) {
        word = line.find_first_not_of(" \t", word);
        if (word >= end)
            break;
        const size_t word_end = std::min(line.find_first_of(" \t", word), end);
        const size_t equals   = line.find('=', word);
        names.emplace_back(std::string_view(line).substr(word, equals < word_end ? equals - word : 1));
        word = word_end;
    }
    std::sort(names.begin(), names.end());
    std::string kind(command);
    for (const std::string_view name : names)
        (kind += ' ') += name;
    return kind;
}

void CoolingBuffer::remember_motion_setting(const std::string &line)
{
    if (std::string kind = motion_setting_kind(line); ! kind.empty())
        m_motion_settings[std::move(kind)] = { m_motion_settings_count ++, line };
}

void CoolingBuffer::remember_motion_settings(const std::string &gcode)
{
    for (size_t begin = 0; begin < gcode.size();) {
        const size_t end      = std::min(gcode.find('\n', begin), gcode.size());
        const size_t line_end = end > begin && gcode[end - 1] == '\r' ? end - 1 : end;
        this->remember_motion_setting(gcode.substr(begin, line_end - begin));
        begin = end + 1;
    }
}

std::string CoolingBuffer::timer_setup(unsigned int extruder, const std::vector<float> &position) const
{
    // Edge (per-nozzle process P4): where the G-code names assigned tools, the tool that prints this filament.
    unsigned int tool = extruder;
    for (size_t t = 0; t < m_output_tool_filaments.size(); ++ t)
        if (m_output_tool_filaments[t] == int(extruder)) {
            tool = unsigned(t);
            break;
        }
    std::string setup = m_toolchange_prefix + std::to_string(tool) + '\n';
    setup += m_config.use_relative_e_distances.value ? "M83\n" : "M82\n";
    std::vector<const std::pair<size_t, std::string> *> settings;
    for (const auto &[kind, setting] : m_motion_settings)
        settings.emplace_back(&setting);
    std::sort(settings.begin(), settings.end(), [](const auto *a, const auto *b) { return a->first < b->first; });
    for (const auto *setting : settings)
        (setup += setting->second) += '\n';
    return setup + "G92 X" + float_to_string_decimal_point(position[0]) + " Y" + float_to_string_decimal_point(position[1]) + " Z" +
           float_to_string_decimal_point(position[2]) + " E" +
           float_to_string_decimal_point(m_config.use_relative_e_distances.value ? 0. : position[3]) + '\n';
}

// Parse the layer G-code for the moves, which could be adjusted.
// Return the list of parsed lines, bucketed by an extruder.
std::vector<PerExtruderAdjustments> CoolingBuffer::parse_layer_gcode(const std::string &gcode, std::vector<float> &current_pos)
{
    std::vector<PerExtruderAdjustments> per_extruder_adjustments(m_extruder_ids.size());
    std::vector<size_t>                 map_extruder_to_per_extruder_adjustment(m_num_extruders, 0);
    for (size_t i = 0; i < m_extruder_ids.size(); ++ i) {
        PerExtruderAdjustments &adj         = per_extruder_adjustments[i];
        unsigned int            extruder_id = m_extruder_ids[i];
        adj.extruder_id               = extruder_id;
        adj.cooling_slow_down_enabled = m_config.slow_down_for_layer_cooling.get_at(extruder_id);
        adj.slow_down_layer_time = float(m_config.slow_down_layer_time.get_at(extruder_id));
        adj.slow_down_min_speed           = float(m_config.slow_down_min_speed.get_at(extruder_id));
        // ORCA: To enable dont slow down external perimeters feature per filament (extruder)
        adj.dont_slow_down_outer_wall   = m_config.dont_slow_down_outer_wall.get_at(extruder_id);
        map_extruder_to_per_extruder_adjustment[extruder_id] = i;
    }

    unsigned int      current_extruder  = m_current_extruder;
    // Object filament overrides PR 4: the slowdown values of the object the parse is in (min layer time, min speed,
    // don't slow outer walls, slow down at all; -1 = the filament's), from its fan tag. An object with its own values
    // gets an adjustment of its own per filament (a slowdown group), so the slowdown sorts it by its own minimum
    // layer time like another filament. All -1 = the filament's adjustment, as without overrides. Ignored while
    // consistent layer time acts (design 7.6): that mode keeps the filament's adjustments.
    using OFO = ObjectFilamentOverrides;
    constexpr size_t n_slow = OFO::FAN_VALUES - OFO::FAN_SLOWDOWN_FIRST;
    const bool       obj_slowdown = ! m_clt_acts;
    std::array<float, n_slow> parse_slow;
    parse_slow.fill(-1.f);
    const auto take_obj_values = [this, obj_slowdown, &parse_slow](const std::array<float, OFO::FAN_VALUES> &values) {
        m_parse_obj_threshold = std::max(m_parse_obj_threshold, values[OFO::FAN_LAYER_TIME]);
        if (obj_slowdown) {
            std::copy(values.begin() + OFO::FAN_SLOWDOWN_FIRST, values.end(), parse_slow.begin());
            m_parse_obj_threshold = std::max(m_parse_obj_threshold, values[OFO::FAN_SLOW_DOWN_LAYER_TIME]);
        }
    };
    m_parse_obj_threshold = -1.f;
    take_obj_values(m_obj_fan);
    struct ObjSlowdownGroup { unsigned int extruder; std::array<float, n_slow> values; size_t index; };
    std::vector<ObjSlowdownGroup> obj_slowdown_groups;
    // The adjustment of `extruder` for the slowdown values in force.
    const auto adjustment_index = [&](unsigned int extruder) -> size_t {
        const size_t base = map_extruder_to_per_extruder_adjustment[extruder];
        if (std::all_of(parse_slow.begin(), parse_slow.end(), [](float v) { return v < 0.f; }))
            return base;
        for (const ObjSlowdownGroup &group : obj_slowdown_groups)
            if (group.extruder == extruder && group.values == parse_slow)
                return group.index;
        PerExtruderAdjustments adj;
        const PerExtruderAdjustments &filament = per_extruder_adjustments[base];
        adj.extruder_id               = filament.extruder_id;
        adj.slow_down_layer_time      = parse_slow[0] >= 0.f ? parse_slow[0] : filament.slow_down_layer_time;
        adj.slow_down_min_speed       = parse_slow[1] >= 0.f ? parse_slow[1] : filament.slow_down_min_speed;
        adj.dont_slow_down_outer_wall = parse_slow[2] >= 0.f ? parse_slow[2] > 0.5f : filament.dont_slow_down_outer_wall;
        adj.cooling_slow_down_enabled = parse_slow[3] >= 0.f ? parse_slow[3] > 0.5f : filament.cooling_slow_down_enabled;
        per_extruder_adjustments.emplace_back(std::move(adj));
        obj_slowdown_groups.push_back({ extruder, parse_slow, per_extruder_adjustments.size() - 1 });
        return per_extruder_adjustments.size() - 1;
    };
    // The index is kept with the pointer: a new group may move the vector.
    size_t                  adjustment_idx = adjustment_index(current_extruder);
    PerExtruderAdjustments *adjustment     = &per_extruder_adjustments[adjustment_idx];
    const char       *line_start = gcode.c_str();
    const char       *line_end   = line_start;
    // Index of an existing CoolingLine of the current adjustment, which holds the feedrate setting command
    // for a sequence of extrusion moves.
    size_t            active_speed_modifier = size_t(-1);

    // Orca: Whether we had our first extrusion in this layer.
    bool layer_had_extrusion = false;
    // Orca #17540: a filament change before the first extrusion leaves the time before that extrusion out of the
    // layer time, so the change cannot make a quick layer look long enough.
    bool        changed_filament  = false;
    std::string layer_start_setup = this->timer_setup(current_extruder, current_pos);
    m_timed_from = std::string::npos;
    m_parse_pace = false;
    m_parse_obj_max_vol = -1.f;
    // Bambu Studio 2.9.1 (GCodeEditor.cpp:143, 216, 298-301): walls of circles under the auto circle
    // compensation ("; Slow Down Start" .. "; Slow Down End") keep their speed, which the compensation
    // coefficients were measured at; the layer-time slowdown leaves them alone.
    bool not_join_cooling = false;

    for (; *line_start != 0; line_start = line_end) 
    {
        while (*line_end != '\n' && *line_end != 0)
            ++ line_end;
        // sline will not contain the trailing '\n'.
        std::string sline(line_start, line_end);
        // CoolingLine will contain the trailing '\n'.
        if (*line_end == '\n')
            ++ line_end;
        CoolingLine line(0, line_start - gcode.c_str(), line_end - gcode.c_str());
        line.obj_max_vol = m_parse_obj_max_vol;
        // Edge (min_layer_time_pause): the park-and-return block is one opaque line. It takes no time here (the
        // dwell is decided from the layer time) and returns to where it started, so the position is unchanged.
        if (boost::starts_with(sline, MinLayerTimePause::START_TAG)) {
            const size_t end_tag = gcode.find(MinLayerTimePause::END_TAG, line_end - gcode.c_str());
            if (end_tag != std::string::npos) {
                line_end = gcode.c_str() + end_tag;
                while (*line_end != '\n' && *line_end != 0)
                    ++ line_end;
                if (*line_end == '\n')
                    ++ line_end;
                line.type         = CoolingLine::TYPE_MIN_LAYER_PAUSE;
                line.line_end     = line_end - gcode.c_str();
                line.pause_target = float(atof_decimal_point(std::string_view(sline).substr(strlen(MinLayerTimePause::START_TAG))));
                line.wait_tolerance = MinLayerTimePause::parse_wait_tolerance(sline);
                adjustment->lines.emplace_back(std::move(line));
                continue;
            }
        }
        // Object filament overrides PR 2: the flow cap of the object the following blocks belong to.
        if (boost::starts_with(sline, ObjectFilamentOverrides::MAX_VOLUMETRIC_SPEED_TAG)) {
            m_parse_obj_max_vol = float(atof_decimal_point(std::string_view(sline).substr(strlen(ObjectFilamentOverrides::MAX_VOLUMETRIC_SPEED_TAG))));
            if (! m_keep_obj_max_vol_tags) {
                line.type = CoolingLine::TYPE_OBJ_MAX_VOL;
                adjustment->lines.emplace_back(std::move(line));
            }
            continue;
        }
        // Object filament overrides PR 3: the fans of the object the following lines belong to. Read when the layer is
        // written (apply_layer_cooldown()), never here: a layer may be parsed more than once.
        // PR 4: the parse does read the slowdown values (and the longest layer time), into its own state.
        if (boost::starts_with(sline, ObjectFilamentOverrides::FAN_TAG)) {
            line.type = CoolingLine::TYPE_OBJ_FAN;
            adjustment->lines.emplace_back(std::move(line));
            take_obj_values(OFO::parse_fan_tag(std::string_view(sline).substr(strlen(OFO::FAN_TAG))));
            const size_t index = adjustment_index(current_extruder);
            if (index != adjustment_idx)
                // Another slowdown group: a speed block of the previous one ends here.
                active_speed_modifier = size_t(-1);
            adjustment_idx = index;
            adjustment     = &per_extruder_adjustments[adjustment_idx];
            continue;
        }
        this->remember_motion_setting(sline);
        // Edge (consistent layer time PR 4): the time tower's paced loops.
        if (boost::starts_with(sline, CLT_PACE_START_TAG))
            m_parse_pace = true;
        else if (boost::starts_with(sline, CLT_PACE_END_TAG))
            m_parse_pace = false;
        if (sline.size() > 1 && sline.front() == ';')
            if (const ExtrusionRole role = role_of_tag_line(sline); role != erNone)
                m_parse_role = uint8_t(role);
        read_layer_height_tag(sline, m_parse_layer_height);
        if (boost::starts_with(sline, "G0 "))
            line.type = CoolingLine::TYPE_G0;
        else if (boost::starts_with(sline, "G1 "))
            line.type = CoolingLine::TYPE_G1;
        else if (boost::starts_with(sline, "G92 "))
            line.type = CoolingLine::TYPE_G92;
        else if (boost::starts_with(sline, "G2 "))
            line.type = CoolingLine::TYPE_G2;
        else if (boost::starts_with(sline, "G3 "))
            line.type = CoolingLine::TYPE_G3;
        if (line.type) {
            // G0, G1 or G92
            // With relative E every line's E is a distance of its own: a line without an E word moves the
            // extruder by nothing. Reset the extruder accumulator before the new position is copied from the
            // old one, or a line with no E (the "G1 F.." that opens a path or a wipe) inherits the E of the
            // line before it and is counted as an extruder move of that length.
            if (m_config.use_relative_e_distances.value)
                current_pos[3] = 0.f;
            // Parse the G-code line.
            std::vector<float> new_pos(current_pos);
            const char *c = sline.data() + 3;
            for (;;) {
                // Skip whitespaces.
                for (; *c == ' ' || *c == '\t'; ++ c);
                if (*c == 0 || *c == ';')
                    break;

                //BBS: Parse the axis.
                size_t axis = (*c >= 'X' && *c <= 'Z') ? (*c - 'X') :
                              (*c == 'E') ? 3 : (*c == 'F') ? 4 :
                              (*c == 'I') ? 5 : (*c == 'J') ? 6 : size_t(-1);
                if (axis != size_t(-1)) {
                    ++ c;
                    new_pos[axis] = float(atof_decimal_point(std::string_view(c, sline.data() + sline.size() - c)));
                    if (axis == 4) {
                        // Convert mm/min to mm/sec.
                        new_pos[4] /= 60.f;
                        if ((line.type & CoolingLine::TYPE_G92) == 0)
                            // This is G0 or G1 line and it sets the feedrate. This mark is used for reducing the duplicate F calls.
                            line.type |= CoolingLine::TYPE_HAS_F;
                    } else if (axis == 5 || axis == 6) {
                        // BBS: get position of arc center
                        new_pos[axis] += current_pos[axis - 5];
                    }
                }
                // Skip this word.
                for (; *c != ' ' && *c != '\t' && *c != 0; ++ c);
            }
            bool external_perimeter = boost::contains(sline, ";_EXTERNAL_PERIMETER");
            bool wipe               = boost::contains(sline, ";_WIPE");
            if (external_perimeter)
                line.type |= CoolingLine::TYPE_EXTERNAL_PERIMETER;
            if (wipe)
                line.type |= CoolingLine::TYPE_WIPE;

            if (! layer_had_extrusion && boost::contains(sline, ";_EXTRUDE_SET_SPEED")) {
                layer_had_extrusion = true;
                if (changed_filament) {
                    m_timed_from  = line.line_start;
                    m_timer_setup = this->timer_setup(current_extruder, current_pos);
                    for (PerExtruderAdjustments &adj : per_extruder_adjustments)
                        for (CoolingLine &earlier : adj.lines)
                            earlier.time = earlier.time_max = 0;
                } else {
                    m_timed_from  = 0;
                    m_timer_setup = std::move(layer_start_setup);
                }
            }
            
            // ORCA: Dont slowdown external perimeters for layer time feature
            // use the adjustment pointer to ensure the value for the current extruder (filament) is used.
            bool adjust_external = true;
            if(adjustment->dont_slow_down_outer_wall && external_perimeter) adjust_external = false;
            
            // ORCA: Dont slowdown external perimeters for layer time works by not marking the external perimeter as adjustable, 
            // hence the slowdown algorithm ignores it.
            if (boost::contains(sline, ";_EXTRUDE_SET_SPEED") && ! wipe && adjust_external && ! not_join_cooling) {
                line.type |= CoolingLine::TYPE_ADJUSTABLE;
                // ZAA (zaa_speed_scaling): this block's F encodes the segment's local bead height,
                // so the slowdown must scale it rather than cap it. See CoolingLine::TYPE_ZAA_SCALED.
                if (boost::contains(sline, ZAA_COOLING_MARKER))
                    line.type |= CoolingLine::TYPE_ZAA_SCALED;
                // Edge (consistent layer time): never an outer wall or a ZAA block, whatever the role says, and never a
                // segment the generator slowed below its path's speed (overhang, curled perimeter): it keeps its speed.
                line.clt_eligible = ! external_perimeter && ! (line.type & CoolingLine::TYPE_ZAA_SCALED) &&
                                    ! boost::contains(sline, CLT_FIXED_SPEED_MARKER) &&
                                    consistent_layer_time_role(ExtrusionRole(m_parse_role));
                line.layer_height     = m_parse_layer_height;
                active_speed_modifier = adjustment->lines.size();
            }
            if ((line.type & CoolingLine::TYPE_G92) == 0) {
                //BBS: G0, G1, G2, G3. Calculate the duration.
                float dif[4];
                for (size_t i = 0; i < 4; ++ i)
                    dif[i] = new_pos[i] - current_pos[i];
                float dxy2 = 0;
                //BBS: support to calculate length of arc
                if (line.type & CoolingLine::TYPE_G2 || line.type & CoolingLine::TYPE_G3) {
                    Vec3f start(current_pos[0], current_pos[1], 0);
                    Vec3f end(new_pos[0], new_pos[1], 0);
                    Vec3f center(new_pos[5], new_pos[6], 0);
                    bool is_ccw = line.type & CoolingLine::TYPE_G3;
                    float dxy = ArcSegment::calc_arc_length(start, end, center, is_ccw);
                    dxy2 = dxy * dxy;
                } else {
                    dxy2 = dif[0] * dif[0] + dif[1] * dif[1];
                }
                float dxyz2 = dxy2 + dif[2] * dif[2];
                if (dxyz2 > 0.f) {
                    // Movement in xyz, calculate time from the xyz Euclidian distance.
                    line.length = sqrt(dxyz2);
                } else if (std::abs(dif[3]) > 0.f) {
                    // Movement in the extruder axis.
                    line.length = std::abs(dif[3]);
                }
                line.feedrate = new_pos[4];
                // Edge (consistent layer time): the filament this move extrudes.
                line.extruded = std::max(0.f, dif[3]);
                // Never a move without XY (an unretract with its own F in the tower's wall gaps).
                line.clt_pace = m_parse_pace && (line.type & CoolingLine::TYPE_HAS_F) && ! (line.type & CoolingLine::TYPE_ADJUSTABLE) &&
                                line.extruded > 0.f && line.length > 0.f && line.feedrate > 0.f &&
                                ((line.type & (CoolingLine::TYPE_G2 | CoolingLine::TYPE_G3)) || dif[0] != 0.f || dif[1] != 0.f);
                assert((line.type & CoolingLine::TYPE_ADJUSTABLE) == 0 || line.feedrate > 0.f);
                if (line.length > 0)
                    line.time = line.length / line.feedrate;
                line.time_max = line.time;
                if ((line.type & CoolingLine::TYPE_ADJUSTABLE) || active_speed_modifier != size_t(-1))
                    line.time_max = (adjustment->slow_down_min_speed == 0.f) ? FLT_MAX : std::max(line.time, line.length / adjustment->slow_down_min_speed);
                // BBS: add G2 and G3 support
                if (active_speed_modifier < adjustment->lines.size() && ((line.type & CoolingLine::TYPE_G1) ||
                                                                         (line.type & CoolingLine::TYPE_G2) ||
                                                                         (line.type & CoolingLine::TYPE_G3))) {
                    // Inside the ";_EXTRUDE_SET_SPEED" blocks, there must not be a G1 Fxx entry.
                    assert((line.type & CoolingLine::TYPE_HAS_F) == 0);
                    CoolingLine &sm = adjustment->lines[active_speed_modifier];
                    assert(sm.feedrate > 0.f);
                    sm.length   += line.length;
                    sm.time     += line.time;
                    sm.extruded += line.extruded;
                    if (sm.time_max != FLT_MAX) {
                        if (line.time_max == FLT_MAX)
                            sm.time_max = FLT_MAX;
                        else
                            sm.time_max += line.time_max;
                    }
                    // Don't store this line.
                    line.type = 0;
                }
            }
            current_pos = std::move(new_pos);
        } else if (boost::starts_with(sline, ";_EXTRUDE_END")) {
            line.type = CoolingLine::TYPE_EXTRUDE_END;
            active_speed_modifier = size_t(-1);
        } else if (boost::starts_with(sline, m_toolchange_prefix)) {
            unsigned int new_extruder = 0;
            auto ret = std::from_chars(sline.data() + m_toolchange_prefix.size(), sline.data() + sline.size(), new_extruder);
            if (std::errc::invalid_argument != ret.ec) {
                new_extruder = filament_of_output_tool(new_extruder);
                // Only change extruder in case the number is meaningful. User could provide an out-of-range index through custom gcodes -
                // those shall be ignored.
                if (new_extruder < map_extruder_to_per_extruder_adjustment.size()) {
                    if (new_extruder != current_extruder) {
                        // Switch the tool.
                        line.type        = CoolingLine::TYPE_SET_TOOL;
                        current_extruder = new_extruder;
                        // Object filament overrides PR 4: the new filament's slowdown group for the values in force.
                        adjustment_idx   = adjustment_index(current_extruder);
                        adjustment       = &per_extruder_adjustments[adjustment_idx];
                        changed_filament |= ! layer_had_extrusion;
                    }
                } else {
                    // Only log the error in case of MM printer. Single extruder printers likely ignore any T anyway.
                    // Reserved BBL special T markers (T1000/T65535/...) are not toolchanges; don't warn.
                    if (map_extruder_to_per_extruder_adjustment.size() > 1 && !is_bbl_special_tool_command((int) new_extruder))
                        BOOST_LOG_TRIVIAL(error) << "CoolingBuffer encountered an invalid toolchange, maybe from a custom gcode: " << sline;
                }
            }
        } else if (boost::starts_with(sline, ";_OVERHANG_FAN_START")) {
            line.type = CoolingLine::TYPE_OVERHANG_FAN_START;
        } else if (boost::starts_with(sline, ";_OVERHANG_FAN_END")) {
            line.type = CoolingLine::TYPE_OVERHANG_FAN_END;
        } else if (boost::starts_with(sline, ";_INTERNAL_BRIDGE_FAN_START")) { // ORCA: Add support for separate internal bridge fan speed control
            line.type = CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START;
        } else if (boost::starts_with(sline, ";_INTERNAL_BRIDGE_FAN_END")) { // ORCA: Add support for separate internal bridge fan speed control
            line.type = CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_END;
        } else if (boost::starts_with(sline, ";_SUPP_INTERFACE_FAN_START")) {
            line.type = CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START;
        } else if (boost::starts_with(sline, ";_SUPP_INTERFACE_FAN_END")) {
            line.type = CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END;
        } else if (boost::starts_with(sline, ";_IRONING_FAN_START")) { // ORCA: Add support for ironing fan speed control
            line.type = CoolingLine::TYPE_IRONING_FAN_START;
        } else if (boost::starts_with(sline, ";_IRONING_FAN_END")) { // ORCA: Add support for ironing fan speed control
            line.type = CoolingLine::TYPE_IRONING_FAN_END;
        } else if (boost::starts_with(sline, "G4 ")) {
            // Parse the wait time.
            line.type = CoolingLine::TYPE_G4;
            // Only look for the parameters before a trailing comment ("G4 P500 ; Settle" has no S parameter).
            // find() returns npos when a parameter is absent, so compare against npos, not 0.
            const size_t comment = sline.find(';', 3);
            const size_t limit   = comment == std::string::npos ? sline.size() : comment;
            const auto   find_param = [&sline, limit](char letter) {
                const size_t pos = sline.find(letter, 3);
                return pos < limit ? pos : std::string::npos;
            };
            const size_t pos_S = find_param('S');
            const size_t pos_P = find_param('P');
            // S is seconds, P is milliseconds; a G4 with neither (or without a number) adds no time.
            line.time = line.time_max = float(
                (pos_S != std::string::npos) ? atof_decimal_point(sline.c_str() + pos_S + 1) :
                (pos_P != std::string::npos) ? atof_decimal_point(sline.c_str() + pos_P + 1) * 0.001 : 0.);
        } else if (boost::starts_with(sline, ";_FORCE_RESUME_FAN_SPEED")) {
            line.type = CoolingLine::TYPE_FORCE_RESUME_FAN;
        } else if (boost::starts_with(sline, "M624 ")) {
            line.type = CoolingLine::TYPE_OBJECT_START;
        } else if (boost::starts_with(sline, "; Slow Down Start")) {
            not_join_cooling = true;
        } else if (boost::starts_with(sline, "; Slow Down End")) {
            not_join_cooling = false;
        }

        if (line.type != 0)
            adjustment->lines.emplace_back(std::move(line));
    }

    // A layer without extrusion is not timed.
    if (! layer_had_extrusion)
        for (PerExtruderAdjustments &adj : per_extruder_adjustments)
            for (CoolingLine &line : adj.lines)
                line.time = line.time_max = 0;

    return per_extruder_adjustments;
}

// Slow down an extruder range to slow_down_layer_time.
// Return the total time for the complete layer.
static inline void extruder_range_slow_down_non_proportional(
    std::vector<PerExtruderAdjustments*>::iterator it_begin,
    std::vector<PerExtruderAdjustments*>::iterator it_end,
    float time_stretch)
{
    // Slow down. Try to equalize the feedrates.
    std::vector<PerExtruderAdjustments*> by_min_print_speed(it_begin, it_end);
    // Find the next highest adjustable feedrate among the extruders.
    float feedrate = 0;
    for (PerExtruderAdjustments *adj : by_min_print_speed) {
        adj->idx_line_begin = 0;
        adj->idx_line_end   = 0;
        if (adj->idx_line_begin < adj->n_lines_adjustable && adj->lines[adj->idx_line_begin].feedrate> feedrate)
            feedrate = adj->lines[adj->idx_line_begin].feedrate;
    }
    assert(feedrate > 0.f);
    // Sort by slow_down_min_speed, maximum speed first.
    std::sort(by_min_print_speed.begin(), by_min_print_speed.end(), 
        [](const PerExtruderAdjustments *p1, const PerExtruderAdjustments *p2){ return p1->slow_down_min_speed > p2->slow_down_min_speed; });
    // Slow down, fast moves first.
    for (;;) {
        // For each extruder, find the span of lines with a feedrate close to feedrate.
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            for (adj->idx_line_end = adj->idx_line_begin;
                adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate - EPSILON;
                 ++ adj->idx_line_end) ;
        }
        // Find the next highest adjustable feedrate among the extruders.
        float feedrate_next = 0.f;
        for (PerExtruderAdjustments *adj : by_min_print_speed)
            if (adj->idx_line_end < adj->n_lines_adjustable && adj->lines[adj->idx_line_end].feedrate > feedrate_next)
                feedrate_next = adj->lines[adj->idx_line_end].feedrate;
        // Slow down, limited by max(feedrate_next, slow_down_min_speed).
        for (auto adj = by_min_print_speed.begin(); adj != by_min_print_speed.end();) {
            // Slow down at most by time_stretch.
            if ((*adj)->slow_down_min_speed == 0.f) {
                // All the adjustable speeds are now lowered to the same speed,
                // and the minimum speed is set to zero.
                float time_adjustable = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_adjustable += (*it)->adjustable_time(true);
                float rate = (time_adjustable + time_stretch) / time_adjustable;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_proportional(rate, true);
                return;
            } else {
                float feedrate_limit = std::max(feedrate_next, (*adj)->slow_down_min_speed);
                bool  done           = false;
                float time_stretch_max = 0.f;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    time_stretch_max += (*it)->time_stretch_when_slowing_down_to_feedrate(feedrate_limit);
                if (time_stretch_max >= time_stretch) {
                    feedrate_limit = new_feedrate_to_reach_time_stretch(adj, by_min_print_speed.end(), feedrate_limit, time_stretch, 20);
                    done = true;
                } else
                    time_stretch -= time_stretch_max;
                for (auto it = adj; it != by_min_print_speed.end(); ++ it)
                    (*it)->slow_down_to_feedrate(feedrate_limit);
                if (done)
                    return;
            }
            // Skip the other extruders with nearly the same slow_down_min_speed, as they have been processed already.
            auto next = adj;
            for (++ next; next != by_min_print_speed.end() && (*next)->slow_down_min_speed > (*adj)->slow_down_min_speed - EPSILON; ++ next);
            adj = next;
        }
        if (feedrate_next == 0.f)
            // There are no other extrusions available for slow down.
            break;
        for (PerExtruderAdjustments *adj : by_min_print_speed) {
            adj->idx_line_begin = adj->idx_line_end;
            feedrate = feedrate_next;
        }
    }
}

// Calculate slow down for all the extruders.
float CoolingBuffer::calculate_layer_slowdown(std::vector<PerExtruderAdjustments> &per_extruder_adjustments, float time_scale)
{
    // Sort the extruders by an increasing slow_down_layer_time.
    // The layers with a lower slow_down_layer_time are slowed down
    // together with all the other layers with slow_down_layer_time above.
    std::vector<PerExtruderAdjustments*> by_slowdown_time;
    by_slowdown_time.reserve(per_extruder_adjustments.size());
    // Only insert entries, which are adjustable (have cooling enabled and non-zero stretchable time).
    // Collect total print time of non-adjustable extruders.
    float elapsed_time_total0 = 0.f;
    for (PerExtruderAdjustments &adj : per_extruder_adjustments) {
        // Curren total time for this extruder.
        adj.time_total  = adj.elapsed_time_total();
        // Maximum time for this extruder, when all extrusion moves are slowed down to min_extrusion_speed.
        adj.time_maximum = adj.maximum_time_after_slowdown(true);
        if (adj.cooling_slow_down_enabled && adj.lines.size() > 0) {
            by_slowdown_time.emplace_back(&adj);
            // sorts the lines, also sets adj.time_non_adjustable
            adj.sort_lines_by_decreasing_feedrate();
        } else
            elapsed_time_total0 += adj.elapsed_time_total();
    }

    std::sort(by_slowdown_time.begin(), by_slowdown_time.end(),
        [](const PerExtruderAdjustments *adj1, const PerExtruderAdjustments *adj2)
            { return adj1->slow_down_layer_time < adj2->slow_down_layer_time; });

    for (auto cur_begin = by_slowdown_time.begin(); cur_begin != by_slowdown_time.end(); ++ cur_begin) {
        PerExtruderAdjustments &adj = *(*cur_begin);
        // Calculate the current adjusted elapsed_time_total over the non-finalized extruders.
        float total = elapsed_time_total0;
        for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
            total += (*it)->time_total;
        float slow_down_layer_time = adj.slow_down_layer_time * time_scale * 1.001f;
        if (total > slow_down_layer_time) {
            // The current total time is above the minimum threshold of the rest of the extruders, don't adjust anything.
        } else {
            // Adjust this and all the following (higher m_config.slow_down_layer_time) extruders.
            // Sum maximum slow down time as if everything was slowed down including the external perimeters.
            float max_time = elapsed_time_total0;
            for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                max_time += (*it)->time_maximum;
            if (max_time > slow_down_layer_time) {
                extruder_range_slow_down_non_proportional(cur_begin, by_slowdown_time.end(), slow_down_layer_time - total);
            } else {
                // Slow down to maximum possible.
                for (auto it = cur_begin; it != by_slowdown_time.end(); ++ it)
                    (*it)->slowdown_to_minimum_feedrate(true);
            }
        }
        elapsed_time_total0 += adj.elapsed_time_total();
    }

    return elapsed_time_total0;
}

float CoolingBuffer::estimate_layer_time(const std::string &gcode, const std::vector<PerExtruderAdjustments> &per_extruder_adjustments,
                                         bool with_pause_moves, const std::string *dwell_text)
{
    if (m_timed_from == std::string::npos)
        return 0.f;
    // The lines whose text is replaced or left out of the timed G-code.
    std::vector<const CoolingLine *> edited;
    for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
        for (const CoolingLine &line : adj.lines)
            if (line.line_start >= m_timed_from &&
                // Edge (min_layer_time_pause): the park-and-return block takes no time; its dwell is decided from this time.
                (line.slowdown || (line.type & CoolingLine::TYPE_MIN_LAYER_PAUSE)))
                edited.emplace_back(&line);
    std::sort(edited.begin(), edited.end(), [](const CoolingLine *l1, const CoolingLine *l2) { return l1->line_start < l2->line_start; });

    std::string timed = m_timer_setup;
    size_t      from  = m_timed_from;
    for (const CoolingLine *line : edited) {
        timed.append(gcode, from, line->line_start - from);
        if ((line->type & CoolingLine::TYPE_MIN_LAYER_PAUSE) && with_pause_moves) {
            // Edge (consistent layer time PR 3): the block's moves, as written; its tags are comments and its
            // dwell is not there yet.
            const std::string_view block(gcode.data() + line->line_start, line->line_end - line->line_start);
            const size_t           dwell = dwell_text != nullptr ? block.find(MinLayerTimePause::DWELL_TAG) : std::string_view::npos;
            if (dwell == std::string_view::npos)
                timed.append(block);
            else {
                // Edge (consistent layer time PR 5): the DWELL tag line as the text that will stand for it.
                const size_t dwell_end = block.find('\n', dwell);
                timed.append(block.substr(0, dwell));
                timed += *dwell_text;
                if (dwell_end != std::string_view::npos)
                    timed.append(block.substr(dwell_end + 1));
            }
        } else if (! (line->type & CoolingLine::TYPE_MIN_LAYER_PAUSE)) {
            // A slowed line gets its new feed rate, as apply_layer_cooldown() writes it: the F word is the
            // last one before the comment. Edge: the line keeps its other words.
            const std::string_view text(gcode.data() + line->line_start, line->line_end - line->line_start);
            const std::string_view body = text.substr(0, std::min(text.find(';'), text.find('\n')));
            const size_t           f    = body.find(" F");
            if (f == std::string_view::npos)
                timed.append(text);
            else
                (timed.append(body.substr(0, f)) += " F") += std::to_string(int(std::floor(60. * line->feedrate + 0.5))) + '\n';
        }
        from = line->line_end;
    }
    timed.append(gcode, from, std::string::npos);
    // Plans the last moves to a stop. Edge's processor leaves the move queue alone on a G4 without a time, so
    // the dwell is a millisecond, taken off below.
    timed += "\nG4 P1\n";

    m_layer_timer.reset();
    m_layer_timer.initialize(std::string());
    m_layer_timer.apply_config(m_layer_timer_config);
    m_layer_timer.process_buffer(timed);
    // Edge: the planning time, which leaves out the firmware flush time that only the estimate counts (H2C, H2D,
    // H3C ";VG1" moves and "SYNC T" waits). That time must never move a G-code line (owner, 2026-11-23).
    return std::max(0.f, m_layer_timer.get_planning_time(PrintEstimatedStatistics::ETimeMode::Normal) - 0.001f);
}

float CoolingBuffer::consistent_layer_time(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments, std::string &comment,
                                          ConsistentLayerTimeProbe *probe)
{
    // The speed blocks the mode may retime, with their own speed (mm/s), the filament's maximum volumetric speed as a
    // speed cap for a speed-up, and its minimum print speed as a floor for a slowdown. A block already at or below that
    // floor is left alone, as the cooling slowdown leaves it. Blocks before the timed part (a filament change before
    // the layer's first extrusion) take no layer time and are left alone too.
    struct Eligible
    {
        CoolingLine *line;
        float        speed;
        float        cap;
        float        floor;
    };
    std::vector<Eligible> eligible;
    for (PerExtruderAdjustments &adj : per_extruder_adjustments) {
        const unsigned int filament = adj.extruder_id;
        const double       filament_max_vol = get_value_at(m_config, m_config.filament_max_volumetric_speed, ConfigFlowDomain::Filament, filament);
        const double       diameter = m_config.filament_diameter.get_at(filament);
        const double       area     = 0.25 * PI * diameter * diameter;
        // Edge: the filament's own speed limit (mm/s, 0 = none) caps a speed-up too.
        const double            max_print_speed = ResolvedFilamentFlow::uncached_max_print_speed(m_config, filament);
        const AdaptiveFlowTable flow_table      = ResolvedFilamentFlow::uncached_adaptive_table(m_config, filament);
        for (CoolingLine &line : adj.lines) {
            if (! line.clt_eligible || ! (line.type & CoolingLine::TYPE_ADJUSTABLE) || line.length <= 0.f || line.feedrate <= 0.f ||
                line.time <= 0.f || line.line_start < m_timed_from)
                continue;
            if (adj.slow_down_min_speed > 0.f && line.feedrate <= adj.slow_down_min_speed + 1e-3f)
                continue;
            float cap = FLT_MAX;
            // Object filament overrides PR 2: an object's own flow cap replaces the filament's (0 = no cap).
            const double max_vol = line.obj_max_vol >= 0.f ? double(line.obj_max_vol) : filament_max_vol;
            if (max_vol > 0. && area > 0. && line.extruded > 0.f) {
                const double mm3_per_mm = double(line.extruded) * area / double(line.length);
                if (mm3_per_mm > 0.)
                    cap = std::max(line.feedrate, float(max_vol / mm3_per_mm));
            }
            if (max_print_speed > 0.)
                cap = std::max(line.feedrate, std::min(cap, float(max_print_speed)));
            if (! flow_table.empty() && area > 0. && line.extruded > 0.f)
                cap = std::max(line.feedrate, std::min(cap, float(flow_table.max_flow_at(line.layer_height) * line.length / (line.extruded * area))));
            eligible.push_back({ &line, line.feedrate, cap, adj.slow_down_min_speed });
        }
    }

    // Edge: below this factor every eligible line sits at its minimum print speed, so the layer time no longer grows.
    // The cooling floor's search starts there rather than at a factor of 0.02: from 0.02 it spent most of its
    // timer runs on that flat stretch and, out of runs, kept the slowest point it had, well past the floor (PR 2:
    // layers at 9.4-9.6 s for an 8 s floor).
    double all_clamped = 0.;
    if (! eligible.empty()) {
        all_clamped = 1.;
        for (const Eligible &e : eligible)
            all_clamped = std::min(all_clamped, double(e.floor > 0.f ? e.floor : 0.1f) / double(e.speed));
    }

    const auto set_factor = [&eligible](double factor) {
        for (Eligible &e : eligible) {
            float speed = e.speed;
            if (factor > 1.)
                speed = std::min(float(e.speed * factor), e.cap);
            else if (factor < 1.)
                speed = std::max(float(e.speed * factor), e.floor > 0.f ? e.floor : 0.1f);
            CoolingLine &line = *e.line;
            // A block whose F word stays the same is not rewritten.
            line.slowdown = std::lround(60. * speed) != std::lround(60. * e.speed);
            line.feedrate = line.slowdown ? speed : e.speed;
            line.time     = line.length / line.feedrate;
        }
    };
    const auto time_at = [&](double factor) {
        set_factor(factor);
        return double(this->estimate_layer_time(gcode, per_extruder_adjustments));
    };

    const double t_raw = time_at(1.);
    ConsistentLayerTimeParams params;
    params.target        = m_clt_target;
    params.tolerance     = m_config.consistent_layer_time_tolerance.value;
    params.max_speedup   = m_config.consistent_layer_time_max_speedup.value / 100.;
    params.max_slowdown  = m_config.consistent_layer_time_max_slowdown.value / 100.;
    params.cooling_floor = longest_minimum_layer_time(per_extruder_adjustments);
    params.floor_factor  = std::max(params.floor_factor, all_clamped);

    // Edge (consistent layer time PR 3): the layer's park-and-return block, which the generator writes on a controlled
    // layer while the wait is on (none on the last layer, or when there is nowhere to park). With it, a short layer
    // waits for the rest instead of being slowed down to its cooling floor: the wait reaches the target, which is
    // never under the floor.
    const bool               wait_mode = m_config.consistent_layer_time_wait.value != cltwOff;
    std::vector<CoolingLine *> blocks;
    if (wait_mode)
        for (PerExtruderAdjustments &adj : per_extruder_adjustments)
            for (CoolingLine &line : adj.lines)
                if ((line.type & CoolingLine::TYPE_MIN_LAYER_PAUSE) && line.line_start >= m_timed_from)
                    blocks.push_back(&line);
    std::sort(blocks.begin(), blocks.end(), [](const CoolingLine *l1, const CoolingLine *l2) { return l1->line_start < l2->line_start; });
    const double floor_time = params.cooling_floor;
    if (! blocks.empty())
        params.cooling_floor = 0.;

    // Edge (consistent layer time PR 4): the time tower's paced loops (only their own F words; the moves after a paced
    // F take it too). They spend what the inner features could not, from their speed down to the tower's slowest
    // speed; then the wait covers the rest. Before them the cooling floor is left to the tower (and the wait).
    struct Paced
    {
        CoolingLine *line;
        float        speed;
    };
    std::vector<Paced> paced;
    float              pace_normal = 0.f;
    for (PerExtruderAdjustments &adj : per_extruder_adjustments)
        for (CoolingLine &line : adj.lines)
            if (line.clt_pace && line.line_start >= m_timed_from) {
                paced.push_back({ &line, line.feedrate });
                pace_normal = std::max(pace_normal, line.feedrate);
            }
    if (! paced.empty())
        params.cooling_floor = 0.;
    const auto set_pace = [&paced](double speed) {
        for (Paced &p : paced) {
            const float s = std::min(p.speed, float(speed));
            p.line->slowdown = std::lround(60. * s) != std::lround(60. * p.speed);
            p.line->feedrate = p.line->slowdown ? s : p.speed;
            p.line->time     = p.line->length / p.line->feedrate;
        }
    };

    // Edge (consistent layer time PR 7): the automatic target's probe. The times the solve below would see: at factor 1,
    // at the speed-up cap (the solver's first run on a long layer, with the same G-code and timer), and the slowest
    // without a wait. Nothing is kept: the layer is solved later, from a fresh parse.
    if (probe != nullptr) {
        probe->t_raw = t_raw;
        probe->t_min = t_raw;
        if (! eligible.empty() && t_raw > 0. && params.max_speedup > 1e-9)
            probe->t_min = time_at(1. + params.max_speedup);
        if (! blocks.empty())
            probe->t_max = std::numeric_limits<double>::infinity();
        else {
            set_factor(1. / (1. + std::max(0., params.max_slowdown)));
            if (! paced.empty() && pace_normal > 0.f)
                set_pace(std::max(1., m_config.consistent_layer_time_tower_min_speed.value));
            probe->t_max = std::max(t_raw, double(this->estimate_layer_time(gcode, per_extruder_adjustments)));
        }
        set_factor(1.);
        set_pace(pace_normal);
        return float(t_raw);
    }

    ConsistentLayerTimeResult result;
    result.time = t_raw;
    if (! eligible.empty() && t_raw > 0.)
        result = solve_consistent_layer_time(t_raw, time_at, params);
    else if (t_raw > 0.) {
        // Nothing to retime: the layer is reported as it is.
        result.status = consistent_layer_time_status(t_raw, m_clt_target, params.tolerance);
    }
    set_factor(result.factor);

    // A paced layer still under its cooling floor with no wait to follow is slowed down to the floor by its inner
    // features, as before the tower (never by the outer wall); the tower keeps its pace.
    const auto floor_redo = [&]() {
        ConsistentLayerTimeParams floor_params = params;
        floor_params.cooling_floor             = floor_time;
        const double                    t_one   = time_at(1.);
        const ConsistentLayerTimeResult floored = solve_consistent_layer_time(t_one, time_at, floor_params);
        set_factor(floored.factor);
        const double pace_now = result.pace;
        const double wait_now = result.wait;
        result                = floored;
        result.pace           = pace_now;
        result.wait           = wait_now;
    };

    if (! paced.empty() && pace_normal > 0.f && result.time > 0.) {
        const double min_speed = std::max(1., m_config.consistent_layer_time_tower_min_speed.value);
        const auto   time_at_pace = [&](double f) {
            set_pace(f * pace_normal);
            return double(this->estimate_layer_time(gcode, per_extruder_adjustments));
        };
        // Review #1528 (e): the pace never ends under the filament's minimum layer time.
        const ConsistentLayerTimePace pace = solve_consistent_layer_time_pace(result.time, min_speed / pace_normal, time_at_pace, m_clt_target,
                                                                              params.tolerance, floor_time);
        set_pace(pace.factor * pace_normal);
        if (pace.factor < 1. - 1e-9) {
            result.time   = pace.time;
            result.pace   = pace.factor * pace_normal;
            result.status = consistent_layer_time_status(result.time, m_clt_target, params.tolerance);
        }
        // Without a wait to follow, a layer still under its cooling floor is slowed down to it as before.
        if (blocks.empty() && floor_time > 0. && result.time < floor_time - 1e-6 && ! eligible.empty())
            floor_redo();
    }

    if (wait_mode) {
        result.wait = 0.;
        // Wait when the layer is still short of the target by more than the tolerance, or under the cooling floor
        // (a target within the tolerance of the floor), and the shortfall is worth a park (as the pause's 0.5 s).
        const double target    = m_clt_target;
        const bool   short_of  = result.time < target - params.tolerance - 1e-6 || result.time < floor_time - MinLayerTimePause::MIN_PAUSE_S;
        bool         keep      = false;
        if (! blocks.empty() && short_of && target - result.time >= MinLayerTimePause::MIN_PAUSE_S - 1e-6) {
            // The park and return moves take time of their own: the wait is what is left after them.
            const double t_moves = double(this->estimate_layer_time(gcode, per_extruder_adjustments, true));
            const double wait    = std::max(0., target - t_moves);
            const double t_kept  = t_moves + wait;
            // Kept when it lands in the band (a layer in the band but under the cooling floor still waits, even if
            // the park takes it past the target), or at least closer to the target than without it. A park further
            // away than the time the layer lacks would overshoot: then the block is dropped.
            if (std::abs(t_kept - target) <= params.tolerance || std::abs(t_kept - target) < std::abs(result.time - target)) {
                keep        = true;
                result.wait = wait;
                result.time = t_kept;
            }
        }
        // Review #1528 (e): a paced layer the wait leaves under the cooling floor (short of it by less than a park is
        // worth, or the park dropped) is slowed down to the floor by its inner features.
        if (! keep && ! paced.empty() && floor_time > 0. && result.time < floor_time - 1e-6 && ! eligible.empty())
            floor_redo();
        // Edge (consistent layer time PR 5, D10): a wait over the time tower whose DWELL line carries a span travels
        // over the tower instead of standing. Its moves are timed once with the layer (acceleration, the rounded feed
        // rate) and the shuttle's own time corrected by what that adds, so the layer still lands on the wait's time.
        float shuttle_seconds = -1.f;
        if (keep && result.wait > 0.) {
            const std::string_view block(gcode.data() + blocks.front()->line_start, blocks.front()->line_end - blocks.front()->line_start);
            const size_t           dwell = block.find(MinLayerTimePause::DWELL_TAG);
            const std::optional<MinLayerTimePause::ShuttleSpan> span =
                dwell == std::string_view::npos ? std::nullopt : MinLayerTimePause::parse_shuttle_span(block.substr(dwell, block.find('\n', dwell) - dwell));
            if (span) {
                // PR 8: timed with the nozzle temperature dip's lines, as they are written (the shuttle in two parts).
                const std::optional<MinLayerTimePause::Dip> dip =
                    MinLayerTimePause::parse_dip(block.substr(dwell, block.find('\n', dwell) - dwell));
                const std::string first = MinLayerTimePause::shuttle_wait_gcode(*span, float(result.wait)).empty() ? std::string() :
                                          MinLayerTimePause::wait_dwell_gcode(span, dip, float(result.wait), m_config.gcode_flavor.value);
                if (! first.empty()) {
                    const double t_with  = double(this->estimate_layer_time(gcode, per_extruder_adjustments, true, &first));
                    const float  seconds = float(std::max(0., result.wait - (t_with - result.time)));
                    if (! MinLayerTimePause::shuttle_wait_gcode(*span, seconds).empty())
                        shuttle_seconds = seconds;
                }
            }
        }
        for (size_t i = 0; i < blocks.size(); ++i) {
            blocks[i]->clt_wait_state = keep && i == 0 ? (shuttle_seconds >= 0.f ? 3 : 1) : 2;
            blocks[i]->clt_wait       = i == 0 && shuttle_seconds >= 0.f ? shuttle_seconds : float(result.wait);
        }
        result.status = consistent_layer_time_status(result.time, target, params.tolerance);
    }
    comment = consistent_layer_time_comment(t_raw, m_clt_target, result);
    return float(result.time);
}

float CoolingBuffer::slow_down_layer(const std::string &gcode, std::vector<PerExtruderAdjustments> &per_extruder_adjustments)
{
    float time_at_feed_rates = 0.f;
    for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
        time_at_feed_rates += adj.elapsed_time_total();
    // Acceleration only lengthens a layer, so one past every cooling threshold at its feed rates needs no estimate.
    float longest_threshold = 0.f;
    for (const unsigned int extruder_id : m_extruder_ids)
        longest_threshold = std::max({ longest_threshold, float(m_config.fan_cooling_layer_time.get_at(extruder_id)),
                                       float(m_config.slow_down_layer_time.get_at(extruder_id)) });
    // Object filament overrides PR 4: and an object's own fan-speed or slowdown layer time (-1 without one).
    longest_threshold = std::max(longest_threshold, m_parse_obj_threshold);
    // Edge (min_layer_time_pause): the pause's layer time is a threshold too.
    for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
        for (const CoolingLine &line : adj.lines)
            if (line.type & CoolingLine::TYPE_MIN_LAYER_PAUSE)
                longest_threshold = std::max(longest_threshold, line.pause_target);
    if (time_at_feed_rates > 1.1f * longest_threshold)
        return time_at_feed_rates;

    const float time = this->estimate_layer_time(gcode, per_extruder_adjustments);
    if (time <= 0.f || time_at_feed_rates <= 0.f)
        return this->calculate_layer_slowdown(per_extruder_adjustments, 1.f);
    const float target = longest_minimum_layer_time(per_extruder_adjustments) * 1.001f;
    if (time >= target)
        return time;

    // The slowdown works in the time at the feed rates, which is shorter than the estimate, so its targets are scaled.
    // The scale is searched for until a slowed layer reaches the target, then by false position between the two.
    const std::vector<PerExtruderAdjustments> unslowed = per_extruder_adjustments;
    const auto slow_down = [&](float scale) {
        per_extruder_adjustments = unslowed;
        return this->calculate_layer_slowdown(per_extruder_adjustments, scale);
    };
    float lo_scale = time_at_feed_rates / target, lo_time = time, hi_scale = 0.f, hi_time = 0.f;
    float scale = time_at_feed_rates / time, slowed_time = time, at_feed_rates = time_at_feed_rates;
    // Edge: where the moves never reach their speed, slowing changes nothing until the cap drops below the speed
    // they do reach, then the time climbs steeply. False position keeps landing short of that bend, so the end
    // it leaves in place twice running is given up for the midpoint, and the search gets eight estimates
    // instead of upstream's six. Measured on a 10 mm cube at 300 mm/s2: a layer 2.5% short came out 7% long.
    int last_side = 0, same_side_runs = 0;
    for (int i = 0; i < 8; ++ i) {
        const float prev_at_feed_rates = at_feed_rates;
        at_feed_rates = slow_down(scale);
        slowed_time   = this->estimate_layer_time(gcode, per_extruder_adjustments);
        // A little longer than the target only cools the layer more.
        if (slowed_time >= 0.998f * target && slowed_time <= 1.01f * target)
            return slowed_time;
        if (slowed_time >= target) {
            hi_scale = scale;
            hi_time  = slowed_time;
        } else {
            // The moves are at the minimum print speed already.
            if (hi_scale == 0.f && at_feed_rates <= prev_at_feed_rates * 1.0001f)
                return slowed_time;
            lo_scale = scale;
            lo_time  = slowed_time;
        }
        const int side = slowed_time >= target ? 1 : -1;
        same_side_runs = side == last_side ? same_side_runs + 1 : 0;
        last_side      = side;
        if (hi_scale > 0.f) {
            scale = same_side_runs > 0 ?
                0.5f * (lo_scale + hi_scale) :
                std::clamp(lo_scale + (target - lo_time) * (hi_scale - lo_scale) / (hi_time - lo_time),
                           lo_scale + 0.1f * (hi_scale - lo_scale), hi_scale - 0.1f * (hi_scale - lo_scale));
        } else {
            // Slowed to one speed, the moves spend about k / t accelerating in a layer taking t at its feed rates.
            // Where they never reach their speed, slowing barely lengthens the layer, and the time is taken as proportional.
            const float k            = (slowed_time - at_feed_rates) * at_feed_rates;
            const float discriminant = target * target - 4.f * k;
            const float proportional = scale * target / slowed_time;
            scale = std::min(std::max(discriminant > 0.f ? 0.5f * (target + std::sqrt(discriminant)) / target : proportional, proportional), 1.2f);
        }
    }
    // Rather the layer slowed down past the target than short of it.
    if (slowed_time < target && hi_scale > 0.f) {
        slow_down(hi_scale);
        return hi_time;
    }
    return slowed_time;
}

// Apply slow down over G-code lines stored in per_extruder_adjustments, enable fan if needed.
// Returns the adjusted G-code.
std::string CoolingBuffer::apply_layer_cooldown(
    // Source G-code for the current layer.
    const std::string                      &gcode,
    // ID of the current layer, used to disable fan for the first n layers.
    size_t                                  layer_id, 
    // Total time of this layer after slow down, used to control the fan.
    float                                   layer_time,
    // Per extruder list of G-code lines and their cool down attributes.
    std::vector<PerExtruderAdjustments>    &per_extruder_adjustments,
    // Edge (consistent layer time): >= 0, the time the fan follows instead of layer_time.
    float                                   fan_layer_time)
{
    // First sort the adjustment lines by of multiple extruders by their position in the source G-code.
    std::vector<const CoolingLine*> lines;
    {
        size_t n_lines = 0;
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            n_lines += adj.lines.size();
        lines.reserve(n_lines);
        for (const PerExtruderAdjustments &adj : per_extruder_adjustments)
            for (const CoolingLine &line : adj.lines)
                lines.emplace_back(&line);
        std::sort(lines.begin(), lines.end(), [](const CoolingLine *ln1, const CoolingLine *ln2) { return ln1->line_start < ln2->line_start; } );
    }
    // Second generate the adjusted G-code.
    std::string new_gcode;
    new_gcode.reserve(gcode.size() * 2);
    // ORCA: per-printer minimum non-zero fan PWM. Applied at every part-cooling fan emission below so any
    // non-zero command is raised to at least this percent (0 disables the clamp).
    const unsigned int part_cooling_fan_min_pwm = static_cast<unsigned int>(std::max(0, m_config.part_cooling_fan_min_pwm.value));
    bool overhang_fan_control= false;
    int  overhang_fan_speed   = 0;
    bool internal_bridge_fan_control= false; // ORCA: Add support for separate internal bridge fan speed control
    int  internal_bridge_fan_speed   = 0; // ORCA: Add support for separate internal bridge fan speed control
    bool supp_interface_fan_control= false;
    int  supp_interface_fan_speed = 0;
    bool ironing_fan_control= false; // ORCA: Add support for ironing fan speed control
    int  ironing_fan_speed   = 0; // ORCA: Add support for ironing fan speed control
    // Bambu Studio 02.09.01.70 (GCodeEditor.cpp): start the part fan this many seconds before an overhang. EDGE: only
    // when the printer's own fan_speedup_time (FanMover) is 0, so the fan command is not moved twice.
    float pre_start_overhang_fan_time = 0.f;
    auto change_extruder_set_fan = [ this, sliced_layer_id = layer_id, layer_time = fan_layer_time >= 0.f ? fan_layer_time : layer_time, &new_gcode, part_cooling_fan_min_pwm,
        &overhang_fan_control, &overhang_fan_speed,
        &internal_bridge_fan_control, &internal_bridge_fan_speed,
        &supp_interface_fan_control, &supp_interface_fan_speed,
        &ironing_fan_control, &ironing_fan_speed, &pre_start_overhang_fan_time
    ](bool immediately_apply, bool defer_part_fan = false) {
#define EXTRUDER_CONFIG(OPT) m_config.OPT.get_at(m_current_extruder)
        // Mixed first slab (review S7, deviates from Bambu Studio): a filament whose bed slab is extruded on this layer
        // still prints its first layer, so its fans count it as layer 0.
        const size_t layer_id = this->fan_layer_id(sliced_layer_id);
        // Object filament overrides PR 3: an object's fan value in force (m_obj_fan, from its tag) replaces the
        // filament's. The rules around it (first layers, first-layer speed, ramp) stay the filament's.
        const auto obj_fan = [this](size_t i, double filament_value) {
            return m_obj_fan[i] >= 0.f ? double(m_obj_fan[i]) : filament_value;
        };
        float fan_min_speed = float(obj_fan(0, get_value_at(m_config, m_config.fan_min_speed, ConfigFlowDomain::Filament, m_current_extruder)));
        float fan_speed_new = EXTRUDER_CONFIG(reduce_fan_stop_start_freq) ? fan_min_speed : 0;
        // PR 4: the object's "No cooling for the first" layers too (plate layers); the auxiliary fan follows it where it
        // follows the part fan's.
        using OFO = ObjectFilamentOverrides;
        const auto obj_int = [&obj_fan](size_t i, int filament_value) {
            return int(std::floor(obj_fan(i, double(filament_value)) + 0.5));
        };
        int close_fan_the_first_x_layers = obj_int(OFO::FAN_FIRST_LAYERS, EXTRUDER_CONFIG(close_fan_the_first_x_layers));
        // Bambu Studio 02.09.01.70 (GCodeEditor.cpp:469-479): each auxiliary fan has its own early layers, early speed
        // and ramp, independent of the part cooling fan. EDGE: close_additional_fan_first_x_layers = -1 follows the part
        // fan's "No cooling for the first" (aux_fan_initial_layers), which is what the auxiliary fan did before.
        std::vector<int> aux_fan_speed_new(m_aux_fan_slots.size(), 0);
        for (size_t i = 0; i < m_aux_fan_slots.size(); ++i) {
            if (m_aux_fan_slots[i].optional)
                aux_fan_speed_new[i] = calc_aux_fan_speed(layer_id, int(obj_fan(4, EXTRUDER_CONFIG(optional_cooling_fan_speed)) + 0.5),
                                                          int(EXTRUDER_CONFIG(first_x_layer_optional_fan_speed)),
                                                          EXTRUDER_CONFIG(close_optional_fan_first_x_layers),
                                                          EXTRUDER_CONFIG(optional_fan_full_speed_layer));
            else
                aux_fan_speed_new[i] = calc_aux_fan_speed(layer_id,
                                                          int(obj_fan(3, get_value_at(m_config, m_config.additional_cooling_fan_speed, ConfigFlowDomain::Filament, m_current_extruder)) + 0.5),
                                                          int(EXTRUDER_CONFIG(first_x_layer_fan_speed)),
                                                          aux_fan_initial_layers(EXTRUDER_CONFIG(close_additional_fan_first_x_layers), close_fan_the_first_x_layers),
                                                          EXTRUDER_CONFIG(additional_fan_full_speed_layer));
        }
        // Is the fan speed ramp enabled?
        int full_fan_speed_layer = obj_int(OFO::FAN_FULL_SPEED_LAYER, EXTRUDER_CONFIG(full_fan_speed_layer));
        // ORCA: explicit per-filament first-layer override (-1 = disabled, 0-100 = forced PWM percent on layer 0).
        // The override is only honoured when the "No cooling for the first" gate is 0; otherwise the gate would
        // force layers 1..N-1 to zero while the override sets layer 0 to a non-zero value, which is confusing
        // and non-monotonic. The UI greys out and resets the value in that case, but we also guard here so
        // legacy profiles loaded with both set are neutralised at the slicer level.
        int initial_layer_fan_speed = EXTRUDER_CONFIG(initial_layer_fan_speed);
        const bool has_initial_layer_override = initial_layer_fan_speed >= 0 && close_fan_the_first_x_layers <= 0;
        supp_interface_fan_speed = obj_int(OFO::FAN_SUPPORT_INTERFACE, EXTRUDER_CONFIG(support_material_interface_fan_speed));

        // ORCA: previously a silent override forced `close_fan_the_first_x_layers` from 0 up to 1 whenever a ramp
        // was configured (`full_fan_speed_layer > 0`), so the first printed layer always had the fan disabled.
        // That hid the user's literal "no cooling for the first 0 layers" setting and produced a non-zero starting
        // factor on the ramp denominator. The override has been removed: with N=0 and M>0 the ramp now genuinely
        // starts on layer 0 at a factor of 1/M and reaches 100% at layer M-1, matching the intent of the option.
        //
        // ORCA: First-layer hard override (`initial_layer_fan_speed`). When the user has set this option to a
        // value >= 0, layer 0 emits exactly that percentage so the entire first layer
        // is at one stable fan speed. The override wins over the `close_fan_the_first_x_layers` gate when
        // layer_id == 0. From layer 1 onwards the regular logic resumes.
        if (has_initial_layer_override && layer_id == 0) {
            fan_speed_new             = initial_layer_fan_speed;
            overhang_fan_speed        = initial_layer_fan_speed;
            overhang_fan_control      = false;
            internal_bridge_fan_speed   = initial_layer_fan_speed;
            internal_bridge_fan_control = false;
            supp_interface_fan_speed    = initial_layer_fan_speed;
            supp_interface_fan_control  = false;
            ironing_fan_speed           = initial_layer_fan_speed;
            ironing_fan_control         = false;
            // The auxiliary fans keep their own speeds (independent of the part-cooling override).
        } else if (int(layer_id) >= close_fan_the_first_x_layers) {
            float   fan_max_speed             = float(obj_fan(1, get_value_at(m_config, m_config.fan_max_speed, ConfigFlowDomain::Filament, m_current_extruder)));
            // PR 4: the object's minimum layer time is its max-fan threshold too (not while consistent layer time acts,
            // which ignores the object's slowdown values).
            float slow_down_layer_time = float(m_clt_acts ? EXTRUDER_CONFIG(slow_down_layer_time) :
                                                            obj_fan(OFO::FAN_SLOW_DOWN_LAYER_TIME, EXTRUDER_CONFIG(slow_down_layer_time)));
            float fan_cooling_layer_time      = float(obj_fan(2, EXTRUDER_CONFIG(fan_cooling_layer_time)));
            //BBS: always enable the fan speed interpolation according to layer time
            //if (EXTRUDER_CONFIG(cooling)) {
                if (layer_time < slow_down_layer_time) {
                    // Layer time very short. Enable the fan to a full throttle.
                    fan_speed_new = fan_max_speed;
                } else if (layer_time < fan_cooling_layer_time) {
                    // Layer time quite short. Enable the fan proportionally according to the current layer time.
                    assert(layer_time >= slow_down_layer_time);
                    double t = (layer_time - slow_down_layer_time) / (fan_cooling_layer_time - slow_down_layer_time);
                    fan_speed_new = int(floor(t * fan_min_speed + (1. - t) * fan_max_speed) + 0.5);
                }
            //}
            // PR 4: the object's role fan speeds replace the filament's.
            overhang_fan_speed   = obj_int(OFO::FAN_OVERHANG, EXTRUDER_CONFIG(overhang_fan_speed));
            if (int(layer_id) >= close_fan_the_first_x_layers && int(layer_id) + 1 < full_fan_speed_layer) {
                if (has_initial_layer_override && close_fan_the_first_x_layers == 0 && full_fan_speed_layer > 1) {
                    // ORCA: Option-B anchored ramp. When the first-layer override is configured and there's
                    // no "no cooling" gate, the ramp interpolates linearly from `initial_layer_fan_speed` on
                    // layer 0 up to the computed target on layer `full_fan_speed_layer - 1` instead of
                    // scaling the target by `factor` from zero. Layer 0 itself is handled by the override
                    // branch above; this branch only runs for layer_id >= 1, but the formula uses t = 0 at
                    // layer 0 conceptually so the curve is continuous. Guarantees a monotonic transition
                    // even when the override is larger than the natural 1/M starting value.
                    const float anchor = float(initial_layer_fan_speed);
                    const float denom  = float(full_fan_speed_layer - 1);
                    const float t      = float(int(layer_id)) / denom;
                    fan_speed_new      = std::clamp(int(anchor + t * (float(fan_speed_new) - anchor) + 0.5f), 0, 255);
                    overhang_fan_speed = std::clamp(int(anchor + t * (float(overhang_fan_speed) - anchor) + 0.5f), 0, 255);
                } else {
                    // Ramp up the fan speed from close_fan_the_first_x_layers to full_fan_speed_layer.
                    float factor = float(int(layer_id + 1) - close_fan_the_first_x_layers) / float(full_fan_speed_layer - close_fan_the_first_x_layers);
                    fan_speed_new    = std::clamp(int(float(fan_speed_new) * factor + 0.5f), 0, 255);
                    overhang_fan_speed = std::clamp(int(float(overhang_fan_speed) * factor + 0.5f), 0, 255);
                }
            }
            supp_interface_fan_speed = obj_int(OFO::FAN_SUPPORT_INTERFACE, EXTRUDER_CONFIG(support_material_interface_fan_speed));
            supp_interface_fan_control = supp_interface_fan_speed >= 0;

            overhang_fan_control = overhang_fan_speed > fan_speed_new;
            
            // ORCA: Add support for separate internal bridge fan speed control
            internal_bridge_fan_speed   = obj_int(OFO::FAN_INTERNAL_BRIDGE, EXTRUDER_CONFIG(internal_bridge_fan_speed));
            internal_bridge_fan_control = internal_bridge_fan_speed >=0;
            
            if( internal_bridge_fan_speed < 0 ) { // ORCA: Backwards compatibility setting for Orca internal bridge fan speed setting - if set at -1 (which is the default) use the overhang fan speed settings.
                internal_bridge_fan_speed = overhang_fan_speed;
                internal_bridge_fan_control = overhang_fan_control;
            }

            // ORCA: Add support for ironing fan speed control
            ironing_fan_speed   = obj_int(OFO::FAN_IRONING, EXTRUDER_CONFIG(ironing_fan_speed));
            ironing_fan_control = ironing_fan_speed >= 0;
#undef EXTRUDER_CONFIG
            
        } else {
            overhang_fan_control = false;
            overhang_fan_speed   = 0;
            fan_speed_new      = 0;
            supp_interface_fan_control = false; 
            supp_interface_fan_speed   = 0;
            internal_bridge_fan_control = false; // ORCA: Add support for separate internal bridge fan speed control
            internal_bridge_fan_speed = 0; // ORCA: Add support for separate internal bridge fan speed control
            ironing_fan_control = false; // ORCA: Add support for ironing fan speed control
            ironing_fan_speed = 0; // ORCA: Add support for ironing fan speed control
        }
        // A tool change may keep the same configured base fan speed while the physical fan is
        // still running at the previous filament's overhang speed. Restore the base speed before
        // emitting G-code for the new tool in that case.
        // EDGE: also when tool change G-code may have set the fan (see m_fan_speed_unknown).
        if (defer_part_fan) {
            // Object filament overrides PR 3: at an object's fan tag the caller writes the part fan (need_set_fan), so a
            // role fan region keeps its speed and an unchanged speed writes nothing.
            m_fan_speed = int(fan_speed_new);
        } else if (fan_speed_new != m_fan_speed ||
            (immediately_apply && (m_current_fan_speed != fan_speed_new || m_fan_speed_unknown))) {
            m_fan_speed = fan_speed_new;
            m_current_fan_speed = fan_speed_new;
            if (immediately_apply) {
                new_gcode  += GCodeWriter::set_fan(m_config.gcode_flavor, m_fan_speed, part_cooling_fan_min_pwm);
                m_fan_speed_unknown = false;
            }
        }
        //BBS
        for (size_t i = 0; i < m_aux_fan_slots.size(); ++i) {
            // A fan without independent control just mirrors the standard one.
            const int speed_new = m_aux_fan_slots[i].independent ? aux_fan_speed_new[i] : aux_fan_speed_new[0];
            if (speed_new == m_aux_fan_speeds[i])
                continue;
            m_aux_fan_speeds[i] = speed_new;
            if (immediately_apply)
                new_gcode += GCodeWriter::set_additional_fan(m_aux_fan_slots[i].gcode_index, speed_new);
        }
        // BBS: the pre-start time of this filament, while its overhangs raise the fan.
        pre_start_overhang_fan_time = overhang_fan_control && m_config.fan_speedup_time.value == 0. ?
            float(m_config.pre_start_fan_time.get_at(m_current_extruder)) : 0.f;
    };

    const char         *pos               = gcode.c_str();
    int                 current_feedrate  = 0;
    // Object filament overrides PR 3: an object's fan tag (or the filament's again) sets m_obj_fan; true when it changed.
    const auto read_obj_fan_tag = [this, &gcode](const CoolingLine &line) {
        std::string_view text(gcode.c_str() + line.line_start, line.line_end - line.line_start);
        text.remove_prefix(std::min(text.size(), strlen(ObjectFilamentOverrides::FAN_TAG)));
        while (! text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.remove_suffix(1);
        const std::array<float, ObjectFilamentOverrides::FAN_VALUES> values = ObjectFilamentOverrides::parse_fan_tag(text);
        if (values == m_obj_fan)
            return false;
        // PR 6 (D9): a visit with an auxiliary fan override starts where one comes into force or changes its value, on a
        // printer that has that fan.
        using OFO = ObjectFilamentOverrides;
        const auto aux_set = [this](const std::array<float, OFO::FAN_VALUES> &v) {
            return std::any_of(m_aux_fan_slots.begin(), m_aux_fan_slots.end(), [&v](const AuxFanSlot &slot) {
                return v[slot.optional ? OFO::FAN_OPTIONAL_AUX : OFO::FAN_AUX] >= 0.f;
            });
        };
        const bool aux_on = aux_set(values);
        if (aux_on && (! m_obj_aux_on || values[OFO::FAN_AUX] != m_obj_fan[OFO::FAN_AUX] ||
                       values[OFO::FAN_OPTIONAL_AUX] != m_obj_fan[OFO::FAN_OPTIONAL_AUX]))
            ++ m_obj_aux_visits;
        m_obj_aux_on = aux_on;
        m_obj_fan = values;
        // PR 4: fan values only; slowdown values alone write no fan lines after M624.
        m_obj_fan_seen |= std::any_of(values.begin(), values.begin() + ObjectFilamentOverrides::FAN_SLOWDOWN_FIRST,
                                      [](float v) { return v >= 0.f; });
        return true;
    };
    // PR 3: a fan tag before the layer's first extrusion and tool change is in force from the layer's start, so the
    // layer's first fan commands are the object's (no filament speed written just to be replaced).
    for (const CoolingLine *line : lines) {
        if ((line->type & (CoolingLine::TYPE_SET_TOOL | CoolingLine::TYPE_FORCE_RESUME_FAN | CoolingLine::TYPE_ADJUSTABLE |
                           CoolingLine::TYPE_EXTERNAL_PERIMETER)) || line->extruded > 0.f)
            break;
        if (line->type & CoolingLine::TYPE_OBJ_FAN)
            read_obj_fan_tag(*line);
    }
    change_extruder_set_fan(true);

    // Orca: Reduce set fan commands by deferring the GCodeWriter::set_fan calls. Inspired by SuperSlicer
    // define fan_speed_change_requests and initialize it with all possible types fan speed change requests
    std::unordered_map<int, bool> fan_speed_change_requests = {{CoolingLine::TYPE_OVERHANG_FAN_START, false},
                                                               {CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START, false}, // ORCA: Add support for separate internal bridge fan speed control
                                                               {CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START, false},
                                                               {CoolingLine::TYPE_IRONING_FAN_START, false}, // ORCA: Add support for ironing fan speed control
                                                               {CoolingLine::TYPE_FORCE_RESUME_FAN, false}};
    bool need_set_fan = false;

    // Bambu Studio 02.09.01.70 (GCodeEditor.cpp:517-541): look pre_start_overhang_fan_time seconds ahead for the
    // start of an overhang and raise the fan there already. EDGE: pre_started marks such a command whose overhang has
    // not begun yet. The end of another fan region (ironing, support interface, internal bridge) then returns to the
    // overhang speed instead of the layer speed, and an M624 repeats it (Bambu 02.09.02.62): a skipped object drops
    // the command written inside it, and the overhang start would not write the same speed again.
    float  cumulative_time = 0.f;
    float  search_time     = 0.f;
    size_t search_index    = 0;
    bool   pre_started     = false;
    auto   role_fan_active = [&fan_speed_change_requests]() {
        for (int type : {int(CoolingLine::TYPE_OVERHANG_FAN_START), int(CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START),
                         int(CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START), int(CoolingLine::TYPE_IRONING_FAN_START)})
            if (fan_speed_change_requests[type])
                return true;
        return false;
    };

    for (size_t line_idx = 0; line_idx < lines.size(); ++ line_idx) {
        const CoolingLine *line = lines[line_idx];
        // Object filament overrides PR 6 (D9): the time spent with an auxiliary fan override in force.
        if (m_obj_aux_on)
            m_obj_aux_visit_time += double(line->time);
        if (pre_start_overhang_fan_time > 0.f && overhang_fan_control && overhang_fan_speed > m_fan_speed) {
            cumulative_time += line->time;
            search_index = std::max(search_index, line_idx);
            search_time  = std::max(search_time, cumulative_time);
            for (; search_time - cumulative_time < pre_start_overhang_fan_time && search_index < lines.size() &&
                   m_current_fan_speed < overhang_fan_speed && ! role_fan_active(); ++ search_index) {
                const CoolingLine *ahead = lines[search_index];
                // Not past a filament change: its G-code sets the fan itself (EDGE: nor past the tool change line).
                // Object filament overrides PR 3: nor past an object's fan tag (another object's fans).
                if (ahead->type & (CoolingLine::TYPE_FORCE_RESUME_FAN | CoolingLine::TYPE_SET_TOOL | CoolingLine::TYPE_OBJ_FAN))
                    break;
                search_time += ahead->time;
                if (ahead->type & CoolingLine::TYPE_OVERHANG_FAN_START) {
                    new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, overhang_fan_speed, part_cooling_fan_min_pwm);
                    m_current_fan_speed = overhang_fan_speed;
                    m_fan_speed_unknown = false;
                    pre_started         = true;
                    break;
                }
            }
        }
        const char *line_start  = gcode.c_str() + line->line_start;
        const char *line_end    = gcode.c_str() + line->line_end;
        if (line_start > pos)
            new_gcode.append(pos, line_start - pos);
        if (line->type & CoolingLine::TYPE_SET_TOOL) {
            unsigned int new_extruder = 0;
            // EdgeSlicer, part fan per tool: the G-code tool taking over, when the filament changes.
            std::optional<unsigned int> part_fan_tool;
            auto ret = std::from_chars(line_start + m_toolchange_prefix.size(), line_end, new_extruder);
            if (std::errc::invalid_argument != ret.ec) {
                const unsigned int output_tool = new_extruder;
                new_extruder = filament_of_output_tool(new_extruder);
                if (new_extruder != m_current_extruder) {
                    part_fan_tool      = output_tool;
                    m_current_extruder = new_extruder;
                    cumulative_time = 0.f;
                    search_time     = 0.f;
                    pre_started     = false;
                    // EDGE: the new filament starts at its layer speed (written just below); a role fan region of
                    // the old one ends here, and GCode::_extrude writes a fresh START when the new one continues it.
                    for (int type : {int(CoolingLine::TYPE_OVERHANG_FAN_START), int(CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START),
                                     int(CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START), int(CoolingLine::TYPE_IRONING_FAN_START)})
                        fan_speed_change_requests[type] = false;
                    change_extruder_set_fan(true);
                }
            }
            new_gcode.append(line_start, line_end - line_start);
            // EdgeSlicer, part fan per tool: the new tool's own fan takes the part fan speed written for it just
            // above, the other tools' fans stop.
            if (part_fan_tool && ! m_tool_part_fan_order.empty()) {
                const std::string fans = tool_part_fan_gcode(*part_fan_tool, m_current_fan_speed >= 0 ? m_current_fan_speed : m_fan_speed,
                                                             part_cooling_fan_min_pwm);
                if (! fans.empty()) {
                    if (! new_gcode.empty() && new_gcode.back() != '\n')
                        new_gcode += '\n';
                    new_gcode += fans;
                }
            }
        } else if (line->type & CoolingLine::TYPE_OVERHANG_FAN_START) {
            pre_started = false;
            if (overhang_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START]) {
                need_set_fan = true;
                fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = true;
           }
        } else if (line->type & CoolingLine::TYPE_OVERHANG_FAN_END) {
            if (overhang_fan_control && fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START] = false;
            }
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START) { // ORCA: Add support for separate internal bridge fan speed control
            if (internal_bridge_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START]) {
                need_set_fan = true;
                fan_speed_change_requests[CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START] = true;
           }
        } else if (line->type & CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_END) { // ORCA: Add support for separate internal bridge fan speed control
            if (internal_bridge_fan_control && fan_speed_change_requests[CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START] = false;
            }
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START) {
            if (supp_interface_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = true;
                need_set_fan = true;
            }
        } else if (line->type & CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_END) {
            if (supp_interface_fan_control && fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START] = false;
            }
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_IRONING_FAN_START) {
            if (ironing_fan_control && !fan_speed_change_requests[CoolingLine::TYPE_IRONING_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_IRONING_FAN_START] = true;
                need_set_fan = true;
            }
        } else if (line->type & CoolingLine::TYPE_IRONING_FAN_END) {
            if (ironing_fan_control && fan_speed_change_requests[CoolingLine::TYPE_IRONING_FAN_START]) {
                fan_speed_change_requests[CoolingLine::TYPE_IRONING_FAN_START] = false;
            }
            need_set_fan = true;
        } else if (line->type & CoolingLine::TYPE_FORCE_RESUME_FAN) {
            // EDGE (with Orca #15158's skipping of repeated fan commands): the tool change G-code before
            // this marker may have set the fan itself, so the next fan command must be written even when
            // it repeats the last one CoolingBuffer wrote.
            m_fan_speed_unknown = true;
            // check if any fan speed change request is active
            if (m_fan_speed != -1 && !std::any_of(fan_speed_change_requests.begin(), fan_speed_change_requests.end(), [](const std::pair<int, bool>& p) { return p.second; })){
                fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] = true;
                need_set_fan = true;
            }
            for (size_t i = 0; i < m_aux_fan_slots.size(); ++ i)
                if (m_aux_fan_speeds[i] != -1)
                    new_gcode += GCodeWriter::set_additional_fan(m_aux_fan_slots[i].gcode_index, m_aux_fan_speeds[i]);
        } else if (line->type & CoolingLine::TYPE_OBJECT_START) {
            new_gcode.append(line_start, line_end - line_start);
            // Object filament overrides PR 3: on a plate where an object sets its own fans, the fans in force are written
            // again too: the object skipped before this one may have dropped its fan commands, the restore included.
            if ((pre_started || m_obj_fan_seen) && m_current_fan_speed != -1)
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, m_current_fan_speed, part_cooling_fan_min_pwm);
            if (m_obj_fan_seen)
                for (size_t i = 0; i < m_aux_fan_slots.size(); ++ i)
                    if (m_aux_fan_speeds[i] != -1)
                        new_gcode += GCodeWriter::set_additional_fan(m_aux_fan_slots[i].gcode_index, m_aux_fan_speeds[i]);
        }
        else if (line->type & CoolingLine::TYPE_EXTRUDE_END) {
            // Just remove this comment.
        } else if (line->type & CoolingLine::TYPE_OBJ_MAX_VOL) {
            // Object filament overrides PR 2: internal to the cooling pass.
        } else if (line->type & CoolingLine::TYPE_OBJ_FAN) {
            // Object filament overrides PR 3: the object's fans from here on (or the filament's again). The tag is dropped;
            // the auxiliary fans are written at once where they change, the part fan below (need_set_fan) where its speed
            // changes. GCode closed any role fan region before the tag.
            if (read_obj_fan_tag(*line)) {
                change_extruder_set_fan(true, true);
                need_set_fan = true;
            }
        } else if (line->type & CoolingLine::TYPE_MIN_LAYER_PAUSE) {
            // Edge (min_layer_time_pause): keep the block, with the dwell for the time the layer still lacks,
            // or drop it when the layer is long enough. Edge (consistent layer time PR 3): or as the mode decided.
            std::string_view block(line_start, line_end - line_start);
            // Without the START and END tag lines.
            block.remove_prefix(std::min(block.size(), block.find('\n') + 1));
            const size_t end_tag = block.rfind(MinLayerTimePause::END_TAG);
            if (end_tag != std::string_view::npos)
                block = block.substr(0, end_tag);
            // The DWELL tag line, with any arguments (a time tower's shuttle span, consistent layer time PR 5).
            const size_t dwell_pos = block.find(MinLayerTimePause::DWELL_TAG);
            const size_t dwell_nl  = dwell_pos == std::string_view::npos ? std::string_view::npos : block.find('\n', dwell_pos);
            const size_t dwell_len = dwell_pos == std::string_view::npos ? 0 :
                                     (dwell_nl == std::string_view::npos ? block.size() : dwell_nl + 1) - dwell_pos;
            std::string dwell;
            if (line->clt_wait_state == 1 || line->clt_wait_state == 3) {
                // Edge (consistent layer time PR 5, D10): state 3, the wait as a travel over the time tower, no extrusion
                // (a G4 when the span is too short). PR 8: with the nozzle temperature dip its DWELL line carries.
                std::optional<MinLayerTimePause::ShuttleSpan> span;
                std::optional<MinLayerTimePause::Dip>         dip;
                if (dwell_pos != std::string_view::npos) {
                    const std::string_view dwell_line = block.substr(dwell_pos, dwell_len);
                    if (line->clt_wait_state == 3)
                        span = MinLayerTimePause::parse_shuttle_span(dwell_line);
                    dip = MinLayerTimePause::parse_dip(dwell_line);
                }
                dwell = MinLayerTimePause::wait_dwell_gcode(span, dip, line->clt_wait, m_config.gcode_flavor.value);
            } else if (line->clt_wait_state != 2)
                dwell = line->wait_tolerance >= 0.f ?
                            MinLayerTimePause::short_layer_wait_gcode(line->pause_target, line->wait_tolerance,
                                                                      longest_minimum_layer_time(per_extruder_adjustments), layer_time) :
                            MinLayerTimePause::dwell_gcode(line->pause_target, layer_time);
            if (! dwell.empty()) {
                if (dwell_pos != std::string_view::npos) {
                    new_gcode.append(block.data(), dwell_pos);
                    new_gcode += dwell;
                    new_gcode.append(block.data() + dwell_pos + dwell_len, block.size() - dwell_pos - dwell_len);
                    // The block's own moves set their feedrates; give the following moves theirs back.
                    if (current_feedrate > 0)
                        new_gcode += "G1 F" + std::to_string(current_feedrate) + "\n";
                    m_last_layer_paused = true;
                }
            }
        } else if (line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_WIPE | CoolingLine::TYPE_HAS_F)) {
            // Find the start of a comment, or roll to the end of line.
            const char *end = line_start;
            for (; end < line_end && *end != ';'; ++ end);
            // Find the 'F' word.
            const char *fpos            = strstr(line_start + 2, " F") + 2;
            int         new_feedrate    = current_feedrate;
            // Modify the F word of the current G-code line.
            bool        modify          = false;
            // Remove the F word from the current G-code line.
            bool        remove          = false;
            assert(fpos != nullptr);
            new_feedrate = line->slowdown ? int(floor(60. * line->feedrate + 0.5)) : atoi(fpos);
            if (new_feedrate == current_feedrate) {
                // A line with an axis word is never dropped, even when it seems not to move the head: the position
                // this pass tracks runs straight through firmware branches (the H2D tool change repeats its moves to
                // the tower's avoid position in a power-loss-resume branch), where a move that repeats the one before
                // it is the only one the printer runs. Only its F word is removed.
                auto has_axis_word = [line_start, end]() {
                    for (const char *c = line_start + 2; c < end; ++ c)
                        if ((c[-1] == ' ' || c[-1] == '\t') &&
                            (*c == 'X' || *c == 'Y' || *c == 'Z' || *c == 'E' || *c == 'I' || *c == 'J'))
                            return true;
                    return false;
                };
                // No need to change the F value.
                if ((line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_WIPE)) ||
                    (line->length == 0. && ! has_axis_word()))
                    // Feedrate does not change and this line does not move the print head. Skip the complete G-code line including the G-code comment.
                    end = line_end;
                else
                    // Remove the feedrate from the G0/G1 line. The G-code line may become empty!
                    remove = true;
            } else if (line->slowdown) {
                // The F value will be overwritten.
                modify = true;
            } else {
                // The F value is different from current_feedrate, but not slowed down, thus the G-code line will not be modified.
                // Emit the line without the comment.
                new_gcode.append(line_start, end - line_start);
                current_feedrate = new_feedrate;
            }
            if (modify || remove) {
                if (modify) {
                    // Replace the feedrate.
                    new_gcode.append(line_start, fpos - line_start);
                    current_feedrate = new_feedrate;
                    char buf[64];
                    sprintf(buf, "%d", int(current_feedrate));
                    new_gcode += buf;
                } else {
                    // Remove the feedrate word.
                    const char *f = fpos;
                    // Roll the pointer before the 'F' word.
                    for (f -= 2; f > line_start && (*f == ' ' || *f == '\t'); -- f);

                    if ((f - line_start == 1) && *line_start == 'G' && (*f == '1' || *f == '0')) {
                        // BBS: only remain "G1" or "G0" of this line after remove 'F' part, don't save
                    } else {
                        // Append up to the F word, without the trailing whitespace.
                        new_gcode.append(line_start, f - line_start + 1);
                    }
                }
                // Skip the non-whitespaces of the F parameter up the comment or end of line.
                for (; fpos != end && *fpos != ' ' && *fpos != ';' && *fpos != '\n'; ++ fpos);
                // Append the rest of the line without the comment.
                if (fpos < end)
                    // The G-code line is not empty yet. Emit the rest of it.
                    new_gcode.append(fpos, end - fpos);
                else if (remove && new_gcode == "G1") {
                    // The G-code line only contained the F word, now it is empty. Remove it completely including the comments.
                    new_gcode.resize(new_gcode.size() - 2);
                    end = line_end;
                }
            }
            // Process the rest of the line.
            if (end < line_end) {
                if (line->type & (CoolingLine::TYPE_ADJUSTABLE | CoolingLine::TYPE_EXTERNAL_PERIMETER | CoolingLine::TYPE_WIPE)) {
                    // Process comments, remove ";_EXTRUDE_SET_SPEED", ";_EXTERNAL_PERIMETER", ";_WIPE"
                    std::string comment(end, line_end);
                    boost::replace_all(comment, ";_EXTRUDE_SET_SPEED", "");
                    // ZAA (zaa_speed_scaling): the marker is internal to the cooling pass.
                    boost::replace_all(comment, ZAA_COOLING_MARKER, "");
                    // Edge (consistent layer time): internal to the cooling pass too.
                    boost::replace_all(comment, CLT_FIXED_SPEED_MARKER, "");
                    if (line->type & CoolingLine::TYPE_EXTERNAL_PERIMETER)
                        boost::replace_all(comment, ";_EXTERNAL_PERIMETER", "");
                    if (line->type & CoolingLine::TYPE_WIPE)
                        boost::replace_all(comment, ";_WIPE", "");
                    new_gcode += comment;
                } else if (std::string comment(end, line_end); boost::contains(comment, CLT_FIXED_SPEED_MARKER)) {
                    // Edge (consistent layer time): never leaves the cooling pass.
                    boost::replace_all(comment, CLT_FIXED_SPEED_MARKER, "");
                    new_gcode += comment;
                } else {
                    // Just attach the rest of the source line.
                    new_gcode.append(end, line_end - end);
                }
            }
        } else {
            new_gcode.append(line_start, line_end - line_start);
        }

        if (need_set_fan) {
            // Orca #15158: skip a fan command for the speed the fan already runs at. EDGE: unless tool
            // change G-code ran since the last command (m_fan_speed_unknown), which may have set the fan.
            const auto set_fan = [&](int speed) {
                if (m_current_fan_speed != speed || m_fan_speed_unknown) {
                    new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, speed, part_cooling_fan_min_pwm);
                    m_current_fan_speed = speed;
                    m_fan_speed_unknown = false;
                }
            };
            if (fan_speed_change_requests[CoolingLine::TYPE_OVERHANG_FAN_START]){
                set_fan(overhang_fan_speed);
            } else if (fan_speed_change_requests[CoolingLine::TYPE_INTERNAL_BRIDGE_FAN_START]){ // ORCA: Add support for separate internal bridge fan speed control
                set_fan(internal_bridge_fan_speed);
            }
            else if (fan_speed_change_requests[CoolingLine::TYPE_SUPPORT_INTERFACE_FAN_START]){
                set_fan(supp_interface_fan_speed);
            }
            else if (fan_speed_change_requests[CoolingLine::TYPE_IRONING_FAN_START]){
                set_fan(ironing_fan_speed);
            }
            else if(fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] && m_current_fan_speed != -1){
                new_gcode += GCodeWriter::set_fan(m_config.gcode_flavor, m_current_fan_speed, part_cooling_fan_min_pwm);
                fan_speed_change_requests[CoolingLine::TYPE_FORCE_RESUME_FAN] = false;
                m_fan_speed_unknown = false;
            }
            else {
                set_fan(pre_started ? overhang_fan_speed : m_fan_speed);
            }
            need_set_fan = false;
        }
        pos = line_end;
    }
    const char *gcode_end = gcode.c_str() + gcode.size();
    if (pos < gcode_end)
        new_gcode.append(pos, gcode_end - pos);

    return new_gcode;
}

} // namespace Slic3r
