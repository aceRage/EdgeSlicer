#include "GCodeWriter.hpp"
#include "CustomGCode.hpp"
#include "Exception.hpp"
#include "format.hpp"
#include "LocalesUtils.hpp"
#include "ClipperUtils.hpp"
#include "ExtruderAreas.hpp"
#include "Geometry/ArcWelder.hpp"
#include "Line.hpp"
#include <algorithm>
#include <cmath>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <assert.h>
#include <boost/log/trivial.hpp>
#include <GCode/GCodeProcessor.hpp>

#ifdef __APPLE__
    #include <boost/spirit/include/karma.hpp>
#endif

#define FLAVOR_IS(val) this->config.gcode_flavor == val
#define FLAVOR_IS_NOT(val) this->config.gcode_flavor != val

namespace Slic3r {

bool GCodeWriter::full_gcode_comment = true;

// Snapmaker (feedrate guard): the substitute used when a non-positive or non-finite feedrate is
// refused, in mm/min. The ladder, safest rung first:
//
//   1. The resolved outer wall speed (m_guard_fallback_speed, set per object/region by
//      GCode::_extrude). This is the owner's requested default. Outer wall speed is typically far
//      BELOW the old hard-coded 600 mm/min in these profiles, and that is exactly the point: a
//      substituted speed that is too slow only costs print time and can be recovered from, while
//      one that is too fast destroys the part. It is also a speed the profile author has already
//      certified as printable for this filament/nozzle combination, unlike any constant we pick.
//   2. The last valid feedrate actually emitted on this stream (m_current_speed). Only reached
//      when outer_wall_speed is itself unusable (0, negative, NaN - e.g. the very bug class this
//      guard exists for could take out outer_wall_speed too). Still a speed this print has
//      demonstrably run at.
//   3. GUARD_LAST_RESORT_FEEDRATE (600 mm/min = 10 mm/s). Only when nothing above is available,
//      which in practice means the guard tripped before a single valid move was emitted.
//
// Every rung is validated with isfinite() && > 0 before it is taken, so a poisoned value at one
// rung falls through to the next rather than being substituted for another poisoned value.
double GCodeWriter::resolve_guard_fallback() const
{
    if (std::isfinite(m_guard_fallback_speed) && m_guard_fallback_speed > 0.)
        return m_guard_fallback_speed;
    if (std::isfinite(m_current_speed) && m_current_speed > 0.)
        return m_current_speed;
    return GCodeFormatter::GUARD_LAST_RESORT_FEEDRATE;
}

void GCodeWriter::seed_formatter_guard(GCodeFormatter &w) const
{
    w.set_fallback_feedrate(this->resolve_guard_fallback());
}

bool GCodeWriter::supports_separate_travel_acceleration(GCodeFlavor flavor)
{
    return (flavor == gcfRepetier || flavor == gcfMarlinFirmware ||  flavor == gcfRepRapFirmware);
}

void GCodeWriter::apply_print_config(const PrintConfig &print_config)
{
    this->config.apply(print_config, true);
    m_single_extruder_multi_material = print_config.single_extruder_multi_material.value;
    bool use_mach_limits = print_config.gcode_flavor.value == gcfMarlinLegacy || print_config.gcode_flavor.value == gcfMarlinFirmware ||
                           print_config.gcode_flavor.value == gcfKlipper || print_config.gcode_flavor.value == gcfRepRapFirmware;
    if (use_mach_limits) {
        // Port OrcaSlicer #12824 (#12244): on Klipper, SET_VELOCITY_LIMIT ACCEL= caps every kind of
        // motion, so the effective cap is the smallest of the extruding limit and the per-axis X/Y
        // limits. A zero limit means "unset" and is ignored.
        unsigned int cap = (unsigned int) std::lrint(print_config.machine_max_acceleration_extruding.values.front());
        if (print_config.gcode_flavor.value == gcfKlipper) {
            const unsigned int x_limit = (unsigned int) std::lrint(print_config.machine_max_acceleration_x.values.front());
            const unsigned int y_limit = (unsigned int) std::lrint(print_config.machine_max_acceleration_y.values.front());
            if (x_limit > 0)
                cap = cap > 0 ? std::min(cap, x_limit) : x_limit;
            if (y_limit > 0)
                cap = cap > 0 ? std::min(cap, y_limit) : y_limit;
        }
        m_max_acceleration = cap;
    } else {
        m_max_acceleration = 0;
    }
    m_max_travel_acceleration = static_cast<unsigned int>(
        std::round((use_mach_limits && supports_separate_travel_acceleration(print_config.gcode_flavor.value)) ?
                       print_config.machine_max_acceleration_travel.values.front() :
                       0));
    if (use_mach_limits) {
        m_max_jerk_x  = std::lrint(print_config.machine_max_jerk_x.values.front());
        m_max_jerk_y  = std::lrint(print_config.machine_max_jerk_y.values.front());
        m_max_junction_deviation  = (print_config.machine_max_junction_deviation.values.front());
    };
    m_max_jerk_z = print_config.machine_max_jerk_z.values.front();
    m_max_jerk_e = print_config.machine_max_jerk_e.values.front();
    // Snapmaker #993: cap generated Z travel by the machine's Z speed limit, whatever the flavour and
    // whether or not the limits are emitted (the firmware applies its own limit either way).
    m_max_speed_z = print_config.machine_max_speed_z.values.empty() ? 0. : print_config.machine_max_speed_z.values.front();
    m_resolution = print_config.resolution.value;
    // Orca: capture the printable area(s) so a spiral lift can be skipped when its
    // circle would leave the boundary and collide with the print limits. Full polygons
    // are stored (not a bounding box) so the check stays correct for non-rectangular
    // beds, and per-extruder areas are kept so printers with different boundaries per
    // extruder use the right limit for whichever extruder is active.
    auto to_scaled_polygon = [](const Pointfs &pts) {
        Polygon poly;
        poly.points.reserve(pts.size());
        for (const Vec2d &p : pts)
            poly.points.emplace_back(coord_t(scale_(p.x())), coord_t(scale_(p.y())));
        poly.make_counter_clockwise();
        return poly;
    };

    m_bed_printable_area.points.clear();
    m_extruder_printable_areas.clear();

    if (print_config.printable_area.values.size() >= 3)
        m_bed_printable_area = to_scaled_polygon(print_config.printable_area.values);

    // Edge: older saved projects carry both nozzles' areas as one group of eight points; split them
    // back into two areas as the reach check and the plate overlay do (ExtruderAreas).
    const std::vector<Pointfs> extruder_areas = split_merged_extruder_areas(print_config.extruder_printable_area.values);
    if (!extruder_areas.empty()) {
        m_extruder_printable_areas.resize(extruder_areas.size());
        for (size_t i = 0; i < extruder_areas.size(); ++i) {
            if (extruder_areas[i].size() < 3) {
                // No dedicated area for this extruder: it can reach the whole bed.
                m_extruder_printable_areas[i] = m_bed_printable_area;
                continue;
            }
            Polygon extruder_poly = to_scaled_polygon(extruder_areas[i]);
            if (m_bed_printable_area.points.size() < 3) {
                m_extruder_printable_areas[i] = std::move(extruder_poly);
                continue;
            }
            // The reachable area is the extruder area clipped to the bed. Bed shapes are
            // convex in practice, so keep the largest resulting contour.
            Polygons clipped = intersection(extruder_poly, m_bed_printable_area);
            const Polygon *largest = nullptr;
            double          best_area = 0.;
            for (const Polygon &p : clipped) {
                double a = std::abs(p.area());
                if (a > best_area) { best_area = a; largest = &p; }
            }
            m_extruder_printable_areas[i] = largest ? *largest : std::move(extruder_poly);
        }
    }
}

const Polygon *GCodeWriter::active_printable_area() const
{
    if (const Extruder *e = this->extruder()) {
        if (e->id() < m_filament_printable_areas.size() && m_filament_printable_areas[e->id()].points.size() >= 3)
            return &m_filament_printable_areas[e->id()];
        // Edge: our Extruder is a filament slot and has no extruder_id(); the extruder a filament
        // prints from is filament_map (1-based), as in GCode::logical_extruder_for_filament() and
        // find_reach_violations(). Printers without extruder_printable_area use the bed below.
        const std::vector<int> &filament_map = this->config.filament_map.values;
        const size_t            filament_id  = e->id();
        if (filament_id < filament_map.size() && filament_map[filament_id] >= 1) {
            const size_t id = size_t(filament_map[filament_id] - 1);
            if (id < m_extruder_printable_areas.size() && m_extruder_printable_areas[id].points.size() >= 3)
                return &m_extruder_printable_areas[id];
        }
    }
    if (m_bed_printable_area.points.size() >= 3)
        return &m_bed_printable_area;
    return nullptr;
}

bool GCodeWriter::spiral_lift_fits_printable_area(const Vec2d &center, double radius) const
{
    const Polygon *area = this->active_printable_area();
    if (area == nullptr)
        return true; // Boundary unknown: don't restrict (preserve previous behavior).

    const Point  c        = Point::new_scale(center.x(), center.y());
    const double r_scaled = scale_(radius);
    const double r2       = r_scaled * r_scaled;

    // The spiral traces a full circle of `radius` around `center`, so the center must lie
    // inside the printable area and every edge must be at least `radius` away from it.
    if (!area->contains(c))
        return false;
    const Points &pts = area->points;
    for (size_t i = 0, n = pts.size(); i < n; ++i)
        if (Line::distance_to_squared(c, pts[i], pts[(i + 1) % n]) < r2)
            return false;
    return true;
}

void GCodeWriter::set_extruders(std::vector<unsigned int> extruder_ids)
{
    std::sort(extruder_ids.begin(), extruder_ids.end());
    m_extruder = nullptr; // this points to object inside `m_extruders`, so should be cleared too
    m_extruders.clear();
    m_extruders.reserve(extruder_ids.size());
    for (unsigned int extruder_id : extruder_ids)
        m_extruders.emplace_back(Extruder(extruder_id, &this->config, config.single_extruder_multi_material.value));
    
    /*  we enable support for multiple extruder if any extruder greater than 0 is used
        (even if prints only uses that one) since we need to output Tx commands
        first extruder has index 0 */
    // An empty id list (e.g. a calibration with nothing to print) must not dereference end().
    this->multiple_extruders = !extruder_ids.empty() && (*std::max_element(extruder_ids.begin(), extruder_ids.end())) > 0;
}

std::string GCodeWriter::preamble()
{
    std::ostringstream gcode;
    
    if (FLAVOR_IS_NOT(gcfMakerWare)) {
        gcode << "G90\n";
        gcode << "G21\n";
    }
    if (FLAVOR_IS(gcfRepRapSprinter) ||
        FLAVOR_IS(gcfRepRapFirmware) ||
        FLAVOR_IS(gcfMarlinLegacy) ||
        FLAVOR_IS(gcfMarlinFirmware) ||
        FLAVOR_IS(gcfTeacup) ||
        FLAVOR_IS(gcfRepetier) ||
        FLAVOR_IS(gcfSmoothie) ||
        FLAVOR_IS(gcfKlipper))
    {
        if (this->config.use_relative_e_distances) {
            gcode << "M83 ; use relative distances for extrusion\n";
        } else {
            gcode << "M82 ; use absolute distances for extrusion\n";
        }
        gcode << this->reset_e(true);
    }
    
    return gcode.str();
}

std::string GCodeWriter::postamble() const
{
    std::ostringstream gcode;
    if (FLAVOR_IS(gcfMachinekit))
          gcode << "M2 ; end of program\n";
    return gcode.str();
}

std::string GCodeWriter::set_temperature(unsigned int temperature, GCodeFlavor flavor, bool wait, int tool, std::string comment){
    if (wait && (flavor == gcfMakerWare || flavor == gcfSailfish))
        return "";

    std::string code;
    if (wait && flavor != gcfTeacup && flavor != gcfRepRapFirmware) {
        code    = "M109";
        if(comment.empty())
            comment = "set nozzle temperature and wait for it to be reached";
    } else {
        if (flavor == gcfRepRapFirmware) { // M104 is deprecated on RepRapFirmware
            code = "G10";
        } else {
            code = "M104";
        }
        if(comment.empty())
            comment = "set nozzle temperature";
    }

    std::ostringstream gcode;
    gcode << code << " ";
    if (flavor == gcfMach3 || flavor == gcfMachinekit) {
        gcode << "P";
    } else {
        gcode << "S";
    }
    gcode << temperature;
    if (tool != -1) {
        if (flavor == gcfRepRapFirmware) {
            gcode << " P" << tool;
        } else {
            gcode << " T" << tool;
        }
    }
    gcode << " ; " << comment << "\n";

    if ((flavor == gcfTeacup || flavor == gcfRepRapFirmware) && wait)
        gcode << "M116 ; wait for temperature to be reached\n";

    return gcode.str();
}

int GCodeWriter::temperature_tool(int tool) const
{
    // set tool to -1 to make sure we won't emit T parameter for single extruder or SEMM
    if (!this->multiple_extruders || m_single_extruder_multi_material)
        tool = -1;
    // Per-nozzle process P4: the T a filament's temperature names is the tool the G-code names for it.
    if (tool >= 0)
        tool = int(this->output_tool(unsigned(tool)));
    return tool;
}

std::string GCodeWriter::set_temperature(unsigned int temperature, bool wait, int tool) const
{
    return set_temperature(temperature, this->config.gcode_flavor, wait, this->temperature_tool(tool));
}

// BBS
std::string GCodeWriter::set_bed_temperature(int temperature, bool wait)
{
    if (temperature == m_last_bed_temperature && (! wait || m_last_bed_temperature_reached))
        return std::string();

    m_last_bed_temperature = temperature;
    m_last_bed_temperature_reached = wait;

    std::string code, comment;
    std::ostringstream gcode;

    if (wait) {
        code = "M190";
        comment = "set bed temperature and wait for it to be reached";
    }
    else {
        code = "M140";
        comment = "set bed temperature";
    }

    gcode << code << " S" << temperature << " ; " << comment << "\n";
    return gcode.str();
}

std::string GCodeWriter::set_chamber_temperature(int temperature, bool wait)
{
    std::string code, comment;
    std::ostringstream gcode;

    if (wait)
    {
        // Orca: should we let the M191 command to turn on the auxiliary fan?
        if (config.auxiliary_fan)
            gcode << "M106 P2 S255 \n";
        gcode << "M191 S" << std::to_string(temperature) << " ;"
              << "set chamber_temperature and wait for it to be reached\n";
        if (config.auxiliary_fan)
            gcode << "M106 P2 S0 \n";
    }
    else {
        code = "M141";
        comment = "set chamber_temperature";
        gcode << code << " S" << temperature << ";" << comment << "\n";
    }
    return gcode.str();
}

// copied from PrusaSlicer
std::string GCodeWriter::set_acceleration_internal(Acceleration type, unsigned int acceleration)
{
    // Clamp the acceleration to the allowed maximum.
    if (type == Acceleration::Print && m_max_acceleration > 0 && acceleration > m_max_acceleration)
        acceleration = m_max_acceleration;
    if (type == Acceleration::Travel && m_max_travel_acceleration > 0 && acceleration > m_max_travel_acceleration)
        acceleration = m_max_travel_acceleration;

    // Are we setting travel acceleration for a flavour that supports separate travel and print acc?
    bool separate_travel = (type == Acceleration::Travel && supports_separate_travel_acceleration(this->config.gcode_flavor));

    auto& last_value = separate_travel ? m_last_travel_acceleration : m_last_acceleration ;
    if (acceleration == 0 || acceleration == last_value)
        return std::string();
    
    last_value = acceleration;

    const std::string value = std::to_string(acceleration);
    std::string       gcode;
    if (FLAVOR_IS(gcfRepetier)) {
        gcode += separate_travel ? "M202 X" : "M201 X";
        gcode += value;
        gcode += " Y";
        gcode += value;
    } else if (FLAVOR_IS(gcfRepRapFirmware) || FLAVOR_IS(gcfMarlinFirmware)) {
        gcode += separate_travel ? "M204 T" : "M204 P";
        gcode += value;
    } else if (FLAVOR_IS(gcfKlipper)) {
        gcode.reserve(96);
        gcode += "SET_VELOCITY_LIMIT ACCEL=";
        gcode += value;
        unsigned int filament_id = m_extruder != nullptr ? m_extruder->id() : 0;
        if (get_value_at(this->config, this->config.accel_to_decel_enable, ConfigFlowDomain::Process, filament_id)) {
            append_klipper_accel_to_decel(gcode, acceleration,
                                          get_value_at(this->config, this->config.accel_to_decel_factor, ConfigFlowDomain::Process, filament_id));
            if (GCodeWriter::full_gcode_comment)
                gcode += " ; adjust ACCEL_TO_DECEL";
        }
    } else {
        gcode += "M204 S";
        gcode += value;
    }

    if (GCodeWriter::full_gcode_comment) gcode += " ; adjust acceleration";
    gcode += "\n";

    return gcode;
}

void GCodeWriter::append_klipper_accel_to_decel(std::string &gcode, unsigned int acceleration, double accel_to_decel_factor)
{
    // Edge: a 3MF or CLI config can carry a factor outside the option's 1-100% range. Nothing for 0 or less
    // (a negative ACCEL_TO_DECEL, or a cruise ratio of 1 or more, would be rejected by Klipper); above 100% is 100%.
    if (!(accel_to_decel_factor > 0.))
        return;
    accel_to_decel_factor = std::min(accel_to_decel_factor, 100.);
    gcode += " ACCEL_TO_DECEL=";
    gcode += float_to_string_decimal_point(acceleration * accel_to_decel_factor / 100);
    gcode += " MINIMUM_CRUISE_RATIO=";
    gcode += float_to_string_decimal_point(1. - accel_to_decel_factor / 100);
}

std::string GCodeWriter::set_jerk_xy(double jerk)
{
    if (jerk < 0.01 || is_approx(jerk, m_last_jerk))
        return std::string();
    
    m_last_jerk = jerk;

    std::ostringstream gcode;
    if (FLAVOR_IS(gcfKlipper)) {
        // Clamp the jerk to the allowed maximum.
        if (m_max_jerk_x > 0 && jerk > m_max_jerk_x)
            jerk = m_max_jerk_x;
        if (m_max_jerk_y > 0 && jerk > m_max_jerk_y)
            jerk = m_max_jerk_y;
        
        gcode << "SET_VELOCITY_LIMIT SQUARE_CORNER_VELOCITY=" << jerk;
    } else if (FLAVOR_IS(gcfRepetier)) {
        // Repetier uses M207 for temporary Jerk and combines X/Y into a single 'X' parameter.
        double jerk_xy = jerk;

        // Clamp against the X machine limit
        if (m_max_jerk_x > 0 && jerk_xy > m_max_jerk_x)
            jerk_xy = m_max_jerk_x;

        // Clamp against the Y machine limit as well to be safe
        if (m_max_jerk_y > 0 && jerk_xy > m_max_jerk_y)
            jerk_xy = m_max_jerk_y;

        // Output the lowest safe limit using ONLY the X parameter
        gcode << "M207 X" << jerk_xy;
    } else {
        double jerk_x = jerk;
        double jerk_y = jerk;
        // Clamp the axis jerk to the allowed maximum.
        if (m_max_jerk_x > 0 && jerk > m_max_jerk_x)
            jerk_x = m_max_jerk_x;
        if (m_max_jerk_y > 0 && jerk > m_max_jerk_y)
            jerk_y = m_max_jerk_y;
        
        gcode << "M205 X" << jerk_x << " Y" << jerk_y;
    }
      
    if (m_is_bbl_printers)
        gcode << std::setprecision(2) << " Z" << m_max_jerk_z << " E" << m_max_jerk_e;

    if (GCodeWriter::full_gcode_comment) gcode << " ; adjust jerk";
    gcode << "\n";

    return gcode.str();

}

std::string GCodeWriter::set_accel_and_jerk(unsigned int acceleration, double jerk)
{
    // Only Klipper supports setting acceleration and jerk at the same time. Throw an error if we try to do this on other flavours.
    if(FLAVOR_IS_NOT(gcfKlipper))
        throw std::runtime_error("set_accel_and_jerk() is only supported by Klipper");

    // Clamp the acceleration to the allowed maximum.
    if (m_max_acceleration > 0 && acceleration > m_max_acceleration)
        acceleration = m_max_acceleration;

    // Clamp the jerk to the allowed maximum.
    if (m_max_jerk_x > 0 && jerk > m_max_jerk_x)
        jerk = m_max_jerk_x;
    if (m_max_jerk_y > 0 && jerk > m_max_jerk_y)
        jerk = m_max_jerk_y;

    const bool set_acceleration = acceleration != 0 && acceleration != m_last_acceleration;
    const bool set_jerk         = jerk > 0.01 && !is_approx(jerk, m_last_jerk);
    if (!set_acceleration && !set_jerk)
        return std::string();

    std::string gcode;
    gcode.reserve(96);
    gcode += "SET_VELOCITY_LIMIT";
    if (set_acceleration) {
        gcode += " ACCEL=";
        gcode += std::to_string(acceleration);
        unsigned int filament_id = m_extruder != nullptr ? m_extruder->id() : 0;
        if (get_value_at(this->config, this->config.accel_to_decel_enable, ConfigFlowDomain::Process, filament_id))
            append_klipper_accel_to_decel(gcode, acceleration,
                                          get_value_at(this->config, this->config.accel_to_decel_factor, ConfigFlowDomain::Process, filament_id));
        m_last_acceleration = acceleration;
    }
    if (set_jerk) {
        gcode += " SQUARE_CORNER_VELOCITY=";
        gcode += float_to_string_decimal_point(jerk);
        m_last_jerk = jerk;
    }

    if (GCodeWriter::full_gcode_comment)
        gcode += " ; adjust VELOCITY_LIMIT(accel/jerk)";
    gcode += "\n";

    return gcode;

}

std::string GCodeWriter::set_junction_deviation(double junction_deviation){
    std::ostringstream gcode;
    if (FLAVOR_IS(gcfMarlinFirmware) && junction_deviation > 0 && m_max_junction_deviation > 0) {
        // Clamp the junction deviation to the allowed maximum.
        gcode << "M205 J";
        if (junction_deviation <= m_max_junction_deviation) {
            gcode << std::fixed << std::setprecision(3) << junction_deviation;
        } else {
            gcode << std::fixed << std::setprecision(3) << m_max_junction_deviation;
        }
        if (GCodeWriter::full_gcode_comment) {
            gcode << " ; Junction Deviation";
        }
        gcode << "\n";
    }
    return gcode.str();
}

std::string GCodeWriter::set_pressure_advance(double pa) const
{
    std::ostringstream gcode;
    if (pa < 0)
        return gcode.str();
    if(m_is_bbl_printers){
        //SoftFever: set L1000 to use linear model
        gcode << "M900 K" <<std::setprecision(4)<< pa << " L1000 M10 ; Override pressure advance value\n";
    }
    else{
        if (FLAVOR_IS(gcfKlipper)) {
            // Keep the space before ';': Anycubic's Klipper port otherwise reads the value as "0.04;"
            // and sets pressure advance to 0.
            gcode << "SET_PRESSURE_ADVANCE ADVANCE=" << std::setprecision(4) << pa << " ; Override pressure advance value\n";
        }
        else if(FLAVOR_IS(gcfRepRapFirmware))
            gcode << ("M572 D0 S") << std::setprecision(4) << pa << "; Override pressure advance value\n";
        else if (FLAVOR_IS(gcfRepetier))
            // Repetier M233: X is quadratic (K), Y is linear (L).
            // Applying the value to both parameters simultaneously.
            gcode << "M233 X" << std::setprecision(4) << pa << " Y" << std::setprecision(4) << pa << " ; Override pressure advance value\n";
        else
            gcode << "M900 K" <<std::setprecision(4)<< pa << "; Override pressure advance value\n";
    }
    return gcode.str();
}

// Orca: input shaping support
std::string GCodeWriter::set_input_shaping(char axis, float damp, float freq, std::string type) const
{
    bool disable = type == "Disable";
    if (disable){
        freq = 0.0f;
        damp = 0.0f;
        axis = 'A';
        type = "Default";
    } else if (freq < 0.0f || damp < 0.f || damp > 1.0f || (axis != 'X' && axis != 'Y' && axis != 'Z' && axis != 'A')) { // A = all axis
        throw std::runtime_error("Invalid input shaping parameters: axis=" + std::string(1, axis) + ", freq=" + std::to_string(freq) + ", damp=" + std::to_string(damp));
    }
    std::ostringstream gcode;
    std::ostringstream params;
    switch (this->config.gcode_flavor.value) {
    case gcfKlipper: {
        if (!type.empty() && type != "Default") {
            params << " SHAPER_TYPE=" << type;
        }
        if (axis != 'A')
        {
            if (freq > 0.0f) {
                params << " SHAPER_FREQ_" << axis << "=" << std::fixed << std::setprecision(2) << freq;
            }
            if (damp > 0.0f) {
                params << " DAMPING_RATIO_" << axis << "=" << std::fixed << std::setprecision(3) << damp;
            }
        } else {
            if (freq > 0.0f || disable) {
                params << " SHAPER_FREQ_X=" << std::fixed << std::setprecision(2) << freq << " SHAPER_FREQ_Y=" << std::fixed << std::setprecision(2) << freq;
            }
            if (damp > 0.0f || disable) {
                params << " DAMPING_RATIO_X=" << std::fixed << std::setprecision(3) << damp << " DAMPING_RATIO_Y=" << std::fixed << std::setprecision(3) << damp;
            }
        }
        if (!params.str().empty()) {
            gcode << "SET_INPUT_SHAPER" << params.str();
        }
        break;
    }
    case gcfRepRapFirmware: {
        if (!type.empty() && type != "Default" && type != "DAA") {
            params << " P\"" << type << "\"";
        }
        if (freq > 0.0f || disable) {
            params << " F" << std::fixed << std::setprecision(2) << freq;
        }
        if (damp > 0.0f || disable) {
            params << " S" << std::fixed << std::setprecision(3) << damp;
        }
        if (!params.str().empty()) {
            gcode << "M593" << params.str();
        }
        break;
    }
    case gcfMarlinFirmware: {
        if (axis != 'A') {
            params << " " << axis;
        }
        if (freq > 0.0f || disable) {
            params << " F" << std::fixed << std::setprecision(2) << freq;
        }
        if (damp > 0.0f || disable) {
            params << " D" << std::fixed << std::setprecision(3) << damp;
        }
        if (!params.str().empty()) {
            gcode << "M593" << params.str();
        }
        break;
    }
    case gcfMarlinLegacy: {
        throw std::runtime_error("Input shaping is not supported by Marlin < 2.1.2.\nCheck your firmware version and update your G-code flavor to 'Marlin 2'");
    }
    default:
        throw std::runtime_error("Input shaping is only supported by Klipper, RepRapFirmware and Marlin 2");
    }
    if (!gcode.str().empty()) {
        if (GCodeWriter::full_gcode_comment) {
            gcode << " ; Override input shaping";
        }
        gcode << "\n";
    }
    return gcode.str();
}


std::string GCodeWriter::reset_e(bool force)
{
    if (FLAVOR_IS(gcfMach3)
        || FLAVOR_IS(gcfMakerWare)
        || FLAVOR_IS(gcfSailfish))
        return "";
    
    if (m_extruder != nullptr) {
        if (is_zero(m_extruder->E()) && ! force)
            return "";
        m_extruder->reset_E();
    }

    if (! this->config.use_relative_e_distances) {
        std::ostringstream gcode;
        gcode << "G92 E0";
        //BBS
        if (GCodeWriter::full_gcode_comment) gcode << " ; reset extrusion distance";
        gcode << "\n";
        return gcode.str();
    } else {
        return "";
    }
}

std::string GCodeWriter::enable_power_loss_recovery(PowerLossRecoveryMode mode) const
{
    if (mode == PowerLossRecoveryMode::PrinterConfiguration)
        return std::string();
    const bool enable = mode == PowerLossRecoveryMode::Enable;
    if (m_is_bbl_printers)
        // Edge: the comment lines Bambu Studio has always written, so a Bambu Lab slice with the
        // option on (the BBL profile default) is unchanged by the option's arrival.
        return enable ? "; open powerlost recovery\nM1003 S1\n" : "; close powerlost recovery\nM1003 S0\n";
    if (FLAVOR_IS(gcfMarlinFirmware)) {
        std::string gcode = enable ? "M413 S1" : "M413 S0";
        if (GCodeWriter::full_gcode_comment)
            gcode += " ; set Power-loss Recovery";
        return gcode + "\n";
    }
    return std::string();
}

std::string GCodeWriter::update_progress(unsigned int num, unsigned int tot, bool allow_100) const
{
    if (FLAVOR_IS_NOT(gcfMakerWare) && FLAVOR_IS_NOT(gcfSailfish))
        return "";

    if (config.disable_m73) {
        return "";
    }
    
    unsigned int percent = (unsigned int)floor(100.0 * num / tot + 0.5);
    if (!allow_100) percent = std::min(percent, (unsigned int)99);
    
    std::ostringstream gcode;
    gcode << "M73 P" << percent;
    //BBS
    if (GCodeWriter::full_gcode_comment) gcode << " ; update progress";
    gcode << "\n";
    return gcode.str();
}

std::string GCodeWriter::toolchange_prefix() const
{
    return config.manual_filament_change ? ";" + GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Manual_Tool_Change) + "T":
           FLAVOR_IS(gcfMakerWare) ? "M135 T" :
           FLAVOR_IS(gcfSailfish)  ? "M108 T" : "T";
}

