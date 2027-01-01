#include "calib.hpp"
#include "BoundingBox.hpp"
#include "ClipperUtils.hpp"
#include "Config.hpp"
#include "Extruder.hpp"
#include "Emboss.hpp"
#include "ExPolygon.hpp"
#include "Flow.hpp"
#include "LocalesUtils.hpp"
#include "Model.hpp"
#include "Polygon.hpp"
#include "TextConfiguration.hpp"
#include "TriangleMesh.hpp"
#include "Utils.hpp"
#include "libslic3r.h"
#include <algorithm>
#include <cmath>
#include <boost/log/trivial.hpp>
#include "I18N.hpp"
#include "format.hpp"
#include <cstdio>
#include <iomanip>
#include <sstream>

namespace Slic3r {

float calib_stepped_layer_value(int layer_index, unsigned int layer_count, float start_value, float end_value, float step)
{
    if (layer_index <= 1 || layer_count < 2)
        return start_value;
    const float ratio = std::min(1.f, float(layer_index) / (float(layer_count) - 1.f));
    if (step > 0.f) {
        // Discrete equal-width bands. The band is clamped to the last one so the value can't overshoot the range:
        // at the top layer ratio * n_bands == n_bands, which would otherwise index one band past the end.
        const int n_bands = int(std::lround(std::abs(end_value - start_value) / step)) + 1;
        const int band    = std::min(n_bands - 1, static_cast<int>(ratio * n_bands));
        return start_value + (end_value >= start_value ? 1.f : -1.f) * band * step;
    }
    return start_value + ratio * (end_value - start_value);
}

double calib_vfa_speed_limit(double max_volumetric_speed, double line_width, double layer_height, double nozzle_diameter)
{
    const double mm3_per_mm = Flow(float(line_width), float(layer_height), float(nozzle_diameter)).mm3_per_mm();
    return mm3_per_mm > 0.0 ? max_volumetric_speed / mm3_per_mm : 1e9;
}

CalibVfaPlan calib_vfa_plan(double start, double end, double step, double default_layer_height, std::vector<double> candidates,
                            double machine_min_layer_height, double machine_max_layer_height, double max_volumetric_speed,
                            double line_width, double nozzle_diameter)
{
    CalibVfaPlan plan;
    plan.layer_height = default_layer_height;
    plan.end_speed    = end;
    auto limit = [&](double lh) { return calib_vfa_speed_limit(max_volumetric_speed, line_width, lh, nozzle_diameter); };
    if (max_volumetric_speed <= 0.0 || nozzle_diameter <= 0.0 || end <= limit(default_layer_height))
        return plan;

    // Candidate layer heights within the machine's layer-height limits (when set), sorted and unique.
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](double lh) {
                         return lh <= 0.0 || (machine_min_layer_height > 0.0 && lh < machine_min_layer_height - 1e-6) ||
                                (machine_max_layer_height > 0.0 && lh > machine_max_layer_height + 1e-6);
                     }),
                     candidates.end());
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end(), [](double a, double b) { return std::abs(a - b) < 1e-6; }),
                     candidates.end());
    if (candidates.empty()) {
        plan.result = CalibVfaPlan::Result::NoCandidates;
        return plan;
    }

    // Largest candidate <= the default layer height that still reaches the end speed (smallest change).
    for (auto it = candidates.rbegin(); it != candidates.rend(); ++it) {
        if (*it > default_layer_height + 1e-6)
            continue; // never increase the layer height above the default
        if (limit(*it) >= end) {
            plan.result       = CalibVfaPlan::Result::LayerHeightReduced;
            plan.layer_height = *it;
            return plan;
        }
    }

    // Even the smallest layer height is too thick: lower the end speed, snapped down to a step multiple.
    const double min_lh = candidates.front();
    double       new_end = step > 0.0 ? std::floor(limit(min_lh) / step) * step : limit(min_lh);
    if (new_end < start + step)
        new_end = start + step;
    plan.result       = CalibVfaPlan::Result::EndSpeedLowered;
    plan.layer_height = min_lh;
    plan.end_speed    = new_end;
    return plan;
}

bool calib_pa_batch_values_plausible(const std::vector<double> &accelerations, const std::vector<double> &speeds)
{
    if (accelerations.empty() || speeds.empty())
        return true;
    const double min_accel = *std::min_element(accelerations.begin(), accelerations.end());
    const double max_speed = *std::max_element(speeds.begin(), speeds.end());
    return min_accel > max_speed;
}

CalibMotionLimits calib_machine_motion_limits(const ConfigBase &printer_config, double fallback_speed, double fallback_acceleration)
{
    auto first = [&printer_config](const char *key) {
        const auto *opt = printer_config.option<ConfigOptionFloats>(key);
        return opt != nullptr && !opt->values.empty() ? opt->values.front() : 0.;
    };
    const double speed_x = first("machine_max_speed_x");
    const double speed_y = first("machine_max_speed_y");
    const double accel   = first("machine_max_acceleration_extruding");
    CalibMotionLimits limits;
    limits.speed        = speed_x > 0. && speed_y > 0. ? std::min(speed_x, speed_y) : fallback_speed;
    limits.acceleration = accel > 0. ? accel : fallback_acceleration;
    return limits;
}

// Calculate the optimal Pressure Advance speed
float CalibPressureAdvance::find_optimal_PA_speed(const DynamicPrintConfig &config, double line_width, double layer_height, int filament_idx)
{
    const double general_suggested_min_speed   = 100.0;
    // Read defensively: CLI callers may hand us a config that lacks optional keys, so fall back to
    // the option's default (and to 0 when there is none) instead of dereferencing a null option.
    auto vector_option = [&config](const char *key) -> const ConfigOptionFloats * {
        if (const auto *o = config.option<ConfigOptionFloats>(key))
            return o;
        const ConfigOptionDef *d = config.def() ? config.def()->get(key) : nullptr;
        return d ? dynamic_cast<const ConfigOptionFloats *>(d->default_value.get()) : nullptr;
    };
    const unsigned int filament_id = filament_idx < 0 ? 0u : unsigned(filament_idx);
    const auto  *max_volumetric_speed_opt = vector_option("filament_max_volumetric_speed");
    double       filament_max_volumetric_speed = (max_volumetric_speed_opt && !max_volumetric_speed_opt->values.empty()) ?
        get_value_at(config, *max_volumetric_speed_opt, ConfigFlowDomain::Filament, filament_id) : 0.;
    const auto  *nozzle_diameter_opt = vector_option("nozzle_diameter");
    const float  nozzle_diameter               = (nozzle_diameter_opt && !nozzle_diameter_opt->values.empty()) ? float(nozzle_diameter_opt->get_at(0)) : 0.f;
    if (line_width <= 0.) line_width = Flow::auto_extrusion_width(frPerimeter, nozzle_diameter);
    Flow         pattern_line = Flow(line_width, layer_height, nozzle_diameter);
    const auto  *outer_wall_speed_opt = vector_option("outer_wall_speed");
    const double outer_wall_speed = (outer_wall_speed_opt && !outer_wall_speed_opt->values.empty()) ?
        get_value_at(config, *outer_wall_speed_opt, ConfigFlowDomain::Process, filament_idx >= 0 ? filament_idx : 0) : 0.;
    auto         pa_speed     = std::max(general_suggested_min_speed, outer_wall_speed);
    if (filament_max_volumetric_speed > 0.) // 0 = no limit
        pa_speed = std::min(pa_speed, filament_max_volumetric_speed / pattern_line.mm3_per_mm());
    // Edge: nor faster than the filament is ever printed.
    if (const double max_print_speed = ResolvedFilamentFlow::uncached_max_print_speed(config, filament_id); max_print_speed > 0.)
        pa_speed = std::min(pa_speed, max_print_speed);
    if (const AdaptiveFlowTable table = ResolvedFilamentFlow::uncached_adaptive_table(config, filament_id); !table.empty())
        pa_speed = std::min(pa_speed, table.max_flow_at(layer_height) / pattern_line.mm3_per_mm());

    return std::floor(pa_speed);
}

std::string CalibPressureAdvance::move_to(Vec2d pt, GCodeWriter &writer, std::string comment, double z, double layer_height)
{
    std::stringstream gcode;

    gcode << writer.retract(); // retract before z move or move
    if(z > EPSILON && layer_height >= 0){
        gcode << writer.travel_to_z(z, "z-hop"); // Perform z hop
        gcode << writer.travel_to_xy(pt, comment); // Travel with z move
        gcode << writer.travel_to_z(layer_height, "undo z-hop"); // Undo z hop
    }else {
        gcode << writer.travel_to_xy(pt, comment);
    }
    gcode << writer.unretract(); // unretract after z move is complete

    m_last_pos = Vec3d(pt.x(), pt.y(), 0);

    return gcode.str();
}

double CalibPressureAdvance::e_per_mm(
    double line_width, double layer_height, float nozzle_diameter, float filament_diameter, float print_flow_ratio) const
{
    const Flow   line_flow     = Flow(line_width, layer_height, nozzle_diameter);
    const double filament_area = M_PI * std::pow(filament_diameter / 2, 2);

    return line_flow.mm3_per_mm() * print_flow_ratio / filament_area ;
}

std::string CalibPressureAdvance::convert_number_to_string(double num, unsigned int precision) const
{
    std::ostringstream stream;

    if (precision) {
        /* if number is > 1000 then there are no way we'll fit fractional part into 5 glyphs, so
         * in this case we keep full precision.
         * Otherwise we reduce precision by 1 to accomodate decimal separator */
        stream << std::setprecision(num >= 1000 ? precision : precision - 1);
    }

    stream << num;

    return stream.str();
}