void GCodeWriter::set_filament_paths(std::function<size_t(unsigned int)> path_of_filament)
{
    m_path_of_filament = std::move(path_of_filament);
    if (!m_path_of_filament)
        return;
    Extruder::reset_shared_retractions();
    for (Extruder &e : m_extruders)
        e.set_shared_retraction(m_path_of_filament(e.id()));
}

std::string GCodeWriter::toolchange(unsigned int extruder_id)
{
    // set the new extruder
	auto it_extruder = Slic3r::lower_bound_by_predicate(m_extruders.begin(), m_extruders.end(), [extruder_id](const Extruder &e) { return e.id() < extruder_id; });
    if (it_extruder == m_extruders.end() || it_extruder->id() != extruder_id) {
        // A missing physical Extruder used to leave a dangling m_extruder (Release asserts
        // compiled out) or, after a silent return, keep E/retract/temp on the old tool while
        // the placeholder already names the new one. Refuse hard so the caller cannot continue.
        const std::string msg = Slic3r::format(
            "GCodeWriter::toolchange: no physical extruder registered for id %1%. "
            "Mixed virtual filament IDs must be resolved to physical extruders before export.",
            extruder_id);
        BOOST_LOG_TRIVIAL(error) << msg;
        throw SlicingError(msg);
    }
    m_extruder = &*it_extruder;
    if (m_path_of_filament)
        m_extruder->set_shared_retraction(m_path_of_filament(extruder_id));
    m_object_block_give_back = 0.;

    // return the toolchange command
    // if we are running a single-extruder setup, just set the extruder and return nothing
    std::ostringstream gcode;
    if (this->multiple_extruders || (this->config.filament_diameter.values.size() > 1 && !is_bbl_printers())) {
        gcode << this->toolchange_prefix() << this->output_tool(extruder_id);
        //BBS
        if (GCodeWriter::full_gcode_comment)
            gcode << " ; change extruder";
        gcode << "\n";
        gcode << this->reset_e(true);
    }
    return gcode.str();
}