std::string CalibPressureAdvance::draw_digit(
    double startx, double starty, char c, CalibPressureAdvance::DrawDigitMode mode, double line_width, double e_per_mm, GCodeWriter &writer)
{
    const double len = m_digit_segment_len;
    const double gap = line_width / 2.0;

    const auto dE     = e_per_mm * len;
    const auto two_dE = dE * 2;

    Vec2d p0, p1, p2, p3, p4, p5;
    Vec2d p0_5, p4_5;
    Vec2d gap_p0_toward_p3, gap_p2_toward_p3;
    Vec2d dot_direction;

    if (mode == CalibPressureAdvance::DrawDigitMode::Bottom_To_Top) {
        //  1-------2-------5
        //  |       |       |
        //  |       |       |
        //  0-------3-------4
        p0   = Vec2d(startx, starty);
        p0_5 = Vec2d(startx, starty + len / 2);
        p1   = Vec2d(startx, starty + len);
        p2   = Vec2d(startx + len, starty + len);
        p3   = Vec2d(startx + len, starty);
        p4   = Vec2d(startx + len * 2, starty);
        p4_5 = Vec2d(startx + len * 2, starty + len / 2);
        p5   = Vec2d(startx + len * 2, starty + len);

        gap_p0_toward_p3 = p0 + Vec2d(gap, 0);
        gap_p2_toward_p3 = p2 + Vec2d(0, gap);

        dot_direction = Vec2d(-len / 2, 0);
    } else {
        //  0-------1
        //  |       |
        //  3-------2
        //  |       |
        //  4-------5
        p0   = Vec2d(startx, starty);
        p0_5 = Vec2d(startx + len / 2, starty);
        p1   = Vec2d(startx + len, starty);
        p2   = Vec2d(startx + len, starty - len);
        p3   = Vec2d(startx, starty - len);
        p4   = Vec2d(startx, starty - len * 2);
        p4_5 = Vec2d(startx + len / 2, starty - len * 2);
        p5   = Vec2d(startx + len, starty - len * 2);

        gap_p0_toward_p3 = p0 - Vec2d(0, gap);
        gap_p2_toward_p3 = p2 - Vec2d(gap, 0);

        dot_direction = Vec2d(0, len / 2);
    }

    std::stringstream gcode;

    switch (c) {
    case '0':
        gcode << move_to(p0, writer, "Glyph: 0");
        gcode << writer.extrude_to_xy(p1, dE);
        gcode << writer.extrude_to_xy(p5, two_dE);
        gcode << writer.extrude_to_xy(p4, dE);
        gcode << writer.extrude_to_xy(gap_p0_toward_p3, two_dE);
        break;
    case '1':
        gcode << move_to(p0_5, writer, "Glyph: 1");
        gcode << writer.extrude_to_xy(p4_5, two_dE);
        break;
    case '2':
        gcode << move_to(p0, writer, "Glyph: 2");
        gcode << writer.extrude_to_xy(p1, dE);
        gcode << writer.extrude_to_xy(p2, dE);
        gcode << writer.extrude_to_xy(p3, dE);
        gcode << writer.extrude_to_xy(p4, dE);
        gcode << writer.extrude_to_xy(p5, dE);
        break;
    case '3':
        gcode << move_to(p0, writer, "Glyph: 3");
        gcode << writer.extrude_to_xy(p1, dE);
        gcode << writer.extrude_to_xy(p5, two_dE);
        gcode << writer.extrude_to_xy(p4, dE);
        gcode << move_to(gap_p2_toward_p3, writer);
        gcode << writer.extrude_to_xy(p3, dE);
        break;
    case '4':
        gcode << move_to(p0, writer, "Glyph: 4");
        gcode << writer.extrude_to_xy(p3, dE);
        gcode << writer.extrude_to_xy(p2, dE);
        gcode << move_to(p1, writer);
        gcode << writer.extrude_to_xy(p5, two_dE);
        break;
    case '5':
        gcode << move_to(p1, writer, "Glyph: 5");
        gcode << writer.extrude_to_xy(p0, dE);
        gcode << writer.extrude_to_xy(p3, dE);
        gcode << writer.extrude_to_xy(p2, dE);
        gcode << writer.extrude_to_xy(p5, dE);
        gcode << writer.extrude_to_xy(p4, dE);
        break;
    case '6':
        gcode << move_to(p1, writer, "Glyph: 6");
        gcode << writer.extrude_to_xy(p0, dE);
        gcode << writer.extrude_to_xy(p4, two_dE);
        gcode << writer.extrude_to_xy(p5, dE);
        gcode << writer.extrude_to_xy(p2, dE);
        gcode << writer.extrude_to_xy(p3, dE);
        break;
    case '7':
        gcode << move_to(p0, writer, "Glyph: 7");
        gcode << writer.extrude_to_xy(p1, dE);
        gcode << writer.extrude_to_xy(p5, two_dE);
        break;
    case '8':
        gcode << move_to(p2, writer, "Glyph: 8");
        gcode << writer.extrude_to_xy(p3, dE);
        gcode << writer.extrude_to_xy(p4, dE);
        gcode << writer.extrude_to_xy(p5, dE);
        gcode << writer.extrude_to_xy(p1, two_dE);
        gcode << writer.extrude_to_xy(p0, dE);
        gcode << writer.extrude_to_xy(p3, dE);
        break;
    case '9':
        gcode << move_to(p5, writer, "Glyph: 9");
        gcode << writer.extrude_to_xy(p1, two_dE);
        gcode << writer.extrude_to_xy(p0, dE);
        gcode << writer.extrude_to_xy(p3, dE);
        gcode << writer.extrude_to_xy(p2, dE);
        break;
    case '.':
        gcode << move_to(p4_5, writer, "Glyph: .");
        gcode << writer.extrude_to_xy(p4_5 + dot_direction, dE);
        break;
    default: break;
    }

    return gcode.str();
}

std::string CalibPressureAdvance::draw_number(double                              startx,
                                              double                              starty,
                                              double                              value,
                                              CalibPressureAdvance::DrawDigitMode mode,
                                              double                              line_width,
                                              double                              e_per_mm,
                                              double                              speed,
                                              GCodeWriter                        &writer)
{
    auto              sNumber = convert_number_to_string(value, m_number_len);
    std::stringstream gcode;
    gcode << writer.set_speed(speed);

    for (std::string::size_type i = 0; i < sNumber.length(); ++i) {
        if (i >= m_number_len) {
            break;
        }
        switch (mode) {
        case DrawDigitMode::Bottom_To_Top:
            gcode << draw_digit(startx, starty + i * number_spacing(), sNumber[i], mode, line_width, e_per_mm, writer);
            break;
        default: gcode << draw_digit(startx + i * number_spacing(), starty, sNumber[i], mode, line_width, e_per_mm, writer);
        }
    }

    return gcode.str();
}


double CalibPressureAdvance::get_distance(Vec2d from, Vec2d to) const
{
    return std::hypot((to.x() - from.x()), (to.y() - from.y()));
}

std::string CalibPressureAdvance::draw_line(
    GCodeWriter &writer, Vec2d to_pt, double line_width, double layer_height, double speed, const std::string &comment, double e_per_mm)
{
    if (e_per_mm <= 0.)
        e_per_mm = CalibPressureAdvance::e_per_mm(line_width, layer_height,
                                                  m_config.option<ConfigOptionFloats>("nozzle_diameter")->get_at(0),
                                                  m_config.option<ConfigOptionFloats>("filament_diameter")->get_at(0),
                                                  filament_flow_ratio_at(m_config));

    const double length = get_distance(Vec2d(m_last_pos.x(), m_last_pos.y()), to_pt);
    auto         dE     = e_per_mm * length;

    std::stringstream gcode;

    gcode << writer.set_speed(speed);
    gcode << writer.extrude_to_xy(to_pt, dE, comment);

    m_last_pos = Vec3d(to_pt.x(), to_pt.y(), 0);

    return gcode.str();
}