std::string GCodeWriter::set_speed(double F, const std::string &comment, const std::string &cooling_marker)
{
    std::string gcode;
    this->set_speed(gcode, F, comment, cooling_marker);
    return gcode;
}

void GCodeWriter::set_speed(std::string &out, double F, const std::string &comment, const std::string &cooling_marker)
{
    if (! std::isfinite(F) || F <= 0.) {
        // Release-active guard: the asserts below are compiled out in Release builds, which used
        // to let F0 / negative / NaN feedrates flow verbatim into the G-code and silently wedge
        // Bambu printers. Refuse the bad value and substitute down the ladder in
        // resolve_guard_fallback().
        //
        // The substitution is NOT silent: report_bad_feedrate() raises a user-visible slicing
        // warning naming the config key that resolved badly (see GCode::do_export). A quiet log
        // line was the original defect - it produced a file that printed at a wrong speed with
        // nothing in the UI to explain why.
        const double fallback = this->resolve_guard_fallback();
        BOOST_LOG_TRIVIAL(error) << "GCodeWriter::set_speed: refusing non-positive or non-finite feedrate "
                                 << F << " (setting: " << (m_feedrate_origin.setting ? m_feedrate_origin.setting : "unknown")
                                 << "), substituting " << fallback;
        this->report_bad_feedrate(F, fallback);
        F = fallback;
    }
    assert(F > 0.);
    assert(F < 100000.);

    m_current_speed = F;
    GCodeG1Formatter w;
    // Seed the formatter's own guard with the same ladder, so the choke-point clamp in emit_axis
    // substitutes the outer wall speed rather than a bare constant if it ever has to fire.
    w.set_fallback_feedrate(this->resolve_guard_fallback());
    w.emit_f(F);
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    w.emit_string(cooling_marker);
    w.append_to(out);
}


double GCodeWriter::active_travel_speed(bool first_layer_aware) const
{
    unsigned int extruder_id = m_extruder != nullptr ? m_extruder->id() : 0;
    double speed = get_value_at(this->config, this->config.travel_speed, ConfigFlowDomain::Process, extruder_id);

    if (first_layer_aware && m_is_first_layer) {
        const auto ilt_fop = get_value_at(this->config, this->config.initial_layer_travel_speed, ConfigFlowDomain::Process, extruder_id);
        speed              = ilt_fop.percent ? (ilt_fop.value * 0.01 * speed) : ilt_fop.value;
    }

    return speed;
}

// Snapmaker #993: machine_max_speed_z caps generated Z travel (pure Z moves, lifts and unlifts, the Z
// component of XYZ travel and of the spiral lift).
double GCodeWriter::z_travel_speed_uncapped() const
{
    double speed = this->config.travel_speed_z.value;
    if (speed == 0.)
        speed = this->active_travel_speed(true);
    return speed;
}

double GCodeWriter::z_travel_speed() const
{
    return this->cap_speed_for_z(this->z_travel_speed_uncapped(), 1., 1.);
}

double GCodeWriter::cap_speed_for_z(double speed, double dz, double length) const
{
    if (!(m_max_speed_z > 0.) || dz == 0. || !(length > 0.))
        return speed;
    const double max_speed = m_max_speed_z * length / std::abs(dz);
    // Round the feedrate down so output formatting cannot push the Z component over the limit.
    const double feedrate_scale = 60. * GCodeFormatter::pow_10[GCodeFormatter::XYZF_EXPORT_DIGITS];
    return std::min(speed, std::floor(max_speed * feedrate_scale) / feedrate_scale);
}

double GCodeWriter::xyz_travel_speed(const Vec3d &from, const Vec3d &to, double speed) const
{
    Vec3d delta;
    for (int axis = 0; axis < 3; ++axis)
        delta(axis) = GCodeFormatter::quantize_xyzf(to(axis)) - GCodeFormatter::quantize_xyzf(from(axis));
    return this->cap_speed_for_z(speed, delta.z(), delta.norm());
}

// Snapmaker #993 (Edge): after an XY-then-Z travel from an unknown position (after a tool change or
// custom G-code) the next lines are often the wipe tower's or custom G-code, which may move without an
// F word of their own and so inherit the last feedrate. Leave the feedrate they inherited before the
// cap active, rather than the capped Z one. Nothing is written when the cap did not lower the speed.
std::string GCodeWriter::restore_uncapped_z_feedrate() const
{
    const double uncapped = this->z_travel_speed_uncapped();
    if (!(this->z_travel_speed() < uncapped))
        return std::string();
    GCodeG1Formatter w;
    this->seed_formatter_guard(w);
    w.emit_f(uncapped * 60.0);
    return w.string();
}

void GCodeWriter::defer_z_move(double z)
{
    // Consecutive deferrals without a Z move in between keep the Z the head is really at.
    if (!m_has_deferred_z || m_pos.z() != m_deferred_to_z)
        m_deferred_from_z = m_pos.z();
    m_has_deferred_z = true;
    m_deferred_to_z  = z;
    m_pos.z()        = z;
}

std::string GCodeWriter::travel_to_xy(const Vec2d &point, const std::string &comment)
{
    m_pos(0) = point(0);
    m_pos(1) = point(1);

    this->set_current_position_clear(true);
    //BBS: take plate offset into consider
    Vec2d point_on_plate = { point(0) - m_x_offset, point(1) - m_y_offset };
    
    GCodeG1Formatter w;
    w.emit_xy(point_on_plate);
    auto speed = this->active_travel_speed(true);
    this->seed_formatter_guard(w);
    w.emit_f(speed * 60.0);
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    return w.string();
}