std::string CalibPressureAdvance::draw_box(GCodeWriter &writer, double min_x, double min_y, double size_x, double size_y, DrawBoxOptArgs opt_args)
{
    std::stringstream gcode;

    double       x     = min_x;
    double       y     = min_y;
    const double max_x = min_x + size_x;
    const double max_y = min_y + size_y;

    const double spacing = opt_args.line_width - opt_args.height * (1 - M_PI / 4);

    // if number of perims exceeds size of box, reduce it to max
    const int max_perimeters = std::min(
        // this is the equivalent of number of perims for concentric fill
        std::floor(size_x * std::sin(to_radians(45))) / (spacing / std::sin(to_radians(45))),
        std::floor(size_y * std::sin(to_radians(45))) / (spacing / std::sin(to_radians(45))));

    opt_args.num_perimeters = std::min(opt_args.num_perimeters, max_perimeters);

    gcode << move_to(Vec2d(min_x, min_y), writer, "Move to box start");

    // DrawLineOptArgs line_opt_args(*this);
    auto line_arg_height     = opt_args.height;
    auto line_arg_line_width = opt_args.line_width;
    auto line_arg_speed      = opt_args.speed;
    std::string comment = "";

    for (int i = 0; i < opt_args.num_perimeters; ++i) {
        if (i != 0) { // after first perimeter, step inwards to start next perimeter
            x += spacing;
            y += spacing;
            gcode << move_to(Vec2d(x, y), writer, "Step inwards to print next perimeter");
        }

        y += size_y - i * spacing * 2;
        comment = "Draw perimeter (up)";
        gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);

        x += size_x - i * spacing * 2;
        comment = "Draw perimeter (right)";
        gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);

        y -= size_y - i * spacing * 2;
        comment = "Draw perimeter (down)";
        gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);

        x -= size_x - i * spacing * 2;
        comment = "Draw perimeter (left)";
        gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
    }

    if (!opt_args.is_filled) {
        return gcode.str();
    }

    // create box infill
    const double spacing_45 = spacing / std::sin(to_radians(45));

    const double bound_modifier = (spacing * (opt_args.num_perimeters - 1)) + (opt_args.line_width * (1 - m_encroachment));
    const double x_min_bound    = min_x + bound_modifier;
    const double x_max_bound    = max_x - bound_modifier;
    const double y_min_bound    = min_y + bound_modifier;
    const double y_max_bound    = max_y - bound_modifier;
    const int    x_count        = std::floor((x_max_bound - x_min_bound) / spacing_45);
    const int    y_count        = std::floor((y_max_bound - y_min_bound) / spacing_45);

    double x_remainder = std::fmod((x_max_bound - x_min_bound), spacing_45);
    double y_remainder = std::fmod((y_max_bound - y_min_bound), spacing_45);

    x = x_min_bound;
    y = y_min_bound;

    gcode << move_to(Vec2d(x, y), writer, "Move to fill start");

    for (int i = 0; i < x_count + y_count + (x_remainder + y_remainder >= spacing_45 ? 1 : 0);
         ++i) { // this isn't the most robust way, but less expensive than finding line intersections
        if (i < std::min(x_count, y_count)) {
            if (i % 2 == 0) {
                x += spacing_45;
                y = y_min_bound;
                gcode << move_to(Vec2d(x, y), writer, "Fill: Step right");

                y += x - x_min_bound;
                x                     = x_min_bound;
                comment = "Fill: Print up/left";
                gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
            } else {
                y += spacing_45;
                x = x_min_bound;
                gcode << move_to(Vec2d(x, y), writer, "Fill: Step up");

                x += y - y_min_bound;
                y                     = y_min_bound;
                comment = "Fill: Print down/right";
                gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
            }
        } else if (i < std::max(x_count, y_count)) {
            if (x_count > y_count) {
                // box is wider than tall
                if (i % 2 == 0) {
                    x += spacing_45;
                    y = y_min_bound;
                    gcode << move_to(Vec2d(x, y), writer, "Fill: Step right");

                    x -= y_max_bound - y_min_bound;
                    y                     = y_max_bound;
                    comment = "Fill: Print up/left";
                    gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
                } else {
                    if (i == y_count) {
                        x += spacing_45 - y_remainder;
                        y_remainder = 0;
                    } else {
                        x += spacing_45;
                    }
                    y = y_max_bound;
                    gcode << move_to(Vec2d(x, y), writer, "Fill: Step right");

                    x += y_max_bound - y_min_bound;
                    y                     = y_min_bound;
                    comment = "Fill: Print down/right";
                    gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
                }
            } else {
                // box is taller than wide
                if (i % 2 == 0) {
                    x = x_max_bound;
                    if (i == x_count) {
                        y += spacing_45 - x_remainder;
                        x_remainder = 0;
                    } else {
                        y += spacing_45;
                    }
                    gcode << move_to(Vec2d(x, y), writer, "Fill: Step up");

                    x = x_min_bound;
                    y += x_max_bound - x_min_bound;
                    comment = "Fill: Print up/left";
                    gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
                } else {
                    x = x_min_bound;
                    y += spacing_45;
                    gcode << move_to(Vec2d(x, y), writer, "Fill: Step up");

                    x = x_max_bound;
                    y -= x_max_bound - x_min_bound;
                    comment = "Fill: Print down/right";
                    gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
                }
            }
        } else {
            if (i % 2 == 0) {
                x = x_max_bound;
                if (i == x_count) {
                    y += spacing_45 - x_remainder;
                } else {
                    y += spacing_45;
                }
                gcode << move_to(Vec2d(x, y), writer, "Fill: Step up");

                x -= y_max_bound - y;
                y                     = y_max_bound;
                comment = "Fill: Print up/left";
                gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
            } else {
                if (i == y_count) {
                    x += spacing_45 - y_remainder;
                } else {
                    x += spacing_45;
                }
                y = y_max_bound;
                gcode << move_to(Vec2d(x, y), writer, "Fill: Step right");

                y -= x_max_bound - x;
                x                     = x_max_bound;
                comment = "Fill: Print down/right";
                gcode << draw_line(writer, Vec2d(x, y), line_arg_line_width, line_arg_height, line_arg_speed, comment, opt_args.e_per_mm);
            }
        }
    }

    return gcode.str();
}
CalibPressureAdvanceLine::CalibPressureAdvanceLine(GCode* gcodegen)
    : CalibPressureAdvance(gcodegen->config()), mp_gcodegen(gcodegen), m_nozzle_diameter(gcodegen->config().nozzle_diameter.get_at(0))
{
    m_line_width        = m_nozzle_diameter < 0.51 ? m_nozzle_diameter * 1.5 : m_nozzle_diameter * 1.05;
    m_height_layer      = gcodegen->config().initial_layer_print_height;
    m_number_line_width = m_thin_line_width = m_nozzle_diameter;
};

std::string CalibPressureAdvanceLine::generate_test(double start_pa /*= 0*/, double step_pa /*= 0.002*/, int count /*= 10*/)
{
    BoundingBoxf bed_ext = get_extents(mp_gcodegen->config().printable_area.values);
    if (is_delta()) {
        CalibPressureAdvanceLine::delta_scale_bed_ext(bed_ext);
    }

    auto        bed_sizes = mp_gcodegen->config().printable_area.values;
    const auto  w         = bed_ext.size().x();
    const auto  h         = bed_ext.size().y();
    count                 = std::min(count, int((h - 10) / m_space_y));

    m_length_long = 40 + std::min(w - 120.0, 0.0);

    auto startx = bed_ext.min.x() + (w - m_length_short * 2 - m_length_long - 20) / 2;
    auto starty = bed_ext.min.y() + (h - count * m_space_y) / 2;

    return print_pa_lines(startx, starty, start_pa, step_pa, count);
}

// Orca #14440: the X extent of the PA line pattern on the given bed (Y spans the bed), for the bed mesh area.
BoundingBoxf CalibPressureAdvanceLine::print_extents(const BoundingBoxf &bed_ext) const
{
    BoundingBoxf adjusted_bed = bed_ext;
    if (is_delta()) {
        CalibPressureAdvanceLine::delta_scale_bed_ext(adjusted_bed);
    }

    const double bed_width      = adjusted_bed.size().x();
    // m_length_long adjusts for narrow beds, exactly as in generate_test()
    const double line_long      = 40.0 + std::min(bed_width - 120.0, 0.0);
    const double total_line_len = m_length_short * 2 + line_long;
    const double start_x        = adjusted_bed.min.x() + (bed_width - 2 * m_length_short - line_long - 20.0) / 2.0;
    const double box_width      = m_draw_numbers ? (number_spacing() * 8) : 0.0;

    BoundingBoxf extent;
    extent.min.x() = start_x;
    extent.max.x() = start_x + total_line_len + m_line_width + box_width;
    // Y bounds are the full bed (the caller insets them by 25 mm)
    extent.min.y() = adjusted_bed.min.y();
    extent.max.y() = adjusted_bed.max.y();
    extent.defined = true;
    return extent;
}

bool CalibPressureAdvanceLine::is_delta() const { return mp_gcodegen->config().printable_area.values.size() > 4; }

std::string CalibPressureAdvanceLine::print_pa_lines(double start_x, double start_y, double start_pa, double step_pa, int num)
{
    auto       &writer = mp_gcodegen->writer();
    const auto &config = mp_gcodegen->config();

    const auto z_offset          = config.z_offset;

    // Orca #16882: extrude like a regular print with the selected filament: its diameter and flow ratio,
    // times the print flow ratio.
    const Extruder *filament      = writer.extruder();
    if (filament == nullptr)
        filament = &writer.extruders().front(); // nothing selected yet: the first filament, as before
    const auto      line_e_per_mm = [&](double line_width) {
        return filament->e_per_mm(Flow(line_width, m_height_layer, m_nozzle_diameter).mm3_per_mm() * config.print_flow_ratio);
    };
    const double e_per_mm        = line_e_per_mm(m_line_width);
    const double thin_e_per_mm   = line_e_per_mm(m_thin_line_width);
    const double number_e_per_mm = line_e_per_mm(m_number_line_width);

    const double      fast = CalibPressureAdvance::speed_adjust(m_fast_speed);
    const double      slow = CalibPressureAdvance::speed_adjust(m_slow_speed);
    std::stringstream gcode;
    gcode << mp_gcodegen->writer().travel_to_z(m_height_layer + z_offset);
    gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height) << (m_height_layer + z_offset) << "\n";
    double y_pos = start_y;

    // Purge/first perimeter - acts as an anchor to the rest of the model
    gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Custom\n";
    gcode << writer.set_pressure_advance(0.0);
    auto prime_x = start_x;
    gcode << move_to(Vec2d(prime_x, y_pos + (num) * m_space_y), writer);
    gcode << writer.set_speed(slow);
    gcode << writer.extrude_to_xy(Vec2d(prime_x, y_pos), e_per_mm * m_space_y * num * 1.2);

    for (int i = 0; i < num; ++i) {
        gcode << writer.set_pressure_advance(start_pa + i * step_pa);
        gcode << move_to(Vec2d(start_x, y_pos + i * m_space_y), writer);
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Custom\n";
        gcode << writer.set_speed(slow);
        gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short, y_pos + i * m_space_y), e_per_mm * m_length_short);
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Outer wall\n";
        gcode << writer.set_speed(fast);
        gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short + m_length_long, y_pos + i * m_space_y), e_per_mm * m_length_long);
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Custom\n";
        gcode << writer.set_speed(slow);
        gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short + m_length_long + m_length_short, y_pos + i * m_space_y),
                                      e_per_mm * m_length_short);

        if (i == 0) {
            // Print extra anchor line
            gcode << writer.set_pressure_advance(0.0);
            gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short + m_length_long + m_length_short, y_pos + (num) * m_space_y), e_per_mm * m_space_y * num * 1.2);
        }
    }
    gcode << writer.set_pressure_advance(0.0);

    if (m_draw_numbers) {

        // Orca: skip drawing indicator lines
        // gcode << writer.set_speed(fast);
        // gcode << move_to(Vec2d(start_x + m_length_short, y_pos + (num - 1) * m_space_y + 2), writer);
        // gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short, y_pos + (num - 1) * m_space_y + 7), thin_e_per_mm * 7);
        // gcode << move_to(Vec2d(start_x + m_length_short + m_length_long, y_pos + (num - 1) * m_space_y + 7), writer);
        // gcode << writer.extrude_to_xy(Vec2d(start_x + m_length_short + m_length_long, y_pos + (num - 1) * m_space_y + 2), thin_e_per_mm * 7);

        const auto     box_start_x = start_x + m_length_short + m_length_long + m_length_short + m_line_width;
        DrawBoxOptArgs default_box_opt_args(2, m_height_layer, m_line_width, fast);
        // Draw box
        default_box_opt_args.is_filled = true;
        default_box_opt_args.e_per_mm  = e_per_mm; // same line width and height as the PA lines
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Bottom surface\n";
        gcode << draw_box(writer, box_start_x, start_y - m_space_y,
                          number_spacing() * 8, (num + 1) * m_space_y, default_box_opt_args);
        // The numbers print on the next layer: show them there in the G-code viewer too
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Layer_Change) << "\n";
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Height) << (m_height_layer * 2 + z_offset) << "\n";
        gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Top surface\n";
        gcode << writer.travel_to_z(m_height_layer*2 + z_offset);
        for (int i = 0; i < num; i += 2) {
            gcode << draw_number(box_start_x + 3 + m_line_width, y_pos + i * m_space_y + m_space_y / 2, start_pa + i * step_pa, m_draw_digit_mode,
                                 m_number_line_width, number_e_per_mm, 3600, writer);
        }
    }
    return gcode.str();
}

void CalibPressureAdvanceLine::delta_modify_start(double &startx, double &starty, int count)
{
    startx = -startx;
    starty = -(count * m_space_y) / 2;
}

CalibPressureAdvancePattern::CalibPressureAdvancePattern(
    const Calib_Params &params, const DynamicPrintConfig &config, bool is_bbl_machine, const ModelObject &object, const Vec3d &origin)
    : m_params(params),CalibPressureAdvance(config)
{
    this->m_draw_digit_mode = DrawDigitMode::Bottom_To_Top;

    refresh_setup(config, is_bbl_machine, object, origin);
}

Vec3d CalibPressureAdvancePattern::handle_pos_offset() const
{
    return Vec3d{0 - print_size_x() / 2 + handle_xy_size() / 2 + handle_spacing(),
                 0 - max_numbering_height() / 2 - m_glyph_padding_vertical,
                 max_layer_z() / 2};
}

double CalibPressureAdvancePattern::flow_val() const
{
    double flow_mult = filament_flow_ratio_at(m_config);
    double nozzle_diameter = m_config.option<ConfigOptionFloats>("nozzle_diameter")->get_at(0);
    double line_width = m_config.get_abs_value("line_width", nozzle_diameter);
    if (line_width <= 0.) line_width = Flow::auto_extrusion_width(frPerimeter, nozzle_diameter);
    double layer_height = m_config.get_abs_value("layer_height");
    double speed = speed_perimeter();
    Flow pattern_line = Flow(line_width, layer_height, nozzle_diameter);

    return speed * pattern_line.mm3_per_mm() * flow_mult;
};

CustomGCode::Info CalibPressureAdvancePattern::generate_custom_gcodes(const DynamicPrintConfig &config,
                                                                      bool                      is_bbl_machine,
                                                                      const ModelObject        &object,
                                                                      const Vec3d              &origin)
{
    std::stringstream gcode;
    gcode << "; start pressure advance pattern for layer\n";

        refresh_setup(config, is_bbl_machine, object, origin);

    gcode << move_to(Vec2d(m_starting_point.x(), m_starting_point.y()), m_writer, "Move to start XY position");
    gcode << m_writer.travel_to_z(height_first_layer() + height_z_offset(), "Move to start Z position");
    gcode << m_writer.set_pressure_advance(m_params.start);

    const DrawBoxOptArgs default_box_opt_args(wall_count(), height_first_layer(), line_width_first_layer(),
                                              speed_adjust(speed_first_layer()));

    // create anchoring frame; the pattern uses the outer wall speed and width
    gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Outer wall\n";
    gcode << draw_box(m_writer, m_starting_point.x(), m_starting_point.y(), print_size_x(), frame_size_y(), default_box_opt_args);

    // create tab for numbers
    DrawBoxOptArgs draw_box_opt_args = default_box_opt_args;
    draw_box_opt_args.is_filled      = true;
    draw_box_opt_args.num_perimeters = wall_count();
    // the tab prints as a bottom surface, so the numbers on top of it show clearly
    gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Bottom surface\n";
    gcode << draw_box(m_writer, m_starting_point.x(), m_starting_point.y() + frame_size_y() + line_spacing_first_layer(),
                      print_size_x(),
                      max_numbering_height() + line_spacing_first_layer() + m_glyph_padding_vertical * 2, draw_box_opt_args);

    std::vector<CustomGCode::Item> gcode_items;
    const int                      num_patterns = get_num_patterns(); // "cache" for use in loops

    const double zhop_config_value = m_config.option<ConfigOptionFloats>("z_hop")->get_at(0);
    const auto accel = accel_perimeter();

    // Draw pressure advance pattern; it uses the outer wall speed, so label it as such
    gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Outer wall\n";
    for (int i = 0; i < m_num_layers; ++i) {
        const double layer_height = height_first_layer() + height_z_offset() + (i * height_layer());
        const double zhop_height = layer_height + zhop_config_value;

        if (i > 0) {
            gcode << "; end pressure advance pattern for layer\n";
            CustomGCode::Item item;
            item.print_z = height_first_layer() + (i - 1) * height_layer();
            item.type    = CustomGCode::Type::Custom;
            item.extra   = gcode.str();
            gcode_items.push_back(item);

            gcode = std::stringstream(); // reset for next layer contents
            gcode << "; start pressure advance pattern for layer\n";

            gcode << m_writer.travel_to_z(layer_height, "Move to layer height");
            gcode << m_writer.reset_e();
        }

        // line numbering
        if (i == 1) {
            m_number_len = max_numbering_length();

            gcode << m_writer.set_pressure_advance(m_params.start);

            double number_e_per_mm = e_per_mm(line_width(), height_layer(),
                                              m_config.option<ConfigOptionFloats>("nozzle_diameter")->get_at(0),
                                              m_config.option<ConfigOptionFloats>("filament_diameter")->get_at(0),
                                              filament_flow_ratio_at(m_config));

            // glyph on every other line
            gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Outer wall\n";
            for (int j = 0; j < num_patterns; j += 2) {
                gcode << draw_number(glyph_start_x(j), m_starting_point.y() + frame_size_y() + m_glyph_padding_vertical + line_width(),
                                     m_params.start + (j * m_params.step), m_draw_digit_mode, line_width(), number_e_per_mm,
                                     speed_first_layer(), m_writer);
            }

            // flow value
            int line_num = num_patterns + 2;
            gcode << draw_number(glyph_start_x(line_num), m_starting_point.y() + frame_size_y() + m_glyph_padding_vertical + line_width(),
                                 flow_val(), m_draw_digit_mode, line_width(), number_e_per_mm,
                                 speed_first_layer(), m_writer);

            // acceleration
            line_num = num_patterns + 4;
            gcode << draw_number(glyph_start_x(line_num), m_starting_point.y() + frame_size_y() + m_glyph_padding_vertical + line_width(),
                                 accel, m_draw_digit_mode, line_width(), number_e_per_mm,
                                 speed_first_layer(), m_writer);
        }


        double to_x        = m_starting_point.x() + pattern_shift();
        double to_y        = m_starting_point.y();
        double side_length = m_wall_side_length;

        // shrink first layer to fit inside frame
        if (i == 0) {
            double shrink = (line_spacing_first_layer() * (wall_count() - 1) + (line_width_first_layer() * (1 - m_encroachment))) /
                            std::sin(to_radians(m_corner_angle) / 2);
            side_length = m_wall_side_length - shrink;
            to_x += shrink * std::sin(to_radians(90) - to_radians(m_corner_angle) / 2);
            to_y += line_spacing_first_layer() * (wall_count() - 1) + (line_width_first_layer() * (1 - m_encroachment));
        } else {
            // The plater interleaves patterns by layer. Reissue the limit on each layer
            // even when both acceleration requests clamp to it.
            m_writer.invalidate_acceleration();

            // Briefly lower speed and acceleration so the writer reissues the pattern settings.
            // A target below 1 mm/s² truncates to zero, so the writer cannot restore it after a temporary override.
            if (accel >= 1.)
                gcode << m_writer.set_print_acceleration(std::max<int>(1, accel - 1));
            gcode << move_to(Vec2d(m_starting_point.x(), m_starting_point.y()), m_writer, "Move to starting point", zhop_height, layer_height);
            gcode << draw_line(m_writer, Vec2d(m_starting_point.x(), m_starting_point.y() + frame_size_y()), line_width(), height_layer(), speed_adjust(std::max<int>(1, speed_perimeter() - 1)), "Accel/flow trick line");
            gcode << m_writer.set_print_acceleration(accel);
        }

        double initial_x = to_x;
        double initial_y = to_y;

        gcode << move_to(Vec2d(to_x, to_y), m_writer, "Move to pattern start",zhop_height,layer_height);

        for (int j = 0; j < num_patterns; ++j) {
            // increment pressure advance
            gcode << m_writer.set_pressure_advance(m_params.start + (j * m_params.step));
            gcode << ";" << GCodeProcessor::reserved_tag(GCodeProcessor::ETags::Role) << "Outer wall\n";
            for (int k = 0; k < wall_count(); ++k) {
                to_x += std::cos(to_radians(m_corner_angle) / 2) * side_length;
                to_y += std::sin(to_radians(m_corner_angle) / 2) * side_length;

                auto draw_line_arg_height = i == 0 ? height_first_layer() : height_layer();
                auto draw_line_arg_line_width = line_width(); // don't use line_width_first_layer so results are consistent across all layers
                auto draw_line_arg_speed   = i == 0 ? speed_adjust(speed_first_layer()) : speed_adjust(speed_perimeter());
                auto draw_line_arg_comment = "Print pattern wall";
                gcode << draw_line(m_writer, Vec2d(to_x, to_y), draw_line_arg_line_width, draw_line_arg_height, draw_line_arg_speed, draw_line_arg_comment);

                to_x -= std::cos(to_radians(m_corner_angle) / 2) * side_length;
                to_y += std::sin(to_radians(m_corner_angle) / 2) * side_length;

                gcode << draw_line(m_writer, Vec2d(to_x, to_y), draw_line_arg_line_width, draw_line_arg_height, draw_line_arg_speed, draw_line_arg_comment);

                to_y = initial_y;
                if (k != wall_count() - 1) {
                    // perimeters not done yet. move to next perimeter
                    to_x += line_spacing_angle();
                    gcode << move_to(Vec2d(to_x, to_y), m_writer, "Move to start next pattern wall", zhop_height, layer_height); // Call move to command with XY as well as z hop and layer height to invoke and undo z lift
                } else if (j != num_patterns - 1) {
                    // patterns not done yet. move to next pattern
                    to_x += m_pattern_spacing + line_width();
                    gcode << move_to(Vec2d(to_x, to_y), m_writer, "Move to next pattern", zhop_height, layer_height); // Call move to command with XY as well as z hop and layer height to invoke and undo z lift
                } else if (i != m_num_layers - 1) {
                    // layers not done yet. move back to start
                    to_x = initial_x;
                    gcode << move_to(Vec2d(to_x, to_y), m_writer, "Move back to start position", zhop_height, layer_height); // Call move to command with XY as well as z hop and layer height to invoke and undo z lift
                    gcode << m_writer.reset_e(); // reset extruder before printing placeholder cube to avoid over extrusion
                } else {
                    // everything done
                }
            }
        }
    }

    gcode << m_writer.set_pressure_advance(m_params.start);
    gcode << "; end pressure advance pattern for layer\n";

    CustomGCode::Item item;
    item.print_z = max_layer_z();
    item.type    = CustomGCode::Type::Custom;
    item.extra   = gcode.str();
    gcode_items.push_back(item);

    CustomGCode::Info info;
    info.mode   = CustomGCode::Mode::SingleExtruder;
    info.gcodes = gcode_items;

    return info;
}