std::string GCodeWriter::travel_to_xyz(const Vec3d &point, const std::string &comment, bool force_z)
{
    // FIXME: This function was not being used when travel_speed_z was separated (bd6badf).
    // Calculation of feedrate was not updated accordingly. If you want to use
    // this function, fix it first.
    //std::terminate();

    /*  If target Z is lower than current Z but higher than nominal Z we
        don't perform the Z move but we only move in the XY plane and
        adjust the nominal Z by reducing the lift amount that will be 
        used for unlift. */
        // BBS
    Vec3d dest_point = point;
    // Snapmaker #993: a travel that only changes Z is a Z travel (travel_speed_z, capped by machine_max_speed_z).
    const bool only_z = to_2d(dest_point) == to_2d(m_pos);
    auto travel_speed = only_z ? this->z_travel_speed() : this->active_travel_speed(true);
    // Snapmaker #993 (Edge): where the head physically is in Z. It differs from m_pos.z() between a layer
    // change and its travel; the Z speed cap measures from here, the lift geometry still from m_pos.
    const double head_z = this->physical_z();
    // Edge: with the position unclear the travel goes XY first, for a head that custom G-code (a filament change, a
    // timelapse photo) left above the layer. Left below the target it would cross the plate low, so it rises first.
    // Not while the Z isn't known yet (after the start G-code), nor for the Z step of a layer change without a move.
    const bool rise_first = !this->is_current_position_clear() && !m_has_deferred_z && m_pos.z() > EPSILON &&
        m_pos.z() < point.z() - EPSILON;
    //BBS: a z_hop need to be handle when travel
    if (std::abs(m_to_lift) > EPSILON) {
        assert(std::abs(m_lifted) < EPSILON);
        //BBS: don't need to do real lift if the current position is absolutely same with target.
        //This ususally happens when the last extrusion line is short and the end of wipe position
        //is same with the traget point by chance.
        if ((!this->is_current_position_clear() || m_pos != dest_point) &&
            m_to_lift + m_pos(2) > point(2)) {
            m_lifted = m_to_lift + m_pos(2) - point(2);
            dest_point(2) = m_to_lift + m_pos(2);
        }
        m_to_lift = 0.;

        std::string slop_move;
        //BBS: minus plate offset
        Vec3d source = { m_pos(0) - m_x_offset, m_pos(1) - m_y_offset, m_pos(2) };
        Vec3d target = { dest_point(0) - m_x_offset, dest_point(1) - m_y_offset, dest_point(2) };
        Vec3d delta = target - source;
        Vec2d delta_no_z = { delta(0), delta(1) };
        // Snapmaker #993: the head, for the Z speed cap of each emitted segment.
        Vec3d head = { source.x(), source.y(), head_z };
        //BBS: don'need slope travel because we don't know where is the source position the first time
        //BBS: Also don't need to do slope move or spiral lift if x-y distance is absolute zero
        if (delta(2) > 0 && delta_no_z.norm() != 0.0f)    {
            //BBS: SpiralLift
            if (m_to_lift_type == LiftType::SpiralLift && this->is_current_position_clear()) {
                //BBS: todo: check the arc move all in bed area, if not, then use lazy lift
                double radius = delta(2) / (2 * PI * atan(this->extruder()->travel_slope()));
                Vec2d ij_offset = radius * delta_no_z.normalized();
                ij_offset = { -ij_offset(1), ij_offset(0) };
                // Orca: only perform the spiral lift if its full circle stays inside the
                // printable area of the active extruder, otherwise fall back to a normal
                // lift to avoid colliding with the print boundary. `source` is already in
                // bed coordinates (plate offset removed), matching the printable area.
                const Vec2d spiral_center = { source.x() + ij_offset.x(), source.y() + ij_offset.y() };
                if (this->spiral_lift_fits_printable_area(spiral_center, radius))
                    slop_move = this->_spiral_travel_to_z(target(2), ij_offset, "spiral lift Z");
                else
                    slop_move = _travel_to_z(target.z(), "normal lift Z");
                head.z() = target.z();
            }
            //BBS: LazyLift
            else if (m_to_lift_type == LiftType::LazyLift &&
                this->is_current_position_clear() && 
                atan2(delta(2), delta_no_z.norm()) < this->extruder()->travel_slope()) {
                //BBS: check whether we can make a travel like
                //   _____
                //  /       to make the z list early to avoid to hit some warping place when travel is long.
                Vec2d temp = delta_no_z.normalized() * delta(2) / tan(this->extruder()->travel_slope());
                Vec3d slope_top_point = Vec3d(temp(0), temp(1), delta(2)) + source;
                GCodeG1Formatter w0;
                w0.emit_xyz(slope_top_point);
                this->seed_formatter_guard(w0);
                w0.emit_f(this->xyz_travel_speed(head, slope_top_point, travel_speed) * 60.0);
                //BBS
                w0.emit_comment(GCodeWriter::full_gcode_comment, comment);
                slop_move = w0.string();
                head = slope_top_point;
            }
            else if (m_to_lift_type == LiftType::NormalLift) {
                slop_move = _travel_to_z(target.z(), "normal lift Z");
                head.z() = target.z();
            }
        }

        // A slope or spiral lift writes nothing while the position is unclear.
        if (rise_first && slop_move.empty())
            slop_move = _travel_to_z(target.z(), "rise before travel Z");

        std::string xy_z_move;
        {
            GCodeG1Formatter w0;
            if (this->is_current_position_clear()) {
                w0.emit_xyz(target);
                this->seed_formatter_guard(w0);
                w0.emit_f(this->xyz_travel_speed(head, target, travel_speed) * 60.0);
                w0.emit_comment(GCodeWriter::full_gcode_comment, comment);
                xy_z_move = w0.string();
            }
            else {
                w0.emit_xy(Vec2d(target.x(), target.y()));
                this->seed_formatter_guard(w0);
                w0.emit_f(travel_speed * 60.0);
                w0.emit_comment(GCodeWriter::full_gcode_comment, comment);
                xy_z_move = w0.string() + _travel_to_z(target.z(), comment) + this->restore_uncapped_z_feedrate();
            }
        }
        m_pos = dest_point;
        m_has_deferred_z = false;
        this->set_current_position_clear(true);
        return slop_move + xy_z_move;
    }
    else if (!force_z && !this->will_move_z(point(2))) {
        double nominal_z = m_pos(2) - m_lifted;
        m_lifted -= (point(2) - nominal_z);
        // In case that z_hop == layer_height we could end up with almost zero in_m_lifted
        // and a retract could be skipped
        if (std::abs(m_lifted) < EPSILON)
            m_lifted = 0.;
        //BBS
        this->set_current_position_clear(true);
        return this->travel_to_xy(to_2d(point));
    }
    // A lifted nozzle that has to end lower travels at the lifted height and descends at the
    // target, so it never sinks while crossing the print. (OrcaSlicer #16933)
    // Ordinary retract-on-layer-change never reaches this: lift() only sets m_to_lift, and the
    // pending-lift branch above already hops and travels at hop height. This split is for an
    // already-applied hop (m_lifted) that force_z or a below-layer target would otherwise
    // cancel into one combined XYZ move.
    const bool descend_after_xy = m_lifted > EPSILON && point(2) < m_pos(2) - EPSILON && this->is_current_position_clear() &&
        (to_2d(point) - to_2d(m_pos)).norm() > EPSILON;
    /*  In all the other cases, we move to the target Z and cancel the lift: in a single XYZ move,
        or XY first and then Z after a filament change or when coming down from a lift. */
    m_lifted = 0;
    
    //BBS: take plate offset into consider
    Vec3d point_on_plate = { dest_point(0) - m_x_offset, dest_point(1) - m_y_offset, dest_point(2) };
    std::string out_string;
    GCodeG1Formatter w;
    if (!this->is_current_position_clear() || descend_after_xy)
    {
        if (rise_first)
            out_string = _travel_to_z(point_on_plate.z(), "rise before travel Z");
        //force to move xy first then z after filament change, or when coming down from a lift
        w.emit_xy(Vec2d(point_on_plate.x(), point_on_plate.y()));
        this->seed_formatter_guard(w);
        w.emit_f(this->active_travel_speed() * 60.0);
        w.emit_comment(GCodeWriter::full_gcode_comment, comment);
        // The Z move happens at the target, so it is emitted and timed from there.
        m_pos = Vec3d(dest_point.x(), dest_point.y(), m_pos(2));
        out_string += w.string() + _travel_to_z(point_on_plate.z(), comment) + this->restore_uncapped_z_feedrate();
    } else {
        GCodeG1Formatter w;
        w.emit_xyz(point_on_plate);
        this->seed_formatter_guard(w);
        // Snapmaker #993: cap the Z component, measured from where the head physically is.
        const Vec3d  head  = { m_pos(0) - m_x_offset, m_pos(1) - m_y_offset, head_z };
        const double speed = only_z ? this->z_travel_speed() : this->active_travel_speed();
        w.emit_f(this->xyz_travel_speed(head, point_on_plate, speed) * 60.0);
        w.emit_comment(GCodeWriter::full_gcode_comment, comment);
        out_string = w.string();
    }

    m_pos = dest_point;
    m_has_deferred_z = false;
    this->set_current_position_clear(true);
    return out_string;
}

std::string GCodeWriter::travel_to_z(double z, const std::string &comment, bool force)
{
    /*  If target Z is lower than current Z but higher than nominal Z
        we don't perform the move but we only adjust the nominal Z by
        reducing the lift amount that will be used for unlift. */
    if (!force && !this->will_move_z(z)) {
        double nominal_z = m_pos(2) - m_lifted;
        m_lifted -= (z - nominal_z);
        if (std::abs(m_lifted) < EPSILON)
            m_lifted = 0.;
        return "";
    }
    
    /*  In all the other cases, we perform an actual Z move and cancel
        the lift. */
    m_lifted = 0;
    return this->_travel_to_z(z, comment);
}

std::string GCodeWriter::_travel_to_z(double z, const std::string &comment)
{
    m_pos(2) = z;
    m_has_deferred_z = false;

    GCodeG1Formatter w;
    w.emit_z(z);
    this->seed_formatter_guard(w);
    // Snapmaker #993: capped by machine_max_speed_z.
    w.emit_f(this->z_travel_speed() * 60.0);
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    return w.string();
}

std::string GCodeWriter::_spiral_travel_to_z(double z, const Vec2d &ij_offset, const std::string &comment)
{
    std::string output;
    // Snapmaker #993 (Edge adaptation): the spiral keeps its speed (travel_speed_z, else the travel speed)
    // and is slowed only as far as its Z component needs to stay within machine_max_speed_z. Upstream
    // slows the whole spiral to the Z limit, which would make every spiral lift many times slower than
    // the firmware itself would run it. After a layer change the head still sits at the previous
    // layer's Z (physical_z()), which is where the first segment or the arc really starts.
    const double speed  = this->z_travel_speed_uncapped();
    const double head_z = this->physical_z();

    // Orca: if arc fitting is disabled, approximate the arc with small linear segments. Bambu Studio 2.9.1 writes the
    // spiral lift as one G3 on its printers whatever enable_arc_fitting says (the H3C/A2L/P2S presets turn it off), and
    // the segmented spiral cost about 24 short Z-climbing moves per lift (owner decision 2026-11-05, #854).
    if (!this->config.enable_arc_fitting && !m_is_bbl_printers) {
        const double z_start = m_pos(2); // starting Z height

        const double px = m_pos(0) - m_x_offset;        // take plate offset into consideration
        const double py = m_pos(1) - m_y_offset;        // take plate offset into consideration
        const double cx = px + ij_offset(0);            // center x
        const double cy = py + ij_offset(1);            // center y
        const double radius = ij_offset.norm();         // radius

        // Number of linear segments approximating the circle, chosen so that a chord never deviates
        // from the true arc by more than the slicing resolution. A resolution of 0 means "no
        // simplification", which has no finite segment count, so it takes the upper bound.
        constexpr size_t min_segments = 8;              // keep a small spiral visibly round
        constexpr size_t max_segments = 128;            // bound the emitted G-code
        const int segments = int(m_resolution > 0. ?
            std::clamp(Geometry::ArcWelder::arc_discretization_steps(radius, 2. * M_PI, m_resolution), min_segments, max_segments) :
            max_segments);

        const double a0 = std::atan2(py - cy, px - cx); // start angle

        // approximate the arc with small linear segments (the last point is the start point, for exactness)
        std::vector<Vec3d> points;
        points.reserve(size_t(segments));
        for (int i = 1; i < segments; ++i) {
            const double t = double(i) / segments;      // parametric position along arc
            const double a = a0 + 2. * M_PI * t;        // CCW arc param, full circle
            points.emplace_back(cx + radius * std::cos(a), // point on circle
                                cy + radius * std::sin(a),
                                z_start + (z - z_start) * t); // interpolated Z height
        }
        points.emplace_back(px, py, z);                 // final point to ensure exactness

        // Snapmaker #993: the slowest feedrate any segment needs for its Z component. The first segment
        // starts where the head is; after a layer change it also climbs the layer height, so it alone
        // may need a lower feedrate, which is then restored on the second segment.
        double first_speed = speed;
        double rest_speed  = speed;
        Vec3d  prev(px, py, head_z);
        for (size_t i = 0; i < points.size(); ++i) {
            double &segment_speed = i == 0 ? first_speed : rest_speed;
            segment_speed         = std::min(segment_speed, this->xyz_travel_speed(prev, points[i], speed));
            prev                  = points[i];
        }
        const bool   split_first  = head_z != z_start && first_speed < rest_speed;
        const double header_speed = split_first ? first_speed : std::min(first_speed, rest_speed);

        output.reserve(points.size() * 40);             // ~40 characters per emitted G1 line

        GCodeG1Formatter w;                             // set feedrate
        this->seed_formatter_guard(w);                  // Edge: feedrate guard, as for every other F word
        w.emit_f(header_speed * 60.0);
        w.emit_comment(GCodeWriter::full_gcode_comment, comment);
        output += w.string();

        for (size_t i = 0; i < points.size(); ++i) {
            GCodeG1Formatter wp;
            wp.emit_xyz(points[i]);
            if (split_first && i == 1) {
                this->seed_formatter_guard(wp);
                wp.emit_f(rest_speed * 60.0);
            }
            output += wp.string();
        }
    } else { // Orca: if arc fitting is enabled emit a G2/G3 command for the spiral lift
        output = std::string("G17") + (full_gcode_comment ? " ; XY plane for arc\n" : "\n");

        GCodeG2G3Formatter w(true);
        w.emit_z(z);
        w.emit_ij(ij_offset);
        w.emit_string(" P1 ");
        this->seed_formatter_guard(w);
        // Snapmaker #993: one full turn of radius |IJ| from the head's Z to z, Z component capped.
        const double dz         = GCodeFormatter::quantize_xyzf(z) - GCodeFormatter::quantize_xyzf(head_z);
        const double radius     = std::hypot(GCodeFormatter::quantize_xyzf(ij_offset.x()), GCodeFormatter::quantize_xyzf(ij_offset.y()));
        const double arc_length = std::hypot(2. * M_PI * radius, dz);
        w.emit_f(this->cap_speed_for_z(speed, dz, arc_length) * 60.0);
        w.emit_comment(GCodeWriter::full_gcode_comment, comment);

        output += w.string();
    }

    m_pos(2) = z;
    m_has_deferred_z = false;
    return output;
}

bool GCodeWriter::will_move_z(double z) const
{
    /* If target Z is lower than current Z but higher than nominal Z
        we don't perform an actual Z move. */
    if (m_lifted > 0) {
        double nominal_z = m_pos(2) - m_lifted;
        if (z >= nominal_z && z <= m_pos(2))
            return false;
    }
    // BBS.
    // Dont move z if it is the same as target z
    else if (std::abs(m_pos(2) - z) < EPSILON) {
        return false;
    }
    return true;
}

std::string GCodeWriter::extrude_to_xy(const Vec2d &point, double dE, const std::string &comment, bool force_no_extrusion)
{
    std::string gcode;
    this->extrude_to_xy(gcode, point, dE, comment, force_no_extrusion);
    return gcode;
}

void GCodeWriter::extrude_to_xy(std::string &out, const Vec2d &point, double dE, const std::string &comment, bool force_no_extrusion)
{
    m_pos(0) = point(0);
    m_pos(1) = point(1);
    if(std::abs(dE) <= std::numeric_limits<double>::epsilon())
        force_no_extrusion = true;
    
    if (!force_no_extrusion)
        m_extruder->extrude(dE);

    //BBS: take plate offset into consider
    Vec2d point_on_plate = { point(0) - m_x_offset, point(1) - m_y_offset };

    GCodeG1Formatter w;
    w.emit_xy(point_on_plate);
    if (!force_no_extrusion)
        w.emit_e(m_extruder->E());
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    w.append_to(out);
}

//BBS: generate G2 or G3 extrude which moves by arc
//point is end point which means X and Y axis
//center_offset is I and J axis
std::string GCodeWriter::extrude_arc_to_xy(const Vec2d& point, const Vec2d& center_offset, double dE, const bool is_ccw, const std::string& comment, bool force_no_extrusion)
{
    std::string gcode;
    this->extrude_arc_to_xy(gcode, point, center_offset, dE, is_ccw, comment, force_no_extrusion);
    return gcode;
}

void GCodeWriter::extrude_arc_to_xy(std::string &out, const Vec2d& point, const Vec2d& center_offset, double dE, const bool is_ccw, const std::string& comment, bool force_no_extrusion)
{
    m_pos(0) = point(0);
    m_pos(1) = point(1);
    if (!force_no_extrusion)
        m_extruder->extrude(dE);

    Vec2d point_on_plate = { point(0) - m_x_offset, point(1) - m_y_offset };

    GCodeG2G3Formatter w(is_ccw);
    w.emit_xy(point_on_plate);
    w.emit_ij(center_offset);
    if (!force_no_extrusion)
        w.emit_e(m_extruder->E());
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    w.append_to(out);
}

std::string GCodeWriter::extrude_to_xyz(const Vec3d &point, double dE, const std::string &comment, bool force_no_extrusion)
{
    std::string gcode;
    this->extrude_to_xyz(gcode, point, dE, comment, force_no_extrusion);
    return gcode;
}

void GCodeWriter::extrude_to_xyz(std::string &out, const Vec3d &point, double dE, const std::string &comment, bool force_no_extrusion)
{
    m_pos = point;
    m_has_deferred_z = false;
    m_lifted = 0;
    if (!force_no_extrusion)
        m_extruder->extrude(dE);
    
    //BBS: take plate offset into consider
    Vec3d point_on_plate = { point(0) - m_x_offset, point(1) - m_y_offset, point(2) };

    GCodeG1Formatter w;
    w.emit_xyz(point_on_plate);
    if (!force_no_extrusion)
        w.emit_e(m_extruder->E());
    //BBS
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    w.append_to(out);
}

std::string GCodeWriter::retract(bool before_wipe, double retract_length)
{
    double factor = before_wipe ? m_extruder->retract_before_wipe() : 1.;
    assert(factor >= 0. && factor <= 1. + EPSILON);
    return this->_retract(
        retract_length > EPSILON ? retract_length : factor * m_extruder->retraction_length(),
        factor * m_extruder->retract_restart_extra(),
        "retract"
    );
}

std::string GCodeWriter::retract_for_toolchange(bool before_wipe, double retract_length)
{
    double factor = before_wipe ? m_extruder->retract_before_wipe() : 1.;
    assert(factor >= 0. && factor <= 1. + EPSILON);
    return this->_retract(
        retract_length > EPSILON ? retract_length : factor * m_extruder->retract_length_toolchange(),
        // The firmware unretracts what it retracted (G11), it cannot take an extra length.
        this->config.use_firmware_retraction ? 0. : factor * m_extruder->retract_restart_extra_toolchange(),
        "retract for toolchange",
        true
    );
}

std::string GCodeWriter::_retract(double length, double restart_extra, const std::string &comment, bool toolchange)
{
    if (m_hold_retraction)
        return {};
    /*  If firmware retraction is enabled, we use a fake value of 1
    since we ignore the actual configured retract_length which
    might be 0, in which case the retraction logic gets skipped. */
    if (this->config.use_firmware_retraction)
        length = 1;
    // Retracted further by the last object's block (neutral blocks): what is given back leaves the retraction asked for now.
    if (m_object_block_give_back > 0.)
        m_object_block_give_back = std::max(0., std::min(m_object_block_give_back, m_extruder->retracted() - length));

    std::string gcode;
    if (double dE = m_extruder->retract(length, restart_extra, toolchange);  !is_zero(dE)) {
        if (this->config.use_firmware_retraction) {
            gcode = FLAVOR_IS(gcfMachinekit) ? "G22 ; retract\n" : "G10 ; retract\n";
        }
        else {
            // BBS
            GCodeG1Formatter w;
            w.emit_e(m_extruder->E());
            this->seed_formatter_guard(w);
            w.emit_f(m_extruder->retract_speed() * 60.);
            // BBS
            w.emit_comment(GCodeWriter::full_gcode_comment, comment);
            gcode = w.string();
        }
    }
    
    if (FLAVOR_IS(gcfMakerWare))
        gcode += "M103 ; extruder off\n";

    return gcode;
}

std::string GCodeWriter::unretract(double extra, double speed)
{
    std::string gcode;
    m_object_block_give_back = 0.;
    
    if (FLAVOR_IS(gcfMakerWare))
        gcode = "M101 ; extruder on\n";
    
    if (double dE = m_extruder->unretract(extra); !is_zero(dE)) {
        if (this->config.use_firmware_retraction) {
            gcode += FLAVOR_IS(gcfMachinekit) ? "G23 ; unretract\n" : "G11 ; unretract\n";
            gcode += this->reset_e();
        }
        else {
            //BBS
            // use G1 instead of G0 because G0 will blend the restart with the previous travel move
            GCodeG1Formatter w;
            w.emit_e(m_extruder->E());
            this->seed_formatter_guard(w);
            w.emit_f((speed > 0. ? speed : m_extruder->deretract_speed()) * 60.);
            //BBS
            w.emit_comment(GCodeWriter::full_gcode_comment, " ; unretract");
            gcode += w.string();
        }
    }
    
    return gcode;
}