void CalibPressureAdvancePattern::set_start_offset(const Vec3d &offset)
{
    m_starting_point = offset;
    m_is_start_point_fixed = true;
}

Vec3d CalibPressureAdvancePattern::get_start_offset()
{
    return m_starting_point;
}

void CalibPressureAdvancePattern::refresh_setup(const DynamicPrintConfig &config,
                                                bool                      is_bbl_machine,
                                                const ModelObject         &object,
                                                const Vec3d              &origin)
{
    m_config = config;
    m_config.apply(object.config.get(), true);
    m_config.apply(object.volumes.front()->config.get(), true);

    _refresh_starting_point(object);
    _refresh_writer(is_bbl_machine, object, origin);
}

void CalibPressureAdvancePattern::_refresh_starting_point(const ModelObject &object)
{
    if (m_is_start_point_fixed)
        return;

    BoundingBoxf3 bbox = object.instance_bounding_box(*object.instances.front(), false);

    m_starting_point = Vec3d(bbox.min.x(), bbox.max.y(), 0);
    m_starting_point.x() -= m_handle_spacing;
    m_starting_point.y() -= std::sin(to_radians(m_corner_angle) / 2) * m_wall_side_length + (bbox.max.y() - bbox.min.y()) / 2;
}

void CalibPressureAdvancePattern::_refresh_writer(bool is_bbl_machine, const ModelObject &object, const Vec3d &origin)
{
    PrintConfig print_config;
    print_config.apply(m_config, true);

    m_writer.apply_print_config(print_config);
    m_writer.set_xy_offset(origin(0), origin(1));
    m_writer.set_is_bbl_machine(is_bbl_machine);

    const unsigned int extruder_id = object.volumes.front()->extruder_id();
    m_writer.set_extruders({extruder_id});
    m_writer.set_extruder(extruder_id);
}

double CalibPressureAdvancePattern::object_size_x() const
{
    return get_num_patterns() * ((wall_count() - 1) * line_spacing_angle()) +
           (get_num_patterns() - 1) * (m_pattern_spacing + line_width()) + std::cos(to_radians(m_corner_angle) / 2) * m_wall_side_length +
           line_spacing_first_layer() * wall_count();
}

double CalibPressureAdvancePattern::object_size_y() const
{
    return 2 * (std::sin(to_radians(m_corner_angle) / 2) * m_wall_side_length) + max_numbering_height() + m_glyph_padding_vertical * 2 +
           line_width_first_layer();
}

double CalibPressureAdvancePattern::glyph_start_x(int pattern_i) const
{
    // note that pattern_i is zero-based!
    // align glyph's start with first perimeter of specified pattern
    double x =
        // starting offset
        m_starting_point.x() + pattern_shift() +

        // width of pattern extrusions
        pattern_i * (wall_count() - 1) * line_spacing_angle() + // center to center distance of extrusions
        pattern_i * line_width() +                              // endcaps. center to end on either side = 1 line width

        // space between each pattern
        pattern_i * m_pattern_spacing;

    // align to middle of pattern walls
    x += wall_count() * line_spacing_angle() / 2;

    // shift so glyph is centered on pattern
    // m_digit_segment_len = half of X length of glyph
    x -= (glyph_length_x() / 2);

    return x;
}

double CalibPressureAdvancePattern::glyph_length_x() const
{
    // half of line_width sticks out on each side
    return line_width() + (2 * m_digit_segment_len);
}

double CalibPressureAdvancePattern::glyph_tab_max_x() const
{
    // only every other glyph is shown, starting with 1
    int num     = get_num_patterns();
    int max_num = (num % 2 == 0) ? num - 1 : num;

    // padding at end should be same as padding at start
    double padding = glyph_start_x(0) - m_starting_point.x();

    return glyph_start_x(max_num - 1) + // glyph_start_x is zero-based
           (glyph_length_x() - line_width() / 2) + padding;
}

size_t CalibPressureAdvancePattern::max_numbering_length() const
{
    std::string::size_type most_characters = 0;
    const int              num_patterns    = get_num_patterns();

    // note: only every other number is printed
    for (std::string::size_type i = 0; i < num_patterns; i += 2) {
        std::string sNumber = convert_number_to_string(m_params.start + (i * m_params.step));

        if (sNumber.length() > most_characters) {
            most_characters = sNumber.length();
        }
    }

    std::string sAccel = convert_number_to_string(accel_perimeter());
    most_characters = std::max(most_characters, sAccel.length());

    /* don't actually check flow value: we'll print as many fractional digits as fits */

    return std::min(most_characters, m_max_number_len);
}

double CalibPressureAdvancePattern::max_numbering_height() const
{
    std::string::size_type num_characters = max_numbering_length();
    return (num_characters * m_digit_segment_len) + ((num_characters - 1) * m_digit_gap_len);
}

double CalibPressureAdvancePattern::pattern_shift() const
{
    return (wall_count() - 1) * line_spacing_first_layer() + line_width_first_layer() + m_glyph_padding_horizontal;
}

// Text along +X with digits `height` high, shrunk to fit in `max_length`.
static ExPolygons ironing_flow_text(const std::string &text, double height, double max_length)
{
    static Emboss::FontFileWithCache font = []() {
        const std::string path = resources_dir() + "/fonts/HarmonyOS_Sans_SC_Bold.ttf";
        std::unique_ptr<Emboss::FontFile> file = Emboss::create_font_file(path.c_str());
        if (!file)
            BOOST_LOG_TRIVIAL(error) << "Ironing flow calibration: cannot load the font " << path;
        return file ? Emboss::FontFileWithCache(std::move(file)) : Emboss::FontFileWithCache();
    }();
    if (!font.has_value() || text.empty())
        return {};

    FontProp prop(4.f);
    prop.align = FontProp::Align(FontProp::HorizontalAlign::left, FontProp::VerticalAlign::center);
    auto shapes_mm = [&prop](const std::string &s) {
        ExPolygons shapes = Emboss::text2shapes(font, s.c_str(), prop).expolygons;
        for (ExPolygon &shape : shapes)
            shape.scale(Emboss::get_text_shape_scale(prop, *font.font_file) / SCALING_FACTOR);
        return shapes;
    };
    static const double digit_height = unscale<double>(get_extents(shapes_mm("0")).size().y());

    ExPolygons   shapes = shapes_mm(text);
    const double length = unscale<double>(get_extents(shapes).size().x()) / digit_height;
    const double factor = (length * height > max_length ? max_length / length : height) / digit_height;
    for (ExPolygon &shape : shapes)
        shape.scale(factor);
    return shapes;
}

static double ironing_flow_text_length(const ExPolygons &text) { return unscale<double>(get_extents(text).size().x()); }

// Text reading towards -Y, starting at top_y.
static ExPolygons ironing_flow_text_down(ExPolygons text, double center_x, double top_y)
{
    for (ExPolygon &shape : text)
        shape.rotate(-M_PI / 2.);
    const BoundingBox bb = get_extents(text);
    translate(text, Point::new_scale(center_x, top_y) - Point((bb.min.x() + bb.max.x()) / 2, bb.max.y()));
    return text;
}

static std::string ironing_flow_label(double flow)
{
    std::string s = float_to_string_decimal_point(std::round(flow * 100.) / 100., 2);
    if (s.find('.') != std::string::npos) {
        s.erase(s.find_last_not_of('0') + 1);
        if (s.back() == '.')
            s.pop_back();
    }
    return s + "%";
}

// Prism of the shape from z0 to z1.
static indexed_triangle_set ironing_flow_prism(ExPolygons shape, double z0, double z1)
{
    // Scaled text can have duplicate points, which make non-manifold edges.
    Emboss::heal_expolygons(shape);
    indexed_triangle_set its = Emboss::polygons2model(shape, Emboss::ProjectZ(scale_(z1 - z0)));
    for (Vec3f &v : its.vertices)
        v = Vec3f(float(unscale<double>(v.x())), float(unscale<double>(v.y())), float(unscale<double>(v.z()) + z0));
    if (its_volume(its) < 0.f)
        its_flip_triangles(its);
    return its;
}