/*  If this method is called more than once before calling unlift(),
    it will not perform subsequent lifts, even if Z was raised manually
    (i.e. with travel_to_z()) and thus _lifted was reduced. */
std::string GCodeWriter::lift(LiftType lift_type, bool spiral_vase)
{
    // check whether the above/below conditions are met
    double target_lift = 0;
    {
        double above = this->config.retract_lift_above.get_at(m_extruder->id());
        double below = this->config.retract_lift_below.get_at(m_extruder->id());
        if (m_pos(2) >= above && (below == 0 || m_pos(2) <= below))
            target_lift = this->config.z_hop.get_at(m_extruder->id());
    }
    // BBS
    if (m_lifted == 0 && m_to_lift == 0 && target_lift > 0) {
        if (spiral_vase) {
            m_lifted = target_lift;
            return this->_travel_to_z(m_pos(2) + target_lift, "lift Z");
        }
        else {
            m_to_lift = target_lift;
            m_to_lift_type = lift_type;
        }
    }
    return "";
}

std::string GCodeWriter::apply_pending_lift()
{
    if (m_extruder == nullptr || std::abs(m_to_lift) <= EPSILON || std::abs(m_lifted) > EPSILON)
        return "";
    // Always a straight lift: the tower travel that follows is raw G-code, so a spiral or slope
    // would start from a position the writer does not track through that travel.
    m_lifted  = m_to_lift;
    m_to_lift = 0.;
    return this->_travel_to_z(m_pos(2) + m_lifted, "normal lift Z");
}

std::string GCodeWriter::unlift()
{
    std::string gcode;
    if (m_lifted > 0) {
        gcode += this->_travel_to_z(m_pos(2) - m_lifted, "restore layer Z");
        m_lifted = 0;
    }
    m_to_lift = 0.;
    return gcode;
}

std::string GCodeWriter::unlift_and_unretract(double extra, double speed)
{
    if (m_lifted <= 0 || m_extruder == nullptr || this->config.use_firmware_retraction || FLAVOR_IS(gcfMakerWare))
        return this->unlift() + this->unretract(extra, speed);
    const double dz = m_lifted;
    const double z  = m_pos(2) - m_lifted;
    m_lifted        = 0;
    m_to_lift       = 0.;
    m_pos(2)        = z;
    m_has_deferred_z = false;
    const double dE = m_extruder->unretract(extra);
    m_object_block_give_back = 0.;

    GCodeG1Formatter w;
    w.emit_z(z);
    if (!is_zero(dE))
        w.emit_e(m_extruder->E());
    this->seed_formatter_guard(w);
    double f = this->z_travel_speed();
    if (dE > 0.) {
        const double e_speed = speed > 0. ? speed : m_extruder->deretract_speed();
        if (e_speed > 0.)
            f = std::min(f, e_speed * dz / dE);
    }
    w.emit_f(f * 60.);
    w.emit_comment(GCodeWriter::full_gcode_comment, " ; restore layer Z, unretract while descending");
    return w.string();
}


bool GCodeWriter::can_reach(const Vec2d &bed_point) const
{
    const Polygon *area = this->active_printable_area();
    return area == nullptr || area->contains(Point::new_scale(bed_point.x(), bed_point.y()));
}

std::pair<std::string, std::string> GCodeWriter::park_and_return(const Vec2d &park, double clearance, double max_z, double extra_retract) const
{
    if (m_extruder == nullptr || !this->is_current_position_clear())
        return {};
    const bool   comments = GCodeWriter::full_gcode_comment;
    const Vec2d  here(m_pos.x() - m_x_offset, m_pos.y() - m_y_offset);
    const double head_z    = this->physical_z();
    const double nominal_z = m_pos.z() - m_lifted;
    double       park_z    = std::max(head_z, nominal_z + clearance);
    if (max_z > 0.)
        park_z = std::min(park_z, std::max(head_z, max_z));

    std::string there, back;
    auto line = [this, comments](std::string &out, std::optional<Vec2d> xy, std::optional<double> z, std::optional<double> e,
                                 double F, const char *comment) {
        GCodeG1Formatter w;
        if (xy)
            w.emit_xy(*xy);
        if (z)
            w.emit_z(*z);
        if (e)
            w.emit_e(*e);
        this->seed_formatter_guard(w);
        w.emit_f(F);
        w.emit_comment(comments, comment);
        w.append_to(out);
    };

    // Retract, unless the filament already is; `back` gives back exactly what `there` took.
    // Edge (consistent layer time PR 3): E where the normal retraction leaves it (absolute E), for the extra.
    double e_retracted = m_extruder->E();
    if (this->config.use_firmware_retraction) {
        if (m_extruder->retracted() < EPSILON) {
            there += FLAVOR_IS(gcfMachinekit) ? "G22 ; retract\n" : "G10 ; retract\n";
            back   = FLAVOR_IS(gcfMachinekit) ? "G23 ; unretract\n" : "G11 ; unretract\n";
        }
    } else if (const double length = std::max(0., m_extruder->retraction_length() - m_extruder->retracted()); length > EPSILON) {
        const bool relative = this->config.use_relative_e_distances.value;
        line(there, std::nullopt, std::nullopt, relative ? -length : m_extruder->E() - length, m_extruder->retract_speed() * 60.,
             "retract for pause");
        line(back, std::nullopt, std::nullopt, relative ? length : m_extruder->E(), m_extruder->deretract_speed() * 60.,
             "unretract after pause");
        e_retracted = m_extruder->E() - length;
    }
    std::string unretract = std::move(back);
    back.clear();

    const bool lift = park_z > head_z + EPSILON;
    if (lift)
        line(there, std::nullopt, park_z, std::nullopt, this->z_travel_speed() * 60., "lift for pause");
    const double travel_F = this->active_travel_speed() * 60.;
    line(there, park, std::nullopt, std::nullopt, travel_F, "park for pause");
    // The extra retraction is taken and given back at the park position, so the filament it pushes out on the way
    // back to pressure lands there.
    if (extra_retract > EPSILON && !this->config.use_firmware_retraction) {
        const bool relative = this->config.use_relative_e_distances.value;
        line(there, std::nullopt, std::nullopt, relative ? -extra_retract : e_retracted - extra_retract, m_extruder->retract_speed() * 60.,
             "extra retract for pause");
        line(back, std::nullopt, std::nullopt, relative ? extra_retract : e_retracted, m_extruder->deretract_speed() * 60.,
             "extra unretract after pause");
    }
    line(back, here, std::nullopt, std::nullopt, travel_F, "back from pause");
    if (lift)
        line(back, std::nullopt, head_z, std::nullopt, this->z_travel_speed() * 60., "lower after pause");
    back += unretract;
    return { std::move(there), std::move(back) };
}

std::string GCodeWriter::set_fan(const GCodeFlavor gcode_flavor, unsigned int speed, unsigned int part_cooling_fan_min_pwm)
{
    std::ostringstream gcode;
    // ORCA: clamp non-zero fan commands up to the configured PWM floor so fans that can't spool at low duty
    // cycles still start reliably. Zero (fan off) is preserved exactly so disable-fan commands are never altered.
    if (speed > 0 && part_cooling_fan_min_pwm > 0 && speed < part_cooling_fan_min_pwm)
        speed = part_cooling_fan_min_pwm;
    if (speed == 0) {
        switch (gcode_flavor) {
        case gcfTeacup:
            gcode << "M106 S0"; break;
        case gcfMakerWare:
        case gcfSailfish:
            gcode << "M127";    break;
        default:
            gcode << "M106 S0";    break;
        }
        if (GCodeWriter::full_gcode_comment)
            gcode << " ; disable fan";
        gcode << "\n";
    } else {
        switch (gcode_flavor) {
        case gcfMakerWare:
        case gcfSailfish:
            gcode << "M126";    break;
        case gcfMach3:
        case gcfMachinekit:
            gcode << "M106 P" << static_cast<unsigned int>(255.5 * speed / 100.0); break;
        default:
            gcode << "M106 S" << static_cast<unsigned int>(255.5 * speed / 100.0); break;
        }
        if (GCodeWriter::full_gcode_comment) 
            gcode << " ; enable fan";
        gcode << "\n";
    }
    return gcode.str();
}

std::string GCodeWriter::set_fan(unsigned int speed) const
{
    //BBS
    // ORCA: pick up the per-printer PWM floor from the active config.
    return GCodeWriter::set_fan(this->config.gcode_flavor, speed,
                                static_cast<unsigned int>(std::max(0, this->config.part_cooling_fan_min_pwm.value)));
}

//BBS: set additional fan speed for BBS machine only
std::string GCodeWriter::set_additional_fan(unsigned int speed)
{
    return set_additional_fan(AUX_FAN_STANDARD_GCODE_INDEX, speed);
}

// Bambu Studio 02.09.01.70: P2 is the standard auxiliary fan, P10 the optional one (the H3C's left fan).
std::string GCodeWriter::set_additional_fan(int gcode_index, unsigned int speed)
{
    std::ostringstream gcode;

    gcode << "M106 " << "P" << gcode_index << " " << "S" << (int)(255.0 * speed / 100.0);
    if (GCodeWriter::full_gcode_comment) {
        if (speed == 0)
            gcode << " ; disable additional fan ";
        else
            gcode << " ; enable additional fan ";
    }
    gcode << "\n";
    return gcode.str();
}

std::string GCodeWriter::set_exhaust_fan( int speed,bool add_eol)
{
    std::ostringstream gcode;
    gcode << "M106" << " P3" << " S" << (int)(speed / 100.0 * 255);

    if(add_eol)
        gcode << "\n";
    return gcode.str();
}