double ironing_flow_calib_mark_step(double min_flow, double max_flow, double length)
{
    for (double step : {1., 2., 5., 10., 20.})
        if (step * length / (max_flow - min_flow) >= 10. - EPSILON)
            return step;
    return 0.;
}

indexed_triangle_set ironing_flow_calib_mesh(double min_flow, double max_flow, double length, const std::string &name,
                                             double nozzle_diameter, double base_z, double ruler_z, double top_z)
{
    constexpr double side         = 5.;
    constexpr double depth        = 15.;
    constexpr double rear_gap     = 4.;
    constexpr double name_depth   = 7.;
    constexpr double margin       = 1.5;
    const double     total_length = length + 2. * side;
    auto rectangle = [](double x0, double y0, double x1, double y1) {
        return ExPolygon(Polygon({Point::new_scale(x0, y0), Point::new_scale(x1, y0), Point::new_scale(x1, y1), Point::new_scale(x0, y1)}));
    };

    // Marks and their flows.
    constexpr double mark_length  = 2.;
    constexpr double label_gap    = 1.;
    constexpr double label_height = 4.2;
    const double     mark_width   = std::max(0.5, nozzle_diameter);
    Polygons         marks;
    double           scale_depth  = mark_length;
    auto add_label = [&](double flow, double x) {
        ExPolygons label = ironing_flow_text(ironing_flow_label(flow), label_height, depth);
        scale_depth      = std::max(scale_depth, mark_length + label_gap + ironing_flow_text_length(label));
        append(marks, to_polygons(ironing_flow_text_down(std::move(label), x, -mark_length - label_gap)));
    };
    // The minimum and maximum flows go below the side strips, without marks.
    add_label(min_flow, side / 2.);
    add_label(max_flow, total_length - side / 2.);
    if (const double step = ironing_flow_calib_mark_step(min_flow, max_flow, length); step > 0.)
        for (int i = int(std::ceil(min_flow / step - EPSILON)); i * step <= max_flow + EPSILON; ++i) {
            const double flow = i * step;
            const double x    = side + (flow - min_flow) * length / (max_flow - min_flow);
            marks.emplace_back(rectangle(x - mark_width / 2., -mark_length, x + mark_width / 2., 0.).contour);
            // No label where it would overlap the minimum or maximum flow.
            if (std::min(x - side / 2., total_length - side / 2. - x) >= label_height + label_gap)
                add_label(flow, x);
        }

    // Line between the scale and the filament name.
    const double line_y = -scale_depth - label_gap;
    marks.emplace_back(rectangle(margin, line_y - mark_width, total_length - margin, line_y).contour);
    const double front = scale_depth + label_gap + mark_width + name_depth;

    if (ExPolygons name_text = ironing_flow_text(name, label_height, total_length - 2. * margin); !name_text.empty()) {
        translate(name_text, Point::new_scale(total_length / 2., -front + name_depth / 2.) - get_extents(name_text).center());
        append(marks, to_polygons(name_text));
    }

    // Front band: flow ramps left-to-right. Rear band: same height, separated by a valley so
    // make_ironing sees two top surfaces and can reverse the ramp (bed-tilt check).
    const ExPolygon front_band = rectangle(0., 0., total_length, depth);
    const ExPolygon rear_band  = rectangle(0., depth + rear_gap, total_length, 2. * depth + rear_gap);
    const ExPolygon plate      = rectangle(0., -front, total_length, 2. * depth + rear_gap);

    Polygons ruler = to_polygons(front_band);
    append(ruler, to_polygons(rear_band));
    append(ruler, std::move(marks));

    indexed_triangle_set its = ironing_flow_prism({plate}, 0., base_z);
    its_merge(its, ironing_flow_prism(union_ex(ruler), base_z, ruler_z));
    its_merge(its, ironing_flow_prism({front_band}, ruler_z, top_z));
    its_merge(its, ironing_flow_prism({rear_band}, ruler_z, top_z));
    return its;
}

int stringing_grid_band_count(const Calib_Params &params)
{
    if (params.band_count > 0)
        return params.band_count;
    if (params.step <= 0.)
        return 1;
    return std::max(1, int(std::lround(std::abs(params.end - params.start) / params.step)) + 1);
}

std::vector<double> stringing_grid_retract_schedule(const Calib_Params &params)
{
    if (!params.retract_lengths.empty())
        return params.retract_lengths;
    std::vector<double> out;
    if (params.retract_step <= 0.) {
        out.push_back(params.retract_start);
        return out;
    }
    const int n = std::max(1, int(std::lround(std::abs(params.retract_end - params.retract_start) / params.retract_step)) + 1);
    const double dir = params.retract_end >= params.retract_start ? 1. : -1.;
    out.reserve(size_t(n));
    for (int i = 0; i < n; ++i)
        out.push_back(params.retract_start + dir * i * params.retract_step);
    return out;
}

int stringing_grid_column_count(const Calib_Params &params)
{
    return int(stringing_grid_retract_schedule(params).size());
}

int stringing_grid_max_columns(double bed_width)
{
    const double usable = bed_width - 2. * stringing_grid_bed_margin - stringing_grid_prime_tower_size;
    if (usable < stringing_grid_column_pitch)
        return 0;
    return int(std::floor(usable / stringing_grid_column_pitch));
}

bool stringing_grid_columns_fit(int columns, double bed_width)
{
    return columns >= 2 && columns <= stringing_grid_max_columns(bed_width);
}

double stringing_grid_bed_width(const ConfigBase &printer_config)
{
    const auto *pts = printer_config.option<ConfigOptionPoints>("printable_area");
    if (pts == nullptr || pts->values.size() < 2)
        return 270.;
    return get_extents(pts->values).size().x();
}

bool stringing_grid_params_valid(const Calib_Params &params, double bed_width, std::string *error)
{
    auto fail = [&](const std::string &msg) {
        if (error)
            *error = msg;
        return false;
    };
    if (params.start < 150. || params.start > 350. || params.end < 150. || params.end > 350.)
        return fail(_u8L("Temperature must be between 150 and 350 C"));
    if (params.end > params.start)
        return fail(_u8L("Start temperature must be >= end temperature"));
    if (params.step < 1. || params.step > 20.)
        return fail(_u8L("Temperature step must be between 1 and 20 C"));
    // F5: the temperature range must be a whole number of steps, so every band is an exact step.
    {
        const double steps = (params.start - params.end) / params.step;
        if (std::abs(steps - std::round(steps)) > 1e-6)
            return fail(_u8L("The temperature range must be a multiple of the temperature step"));
    }
    const int bands = stringing_grid_band_count(params);
    if (bands < 2 || bands > 10)
        return fail(_u8L("Band count must be between 2 and 10"));
    const double band_h = params.band_height > 0. ? params.band_height : 8.;
    if (band_h < 5. || band_h > 20.)
        return fail(_u8L("Band height must be between 5 and 20 mm"));
    if (double(bands) * band_h > 150.)
        return fail(_u8L("Total height must be <= 150 mm"));
    if (params.retract_lengths.empty()) {
        if (params.retract_start < 0. || params.retract_start > 10. || params.retract_end < 0. || params.retract_end > 10.)
            return fail(_u8L("Retraction must be between 0 and 10 mm"));
        if (params.retract_end < params.retract_start)
            return fail(_u8L("Retraction end must be >= start"));
        if (params.retract_step <= 0.)
            return fail(_u8L("Retraction step must be > 0"));
    }
    if (params.fillet_base) {
        const double max_r = stringing_grid_max_fillet_radius();
        if (params.fillet_radius < 0.5 - 1e-9 || params.fillet_radius > max_r + 1e-9)
            return fail(Slic3r::format(_u8L("Fillet radius must be between 0.5 and %1% mm"), max_r));
    }
    const int cols     = stringing_grid_column_count(params);
    const int max_cols = std::min(17, stringing_grid_max_columns(bed_width));
    if (cols < 2)
        return fail(_u8L("Column count must be at least 2"));
    // Over 17 columns, or more than fit the bed, both report the max so the dialog can show it.
    if (cols > max_cols) {
        return fail(Slic3r::format(_u8L("Grid does not fit the bed (max %1% columns at 12 mm pitch)"), max_cols));
    }
    return true;
}

bool stringing_grid_default_params(
    Calib_Params &params, double center, double range_low, double range_high, double step, double printer_max_nozzle_temp)
{
    params                      = Calib_Params();
    params.mode                 = CalibMode::Calib_Temp_Retract_Grid;
    params.step                 = step > 0. ? step : 5.;
    params.band_height          = 8.;
    params.retract_start        = 0.2;
    params.retract_end          = 1.6;
    params.retract_step         = 0.2;
    params.print_labels         = false;
    params.wait_for_temperature = true;
    params.fillet_base          = true; // owner: towers snapped at the plate
    params.fillet_radius        = stringing_grid_max_fillet_radius();

    // Lance (2026-11-01): build outward from the filament's other-layers temperature,
    // center +step, -step, +2 step, -2 step, ... When one side reaches its limit, keep adding on the
    // other side. Stop at the 10-band cap or when both sides are at their limits. Bands are
    // center + k * step, so (start - end) is always a step multiple.
    // Bands stay inside [max(range_low, 150), upper], upper = min(filament range high, printer max nozzle
    // temperature, 350) (F14, Lance 2026-11-01; printer max <= 0 means unknown). The center is clipped to
    // that window. F17 (Lance 2026-11-01): never below range_low, so there is no widening past the filament
    // range. If fewer than 2 bands fit (single-temperature or narrower-than-a-step range, or a cap below
    // range_low), start = end = the clipped center (the cap when the window is empty) and the function
    // returns true so the dialog asks for a temperature range; the validator blocks OK until then.
    // Missing or invalid values fall back to 230/205.
    const double eps       = 1e-6;
    const double abs_low   = 150.;
    const double abs_high  = 350.;
    const int    min_bands = 2;
    const int    max_bands = 10;
    auto set_fallback = [&params]() {
        params.start = 230.;
        params.end   = 205.;
    };
    if (center <= 0. || range_low <= 0. || range_high <= 0. || range_low > range_high || center < range_low - eps ||
        center > range_high + eps) {
        set_fallback();
        return false;
    }
    auto build = [&](double c, double lim_low, double lim_high, double &hi, double &lo) {
        hi = lo = c;
        int bands = 1;
        while (bands < max_bands) {
            const bool can_up   = hi + params.step <= lim_high + eps;
            const bool can_down = lo - params.step >= lim_low - eps;
            if (!can_up && !can_down)
                break;
            if (can_up) {
                hi += params.step;
                if (++bands >= max_bands)
                    break;
            }
            if (can_down) {
                lo -= params.step;
                ++bands;
            }
        }
        return bands;
    };
    double upper = std::min(range_high, abs_high);
    if (printer_max_nozzle_temp > 0.)
        upper = std::min(upper, printer_max_nozzle_temp);
    if (upper < abs_low) {
        set_fallback();
        return false;
    }
    const double in_low = std::max(range_low, abs_low);
    if (in_low > upper + eps) {
        // Cap below the filament minimum (e.g. PEEK 380-460 with the 350 C cap): one band at the cap.
        params.start = params.end = upper;
        return true;
    }
    const double c_clipped = std::clamp(center, in_low, upper);
    double       hi = c_clipped, lo = c_clipped;
    const int    bands = build(c_clipped, in_low, upper, hi, lo);
    params.start = hi;
    params.end   = lo;
    if (bands < min_bands)
        return true;
    if (!stringing_grid_params_valid(params, 1000.))
        set_fallback();
    return false;
}

bool stringing_grid_default_params_from_filament(Calib_Params &params, const ConfigBase &filament_config, double step,
                                                 double printer_max_nozzle_temp)
{
    auto first = [&filament_config](const char *key) {
        const auto *o = filament_config.option<ConfigOptionInts>(key);
        return (o != nullptr && !o->values.empty()) ? double(o->values.front()) : 0.;
    };
    return stringing_grid_default_params(params, first("nozzle_temperature"), first("nozzle_temperature_range_low"),
                                         first("nozzle_temperature_range_high"), step, printer_max_nozzle_temp);
}

double temp_retract_relative_z(double print_z, double first_printed_layer_bottom)
{
    return print_z - first_printed_layer_bottom;
}

namespace {
// Sets entry idx (clamped to the last entry), or every entry when idx < 0, of a vector option that may be
// stored either as the plain or as the nullable class.
template<class Plain, class Nullable, class Value>
void set_vector_option(DynamicPrintConfig &cfg, const char *key, int idx, Value value)
{
    ConfigOption *opt = cfg.optptr(key);
    if (opt == nullptr || opt->type() != Plain::static_type())
        return;
    auto apply = [idx, value](auto &values) {
        if (values.empty())
            return;
        if (idx < 0)
            for (auto &v : values)
                v = value;
        else
            values[size_t(std::min(idx, int(values.size()) - 1))] = value;
    };
    if (opt->nullable())
        apply(static_cast<Nullable *>(opt)->values);
    else
        apply(static_cast<Plain *>(opt)->values);
}
} // namespace

void apply_stringing_grid_slicer_config(DynamicPrintConfig &print_config,
                                        DynamicPrintConfig &filament_config,
                                        DynamicPrintConfig &printer_config,
                                        int                 filament_idx,
                                        bool                disable_z_hop)
{
    // Only what the test needs; see the list in calib.hpp. Owner (after a real print): the earlier version
    // also forced z-hop 0, wipe off, retract on layer change, 1 mm minimum travel, no restart extra and no
    // resonance avoidance, which skewed the result away from how the user actually prints.
    print_config.set_key_value("print_sequence", new ConfigOptionEnum<PrintSequence>(PrintSequence::ByLayer));
    print_config.set_key_value("enable_prime_tower", new ConfigOptionBool(false));
    print_config.set_key_value("wipe_inward", new ConfigOptionBool(false));
    print_config.set_key_value("raft_layers", new ConfigOptionInt(0));
    print_config.set_key_value("enable_support", new ConfigOptionBool(false));
    print_config.set_key_value("reduce_crossing_wall", new ConfigOptionBool(false));

    printer_config.set_key_value("use_firmware_retraction", new ConfigOptionBool(false));

    if (disable_z_hop) {
        if (auto *opt = printer_config.option<ConfigOptionFloats>("z_hop"))
            for (auto &v : opt->values)
                v = 0.;
        // F6/F12: the filament override wins over the printer value, and may be stored as the plain or the
        // nullable class; set it on every entry.
        set_vector_option<ConfigOptionFloats, ConfigOptionFloatsNullable>(filament_config, "filament_z_hop", -1, 0.);
    }
    (void) filament_idx; // kept for callers; no per-filament override is needed any more
}

void apply_max_vol_speed_spiral_starting_flow(DynamicPrintConfig &print_config)
{
    print_config.set_key_value("spiral_starting_flow_ratio", new ConfigOptionFloat(1));
}

std::string stringing_grid_column_name(int column)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s%02d", stringing_grid_column_prefix, column);
    return buf;
}

int stringing_grid_column_from_name(const std::string &name)
{
    const std::string prefix = stringing_grid_column_prefix;
    if (name.rfind(prefix, 0) != 0)
        return -1;
    // Review F5: digits only, to the end of the name ("SG_col_3abc", "SG_col_-1", "SG_col_ 3" are not columns).
    const std::string digits = name.substr(prefix.size());
    if (digits.empty() || digits.size() > 4)
        return -1;
    int col = 0;
    for (char ch : digits) {
        if (ch < '0' || ch > '9')
            return -1;
        col = col * 10 + (ch - '0');
    }
    return col;
}

int temp_retract_band_index(const Calib_Params &params, double z)
{
    const int    n      = stringing_grid_band_count(params);
    const double band_h = params.band_height > 0. ? params.band_height : 8.;
    if (n <= 1)
        return 0;
    if (z <= stringing_grid_base_height)
        return 0;
    int band = int(std::floor((z - stringing_grid_base_height) / band_h));
    if (band < 0)
        band = 0;
    if (band >= n)
        band = n - 1;
    return band;
}

double temp_for_z(const Calib_Params &params, double z)
{
    const int n    = stringing_grid_band_count(params);
    const int band = temp_retract_band_index(params, z);
    if (n <= 1)
        return params.start;
    return params.start + (params.end - params.start) * (double(band) / double(n - 1));
}

double retract_for_column(const Calib_Params &params, int column)
{
    const std::vector<double> lens = stringing_grid_retract_schedule(params);
    if (lens.empty())
        return 0.;
    if (column < 0)
        return lens.front();
    if (column >= int(lens.size()))
        return lens.back();
    return lens[size_t(column)];
}

namespace {

void merge_cube_at(TriangleMesh &dst, double x, double y, double z, double sx, double sy, double sz)
{
    if (sx <= 0. || sy <= 0. || sz <= 0.)
        return;
    TriangleMesh cube = make_cube(sx, sy, sz);
    cube.translate(float(x), float(y), float(z));
    dst.merge(cube);
}

// 7-segment bit order: A B C D E F G (top, UR, LR, bottom, LL, UL, mid).
static constexpr unsigned k_digit_seg[10] = {
    0b1111110, // 0
    0b0110000, // 1
    0b1101101, // 2
    0b1111001, // 3
    0b0110011, // 4
    0b1011011, // 5
    0b1011111, // 6
    0b1110000, // 7
    0b1111111, // 8
    0b1111011, // 9
};

// Owner hand test: the old strokes were 0.18 of the digit width (about 0.4 mm, one line or less) and met
// only edge to edge, so the sliced labels came out as a few stray fragments. Strokes are now a fixed
// stringing_grid_label_stroke (about two lines) and every vertical stroke overlaps the horizontal ones it
// meets, so each digit slices as one solid shape (overlapping boxes of one volume are unioned when sliced).
void merge_digit(TriangleMesh &dst, double ox, double oy, double oz, char ch, double w, double h, double t)
{
    const double s = stringing_grid_label_stroke;
    if (ch == '.') {
        merge_cube_at(dst, ox + 0.5 * (w - s), oy, oz, s, s, t);
        return;
    }
    if (ch < '0' || ch > '9')
        return;
    const unsigned bits = k_digit_seg[ch - '0'];
    const double   mid  = h * 0.5;
    const double   up   = h - (mid - 0.5 * s); // upper strokes: from the middle bar's bottom to the top
    const double   low  = mid + 0.5 * s;       // lower strokes: from the bottom to the middle bar's top
    if (bits & 0b1000000) merge_cube_at(dst, ox, oy + h - s, oz, w, s, t);                 // A
    if (bits & 0b0100000) merge_cube_at(dst, ox + w - s, oy + mid - 0.5 * s, oz, s, up, t); // B
    if (bits & 0b0010000) merge_cube_at(dst, ox + w - s, oy, oz, s, low, t);               // C
    if (bits & 0b0001000) merge_cube_at(dst, ox, oy, oz, w, s, t);                         // D
    if (bits & 0b0000100) merge_cube_at(dst, ox, oy, oz, s, low, t);                       // E
    if (bits & 0b0000010) merge_cube_at(dst, ox, oy + mid - 0.5 * s, oz, s, up, t);         // F
    if (bits & 0b0000001) merge_cube_at(dst, ox, oy + mid - 0.5 * s, oz, w, s, t);         // G
}

// Glyph metrics for merge_text: digit width, gap between characters, width of the '.' cell.
static constexpr double k_glyph_w     = stringing_grid_label_glyph_width;
static constexpr double k_glyph_gap   = 0.4;
static constexpr double k_glyph_dot_w = stringing_grid_label_stroke;

double text_width(const std::string &text)
{
    double w = 0.;
    for (char ch : text)
        w += (ch == '.' ? k_glyph_dot_w : k_glyph_w) + k_glyph_gap;
    return text.empty() ? 0. : w - k_glyph_gap;
}

// Lays the text flat: glyph x along +X from ox, glyph up along +Y from oy, thickness t along +Z from oz.
void merge_text(TriangleMesh &dst, double ox, double oy, double oz, const std::string &text, double t)
{
    const double w      = k_glyph_w;
    const double h      = stringing_grid_label_glyph_height;
    const double gap    = k_glyph_gap;
    const double dot_w  = k_glyph_dot_w;
    double       x      = ox;
    for (char ch : text) {
        if (ch == '.') {
            merge_digit(dst, x, oy, oz, ch, dot_w, h, t);
            x += dot_w + gap;
        } else {
            merge_digit(dst, x, oy, oz, ch, w, h, t);
            x += w + gap;
        }
    }
}

} // namespace