void GCodeWriter::add_object_start_labels(std::string& gcode)
{
    if (!m_gcode_label_objects_start.empty()) {
        if (m_object_label_hook)
            gcode += m_object_label_hook(true);
        if (m_neutral_object_blocks) {
            gcode += this->give_back_object_block_retraction();
            gcode += this->retract_at_object_block_end();
            // What the block gives back is what it has to end retracted by: after a tool change, with its extra length.
            m_object_block_start_extra     = m_extruder != nullptr ? m_extruder->toolchange_restart_extra() : 0.;
            m_object_block_start_retracted = m_extruder != nullptr ? m_extruder->retracted() + m_object_block_start_extra : 0.;
            m_object_block_start_z         = this->physical_z();
        }
        gcode += m_gcode_label_objects_start;
        m_gcode_label_objects_start = "";
    }
}

void GCodeWriter::add_object_end_labels(std::string& gcode)
{
    if (!m_gcode_label_objects_end.empty()) {
        // The object's block goes on after a tool change inside it (join_next_object_block()).
        const bool joined     = m_object_block_joined && !m_gcode_label_objects_start.empty();
        m_object_block_joined = false;
        if (joined) {
            m_gcode_label_objects_end   = "";
            m_gcode_label_objects_start = "";
            return;
        }
        // Neutral blocks: see the header.
        double retract_after = 0., retract_after_restart_extra = 0.;
        bool   retract_after_toolchange = false;
        if (m_neutral_object_blocks) {
            m_object_block_give_back = 0.;
            gcode += this->retract_at_object_block_end();
            if (m_extruder != nullptr && !this->config.use_firmware_retraction) {
                const double give_back = m_object_block_start_retracted - m_extruder->retracted();
                if (give_back > EPSILON) {
                    gcode += this->_retract(m_object_block_start_retracted, m_extruder->restart_extra(), "retract as at the start of the object");
                    m_object_block_give_back = give_back;
                } else if (m_object_blocks_both_ways && give_back < -EPSILON) {
                    retract_after               = m_extruder->retracted();
                    retract_after_restart_extra = m_extruder->restart_extra();
                    // A tool change's extra length still to be primed: the next travel must not replace it with its own.
                    retract_after_toolchange    = m_extruder->toolchange_restart_extra() != 0.;
                    gcode += this->unretract_to(m_object_block_start_retracted, "back to the retraction at the start of the object");
                }
            }
            if (std::abs(m_to_lift) < EPSILON && std::abs(this->physical_z() - m_object_block_start_z) > EPSILON)
                m_object_block_z_left = true;
        }
        gcode += m_gcode_label_objects_end;
        m_gcode_label_objects_end = "";

        // Orca: reset E so that e value remain correct after skipping the object
        // ref to: https://github.com/SoftFever/OrcaSlicer/pull/205/commits/7f1fe0bd544077626080aa1a9a0576aa735da1a4#r1083470162
        if (!this->config.use_relative_e_distances)
            gcode += reset_e(true);
        if (m_object_label_hook)
            gcode += m_object_label_hook(false);
        if (retract_after > 0.)
            gcode += this->_retract(retract_after, retract_after_restart_extra, "retract as the next object asks", retract_after_toolchange);
    }
}

std::string GCodeWriter::unretract_to(double length, const std::string &comment)
{
    if (m_extruder == nullptr || this->config.use_firmware_retraction || m_extruder->retracted() < length + EPSILON)
        return {};
    const double restart_extra = std::max(0., m_extruder->restart_extra());
    m_extruder->extrude(m_extruder->retracted() - length);
    m_extruder->set_retracted(length, restart_extra);
    GCodeG1Formatter w;
    w.emit_e(m_extruder->E());
    this->seed_formatter_guard(w);
    w.emit_f(m_extruder->deretract_speed() * 60.);
    w.emit_comment(GCodeWriter::full_gcode_comment, comment);
    return w.string();
}

std::string GCodeWriter::end_object_retraction()
{
    if (!m_object_blocks_both_ways || m_extruder == nullptr)
        return {};
    std::string gcode = this->unretract_to(std::max(m_extruder->retraction_length(), m_extruder->retract_length_toolchange()),
                                           "back to the filament's own retraction");
    if (!gcode.empty())
        m_object_block_give_back = 0.;
    return gcode;
}

// By object, at both ends of a neutral block: the retraction every block of the object starts and ends with.
std::string GCodeWriter::retract_at_object_block_end()
{
    if (m_extruder == nullptr || this->config.use_firmware_retraction || m_extruder->retracted() + EPSILON >= m_object_block_ends_retraction)
        return {};
    const double restart_extra = m_extruder->retracted() > 0. ? m_extruder->restart_extra() : m_extruder->retract_restart_extra();
    return this->_retract(m_object_block_ends_retraction, restart_extra, "retract at the end of the object's block");
}

// The filament a neutral block retracted beyond the travel's retraction, back before the next block starts.
std::string GCodeWriter::give_back_object_block_retraction()
{
    const double length      = m_object_block_give_back;
    m_object_block_give_back = 0.;
    if (length < EPSILON || m_extruder == nullptr || m_extruder->retracted() < length ||
        m_extruder->restart_extra() < 0.)
        return {}; // as it is: the un-retraction of the next extrusion takes it all back
    const double retracted     = m_extruder->retracted() - length;
    const double restart_extra = m_extruder->restart_extra();
    m_extruder->extrude(length);
    m_extruder->set_retracted(retracted, restart_extra);
    GCodeG1Formatter w;
    w.emit_e(m_extruder->E());
    this->seed_formatter_guard(w);
    w.emit_f(m_extruder->deretract_speed() * 60.);
    w.emit_comment(GCodeWriter::full_gcode_comment, "back to the travel's retraction");
    return w.string();
}

void GCodeWriter::add_object_change_labels(std::string& gcode)
{
    add_object_end_labels(gcode);
    add_object_start_labels(gcode);
}

void GCodeFormatter::emit_axis(const char axis, const double v_in, size_t digits) {
    assert(digits <= 9);
    double v = v_in;
    if (axis == 'F' && (! std::isfinite(v) || v <= 0.)) {
        // Release-active defense in depth: never let a non-finite or non-positive feedrate reach
        // the printer. A bad F word (0, negative, NaN) does not raise an error on Bambu printers -
        // it wedges the motion planner indefinitely. This is the single choke point for F words,
        // so paths that bypass set_speed (travel_to_xy/xyz/z, spiral-lift arcs, retract/unretract,
        // PressureEqualizer) are covered here.
        //
        // The substitute is whatever the formatter's owner seeded via set_fallback_feedrate()
        // (GCodeWriter::set_speed seeds it with the outer-wall-speed ladder), else the last-resort
        // constant. Formerly this read and wrote a mutable static shared by every formatter
        // instance; that has been removed - see set_fallback_feedrate() in the header.
        v = (std::isfinite(m_fallback_feedrate) && m_fallback_feedrate > 0.) ? m_fallback_feedrate
                                                                            : GUARD_LAST_RESORT_FEEDRATE;
    }
    static constexpr const std::array<int, 10> pow_10{1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000};
    *ptr_err.ptr++ = ' '; *ptr_err.ptr++ = axis;

    char *base_ptr = this->ptr_err.ptr;
    auto  v_int    = int64_t(std::round(v * pow_10[digits]));
    // Older stdlib on macOS doesn't support std::from_chars at all, so it is used boost::spirit::karma::generate instead of it.
    // That is a little bit slower than std::to_chars but not much.
#ifdef __APPLE__
    boost::spirit::karma::generate(this->ptr_err.ptr, boost::spirit::karma::int_generator<int64_t>(), v_int);
#else
    // this->buf_end minus 1 because we need space for adding the extra decimal point.
    this->ptr_err = std::to_chars(this->ptr_err.ptr, this->buf_end - 1, v_int);
#endif
    size_t writen_digits = (this->ptr_err.ptr - base_ptr) - (v_int < 0 ? 1 : 0);
    if (writen_digits < digits) {
        // Number is smaller than 10^digits, so that we will pad it with zeros.
        size_t remaining_digits = digits - writen_digits;
        // Move all newly inserted chars by remaining_digits to allocate space for padding with zeros.
        for (char *from_ptr = this->ptr_err.ptr - 1, *to_ptr = from_ptr + remaining_digits; from_ptr >= this->ptr_err.ptr - writen_digits; --to_ptr, --from_ptr)
            *to_ptr = *from_ptr;

        memset(this->ptr_err.ptr - writen_digits, '0', remaining_digits);
        this->ptr_err.ptr += remaining_digits;
    }

    // Move all newly inserted chars by one to allocate space for a decimal point.
    for (char *to_ptr = this->ptr_err.ptr, *from_ptr = to_ptr - 1; from_ptr >= this->ptr_err.ptr - digits; --to_ptr, --from_ptr)
        *to_ptr = *from_ptr;

    *(this->ptr_err.ptr - digits) = '.';
    for (size_t i = 0; i < digits; ++i) {
        if (*this->ptr_err.ptr != '0')
            break;
        this->ptr_err.ptr--;
    }
    if (*this->ptr_err.ptr == '.')
        this->ptr_err.ptr--;
    if ((this->ptr_err.ptr + 1) == base_ptr || *this->ptr_err.ptr == '-')
        *(++this->ptr_err.ptr) = '0';
    this->ptr_err.ptr++;

#if 0 // #ifndef NDEBUG
    {
        // Verify that the optimized formatter produces the same result as the standard sprintf().
        double v1 = atof(std::string(base_ptr, this->ptr_err.ptr).c_str());
        char buf[2048];
        sprintf(buf, "%.*lf", int(digits), v);
        double v2 = atof(buf);
        // Numbers may differ when rounding at exactly or very close to 0.5 due to numerical issues when scaling the double to an integer.
        // Thus the complex assert.
//        assert(v1 == v2);
        assert(std::abs(v1 - v) * pow_10[digits] < 0.50001);
        assert(std::abs(v2 - v) * pow_10[digits] < 0.50001);
    }
#endif // NDEBUG
}

} // namespace Slic3r