std::string stringing_grid_retract_label(double length)
{
    std::ostringstream os;
    if (length >= 10. - 1e-6)
        os << int(std::lround(length));
    else
        os << std::fixed << std::setprecision(1) << length;
    return os.str();
}

namespace {

std::string format_temp_label(double temp)
{
    std::ostringstream os;
    os << int(std::lround(temp));
    return os.str();
}

void add_pillar(TriangleMesh &dst, double cx, double cy, const Calib_Params &params)
{
    const int    bands  = stringing_grid_band_count(params);
    const double band_h = params.band_height > 0. ? params.band_height : 8.;
    const double half   = stringing_grid_pillar_xy * 0.5;
    const double notch  = stringing_grid_notch_depth;
    const double inset  = stringing_grid_pillar_xy - 2. * notch;
    for (int band = 0; band < bands; ++band) {
        const double z0 = stringing_grid_base_height + band * band_h;
        if (band + 1 < bands && band_h > notch) {
            merge_cube_at(dst, cx - half, cy - half, z0, stringing_grid_pillar_xy, stringing_grid_pillar_xy, band_h - notch);
            merge_cube_at(dst, cx - inset * 0.5, cy - inset * 0.5, z0 + band_h - notch, inset, inset, notch);
        } else {
            merge_cube_at(dst, cx - half, cy - half, z0, stringing_grid_pillar_xy, stringing_grid_pillar_xy, band_h);
        }
    }
}

} // namespace

TriangleMesh make_stringing_grid_column_label_mesh(const Calib_Params &params, int column)
{
    // Lies on the top of the base between the two pillars (the 3 mm strip in front of the front pillar is
    // too shallow for a 4 mm digit, which used to run into the pillar), centred, read from the front (-Y)
    // with the digits' up along +Y. It sinks stringing_grid_label_embed into the base so it fuses with it.
    TriangleMesh      mesh;
    const std::string label = stringing_grid_retract_label(retract_for_column(params, column));
    const double      ox    = 0.5 * (stringing_grid_base_x - text_width(label));
    const double      oy    = 0.5 * (stringing_grid_base_y - stringing_grid_label_glyph_height);
    merge_text(mesh, ox, oy, stringing_grid_base_height - stringing_grid_label_embed, label,
               stringing_grid_label_height + stringing_grid_label_embed);
    return mesh;
}

TriangleMesh make_stringing_grid_band_label_mesh(const Calib_Params &params, int band)
{
    // Owner hand test: the digits used to be laid flat (thickness along Z) at y = tower depth, so each
    // band's label was a set of horizontal slabs hanging off the back of the tower. Now they stand on the
    // tower's FRONT face (y = 0, toward the default camera): built flat in XY, then turned +90 deg about X
    // so glyph up -> +Z and thickness -> -Y. They stick out stringing_grid_label_height in front of the
    // face and reach stringing_grid_label_embed into the tower, so they fuse with it.
    TriangleMesh mesh;
    const double band_h = params.band_height > 0. ? params.band_height : 8.;
    // Review F6: same rule as the G-code (temp_retract_band_index on the middle of the band).
    const double      z_mid = stringing_grid_base_height + (band + 0.5) * band_h;
    const std::string label = format_temp_label(temp_for_z(params, z_mid));
    TriangleMesh flat;
    merge_text(flat, 0., 0., -stringing_grid_label_embed, label, stringing_grid_label_height + stringing_grid_label_embed);
    // +90 deg about X, written out: (x, y, z) -> (x, -z, y). A proper rotation, so the faces keep their winding.
    const double         ox  = 0.5 * (stringing_grid_label_tower_x - text_width(label));
    const double         oz  = z_mid - 0.5 * stringing_grid_label_glyph_height;
    indexed_triangle_set its = flat.its;
    for (stl_vertex &v : its.vertices)
        v = stl_vertex(float(v.x() + ox), -v.z(), float(v.y() + oz));
    mesh = TriangleMesh(std::move(its));
    return mesh;
}

double stringing_grid_max_fillet_radius()
{
    const double y0 = (stringing_grid_base_y - stringing_grid_pillar_gap) * 0.5; // front pillar centre
    return std::min(0.5 * (stringing_grid_base_x - stringing_grid_pillar_xy), y0 - 0.5 * stringing_grid_pillar_xy);
}

double stringing_grid_fillet_radius(const Calib_Params &params)
{
    if (!params.fillet_base || params.fillet_radius <= 0.)
        return 0.;
    return std::min(params.fillet_radius, stringing_grid_max_fillet_radius());
}

TriangleMesh make_stringing_grid_pillar_fillet_mesh(double cx, double cy, double radius)
{
    if (radius <= 0.)
        return {};
    // Square rings, corners counter-clockwise seen from above: (-,-) (+,-) (+,+) (-,+). The loft is pulled in
    // by `inset` so its top ring lies inside the pillar and its foot inside the plate edge (no coplanar faces).
    const double inset  = 0.05;
    const double half   = 0.5 * stringing_grid_pillar_xy - inset;
    const double z_base = stringing_grid_base_height;
    const int    steps  = 12;
    std::vector<std::pair<double, double>> rings; // (z, half size)
    rings.emplace_back(z_base - stringing_grid_label_embed, half + radius);
    for (int i = 0; i <= steps; ++i) {
        // Concave quarter circle centred at (half + radius, z_base + radius): extra(t) = r - sqrt(r^2 - (r - t)^2).
        const double t     = radius * double(i) / double(steps);
        const double extra = radius - std::sqrt(std::max(0., radius * radius - (radius - t) * (radius - t)));
        rings.emplace_back(z_base + t, half + extra);
    }
    indexed_triangle_set its;
    for (const auto &[z, h] : rings) {
        its.vertices.emplace_back(float(cx - h), float(cy - h), float(z));
        its.vertices.emplace_back(float(cx + h), float(cy - h), float(z));
        its.vertices.emplace_back(float(cx + h), float(cy + h), float(z));
        its.vertices.emplace_back(float(cx - h), float(cy + h), float(z));
    }
    const int n = int(rings.size());
    for (int r = 0; r + 1 < n; ++r)
        for (int j = 0; j < 4; ++j) {
            const int a0 = 4 * r + j, a1 = 4 * r + (j + 1) % 4, b0 = a0 + 4, b1 = a1 + 4;
            its.indices.emplace_back(a0, a1, b1);
            its.indices.emplace_back(a0, b1, b0);
        }
    its.indices.emplace_back(0, 2, 1); // bottom cap, facing down
    its.indices.emplace_back(0, 3, 2);
    const int top = 4 * (n - 1);
    its.indices.emplace_back(top + 0, top + 1, top + 2); // top cap, facing up
    its.indices.emplace_back(top + 0, top + 2, top + 3);
    return TriangleMesh(std::move(its));
}

TriangleMesh make_stringing_grid_column_mesh(const Calib_Params &params, int column)
{
    TriangleMesh mesh;
    merge_cube_at(mesh, 0., 0., 0., stringing_grid_base_x, stringing_grid_base_y, stringing_grid_base_height);
    const double cx = stringing_grid_base_x * 0.5;
    const double y0 = (stringing_grid_base_y - stringing_grid_pillar_gap) * 0.5;
    add_pillar(mesh, cx, y0, params);
    add_pillar(mesh, cx, y0 + stringing_grid_pillar_gap, params);
    // Owner (real print): the 4 mm pillars snapped at the plate. A concave fillet foot under each one.
    if (const double r = stringing_grid_fillet_radius(params); r > 0.) {
        mesh.merge(make_stringing_grid_pillar_fillet_mesh(cx, y0, r));
        mesh.merge(make_stringing_grid_pillar_fillet_mesh(cx, y0 + stringing_grid_pillar_gap, r));
    }
    if (params.print_labels)
        mesh.merge(make_stringing_grid_column_label_mesh(params, column));
    return mesh;
}

TriangleMesh make_stringing_grid_label_tower_mesh(const Calib_Params &params)
{
    TriangleMesh mesh;
    const int    bands  = stringing_grid_band_count(params);
    const double band_h = params.band_height > 0. ? params.band_height : 8.;
    const double height = stringing_grid_base_height + bands * band_h;
    merge_cube_at(mesh, 0., 0., 0., stringing_grid_label_tower_x, stringing_grid_label_tower_y, height);
    if (params.print_labels)
        for (int band = 0; band < bands; ++band)
            mesh.merge(make_stringing_grid_band_label_mesh(params, band));
    return mesh;
}

void make_stringing_grid(Model &model, const Calib_Params &params)
{
    const std::vector<double> lens = stringing_grid_retract_schedule(params);
    for (int col = 0; col < int(lens.size()); ++col) {
        ModelObject *obj = model.add_object();
        obj->name        = stringing_grid_column_name(col);
        obj->add_volume(make_stringing_grid_column_mesh(params, col), ModelVolumeType::MODEL_PART, false);
        obj->invalidate_bounding_box();
        ModelInstance *inst = obj->add_instance();
        inst->set_offset(Vec3d(col * stringing_grid_column_pitch, 0., 0.));
        obj->ensure_on_bed();
    }
    if (params.print_labels) {
        ModelObject *label = model.add_object();
        label->name        = stringing_grid_label_name;
        label->add_volume(make_stringing_grid_label_tower_mesh(params), ModelVolumeType::MODEL_PART, false);
        label->invalidate_bounding_box();
        ModelInstance *inst = label->add_instance();
        inst->set_offset(Vec3d(-stringing_grid_column_pitch, 0., 0.));
        label->ensure_on_bed();
    }
}

} // namespace Slic3r
